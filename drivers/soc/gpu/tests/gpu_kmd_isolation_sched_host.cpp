/* SPDX-License-Identifier: MIT */
/* Host unit tests (ASan + UBSan) for Wave Z54 Track 1 GPU KMD Isolation & Scheduling:
 *  1. Queue-level hang isolation (2ae812f9 + 4cd6dacb), sibling queue survival,
 *     GpuJob::waitCount() surface write ordering, MaxHangs=3 revocation (never render_server)
 *  2. Deferred client-exit recovery (757a6e4c: alone-on-ring gate) & tick() dual-ring CP_NOP probe
 *  3. Desktop protection window (bcaafbf0: desktop_ count + finish() desktop_at_ + in_turn RR)
 *     & PR #571 exact zero-leeway wakeup for kernel waitSurface() deadlines
 *  4. Shaded preemption switch timeout (SwitchTimeoutUs=5s vs IdleSwitchTimeoutUs=100ms, 1ms nudge)
 *     & MuyuGpuTurnipWatchdog (CP_RB_RPTR/IB1/BV/RBBM_STATUS shading progress & blame rules)
 *  5. keptLocked() render_reserve budget accounting (6b597dda) & info() budget reporting
 *  6. 1 MiB NULL zero-page guard [0x0, 0x100000) via GpuSpace::fill() & clearCb0Fault() power guards (12d6a760)
 *  7. OpenGL GpuWindows backend (9d17169d) & frozen ABI contract (GpuWindowOpenType=0x20,
 *     selectors 16/17, 10/14/15 aliases untouched, gap 10..15 rejected)
 *  8. A735 gpu-core-count==3, machdep.muyu_gpu_max_mhz / LPM cap, Turnip DCVS rejected-vote
 *     suppression, and GPB_GCC_PLL_VOTE atomic CAS lock */
#define MUYU_GPU_CORE_HOST_TEST 1
#define MUYU_GPU_HOST_TEST_EXACT_WAIT 1
#include <assert.h>
#include <atomic>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <vector>

#include "AdrenoPM4.h"
#include "ArmSmmu4K.h"
#include "ArmSmmu4KPaged.h"
#include "ArmSmmu4KProgram.h"
#include "GpuDevice.h"
#include "GpuMemory.h"
#include "GpuPowerBoard.h"
#include "GpuScheduler.h"
#include "GpuSpace.h"
#include "GpuWindows.h"
#include "IOKit/IOBufferMemoryDescriptor.h"
#include "IOKit/IOLib.h"
#include "MuyuGpuGovernor.h"
#include "MuyuGpuSuspend.h"
#include "MuyuGpuTurnipBridge.h"
#include "MuyuGpuTurnipRings.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoPreempt.h"
#include "NativeAdrenoRing.h"

extern "C" {
volatile uint32_t native_adreno_diag = 0u;
}

/* ---- Deterministic host stubs ---- */

task_t kernel_task = nullptr;
static uint64_t gNowNs = 1000000000ull; /* 1 s */
static bool gLastAssertWaitExact = false;
static uint32_t gAssertWaitCount = 0u;
static bool gAdvanceOnBlock = false;

uint64_t a830Now(void) { return gNowNs; }
uint64_t a830NsToAbs(uint64_t ns) { return ns; }
uint64_t a830AbsToNs(uint64_t abs) { return abs; }
int a830AssertWait(void *, uint64_t, bool) { return A830WaitAwakened; }
int a830AssertWait(void *, uint64_t, bool, bool exact)
{
    gLastAssertWaitExact = exact;
    ++gAssertWaitCount;
    return gAdvanceOnBlock ? A830WaitWaiting : A830WaitAwakened;
}
int a830Block(void)
{
    if (gAdvanceOnBlock) gNowNs += 50000000ull;
    return A830WaitTimedOut;
}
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
        fprintf(stderr, "FAIL gpu_kmd_isolation_sched_host line %d: %s\n", line, msg);
        exit(1);
    }
}
#define CHECK(expr) checkEq((expr), #expr, __LINE__)

/* ---- Fake Dual-Ring + Preempt Hardware ---- */

struct FakeDualHw {
    alignas(4096) uint32_t ring_buf[2][8192] = {};
    alignas(4096) uint32_t memptrs[2][1024] = {};
    alignas(4096) uint8_t record[2][4096] = {};
    alignas(4096) uint8_t smmu[2][4096] = {};
    uint32_t cntl = 0;
    uint32_t rbbm_status = 0;
    uint32_t hw_rptr = 0;
    uint32_t hw_wptr = 0;
    uint32_t loaded_ring = 0;
    uint32_t gmu_keepalive = 0;
    bool auto_finish_switch = false;

    static int wr32(void *c, uint32_t reg, uint32_t val)
    {
        auto *hw = static_cast<FakeDualHw *>(c);
        if (reg == 0x0807) {
            hw->hw_wptr = val;
            hw->hw_rptr = val;
            hw->memptrs[hw->loaded_ring][0] = val;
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
        auto *hw = static_cast<FakeDualHw *>(c);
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
        auto *hw = static_cast<FakeDualHw *>(c);
        if (off == 0x1f8c4u) hw->gmu_keepalive = val;
        return 0;
    }
    static int gmuRd(void *, uint32_t off, uint32_t *val)
    {
        *val = (off == 0x23b10u) ? 0u : 0u;
        return 0;
    }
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
};

struct FakeSurfaceObj {
    uint32_t id = 0;
    HostMemDesc *mem = nullptr;
    uint32_t written_marks = 0;
    uint32_t refs = 1;
};

struct DualDeviceEnv {
    FakeDualHw hw;
    NativeAdrenoRing r0, r1;
    MuyuGpuTurnipRings rings;
    ArmSmmu4KIo smmu_io{};
    GpuSpace space;
    GpuDevice device;
    uint32_t ring_failed_count = 0;
    uint32_t log_count = 0;
    std::vector<FakeSurfaceObj *> surfaces;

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
    static void svcFail(void *c) { ++static_cast<DualDeviceEnv *>(c)->ring_failed_count; }
    static void svcLog(const char *) {}
    static bool svcSurface(void *c, void *, uint32_t id, void **surf, IOMemoryDescriptor **mem, uint64_t *off, uint64_t *bytes)
    {
        auto *env = static_cast<DualDeviceEnv *>(c);
        for (FakeSurfaceObj *s : env->surfaces) {
            if (s->id == id) {
                ++s->refs;
                *surf = s;
                *mem = s->mem;
                *off = 0;
                *bytes = s->mem->len;
                return true;
            }
        }
        return false;
    }
    static bool svcSurfaceThunk(void *task, uint32_t id, void **surf, IOMemoryDescriptor **mem, uint64_t *off, uint64_t *bytes)
    {
        return svcSurface(gActiveEnv, task, id, surf, mem, off, bytes);
    }
    static void *svcWatch(void *s) { return s; }
    static void svcWritten(void *w) { ++static_cast<FakeSurfaceObj *>(w)->written_marks; }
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

    static DualDeviceEnv *gActiveEnv;

    FakeSurfaceObj *addSurface(uint32_t id, size_t bytes = 16384u)
    {
        auto *s = new FakeSurfaceObj{id, new HostMemDesc(bytes, 16384u), 0, 1};
        surfaces.push_back(s);
        return s;
    }

    void init(uint64_t budget = 256ull << 20, uint64_t reserve = 32ull << 20, bool dual = true)
    {
        gActiveEnv = this;
        NativeAdrenoRingIo rio{&hw, FakeDualHw::wr32, FakeDualHw::rd32, FakeDualHw::bar, nullptr, nullptr};
        NativeAdrenoRingCache rcache{nullptr, FakeDualHw::cacheOp, FakeDualHw::cacheAcq};
        CHECK(r0.attach(&rio, &rcache, hw.ring_buf[0], sizeof(hw.ring_buf[0]), 0x200000ull,
                        hw.memptrs[0], sizeof(hw.memptrs[0]), 0x300000ull) == kIOReturnSuccess);
        if (dual) {
            CHECK(r1.attachSecondary(&rio, &rcache, hw.ring_buf[1], sizeof(hw.ring_buf[1]), 0x30000000ull,
                                     hw.memptrs[1], sizeof(hw.memptrs[1]), 0x30008000ull) == kIOReturnSuccess);
            CHECK(r0.setPreempt(0x10000000ull, 0x20000000ull, 0x300008ull) == kIOReturnSuccess);
            CHECK(r1.setPreempt(0x10600000ull, 0x20001000ull, 0x30008008ull) == kIOReturnSuccess);
            MuyuGpuTurnipRingsConfig rcfg{};
            rcfg.ring[0] = &r0; rcfg.ring[1] = &r1;
            rcfg.io = {&hw, FakeDualHw::wr32, FakeDualHw::rd32, FakeDualHw::bar, &hw, FakeDualHw::gmuWr, FakeDualHw::gmuRd};
            rcfg.pages = {{0x10000000ull, 0x10600000ull}, {0x20000000ull, 0x20001000ull},
                          {hw.record[0], hw.record[1]}, {hw.smmu[0], hw.smmu[1]}};
            rcfg.ttbr0 = 0x200000000ull | (2ull << 48);
            rcfg.asid = 2u;
            rcfg.now_us = FakeDualHw::nowUs;
            CHECK(rings.init(rcfg) == kIOReturnSuccess);
        }

        smmu_io = ArmSmmu4KIo{nullptr, 0x40000u, smmuRd32, smmuRd64, smmuWr32, smmuWr64, smmuBar};
        GpuSpaceConfig sc{39u, 40u, 1ull << 39, 0x100000000ull, 1ull << 39, true};
        uint64_t root = 0;
        CHECK(space.prepare(sc, &root) == kIOReturnSuccess);
        GpuSmmuBinding bind{{nullptr, &smmu_io, smmuVerify, smmuFault}, 0u, 2u, 0x10000u};
        CHECK(space.attach(bind) == kIOReturnSuccess);

        GpuDeviceConfig dc{};
        dc.ring = &r0;
        dc.low_ring = dual ? &r1 : nullptr;
        if (dual) dc.preempt = rings.ops();
        dc.space = &space;
        dc.info.budget_bytes = budget;
        dc.info.flags = GpuInfoCached;
        dc.output_bits = 40u;
        dc.render_reserve = reserve;
        dc.surface_coherent = true;
        dc.services = {this, svcAcq, svcRel, svcAwake, svcPlaced, svcPolled, svcFail, svcLog,
                       svcSurfaceThunk, svcWatch, svcWritten, svcDone, svcMap, svcUnmap, svcPageDone};
        CHECK(device.start(dc) == kIOReturnSuccess);
    }

    ~DualDeviceEnv()
    {
        for (FakeSurfaceObj *s : surfaces) {
            if (--s->refs == 0) { s->mem->release(); delete s; }
        }
    }
};
DualDeviceEnv *DualDeviceEnv::gActiveEnv = nullptr;

struct Submit1Ib { GpuSubmit hdr; GpuIb ib; };
struct Submit1Ib1Surf { GpuSubmit hdr; GpuIb ib; GpuSurfaceUse surf; };
struct Submit1Ib1Wait { GpuSubmit hdr; GpuIb ib; GpuPoint wait; };

/* ---- Test 1: Queue-level hang isolation, waitCount() surface ordering, MaxHangs=3 revocation ---- */
static void testQueueHangIsolationAndWaitCount()
{
    DualDeviceEnv env;
    env.init(256ull << 20, 32ull << 20, true);
    env.hw.auto_finish_switch = true;
    auto *surf = env.addSurface(77u);
    (void)surf;

    auto *p_app = new GpuPage{};
    auto *p_other = new GpuPage{};
    auto *p_ws = new GpuPage{};
    GpuConnection *app = env.device.open(p_app, p_app, 100, "Browser", false);
    GpuConnection *other = env.device.open(p_other, p_other, 200, "Compute", false);
    GpuConnection *ws = env.device.open(p_ws, p_ws, 2, "WindowServer", true);
    CHECK(app && other && ws);

    GpuBoCreated ib_app{}, ib_other{}, ib_ws{};
    CHECK(env.device.createBo(app, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &ib_app) == kIOReturnSuccess);
    CHECK(env.device.createBo(other, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &ib_other) == kIOReturnSuccess);
    CHECK(env.device.createBo(ws, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &ib_ws) == kIOReturnSuccess);

    GpuBoCreated s_app{}, s_other{};
    CHECK(env.device.createBo(app, nullptr, {77u, 0, GpuBoSurface, 0}, &s_app) == kIOReturnSuccess);
    CHECK(env.device.createBo(other, nullptr, {77u, 0, GpuBoSurface, 0}, &s_other) == kIOReturnSuccess);
    drainHostCalls(); /* pin surface 77 */

    GpuQueueCreated q_bad{}, q_ui{}, q_other{}, q_ws{};
    CHECK(env.device.createQueue(app, &q_bad) == kIOReturnSuccess);
    CHECK(env.device.createQueue(app, &q_ui) == kIOReturnSuccess);
    CHECK(env.device.createQueue(other, &q_other) == kIOReturnSuccess);
    CHECK(env.device.createQueue(ws, &q_ws) == kIOReturnSuccess);

    /* Part A: Sibling queue survives 1st hang while guilty queue + its pending/held jobs are skipped. */
    Submit1Ib bad_job{{q_bad.handle, 1, 0, 0, 0}, {ib_app.iova, 4, 0}};
    Submit1Ib ui_job{{q_ui.handle, 1, 0, 0, 0}, {ib_app.iova, 4, 0}};
    Submit1Ib other_job{{q_other.handle, 1, 0, 0, 0}, {ib_other.iova, 4, 0}};
    uint64_t v_bad1 = 0, v_bad2 = 0, v_ui1 = 0, v_other1 = 0;
    CHECK(env.device.submit(app, &bad_job, sizeof(bad_job), &v_bad1) == kIOReturnSuccess);
    CHECK(env.device.submit(app, &bad_job, sizeof(bad_job), &v_bad2) == kIOReturnSuccess);
    CHECK(env.device.submit(app, &ui_job, sizeof(ui_job), &v_ui1) == kIOReturnSuccess);
    CHECK(env.device.submit(other, &other_job, sizeof(other_job), &v_other1) == kIOReturnSuccess);

    env.device.halt(true);
    GpuScheduler::Replay replay{};
    CHECK(env.device.rewind(true, &replay) == 1u);
    /* bad_job 1 blamed + bad_job 2 skipped (same queue); ui_job is sibling (+1), other_job is other (+1). */
    CHECK(replay.siblings == 1u);
    CHECK(replay.others == 1u);
    const uint32_t done_seq = env.device.lastSubmitted();
    env.hw.loaded_ring = 0;
    CHECK(env.r0.restart(done_seq) == kIOReturnSuccess);
    CHECK(env.rings.restart(done_seq) == kIOReturnSuccess);
    env.device.halt(false);
    env.device.retired();
    /* Finish replayed jobs on Low. */
    env.hw.advanceFence(1, env.r1.lastSubmitted());
    env.device.completed();
    env.device.retired();
    /* q_bad faulted through v_bad2, while sibling q_ui completed cleanly with fault_slot == 0! */
    CHECK(p_app->slots[q_bad.value_slot] == v_bad2);
    CHECK(p_app->slots[q_bad.fault_slot] == v_bad2);
    CHECK(p_app->slots[q_ui.value_slot] == v_ui1);
    CHECK(p_app->slots[q_ui.fault_slot] == 0u);
    CHECK(p_other->slots[q_other.value_slot] == v_other1);
    CHECK(p_other->slots[q_other.fault_slot] == 0u);

    /* Part B: GpuJob::waitCount() surface write ordering across skipped writer!
     * 1. ws (High) writes surface 77 (ws_w1), NOT yet finished on High.
     * 2. app q_bad (Low) submits a write of surface 77 (app_w1, waits on ws_w1 in wait()[0] because cross-lane!).
     * 3. app q_ui (Low) submits a read of surface 77 (app_r1, waits on app_w1).
     * 4. q_bad's earlier job on Low hangs -> app_w1 is marked skipped!
     *    CRITICAL: Because app_w1 is skipped (waitCount() == writes == 1), it MUST STILL WAIT for ws_w1
     *    on High before emitting CP_NOP & signaling, so app_r1 cannot run before ws_w1 finishes! */
    GpuBoCreated s_ws{};
    CHECK(env.device.createBo(ws, nullptr, {77u, 0, GpuBoSurface, 0}, &s_ws) == kIOReturnSuccess);
    Submit1Ib1Surf ws_write{{q_ws.handle, 1, 1, 0, 0}, {ib_ws.iova, 4, 0}, {s_ws.handle, GpuSurfaceWrite, 0}};
    Submit1Ib1Surf app_bad_write{{q_bad.handle, 1, 1, 0, 0}, {ib_app.iova, 4, 0}, {s_app.handle, GpuSurfaceWrite, 0}};
    Submit1Ib1Surf app_ui_read{{q_ui.handle, 1, 1, 0, 0}, {ib_app.iova, 4, 0}, {s_app.handle, GpuSurfaceRead, 0}};

    uint64_t v_ws_w = 0, v_bad_pre = 0, v_bad_w = 0, v_ui_r = 0;
    /* Put bad_pre on Low (switches immediately to Low), then hold auto_finish_switch = false
     * so Low remains the loaded ring when ws_write arrives on High (just like a hung shader refusing to yield). */
    gNowNs += 50000000ull; /* idle Desktop */
    CHECK(env.device.submit(app, &bad_job, sizeof(bad_job), &v_bad_pre) == kIOReturnSuccess);
    CHECK(env.rings.current() == MuyuGpuTurnipRings::Low);
    env.hw.auto_finish_switch = false;
    CHECK(env.device.submit(ws, &ws_write, sizeof(ws_write), &v_ws_w) == kIOReturnSuccess);
    CHECK(env.device.submit(app, &app_bad_write, sizeof(app_bad_write), &v_bad_w) == kIOReturnSuccess);
    CHECK(env.device.submit(app, &app_ui_read, sizeof(app_ui_read), &v_ui_r) == kIOReturnSuccess);

    /* Hang while active lane is Low (bad_pre hangs -> 2nd hang of app, still < 3!). */
    env.device.halt(true);
    const bool low_is_active = (env.rings.current() == MuyuGpuTurnipRings::Low);
    CHECK(low_is_active);
    CHECK(env.device.rewind(true, &replay) == 1u);
    const uint32_t seq_after_h2 = env.device.lastSubmitted();
    env.hw.auto_finish_switch = true;
    env.hw.loaded_ring = 0;
    CHECK(env.r0.restart(seq_after_h2) == kIOReturnSuccess);
    CHECK(env.rings.restart(seq_after_h2) == kIOReturnSuccess);
    env.device.halt(false);
    env.device.retired();

    /* ws_write is now re-emitted on High (NOT finished yet).
     * app_bad_write (skipped!) MUST NOT have been emitted on Low yet because waitCount() == 1 waits for ws_write! */
    CHECK(p_ws->slots[q_ws.value_slot] < v_ws_w);
    env.hw.advanceFence(1, env.r1.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_app->slots[q_bad.value_slot] < v_bad_w); /* STILL waiting for ws_write! */
    CHECK(p_app->slots[q_ui.value_slot] < v_ui_r);

    /* Now finish ws_write on High -> unblocks skipped app_bad_write (CP_NOP), which under desktopActive
     * (1 Rest job in flight) retires first, and then places & completes sibling app_ui_read! */
    env.hw.advanceFence(0, env.r0.lastSubmitted());
    env.device.completed();
    env.device.retired();
    env.hw.advanceFence(1, env.r1.lastSubmitted());
    env.device.completed();
    env.device.retired();
    env.hw.advanceFence(1, env.r1.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_ws->slots[q_ws.value_slot] == v_ws_w);
    CHECK(p_app->slots[q_bad.value_slot] == v_bad_w);
    CHECK(p_app->slots[q_bad.fault_slot] == v_bad_w);
    CHECK(p_app->slots[q_ui.value_slot] == v_ui_r);
    CHECK(p_app->slots[q_ui.fault_slot] == 0u); /* sibling STILL clean! */

    /* Part C: 3rd hang within HangMemory revokes whole connection (including sibling q_ui!). */
    gNowNs += 50000000ull;
    uint64_t v_bad3 = 0, v_ui3 = 0;
    CHECK(env.device.submit(app, &bad_job, sizeof(bad_job), &v_bad3) == kIOReturnSuccess);
    CHECK(env.device.submit(app, &ui_job, sizeof(ui_job), &v_ui3) == kIOReturnSuccess);
    CHECK(env.rings.current() == MuyuGpuTurnipRings::Low);
    env.device.halt(true);
    CHECK(env.device.rewind(true, &replay) == 1u);
    CHECK(replay.siblings == 0u); /* revoked on 3rd hang -> sibling NOT replayed! */
    const uint32_t seq_after_h3 = env.device.lastSubmitted();
    env.hw.loaded_ring = 0;
    CHECK(env.r0.restart(seq_after_h3) == kIOReturnSuccess);
    CHECK(env.rings.restart(seq_after_h3) == kIOReturnSuccess);
    env.device.halt(false);
    env.device.retired();
    env.hw.advanceFence(1, env.r1.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_app->slots[q_ui.fault_slot] == v_ui3); /* sibling skipped upon revocation! */
    uint64_t v_refused = 0;
    CHECK(env.device.submit(app, &ui_job, sizeof(ui_job), &v_refused) == kIOReturnNotPermitted);

    /* Part D: render_server (WindowServer) is NEVER revoked even after 4 hangs! */
    Submit1Ib ws_job{{q_ws.handle, 1, 0, 0, 0}, {ib_ws.iova, 4, 0}};
    for (int h = 0; h < 4; ++h) {
        uint64_t vw = 0;
        CHECK(env.device.submit(ws, &ws_job, sizeof(ws_job), &vw) == kIOReturnSuccess);
        env.device.halt(true);
        CHECK(env.device.rewind(true, &replay) == 1u);
        const uint32_t sq = env.device.lastSubmitted();
        env.hw.loaded_ring = 0;
        CHECK(env.r0.restart(sq) == kIOReturnSuccess);
        CHECK(env.rings.restart(sq) == kIOReturnSuccess);
        env.device.halt(false);
        env.device.retired();
    }
    uint64_t vw_after = 0;
    CHECK(env.device.submit(ws, &ws_job, sizeof(ws_job), &vw_after) == kIOReturnSuccess);
    env.hw.advanceFence(0, env.r0.lastSubmitted());
    env.device.completed();
    env.device.retired();

    env.device.close(app); env.device.forget(app);
    env.device.close(other); env.device.forget(other);
    env.device.close(ws); env.device.forget(ws);
    drainHostCalls();
    printf("  [1/8] queue-level hang isolation, waitCount() surface ordering & MaxHangs=3 PASS\n");
}

/* ---- Test 2: Deferred client-exit recovery (alone) & tick() dual-ring CP_NOP probe ---- */
static void testDeferredExitAndTickNopProbe()
{
    DualDeviceEnv env;
    env.init(256ull << 20, 32ull << 20, true);
    env.hw.auto_finish_switch = true;

    auto *p_app = new GpuPage{};
    auto *p_ws = new GpuPage{};
    GpuConnection *app = env.device.open(p_app, p_app, 101, "Quitter", false);
    GpuConnection *ws = env.device.open(p_ws, p_ws, 2, "WindowServer", true);
    GpuBoCreated ib_app{}, ib_ws{};
    CHECK(env.device.createBo(app, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &ib_app) == kIOReturnSuccess);
    CHECK(env.device.createBo(ws, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &ib_ws) == kIOReturnSuccess);
    GpuQueueCreated q_app{}, q_ws{};
    CHECK(env.device.createQueue(app, &q_app) == kIOReturnSuccess);
    CHECK(env.device.createQueue(ws, &q_ws) == kIOReturnSuccess);

    Submit1Ib app_job{{q_app.handle, 1, 0, 0, 0}, {ib_app.iova, 4, 0}};
    Submit1Ib ws_job{{q_ws.handle, 1, 0, 0, 0}, {ib_ws.iova, 4, 0}};
    uint64_t va = 0, vw = 0;

    /* Put app job on Low AND ws job on High simultaneously. */
    CHECK(env.device.submit(app, &app_job, sizeof(app_job), &va) == kIOReturnSuccess);
    CHECK(env.device.submit(ws, &ws_job, sizeof(ws_job), &vw) == kIOReturnSuccess);
    CHECK(env.r1.submissions() == 1u && env.r0.submissions() == 1u);

    /* Quitter closes while ws job is STILL on High! */
    env.device.close(app);
    env.device.forget(app);

    /* 3 ticks while ws job is still on High -> alone == false -> ZERO ring_failed! */
    for (int t = 0; t < 3; ++t) {
        env.device.tick();
        drainHostCalls();
    }
    CHECK(env.ring_failed_count == 0u);

    /* Now ws job finishes on High -> triggers switch back to Low, where Quitter's skipped job is ALONE! */
    env.hw.advanceFence(0, env.r0.lastSubmitted());
    env.device.completed();
    env.device.retired();
    if (env.rings.inFlight()) env.device.preemptCompleted();
    CHECK(env.rings.current() == MuyuGpuTurnipRings::Low);

    /* lanes_[Low].ticked already recorded app_job->seq during the earlier ticks, so the first tick
     * after WS finishes immediately sees alone && skipped -> halts and triggers ring_failed ONCE! */
    env.device.tick(); drainHostCalls();
    CHECK(env.ring_failed_count == 1u);

    /* While halted awaiting recovery, a new WS submission must NOT be placed onto High! */
    const uint32_t r0_before_halted = env.r0.submissions();
    uint64_t vw2 = 0;
    CHECK(env.device.submit(ws, &ws_job, sizeof(ws_job), &vw2) == kIOReturnSuccess);
    CHECK(env.r0.submissions() == r0_before_halted);

    /* Recovery runs (rewind(false) -> restart -> halt(false) -> retired) and drains both cleanly. */
    GpuScheduler::Replay rep{};
    CHECK(env.device.rewind(false, &rep) == 0u); /* skipped job put back to emit CP_NOP */
    const uint32_t sq = env.device.lastSubmitted();
    env.hw.loaded_ring = 0;
    CHECK(env.r0.restart(sq) == kIOReturnSuccess);
    CHECK(env.rings.restart(sq) == kIOReturnSuccess);
    env.device.halt(false);
    env.device.retired();
    env.hw.advanceFence(0, env.r0.lastSubmitted());
    env.hw.advanceFence(1, env.r1.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_ws->slots[q_ws.value_slot] == vw2);

    /* Part B: Healthy long job ALONE on Low -> tick() x 2 injects ONE 2-dword CP_NOP probe onto High,
     * and subsequent ticks while probe_seq != 0 MUST NOT re-submit or overwrite probe_seq! */
    auto *p_long = new GpuPage{};
    GpuConnection *long_app = env.device.open(p_long, p_long, 102, "LongCompute", false);
    GpuBoCreated ib_long{};
    CHECK(env.device.createBo(long_app, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &ib_long) == kIOReturnSuccess);
    GpuQueueCreated q_long{};
    CHECK(env.device.createQueue(long_app, &q_long) == kIOReturnSuccess);
    Submit1Ib long_job{{q_long.handle, 1, 0, 0, 0}, {ib_long.iova, 4, 0}};
    gNowNs += 50000000ull; /* idle Desktop */
    uint64_t vl = 0;
    CHECK(env.device.submit(long_app, &long_job, sizeof(long_job), &vl) == kIOReturnSuccess);
    if (env.rings.inFlight()) env.device.preemptCompleted();
    CHECK(env.rings.current() == MuyuGpuTurnipRings::Low);
    env.hw.auto_finish_switch = false; /* hold shader on Low while probe is pending on High */
    const uint32_t r0_before_probe = env.r0.submissions();
    env.device.tick(); drainHostCalls(); /* stamps ticked */
    CHECK(env.r0.submissions() == r0_before_probe);
    env.device.tick(); drainHostCalls(); /* alone -> submits CP_NOP probe on High! */
    CHECK(env.r0.submissions() == r0_before_probe + 1u);
    const uint32_t first_probe_seq = env.r0.lastSubmitted();
    CHECK(env.ring_failed_count == 1u); /* still healthy, no ring failure */
    /* Multi-second shader (3 more ticks) while first probe_seq is still unretired: MUST NOT re-submit! */
    for (int extra = 0; extra < 3; ++extra) {
        env.device.tick();
        drainHostCalls();
    }
    CHECK(env.r0.submissions() == r0_before_probe + 1u);
    CHECK(env.r0.lastSubmitted() == first_probe_seq);
    CHECK(env.ring_failed_count == 1u);
    /* Once the probe fence retires on High, probe_seq clears to 0 and a subsequent tick may probe again. */
    env.hw.auto_finish_switch = true;
    env.hw.advanceFence(0, first_probe_seq);
    env.device.completed();
    env.device.retired();
    if (env.rings.inFlight()) env.device.preemptCompleted();
    env.device.tick(); drainHostCalls();
    CHECK(env.r0.submissions() == r0_before_probe + 2u);
    /* Finish 2nd NOP on High and long_job on Low. */
    env.hw.advanceFence(0, env.r0.lastSubmitted());
    env.hw.advanceFence(1, env.r1.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_long->slots[q_long.value_slot] == vl);

    /* Part C: Fast probe completion race — if CP_NOP fence retires immediately before preempt_.turn(),
     * tick() must call complete() first so turn() observes high_busy == false (never stale true). */
    {
        struct FastProbeCtx {
            alignas(4096) uint32_t ring_buf[2][4096] = {};
            alignas(4096) uint32_t memptrs[2][1024] = {};
            bool immediate_probe_retire = false;
            unsigned turn_calls = 0;
            bool last_turn_high = true;
            bool last_turn_low = false;

            static int wr32(void *, uint32_t, uint32_t) { return 0; }
            static int rd32(void *, uint32_t, uint32_t *v) { *v = 0; return 0; }
            static int bar(void *) { return 0; }
            static int cacheClean(void *c, const volatile uint32_t *, size_t)
            {
                auto *ctx = static_cast<FastProbeCtx *>(c);
                if (ctx->immediate_probe_retire) {
                    /* Advance High ring fence past any probe seq immediately upon submitFramed(). */
                    __atomic_store_n(&ctx->memptrs[0][GPU_MEMPTRS_FENCE_OFF / 4], 100u, __ATOMIC_RELEASE);
                }
                return 0;
            }
            static int cacheAcq(void *, volatile uint32_t *, size_t) { return 0; }
            static IOReturn onTurn(void *c, bool high_busy, bool low_busy)
            {
                auto *ctx = static_cast<FastProbeCtx *>(c);
                ++ctx->turn_calls;
                ctx->last_turn_high = high_busy;
                ctx->last_turn_low = low_busy;
                return kIOReturnSuccess;
            }
            static bool onComplete(void *, bool, bool) { return false; }
            static unsigned onCurrentLane(void *) { return GpuScheduler::Low; }
        } fctx;
        NativeAdrenoRing r_hi, r_lo;
        NativeAdrenoRingIo rio{&fctx, FastProbeCtx::wr32, FastProbeCtx::rd32, FastProbeCtx::bar, nullptr, nullptr};
        NativeAdrenoRingCache rcache_hi{&fctx, FastProbeCtx::cacheClean, FastProbeCtx::cacheAcq};
        NativeAdrenoRingCache rcache_lo{nullptr, FakeDualHw::cacheOp, FakeDualHw::cacheAcq};
        CHECK(r_hi.attach(&rio, &rcache_hi, fctx.ring_buf[0], sizeof(fctx.ring_buf[0]), 0x200000ull,
                          fctx.memptrs[0], sizeof(fctx.memptrs[0]), 0x300000ull) == kIOReturnSuccess);
        CHECK(r_lo.attachSecondary(&rio, &rcache_lo, fctx.ring_buf[1], sizeof(fctx.ring_buf[1]), 0x30000000ull,
                                   fctx.memptrs[1], sizeof(fctx.memptrs[1]), 0x30008000ull) == kIOReturnSuccess);
        GpuScheduler sched;
        GpuPreemptOps pops{&fctx, FastProbeCtx::onTurn, FastProbeCtx::onComplete, FastProbeCtx::onCurrentLane};
        CHECK(sched.init(&r_hi, &r_lo, &pops));

        GpuTimeline *tl = new GpuTimeline();
        void *job_mem = calloc(1, GpuJob::bytes(1, 0, 0, 0));
        CHECK(job_mem);
        GpuJob *job = new (job_mem) GpuJob();
        job->ibs = 1;
        job->queue = tl;
        job->value = 1;
        job->rank = GpuJob::Rest;
        job->ib()[0] = {0x40000000ull, 4u, 0u};
        sched.add(job);
        bool placed = false;
        CHECK(sched.place(&placed) == kIOReturnSuccess && placed);
        CHECK(sched.laneBusy(GpuScheduler::Low) && !sched.laneBusy(GpuScheduler::High));

        /* Tick 1 stamps Low job's seq; Tick 2 submits CP_NOP on High which retires immediately. */
        CHECK(sched.tick());
        fctx.turn_calls = 0;
        fctx.immediate_probe_retire = true;
        CHECK(sched.tick());
        CHECK(fctx.turn_calls == 1u);
        CHECK(fctx.last_turn_high == false); /* complete() cleared probe_seq before turn()! */
        CHECK(fctx.last_turn_low == true);
        CHECK(!sched.laneBusy(GpuScheduler::High));

        /* Clean up direct scheduler test job. */
        __atomic_store_n(&fctx.memptrs[1][GPU_MEMPTRS_FENCE_OFF / 4], job->seq, __ATOMIC_RELEASE);
        CHECK(sched.complete());
        GpuJob *done = sched.takeDone();
        CHECK(done == job);
        done->~GpuJob();
        free(done);
        tl->release();
    }

    env.device.close(long_app); env.device.forget(long_app);
    env.device.close(ws); env.device.forget(ws);
    drainHostCalls();
    printf("  [2/8] deferred client-exit recovery (alone) & tick() CP_NOP probe PASS\n");
}

/* ---- Test 3: Z73-C dual-ring pipelining (DesktopNs=5ms, depth 1/2/3), instant WS preempt, and PR #571 exact wait ---- */
static void testDesktopWindowAndExactWait()
{
    CHECK(GpuScheduler::DesktopNs == UINT64_C(5000000));
    CHECK(GpuScheduler::RingDepth == 2u);
    CHECK(GpuScheduler::RestIdleDepth == 3u);

    DualDeviceEnv env;
    env.init(256ull << 20, 32ull << 20, true);
    env.hw.auto_finish_switch = true;
    auto *surf = env.addSurface(88u);

    auto *p_app = new GpuPage{};
    auto *p_ws = new GpuPage{};
    GpuConnection *app = env.device.open(p_app, p_app, 103, "RestApp", false);
    GpuConnection *ws = env.device.open(p_ws, p_ws, 2, "WindowServer", true);
    GpuBoCreated ib_app{}, ib_ws{}, s_ws{};
    CHECK(env.device.createBo(app, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &ib_app) == kIOReturnSuccess);
    CHECK(env.device.createBo(ws, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &ib_ws) == kIOReturnSuccess);
    CHECK(env.device.createBo(ws, nullptr, {88u, 0, GpuBoSurface, 0}, &s_ws) == kIOReturnSuccess);
    drainHostCalls();

    GpuQueueCreated qa{}, qb{}, qw{};
    CHECK(env.device.createQueue(app, &qa) == kIOReturnSuccess);
    CHECK(env.device.createQueue(app, &qb) == kIOReturnSuccess);
    CHECK(env.device.createQueue(ws, &qw) == kIOReturnSuccess);

    Submit1Ib1Surf ws_write{{qw.handle, 1, 1, 0, 0}, {ib_ws.iova, 4, 0}, {s_ws.handle, GpuSurfaceWrite, 0}};
    Submit1Ib ja{{qa.handle, 1, 0, 0, 0}, {ib_app.iova, 4, 0}};
    Submit1Ib jb{{qb.handle, 1, 0, 0, 0}, {ib_app.iova, 4, 0}};

    uint64_t vw = 0, va1 = 0, va2 = 0, vb1 = 0;
    CHECK(env.device.submit(ws, &ws_write, sizeof(ws_write), &vw) == kIOReturnSuccess);

    /* 3a. Strict depth 1 while a Desktop frame is actually in flight (desktop_ > 0), even > DesktopNs! */
    gNowNs += 100000000ull;
    CHECK(env.device.submit(app, &ja, sizeof(ja), &va1) == kIOReturnSuccess);
    CHECK(env.r1.submissions() == 1u);
    CHECK(env.device.submit(app, &ja, sizeof(ja), &va2) == kIOReturnSuccess);
    CHECK(env.device.submit(app, &jb, sizeof(jb), &vb1) == kIOReturnSuccess);
    CHECK(env.r1.submissions() == 1u); /* STILL gated to 1 while Desktop is on Ring 0! */

    /* PR #571 exact zero-leeway wakeup: kernel waitSurface() with short deadline (< 20 ms slice)
     * MUST pass exact == true; user device.wait() MUST pass exact == false! */
    gAdvanceOnBlock = true;
    gLastAssertWaitExact = false;
    GpuRun run{};
    CHECK(env.device.waitSurface(surf, gNowNs + 1000000ull, &run) == kIOReturnTimeout);
    CHECK(gLastAssertWaitExact == true);

    struct Wait1 { GpuWait hdr; GpuPoint pt; };
    Wait1 wreq{{gNowNs + 1000000ull, 1u, 0u}, {qa.handle, va2}};
    gLastAssertWaitExact = true;
    CHECK(env.device.wait(app, &wreq, sizeof(wreq)) == kIOReturnTimeout);
    CHECK(gLastAssertWaitExact == false);
    gAdvanceOnBlock = false;

    /* While Desktop is STILL in flight, finishing ja1 picks jb1 (round-robin!) and stays gated at 1 in-flight. */
    env.hw.advanceFence(1, env.r1.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(env.r1.submissions() == 2u); /* still gated to 1 in-flight while Desktop is on Ring 0 */
    env.hw.advanceFence(1, env.r1.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_app->slots[qb.value_slot] == vb1); /* jb1 went BEFORE ja2 (in-turn round-robin)! */

    /* Finish Desktop job -> desktop_ drops to 0 and stamps desktop_at_ = now!
     * ja2 is already emitted as Rest #1; submit 2 more Rest jobs within DesktopNs (+2 ms < 5 ms):
     * Z73-C allows depth 2 when desktop_ == 0 within 5 ms (so 2nd enters immediately, 3rd waits!). */
    env.hw.advanceFence(0, env.r0.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(env.r1.submissions() == 3u); /* ja2 on Low */
    env.hw.advanceFence(1, env.r1.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_app->slots[qa.value_slot] == va2);

    /* 3b. desktop_ == 0 within DesktopNs (2 ms < 5 ms): depth 2 pipelining! */
    gNowNs += 2000000ull; /* 2 ms < 5 ms DesktopNs */
    const uint32_t r1_tail_start = env.r1.submissions();
    uint64_t va3 = 0, va4 = 0, va5 = 0, va6 = 0;
    CHECK(env.device.submit(app, &ja, sizeof(ja), &va3) == kIOReturnSuccess);
    CHECK(env.device.submit(app, &ja, sizeof(ja), &va4) == kIOReturnSuccess);
    CHECK(env.device.submit(app, &ja, sizeof(ja), &va5) == kIOReturnSuccess);
    CHECK(env.device.submit(app, &ja, sizeof(ja), &va6) == kIOReturnSuccess);
    CHECK(env.r1.submissions() == r1_tail_start + 2u); /* depth 2 while desktop_ == 0 inside 5 ms window! */

    /* 3c. Advance past DesktopNs (+4 ms -> 6 ms >= 5 ms -> !desktopActive): 3rd job enters (RestIdleDepth=3), 4th waits! */
    gNowNs += 4000000ull;
    env.device.retired();
    CHECK(env.r1.submissions() == r1_tail_start + 3u); /* depth 3 when Desktop completely idle! */

    /* 3d. Instant Ring 0 preemption priority: Low is currently loaded with 3 Rest jobs pipelined.
     * WindowServer submits a Desktop frame -> MUST preempt Low->High immediately (high_preempts
     * increments, zero TurnNs hold) AND re-gate Rest back to strict depth 1 while Desktop is in flight! */
    if (env.rings.inFlight()) env.device.preemptCompleted();
    CHECK(env.rings.current() == MuyuGpuTurnipRings::Low);
    CHECK(env.rings.lowUntilNs() <= gNowNs);
    env.hw.auto_finish_switch = false;
    const uint32_t hi_preempts_before = env.rings.stats().high_preempts;
    const uint32_t r0_before_ws = env.r0.submissions();
    uint64_t vw2 = 0;
    CHECK(env.device.submit(ws, &ws_write, sizeof(ws_write), &vw2) == kIOReturnSuccess);
    CHECK(env.r0.submissions() == r0_before_ws + 1u);
    CHECK(env.rings.inFlight()); /* INSTANT Low -> High switch triggered! */
    CHECK(env.rings.stats().high_preempts == hi_preempts_before + 1u);

    /* Finish switch to High, complete ws_write -> uncontested High->Low switch clears lowUntilNs() == 0! */
    env.hw.finishSwitch(0);
    env.device.preemptCompleted();
    CHECK(env.rings.current() == MuyuGpuTurnipRings::High);
    env.hw.advanceFence(0, env.r0.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_ws->slots[qw.value_slot] == vw2);
    CHECK(env.rings.inFlight());
    env.hw.finishSwitch(1);
    env.device.preemptCompleted();
    CHECK(env.rings.current() == MuyuGpuTurnipRings::Low);
    CHECK(env.rings.lowUntilNs() == 0ull); /* PR #634: uncontested Low holds zero TurnNs lockout! */

    /* Another Desktop frame while Low has pipelined Rest jobs -> instant preemption again with lowUntilNs()==0! */
    uint64_t vw3 = 0;
    CHECK(env.device.submit(ws, &ws_write, sizeof(ws_write), &vw3) == kIOReturnSuccess);
    CHECK(env.rings.inFlight());
    CHECK(env.rings.stats().high_preempts == hi_preempts_before + 2u);
    env.hw.finishSwitch(0);
    env.device.preemptCompleted();
    env.hw.auto_finish_switch = true;
    env.hw.advanceFence(0, env.r0.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_ws->slots[qw.value_slot] == vw3);

    for (int i = 0; i < 4 && env.device.running(); ++i) {
        env.hw.advanceFence(1, env.r1.lastSubmitted());
        env.device.completed();
        env.device.retired();
    }
    CHECK(p_app->slots[qa.value_slot] == va6);

    env.device.close(app); env.device.forget(app);
    env.device.close(ws); env.device.forget(ws);
    drainHostCalls();
    printf("  [3/8] Z73-C dual-ring pipelining (DesktopNs=5ms, depth 1/2/3), instant preempt & PR #571 exact wait PASS\n");
}

/* ---- Test 4: Shaded SwitchTimeoutUs (5 s vs 100 ms idle) & MuyuGpuTurnipWatchdog ---- */
static void testShadedSwitchTimeoutAndWatchdog()
{
    CHECK(MuyuGpuTurnipRings::NudgeFirstUs == 1000u);
    CHECK(MuyuGpuTurnipRings::IdleSwitchTimeoutUs == 100000u);
    CHECK(MuyuGpuTurnipRings::SwitchTimeoutUs == 5000000u);

    DualDeviceEnv env;
    env.init(256ull << 20, 32ull << 20, true);
    env.hw.auto_finish_switch = false;

    /* Trigger High -> Low switch while GPU is actively shading (RBBM_STATUS bit 22). */
    env.hw.rbbm_status = MuyuGpuTurnipRings::kRbbmStatusGpuBusyIgnAhbCp;
    CHECK(env.rings.turn(false, true) == kIOReturnSuccess);
    CHECK(env.rings.inFlight());

    /* At 500 ms (5x the old 100 ms limit!): MUST NOT time out while shading! */
    gNowNs += 500000000ull;
    CHECK(env.rings.turn(false, true) == kIOReturnSuccess);
    CHECK(env.rings.stats().timeouts == 0u);

    /* At 4.9 s: STILL must not time out! */
    gNowNs += 4400000000ull;
    CHECK(env.rings.turn(false, true) == kIOReturnSuccess);
    CHECK(env.rings.stats().timeouts == 0u);

    /* Past 5.0 s: times out AND marks lastTimeoutShading() == true (so caller blames culprit)! */
    gNowNs += 200000000ull;
    CHECK(env.rings.turn(false, true) == kIOReturnTimeout);
    CHECK(env.rings.stats().timeouts == 1u);
    CHECK(env.rings.lastTimeoutShading() == true);

    /* Restart, then test idle-stuck (RBBM_STATUS == 1, RPTR == WPTR): 1 ms nudge + 100 ms timeout with shading==false! */
    CHECK(env.rings.restart(1u) == kIOReturnSuccess);
    env.hw.loaded_ring = 0;
    env.hw.rbbm_status = 1u;
    env.hw.hw_rptr = env.hw.hw_wptr;
    CHECK(env.rings.turn(false, true) == kIOReturnSuccess);
    gNowNs += 1500000ull; /* 1.5 ms -> 1 ms idleStuck nudge fires! */
    CHECK(env.rings.turn(false, true) == kIOReturnSuccess);
    CHECK(env.rings.stats().nudges == 1u);
    gNowNs += 105000000ull; /* > 100 ms IdleSwitchTimeoutUs -> fast timeout, lastTimeoutShading() == false! */
    CHECK(env.rings.turn(false, true) == kIOReturnTimeout);
    CHECK(env.rings.lastTimeoutShading() == false);

    /* MuyuGpuTurnipWatchdog state machine verification. */
    MuyuGpuTurnipWatchdog wd;
    const uint64_t stuck_ns = 2000000000ull; /* 2 s */
    uint64_t t = 10000000000ull;

    /* 4a. Pure fence static, but CP_RB_RPTR / IB1 moving -> NEVER hangs over 10 s! */
    MuyuGpuTurnipWatchdogSample s{};
    s.running = true; s.preempt_active = false; s.gx_on = true; s.fence = 5; s.retired = 5;
    for (unsigned i = 0; i < 40u; ++i) {
        s.ib1_rem = 1000u - i;
        const auto d = wd.step(t, s, stuck_ns);
        CHECK(!d.hang);
        t += 250000000ull;
    }

    /* 4b. Static fence/IB1 while shading WITH preempt_active == true -> NEVER false-kills over 12 s! */
    wd.reset();
    s = {};
    s.running = true; s.preempt_active = true; s.gx_on = true; s.fence = 7; s.retired = 7;
    s.rbbm_status = MuyuGpuTurnipWatchdog::kGpuBusyIgnAhbCp;
    for (unsigned i = 0; i < 48u; ++i) {
        const auto d = wd.step(t, s, stuck_ns);
        CHECK(!d.hang && d.shading);
        t += 250000000ull;
    }

    /* 4c. Static fence/IB1 while shading WITH preempt_active == false -> hangs at 10 s with blame == true! */
    wd.reset();
    s.preempt_active = false;
    bool tripped = false;
    for (unsigned i = 0; i < 45u; ++i) {
        const auto d = wd.step(t, s, stuck_ns);
        if (d.hang) {
            CHECK(d.blame == true && d.shading == true && d.stalled_ms >= 10000u);
            tripped = true;
            break;
        }
        t += 250000000ull;
    }
    CHECK(tripped);

    /* 4d. Non-shading stall (rbbm_status == 1u) -> hangs at 2 s with blame == false! */
    wd.reset();
    s.rbbm_status = 1u;
    s.preempt_active = true;
    tripped = false;
    for (unsigned i = 0; i < 12u; ++i) {
        const auto d = wd.step(t, s, stuck_ns);
        if (d.hang) {
            CHECK(d.blame == false && d.shading == false && d.stalled_ms >= 2000u);
            tripped = true;
            break;
        }
        t += 250000000ull;
    }
    CHECK(tripped);

    printf("  [4/8] shaded SwitchTimeoutUs (5s vs 100ms) & MuyuGpuTurnipWatchdog PASS\n");
}

/* ---- Test 5: keptLocked() render_reserve accounting (6b597dda) ---- */
static void testKeptLockedBudget()
{
    DualDeviceEnv env;
    const uint64_t budget = 128ull << 20;
    const uint64_t reserve = 32ull << 20;
    env.init(budget, reserve, false);

    auto *p_app = new GpuPage{};
    auto *p_ws = new GpuPage{};
    GpuConnection *app = env.device.open(p_app, p_app, 300, "MLX", false);
    GpuConnection *ws = env.device.open(p_ws, p_ws, 2, "WindowServer", true);

    GpuInfo ai{}, wi{};
    env.device.info(app, &ai);
    env.device.info(ws, &wi);
    CHECK(ai.budget_bytes == budget - 2 * reserve);
    CHECK(wi.budget_bytes == budget);

    /* WS holds 24 MiB out of its 32 MiB reserve -> keptLocked() == 8 MiB (NOT 32 MiB!). */
    GpuBoCreated ws_bo{}, app_bo{}, over{}, ws_rem{};
    CHECK(env.device.createBo(ws, nullptr, {0, 24ull << 20, GpuBoNew, GpuBoNoCpu}, &ws_bo) == kIOReturnSuccess);
    /* App can allocate 96 MiB (24 + 96 + 8 == 128 MiB)! */
    CHECK(env.device.createBo(app, nullptr, {0, 96ull << 20, GpuBoNew, GpuBoNoCpu}, &app_bo) == kIOReturnSuccess);
    /* One more page from app must fail (leaves 8 MiB for WS). */
    CHECK(env.device.createBo(app, nullptr, {0, 16384, GpuBoNew, GpuBoNoCpu}, &over) == kIOReturnNoResources);
    /* WS takes its remaining 8 MiB -> exact 128 MiB wired! */
    CHECK(env.device.createBo(ws, nullptr, {0, 8ull << 20, GpuBoNew, GpuBoNoCpu}, &ws_rem) == kIOReturnSuccess);
    CHECK(env.device.wiredBytes() == budget);

    env.device.close(app); env.device.forget(app);
    env.device.close(ws); env.device.forget(ws);
    drainHostCalls();
    CHECK(env.device.wiredBytes() == 0u);
    printf("  [5/8] keptLocked() render_reserve non-double-subtraction PASS\n");
}

/* ---- Test 6: 1 MiB NULL zero-page guard [0x0, 0x100000) & clearCb0Fault() power guards ---- */
static void testNullZeroPageGuardAndPowerGuards()
{
    ArmSmmu4KIo io{nullptr, 0x40000u, DualDeviceEnv::smmuRd32, DualDeviceEnv::smmuRd64,
                   DualDeviceEnv::smmuWr32, DualDeviceEnv::smmuWr64, DualDeviceEnv::smmuBar};
    GpuSpace space;
    GpuSpaceConfig sc{39u, 40u, 1ull << 39, GpuClientVaStart, 1ull << 39, true};
    uint64_t root = 0;
    CHECK(space.prepare(sc, &root) == kIOReturnSuccess);
    GpuSmmuBinding bind{{nullptr, &io, DualDeviceEnv::smmuVerify, DualDeviceEnv::smmuFault}, 0u, 2u, 0x10000u};
    CHECK(space.attach(bind) == kIOReturnSuccess);

    GpuMemory zero_page;
    GpuRange null_range{};
    CHECK(zero_page.allocate(GpuPageSize, 40u, true) == kIOReturnSuccess);
    const uint64_t zero_pa = zero_page.spans()[0].physical;
    CHECK(space.reserveAt(&null_range, 0ull, GpuSqeIova) == kIOReturnSuccess);
    CHECK(space.fill(&null_range, zero_page, {ArmSmmu4KRead, false}) == kIOReturnSuccess);
    CHECK(null_range.mapped);
    /* Owner == 0 -> no client may submit an IB at 0x0! */
    CHECK(!space.readable(1u, 0ull, 4096u));
    CHECK(!space.readable(1u, 0x1000ull, 4096u));
    /* Every page in [0, 1 MiB) translates read-only (no write!) to zero_pa. */
    const ArmSmmu4KPagedAttrs ro_attrs{ArmSmmu4KRead, 0u, 2u};
    const uint64_t want_desc = ArmSmmu4KPagedLeaf(&ro_attrs, zero_pa);
    for (uint64_t va : {UINT64_C(0x0), UINT64_C(0x1000), UINT64_C(0x80000), UINT64_C(0xff000)}) {
        uint64_t desc = 0;
        CHECK(ArmSmmu4KPagedLookup(&space.pagedSpace(), va, &desc) == ArmSmmu4KSuccess);
        CHECK(desc == want_desc);
    }
    /* GpuSqeIova = 0x100000 remains free right above the 1 MiB NULL guard! */
    GpuRange sqe_range{};
    CHECK(space.reserveAt(&sqe_range, GpuSqeIova, GpuSqeBytes) == kIOReturnSuccess);
    space.release(&sqe_range);
    space.release(&null_range);
    zero_page.release();

    /* 12d6a760 power-state guards around CB0 and GX fault/status reads. */
    CHECK(muyuGpuTurnipCanReadCb0(false, true) == true);
    CHECK(muyuGpuTurnipCanReadCb0(true, true) == false);
    CHECK(muyuGpuTurnipCanReadCb0(false, false) == false);
    CHECK(muyuGpuTurnipCanReadGx(false, true, true) == true);
    CHECK(muyuGpuTurnipCanReadGx(false, true, false) == false);
    CHECK(muyuGpuTurnipCanReadGx(false, false, true) == false);
    CHECK(muyuGpuTurnipCanReadGx(true, true, true) == false);
    printf("  [6/8] 1 MiB NULL zero-page guard & GX/CX clearCb0Fault() guards PASS\n");
}

/* ---- Test 7: OpenGL GpuWindows selectors 16/17 (and 10/14/15 untouched, gap 10..15 rejected) ---- */
static void testGpuWindowsAndSelectors()
{
    CHECK(GpuAbiVersion == 2u);
    CHECK(GpuOpenType == (0x41330000u | GpuAbiVersion));
    CHECK(GpuWindowOpenType == 0x20u);
    CHECK(GpuClockTicks == 12u && GpuClockNs == 625u);
    CHECK(GpuInfoCached == 1u && GpuInfoRayTracing == 2u && GpuInfoSparse == 4u);
    CHECK(GpuBoSparse == 16u && GpuIbBegins == 1u);
    CHECK(GpuMethodWindow == 16u);
    CHECK(GpuMethodWindowImage == 17u);
    CHECK(GpuMethodBind == 18u);
    CHECK(GpuMethodCount >= 19u);
    CHECK(sizeof(GpuWindow) == 16u);
    CHECK(sizeof(GpuWindowImage) == 24u);
    CHECK(sizeof(GpuBind) == 32u);
    CHECK(sizeof(GpuBindRange) == 12u);

    /* Frozen selector normalization: 10/14/15/21 stay mapped to Bo/Queue/Event/Bind; 16/17 -> Window/WindowImage. */
    CHECK(gpuNormalizeTurnipSelector(10u) == GpuMethodBoCreate);
    CHECK(gpuNormalizeTurnipSelector(14u) == GpuMethodQueueCreate);
    CHECK(gpuNormalizeTurnipSelector(15u) == GpuMethodEventCreate);
    CHECK(gpuNormalizeTurnipSelector(16u) == GpuMethodWindow);
    CHECK(gpuNormalizeTurnipSelector(17u) == GpuMethodWindowImage);
    CHECK(gpuNormalizeTurnipSelector(18u) == GpuMethodBind);
    CHECK(gpuNormalizeTurnipSelector(21u) == GpuMethodBind);
    for (uint32_t m = 0; m <= GpuMethodClose; ++m) CHECK(!gpuIsTurnipGapSelector(m));
    for (uint32_t m = 10u; m <= 15u; ++m) CHECK(gpuIsTurnipGapSelector(m));
    CHECK(!gpuIsTurnipGapSelector(GpuMethodWindow));
    CHECK(!gpuIsTurnipGapSelector(GpuMethodWindowImage));
    CHECK(!gpuIsTurnipGapSelector(GpuMethodBind));

    /* Full GpuWindowStore lifecycle. */
    struct DummySurf { uint32_t id; };
    DummySurf s1{1001}, s2{1002}, s3{1003};
    GpuWindowStore<uintptr_t, DummySurf> store;
    GpuWindowRecord<uintptr_t, DummySurf> rec{};
    const uintptr_t taskA = 0xAA, taskB = 0xBB;
    store.add(&rec, taskA);
    store.setId(&rec, 42u, 1u);

    /* Before SetShape (width == 0), findWindow returns NotFound. */
    GpuWindow q{42u, 0, 0, 0};
    CHECK(store.findWindow(taskA, &q) == kIOReturnNotFound);

    /* SetShape with negative dimensions clamps to 1x1; normal 800x600 sets size. */
    DummySurf *dropped[2] = {};
    store.setShape(&rec, -5, 0, dropped);
    CHECK(store.findWindow(taskA, &q) == kIOReturnSuccess && q.width == 1u && q.height == 1u && q.mode == 1u);
    store.setShape(&rec, 800, 600, dropped);
    q = {42u, 0, 0, 0};
    CHECK(store.findWindow(taskA, &q) == kIOReturnSuccess && q.width == 800u && q.height == 600u);
    /* Nonzero input fields rejected; wrong task returns NotFound. */
    GpuWindow bad_q{42u, 1, 0, 0};
    CHECK(store.findWindow(taskA, &bad_q) == kIOReturnBadArgument);
    q = {42u, 0, 0, 0};
    CHECK(store.findWindow(taskB, &q) == kIOReturnNotFound);

    /* SetWindowImage: reject bad zero/index, NotReady on size mismatch, set + query + swap! */
    DummySurf *disp = nullptr;
    GpuWindowImage img{42u, 2u, 800u, 600u, 1001u, 0u};
    CHECK(store.setWindowImage(taskA, &img, &s1, &disp) == kIOReturnBadArgument && disp == &s1);
    img = {42u, 0u, 640u, 480u, 1001u, 0u};
    CHECK(store.setWindowImage(taskA, &img, &s1, &disp) == kIOReturnNotReady && disp == &s1);

    img = {42u, 0u, 800u, 600u, 1001u, 0u};
    CHECK(store.setWindowImage(taskA, &img, &s1, &disp) == kIOReturnSuccess && disp == nullptr && img.surface == 1001u);
    img = {42u, 1u, 800u, 600u, 1002u, 0u};
    CHECK(store.setWindowImage(taskA, &img, &s2, &disp) == kIOReturnSuccess && disp == nullptr && img.surface == 1002u);
    CHECK(store.imageSurface(&rec, 0u) == &s1 && store.imageSurface(&rec, 1u) == &s2);

    /* Query (surface == 0) returns current surface id without changing it. */
    img = {42u, 0u, 800u, 600u, 0u, 0u};
    CHECK(store.setWindowImage(taskA, &img, nullptr, &disp) == kIOReturnSuccess && disp == nullptr && img.surface == 1001u);

    /* Swap index 0 to s3 -> returns displaced s1! */
    img = {42u, 0u, 800u, 600u, 1003u, 0u};
    CHECK(store.setWindowImage(taskA, &img, &s3, &disp) == kIOReturnSuccess && disp == &s1 && img.surface == 1003u);

    /* Resize drops both images and makes stale-size calls return NotReady! */
    store.setShape(&rec, 1024, 768, dropped);
    CHECK(dropped[0] == &s3 && dropped[1] == &s2);
    CHECK(store.imageSurface(&rec, 0u) == nullptr && store.imageSurface(&rec, 1u) == nullptr);
    img = {42u, 0u, 800u, 600u, 0u, 0u};
    CHECK(store.setWindowImage(taskA, &img, nullptr, &disp) == kIOReturnNotReady);

    /* Double remove (clientClose() followed by defensive free()) is idempotent and leaves sibling intact. */
    GpuWindowRecord<uintptr_t, DummySurf> rec2{}, never_added{};
    store.add(&rec2, taskB);
    store.setId(&rec2, 99u, 2u);
    store.setShape(&rec2, 320, 240, dropped);
    img = {42u, 0u, 1024u, 768u, 1001u, 0u};
    CHECK(store.setWindowImage(taskA, &img, &s1, &disp) == kIOReturnSuccess && disp == nullptr);
    img = {42u, 1u, 1024u, 768u, 1002u, 0u};
    CHECK(store.setWindowImage(taskA, &img, &s2, &disp) == kIOReturnSuccess && disp == nullptr);

    /* Remove never-added record (failed initWithTask/start -> free()) is a clean no-op. */
    store.remove(&never_added, dropped);
    CHECK(dropped[0] == nullptr && dropped[1] == nullptr);

    /* First remove (clientClose() or abrupt free()) unlinks rec and yields both held images once. */
    store.remove(&rec, dropped);
    CHECK(dropped[0] == &s1 && dropped[1] == &s2);
    /* Second remove (free() after clientClose()) is idempotent and yields nullptrs. */
    store.remove(&rec, dropped);
    CHECK(dropped[0] == nullptr && dropped[1] == nullptr);
    q = {42u, 0, 0, 0};
    CHECK(store.findWindow(taskA, &q) == kIOReturnNotFound);
    /* Sibling rec2 remains intact and discoverable until removed. */
    GpuWindow q2{99u, 0, 0, 0};
    CHECK(store.findWindow(taskB, &q2) == kIOReturnSuccess && q2.width == 320u && q2.height == 240u);
    store.remove(&rec2, dropped);
    CHECK(dropped[0] == nullptr && dropped[1] == nullptr);
    q2 = {99u, 0, 0, 0};
    CHECK(store.findWindow(taskB, &q2) == kIOReturnNotFound);
    printf("  [7/8] GpuWindows (0x20) & frozen selectors 16/17 (10/14/15 preserved) PASS\n");
}

/* ---- Test 8: gpu-core-count==3, max_mhz / LPM cap, rejected-vote suppression, GCC PLL lock ---- */
static void testCoreCountMaxMhzLpmVoteAndGccLock()
{
    /* Verify A735 info & MuyuGpu.json gpu-core-count == 3 (never 6!), RT/Sparse gated OFF. */
    const GpuInfo info = muyuGpuBuildA735Info({true, true, true, 12ull << 30});
    CHECK(info.chip_id == 0x43030b00u);
    CHECK(info.cores == 3u);
    CHECK((info.flags & (GpuInfoRayTracing | GpuInfoSparse)) == 0u);
    CHECK(MuyuGpuGovernor::ResumeKhz == 900000u);

    /* machdep.muyu_gpu_max_mhz -> OPP level mapping. */
    CHECK(muyuGpuMaxMhzToLevel(0u) == 0u);
    CHECK(muyuGpuMaxMhzToLevel(100u) == 1u);   /* clamps up to min L1=255 MHz */
    CHECK(muyuGpuMaxMhzToLevel(255u) == 1u);
    CHECK(muyuGpuMaxMhzToLevel(352u) == 1u);
    CHECK(muyuGpuMaxMhzToLevel(353u) == 2u);
    CHECK(muyuGpuMaxMhzToLevel(500u) == 3u);
    CHECK(muyuGpuMaxMhzToLevel(835u) == 7u);
    CHECK(muyuGpuMaxMhzToLevel(900u) == 8u);
    CHECK(muyuGpuMaxMhzToLevel(1100u) == 11u);
    CHECK(muyuGpuMaxMhzToLevel(1500u) == 11u);

    /* LPM GPU cap lowered from L7 (835 MHz) to L3 (500 MHz), combining strictly with sheng-gpu-power-cap. */
    CHECK(kMuyuGpuLpmDefaultCapLevel == 3u);
    CHECK(MuyuGpuTurnipDcvs::khzOf(kMuyuGpuLpmDefaultCapLevel) == 500000u);
    CHECK(muyuGpuLpmPowerModeCap(false, kMuyuGpuLpmDefaultCapLevel, 0u) == 0u);
    CHECK(muyuGpuLpmPowerModeCap(true, kMuyuGpuLpmDefaultCapLevel, 0u) == 3u);
    CHECK(muyuGpuLpmPowerModeCap(true, kMuyuGpuLpmDefaultCapLevel, 7u) == 3u);
    CHECK(muyuGpuLpmPowerModeCap(true, kMuyuGpuLpmDefaultCapLevel, 2u) == 2u);
    CHECK(muyuGpuLpmPowerModeCap(false, kMuyuGpuLpmDefaultCapLevel, 5u) == 5u);

    /* Rejected-vote suppression in MuyuGpuTurnipDcvs. */
    MuyuGpuTurnipDcvs dcvs;
    MuyuGpuTurnipDcvsConfig cfg{};
    uint64_t t = 1000000000ull;
    dcvs.init(cfg, 1u, t);
    dcvs.noteInput(); /* requests lightweight touch boost L6 (736 MHz) */
    auto dec = dcvs.step(t + 1000000ull, 1000000ull, 500000ull, true);
    CHECK(dec.wantLevel == 6u && dec.voteChanged == true);
    /* Simulate GMU refusing L6 vote: same window must suppress retries! */
    dcvs.commitVote(dec.wantLevel, t + 1000000ull, false);
    CHECK(dcvs.level() == 1u && dcvs.refusedCount() == 1u);
    auto dec2 = dcvs.step(t + 2000000ull, 1000000ull, 500000ull, true);
    CHECK(dec2.wantLevel == 6u && dec2.voteChanged == false); /* suppressed in same window! */
    /* Close the 16 ms window -> retry is allowed again! */
    auto dec3 = dcvs.step(t + 20000000ull, 18000000ull, 9000000ull, true);
    CHECK(dec3.windowClosed && dec3.wantLevel == 6u && dec3.voteChanged == true);
    dcvs.commitVote(dec3.wantLevel, t + 20000000ull, true);
    CHECK(dcvs.level() == 6u);

    /* Slot 2 (machdep.muyu_gpu_max_mhz) and Slot 1 (LPM) clamp wantLevel cleanly. */
    dcvs.setCeilingSlot(2u, uint8_t(muyuGpuMaxMhzToLevel(500u))); /* L3 */
    auto dec4 = dcvs.step(t + 21000000ull, 1000000ull, 500000ull, true);
    CHECK(dec4.wantLevel == 3u && dec4.voteChanged == true);
    CHECK(dcvs.ceilingSlot(2u) == 3u);

    /* GPB_GCC_PLL_VOTE atomic CAS lock (concurrent RMW preservation + stuck-owner fallback). */
    struct GccSim {
        std::atomic<uint32_t> reg{0x00000005u}; /* non-GPU peripheral bits */
        volatile uint32_t lock_word = 0u;
        static int rd(void *c, unsigned w, uint32_t off, uint32_t *out)
        {
            CHECK(w == GPB_WIN_GCC_VOTE && off == GPB_GCC_PLL_VOTE);
            *out = static_cast<GccSim *>(c)->reg.load(std::memory_order_relaxed);
            return 0;
        }
        static int wr(void *c, unsigned w, uint32_t off, uint32_t val)
        {
            CHECK(w == GPB_WIN_GCC_VOTE && off == GPB_GCC_PLL_VOTE);
            static_cast<GccSim *>(c)->reg.store(val, std::memory_order_relaxed);
            return 0;
        }
    } sim;
    gpb_io io{&sim, GccSim::rd, GccSim::wr, nullptr};

    /* Concurrent GPU thread (bits 15..16) vs PCIe thread (bit 12) must never lose each other's bits! */
    std::thread t_gpu([&] {
        for (int i = 0; i < 2000; ++i) {
            CHECK(gpb_gcc_vote_update_locked(&io, &sim.lock_word, GPB_GCC_VOTE_OWNER_GPU, 0u, GPB_GPLL0_VOTES, nullptr) == 0);
            CHECK(gpb_gcc_vote_update_locked(&io, &sim.lock_word, GPB_GCC_VOTE_OWNER_GPU, GPB_GPLL0_VOTES, 0u, nullptr) == 0);
        }
    });
    std::thread t_pcie([&] {
        for (int i = 0; i < 2000; ++i) {
            CHECK(gpb_gcc_vote_update_locked(&io, &sim.lock_word, 0x50434945u, 0u, 1u << 12, nullptr) == 0);
            CHECK(gpb_gcc_vote_update_locked(&io, &sim.lock_word, 0x50434945u, 1u << 12, 0u, nullptr) == 0);
        }
    });
    t_gpu.join();
    t_pcie.join();
    CHECK(sim.lock_word == 0u);
    CHECK(sim.reg.load() == 0x00000005u);

    /* Stuck owner fallback: does not hang forever and still updates the register cleanly. */
    sim.lock_word = 0xDEADBEEFu;
    uint32_t after = 0u;
    CHECK(gpb_gcc_vote_update_locked(&io, &sim.lock_word, GPB_GCC_VOTE_OWNER_GPU, 0u, GPB_GPLL0_VOTES, &after) == 0);
    CHECK((after & GPB_GPLL0_VOTES) == GPB_GPLL0_VOTES && (after & 0x5u) == 0x5u);
    CHECK(sim.lock_word == 0xDEADBEEFu); /* did not clear foreign stuck owner */

    /* Cold-boot gpb_gmu_clocks_on_locked serializes GPB_GCC_PLL_VOTE RMW under gcc_lock. */
    struct ColdBootClkSim {
        uint32_t gcc_vote = 0x00000015u; /* peripheral bits set, GPU bits 15/16 clear */
        volatile uint32_t lock_word = 0u;
        unsigned gcc_vote_writes = 0;
        unsigned saw_locked_owner = 0;
        unsigned delay10_calls = 0;
        static int rd(void *c, unsigned w, uint32_t off, uint32_t *out)
        {
            auto *s = static_cast<ColdBootClkSim *>(c);
            if (w == GPB_WIN_GCC_VOTE && off == GPB_GCC_PLL_VOTE) {
                if (__atomic_load_n(&s->lock_word, __ATOMIC_ACQUIRE) == GPB_GCC_VOTE_OWNER_GPU) ++s->saw_locked_owner;
                *out = s->gcc_vote;
            } else if (w == GPB_WIN_GPUCC && (off == GPB_CC_CX_GMU_CLK || off == GPB_CC_SMMU_VOTE_CLK)) {
                *out = GPB_CBCR_ENABLE; /* CLK_OFF == 0 */
            } else {
                *out = 0u;
            }
            return 0;
        }
        static int wr(void *c, unsigned w, uint32_t off, uint32_t val)
        {
            auto *s = static_cast<ColdBootClkSim *>(c);
            if (w == GPB_WIN_GCC_VOTE && off == GPB_GCC_PLL_VOTE) {
                CHECK(__atomic_load_n(&s->lock_word, __ATOMIC_ACQUIRE) == GPB_GCC_VOTE_OWNER_GPU);
                s->gcc_vote = val;
                ++s->gcc_vote_writes;
            }
            return 0;
        }
        static void delay(void *c, unsigned us)
        {
            if (us == 10u) ++static_cast<ColdBootClkSim *>(c)->delay10_calls;
        }
    } cbs;
    gpb_io cb_io{&cbs, ColdBootClkSim::rd, ColdBootClkSim::wr, ColdBootClkSim::delay};
    gpb_result cb_r{};
    cb_r.cx_gdscr = GPB_GDSC_PWR_ON;
    gpb_gmu_clocks cb_k{};
    cb_k.done = 1;
    cb_k.pll1_mode = GPB_PLL_OUTCTRL;
    cb_k.pll1_opmode = GPB_PLL_RUN;
    gpb_gmu_clock_on cb_o{};
    gpb_gmu_clocks_on_locked(&cb_io, &cb_r, &cb_k, &cb_o, &cbs.lock_word, GPB_GCC_VOTE_OWNER_GPU);
    CHECK(cb_o.failed == 0 && cb_o.step == 7u);
    CHECK(cbs.saw_locked_owner == 1u && cbs.gcc_vote_writes == 1u && cbs.delay10_calls == 1u);
    CHECK(cbs.gcc_vote == (0x00000015u | GPB_GPLL0_VOTES));
    CHECK(cbs.lock_word == 0u);
    /* Second call sees GPB_GPLL0_VOTES already set under lock -> no write, no 10 us delay. */
    gpb_gmu_clocks_on_locked(&cb_io, &cb_r, &cb_k, &cb_o, &cbs.lock_word, GPB_GCC_VOTE_OWNER_GPU);
    CHECK(cb_o.failed == 0 && cb_o.step == 7u);
    CHECK(cbs.saw_locked_owner == 2u && cbs.gcc_vote_writes == 1u && cbs.delay10_calls == 1u);
    CHECK(cbs.lock_word == 0u);

    printf("  [8/8] A735 core-count/max_mhz/LPM cap, refused-vote suppression & GCC PLL lock PASS\n");
}

/* ---- Group 9: PR #20 CXSD hardening (GpuPowerBoard CFG_GDSCR bit 16 + TCM_RET_CNTL != 1) ---- */
static void testPr20CxsdHardening()
{
    /* 9A: gpb_run() mode 3 polls GPB_CC_CX_CFG_GDSCR (0x9090) bit 16 (POWER_UP_COMPLETE). */
    struct GpbSim {
        uint32_t cfg_gdscr = 0u;
        uint32_t hw_ctrl = 0u;
        uint32_t cx_gdscr = GPB_GDSC_SW_COLLAPSE;
        uint32_t smmu_clk = GPB_CBCR_CLK_OFF;
        uint32_t ahb_clk = GPB_CBCR_CLK_OFF;
        unsigned cfg_polls = 0u;
        bool set_cfg_on_enable = true;
        bool set_hwctrl_on_enable = false;

        static int rd(void *c, unsigned w, uint32_t off, uint32_t *out)
        {
            auto *s = static_cast<GpbSim *>(c);
            *out = 0u;
            if (w == GPB_WIN_GCC_GPU && off == GPB_GCC_GPU_CFG_AHB) { *out = GPB_CBCR_ENABLE; return 0; }
            if (w == GPB_WIN_GPUCC) {
                if (off == GPB_CC_CX_GDSCR) { *out = s->cx_gdscr; return 0; }
                if (off == GPB_CC_CX_CFG_GDSCR) { ++s->cfg_polls; *out = s->cfg_gdscr; return 0; }
                if (off == GPB_CC_CX_GDS_HW_CTRL) { *out = s->hw_ctrl; return 0; }
                if (off == GPB_CC_SMMU_VOTE_CLK) { *out = s->smmu_clk; return 0; }
                if (off == GPB_CC_AHB_CLK) { *out = s->ahb_clk; return 0; }
            }
            if (w == GPB_WIN_SMMU && off == GPB_SMMU_ID0) { *out = 4u; return 0; }
            return 0;
        }
        static int wr(void *c, unsigned w, uint32_t off, uint32_t val)
        {
            auto *s = static_cast<GpbSim *>(c);
            if (w == GPB_WIN_GPUCC) {
                if (off == GPB_CC_CX_GDSCR) {
                    s->cx_gdscr = val;
                    if (!(val & GPB_GDSC_SW_COLLAPSE)) {
                        if (s->set_cfg_on_enable) s->cfg_gdscr = GPB_GDSC_POWER_UP_COMPLETE;
                        if (s->set_hwctrl_on_enable) s->hw_ctrl = GPB_GDSC_PWR_ON;
                    }
                } else if (off == GPB_CC_SMMU_VOTE_CLK && (val & GPB_CBCR_ENABLE)) {
                    s->smmu_clk = GPB_CBCR_ENABLE;
                } else if (off == GPB_CC_AHB_CLK && (val & GPB_CBCR_ENABLE)) {
                    s->ahb_clk = GPB_CBCR_ENABLE;
                }
            }
            return 0;
        }
        static void delay(void *, unsigned) {}
    };

    const unsigned haveAll = (1u << GPB_WIN_GCC_GPU) | (1u << GPB_WIN_GPUCC) | (1u << GPB_WIN_SMMU);

    /* Case 1: CFG_GDSCR bit 16 sets while GDS_HW_CTRL bit 31 remains 0 -> MUST succeed! */
    GpbSim simOk{};
    simOk.set_cfg_on_enable = true;
    simOk.set_hwctrl_on_enable = false;
    gpb_io ioOk{&simOk, GpbSim::rd, GpbSim::wr, GpbSim::delay};
    gpb_result rOk{};
    gpb_run(&ioOk, 3u, haveAll, &rOk);
    CHECK(simOk.cfg_polls >= 1u);
    CHECK(rOk.powered_cx == 1u && rOk.powered_clocks == 1u);
    CHECK((rOk.cx_cfg_gdscr & GPB_GDSC_POWER_UP_COMPLETE) != 0u);
    CHECK(rOk.smmu == GPB_DONE);

    /* Case 2: GDS_HW_CTRL bit 31 sets while CFG_GDSCR bit 16 stays 0 -> MUST NOT declare CX powered! */
    GpbSim simBad{};
    simBad.set_cfg_on_enable = false;
    simBad.set_hwctrl_on_enable = true;
    gpb_io ioBad{&simBad, GpbSim::rd, GpbSim::wr, GpbSim::delay};
    gpb_result rBad{};
    gpb_run(&ioBad, 3u, haveAll, &rBad);
    CHECK(simBad.cfg_polls > 1u);
    CHECK(rBad.powered_cx == 0u);
    CHECK(rBad.smmu == GPB_SKIPPED_PREREQ);

    /* 9B: Silent CXSD check (TCM_RET_CNTL != 1 -> warm wake must escalate to cold restart). */
    struct TcmSim { uint32_t tcm = 1u; int rc = 0; } tcmSim;
    muyu_gpu_suspend::Ops tcmOps{};
    tcmOps.readReg = [](void *c, muyu_gpu_suspend::RegWin win, uint32_t off, uint32_t *out) -> int {
        auto *s = static_cast<TcmSim *>(c);
        CHECK(win == muyu_gpu_suspend::WinCxMisc);
        CHECK(off == muyu_gpu_suspend::kCxMiscRegTcmRetCntl * 4u);
        if (s->rc) return s->rc;
        *out = s->tcm;
        return 0;
    };
    uint32_t sampled = 0u;
    tcmSim.tcm = 1u;
    CHECK(muyu_gpu_suspend::isTcmRetentionIntact(tcmOps, &tcmSim, &sampled));
    CHECK(sampled == 1u);
    tcmSim.tcm = 0u; /* Silent CXSD collapse wiped TCM_RET_CNTL */
    CHECK(!muyu_gpu_suspend::isTcmRetentionIntact(tcmOps, &tcmSim, &sampled));
    CHECK(sampled == 0u);
    tcmSim.rc = -1;
    CHECK(!muyu_gpu_suspend::isTcmRetentionIntact(tcmOps, &tcmSim, &sampled));

    printf("  [9/9] PR #20 CXSD CFG_GDSCR bit 16 poll & TCM_RET_CNTL != 1 silent collapse check PASS\n");
}

int main()
{
    printf("gpu_kmd_isolation_sched_host:\n");
    testQueueHangIsolationAndWaitCount();
    testDeferredExitAndTickNopProbe();
    testDesktopWindowAndExactWait();
    testShadedSwitchTimeoutAndWatchdog();
    testKeptLockedBudget();
    testNullZeroPageGuardAndPowerGuards();
    testGpuWindowsAndSelectors();
    testCoreCountMaxMhzLpmVoteAndGccLock();
    testPr20CxsdHardening();
    printf("gpu_kmd_isolation_sched_host: PASS (all 9 groups)\n");
    return 0;
}
