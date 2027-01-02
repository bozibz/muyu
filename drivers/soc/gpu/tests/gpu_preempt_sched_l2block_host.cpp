/* SPDX-License-Identifier: MIT */
/* Host unit tests (ASan + UBSan) for Wave Z45 Track A GPU KMD:
 *  1. Safe opt-in default (muyu-gpu-turnip-preempt=0) & PR #654 NativeAdrenoRing::yield()
 *  2. MuyuGpuTurnipRings dual-ring preemption: PR #634 (low_until_=0 uncontested),
 *     PatienceNs=100ms / TurnNs=2ms contested turns, A7XX idleStuck nudgePreemptYield, timeout & restart
 *  3. Priority-aware GpuScheduler (Rank {Rest, Before, Desktop}, lanes_[2], hurry() transitive
 *     promotion, DesktopNs=33.3ms Rest gating, Low between-IB yields, cross-lane safety, dual rewind)
 *  4. ArmSmmu4KPaged 2 MiB L2 block mappings (map/lookup/audit/partial-unmap fail-closed/trim/rollback)
 *     + GpuSpace::reserve() 2 MiB alignment & single-TLBIASID unmap */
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
#include "MuyuGpuTurnipBridge.h"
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
int a830Block(void) { return A830WaitAwakened; }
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
        fprintf(stderr, "FAIL gpu_preempt_sched_l2block_host line %d: %s\n", line, msg);
        exit(1);
    }
}
#define CHECK(expr) checkEq((expr), #expr, __LINE__)

/* ---- Fake Dual-Ring + Preempt Hardware ---- */

struct FakeDualHw {
    alignas(4096) uint32_t ring_buf[2][8192] = {};
    alignas(4096) uint32_t memptrs[2][1024] = {};
    alignas(4096) uint8_t record[2][4096] = {};
    alignas(4096) uint8_t smmu_info[2][4096] = {};

    uint32_t hw_rptr = 0;
    uint32_t hw_wptr = 0;
    uint32_t rbbm_status = 0;
    uint32_t preempt_cntl = 0;
    uint32_t gmu_keepalive = 0;
    uint32_t gmu_ahb_fence = 0;
    uint32_t loaded_ring = 0;
    uint32_t wptr_writes = 0;
    uint32_t rearm_zero_writes = 0;
    bool auto_advance_rptr = true;

    static int ringWr32(void *c, uint32_t reg, uint32_t val)
    {
        auto *hw = static_cast<FakeDualHw *>(c);
        if (reg == 0x0807) {
            hw->hw_wptr = val;
            ++hw->wptr_writes;
            if (hw->auto_advance_rptr) {
                hw->hw_rptr = val;
                hw->memptrs[hw->loaded_ring][0] = val;
            }
        }
        return 0;
    }
    static int ringRd32(void *c, uint32_t reg, uint32_t *val)
    {
        auto *hw = static_cast<FakeDualHw *>(c);
        if (reg == 0x0806) *val = hw->hw_rptr;
        else if (reg == 0x0807) *val = hw->hw_wptr;
        else if (reg == 0x0210) *val = hw->rbbm_status;
        else if (reg == 0x08a0) *val = hw->preempt_cntl;
        else *val = 0u;
        return 0;
    }
    static int preemptWr32(void *c, uint32_t reg, uint32_t val)
    {
        auto *hw = static_cast<FakeDualHw *>(c);
        if (reg == 0x08a0) {
            if (val == 0 && (hw->preempt_cntl & 1u))
                ++hw->rearm_zero_writes;
            hw->preempt_cntl = val;
        }
        return 0;
    }
    static int gmuWr32(void *c, uint32_t reg, uint32_t val)
    {
        auto *hw = static_cast<FakeDualHw *>(c);
        if (reg == 0x1f8c4) hw->gmu_keepalive = val;
        return 0;
    }
    static int gmuRd32(void *c, uint32_t reg, uint32_t *val)
    {
        auto *hw = static_cast<FakeDualHw *>(c);
        if (reg == 0x23b10) *val = hw->gmu_ahb_fence;
        else *val = 0u;
        return 0;
    }
    static int bar(void *) { return 0; }
    static int pub(void *, const volatile uint32_t *, size_t) { return 0; }
    static int acq(void *, volatile uint32_t *, size_t) { return 0; }
    static uint64_t nowUs(void *) { return gNowNs / 1000ull; }

    void finishSwitch(unsigned target)
    {
        loaded_ring = target;
        preempt_cntl &= ~1u; /* clear STOP bit */
        hw_wptr = NativeAdrenoPreempt::recordWptr(record[target]);
        if (auto_advance_rptr) {
            hw_rptr = hw_wptr;
            memptrs[target][0] = hw_wptr;
        }
    }
    void advanceFence(unsigned lane, uint32_t seq)
    {
        __atomic_store_n(&memptrs[lane][1], seq, __ATOMIC_RELEASE);
    }
};

/* ---- Group 1: Opt-in default 0 & PR #654 NativeAdrenoRing::yield() ---- */
static void testPreemptDefaultAndYield()
{
    CHECK(muyuGpuTurnipDefaultPreempt(false, 0u));
    CHECK(!muyuGpuTurnipDefaultPreempt(true, 0u));
    CHECK(muyuGpuTurnipDefaultPreempt(true, 2u));
    CHECK(muyuGpuTurnipDefaultPreempt(true, 1u));
    CHECK(muyuGpuTurnipDefaultGl(true) == 1u);
    CHECK(muyuGpuTurnipDefaultGl(false) == 1u);
    CHECK(!muyuGpuTurnipDefaultAbVote(false, 0u));
    CHECK(!muyuGpuTurnipDefaultAbVote(true, 0u));
    CHECK(!muyuGpuTurnipDefaultAbVote(true, 2u));
    CHECK(muyuGpuTurnipDefaultAbVote(true, 1u));

    FakeDualHw hw;
    NativeAdrenoRing ring;
    const NativeAdrenoRingIo rio{&hw, FakeDualHw::ringWr32, FakeDualHw::ringRd32, FakeDualHw::bar, nullptr, nullptr};
    const NativeAdrenoRingCache rcache{&hw, FakeDualHw::pub, FakeDualHw::acq};
    CHECK(ring.attach(&rio, &rcache, hw.ring_buf[0], sizeof(hw.ring_buf[0]), 0x200000,
                      hw.memptrs[0], sizeof(hw.memptrs[0]), 0x300000) == kIOReturnSuccess);
    CHECK(ring.setPreempt(0x10000000, 0x20000000, 0x300008) == kIOReturnSuccess);

    /* Simulate pairClocks() BR-only CP_REG_TO_MEM followed by PR #654 yield(). */
    uint32_t words[6] = {};
    CHECK(AdrenoPM4Type7(0x17u, 1u, &words[0]) == AdrenoPM4Success);
    words[1] = 1u; /* BR only */
    CHECK(AdrenoPM4Type7(0x3eu, 3u, &words[2]) == AdrenoPM4Success);
    words[3] = 0x0980u | (2u << 18) | (1u << 30);
    words[4] = 0x302ff8u;
    words[5] = 0u;
    CHECK(ring.submitUnfenced(words, 6u) == kIOReturnSuccess);

    const uint32_t before = ring.writePointer();
    CHECK(ring.yield() == kIOReturnSuccess);
    const uint32_t after = ring.writePointer();
    CHECK(((after - before) & 8191u) == 7u);

    uint32_t emitted[7] = {};
    ring.peekRing(before, emitted, 7u);
    uint32_t hdr_tc = 0, hdr_yield = 0;
    CHECK(AdrenoPM4Type7(0x17u, 1u, &hdr_tc) == AdrenoPM4Success);
    CHECK(AdrenoPM4Type7(0x6bu, 4u, &hdr_yield) == AdrenoPM4Success);
    CHECK(emitted[0] == hdr_tc);
    CHECK(emitted[1] == 3u); /* BOTH */
    CHECK(emitted[2] == hdr_yield);
    CHECK(emitted[3] == 0u && emitted[4] == 0u && emitted[5] == 1u && emitted[6] == 0u);

    uint32_t rptr = 999999u;
    CHECK(ring.currentRptr(&rptr) == kIOReturnSuccess);
    CHECK(rptr == after);
}

/* ---- Group 2: MuyuGpuTurnipRings (PR #634, PatienceNs/TurnNs, A7XX idleStuck nudge, timeout & restart) ---- */
static void testTurnipRingsPreemptPolicy()
{
    gNowNs = 1000000000ull; /* 1.0 s */
    FakeDualHw hw;
    NativeAdrenoRing r0, r1;
    const NativeAdrenoRingIo rio{&hw, FakeDualHw::ringWr32, FakeDualHw::ringRd32, FakeDualHw::bar, nullptr, nullptr};
    const NativeAdrenoRingCache rcache{&hw, FakeDualHw::pub, FakeDualHw::acq};
    CHECK(r0.attach(&rio, &rcache, hw.ring_buf[0], sizeof(hw.ring_buf[0]), 0x200000,
                    hw.memptrs[0], sizeof(hw.memptrs[0]), 0x300000) == kIOReturnSuccess);
    CHECK(r1.attachSecondary(&rio, &rcache, hw.ring_buf[1], sizeof(hw.ring_buf[1]), 0x30000000,
                             hw.memptrs[1], sizeof(hw.memptrs[1]), 0x30008000) == kIOReturnSuccess);
    CHECK(r0.setPreempt(0x10000000, 0x20000000, 0x300008) == kIOReturnSuccess);
    CHECK(r1.setPreempt(0x10600000, 0x20001000, 0x30008008) == kIOReturnSuccess);

    MuyuGpuTurnipRings rings;
    MuyuGpuTurnipRingsConfig cfg{};
    cfg.ring[0] = &r0;
    cfg.ring[1] = &r1;
    cfg.io = {&hw, FakeDualHw::preemptWr32, FakeDualHw::ringRd32, FakeDualHw::bar,
              &hw, FakeDualHw::gmuWr32, FakeDualHw::gmuRd32};
    cfg.pages.record[0] = 0x10000000;
    cfg.pages.record[1] = 0x10600000;
    cfg.pages.smmu_info[0] = 0x20000000;
    cfg.pages.smmu_info[1] = 0x20001000;
    cfg.pages.record_cpu[0] = hw.record[0];
    cfg.pages.record_cpu[1] = hw.record[1];
    cfg.pages.smmu_cpu[0] = hw.smmu_info[0];
    cfg.pages.smmu_cpu[1] = hw.smmu_info[1];
    cfg.ttbr0 = 0x80000000ull | (UINT64_C(2) << 48);
    cfg.asid = 2u;
    cfg.now_us = FakeDualHw::nowUs;
    cfg.clock_cookie = &hw;

    uint32_t poll_calls = 0;
    cfg.schedule_poll = [](void *c, uint64_t) { ++*static_cast<uint32_t *>(c); };
    cfg.poll_cookie = &poll_calls;

    CHECK(rings.init(cfg) == kIOReturnSuccess);
    CHECK(rings.active() && rings.current() == MuyuGpuTurnipRings::High && !rings.inFlight());

    /* A. PR #634: Uncontested switch High -> Low MUST clear low_until_ = 0 so High preempts immediately! */
    CHECK(rings.turn(false, true) == kIOReturnSuccess);
    CHECK(rings.inFlight());
    CHECK(hw.gmu_keepalive == 1u);
    CHECK((hw.preempt_cntl & 1u) == 1u);

    hw.finishSwitch(1);
    CHECK(rings.complete(false, true));
    CHECK(!rings.inFlight());
    CHECK(rings.current() == MuyuGpuTurnipRings::Low);
    CHECK(hw.gmu_keepalive == 0u);
    CHECK(rings.lowUntilNs() == 0ull); /* PR #634 invariant! */
    CHECK(rings.stats().uncontested_low == 1u);

    /* High arrives 10 us later -> MUST preempt Low immediately (no 2 ms TurnNs block)! */
    gNowNs += 10000ull;
    CHECK(rings.turn(true, true) == kIOReturnSuccess);
    CHECK(rings.inFlight());
    CHECK(rings.stats().high_preempts == 1u);
    hw.finishSwitch(0);
    CHECK(rings.complete(true, true));
    CHECK(rings.current() == MuyuGpuTurnipRings::High);

    /* B. Contested switch High -> Low: waits PatienceNs (50 ms default), then protects Low for TurnNs (750 us default). */
    CHECK(MuyuGpuTurnipRings::PatienceNs == UINT64_C(50000000));
    CHECK(MuyuGpuTurnipRings::TurnNs == UINT64_C(750000));
    CHECK(rings.patienceNs() == MuyuGpuTurnipRings::PatienceNs);
    CHECK(rings.turnNs() == MuyuGpuTurnipRings::TurnNs);
    CHECK(rings.turn(true, true) == kIOReturnSuccess);
    CHECK(!rings.inFlight());
    CHECK(rings.lowWaitedSinceNs() == gNowNs);

    gNowNs += 25000000ull; /* +25 ms < 50 ms */
    CHECK(rings.turn(true, true) == kIOReturnSuccess);
    CHECK(!rings.inFlight());

    gNowNs += 25000000ull; /* +50 ms == PatienceNs -> contested switch to Low! */
    CHECK(rings.turn(true, true) == kIOReturnSuccess);
    CHECK(rings.inFlight());
    hw.finishSwitch(1);
    const uint64_t arrived_ns = gNowNs;
    CHECK(rings.complete(true, true));
    CHECK(rings.current() == MuyuGpuTurnipRings::Low);
    CHECK(rings.lowUntilNs() == arrived_ns + MuyuGpuTurnipRings::TurnNs);
    CHECK(rings.stats().contested_low == 1u);

    /* 400 us into Low's 750 us TurnNs slice: High must wait. */
    gNowNs += 400000ull;
    CHECK(rings.turn(true, true) == kIOReturnSuccess);
    CHECK(!rings.inFlight());
    CHECK(rings.current() == MuyuGpuTurnipRings::Low);

    /* 750 us elapsed: High preempts back! */
    gNowNs += 350000ull;
    CHECK(rings.turn(true, true) == kIOReturnSuccess);
    CHECK(rings.inFlight());
    hw.finishSwitch(0);
    CHECK(rings.complete(true, false));
    CHECK(rings.current() == MuyuGpuTurnipRings::High);

    /* B2. Runtime override & clamping for low_turn_us / low_patience_ms. */
    MuyuGpuTurnipRings rings_ov;
    MuyuGpuTurnipRingsConfig ov_cfg = cfg;
    ov_cfg.low_turn_us = 2000u;     /* rollback value */
    ov_cfg.low_patience_ms = 100u;  /* rollback value */
    CHECK(rings_ov.init(ov_cfg) == kIOReturnSuccess);
    CHECK(rings_ov.turnNs() == UINT64_C(2000000));
    CHECK(rings_ov.patienceNs() == UINT64_C(100000000));
    MuyuGpuTurnipRings rings_lo, rings_hi;
    ov_cfg.low_turn_us = 1u;
    ov_cfg.low_patience_ms = 1u;
    CHECK(rings_lo.init(ov_cfg) == kIOReturnSuccess);
    CHECK(rings_lo.turnNs() == UINT64_C(100000));
    CHECK(rings_lo.patienceNs() == UINT64_C(10000000));
    ov_cfg.low_turn_us = 999999u;
    ov_cfg.low_patience_ms = 999999u;
    CHECK(rings_hi.init(ov_cfg) == kIOReturnSuccess);
    CHECK(rings_hi.turnNs() == UINT64_C(10000000));
    CHECK(rings_hi.patienceNs() == UINT64_C(500000000));

    /* C. A7XX SQE idle-stuck quirk: STOP=1, RBBM_STATUS=1, RPTR==WPTR -> rearm + nudgePreemptYield! */
    hw.auto_advance_rptr = true;
    hw.rbbm_status = 1u; /* idle except bit 0 */
    hw.hw_rptr = hw.hw_wptr = r0.writePointer();
    hw.memptrs[0][0] = hw.hw_rptr;
    const uint32_t wptr_before_nudge = r0.writePointer();

    CHECK(rings.turn(false, true) == kIOReturnSuccess);
    CHECK(rings.inFlight());

    /* Advance past NudgeFirstUs (1000 us) with STOP still stuck set. */
    gNowNs += 1500000ull;
    CHECK(rings.turn(false, true) == kIOReturnSuccess);
    CHECK(rings.stats().nudges == 1u);
    CHECK(hw.rearm_zero_writes >= 1u);
    CHECK(((r0.writePointer() - wptr_before_nudge) & 8191u) == 32u); /* 32-word A7XX nudge sequence */

    /* D. Hard switch timeout (> 100 ms) -> returns kIOReturnTimeout, then restart() cleanly resets. */
    gNowNs += 120000000ull;
    CHECK(rings.turn(false, true) == kIOReturnTimeout);
    CHECK(rings.stats().timeouts == 1u);

    CHECK(r0.restart(5u) == kIOReturnSuccess);
    CHECK(rings.restart(5u) == kIOReturnSuccess);
    CHECK(rings.current() == MuyuGpuTurnipRings::High);
    CHECK(!rings.inFlight());
    CHECK(rings.lowUntilNs() == 0ull);
    CHECK(hw.gmu_keepalive == 0u);
    CHECK(r0.current() && !r1.current());
}

/* ---- Group 3: Priority-Aware GpuScheduler + Dual-Ring GpuDevice ---- */

struct FakeSmmuSimple {
    uint32_t tlbival = 0;
    uint32_t tlbiasid = 0;
    uint32_t tlbsync = 0;
    static int rd32(void *, size_t off, uint32_t *v) { *v = (off & 0xfff) == 0x7f4 ? 0u : 0u; return 0; }
    static int rd64(void *, size_t, uint64_t *v) { *v = 0; return 0; }
    static int wr32(void *c, size_t off, uint32_t)
    {
        auto *s = static_cast<FakeSmmuSimple *>(c);
        if ((off & 0xfff) == 0x610) ++s->tlbiasid;
        else if ((off & 0xfff) == 0x7f0) ++s->tlbsync;
        return 0;
    }
    static int wr64(void *c, size_t off, uint64_t)
    {
        auto *s = static_cast<FakeSmmuSimple *>(c);
        if ((off & 0xfff) == 0x620) ++s->tlbival;
        return 0;
    }
    static int bar(void *) { return 0; }
    static IOReturn verify(void *, unsigned) { return kIOReturnSuccess; }
    static IOReturn fault(void *, unsigned) { return kIOReturnSuccess; }
};

struct FakeSurf {
    HostMemDesc *md;
    uint32_t id;
};

struct DualDeviceEnv {
    FakeSmmuSimple smmu;
    ArmSmmu4KIo smmu_io{&smmu, 0x40000, FakeSmmuSimple::rd32, FakeSmmuSimple::rd64,
                        FakeSmmuSimple::wr32, FakeSmmuSimple::wr64, FakeSmmuSimple::bar};
    FakeDualHw hw;
    NativeAdrenoRing r0, r1;
    MuyuGpuTurnipRings rings;
    GpuSpace space;
    GpuDevice device;
    FakeSurf *surfs[4] = {};
    uint32_t ring_failed_calls = 0;
    static DualDeviceEnv *gActive;

    static IOReturn svcAcquire(void *) { return kIOReturnSuccess; }
    static void svcRelease(void *) {}
    static bool svcAwake(void *) { return true; }
    static void svcPlaced(void *) {}
    static bool svcPolled(void *) { return false; }
    static void svcRingFailed(void *c) { ++static_cast<DualDeviceEnv *>(c)->ring_failed_calls; }
    static void svcLog(const char *) {}
    static bool svcSurface(void *, uint32_t id, void **surf, IOMemoryDescriptor **md, uint64_t *off, uint64_t *bytes)
    {
        for (FakeSurf *s : gActive->surfs) {
            if (s && s->id == id) {
                *surf = s; *md = s->md; *off = 0; *bytes = s->md->getLength();
                return true;
            }
        }
        return false;
    }
    static void *svcWatch(void *s) { return s; }
    static void svcWritten(void *) {}
    static void svcDone(void *, void *) {}
    static IOMemoryMap *svcMap(IOMemoryDescriptor *, void *, bool, uint64_t *addr)
    {
        *addr = 0x700000000ull;
        return reinterpret_cast<IOMemoryMap *>(uintptr_t(0x1234));
    }
    static void svcUnmap(IOMemoryMap *) {}
    static void svcPageDone(void *p) { delete static_cast<GpuPage *>(p); }

    void init(bool dual)
    {
        gActive = this;
        const NativeAdrenoRingIo rio{&hw, FakeDualHw::ringWr32, FakeDualHw::ringRd32, FakeDualHw::bar, nullptr, nullptr};
        const NativeAdrenoRingCache rcache{&hw, FakeDualHw::pub, FakeDualHw::acq};
        CHECK(r0.attach(&rio, &rcache, hw.ring_buf[0], sizeof(hw.ring_buf[0]), 0x200000,
                        hw.memptrs[0], sizeof(hw.memptrs[0]), 0x300000) == kIOReturnSuccess);
        /* Simulate bring-up fences already issued on r0 before GpuScheduler::init! */
        uint32_t bringup_f = 0;
        const uint32_t nop[2] = {0x70100001u, 0u};
        CHECK(r0.submit(nop, 2, &bringup_f) == kIOReturnSuccess);
        hw.advanceFence(0, bringup_f);

        GpuSpaceConfig sc{39, 40, UINT64_C(1) << 39, 0x100000000ull, UINT64_C(1) << 39, true};
        uint64_t root = 0;
        CHECK(space.prepare(sc, &root) == kIOReturnSuccess);
        GpuSmmuBinding binding{{&smmu, &smmu_io, FakeSmmuSimple::verify, FakeSmmuSimple::fault}, 0, 2, 0x20000};
        CHECK(space.attach(binding) == kIOReturnSuccess);

        GpuDeviceConfig dc{};
        dc.ring = &r0;
        dc.space = &space;
        dc.info = muyuGpuBuildA735Info({true, true, true, UINT64_C(12) << 30});
        dc.info.budget_bytes = 256ull << 20;
        dc.output_bits = 40;
        dc.render_reserve = 64ull << 20;
        dc.surface_coherent = true;
        dc.services = {this, svcAcquire, svcRelease, svcAwake, svcPlaced, svcPolled, svcRingFailed, svcLog,
                       svcSurface, svcWatch, svcWritten, svcDone, svcMap, svcUnmap, svcPageDone};

        if (dual) {
            CHECK(r1.attachSecondary(&rio, &rcache, hw.ring_buf[1], sizeof(hw.ring_buf[1]), 0x30000000,
                                     hw.memptrs[1], sizeof(hw.memptrs[1]), 0x30008000) == kIOReturnSuccess);
            CHECK(r0.setPreempt(0x10000000, 0x20000000, 0x300008) == kIOReturnSuccess);
            CHECK(r1.setPreempt(0x10600000, 0x20001000, 0x30008008) == kIOReturnSuccess);
            MuyuGpuTurnipRingsConfig rcfg{};
            rcfg.ring[0] = &r0;
            rcfg.ring[1] = &r1;
            rcfg.io = {&hw, FakeDualHw::preemptWr32, FakeDualHw::ringRd32, FakeDualHw::bar,
                       &hw, FakeDualHw::gmuWr32, FakeDualHw::gmuRd32};
            rcfg.pages.record[0] = 0x10000000;
            rcfg.pages.record[1] = 0x10600000;
            rcfg.pages.smmu_info[0] = 0x20000000;
            rcfg.pages.smmu_info[1] = 0x20001000;
            rcfg.pages.record_cpu[0] = hw.record[0];
            rcfg.pages.record_cpu[1] = hw.record[1];
            rcfg.pages.smmu_cpu[0] = hw.smmu_info[0];
            rcfg.pages.smmu_cpu[1] = hw.smmu_info[1];
            rcfg.ttbr0 = root | (UINT64_C(2) << 48);
            rcfg.asid = 2u;
            rcfg.now_us = FakeDualHw::nowUs;
            rcfg.clock_cookie = &hw;
            CHECK(rings.init(rcfg) == kIOReturnSuccess);
            dc.low_ring = &r1;
            dc.preempt = rings.ops();
        }
        CHECK(device.start(dc) == kIOReturnSuccess);
    }
};
DualDeviceEnv *DualDeviceEnv::gActive = nullptr;

static unsigned countOpcodeInRing(const NativeAdrenoRing &ring, uint32_t from, uint32_t to, uint32_t opcode)
{
    uint32_t count = 0;
    const uint32_t mask = 8191u;
    for (uint32_t at = from; at != to; at = (at + 1u) & mask) {
        uint32_t w = 0;
        ring.peekRing(at, &w, 1u);
        if ((w >> 28) == 7u && ((w >> 16) & 0x7fu) == opcode)
            ++count;
    }
    return count;
}

static void testPrioritySchedulerDualRing()
{
    gNowNs = 2000000000ull; /* 2.0 s */
    DualDeviceEnv env;
    env.init(true);

    FakeSurf s1{new HostMemDesc(65536, 16384), 101};
    FakeSurf s2{new HostMemDesc(65536, 16384), 102};
    env.surfs[0] = &s1;
    env.surfs[1] = &s2;

    auto *p_app1 = new GpuPage{};
    auto *p_app2 = new GpuPage{};
    auto *p_ws = new GpuPage{};
    GpuConnection *app1 = env.device.open(p_app1, p_app1, 201, "App1", false);
    GpuConnection *app2 = env.device.open(p_app2, p_app2, 202, "App2", false);
    GpuConnection *ws = env.device.open(p_ws, p_ws, 2, "WindowServer", true);

    GpuBoCreate ib_req{0, 16384, GpuBoNew, GpuBoNoCpu};
    GpuBoCreated ib1{}, ib2{}, ibw{};
    CHECK(env.device.createBo(app1, reinterpret_cast<void *>(1), ib_req, &ib1) == kIOReturnSuccess);
    CHECK(env.device.createBo(app2, reinterpret_cast<void *>(2), ib_req, &ib2) == kIOReturnSuccess);
    CHECK(env.device.createBo(ws, reinterpret_cast<void *>(3), ib_req, &ibw) == kIOReturnSuccess);

    GpuBoCreated s1_a1{}, s1_a2{}, s2_a2{}, s2_ws{};
    CHECK(env.device.createBo(app1, reinterpret_cast<void *>(1), {101, 0, GpuBoSurface, 0}, &s1_a1) == kIOReturnSuccess);
    CHECK(env.device.createBo(app2, reinterpret_cast<void *>(2), {101, 0, GpuBoSurface, 0}, &s1_a2) == kIOReturnSuccess);
    CHECK(env.device.createBo(app2, reinterpret_cast<void *>(2), {102, 0, GpuBoSurface, 0}, &s2_a2) == kIOReturnSuccess);
    CHECK(env.device.createBo(ws, reinterpret_cast<void *>(3), {102, 0, GpuBoSurface, 0}, &s2_ws) == kIOReturnSuccess);
    drainHostCalls();

    GpuQueueCreated q1{}, q2{}, qw{};
    CHECK(env.device.createQueue(app1, &q1) == kIOReturnSuccess);
    CHECK(env.device.createQueue(app2, &q2) == kIOReturnSuccess);
    CHECK(env.device.createQueue(ws, &qw) == kIOReturnSuccess);

    /* 1. Multi-IB Rest job goes to Low ring with ALL IBs contiguous (NO mid-IB CP_THREAD_CONTROL
     *    or CP_CONTEXT_SWITCH_YIELD that would corrupt Turnip tu_cs chunk state) and 1 trailing
     *    submission-boundary yield from emitFramedFence(); Desktop goes to High similarly. */
    struct Submit3Ib { GpuSubmit h; GpuIb ib[3]; };
    Submit3Ib low3{{q1.handle, 3, 0, 0, 0}, {{ib1.iova, 4, 0}, {ib1.iova, 4, 0}, {ib1.iova, 4, 0}}};
    const uint32_t r1_before = env.r1.writePointer();
    const uint32_t r0_subs_before = env.r0.submissions();
    uint64_t val = 0;
    CHECK(env.device.submit(app1, &low3, sizeof(low3), &val) == kIOReturnSuccess && val == 1);
    CHECK(env.r1.submissions() == 1u);
    CHECK(env.r0.submissions() == r0_subs_before);
    /* Exactly 1 submission-boundary CP_CONTEXT_SWITCH_YIELD (zero mid-IB yields) and 3 contiguous IBs. */
    CHECK(countOpcodeInRing(env.r1, r1_before, env.r1.writePointer(), 0x6bu) == 1u);
    CHECK(countOpcodeInRing(env.r1, r1_before, env.r1.writePointer(), 0x3fu) == 3u);
    /* Complete switch to Low and finish job 1. */
    CHECK(env.rings.inFlight());
    env.hw.finishSwitch(1);
    env.device.preemptCompleted();
    env.hw.advanceFence(1, env.r1.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_app1->slots[q1.value_slot] == 1);

    /* Multi-IB Desktop job goes to High ring with ONLY the 1 trailing framed yield (no between-IB yields). */
    Submit3Ib hi3{{qw.handle, 3, 0, 0, 0}, {{ibw.iova, 4, 0}, {ibw.iova, 4, 0}, {ibw.iova, 4, 0}}};
    const uint32_t r0_before = env.r0.writePointer();
    CHECK(env.device.submit(ws, &hi3, sizeof(hi3), &val) == kIOReturnSuccess && val == 1);
    CHECK(env.r0.submissions() == r0_subs_before + 1u);
    CHECK(countOpcodeInRing(env.r0, r0_before, env.r0.writePointer(), 0x6bu) == 1u);
    /* Uncontested Low -> High switch completes immediately. */
    CHECK(env.rings.inFlight());
    env.hw.finishSwitch(0);
    env.device.preemptCompleted();
    env.hw.advanceFence(0, env.r0.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_ws->slots[qw.value_slot] == 1);

    /* 2. Z73-C 3-tier Rest pipelining:
     *    - While Desktop is actually in flight (desktop_ > 0): strict depth 1 on Low.
     *    - Once Desktop finishes (desktop_ == 0) within DesktopNs (5 ms): depth 2 pipelining!
     *    - Past DesktopNs (>= 5 ms, !desktopActive): depth 3 pipelining (RestIdleDepth=3)! */
    struct Submit1Ib { GpuSubmit h; GpuIb ib; };
    Submit1Ib ws_ping{{qw.handle, 1, 0, 0, 0}, {ibw.iova, 4, 0}};
    Submit1Ib app1_job{{q1.handle, 1, 0, 0, 0}, {ib1.iova, 4, 0}};
    CHECK(env.device.submit(ws, &ws_ping, sizeof(ws_ping), &val) == kIOReturnSuccess && val == 2);
    const uint32_t r1_subs0 = env.r1.submissions();
    CHECK(env.device.submit(app1, &app1_job, sizeof(app1_job), &val) == kIOReturnSuccess && val == 2);
    CHECK(env.device.submit(app1, &app1_job, sizeof(app1_job), &val) == kIOReturnSuccess && val == 3);
    CHECK(env.device.submit(app1, &app1_job, sizeof(app1_job), &val) == kIOReturnSuccess && val == 4);
    CHECK(env.r1.submissions() == r1_subs0 + 1u); /* ONLY 1 Rest job in flight while Desktop is on Ring 0! */

    /* Finish Desktop frame -> desktop_ == 0 within 5 ms DesktopNs -> 2nd Rest job enters immediately (depth 2), 3rd waits! */
    env.hw.advanceFence(0, env.r0.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(env.r1.submissions() == r1_subs0 + 2u);

    /* Advance past DesktopNs (5 ms -> 6 ms) and retire/drive -> 3rd Rest job enters (RestIdleDepth=3)! */
    gNowNs += 6000000ull;
    env.device.retired();
    CHECK(env.r1.submissions() == r1_subs0 + 3u);
    if (env.rings.inFlight()) { env.hw.finishSwitch(1); env.device.preemptCompleted(); }
    env.hw.advanceFence(1, env.r1.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_app1->slots[q1.value_slot] == 4);

    /* 3. Transitive hurry(): App1 (writes S1) -> App2 (reads S1, writes S2) -> WindowServer (reads S2).
     * Gate App1 on an unsignalled event so all 3 jobs are in the queue/held, then signal ->
     * hurry() MUST promote BOTH App1 and App2 to Before (running on High ring, zero Low submissions!). */
    GpuEventCreated ev{};
    CHECK(env.device.createEvent(app1, nullptr, 0, &ev) == kIOReturnSuccess);
    struct Submit1Ib1Surf1Wait { GpuSubmit h; GpuIb ib; GpuSurfaceUse su; GpuPoint w; };
    struct Submit1Ib2Surf { GpuSubmit h; GpuIb ib; GpuSurfaceUse su[2]; };
    struct Submit1Ib1Surf { GpuSubmit h; GpuIb ib; GpuSurfaceUse su; };

    /* Ensure we're back on High first. */
    if (env.rings.current() != 0) {
        Submit1Ib ping{{qw.handle, 1, 0, 0, 0}, {ibw.iova, 4, 0}};
        CHECK(env.device.submit(ws, &ping, sizeof(ping), &val) == kIOReturnSuccess);
        env.hw.finishSwitch(0);
        env.device.preemptCompleted();
        env.hw.advanceFence(0, env.r0.lastSubmitted());
        env.device.completed();
        env.device.retired();
    }

    const uint32_t r0_pre_hurry = env.r0.submissions();
    const uint32_t r1_pre_hurry = env.r1.submissions();

    /* Hold the scheduler while we line up A1 -> A2 -> W so hurry() acts on pending_ jobs! */
    env.device.halt(true);
    Submit1Ib1Surf1Wait a1{{q1.handle, 1, 1, 1, 0}, {ib1.iova, 4, 0}, {s1_a1.handle, GpuSurfaceWrite, 0}, {ev.handle, 1}};
    CHECK(env.device.submit(app1, &a1, sizeof(a1), &val) == kIOReturnSuccess);
    /* Signal event so A1 enters pending_ while halted. */
    CHECK(env.device.signal(app1, {ev.handle, 1}) == kIOReturnSuccess);
    Submit1Ib2Surf a2{{q2.handle, 1, 2, 0, 0}, {ib2.iova, 4, 0},
                      {{s1_a2.handle, GpuSurfaceRead, 0}, {s2_a2.handle, GpuSurfaceWrite, 0}}};
    CHECK(env.device.submit(app2, &a2, sizeof(a2), &val) == kIOReturnSuccess);
    Submit1Ib1Surf w1{{qw.handle, 1, 1, 0, 0}, {ibw.iova, 4, 0}, {s2_ws.handle, GpuSurfaceRead, 0}};
    CHECK(env.device.submit(ws, &w1, sizeof(w1), &val) == kIOReturnSuccess);
    env.device.halt(false);
    env.device.retired();

    /* All 3 jobs (A1, A2, W1) MUST have emitted onto High ring (r0), ZERO onto Low ring (r1)! */
    CHECK(env.r0.submissions() == r0_pre_hurry + 3u);
    CHECK(env.r1.submissions() == r1_pre_hurry);
    env.hw.advanceFence(0, env.r0.lastSubmitted());
    env.device.completed();
    env.device.retired();

    /* 4. Cross-lane hazard safety: App1 writes S1 on Low (still running); WS reads S1 ->
     * MUST NOT emit WS onto High until Low completes S1! */
    const uint32_t r0_pre_cross = env.r0.submissions();
    const uint32_t r1_pre_cross = env.r1.submissions();
    Submit1Ib1Surf a1_low{{q1.handle, 1, 1, 0, 0}, {ib1.iova, 4, 0}, {s1_a1.handle, GpuSurfaceWrite, 0}};
    CHECK(env.device.submit(app1, &a1_low, sizeof(a1_low), &val) == kIOReturnSuccess);
    CHECK(env.r1.submissions() == r1_pre_cross + 1u);

    /* Now WS reads S1 while a1_low is still running on Low ring! */
    GpuBoCreated s1_ws{};
    CHECK(env.device.createBo(ws, reinterpret_cast<void *>(3), {101, 0, GpuBoSurface, 0}, &s1_ws) == kIOReturnSuccess);
    Submit1Ib1Surf w_cross{{qw.handle, 1, 1, 0, 0}, {ibw.iova, 4, 0}, {s1_ws.handle, GpuSurfaceRead, 0}};
    CHECK(env.device.submit(ws, &w_cross, sizeof(w_cross), &val) == kIOReturnSuccess);
    CHECK(env.r0.submissions() == r0_pre_cross); /* HELD safely until Low finishes S1! */

    /* Complete Low job -> WS immediately emits onto High! */
    if (env.rings.inFlight()) { env.hw.finishSwitch(1); env.device.preemptCompleted(); }
    env.hw.advanceFence(1, env.r1.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(env.r0.submissions() == r0_pre_cross + 1u);
    if (env.rings.inFlight()) { env.hw.finishSwitch(0); env.device.preemptCompleted(); }
    env.hw.advanceFence(0, env.r0.lastSubmitted());
    env.device.completed();
    env.device.retired();

    /* 5. Dual-ring rewind(): Low job hangs while active lane == Low, High job replays cleanly! */
    gNowNs += 50000000ull; /* idle Desktop */
    CHECK(env.device.submit(app1, &app1_job, sizeof(app1_job), &val) == kIOReturnSuccess);
    if (env.rings.inFlight()) { env.hw.finishSwitch(1); env.device.preemptCompleted(); }
    CHECK(env.rings.current() == MuyuGpuTurnipRings::Low);
    Submit1Ib ws_job{{qw.handle, 1, 0, 0, 0}, {ibw.iova, 4, 0}};
    uint64_t ws_val = 0;
    CHECK(env.device.submit(ws, &ws_job, sizeof(ws_job), &ws_val) == kIOReturnSuccess);

    env.device.halt(true);
    uint32_t replayed = 0;
    CHECK(env.device.rewind(true, &replayed) == 1u);
    CHECK(replayed == 1u); /* WS job replayed, App1 hung job skipped! */
    const uint32_t done_seq = env.device.lastSubmitted();
    env.hw.loaded_ring = 0; /* GPU reset reloads ring 0 as active CP ring */
    CHECK(env.r0.restart(done_seq) == kIOReturnSuccess);
    CHECK(env.rings.restart(done_seq) == kIOReturnSuccess);
    env.device.halt(false);
    env.device.retired();
    env.hw.advanceFence(0, env.r0.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_ws->slots[qw.value_slot] == ws_val);

    /* 6. Watchdog monotonic retiredCount() when Low retires a lower seqno than High's seenFence() (#289.2).
     * With bcaafbf0 active, Desktop remains active while in-flight, so queue both Rest jobs while Desktop is idle
     * (RingDepth=2) and then submit the higher-seqno Desktop job onto High. */
    gNowNs += 50000000ull; /* idle Desktop so Rest gets RingDepth=2 */
    CHECK(env.device.submit(app1, &app1_job, sizeof(app1_job), &val) == kIOReturnSuccess);
    const uint32_t low_seq1 = env.r1.lastSubmitted();
    CHECK(env.device.submit(app1, &app1_job, sizeof(app1_job), &val) == kIOReturnSuccess);
    const uint32_t low_seq2 = env.r1.lastSubmitted();
    CHECK(low_seq2 > low_seq1);
    CHECK(env.device.submit(ws, &ws_job, sizeof(ws_job), &ws_val) == kIOReturnSuccess);
    const uint32_t hi_seq = env.r0.lastSubmitted();
    CHECK(hi_seq > low_seq2);
    const uint64_t retired_before = env.device.retiredCount();
    /* High finishes hi_seq FIRST -> seenFence becomes hi_seq, retiredCount advances +1. */
    env.hw.advanceFence(0, hi_seq);
    env.device.completed();
    CHECK(env.device.seenFence() == hi_seq);
    CHECK(env.device.retiredCount() == retired_before + 1u);
    /* Now Low finishes low_seq1 (< hi_seq!) -> seenFence stays hi_seq, retiredCount MUST advance +2! */
    env.hw.advanceFence(1, low_seq1);
    env.device.completed();
    CHECK(env.device.seenFence() == hi_seq);
    CHECK(env.device.retiredCount() == retired_before + 2u);
    /* Drain low_seq2 cleanly. */
    if (env.rings.inFlight()) { env.hw.finishSwitch(1); env.device.preemptCompleted(); }
    env.hw.advanceFence(1, low_seq2);
    env.device.completed();
    env.device.retired();
    CHECK(env.device.retiredCount() == retired_before + 3u);

    /* 7. Full ring on High while Low is loaded MUST still invoke preempt_.turn() without ring_failed (#289.1). */
    CHECK(env.rings.current() == MuyuGpuTurnipRings::Low || env.rings.current() == MuyuGpuTurnipRings::High);
    if (env.rings.current() != MuyuGpuTurnipRings::Low) {
        gNowNs += 50000000ull;
        CHECK(env.device.submit(app1, &app1_job, sizeof(app1_job), &val) == kIOReturnSuccess);
        CHECK(env.rings.inFlight());
        env.hw.finishSwitch(1);
        env.device.preemptCompleted();
    }
    CHECK(env.rings.current() == MuyuGpuTurnipRings::Low);
    /* Freeze r0 RPTR so High ring fills up completely across multiple WS queues and hits kIOReturnNoResources. */
    env.hw.auto_advance_rptr = false;
    env.hw.memptrs[0][0] = env.r0.writePointer();
    struct Submit100Ib { GpuSubmit h; GpuIb ib[100]; };
    Submit100Ib big_ws{};
    for (unsigned i = 0; i < 100u; ++i) big_ws.ib[i] = {ibw.iova, 4, 0};
    env.device.halt(true);
    /* Queue 16 separate WS queues x 2 jobs (32 jobs x ~450 dwords = ~14400 dwords > 8192-dword ring0!). */
    for (unsigned q = 0; q < 16u; ++q) {
        GpuQueueCreated qx{};
        CHECK(env.device.createQueue(ws, &qx) == kIOReturnSuccess);
        big_ws.h = {qx.handle, 100, 0, 0, 0};
        CHECK(env.device.submit(ws, &big_ws, sizeof(big_ws), &ws_val) == kIOReturnSuccess);
        CHECK(env.device.submit(ws, &big_ws, sizeof(big_ws), &ws_val) == kIOReturnSuccess);
    }
    const uint32_t switches_before = env.rings.stats().switches;
    env.ring_failed_calls = 0;
    env.device.halt(false);
    env.device.retired(); /* place() fills High ring -> hits ring-full -> MUST still call turn() to switch to High! */
    CHECK(env.ring_failed_calls == 0u);
    CHECK(env.rings.stats().switches == switches_before + 1u);
    CHECK(env.rings.inFlight());

    /* Unfreeze and drain all queued jobs cleanly. */
    env.hw.auto_advance_rptr = true;
    env.hw.finishSwitch(0);
    env.device.preemptCompleted();
    for (int step = 0; step < 8 && env.device.running(); ++step) {
        env.hw.memptrs[0][0] = env.r0.writePointer();
        env.hw.advanceFence(0, env.r0.lastSubmitted());
        env.hw.memptrs[1][0] = env.r1.writePointer();
        env.hw.advanceFence(1, env.r1.lastSubmitted());
        env.device.completed();
        env.device.retired();
        if (env.rings.inFlight()) {
            env.hw.finishSwitch(env.rings.current() ^ 1u);
            env.device.preemptCompleted();
        }
    }
    CHECK(!env.device.running());

    /* describe() works cleanly. */
    char desc[1024] = {};
    CHECK(env.device.describe(desc, sizeof(desc)) > 0);

    env.device.close(app1); env.device.forget(app1);
    env.device.close(app2); env.device.forget(app2);
    env.device.close(ws);   env.device.forget(ws);
    drainHostCalls();
    s1.md->release();
    s2.md->release();
}

/* ---- Group 4: 2 MiB L2 SMMU Block Mappings + GpuSpace 2 MiB Alignment ---- */

struct Pool4K {
    static constexpr size_t kCap = 128;
    alignas(4096) uint64_t pages[kCap][512];
    bool used[kCap] = {};
    static constexpr uint64_t kBase = 0x80000000ull;

    static int alloc(void *c, uint64_t *pa, volatile uint64_t **cpu)
    {
        auto *p = static_cast<Pool4K *>(c);
        for (size_t i = 0; i < kCap; ++i) {
            if (!p->used[i]) {
                p->used[i] = true;
                *pa = kBase + i * 4096ull;
                *cpu = p->pages[i];
                return 0;
            }
        }
        return 1;
    }
    static void rel(void *c, uint64_t pa, volatile uint64_t *)
    {
        auto *p = static_cast<Pool4K *>(c);
        const size_t idx = size_t((pa - kBase) / 4096ull);
        assert(idx < kCap && p->used[idx]);
        p->used[idx] = false;
    }
    static volatile uint64_t *cpuOf(void *c, uint64_t pa)
    {
        auto *p = static_cast<Pool4K *>(c);
        if (pa < kBase || pa >= kBase + kCap * 4096ull || (pa & 4095ull)) return nullptr;
        return p->pages[(pa - kBase) / 4096ull];
    }
    static int pub(void *, volatile uint64_t *, size_t) { return 0; }
    static int owns(void *, uint64_t pa, uint64_t bytes)
    {
        return pa < kBase + kCap * 4096ull && pa + bytes > kBase;
    }
    size_t live() const
    {
        size_t n = 0;
        for (bool u : used) if (u) ++n;
        return n;
    }
};

struct LinearRuns {
    uint64_t pa;
    uint64_t bytes;
    bool fail_second_half = false;
    static int next(void *c, uint64_t off, uint64_t *out_pa, uint64_t *out_bytes)
    {
        auto *r = static_cast<LinearRuns *>(c);
        if (off >= r->bytes) return 1;
        if (r->fail_second_half && off >= ARM_SMMU_4K_BLOCK_SIZE) {
            *out_pa = 0x123u; /* deliberately unaligned malformed run! */
            *out_bytes = 4096u;
            return 0;
        }
        *out_pa = r->pa + off;
        *out_bytes = r->fail_second_half ? ARM_SMMU_4K_BLOCK_SIZE : (r->bytes - off);
        return 0;
    }
};

static void testSmmuL2BlockMappingsAndGpuSpace()
{
    Pool4K pool{};
    ArmSmmu4KPagedSpace sp{};
    const ArmSmmu4KPagedConfig cfg{39u, 40u, 0, UINT64_C(1) << 39};
    const ArmSmmu4KPagedPages ops{&pool, Pool4K::alloc, Pool4K::rel, Pool4K::cpuOf, Pool4K::pub, Pool4K::owns};
    CHECK(ArmSmmu4KPagedInit(&sp, &cfg, &ops) == ArmSmmu4KSuccess);
    CHECK(pool.live() == 1u);

    const ArmSmmu4KPagedAttrs attrs{ArmSmmu4KRead | ArmSmmu4KWrite, 0u, 2u};
    const uint64_t rec_iova = 0x10000000ull; /* 2 MiB aligned */
    const uint64_t rec_pa = 0x100000000ull;  /* 2 MiB aligned */
    const uint64_t rec_bytes = 4192ull * 1024ull; /* 4 MiB + 96 KiB = exact GpuPreemptRecordBytes */

    LinearRuns lr{rec_pa, rec_bytes, false};
    ArmSmmu4KPagedRuns runs{&lr, LinearRuns::next};
    size_t need = 0;
    CHECK(ArmSmmu4KPagedNeed(&sp, rec_iova, rec_bytes, &need) == ArmSmmu4KSuccess);
    ArmSmmu4KPagedReservation res{};
    CHECK(ArmSmmu4KPagedReserve(&sp, need, &res) == ArmSmmu4KSuccess);
    ArmSmmu4KPagedPlan plan{};
    CHECK(ArmSmmu4KPagedMap(&sp, &res, rec_iova, rec_bytes, &runs, &attrs, &plan) == ArmSmmu4KSuccess);
    ArmSmmu4KPagedCancel(&sp, &res);

    /* Expect 2 L2 block descriptors (for first 4 MiB) + ONLY 1 L3 table (for trailing 96 KiB) + 1 L2 table! */
    CHECK(sp.counters.blocks == 2u);
    CHECK(sp.counters.leaves == rec_bytes / 4096u);
    CHECK(plan.tables_new == 2u); /* 1 L2 + 1 L3 instead of 1 L2 + 3 L3! */
    CHECK(pool.live() == 3u);     /* root + L2 + 1 L3 */

    /* Lookup inside L2 block 0, L2 block 1, and trailing L3 page. */
    uint64_t d0 = 0, d0_mid = 0, d1 = 0, d_l3 = 0;
    CHECK(ArmSmmu4KPagedLookup(&sp, rec_iova, &d0) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedLookup(&sp, rec_iova + 0x123000ull, &d0_mid) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedLookup(&sp, rec_iova + ARM_SMMU_4K_BLOCK_SIZE, &d1) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedLookup(&sp, rec_iova + 2u * ARM_SMMU_4K_BLOCK_SIZE, &d_l3) == ArmSmmu4KSuccess);
    CHECK(d0 == ArmSmmu4KPagedBlock(&attrs, rec_pa));
    CHECK(d0_mid == d0);
    CHECK((d0 & 3u) == 1u);
    CHECK(d1 == ArmSmmu4KPagedBlock(&attrs, rec_pa + ARM_SMMU_4K_BLOCK_SIZE));
    CHECK((d_l3 & 3u) == 3u);
    CHECK((d_l3 & ~ARM_SMMU_4K_PTE_CONTIGUOUS) == ArmSmmu4KPagedLeaf(&attrs, rec_pa + 2u * ARM_SMMU_4K_BLOCK_SIZE));

    /* Full Audit passes. */
    ArmSmmu4KPagedRecord rec{rec_iova, rec_bytes, attrs, &runs};
    ArmSmmu4KPagedAuditResult ar{};
    CHECK(ArmSmmu4KPagedAudit(&sp, &rec, 1, &ar) == ArmSmmu4KSuccess);
    CHECK(ar.why == ArmSmmu4KPagedAuditOk);
    CHECK(ar.blocks == 2u);
    CHECK(ar.leaves == rec_bytes / 4096u);

    /* Overlap refusal inside L2 block. */
    CHECK(ArmSmmu4KPagedNeed(&sp, rec_iova + 0x4000ull, 4096ull, &need) == ArmSmmu4KOverlap);

    /* Partial unmap of L2 block MUST fail closed without poisoning or mutating! */
    uint64_t retired[8] = {};
    ArmSmmu4KPagedPlan uplan{};
    CHECK(ArmSmmu4KPagedUnmap(&sp, rec_iova, 0x100000ull, &attrs, retired, 8, &uplan) == ArmSmmu4KStateMismatch);
    CHECK(ArmSmmu4KPagedUnmap(&sp, rec_iova + 0x4000ull, ARM_SMMU_4K_BLOCK_SIZE - 0x4000ull, &attrs, retired, 8, &uplan) == ArmSmmu4KStateMismatch);
    CHECK(!sp.poisoned);
    CHECK(sp.counters.blocks == 2u);
    CHECK(ArmSmmu4KPagedAudit(&sp, &rec, 1, &ar) == ArmSmmu4KSuccess);

    /* Attribute mismatch refusal on L2 block. */
    const ArmSmmu4KPagedAttrs wrong_attrs{ArmSmmu4KRead, 1u, 3u};
    CHECK(ArmSmmu4KPagedUnmap(&sp, rec_iova, rec_bytes, &wrong_attrs, retired, 8, &uplan) == ArmSmmu4KStateMismatch);
    CHECK(!sp.poisoned);

    /* Trim & TrimRange must safely skip L2 blocks without error. */
    ArmSmmu4KPagedPlan tplan{};
    CHECK(ArmSmmu4KPagedTrim(&sp, retired, 8, &tplan) == ArmSmmu4KSuccess);
    CHECK(tplan.retired == 0u);
    CHECK(ArmSmmu4KPagedTrimRange(&sp, rec_iova, rec_bytes, retired, 8, &tplan) == ArmSmmu4KSuccess);
    CHECK(tplan.retired == 0u);

    /* Full unmap clears both L2 blocks + L3 leaves and retires both L3 & L2 tables. */
    CHECK(ArmSmmu4KPagedUnmap(&sp, rec_iova, rec_bytes, &attrs, retired, 8, &uplan) == ArmSmmu4KSuccess);
    CHECK(uplan.kind == ArmSmmu4KPagedTlbAsid);
    CHECK(uplan.walk == 1u);
    CHECK(uplan.retired == 2u);
    CHECK(sp.counters.blocks == 0u);
    CHECK(sp.counters.leaves == 0u);
    ArmSmmu4KPagedRelease(&sp, retired, uplan.retired);
    CHECK(pool.live() == 1u);

    /* Rollback after L2 block written when second 2 MiB run is malformed! */
    LinearRuns bad_lr{rec_pa, 2u * ARM_SMMU_4K_BLOCK_SIZE, true};
    ArmSmmu4KPagedRuns bad_runs{&bad_lr, LinearRuns::next};
    CHECK(ArmSmmu4KPagedNeed(&sp, rec_iova, 2u * ARM_SMMU_4K_BLOCK_SIZE, &need) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedReserve(&sp, need, &res) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedMap(&sp, &res, rec_iova, 2u * ARM_SMMU_4K_BLOCK_SIZE, &bad_runs, &attrs, &plan) == ArmSmmu4KBadRange);
    ArmSmmu4KPagedCancel(&sp, &res);
    CHECK(plan.rolled_back == 1u);
    CHECK(plan.kind == ArmSmmu4KPagedTlbAsid);
    CHECK(sp.counters.blocks == 0u && sp.counters.leaves == 0u);
    uint64_t after_rb = 999u;
    CHECK(ArmSmmu4KPagedLookup(&sp, rec_iova, &after_rb) == ArmSmmu4KSuccess && after_rb == 0u);
    CHECK(ArmSmmu4KPagedAudit(&sp, nullptr, 0, &ar) == ArmSmmu4KSuccess);

    CHECK(ArmSmmu4KPagedTeardown(&sp) == ArmSmmu4KSuccess);
    CHECK(pool.live() == 0u);

    /* GpuSpace::reserve() 2 MiB alignment for bytes >= 2 MiB + single-TLBIASID unmap. */
    FakeSmmuSimple smmu;
    ArmSmmu4KIo io{&smmu, 0x40000, FakeSmmuSimple::rd32, FakeSmmuSimple::rd64,
                   FakeSmmuSimple::wr32, FakeSmmuSimple::wr64, FakeSmmuSimple::bar};
    GpuSpace space;
    uint64_t root = 0;
    CHECK(space.prepare({39u, 40u, UINT64_C(1) << 39, 0x100000000ull, UINT64_C(1) << 39, true}, &root) == kIOReturnSuccess);
    CHECK(space.attach({{&smmu, &io, FakeSmmuSimple::verify, FakeSmmuSimple::fault}, 0, 2, 0x20000}) == kIOReturnSuccess);

    GpuRange r_small{}, r_2m{}, r_gap{};
    CHECK(space.reserve(&r_small, 0x10000ull) == kIOReturnSuccess);
    CHECK(r_small.iova == 0x100000000ull);
    CHECK(space.reserve(&r_2m, ARM_SMMU_4K_BLOCK_SIZE) == kIOReturnSuccess);
    CHECK((r_2m.iova & (ARM_SMMU_4K_BLOCK_SIZE - 1u)) == 0ull);
    CHECK(r_2m.iova == 0x100200000ull);
    /* Smaller allocation reuses the gap before 0x100200000 cleanly! */
    CHECK(space.reserve(&r_gap, 0x10000ull) == kIOReturnSuccess);
    CHECK(r_gap.iova == 0x100010000ull);

    /* Contiguous 2 MiB allocation gets 2 MiB physical alignment and maps as 1 L2 block! */
    GpuMemory mem2m;
    CHECK(mem2m.allocate(ARM_SMMU_4K_BLOCK_SIZE, 40u, true) == kIOReturnSuccess);
    CHECK((mem2m.spans()[0].physical & (ARM_SMMU_4K_BLOCK_SIZE - 1u)) == 0ull);
    CHECK(space.map(&r_2m, mem2m, {ArmSmmu4KRead | ArmSmmu4KWrite, true}) == kIOReturnSuccess);
    CHECK(space.pagedSpace().counters.blocks == 1u);

    smmu.tlbival = smmu.tlbiasid = smmu.tlbsync = 0;
    space.unmap(&r_2m);
    CHECK(smmu.tlbival == 1u); /* single 2 MiB-strided TLBIVAL for 2 MiB L2 block (zero ASID=2 nuke)! */
    CHECK(smmu.tlbiasid == 0u);
    CHECK(smmu.tlbsync == 1u);
    CHECK(space.pagedSpace().counters.blocks == 0u);

    space.release(&r_gap);
    space.release(&r_2m);
    space.release(&r_small);
    mem2m.release();
}

/* ---- Group 5: LaneSnap placement with many competing owners (> MaxOwners overflow path) + fence slice ---- */
static void testLaneSnapManyOwnersAndFenceSlice()
{
    CHECK(GPU_FENCE_WAIT_SLICE_US == 4000u);
    CHECK(gpuClampFenceWaitSliceUs(100u) == 500u);
    CHECK(gpuClampFenceWaitSliceUs(4000u) == 4000u);
    CHECK(gpuClampFenceWaitSliceUs(100000u) == 50000u);

    gNowNs = 3000000000ull;
    DualDeviceEnv env;
    env.init(true);

    constexpr unsigned kClients = 12u; /* > LaneSnap::MaxOwners (8) to cover overflow fallback */
    GpuConnection *conns[kClients] = {};
    GpuPage *pages[kClients] = {};
    GpuBoCreated ibs[kClients] = {};
    GpuQueueCreated qs[kClients] = {};
    for (unsigned i = 0; i < kClients; ++i) {
        pages[i] = new GpuPage{};
        conns[i] = env.device.open(pages[i], pages[i], int(300u + i), "RestClient", false);
        CHECK(env.device.createBo(conns[i], reinterpret_cast<void *>(uintptr_t(i + 1u)),
                                  {0, 16384, GpuBoNew, GpuBoNoCpu}, &ibs[i]) == kIOReturnSuccess);
        CHECK(env.device.createQueue(conns[i], &qs[i]) == kIOReturnSuccess);
    }

    /* Seed client 0 with a large virtual GPU time (20 ms ahead) so it must yield to clients 1..11. */
    conns[0]->used = 20000000ull;
    struct Submit1Ib { GpuSubmit h; GpuIb ib; };
    uint64_t val = 0;
    env.device.halt(true);
    for (unsigned i = 0; i < kClients; ++i) {
        Submit1Ib j{{qs[i].handle, 1, 0, 0, 0}, {ibs[i].iova, 4, 0}};
        CHECK(env.device.submit(conns[i], &j, sizeof(j), &val) == kIOReturnSuccess);
    }
    env.device.halt(false);
    env.device.retired();

    /* Clients 1..11 all emit cleanly onto Low ring while heavy client 0 is throttled behind them. */
    CHECK(env.r1.submissions() == kClients - 1u);
    CHECK(pages[0]->slots[qs[0].value_slot] == 0u);

    /* Finish clients 1..11 -> heavy client 0 immediately emits and drains cleanly. */
    if (env.rings.inFlight()) { env.hw.finishSwitch(1); env.device.preemptCompleted(); }
    env.hw.advanceFence(1, env.r1.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(env.r1.submissions() == kClients);
    env.hw.advanceFence(1, env.r1.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(pages[0]->slots[qs[0].value_slot] == 1u);

    for (unsigned i = 0; i < kClients; ++i) {
        env.device.close(conns[i]);
        env.device.forget(conns[i]);
    }
    drainHostCalls();
}

/* ---- Group 6: Wave S1 SMMU BBM L3->L2 promotion/split + strided 2M TLBIVAL + budgeted trimTables ---- */
static void testSmmuBbmPromotionSplitAndTrimTables()
{
    /* 6A: Kit-level BBM L3->L2 promotion & L2->L3 partial-unmap split. */
    Pool4K pool{};
    ArmSmmu4KPagedSpace sp{};
    const ArmSmmu4KPagedConfig cfg{39u, 40u, 0, UINT64_C(1) << 39};
    const ArmSmmu4KPagedPages ops{&pool, Pool4K::alloc, Pool4K::rel, Pool4K::cpuOf, Pool4K::pub, Pool4K::owns};
    CHECK(ArmSmmu4KPagedInit(&sp, &cfg, &ops) == ArmSmmu4KSuccess);

    uint32_t bbmCalls = 0;
    uint64_t lastBbmIova = 0;
    struct BbmCtx { uint32_t *calls; uint64_t *last; } bbmCtx{&bbmCalls, &lastBbmIova};
    auto bbmSync = [](void *c, uint64_t iova) -> int {
        auto *b = static_cast<BbmCtx *>(c);
        ++(*b->calls);
        *b->last = iova;
        return 0;
    };
    ArmSmmu4KPagedSetBbmSync(&sp, bbmSync, &bbmCtx);

    const ArmSmmu4KPagedAttrs attrs{ArmSmmu4KRead | ArmSmmu4KWrite, 1u, 3u};
    const uint64_t slot_iova = 0x100000000ull; /* 2 MiB aligned */
    const uint64_t pa_4k = 0x200000000ull;
    const uint64_t pa_2m = 0x200200000ull;     /* 2 MiB aligned */

    /* Map a 4 KiB page inside [slot_iova, slot_iova + 2 MiB) -> creates L2 + L3 table. */
    LinearRuns r4k{pa_4k, 4096ull, false};
    ArmSmmu4KPagedRuns runs4k{&r4k, LinearRuns::next};
    size_t need = 0;
    ArmSmmu4KPagedReservation res{};
    ArmSmmu4KPagedPlan plan{};
    CHECK(ArmSmmu4KPagedNeed(&sp, slot_iova, 4096ull, &need) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedReserve(&sp, need, &res) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedMap(&sp, &res, slot_iova, 4096ull, &runs4k, &attrs, &plan) == ArmSmmu4KSuccess);
    ArmSmmu4KPagedCancel(&sp, &res);
    CHECK(pool.live() == 3u); /* root + L2 + L3 */

    /* Unmap with capacity=0 so the empty L3 table stays linked in the L2 slot (previously permanent lockout!). */
    CHECK(ArmSmmu4KPagedUnmap(&sp, slot_iova, 4096ull, &attrs, nullptr, 0, &plan) == ArmSmmu4KSuccess);
    CHECK(pool.live() == 3u); /* empty L3 table still linked */
    CHECK(sp.counters.blocks == 0u);

    /* Now map a 2 MiB aligned contiguous buffer over that kept-empty L3 slot -> BBM promotes L3 -> L2 block! */
    LinearRuns r2m{pa_2m, ARM_SMMU_4K_BLOCK_SIZE, false};
    ArmSmmu4KPagedRuns runs2m{&r2m, LinearRuns::next};
    CHECK(ArmSmmu4KPagedNeed(&sp, slot_iova, ARM_SMMU_4K_BLOCK_SIZE, &need) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedReserve(&sp, need, &res) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedMap(&sp, &res, slot_iova, ARM_SMMU_4K_BLOCK_SIZE, &runs2m, &attrs, &plan) == ArmSmmu4KSuccess);
    ArmSmmu4KPagedCancel(&sp, &res);
    CHECK(bbmCalls == 1u && lastBbmIova == slot_iova);
    CHECK(sp.counters.blocks == 1u);
    CHECK(sp.counters.l2_promotions == 1u);
    CHECK(pool.live() == 2u); /* empty L3 table was reclaimed during BBM promotion! */
    uint64_t desc = 0;
    CHECK(ArmSmmu4KPagedLookup(&sp, slot_iova + 0x12000ull, &desc) == ArmSmmu4KSuccess);
    CHECK(desc == ArmSmmu4KPagedBlock(&attrs, pa_2m));

    ArmSmmu4KPagedRecord rec2m{slot_iova, ARM_SMMU_4K_BLOCK_SIZE, attrs, &runs2m};
    ArmSmmu4KPagedAuditResult ar{};
    CHECK(ArmSmmu4KPagedAudit(&sp, &rec2m, 1, &ar) == ArmSmmu4KSuccess && ar.blocks == 1u);

    /* Partial unmap of 64 KiB out of the 2 MiB L2 block -> BBM splits L2 -> L3! */
    uint64_t retired[8] = {};
    ArmSmmu4KPagedPlan uplan{};
    CHECK(ArmSmmu4KPagedUnmap(&sp, slot_iova, 65536ull, &attrs, retired, 8, &uplan) == ArmSmmu4KSuccess);
    CHECK(bbmCalls == 2u && lastBbmIova == slot_iova);
    CHECK(sp.counters.l2_splits == 1u);
    CHECK(sp.counters.blocks == 0u);
    CHECK(sp.counters.leaves == 512u - 16u);
    CHECK(uplan.kind == ArmSmmu4KPagedTlbAsid && uplan.walk == 1u);
    CHECK(pool.live() == 3u); /* root + L2 + split L3 */

    /* Remaining [slot_iova + 64 KiB, slot_iova + 2 MiB) audits cleanly as 496 4K leaves! */
    LinearRuns rRem{pa_2m + 65536ull, ARM_SMMU_4K_BLOCK_SIZE - 65536ull, false};
    ArmSmmu4KPagedRuns runsRem{&rRem, LinearRuns::next};
    ArmSmmu4KPagedRecord recRem{slot_iova + 65536ull, ARM_SMMU_4K_BLOCK_SIZE - 65536ull, attrs, &runsRem};
    CHECK(ArmSmmu4KPagedAudit(&sp, &recRem, 1, &ar) == ArmSmmu4KSuccess && ar.leaves == 496u && ar.blocks == 0u);

    /* Unmap the remaining 496 pages and teardown cleanly. */
    CHECK(ArmSmmu4KPagedUnmap(&sp, slot_iova + 65536ull, ARM_SMMU_4K_BLOCK_SIZE - 65536ull, &attrs, retired, 8, &uplan) == ArmSmmu4KSuccess);
    ArmSmmu4KPagedRelease(&sp, retired, uplan.retired);

    /* 6A-2: BBM unavailable during hang recovery (bbm_sync returns ArmSmmu4KBbmSyncUnavailable):
     * L3->L2 promotion MUST skip cleanly, restore the empty L3 table (never releasing old_l3_pa),
     * map all 512 4K L3 leaves via normal commit_walk without poisoning, and pass full audit! */
    CHECK(ArmSmmu4KPagedNeed(&sp, slot_iova, 4096ull, &need) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedReserve(&sp, need, &res) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedMap(&sp, &res, slot_iova, 4096ull, &runs4k, &attrs, &plan) == ArmSmmu4KSuccess);
    ArmSmmu4KPagedCancel(&sp, &res);
    CHECK(ArmSmmu4KPagedUnmap(&sp, slot_iova, 4096ull, &attrs, nullptr, 0, &plan) == ArmSmmu4KSuccess);
    const size_t liveBeforeSkip = pool.live(); /* root + L2 + empty L3 */
    const uint64_t relBeforeSkip = sp.counters.released;
    auto bbmUnavailable = [](void *c, uint64_t iova) -> int {
        auto *b = static_cast<BbmCtx *>(c);
        ++(*b->calls);
        *b->last = iova;
        return ArmSmmu4KBbmSyncUnavailable;
    };
    ArmSmmu4KPagedSetBbmSync(&sp, bbmUnavailable, &bbmCtx);
    CHECK(ArmSmmu4KPagedNeed(&sp, slot_iova, ARM_SMMU_4K_BLOCK_SIZE, &need) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedReserve(&sp, need, &res) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedMap(&sp, &res, slot_iova, ARM_SMMU_4K_BLOCK_SIZE, &runs2m, &attrs, &plan) == ArmSmmu4KSuccess);
    ArmSmmu4KPagedCancel(&sp, &res);
    CHECK(!sp.poisoned);
    CHECK(pool.live() == liveBeforeSkip);            /* old_l3_pa was NOT released! */
    CHECK(sp.counters.released == relBeforeSkip);    /* zero releases while BBM unavailable! */
    CHECK(sp.counters.blocks == 0u);                 /* fell back to L3 leaves, not L2 block! */
    CHECK(sp.counters.l2_promotions == 1u);          /* did not increment l2_promotions! */
    CHECK(ArmSmmu4KPagedLookup(&sp, slot_iova + 0x12000ull, &desc) == ArmSmmu4KSuccess);
    CHECK((desc & 3u) == 3u);                        /* L3 leaf descriptor, not L2 block! */
    CHECK(ArmSmmu4KPagedAudit(&sp, &rec2m, 1, &ar) == ArmSmmu4KSuccess && ar.leaves == 512u && ar.blocks == 0u);
    CHECK(ArmSmmu4KPagedUnmap(&sp, slot_iova, ARM_SMMU_4K_BLOCK_SIZE, &attrs, retired, 8, &uplan) == ArmSmmu4KSuccess);
    ArmSmmu4KPagedRelease(&sp, retired, uplan.retired);
    CHECK(ArmSmmu4KPagedTeardown(&sp) == ArmSmmu4KSuccess);
    CHECK(pool.live() == 0u);

    /* 6B: GpuSpace BBM L3->L2 promotion, hang-recovery power-unavailable fallback, preserved strided 2M TLBIVAL, and 500 us budgeted trimTables(). */
    FakeSmmuSimple smmu;
    ArmSmmu4KIo io{&smmu, 0x40000, FakeSmmuSimple::rd32, FakeSmmuSimple::rd64,
                   FakeSmmuSimple::wr32, FakeSmmuSimple::wr64, FakeSmmuSimple::bar};
    struct PowerMock {
        bool allowBegin = true;
        uint32_t beginCalls = 0;
        uint32_t endCalls = 0;
        static bool begin(void *c) {
            auto *p = static_cast<PowerMock *>(c);
            ++p->beginCalls;
            return p->allowBegin;
        }
        static void end(void *c) { ++static_cast<PowerMock *>(c)->endCalls; }
        static bool still(void *) { return true; }
    } pwr;
    GpuSpace space;
    uint64_t root = 0;
    CHECK(space.prepare({39u, 40u, UINT64_C(1) << 39, 0x100000000ull, UINT64_C(1) << 39, true}, &root) == kIOReturnSuccess);
    CHECK(space.attach({{&smmu, &io, FakeSmmuSimple::verify, FakeSmmuSimple::fault}, 0, 2, 0x20000}) == kIOReturnSuccess);
    space.setPower({&pwr, PowerMock::begin, PowerMock::end, PowerMock::still});

    /* Map and unmap 4 scattered 16 KiB buffers in 4 distinct 2 MiB slots -> 4 empty L3 tables. */
    GpuRange rs[4] = {};
    GpuMemory ms[4];
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(ms[i].allocate(16384u, 40u, false) == kIOReturnSuccess);
        CHECK(space.reserveAt(&rs[i], 0x100000000ull + uint64_t(i) * ARM_SMMU_4K_BLOCK_SIZE, 16384u) == kIOReturnSuccess);
        CHECK(space.map(&rs[i], ms[i], {ArmSmmu4KRead | ArmSmmu4KWrite, true}) == kIOReturnSuccess);
    }
    const uint64_t tablesBeforeUnmap = space.tableBytes();
    CHECK(tablesBeforeUnmap >= 6u * 4096u); /* root + L2 + 4 L3 */
    for (unsigned i = 0; i < 4; ++i) {
        space.unmap(&rs[i]);
        space.release(&rs[i]);
        ms[i].release();
    }
    /* Hang-recovery race test on slot 0: while power_.begin() returns false (recovering before GBIF halt),
     * GpuSpace::tableBbmSync() MUST return ArmSmmu4KBbmSyncUnavailable without TLBI or releasing old_l3_pa,
     * and space.map() MUST fall back cleanly to L3 mapping without poisoning the space! */
    GpuMemory mem2m;
    CHECK(mem2m.allocate(ARM_SMMU_4K_BLOCK_SIZE, 40u, true) == kIOReturnSuccess);
    GpuRange r2mSlot0{};
    CHECK(space.reserveAt(&r2mSlot0, 0x100000000ull, ARM_SMMU_4K_BLOCK_SIZE) == kIOReturnSuccess);
    pwr.allowBegin = false;
    smmu.tlbival = smmu.tlbiasid = smmu.tlbsync = 0;
    const uint64_t releasedBeforeRecoveryMap = space.pagedSpace().counters.released;
    GpuMapStats recoveryStats{};
    CHECK(space.map(&r2mSlot0, mem2m, {ArmSmmu4KRead | ArmSmmu4KWrite, true}, &recoveryStats) == kIOReturnSuccess);
    CHECK(!space.dead());
    CHECK(space.pagedSpace().counters.blocks == 0u);
    CHECK(space.pagedSpace().counters.l2_promotions == 0u);
    CHECK(space.pagedSpace().counters.released == releasedBeforeRecoveryMap); /* old_l3_pa NOT released! */
    CHECK(smmu.tlbiasid == 0u && smmu.tlbsync == 0u); /* no SMMU MMIO while power unavailable */
    CHECK(recoveryStats.blocks_2m == 0u && recoveryStats.blocks_64k == 32u && recoveryStats.pages_4k == 0u);

    /* Unmap and re-enable power -> next 2 MiB map on slot 0 promotes L3->L2 cleanly! */
    pwr.allowBegin = true;
    space.unmap(&r2mSlot0);
    smmu.tlbival = smmu.tlbiasid = smmu.tlbsync = 0;
    CHECK(space.map(&r2mSlot0, mem2m, {ArmSmmu4KRead | ArmSmmu4KWrite, true}) == kIOReturnSuccess);
    CHECK(space.pagedSpace().counters.blocks == 1u);
    CHECK(space.pagedSpace().counters.l2_promotions == 1u);
    CHECK(smmu.tlbiasid == 1u && smmu.tlbsync == 1u); /* BBM walk-cache sync */

    /* Unmap 2 MiB L2 block -> MUST still use strided 2M TLBIVAL (1x TLBIVAL, 0x TLBIASID)! */
    smmu.tlbival = smmu.tlbiasid = smmu.tlbsync = 0;
    space.unmap(&r2mSlot0);
    CHECK(smmu.tlbival == 1u && smmu.tlbiasid == 0u && smmu.tlbsync == 1u);
    space.release(&r2mSlot0);
    mem2m.release();

    /* Now test budgeted trimTables(500 us) with a synthetic clock advancing 300 us per query! */
    static uint64_t gTrimClockNs = 1000000000ull;
    auto trimClock = []() -> uint64_t {
        gTrimClockNs += 300000ull; /* +300 us per check -> stops after 2 steps (<= 500 us budget) */
        return gTrimClockNs;
    };
    smmu.tlbiasid = smmu.tlbsync = 0;
    const size_t t1 = space.trimTables(500u, trimClock);
    CHECK(t1 >= 1u);
    CHECK(smmu.tlbiasid == 1u && smmu.tlbsync == 1u);
    const size_t t2 = space.trimTables(500u, trimClock);
    const size_t t3 = space.trimTables(500u, trimClock);
    CHECK(t1 + t2 + t3 >= 3u); /* remaining 3 empty L3 tables (+ empty L2) reclaimed! */
    CHECK(space.trimmedTables() == t1 + t2 + t3);
    CHECK(space.tableBytes() == 4096u); /* back to root table only! */
}

/* ---- Group 7: Wave z84d #494 fix 3: MuyuGpuTurnipRings PR #44 OOB lifecycle & idle 1->0 auto-return ---- */
static void testTurnipRingsPr44OobLifecycle()
{
    struct OobDualHw {
        FakeDualHw hw;
        int oob_depth = 0;
        uint32_t oob_acquires = 0;
        uint32_t oob_releases = 0;
        uint32_t seed_wptr = 0;
        bool saw_seed_before_stop = false;
        bool fail_next_cntl_write = false;

        static int wr32(void *c, uint32_t reg, uint32_t val)
        {
            auto *o = static_cast<OobDualHw *>(c);
            if (reg == 0x0807 && o->oob_depth > 0)
                o->seed_wptr = val;
            return FakeDualHw::ringWr32(&o->hw, reg, val);
        }
        static int rd32(void *c, uint32_t reg, uint32_t *val)
        {
            return FakeDualHw::ringRd32(&static_cast<OobDualHw *>(c)->hw, reg, val);
        }
        static int pwr32(void *c, uint32_t reg, uint32_t val)
        {
            auto *o = static_cast<OobDualHw *>(c);
            if (reg == 0x08a0 && (val & 1u)) {
                CHECK(o->oob_depth == 1);
                if (o->fail_next_cntl_write) {
                    o->fail_next_cntl_write = false;
                    return 1;
                }
                if (o->seed_wptr != 0u)
                    o->saw_seed_before_stop = true;
            }
            return FakeDualHw::preemptWr32(&o->hw, reg, val);
        }
        static int gwr32(void *c, uint32_t reg, uint32_t val)
        {
            return FakeDualHw::gmuWr32(&static_cast<OobDualHw *>(c)->hw, reg, val);
        }
        static int grd32(void *c, uint32_t reg, uint32_t *val)
        {
            return FakeDualHw::gmuRd32(&static_cast<OobDualHw *>(c)->hw, reg, val);
        }
        static bool oobAcq(void *c)
        {
            auto *o = static_cast<OobDualHw *>(c);
            ++o->oob_depth;
            ++o->oob_acquires;
            return true;
        }
        static void oobRel(void *c)
        {
            auto *o = static_cast<OobDualHw *>(c);
            CHECK(o->oob_depth > 0);
            --o->oob_depth;
            ++o->oob_releases;
        }
    } env;

    NativeAdrenoRing r0, r1;
    const NativeAdrenoRingIo rio{&env, OobDualHw::wr32, OobDualHw::rd32, FakeDualHw::bar, nullptr, nullptr};
    const NativeAdrenoRingCache rcache{&env, FakeDualHw::pub, FakeDualHw::acq};
    CHECK(r0.attach(&rio, &rcache, env.hw.ring_buf[0], sizeof(env.hw.ring_buf[0]), 0x200000,
                    env.hw.memptrs[0], sizeof(env.hw.memptrs[0]), 0x300000) == kIOReturnSuccess);
    CHECK(r1.attachSecondary(&rio, &rcache, env.hw.ring_buf[1], sizeof(env.hw.ring_buf[1]), 0x400000,
                             env.hw.memptrs[1], sizeof(env.hw.memptrs[1]), 0x500000) == kIOReturnSuccess);
    CHECK(r0.setPreempt(0x600000, 0x700000, 0x300008) == kIOReturnSuccess);
    CHECK(r1.setPreempt(0x800000, 0x900000, 0x500008) == kIOReturnSuccess);

    MuyuGpuTurnipRings rings;
    MuyuGpuTurnipRingsConfig rcfg{};
    rcfg.ring[MuyuGpuTurnipRings::High] = &r0;
    rcfg.ring[MuyuGpuTurnipRings::Low] = &r1;
    rcfg.io = NativeAdrenoPreemptIo{&env, OobDualHw::pwr32, OobDualHw::rd32, FakeDualHw::bar,
                                    &env, OobDualHw::gwr32, OobDualHw::grd32,
                                    &env, OobDualHw::oobAcq, OobDualHw::oobRel};
    rcfg.pages = {{0x600000, 0x800000}, {0x700000, 0x900000},
                  {env.hw.record[0], env.hw.record[1]}, {env.hw.smmu_info[0], env.hw.smmu_info[1]}};
    rcfg.ttbr0 = 0x10000000ull | (2ull << 48);
    rcfg.asid = 2u;
    rcfg.now_us = FakeDualHw::nowUs;
    CHECK(rings.init(rcfg) == kIOReturnSuccess);
    /* attach() acquired and released OOB once since loaded == High (0). */
    CHECK(env.oob_depth == 0 && env.oob_acquires == 1u && env.oob_releases == 1u);
    CHECK(!rings.oobHeld() && !rings.idleReturnNeeded());

    /* Verify GpuScheduler::needsTurn() respects idle_return_needed when busyMask() == 0. */
    GpuScheduler sched;
    const GpuPreemptOps pops = rings.ops();
    CHECK(sched.init(&r0, &r1, &pops));
    CHECK(!sched.needsTurn());

    /* 7a. Idle Ring 0 -> Ring 1: holds OOB, runs restorePreemptState() (32 dwords) BEFORE STOP=1. */
    gNowNs = 1000000000ull;
    const uint32_t r0Before = r0.writePointer();
    CHECK(rings.turn(false, true) == kIOReturnSuccess);
    CHECK(rings.inFlight() && rings.oobHeld() && env.oob_depth == 1 && env.saw_seed_before_stop);
    CHECK(r0.writePointer() == ((r0Before + 32u) & uint32_t(sizeof(env.hw.ring_buf[0]) / 4 - 1)));
    CHECK(rings.idleReturnNeeded() && sched.needsTurn());

    /* 0 -> 1 completes: OOB MUST stay held during Ring 1 residency! */
    env.hw.finishSwitch(MuyuGpuTurnipRings::Low);
    CHECK(rings.complete(false, true));
    CHECK(rings.current() == MuyuGpuTurnipRings::Low && rings.oobHeld() && env.oob_depth == 1);
    CHECK(rings.idleReturnNeeded() && sched.needsTurn());

    /* 7b. Ring 1 drains idle -> turn(false, false) automatically triggers 1 -> 0 return! */
    const uint32_t hpBefore = rings.stats().high_preempts;
    CHECK(rings.turn(false, false) == kIOReturnSuccess);
    CHECK(rings.inFlight() && rings.oobHeld() && env.oob_depth == 1);
    CHECK(rings.stats().high_preempts == hpBefore); /* idle return, not high_preempt */
    env.hw.finishSwitch(MuyuGpuTurnipRings::High);
    CHECK(rings.complete(false, false));
    CHECK(rings.current() == MuyuGpuTurnipRings::High && !rings.oobHeld() && env.oob_depth == 0);
    CHECK(!rings.idleReturnNeeded() && !sched.needsTurn());

    /* 7c. 1 -> 0 trigger failure MUST release OOB (no permanent OOB leak!). */
    env.saw_seed_before_stop = false;
    env.seed_wptr = 0;
    CHECK(rings.turn(false, true) == kIOReturnSuccess);
    env.hw.finishSwitch(MuyuGpuTurnipRings::Low);
    CHECK(rings.complete(false, true));
    CHECK(rings.current() == MuyuGpuTurnipRings::Low && env.oob_depth == 1);
    env.fail_next_cntl_write = true;
    CHECK(rings.turn(false, false) == kIOReturnIOError);
    CHECK(!rings.inFlight() && !rings.oobHeld() && env.oob_depth == 0);
    /* Retry once hardware write succeeds -> re-acquires OOB and returns cleanly to Ring 0. */
    CHECK(rings.turn(false, false) == kIOReturnSuccess);
    CHECK(rings.inFlight() && env.oob_depth == 1);
    env.hw.finishSwitch(MuyuGpuTurnipRings::High);
    CHECK(rings.complete(false, false));
    CHECK(rings.current() == MuyuGpuTurnipRings::High && !rings.oobHeld() && env.oob_depth == 0);

    /* 7d. 1 -> 0 switch timeout MUST release BOTH keepalive (0x1f8c4=0) and OOB (depth=0). */
    CHECK(rings.turn(false, true) == kIOReturnSuccess);
    env.hw.finishSwitch(MuyuGpuTurnipRings::Low);
    CHECK(rings.complete(false, true));
    CHECK(rings.current() == MuyuGpuTurnipRings::Low && env.oob_depth == 1);
    CHECK(rings.turn(false, false) == kIOReturnSuccess);
    CHECK(rings.inFlight() && env.hw.gmu_keepalive == 1u && env.oob_depth == 1);
    gNowNs += uint64_t(MuyuGpuTurnipRings::IdleSwitchTimeoutUs + 1000u) * 1000ull;
    CHECK(rings.turn(false, false) == kIOReturnTimeout);
    CHECK(env.hw.gmu_keepalive == 0u && !rings.oobHeld() && env.oob_depth == 0);

    /* Clean restart restores High=0 with zero OOB leak. */
    CHECK(rings.restart(0u) == kIOReturnSuccess);
    CHECK(rings.current() == MuyuGpuTurnipRings::High && !rings.inFlight() && !rings.oobHeld() && env.oob_depth == 0);
}

int main()
{
    testPreemptDefaultAndYield();
    testTurnipRingsPreemptPolicy();
    testPrioritySchedulerDualRing();
    testSmmuL2BlockMappingsAndGpuSpace();
    testLaneSnapManyOwnersAndFenceSlice();
    testSmmuBbmPromotionSplitAndTrimTables();
    testTurnipRingsPr44OobLifecycle();
    for (A830Call *c : gCalls) delete c;
    printf("gpu_preempt_sched_l2block_host: PASS (all 7 groups)\n");
    return 0;
}
