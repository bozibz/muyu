/* SPDX-License-Identifier: MIT */
/* Host unit tests (ASan + UBSan) for Track 6A GPU KMD Fair-Share Virtual-Time Scheduler:
 *  1. Virtual GPU time fair-share (2-ring A735 default): heavy background client cannot starve
 *     interactive client; 4 ms lead cap prevents heavy backlog from stuffing shared Low ring.
 *  2. Idle catch-up bound (FairAheadNs = 4 ms): returning idle client starts 4 ms behind active
 *     heavy client (runs immediately) without hoarding unbounded idle credit.
 *  3. Turnip single visibility stream protection (single-lane-per-owner invariant): hurry() never
 *     emits a program's job onto High while another job of the same program is running on Low.
 *  4. 1-second empty-job liveness probe: long yielding workload stays alive for 20+ seconds while
 *     a genuinely non-yielding workload > 5 s is declared hung (both via MuyuGpuTurnipRings and
 *     direct GpuScheduler::ProbeTimeoutNs).
 *  5. First-strike no-blame for non-shader hangs: first rewind(false) replays everyone cleanly
 *     without blaming innocent bystanders; second rewind(false) on the same job blames culprit
 *     while bystander still survives.
 *  6. Clean N-ring (4-ring: Desktop=0 + 3 App rings) abstraction readiness: per-program ring
 *     ownership, FreeLane rotation across 5 competing clients, virtual-time priority, 4-ring tick
 *     probe, and 4-ring rewind replay. */
#define MUYU_GPU_CORE_HOST_TEST 1
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#include "AdrenoPM4.h"
#include "ArmSmmu4K.h"
#include "ArmSmmu4KPaged.h"
#include "ArmSmmu4KProgram.h"
#include "GpuDevice.h"
#include "GpuMemory.h"
#include "GpuScheduler.h"
#include "GpuSpace.h"
#include "IOKit/IOBufferMemoryDescriptor.h"
#include "IOKit/IOLib.h"
#include "MuyuGpuTurnipRings.h"
#include "NativeAdrenoPreempt.h"
#include "NativeAdrenoRing.h"

extern "C" {
volatile uint32_t native_adreno_diag = 0u;
}

/* ---- Deterministic host stubs ---- */

task_t kernel_task = nullptr;
static uint64_t gNowNs = 1000000000ull; /* 1 s */

uint64_t a830Now(void) { return gNowNs; }
uint64_t a830NsToAbs(uint64_t ns) { return ns; }
uint64_t a830AbsToNs(uint64_t abs) { return abs; }
int a830AssertWait(void *, uint64_t, bool) { return A830WaitAwakened; }
int a830Block(void) { return A830WaitTimedOut; }
void a830ClearWait(void) {}
void a830Wakeup(void *) {}

struct A830Call {
    A830CallFn fn;
    void *p0;
    bool pending;
};
static std::vector<A830Call *> gCalls;
A830Call *a830CallAllocate(A830CallFn fn, void *p0)
{
    auto *c = new A830Call{fn, p0, false};
    gCalls.push_back(c);
    return c;
}
bool a830CallEnter(A830Call *c) { if (c) c->pending = true; return true; }
bool a830CallEnterDelayed(A830Call *c, uint64_t) { if (c) c->pending = true; return true; }
bool a830CallCancel(A830Call *c) { if (c) c->pending = false; return true; }
void a830SleepUs(uint32_t) {}
void a830DelayUs(uint32_t) {}

static void drainHostCalls()
{
    for (int pass = 0; pass < 8; ++pass) {
        bool ran = false;
        for (A830Call *c : gCalls) {
            if (c->pending) {
                c->pending = false;
                c->fn(c->p0, nullptr);
                ran = true;
            }
        }
        if (!ran) break;
    }
}

size_t GpuCpuPageBytes() { return 16384u; }
bool GpuCpuPagesFit() { return true; }
IOReturn GpuCacheMaintain(void *, size_t, GpuCacheOperation) { return kIOReturnSuccess; }
IOReturn GpuCacheMaintainPhysical(const GpuSpan *, size_t, GpuCacheOperation) { return kIOReturnSuccess; }
IOReturn GpuCacheSetWriteCombined(const GpuSpan *, size_t, bool, bool) { return kIOReturnSuccess; }
IOReturn GpuCacheReassertWriteCombined(const GpuSpan *, size_t, uint32_t *, bool) { return kIOReturnSuccess; }
IOReturn GpuCacheRestoreDefault(const GpuSpan *, size_t, bool) { return kIOReturnSuccess; }
bool GpuPagesUncached(const GpuSpan *, size_t) { return false; }

static uint64_t gNextPhys = 0x200000000ull;
struct HostMemDesc : public IOBufferMemoryDescriptor {
    uint8_t *buf = nullptr;
    size_t len = 0;
    uint64_t pa = 0;
    uint32_t refs = 1;
    IOOptionBits purge_state = kIOMemoryPurgeableNonVolatile;

    HostMemDesc(size_t bytes, size_t align)
    {
        len = bytes;
        const size_t a = align < 4096 ? 4096 : align;
        assert(posix_memalign(reinterpret_cast<void **>(&buf), a > 16384 ? 16384 : a, bytes) == 0 && buf);
        memset(buf, 0, bytes);
        pa = (gNextPhys + a - 1) & ~uint64_t(a - 1);
        gNextPhys = pa + bytes + 0x10000;
    }
    ~HostMemDesc() override { free(buf); }
    void retain() override { ++refs; }
    void release() override { if (--refs == 0) delete this; }
    IOReturn prepare(IODirection) override { return kIOReturnSuccess; }
    IOReturn complete(IODirection) override { return kIOReturnSuccess; }
    void *getBytesNoCopy() override { return buf; }
    size_t getLength() const override { return len; }
    addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits) override
    {
        if (offset >= len) return 0;
        if (length) *length = len - offset;
        return pa + offset;
    }
    IOReturn setPurgeable(IOOptionBits newState, IOOptionBits *oldState) override
    {
        if (oldState) *oldState = purge_state;
        if (newState != kIOMemoryPurgeableKeepCurrent) purge_state = newState;
        return kIOReturnSuccess;
    }
};

IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
    task_t, IOOptionBits, size_t capacity, uint64_t mask)
{
    size_t align = 4096;
    if ((mask & 0x1fffff) == 0) align = 0x200000;
    else if ((mask & 0x3fff) == 0) align = 16384;
    return new HostMemDesc(capacity, align);
}
IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithOptions(
    task_t, IOOptionBits, size_t capacity, size_t alignment)
{
    return new HostMemDesc(capacity, alignment);
}
IOMemoryDescriptor *IOMemoryDescriptor::withAddressRange(uint64_t, size_t len, IOOptionBits, task_t)
{
    return new HostMemDesc(len, 16384);
}

static void checkEq(bool cond, const char *msg, int line)
{
    if (!cond) {
        fprintf(stderr, "FAIL gpu_fairshare_probe_host line %d: %s\n", line, msg);
        exit(1);
    }
}
#define CHECK(expr) checkEq((expr), #expr, __LINE__)

/* ---- Fake Hardware Harness (supports 2-ring MuyuGpuTurnipRings & 4-ring multi-lane) ---- */

struct FakeHw {
    alignas(4096) uint32_t ring_buf[4][8192] = {};
    alignas(4096) uint32_t memptrs[4][1024] = {};
    alignas(4096) uint8_t record[2][4096] = {};
    alignas(4096) uint8_t smmu[2][4096] = {};
    uint32_t cntl = 0;
    uint32_t rbbm_status = 0;
    uint32_t hw_rptr = 0;
    uint32_t hw_wptr = 0;
    uint32_t loaded_ring = 0;
    uint32_t gmu_keepalive = 0;
    bool auto_finish_switch = true;

    static int wr32(void *c, uint32_t reg, uint32_t val)
    {
        auto *hw = static_cast<FakeHw *>(c);
        if (reg == 0x0807) {
            hw->hw_wptr = val;
            hw->hw_rptr = val;
            hw->memptrs[hw->loaded_ring & 3u][0] = val;
        } else if (reg == 0x08a0) {
            hw->cntl = val;
            if ((val & 1u) && hw->auto_finish_switch) {
                hw->cntl &= ~1u;
                hw->loaded_ring ^= 1u;
            }
        }
        return 0;
    }
    static int rd32(void *c, uint32_t reg, uint32_t *val)
    {
        auto *hw = static_cast<FakeHw *>(c);
        if (reg == 0x08a0) *val = hw->cntl;
        else if (reg == 0x0210) *val = hw->rbbm_status;
        else if (reg == 0x0806) *val = hw->hw_rptr;
        else if (reg == 0x0807) *val = hw->hw_wptr;
        else *val = 0;
        return 0;
    }
    static int bar(void *) { return 0; }
    static int gmuWr(void *c, uint32_t off, uint32_t val)
    {
        auto *hw = static_cast<FakeHw *>(c);
        if (off == 0x1f8c4u) hw->gmu_keepalive = val;
        return 0;
    }
    static int gmuRd(void *, uint32_t, uint32_t *val) { *val = 0; return 0; }
    static int cacheOp(void *, const volatile uint32_t *, size_t) { return 0; }
    static int cacheAcq(void *, volatile uint32_t *, size_t) { return 0; }
    static uint64_t nowUs(void *) { return gNowNs / 1000ull; }

    void finishSwitch(uint32_t target)
    {
        loaded_ring = target;
        cntl &= ~1u;
    }
    void advanceFence(uint32_t lane, uint32_t seq)
    {
        memptrs[lane][1] = seq;
    }
    uint32_t fence(uint32_t lane) const { return memptrs[lane][1]; }
};

struct FakeSurfaceObj {
    uint32_t id = 0;
    HostMemDesc *mem = nullptr;
    uint32_t refs = 1;
};

struct DeviceEnv {
    FakeHw hw;
    NativeAdrenoRing r[4];
    MuyuGpuTurnipRings rings;
    ArmSmmu4KIo smmu_io{};
    GpuSpace space;
    GpuDevice device;
    uint32_t ring_failed_count = 0;
    std::vector<FakeSurfaceObj *> surfaces;
    static DeviceEnv *gActive;

    static int smmuWr32(void *, size_t, uint32_t) { return 0; }
    static int smmuRd32(void *, size_t, uint32_t *v) { *v = 0; return 0; }
    static int smmuWr64(void *, size_t, uint64_t) { return 0; }
    static int smmuRd64(void *, size_t, uint64_t *v) { *v = 0; return 0; }
    static int smmuBar(void *) { return 0; }
    static IOReturn smmuVerify(void *, unsigned) { return kIOReturnSuccess; }
    static IOReturn smmuFault(void *, unsigned) { return kIOReturnSuccess; }

    static IOReturn svcAcq(void *) { return kIOReturnSuccess; }
    static void svcRel(void *) {}
    static bool svcAwake(void *) { return true; }
    static void svcPlaced(void *) {}
    static bool svcPolled(void *) { return false; }
    static void svcFail(void *c) { ++static_cast<DeviceEnv *>(c)->ring_failed_count; }
    static void svcLog(const char *) {}
    static bool svcSurface(void *, uint32_t id, void **surf, IOMemoryDescriptor **mem, uint64_t *off, uint64_t *bytes)
    {
        for (FakeSurfaceObj *s : gActive->surfaces) {
            if (s->id == id) {
                ++s->refs;
                *surf = s; *mem = s->mem; *off = 0; *bytes = s->mem->len;
                return true;
            }
        }
        return false;
    }
    static void *svcWatch(void *s) { return s; }
    static void svcWritten(void *) {}
    static void svcDone(void *s, void *)
    {
        auto *obj = static_cast<FakeSurfaceObj *>(s);
        if (obj && --obj->refs == 0) { obj->mem->release(); delete obj; }
    }
    static IOMemoryMap *svcMap(IOMemoryDescriptor *, void *, bool, uint64_t *addr)
    {
        *addr = 0x7000000000ull;
        return reinterpret_cast<IOMemoryMap *>(1);
    }
    static void svcUnmap(IOMemoryMap *) {}
    static void svcPageDone(void *p) { delete static_cast<GpuPage *>(p); }

    FakeSurfaceObj *addSurface(uint32_t id, size_t bytes = 16384u)
    {
        auto *s = new FakeSurfaceObj{id, new HostMemDesc(bytes, 16384u), 1};
        surfaces.push_back(s);
        return s;
    }

    void init2Ring()
    {
        gActive = this;
        NativeAdrenoRingIo rio{&hw, FakeHw::wr32, FakeHw::rd32, FakeHw::bar, nullptr, nullptr};
        NativeAdrenoRingCache rcache{nullptr, FakeHw::cacheOp, FakeHw::cacheAcq};
        CHECK(r[0].attach(&rio, &rcache, hw.ring_buf[0], sizeof(hw.ring_buf[0]), 0x200000ull,
                          hw.memptrs[0], sizeof(hw.memptrs[0]), 0x300000ull) == kIOReturnSuccess);
        CHECK(r[1].attachSecondary(&rio, &rcache, hw.ring_buf[1], sizeof(hw.ring_buf[1]), 0x30000000ull,
                                   hw.memptrs[1], sizeof(hw.memptrs[1]), 0x30008000ull) == kIOReturnSuccess);
        CHECK(r[0].setPreempt(0x10000000ull, 0x20000000ull, 0x300008ull) == kIOReturnSuccess);
        CHECK(r[1].setPreempt(0x10600000ull, 0x20001000ull, 0x30008008ull) == kIOReturnSuccess);

        MuyuGpuTurnipRingsConfig rcfg{};
        rcfg.ring[0] = &r[0]; rcfg.ring[1] = &r[1];
        rcfg.io = {&hw, FakeHw::wr32, FakeHw::rd32, FakeHw::bar, &hw, FakeHw::gmuWr, FakeHw::gmuRd};
        rcfg.pages = {{0x10000000ull, 0x10600000ull}, {0x20000000ull, 0x20001000ull},
                      {hw.record[0], hw.record[1]}, {hw.smmu[0], hw.smmu[1]}};
        rcfg.ttbr0 = 0x200000000ull | (2ull << 48);
        rcfg.asid = 2u;
        rcfg.now_us = FakeHw::nowUs;
        CHECK(rings.init(rcfg) == kIOReturnSuccess);

        smmu_io = ArmSmmu4KIo{nullptr, 0x40000u, smmuRd32, smmuRd64, smmuWr32, smmuWr64, smmuBar};
        GpuSpaceConfig sc{39u, 40u, 1ull << 39, 0x100000000ull, 1ull << 39, true};
        uint64_t root = 0;
        CHECK(space.prepare(sc, &root) == kIOReturnSuccess);
        GpuSmmuBinding bind{{nullptr, &smmu_io, smmuVerify, smmuFault}, 0u, 2u, 0x10000u};
        CHECK(space.attach(bind) == kIOReturnSuccess);

        GpuDeviceConfig dc{};
        dc.ring = &r[0];
        dc.low_ring = &r[1];
        dc.preempt = rings.ops();
        dc.space = &space;
        dc.info.budget_bytes = 256ull << 20;
        dc.info.flags = GpuInfoCached;
        dc.output_bits = 40u;
        dc.render_reserve = 32ull << 20;
        dc.surface_coherent = true;
        dc.services = {this, svcAcq, svcRel, svcAwake, svcPlaced, svcPolled, svcFail, svcLog,
                       svcSurface, svcWatch, svcWritten, svcDone, svcMap, svcUnmap, svcPageDone};
        CHECK(device.start(dc) == kIOReturnSuccess);
    }

    ~DeviceEnv()
    {
        for (FakeSurfaceObj *s : surfaces) {
            if (--s->refs == 0) { s->mem->release(); delete s; }
        }
    }
};
DeviceEnv *DeviceEnv::gActive = nullptr;

struct Submit1Ib { GpuSubmit hdr; GpuIb ib; };
struct Submit1Ib1Surf { GpuSubmit hdr; GpuIb ib; GpuSurfaceUse surf; };

/* ---- Test 1: Virtual GPU time fair-share (heavy background cannot starve interactive client) ---- */
static void testVirtualTimeFairShare()
{
    gNowNs = 10000000000ull; /* 10 s */
    DeviceEnv env;
    env.init2Ring();

    auto *p_heavy = new GpuPage{};
    auto *p_light = new GpuPage{};
    GpuConnection *heavy = env.device.open(p_heavy, p_heavy, 1001, "HeavyML", false);
    GpuConnection *light = env.device.open(p_light, p_light, 1002, "InteractiveUI", false);
    GpuBoCreated ib_h{}, ib_l{};
    CHECK(env.device.createBo(heavy, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &ib_h) == kIOReturnSuccess);
    CHECK(env.device.createBo(light, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &ib_l) == kIOReturnSuccess);
    GpuQueueCreated qh{}, ql{};
    CHECK(env.device.createQueue(heavy, &qh) == kIOReturnSuccess);
    CHECK(env.device.createQueue(light, &ql) == kIOReturnSuccess);

    Submit1Ib jh{{qh.handle, 1, 0, 0, 0}, {ib_h.iova, 4, 0}};
    Submit1Ib jl{{ql.handle, 1, 0, 0, 0}, {ib_l.iova, 4, 0}};

    /* Heavy submits 8 x 20 ms jobs while alone -> 3 enter Low ring (RestIdleDepth=3 in 2-ring idle mode), 5 wait in pending_. */
    for (int i = 0; i < 8; ++i) {
        uint64_t v = 0;
        CHECK(env.device.submit(heavy, &jh, sizeof(jh), &v) == kIOReturnSuccess);
    }
    CHECK(env.r[1].submissions() == 3u);
    const uint32_t h1_seq = env.r[1].lastSubmitted() - 2u;
    const uint32_t h2_seq = env.r[1].lastSubmitted() - 1u;
    const uint32_t h3_seq = env.r[1].lastSubmitted();

    /* Heavy's 1st job runs for 20 ms and completes -> Heavy.used == 20 ms! */
    gNowNs += 20000000ull;
    env.hw.advanceFence(1, h1_seq);
    env.device.completed();
    env.device.retired();
    CHECK(heavy->used == 20000000ull);
    CHECK(p_heavy->slots[qh.value_slot] == 1u);
    /* H4 filled the open slot because Light hadn't arrived yet. */
    const uint32_t h4_seq = env.r[1].lastSubmitted();

    /* Now Interactive Light arrives and submits 6 x 0.2 ms jobs! */
    for (int i = 0; i < 6; ++i) {
        uint64_t v = 0;
        CHECK(env.device.submit(light, &jl, sizeof(jl), &v) == kIOReturnSuccess);
    }
    /* Light caught up to fair_least - 4 ms = 16 ms (< Heavy 20 ms), so L1..L3 enter Low immediately! */
    CHECK(light->used == 16000000ull);
    CHECK(env.r[1].submissions() == 7u); /* H1..H4, L1..L3 */
    const uint32_t l3_seq = env.r[1].lastSubmitted();

    /* Finish H2..H4 (20 ms each -> Heavy.used = 80 ms).
     * Because Heavy is >> 4 ms ahead of Light AND Light still has ready jobs (L4..L6) and L1..L3 on Low,
     * Heavy MUST BE LEAD-CAPPED and NOT emit H5..H8 onto Low ahead of Light's L4..L6! */
    const uint32_t subs_before_h24 = env.r[1].submissions();
    gNowNs += 20000000ull;
    env.hw.advanceFence(1, h2_seq);
    env.device.completed();
    env.device.retired();
    gNowNs += 20000000ull;
    env.hw.advanceFence(1, h3_seq);
    env.device.completed();
    env.device.retired();
    gNowNs += 20000000ull;
    env.hw.advanceFence(1, h4_seq);
    env.device.completed();
    env.device.retired();
    CHECK(env.r[1].submissions() == subs_before_h24); /* ZERO new Heavy jobs snuck onto Low! */
    CHECK(p_heavy->slots[qh.value_slot] == 4u);

    /* Now retire Light's L1..L3 (0.2 ms each) -> L4..L6 emit (NOT Heavy H5!)! */
    gNowNs += 600000ull;
    env.hw.advanceFence(1, l3_seq);
    env.device.completed();
    env.device.retired();
    CHECK(p_light->slots[ql.value_slot] == 3u);
    CHECK(p_heavy->slots[qh.value_slot] == 4u);
    const uint32_t l6_seq = env.r[1].lastSubmitted();

    gNowNs += 600000ull;
    env.hw.advanceFence(1, l6_seq);
    env.device.completed();
    env.device.retired();
    /* ALL 6 interactive jobs finished BEFORE Heavy's 5th job even started! */
    CHECK(p_light->slots[ql.value_slot] == 6u);
    CHECK(p_heavy->slots[qh.value_slot] == 4u);

    /* Now Light is idle -> Heavy is immediately unthrottled and drains H5..H8 cleanly! */
    CHECK(env.r[1].submissions() > l6_seq - 0u);
    for (int step = 0; step < 8 && env.device.running(); ++step) {
        gNowNs += 20000000ull;
        env.hw.advanceFence(1, env.r[1].lastSubmitted());
        env.device.completed();
        env.device.retired();
    }
    CHECK(p_heavy->slots[qh.value_slot] == 8u);
    CHECK(!env.device.running());

    env.device.close(heavy); env.device.forget(heavy);
    env.device.close(light); env.device.forget(light);
    drainHostCalls();
    printf("  [1/6] virtual GPU time fair-share & 4 ms lead cap PASS\n");
}

/* ---- Test 2: Idle catch-up bound (4 ms boost, zero idle hoarding) ---- */
static void testIdleCatchUpBound()
{
    gNowNs = 20000000000ull;
    DeviceEnv env;
    env.init2Ring();

    auto *p_a = new GpuPage{};
    auto *p_b = new GpuPage{};
    GpuConnection *a = env.device.open(p_a, p_a, 2001, "RunnerA", false);
    GpuConnection *b = env.device.open(p_b, p_b, 2002, "IdleB", false);
    GpuBoCreated iba{}, ibb{};
    CHECK(env.device.createBo(a, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &iba) == kIOReturnSuccess);
    CHECK(env.device.createBo(b, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &ibb) == kIOReturnSuccess);
    GpuQueueCreated qa{}, qb{};
    CHECK(env.device.createQueue(a, &qa) == kIOReturnSuccess);
    CHECK(env.device.createQueue(b, &qb) == kIOReturnSuccess);

    Submit1Ib ja{{qa.handle, 1, 0, 0, 0}, {iba.iova, 4, 0}};
    Submit1Ib jb{{qb.handle, 1, 0, 0, 0}, {ibb.iova, 4, 0}};

    /* A runs ALONE for 200 ms and finishes completely -> fair_least_ advances to 200 ms! */
    uint64_t v = 0;
    CHECK(env.device.submit(a, &ja, sizeof(ja), &v) == kIOReturnSuccess);
    gNowNs += 200000000ull;
    env.hw.advanceFence(1, env.r[1].lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(a->used == 200000000ull);
    CHECK(b->used == 0ull);

    /* Now halt briefly to queue both A and B together (B waking from idle). */
    env.device.halt(true);
    CHECK(env.device.submit(a, &ja, sizeof(ja), &v) == kIOReturnSuccess); /* A2 */
    CHECK(env.device.submit(a, &ja, sizeof(ja), &v) == kIOReturnSuccess); /* A3 */
    CHECK(env.device.submit(b, &jb, sizeof(jb), &v) == kIOReturnSuccess); /* B1 (wakes from idle!) */
    CHECK(env.device.submit(b, &jb, sizeof(jb), &v) == kIOReturnSuccess); /* B2 */
    CHECK(env.device.submit(b, &jb, sizeof(jb), &v) == kIOReturnSuccess); /* B3 */

    /* B's virtual time caught up to 200 ms - 4 ms = 196 ms (NOT 0 ms -> no 200 ms hoarding!). */
    CHECK(b->used == 200000000ull - GpuScheduler::FairAheadNs);

    /* Unhalt with Desktop active (1 Rest in flight at a time) so we observe exact 1-by-1 pick order! */
    auto *p_ws = new GpuPage{};
    GpuConnection *ws = env.device.open(p_ws, p_ws, 2, "WindowServer", true);
    GpuBoCreated ibw{};
    CHECK(env.device.createBo(ws, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &ibw) == kIOReturnSuccess);
    GpuQueueCreated qw{};
    CHECK(env.device.createQueue(ws, &qw) == kIOReturnSuccess);
    Submit1Ib jw{{qw.handle, 1, 0, 0, 0}, {ibw.iova, 4, 0}};
    CHECK(env.device.submit(ws, &jw, sizeof(jw), &v) == kIOReturnSuccess);

    env.device.halt(false);
    env.device.retired();
    /* Keep WS job in flight (desktop_ == 1 -> strict 1 Rest at a time) so we observe exact 1-by-1 pick order! */

    /* First Rest job MUST be B1 (196 ms < 200 ms)! Run B1 for 10 ms -> B.used = 206 ms > A.used (200 ms). */
    gNowNs += 10000000ull;
    env.hw.advanceFence(1, env.r[1].lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_b->slots[qb.value_slot] == 1u);
    CHECK(p_a->slots[qa.value_slot] == 1u);
    CHECK(b->used == 206000000ull);

    /* Next Rest job MUST be A2 (200 ms < 206 ms) — proving B did NOT hoard 200 ms of idle credit! */
    gNowNs += 10000000ull;
    env.hw.advanceFence(1, env.r[1].lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_a->slots[qa.value_slot] == 2u);
    CHECK(p_b->slots[qb.value_slot] == 1u);

    /* Finish WS job and drain remaining Rest jobs cleanly. */
    env.hw.advanceFence(0, env.r[0].lastSubmitted());
    env.device.completed();
    env.device.retired();

    /* Drain remaining jobs cleanly. */
    for (int step = 0; step < 8 && env.device.running(); ++step) {
        gNowNs += 10000000ull;
        env.hw.advanceFence(1, env.r[1].lastSubmitted());
        env.device.completed();
        env.device.retired();
    }
    CHECK(p_a->slots[qa.value_slot] == 3u && p_b->slots[qb.value_slot] == 3u);

    env.device.close(a); env.device.forget(a);
    env.device.close(b); env.device.forget(b);
    env.device.close(ws); env.device.forget(ws);
    drainHostCalls();
    printf("  [2/6] idle catch-up 4 ms bound & anti-hoarding PASS\n");
}

/* ---- Test 3: Single-lane-per-owner (Turnip single visibility stream invariant) ---- */
static void testNeverInterruptOwnJobs()
{
    gNowNs = 30000000000ull;
    DeviceEnv env;
    env.init2Ring();
    env.addSurface(501u);

    auto *p_app = new GpuPage{};
    auto *p_ws = new GpuPage{};
    GpuConnection *app = env.device.open(p_app, p_app, 3001, "TurnipApp", false);
    GpuConnection *ws = env.device.open(p_ws, p_ws, 2, "WindowServer", true);
    GpuBoCreated iba{}, ibw{}, sa{}, sw{};
    CHECK(env.device.createBo(app, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &iba) == kIOReturnSuccess);
    CHECK(env.device.createBo(ws, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &ibw) == kIOReturnSuccess);
    CHECK(env.device.createBo(app, nullptr, {501u, 0, GpuBoSurface, 0}, &sa) == kIOReturnSuccess);
    CHECK(env.device.createBo(ws, nullptr, {501u, 0, GpuBoSurface, 0}, &sw) == kIOReturnSuccess);
    drainHostCalls();

    GpuQueueCreated q1{}, q2{}, qw{};
    CHECK(env.device.createQueue(app, &q1) == kIOReturnSuccess);
    CHECK(env.device.createQueue(app, &q2) == kIOReturnSuccess);
    CHECK(env.device.createQueue(ws, &qw) == kIOReturnSuccess);

    /* App has Job 1 on Q1 currently running on Low (lane 1). */
    Submit1Ib app_q1{{q1.handle, 1, 0, 0, 0}, {iba.iova, 4, 0}};
    uint64_t v1 = 0, v2 = 0, vw = 0;
    CHECK(env.device.submit(app, &app_q1, sizeof(app_q1), &v1) == kIOReturnSuccess);
    CHECK(env.r[1].submissions() == 1u && env.r[0].submissions() == 0u);
    CHECK(app->on_lane[1] == 1u && app->on_lane[0] == 0u);

    /* Now App submits Job 2 on a SEPARATE queue Q2 writing Surface 501, and WS submits a read of 501.
     * Hold scheduler briefly so hurry() promotes App Q2 to Before (wants High). */
    env.device.halt(true);
    Submit1Ib1Surf app_q2{{q2.handle, 1, 1, 0, 0}, {iba.iova, 4, 0}, {sa.handle, GpuSurfaceWrite, 0}};
    Submit1Ib1Surf ws_rd{{qw.handle, 1, 1, 0, 0}, {ibw.iova, 4, 0}, {sw.handle, GpuSurfaceRead, 0}};
    CHECK(env.device.submit(app, &app_q2, sizeof(app_q2), &v2) == kIOReturnSuccess);
    CHECK(env.device.submit(ws, &ws_rd, sizeof(ws_rd), &vw) == kIOReturnSuccess);
    env.device.halt(false);
    env.device.retired();

    /* CRITICAL INVARIANT: App Q2 MUST NOT emit onto High (lane 0) while App Q1 is still on Low (lane 1)! */
    CHECK(env.r[0].submissions() == 0u);
    CHECK(app->on_lane[0] == 0u && app->on_lane[1] == 1u);

    /* Once App Q1 finishes on Low, App Q2 (promoted to Before) AND WS immediately emit onto High! */
    env.hw.advanceFence(1, env.r[1].lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(app->on_lane[1] == 0u);
    CHECK(env.r[0].submissions() == 2u); /* App Q2 + WS */
    CHECK(app->on_lane[0] == 1u);

    env.hw.advanceFence(0, env.r[0].lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_app->slots[q1.value_slot] == v1);
    CHECK(p_app->slots[q2.value_slot] == v2);
    CHECK(p_ws->slots[qw.value_slot] == vw);

    env.device.close(app); env.device.forget(app);
    env.device.close(ws); env.device.forget(ws);
    drainHostCalls();
    printf("  [3/6] single-lane-per-owner (Turnip visibility stream) PASS\n");
}

/* ---- Test 4: 1-second empty-job probe (long yielding job survives 20 s; non-yielding > 5 s hung) ---- */
static void testOneSecondProbe()
{
    gNowNs = 40000000000ull;
    DeviceEnv env;
    env.init2Ring();

    auto *p_app = new GpuPage{};
    GpuConnection *app = env.device.open(p_app, p_app, 4001, "LongCompute", false);
    GpuBoCreated iba{};
    CHECK(env.device.createBo(app, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &iba) == kIOReturnSuccess);
    GpuQueueCreated qa{};
    CHECK(env.device.createQueue(app, &qa) == kIOReturnSuccess);
    Submit1Ib ja{{qa.handle, 1, 0, 0, 0}, {iba.iova, 4, 0}};

    /* 4a. Healthy 20-second yielding compute job alone on Low: survives 20 consecutive 1 s probes! */
    uint64_t v1 = 0;
    CHECK(env.device.submit(app, &ja, sizeof(ja), &v1) == kIOReturnSuccess);
    if (env.rings.inFlight()) env.device.preemptCompleted();
    CHECK(env.rings.current() == MuyuGpuTurnipRings::Low);
    const uint32_t hi_start = env.r[0].submissions();

    /* Tick 1 at +1 s stamps ticked; Ticks 2..20 inject CP_NOP probes and job yields every time! */
    for (int sec = 1; sec <= 20; ++sec) {
        gNowNs += 1000000000ull;
        env.device.tick();
        drainHostCalls();
        if (env.rings.inFlight()) env.device.preemptCompleted();
        CHECK(env.ring_failed_count == 0u);
        if (env.r[0].submissions() > hi_start && env.hw.fence(0) != env.r[0].lastSubmitted()) {
            /* Job yields within 50 ms -> High executes CP_NOP probe -> switches back to Low! */
            gNowNs += 50000000ull;
            env.hw.advanceFence(0, env.r[0].lastSubmitted());
            env.device.completed();
            env.device.retired();
            if (env.rings.inFlight()) env.device.preemptCompleted();
            CHECK(env.rings.current() == MuyuGpuTurnipRings::Low);
        }
    }
    CHECK(env.r[0].submissions() >= hi_start + 10u); /* probed repeatedly */
    CHECK(env.ring_failed_count == 0u);              /* ZERO false hang kills over 20 s! */
    env.hw.advanceFence(1, env.r[1].lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_app->slots[qa.value_slot] == v1 && p_app->slots[qa.fault_slot] == 0u);

    /* 4b. Genuinely non-yielding hung job (> 5 s) while shading: survives < 5 s, caught at >= 5 s! */
    uint64_t v2 = 0;
    CHECK(env.device.submit(app, &ja, sizeof(ja), &v2) == kIOReturnSuccess);
    if (env.rings.inFlight()) env.device.preemptCompleted();
    CHECK(env.rings.current() == MuyuGpuTurnipRings::Low);
    env.hw.auto_finish_switch = false; /* refuses to yield to CP_NOP probe! */
    env.hw.rbbm_status = MuyuGpuTurnipRings::kRbbmStatusGpuBusyIgnAhbCp;

    const uint32_t hi_before_hung = env.r[0].submissions();
    gNowNs += 1000000000ull; env.device.tick(); drainHostCalls(); /* stamps ticked */
    CHECK(env.r[0].submissions() == hi_before_hung);
    gNowNs += 1000000000ull; env.device.tick(); drainHostCalls(); /* emits 1 CP_NOP probe on High */
    CHECK(env.r[0].submissions() == hi_before_hung + 1u);
    CHECK(env.ring_failed_count == 0u);

    /* Ticks at +1s, +2s, +3s, +4s after probe: still < 5 s -> NO hang yet, NO duplicate probe spam! */
    for (int s = 1; s <= 4; ++s) {
        gNowNs += 1000000000ull;
        env.device.tick();
        drainHostCalls();
        CHECK(env.r[0].submissions() == hi_before_hung + 1u);
        CHECK(env.ring_failed_count == 0u);
    }

    /* Past 5 s (> SwitchTimeoutUs / ProbeTimeoutNs): non-yielding hang declared! */
    gNowNs += 1001000000ull;
    env.device.tick();
    drainHostCalls();
    CHECK(env.ring_failed_count == 1u);
    CHECK(env.rings.lastTimeoutShading() == true);

    /* Recover and verify culprit skipped. */
    env.device.halt(true);
    GpuScheduler::Replay rep{};
    CHECK(env.device.rewind(true, &rep) == 1u);
    const uint32_t seq = env.device.lastSubmitted();
    env.hw.auto_finish_switch = true;
    env.hw.loaded_ring = 0;
    CHECK(env.r[0].restart(seq) == kIOReturnSuccess);
    CHECK(env.rings.restart(seq) == kIOReturnSuccess);
    env.device.halt(false);
    env.device.retired();
    CHECK(p_app->slots[qa.fault_slot] == v2);

    /* 4c. Direct GpuScheduler::ProbeTimeoutNs (5 s) check even when preempt_.turn returns Success. */
    {
        struct PassivePreempt {
            static IOReturn turn(void *, bool, bool) { return kIOReturnSuccess; }
            static bool complete(void *, bool, bool) { return false; }
            static unsigned cur(void *) { return GpuScheduler::Low; }
        };
        FakeHw hw2{};
        NativeAdrenoRing rhi, rlo;
        NativeAdrenoRingIo rio{&hw2, FakeHw::wr32, FakeHw::rd32, FakeHw::bar, nullptr, nullptr};
        NativeAdrenoRingCache rcache{nullptr, FakeHw::cacheOp, FakeHw::cacheAcq};
        CHECK(rhi.attach(&rio, &rcache, hw2.ring_buf[0], sizeof(hw2.ring_buf[0]), 0x200000ull,
                         hw2.memptrs[0], sizeof(hw2.memptrs[0]), 0x300000ull) == kIOReturnSuccess);
        CHECK(rlo.attachSecondary(&rio, &rcache, hw2.ring_buf[1], sizeof(hw2.ring_buf[1]), 0x30000000ull,
                                  hw2.memptrs[1], sizeof(hw2.memptrs[1]), 0x30008000ull) == kIOReturnSuccess);
        GpuScheduler sched;
        GpuPreemptOps pops{nullptr, PassivePreempt::turn, PassivePreempt::complete, PassivePreempt::cur};
        CHECK(sched.init(&rhi, &rlo, &pops));

        auto *tl = new GpuTimeline();
        void *jm = calloc(1, GpuJob::bytes(1, 0, 0, 0));
        auto *job = new (jm) GpuJob();
        job->ibs = 1; job->queue = tl; job->value = 1; job->rank = GpuJob::Rest;
        job->ib()[0] = {0x40000000ull, 4u, 0u};
        sched.add(job);
        bool placed = false;
        CHECK(sched.place(&placed) == kIOReturnSuccess && placed);

        CHECK(sched.tick()); /* tick 1: stamp */
        CHECK(sched.tick()); /* tick 2: probe submitted */
        gNowNs += 4000000000ull;
        CHECK(sched.tick()); /* 4 s < 5 s: still healthy */
        gNowNs += 1500000000ull;
        CHECK(!sched.tick()); /* 5.5 s >= 5 s ProbeTimeoutNs: declared hung! */

        hw2.advanceFence(1, job->seq);
        CHECK(sched.complete());
        GpuJob *done = sched.takeDone();
        CHECK(done == job);
        done->~GpuJob();
        free(done);
        tl->release();
    }

    env.device.close(app); env.device.forget(app);
    drainHostCalls();
    printf("  [4/6] 1-second empty-job probe (20 s yielding alive, > 5 s non-yielding hung) PASS\n");
}

/* ---- Test 5: First-strike no-blame for non-shader hangs ---- */
static void testFirstStrikeNoBlame()
{
    gNowNs = 50000000000ull;
    DeviceEnv env;
    env.init2Ring();

    auto *p_a = new GpuPage{};
    auto *p_b = new GpuPage{};
    GpuConnection *app_a = env.device.open(p_a, p_a, 5001, "AppA", false);
    GpuConnection *app_b = env.device.open(p_b, p_b, 5002, "InnocentB", false);
    GpuBoCreated iba{}, ibb{};
    CHECK(env.device.createBo(app_a, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &iba) == kIOReturnSuccess);
    CHECK(env.device.createBo(app_b, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &ibb) == kIOReturnSuccess);
    GpuQueueCreated qa{}, qb{};
    CHECK(env.device.createQueue(app_a, &qa) == kIOReturnSuccess);
    CHECK(env.device.createQueue(app_b, &qb) == kIOReturnSuccess);

    Submit1Ib ja{{qa.handle, 1, 0, 0, 0}, {iba.iova, 4, 0}};
    Submit1Ib jb{{qb.handle, 1, 0, 0, 0}, {ibb.iova, 4, 0}};
    uint64_t va1 = 0, vb1 = 0;
    CHECK(env.device.submit(app_a, &ja, sizeof(ja), &va1) == kIOReturnSuccess);
    CHECK(env.device.submit(app_b, &jb, sizeof(jb), &vb1) == kIOReturnSuccess);

    /* 1st non-shader hang (blame=false): NOBODY blamed, hangs stays 0, both replay cleanly! */
    env.device.halt(true);
    GpuScheduler::Replay rep{};
    CHECK(env.device.rewind(false, &rep) == 0u);
    CHECK(rep.others == 2u);
    CHECK(app_a->hangs == 0u && app_b->hangs == 0u);
    uint32_t seq = env.device.lastSubmitted();
    env.hw.loaded_ring = 0;
    CHECK(env.r[0].restart(seq) == kIOReturnSuccess);
    CHECK(env.rings.restart(seq) == kIOReturnSuccess);
    env.device.halt(false);
    env.device.retired();

    /* If transient fault is gone, both jobs finish with ZERO faults! */
    env.hw.advanceFence(1, env.r[1].lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_a->slots[qa.value_slot] == va1 && p_a->slots[qa.fault_slot] == 0u);
    CHECK(p_b->slots[qb.value_slot] == vb1 && p_b->slots[qb.fault_slot] == 0u);

    /* Now test repeat offender: SAME job hangs TWICE with blame=false -> 2nd strike blames AppA,
     * while innocent bystander AppB STILL completes cleanly with fault_slot == 0! */
    uint64_t va2 = 0, vb2 = 0;
    CHECK(env.device.submit(app_a, &ja, sizeof(ja), &va2) == kIOReturnSuccess);
    CHECK(env.device.submit(app_b, &jb, sizeof(jb), &vb2) == kIOReturnSuccess);

    /* Strike 1 (blame=false): sets stood=true, replays both. */
    env.device.halt(true);
    CHECK(env.device.rewind(false, &rep) == 0u);
    CHECK(app_a->hangs == 0u);
    seq = env.device.lastSubmitted();
    env.hw.loaded_ring = 0;
    CHECK(env.r[0].restart(seq) == kIOReturnSuccess);
    CHECK(env.rings.restart(seq) == kIOReturnSuccess);
    env.device.halt(false);
    env.device.retired();

    /* Strike 2 (blame=false) on the SAME job (stood==true): blames AppA, replays innocent AppB! */
    env.device.halt(true);
    CHECK(env.device.rewind(false, &rep) == 1u);
    CHECK(app_a->hangs == 1u && app_b->hangs == 0u);
    CHECK(rep.others == 1u);
    seq = env.device.lastSubmitted();
    env.hw.loaded_ring = 0;
    CHECK(env.r[0].restart(seq) == kIOReturnSuccess);
    CHECK(env.rings.restart(seq) == kIOReturnSuccess);
    env.device.halt(false);
    env.device.retired();

    env.hw.advanceFence(1, env.r[1].lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_a->slots[qa.value_slot] == va2 && p_a->slots[qa.fault_slot] == va2);
    CHECK(p_b->slots[qb.value_slot] == vb2 && p_b->slots[qb.fault_slot] == 0u);

    env.device.close(app_a); env.device.forget(app_a);
    env.device.close(app_b); env.device.forget(app_b);
    drainHostCalls();
    printf("  [5/6] first-strike no-blame & repeat-offender isolation PASS\n");
}

/* ---- Test 6: 4-ring N-lane fair-share readiness (Desktop=0 + 3 App rings 1..3) ---- */
static void testFourRingReadiness()
{
    gNowNs = 60000000000ull;

    struct Fake4RingCtrl {
        unsigned current = 0;
        uint32_t last_busy_mask = 0;
        uint32_t turn_calls = 0;
        uint32_t enter_calls = 0;
        uint64_t lane_used_val[4] = {};

        static IOReturn onTurnLanes(void *c, uint32_t mask)
        {
            auto *ctrl = static_cast<Fake4RingCtrl *>(c);
            ctrl->last_busy_mask = mask;
            ++ctrl->turn_calls;
            /* Desktop (bit 0) first; else lowest-used busy app ring. */
            if (mask & 1u) {
                ctrl->current = 0;
            } else {
                unsigned pick = ctrl->current;
                bool found = false;
                for (unsigned l = 1; l < 4; ++l) {
                    if (!(mask & (1u << l))) continue;
                    if (!found || ctrl->lane_used_val[l] < ctrl->lane_used_val[pick]) {
                        pick = l;
                        found = true;
                    }
                }
                if (found) ctrl->current = pick;
            }
            return kIOReturnSuccess;
        }
        static bool onCompleteLanes(void *c, uint32_t mask)
        {
            return onTurnLanes(c, mask) == kIOReturnSuccess;
        }
        static unsigned onCurrent(void *c) { return static_cast<Fake4RingCtrl *>(c)->current; }
        static void onEnter(void *c, unsigned lane, uint64_t used)
        {
            auto *ctrl = static_cast<Fake4RingCtrl *>(c);
            ++ctrl->enter_calls;
            ctrl->lane_used_val[lane] = used;
        }
        static uint64_t onUsed(void *c, unsigned lane)
        {
            return static_cast<Fake4RingCtrl *>(c)->lane_used_val[lane];
        }
    } ctrl;

    DeviceEnv env;
    DeviceEnv::gActive = &env;
    NativeAdrenoRingIo rio{&env.hw, FakeHw::wr32, FakeHw::rd32, FakeHw::bar, nullptr, nullptr};
    NativeAdrenoRingCache rcache{nullptr, FakeHw::cacheOp, FakeHw::cacheAcq};
    CHECK(env.r[0].attach(&rio, &rcache, env.hw.ring_buf[0], sizeof(env.hw.ring_buf[0]), 0x200000ull,
                          env.hw.memptrs[0], sizeof(env.hw.memptrs[0]), 0x300000ull) == kIOReturnSuccess);
    for (unsigned l = 1; l < 4; ++l) {
        CHECK(env.r[l].attachSecondary(&rio, &rcache, env.hw.ring_buf[l], sizeof(env.hw.ring_buf[l]),
                                       0x30000000ull + uint64_t(l) * 0x100000ull,
                                       env.hw.memptrs[l], sizeof(env.hw.memptrs[l]),
                                       0x30008000ull + uint64_t(l) * 0x8000ull) == kIOReturnSuccess);
    }

    env.smmu_io = ArmSmmu4KIo{nullptr, 0x40000u, DeviceEnv::smmuRd32, DeviceEnv::smmuRd64,
                              DeviceEnv::smmuWr32, DeviceEnv::smmuWr64, DeviceEnv::smmuBar};
    GpuSpaceConfig sc{39u, 40u, 1ull << 39, 0x100000000ull, 1ull << 39, true};
    uint64_t root = 0;
    CHECK(env.space.prepare(sc, &root) == kIOReturnSuccess);
    GpuSmmuBinding bind{{nullptr, &env.smmu_io, DeviceEnv::smmuVerify, DeviceEnv::smmuFault}, 0u, 2u, 0x10000u};
    CHECK(env.space.attach(bind) == kIOReturnSuccess);

    NativeAdrenoRing *ring_ptrs[4] = {&env.r[0], &env.r[1], &env.r[2], &env.r[3]};
    GpuDeviceConfig dc{};
    dc.ring = &env.r[0];
    dc.extra_rings = ring_ptrs;
    dc.ring_count = 4u;
    dc.preempt = {&ctrl, nullptr, nullptr, Fake4RingCtrl::onCurrent,
                  Fake4RingCtrl::onTurnLanes, Fake4RingCtrl::onCompleteLanes,
                  Fake4RingCtrl::onEnter, Fake4RingCtrl::onUsed};
    dc.space = &env.space;
    dc.info.budget_bytes = 256ull << 20;
    dc.info.flags = GpuInfoCached;
    dc.output_bits = 40u;
    dc.render_reserve = 32ull << 20;
    dc.surface_coherent = true;
    dc.services = {&env, DeviceEnv::svcAcq, DeviceEnv::svcRel, DeviceEnv::svcAwake,
                   DeviceEnv::svcPlaced, DeviceEnv::svcPolled, DeviceEnv::svcFail, DeviceEnv::svcLog,
                   DeviceEnv::svcSurface, DeviceEnv::svcWatch, DeviceEnv::svcWritten, DeviceEnv::svcDone,
                   DeviceEnv::svcMap, DeviceEnv::svcUnmap, DeviceEnv::svcPageDone};
    CHECK(env.device.start(dc) == kIOReturnSuccess);

    /* Open 5 competing clients + WindowServer on 4 rings (Desktop + 3 App rings). */
    GpuPage *pages[5] = {};
    GpuConnection *clients[5] = {};
    GpuBoCreated ibs[5] = {};
    GpuQueueCreated qs[5] = {};
    for (int i = 0; i < 5; ++i) {
        pages[i] = new GpuPage{};
        char name[16];
        snprintf(name, sizeof name, "App%d", i);
        clients[i] = env.device.open(pages[i], pages[i], 6000 + i, name, false);
        CHECK(env.device.createBo(clients[i], nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &ibs[i]) == kIOReturnSuccess);
        CHECK(env.device.createQueue(clients[i], &qs[i]) == kIOReturnSuccess);
    }
    auto *p_ws = new GpuPage{};
    GpuConnection *ws = env.device.open(p_ws, p_ws, 2, "WindowServer", true);
    GpuBoCreated ibw{};
    CHECK(env.device.createBo(ws, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &ibw) == kIOReturnSuccess);
    GpuQueueCreated qw{};
    CHECK(env.device.createQueue(ws, &qw) == kIOReturnSuccess);

    /* Halt, queue 2 jobs per client across 5 clients + 1 Desktop job, then unhalt. */
    env.device.halt(true);
    for (int i = 0; i < 5; ++i) {
        Submit1Ib j{{qs[i].handle, 1, 0, 0, 0}, {ibs[i].iova, 4, 0}};
        uint64_t v = 0;
        CHECK(env.device.submit(clients[i], &j, sizeof(j), &v) == kIOReturnSuccess);
        CHECK(env.device.submit(clients[i], &j, sizeof(j), &v) == kIOReturnSuccess);
    }
    Submit1Ib jw{{qw.handle, 1, 0, 0, 0}, {ibw.iova, 4, 0}};
    uint64_t vw = 0;
    CHECK(env.device.submit(ws, &jw, sizeof(jw), &vw) == kIOReturnSuccess);

    env.device.halt(false);
    env.device.retired();

    /* Desktop took lane 0; exactly 3 clients took lanes 1, 2, 3 (1 job each — stopping before depth 2
     * because clients 3 and 4 wait for a FreeLane!), and NO client occupies two lanes! */
    CHECK(env.r[0].submissions() == 1u);
    CHECK(env.r[1].submissions() == 1u && env.r[2].submissions() == 1u && env.r[3].submissions() == 1u);
    CHECK(ctrl.enter_calls == 3u);
    CHECK(ctrl.last_busy_mask == 0x0fu);
    for (int i = 0; i < 5; ++i) {
        unsigned lanes_held = 0;
        for (unsigned l = 0; l < 4; ++l) lanes_held += (clients[i]->on_lane[l] > 0u) ? 1u : 0u;
        CHECK(lanes_held <= 1u);
    }

    /* Finish Desktop + lanes 1..3 -> clients 3 and 4 immediately enter freed app lanes! */
    for (unsigned l = 0; l < 4; ++l) {
        if (l >= 1) ctrl.lane_used_val[l] += 10000000ull; /* 10 ms each */
        env.hw.advanceFence(l, env.r[l].lastSubmitted());
    }
    env.device.completed();
    env.device.retired();
    CHECK(p_ws->slots[qw.value_slot] == vw);
    CHECK(ctrl.enter_calls >= 5u); /* waiting clients 3 and 4 rotated onto freed app lanes! */

    /* Drain all remaining jobs across all 4 rings. */
    for (int step = 0; step < 16 && env.device.running(); ++step) {
        for (unsigned l = 0; l < 4; ++l) {
            if (l >= 1) ctrl.lane_used_val[l] += 5000000ull;
            env.hw.advanceFence(l, env.r[l].lastSubmitted());
        }
        env.device.completed();
        env.device.retired();
    }
    CHECK(!env.device.running());
    for (int i = 0; i < 5; ++i) CHECK(pages[i]->slots[qs[i].value_slot] == 2u);

    /* 4-ring rewind: blame active lane (lane 2) while lanes 0, 1, 3 replay cleanly! */
    env.device.halt(true);
    for (int i = 0; i < 3; ++i) {
        Submit1Ib j{{qs[i].handle, 1, 0, 0, 0}, {ibs[i].iova, 4, 0}};
        uint64_t v = 0;
        CHECK(env.device.submit(clients[i], &j, sizeof(j), &v) == kIOReturnSuccess);
    }
    CHECK(env.device.submit(ws, &jw, sizeof(jw), &vw) == kIOReturnSuccess);
    env.device.halt(false);
    env.device.retired();
    ctrl.current = 2u; /* lane 2 hung */
    env.device.halt(true);
    GpuScheduler::Replay rep{};
    CHECK(env.device.rewind(true, &rep) == 1u);
    CHECK(rep.others == 3u); /* Desktop + other 2 app lanes all replay cleanly! */
    const uint32_t seq = env.device.lastSubmitted();
    CHECK(env.r[0].restart(seq) == kIOReturnSuccess);
    for (unsigned l = 1; l < 4; ++l) CHECK(env.r[l].restartSecondary(seq) == kIOReturnSuccess);
    env.device.halt(false);
    env.device.retired();
    for (unsigned l = 0; l < 4; ++l) env.hw.advanceFence(l, env.r[l].lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_ws->slots[qw.value_slot] == vw && p_ws->slots[qw.fault_slot] == 0u);

    for (int i = 0; i < 5; ++i) { env.device.close(clients[i]); env.device.forget(clients[i]); }
    env.device.close(ws); env.device.forget(ws);
    drainHostCalls();
    printf("  [6/6] 4-ring (Desktop + 3 App rings) fair-share, FreeLane rotation & rewind PASS\n");
}

int main()
{
    testVirtualTimeFairShare();
    testIdleCatchUpBound();
    testNeverInterruptOwnJobs();
    testOneSecondProbe();
    testFirstStrikeNoBlame();
    testFourRingReadiness();
    for (A830Call *c : gCalls) delete c;
    gCalls.clear();
    printf("PASS: gpu_fairshare_probe_host (all 6 Track 6A suites passed under ASan+UBSan)\n");
    return 0;
}
