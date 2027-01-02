/* SPDX-License-Identifier: MIT */
/* Host unit tests (ASan/UBSan) for Wave Z47 dual-ring A735 preemption audit:
 *  1. Safe opt-in default (muyu-gpu-turnip-preempt=0), Ring 0 primeLoadedRing()
 *     (CP_SET_PSEUDO_REG + CP_SET_AMBLE + RM6 markers + YIELD + syncLoadedRecord),
 *     triggerSwitch() 1 ms poll arming & cancel_poll on fast arrival, rearm() failure guard
 *  2. WindowServer (High/Ring 0) vs WebKit.GPU (Low/Ring 1) priority routing,
 *     immediate preemption (PR #634), between-IB yield markers, hurry() promotion,
 *     and DesktopNs=33.3ms Rest gating
 *  3. Full s2idle suspend / drain / CX-collapse cold-restart with dual-ring enabled:
 *     - Drain with work on BOTH Ring 0 & Ring 1 (switches lanes & clears 0x1f8c4 keepalive)
 *     - Drain with in-flight idle-stuck switch (nudges, completes, clears 0x1f8c4)
 *     - 3x consecutive s2idle suspend + CX-collapse cold-restart cycles verifying Ring 0 & Ring 1
 *       monotonic fence preservation, current_/restore_wptr_/context_ hygiene, record/SMMU info
 *       reprogramming, 0x8e50/0x08a1/0x1f8c4 hardware reset, primeLoadedRing(), and post-resume
 *       WebKit.GPU -> WindowServer preemption
 *     - Wedged switch timeout during suspend drain aborts cleanly (DrainTimeout -> Active)
 *     - Stale CP_SW callback while suspended or post-restart is harmless */
#define MUYU_GPU_CORE_HOST_TEST 1
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#include "AdrenoPM4.h"
#include "GpuDevice.h"
#include "GpuScheduler.h"
#include "GpuSpace.h"
#include "IOKit/IOBufferMemoryDescriptor.h"
#include "IOKit/IOLib.h"
#include "MuyuGpuSuspend.h"
#include "MuyuGpuTurnipBridge.h"
#include "MuyuGpuTurnipRings.h"
#include "NativeAdrenoPreempt.h"
#include "NativeAdrenoRing.h"

extern "C" {
volatile uint32_t native_adreno_diag = 0u;
}

/* ---- Deterministic host stubs ---- */

task_t kernel_task = nullptr;
static uint64_t gNowNs = 1000000000ull; /* 1.0 s */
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
void a830SleepUs(uint32_t us) { gNowNs += uint64_t(us) * 1000ull; }
void a830DelayUs(uint32_t us) { gNowNs += uint64_t(us) * 1000ull; }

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
        fprintf(stderr, "FAIL muyu_turnip_preempt_s2idle_host line %d: %s\n", line, msg);
        exit(1);
    }
}
#define CHECK(expr) checkEq((expr), #expr, __LINE__)

/* ---- Fake A735 Dual-Ring + Preemption + SMMU Hardware ---- */

struct FakeSmmu {
    static int rd32(void *, size_t off, uint32_t *v) { *v = (off & 0xfff) == 0x7f4 ? 0u : 0u; return 0; }
    static int rd64(void *, size_t, uint64_t *v) { *v = 0; return 0; }
    static int wr32(void *, size_t, uint32_t) { return 0; }
    static int wr64(void *, size_t, uint64_t) { return 0; }
    static int bar(void *) { return 0; }
    static IOReturn verify(void *, unsigned) { return kIOReturnSuccess; }
    static IOReturn fault(void *, unsigned) { return kIOReturnSuccess; }
};

struct FakeA735Hw {
    alignas(4096) uint32_t ring_buf[2][8192] = {};
    alignas(4096) uint32_t memptrs[2][1024] = {};
    alignas(4096) uint8_t record[2][4096] = {};
    alignas(4096) uint8_t smmu_info[2][4096] = {};

    uint32_t hw_rptr = 0;
    uint32_t hw_wptr = 0;
    uint32_t rbbm_status = 0;
    uint32_t preempt_cntl = 0;
    uint32_t gmem_save_restore = 0;
    uint64_t preempt_smmu_info = 0;
    uint64_t preempt_restore_addr = 0;
    uint32_t gmu_keepalive = 0;
    uint32_t gmu_keepalive_clears = 0;
    uint32_t gmu_ahb_fence = 0;
    uint32_t loaded_ring = 0;
    uint32_t wptr_writes = 0;
    uint32_t rearm_zero_writes = 0;
    bool auto_advance_rptr = true;
    bool fail_ahb_fence = false;

    static int ringWr32(void *c, uint32_t reg, uint32_t val)
    {
        auto *hw = static_cast<FakeA735Hw *>(c);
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
        auto *hw = static_cast<FakeA735Hw *>(c);
        if (reg == 0x0806) *val = hw->hw_rptr;
        else if (reg == 0x0807) *val = hw->hw_wptr;
        else if (reg == 0x0210) *val = hw->rbbm_status;
        else if (reg == 0x08a0) *val = hw->preempt_cntl;
        else *val = 0u;
        return 0;
    }
    static int preemptWr32(void *c, uint32_t reg, uint32_t val)
    {
        auto *hw = static_cast<FakeA735Hw *>(c);
        if (reg == 0x08a0) {
            if (val == 0 && (hw->preempt_cntl & 1u))
                ++hw->rearm_zero_writes;
            hw->preempt_cntl = val;
        } else if (reg == 0x8e50) {
            hw->gmem_save_restore = val;
        } else if (reg == 0x08a1) {
            hw->preempt_smmu_info = (hw->preempt_smmu_info & 0xffffffff00000000ull) | val;
        } else if (reg == 0x08a2) {
            hw->preempt_smmu_info = (hw->preempt_smmu_info & 0xffffffffull) | (uint64_t(val) << 32);
        } else if (reg == 0x08a3) {
            hw->preempt_restore_addr = (hw->preempt_restore_addr & 0xffffffff00000000ull) | val;
        } else if (reg == 0x08a4) {
            hw->preempt_restore_addr = (hw->preempt_restore_addr & 0xffffffffull) | (uint64_t(val) << 32);
        }
        return 0;
    }
    static int gmuWr32(void *c, uint32_t reg, uint32_t val)
    {
        auto *hw = static_cast<FakeA735Hw *>(c);
        if (reg == 0x1f8c4) {
            hw->gmu_keepalive = val;
            if (val == 0) ++hw->gmu_keepalive_clears;
        }
        return 0;
    }
    static int gmuRd32(void *c, uint32_t reg, uint32_t *val)
    {
        auto *hw = static_cast<FakeA735Hw *>(c);
        if (reg == 0x23b10) *val = hw->fail_ahb_fence ? 1u : hw->gmu_ahb_fence;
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
    void simulateGxReset()
    {
        loaded_ring = 0;
        hw_rptr = 0;
        hw_wptr = 0;
        preempt_cntl = 0;
        gmem_save_restore = 0;
        preempt_smmu_info = 0xdeadbeefull;
        preempt_restore_addr = 0;
    }
};

struct FakeSurf {
    HostMemDesc *md;
    uint32_t id;
};

struct DualTurnipEnv {
    FakeSmmu smmu;
    ArmSmmu4KIo smmu_io{&smmu, 0x40000, FakeSmmu::rd32, FakeSmmu::rd64,
                        FakeSmmu::wr32, FakeSmmu::wr64, FakeSmmu::bar};
    FakeA735Hw hw;
    NativeAdrenoRing r0, r1;
    MuyuGpuTurnipRings rings;
    MuyuGpuTurnipPowerGate power_gate;
    GpuSpace space;
    GpuDevice device;
    FakeSurf *surfs[4] = {};
    uint32_t poll_armed = 0;
    uint64_t last_poll_delay_ns = 0;
    uint32_t poll_cancelled = 0;
    uint32_t ring_failed_calls = 0;
    bool timers_paused = false;
    bool irq_enabled = true;
    uint32_t cold_restarts = 0;
    static DualTurnipEnv *gActive;

    static IOReturn svcAcquire(void *c)
    {
        auto *e = static_cast<DualTurnipEnv *>(c);
        return e->power_gate.acquire(e->device.lost(), false, nullptr, nullptr);
    }
    static void svcRelease(void *c) { static_cast<DualTurnipEnv *>(c)->power_gate.release(); }
    static bool svcAwake(void *c)
    {
        auto *e = static_cast<DualTurnipEnv *>(c);
        return !e->device.lost() && !e->power_gate.suspended() && !e->power_gate.recovering();
    }
    static void svcPlaced(void *) {}
    static bool svcPolled(void *) { return false; }
    static void svcRingFailed(void *c) { ++static_cast<DualTurnipEnv *>(c)->ring_failed_calls; }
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

    static void onSchedulePoll(void *c, uint64_t delay_ns)
    {
        auto *e = static_cast<DualTurnipEnv *>(c);
        if (e->timers_paused || e->power_gate.suspended()) return;
        ++e->poll_armed;
        e->last_poll_delay_ns = delay_ns;
    }
    static void onCancelPoll(void *c)
    {
        ++static_cast<DualTurnipEnv *>(c)->poll_cancelled;
    }

    void init()
    {
        gActive = this;
        power_gate.init(false);
        const NativeAdrenoRingIo rio{&hw, FakeA735Hw::ringWr32, FakeA735Hw::ringRd32, FakeA735Hw::bar, nullptr, nullptr};
        const NativeAdrenoRingCache rcache{&hw, FakeA735Hw::pub, FakeA735Hw::acq};
        CHECK(r0.attach(&rio, &rcache, hw.ring_buf[0], sizeof(hw.ring_buf[0]), 0x200000,
                        hw.memptrs[0], sizeof(hw.memptrs[0]), 0x300000) == kIOReturnSuccess);
        CHECK(r1.attachSecondary(&rio, &rcache, hw.ring_buf[1], sizeof(hw.ring_buf[1]), 0x30000000,
                                 hw.memptrs[1], sizeof(hw.memptrs[1]), 0x30008000) == kIOReturnSuccess);
        CHECK(r0.setPreempt(0x10000000, 0x20000000, 0x300008) == kIOReturnSuccess);
        CHECK(r1.setPreempt(0x10600000, 0x20001000, 0x30008008) == kIOReturnSuccess);

        /* Simulate bring-up unfenced CP_ME_INIT + CP_SET_SECURE_MODE advancing Ring 0 past offset 0. */
        uint32_t boot_words[12] = {};
        CHECK(AdrenoPM4Type7(0x10u, 11u, &boot_words[0]) == AdrenoPM4Success);
        CHECK(r0.submitUnfenced(boot_words, 12u) == kIOReturnSuccess);
        CHECK(r0.writePointer() == 12u);

        GpuSpaceConfig sc{39, 40, UINT64_C(1) << 39, 0x100000000ull, UINT64_C(1) << 39, true};
        uint64_t root = 0;
        CHECK(space.prepare(sc, &root) == kIOReturnSuccess);
        GpuSmmuBinding binding{{&smmu, &smmu_io, FakeSmmu::verify, FakeSmmu::fault}, 0, 2, 0x20000};
        CHECK(space.attach(binding) == kIOReturnSuccess);

        MuyuGpuTurnipRingsConfig rcfg{};
        rcfg.ring[0] = &r0;
        rcfg.ring[1] = &r1;
        rcfg.io = {&hw, FakeA735Hw::preemptWr32, FakeA735Hw::ringRd32, FakeA735Hw::bar,
                   &hw, FakeA735Hw::gmuWr32, FakeA735Hw::gmuRd32};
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
        rcfg.now_us = FakeA735Hw::nowUs;
        rcfg.clock_cookie = &hw;
        rcfg.schedule_poll = onSchedulePoll;
        rcfg.poll_cookie = this;
        rcfg.cancel_poll = onCancelPoll;
        CHECK(rings.init(rcfg) == kIOReturnSuccess);
        CHECK(rings.primeLoadedRing(10000u) == kIOReturnSuccess);

        GpuDeviceConfig dc{};
        dc.ring = &r0;
        dc.low_ring = &r1;
        dc.preempt = rings.ops();
        dc.space = &space;
        dc.info = muyuGpuBuildA735Info({true, true, true, UINT64_C(12) << 30});
        dc.info.budget_bytes = 256ull << 20;
        dc.output_bits = 40;
        dc.render_reserve = 64ull << 20;
        dc.surface_coherent = true;
        dc.services = {this, svcAcquire, svcRelease, svcAwake, svcPlaced, svcPolled, svcRingFailed, svcLog,
                       svcSurface, svcWatch, svcWritten, svcDone, svcMap, svcUnmap, svcPageDone};
        CHECK(device.start(dc) == kIOReturnSuccess);
    }

    uint32_t maxSubmittedFence() const
    {
        uint32_t seq = device.lastSubmitted();
        if (r0.lastSubmitted() && (!seq || int32_t(r0.lastSubmitted() - seq) > 0)) seq = r0.lastSubmitted();
        if (r1.lastSubmitted() && (!seq || int32_t(r1.lastSubmitted() - seq) > 0)) seq = r1.lastSubmitted();
        return seq;
    }

    /* Mirrors GpuPowerProbe::pmColdRestart + gpuRestart + muyu_gpu_turnip_after_cold_restart */
    int simulateColdRestart()
    {
        ++cold_restarts;
        const uint32_t completed = maxSubmittedFence();
        /* Simulate GX reset wiping registers + stale 0x1f8c4 keepalive cleared on entry. */
        hw.simulateGxReset();
        hw.gmu_keepalive = 0u;
        if (r0.restart(completed) != kIOReturnSuccess) return -1;
        /* Simulate unfenced CP_ME_INIT + CP_SET_SECURE_MODE advancing Ring 0 to offset 12. */
        uint32_t init_words[12] = {};
        if (AdrenoPM4Type7(0x10u, 11u, &init_words[0]) != AdrenoPM4Success) return -1;
        if (r0.submitUnfenced(init_words, 12u) != kIOReturnSuccess) return -1;
        if (rings.restart(completed) != kIOReturnSuccess) return -1;
        space.settle();
        if (rings.primeLoadedRing(10000u) != kIOReturnSuccess) return -1;
        return 0;
    }
};
DualTurnipEnv *DualTurnipEnv::gActive = nullptr;

/* ---- Test 1: Safe default, Ring 0 priming, poll arm/cancel, rearm() failure guard ---- */

static void testPrimingPollAndRearmGuard()
{
    gNowNs = 1000000000ull;
    CHECK(muyuGpuTurnipDefaultPreempt(false, 0u));
    CHECK(!muyuGpuTurnipDefaultPreempt(true, 0u));
    CHECK(muyuGpuTurnipDefaultPreempt(true, 2u));
    CHECK(muyuGpuTurnipDefaultPreempt(true, 1u));

    DualTurnipEnv env;
    env.init();

    /* Ring 0 advanced 12 (boot) + 32 (primeLoadedRing) = 44 dwords; record0 rptr & wptr MUST both equal 44! */
    CHECK(env.r0.writePointer() == 44u);
    CHECK(NativeAdrenoPreempt::recordWord(env.hw.record[0], 0u) == 0xAE399D6Eu);
    CHECK(NativeAdrenoPreempt::recordWord(env.hw.record[0], 20u) == 44u); /* rptr synced! */
    CHECK(NativeAdrenoPreempt::recordWord(env.hw.record[0], 24u) == 44u); /* wptr synced! */

    /* Verify exact 32-word A7XX bracket emitted at ring0[12..44):
     * CP_THREAD_CONTROL(SYNC|BR), CP_SET_PSEUDO_REG(NON_SECURE_SAVE=record0), CP_SET_AMBLE,
     * CP_THREAD_CONTROL(BOTH), CP_SET_MARKER(1, 0x101, 0x100), CP_CONTEXT_SWITCH_YIELD. */
    uint32_t prime[32] = {};
    env.r0.peekRing(12u, prime, 32u);
    uint32_t h_tc = 0, h_pseudo = 0, h_amble = 0, h_marker = 0, h_yield = 0;
    CHECK(AdrenoPM4Type7(0x17u, 1u, &h_tc) == AdrenoPM4Success);
    CHECK(AdrenoPM4Type7(0x56u, 12u, &h_pseudo) == AdrenoPM4Success);
    CHECK(AdrenoPM4Type7(0x55u, 3u, &h_amble) == AdrenoPM4Success);
    CHECK(AdrenoPM4Type7(0x65u, 1u, &h_marker) == AdrenoPM4Success);
    CHECK(AdrenoPM4Type7(0x6bu, 4u, &h_yield) == AdrenoPM4Success);
    CHECK(prime[0] == h_tc && prime[1] == ((1u << 31) | 1u));
    CHECK(prime[2] == h_pseudo && prime[6] == 1u && prime[7] == 0x10000000u && prime[8] == 0u);
    CHECK(prime[15] == h_amble && prime[16] == 0x300040u && prime[17] == 0u && prime[18] == (11u | (3u << 20)));
    CHECK(prime[19] == h_tc && prime[20] == 3u);
    CHECK(prime[21] == h_marker && prime[22] == 1u);
    CHECK(prime[23] == h_marker && prime[24] == 0x101u);
    CHECK(prime[25] == h_marker && prime[26] == 0x100u);
    CHECK(prime[27] == h_yield && prime[30] == 1u);

    /* triggerSwitch() MUST arm a 1 ms poll immediately; fast arrival cancels the poll cleanly. */
    const uint32_t armed_before = env.poll_armed;
    const uint32_t cancel_before = env.poll_cancelled;
    CHECK(env.rings.turn(false, true) == kIOReturnSuccess);
    CHECK(env.rings.inFlight());
    CHECK(env.poll_armed == armed_before + 1u);
    CHECK(env.last_poll_delay_ns == uint64_t(MuyuGpuTurnipRings::NudgeFirstUs) * 1000ull);
    env.hw.finishSwitch(1);
    CHECK(env.rings.complete(false, true));
    CHECK(env.poll_cancelled == cancel_before + 1u);
    CHECK(env.rings.current() == MuyuGpuTurnipRings::Low);
    CHECK(env.rings.lowUntilNs() == 0ull); /* PR #634 */

    /* rearm() failure guard: if GMU_AO_AHB_FENCE_CTRL stays closed during idle-stuck nudge,
     * rearm() fails and nudgePreemptYield() MUST NOT advance WPTR on the loaded ring! */
    env.hw.rbbm_status = 1u;
    env.hw.hw_rptr = env.hw.hw_wptr = env.r1.writePointer();
    env.hw.memptrs[1][0] = env.hw.hw_rptr;
    CHECK(env.rings.turn(true, true) == kIOReturnSuccess);
    CHECK(env.rings.inFlight());
    const uint32_t r1_wptr_before = env.r1.writePointer();
    const uint32_t nudges_before = env.rings.stats().nudges;
    env.hw.fail_ahb_fence = true;
    gNowNs += 1500000ull; /* past NudgeFirstUs */
    CHECK(env.rings.turn(true, true) == kIOReturnSuccess);
    CHECK(env.r1.writePointer() == r1_wptr_before); /* did NOT advance WPTR! */
    CHECK(env.rings.stats().nudges == nudges_before);
    env.hw.fail_ahb_fence = false;
    env.hw.finishSwitch(0);
    CHECK(env.rings.complete(true, false));
}

/* ---- Test 2: WindowServer (Ring 0) vs WebKit.GPU (Ring 1) routing & preemption ---- */

static unsigned countOpcodeInRing(const NativeAdrenoRing &ring, uint32_t from, uint32_t to, uint32_t opcode)
{
    uint32_t count = 0;
    for (uint32_t at = from; at != to; at = (at + 1u) & 8191u) {
        uint32_t w = 0;
        ring.peekRing(at, &w, 1u);
        if ((w >> 28) == 7u && ((w >> 16) & 0x7fu) == opcode)
            ++count;
    }
    return count;
}

static void testWindowServerVsWebKitRouting()
{
    gNowNs = 2000000000ull;
    DualTurnipEnv env;
    env.init();

    FakeSurf webgl_surf{new HostMemDesc(65536, 16384), 77};
    env.surfs[0] = &webgl_surf;

    auto *p_webkit = new GpuPage{};
    auto *p_ws = new GpuPage{};
    GpuConnection *webkit = env.device.open(p_webkit, p_webkit, 401, "com.apple.WebKit.GPU", false);
    GpuConnection *ws = env.device.open(p_ws, p_ws, 2, "WindowServer", true);

    GpuBoCreate ib_req{0, 16384, GpuBoNew, GpuBoNoCpu};
    GpuBoCreated ib_wk{}, ib_ws{};
    CHECK(env.device.createBo(webkit, reinterpret_cast<void *>(1), ib_req, &ib_wk) == kIOReturnSuccess);
    CHECK(env.device.createBo(ws, reinterpret_cast<void *>(2), ib_req, &ib_ws) == kIOReturnSuccess);

    GpuBoCreated s_wk{}, s_ws{};
    CHECK(env.device.createBo(webkit, reinterpret_cast<void *>(1), {77, 0, GpuBoSurface, 0}, &s_wk) == kIOReturnSuccess);
    CHECK(env.device.createBo(ws, reinterpret_cast<void *>(2), {77, 0, GpuBoSurface, 0}, &s_ws) == kIOReturnSuccess);
    drainHostCalls();

    GpuQueueCreated q_wk{}, q_ws{};
    CHECK(env.device.createQueue(webkit, &q_wk) == kIOReturnSuccess);
    CHECK(env.device.createQueue(ws, &q_ws) == kIOReturnSuccess);

    /* 1. Heavy WebKit.GPU 3-IB submission arrives first while WindowServer is idle:
     *    MUST route to Low (Ring 1), emit all 3 IBs contiguously (ZERO mid-IB CP_THREAD_CONTROL(BOTH)
     *    or CP_CONTEXT_SWITCH_YIELD between Turnip tu_cs chunks — only the single trailing yield),
     *    and trigger an uncontested switch High -> Low (low_until_ == 0)! */
    struct Submit3Ib { GpuSubmit h; GpuIb ib[3]; };
    Submit3Ib wk_heavy{{q_wk.handle, 3, 0, 0, 0}, {{ib_wk.iova, 8, 0}, {ib_wk.iova + 32, 8, 0}, {ib_wk.iova + 64, 8, 0}}};
    const uint32_t r0_before = env.r0.submissions();
    const uint32_t r1_wptr0 = env.r1.writePointer();
    uint64_t wk_v1 = 0;
    CHECK(env.device.submit(webkit, &wk_heavy, sizeof(wk_heavy), &wk_v1) == kIOReturnSuccess);
    CHECK(env.r0.submissions() == r0_before); /* NOT on Ring 0! */
    CHECK(env.r1.submissions() == 1u);        /* ON Ring 1 (Low)! */
    CHECK(countOpcodeInRing(env.r1, r1_wptr0, env.r1.writePointer(), GPU_PM4_CP_CONTEXT_SWITCH_YIELD) == 1u);
    CHECK(countOpcodeInRing(env.r1, r1_wptr0, env.r1.writePointer(), GPU_PM4_CP_INDIRECT_BUFFER) == 3u);
    CHECK(env.rings.inFlight());

    /* Complete High -> Low switch. */
    env.hw.finishSwitch(1);
    env.device.preemptCompleted();
    CHECK(env.rings.current() == MuyuGpuTurnipRings::Low);
    CHECK(env.rings.lowUntilNs() == 0ull); /* uncontested -> zero lockout! */

    /* 2. WindowServer composite frame arrives 100 us later while WebKit.GPU is STILL running on Low:
     *    MUST route to High (Ring 0) and IMMEDIATELY preempt Low (Ring 1)! */
    gNowNs += 100000ull;
    struct Submit1Ib { GpuSubmit h; GpuIb ib; };
    Submit1Ib ws_frame{{q_ws.handle, 1, 0, 0, 0}, {ib_ws.iova, 4, 0}};
    uint64_t ws_v1 = 0;
    CHECK(env.device.submit(ws, &ws_frame, sizeof(ws_frame), &ws_v1) == kIOReturnSuccess);
    CHECK(env.r0.submissions() == r0_before + 1u); /* ON Ring 0 (High)! */
    CHECK(env.rings.inFlight());                   /* Immediately triggered Low -> High preemption! */
    CHECK(env.rings.stats().high_preempts == 1u);

    /* Complete Low -> High switch, retire WindowServer frame while WebKit.GPU is still unfinished! */
    env.hw.finishSwitch(0);
    env.device.preemptCompleted();
    CHECK(env.rings.current() == MuyuGpuTurnipRings::High);
    env.hw.advanceFence(0, env.r0.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_ws->slots[q_ws.value_slot] == ws_v1);
    CHECK(p_webkit->slots[q_wk.value_slot] == 0u); /* WebKit still preempted, WS already done! */

    /* Scheduler automatically switches back to Low to resume WebKit.GPU. */
    CHECK(env.rings.inFlight());
    env.hw.finishSwitch(1);
    env.device.preemptCompleted();
    env.hw.advanceFence(1, env.r1.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_webkit->slots[q_wk.value_slot] == wk_v1);

    /* 3. Z73-C DesktopNs=5ms Rest depth-2 pipelining + hurry(): when desktop_ == 0 within 5 ms,
     *    WebKit pipelines 2 jobs on Low (wk_bg1 + wk_bg2); a 3rd WebKit job (wk_draw) writing
     *    shared IOSurface 77 stays pending, and when WS submits ws_comp reading IOSurface 77,
     *    hurry() promotes wk_draw to Before so it runs on High once wk_bg1/wk_bg2 finish! */
    gNowNs += 1000000ull; /* 1 ms after WS (< 5 ms DesktopNs) */
    struct Submit1Ib1Surf { GpuSubmit h; GpuIb ib; GpuSurfaceUse su; };
    Submit1Ib1Surf wk_s1{{q_wk.handle, 1, 0, 0, 0}, {ib_wk.iova, 4, 0}, {}};
    Submit1Ib wk_bg{{q_wk.handle, 1, 0, 0, 0}, {ib_wk.iova, 4, 0}};
    Submit1Ib1Surf wk_draw{{q_wk.handle, 1, 1, 0, 0}, {ib_wk.iova, 4, 0}, {s_wk.handle, GpuSurfaceWrite, 0}};
    Submit1Ib1Surf ws_comp{{q_ws.handle, 1, 1, 0, 0}, {ib_ws.iova, 4, 0}, {s_ws.handle, GpuSurfaceRead, 0}};
    (void)wk_s1;

    uint64_t bg_v1 = 0, bg_v2 = 0, draw_v = 0, comp_v = 0;
    const uint32_t r1_subs_before = env.r1.submissions();
    CHECK(env.device.submit(webkit, &wk_bg, sizeof(wk_bg), &bg_v1) == kIOReturnSuccess);
    CHECK(env.device.submit(webkit, &wk_bg, sizeof(wk_bg), &bg_v2) == kIOReturnSuccess);
    CHECK(env.r1.submissions() == r1_subs_before + 2u); /* 2 Rest jobs pipelined on Low when desktop_ == 0! */
    CHECK(env.device.submit(webkit, &wk_draw, sizeof(wk_draw), &draw_v) == kIOReturnSuccess);
    CHECK(env.r1.submissions() == r1_subs_before + 2u); /* 3rd Rest job gated by DesktopNs=5ms depth-2 cap! */

    /* WS depends on wk_draw (via IOSurface 77): wk_draw promoted to Before -> will run on High once bg1/bg2 finish! */
    const uint32_t r0_subs_before = env.r0.submissions();
    CHECK(env.device.submit(ws, &ws_comp, sizeof(ws_comp), &comp_v) == kIOReturnSuccess);
    /* Complete bg1/bg2 on Low so q_wk FIFO allows wk_draw to emit onto High! */
    env.hw.advanceFence(1, env.r1.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(env.r0.submissions() == r0_subs_before + 2u); /* BOTH hurried wk_draw AND ws_comp emitted to High! */
    CHECK(env.rings.inFlight());
    env.hw.finishSwitch(0);
    env.device.preemptCompleted();
    env.hw.advanceFence(0, env.r0.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_webkit->slots[q_wk.value_slot] == draw_v);
    CHECK(p_ws->slots[q_ws.value_slot] == comp_v);

    env.device.close(webkit);
    env.device.forget(webkit);
    env.device.close(ws);
    env.device.forget(ws);
    drainHostCalls();
    webgl_surf.md->release();
}

/* ---- Test 3: s2idle Suspend / Drain / CX-Collapse Cold-Restart with Dual-Ring Enabled ---- */

struct SuspendHarness {
    DualTurnipEnv *env = nullptr;
    bool cx_collapsed = true;
    bool force_warm_wake_fail = true; /* matches SM8635 CX-collapse cold restart */
    bool force_switch_wedge = false;
    bool auto_complete_during_drain = true;
    bool idle_stuck_during_drain = false;
    uint32_t rbbm_mask = muyu_gpu_ifpc::kRbbmInt0MaskDefault;
    uint32_t stale_preempt_irqs_ignored = 0;

    static uint64_t pmNowUs(void *) { return gNowNs / 1000ull; }
    static bool pmIsReady(void *) { return true; }
    static bool pmIsPoisoned(void *c)
    {
        auto *h = static_cast<SuspendHarness *>(c);
        return h->env->device.lost() || h->env->space.dead();
    }
    static void pmPauseSubmits(void *c, bool paused)
    {
        auto *h = static_cast<SuspendHarness *>(c);
        if (paused) {
            h->env->power_gate.setSuspended(true);
            h->env->device.halt(true);
        } else {
            h->env->power_gate.setSuspended(false);
            h->env->space.settle();
            h->env->device.halt(false);
            h->env->device.retired();
        }
    }
    static bool pmPauseTimersForDrain(void *c, uint32_t)
    {
        static_cast<SuspendHarness *>(c)->env->timers_paused = true;
        return true;
    }
    static void pmResumeTimersAfterDrain(void *c)
    {
        static_cast<SuspendHarness *>(c)->env->timers_paused = false;
    }
    static bool pmStopTimers(void *c, uint32_t)
    {
        static_cast<SuspendHarness *>(c)->env->timers_paused = true;
        return true;
    }
    static void pmStartTimers(void *c)
    {
        static_cast<SuspendHarness *>(c)->env->timers_paused = false;
    }
    static void pmSetIrqEnabled(void *c, bool en)
    {
        static_cast<SuspendHarness *>(c)->env->irq_enabled = en;
    }
    static int pmDrainSubmits(void *c, uint32_t timeout_us)
    {
        auto *h = static_cast<SuspendHarness *>(c);
        DualTurnipEnv *e = h->env;
        if (e->device.lost() || e->space.dead()) return -1;
        const uint64_t start = gNowNs;
        const uint64_t limit = uint64_t(timeout_us) * 1000ull;
        unsigned iter = 0;
        while (e->device.running() || e->rings.inFlight()) {
            /* Simulate a stale deferred CP_SW arriving during suspend: must be ignored safely. */
            if (iter == 1u) {
                if (e->power_gate.suspended()) ++h->stale_preempt_irqs_ignored;
                e->device.preemptCompleted(); /* svcAcquire() must fail with suspended() == true */
            }
            e->device.completed();
            const IOReturn pst = e->rings.drainTurn();
            if (pst != kIOReturnSuccess) {
                ++e->ring_failed_calls;
                return -2;
            }
            if (!h->force_switch_wedge && h->auto_complete_during_drain) {
                /* Simulate A735 hardware retiring the currently loaded ring and completing switches. */
                if (e->rings.inFlight()) {
                    if (h->idle_stuck_during_drain) {
                        /* Stay stuck until drainTurn() emits the idle-stuck nudge! */
                        e->hw.rbbm_status = 1u;
                        const unsigned cur = e->rings.current();
                        e->hw.hw_rptr = e->hw.hw_wptr = (cur == 0 ? e->r0.writePointer() : e->r1.writePointer());
                        e->hw.memptrs[cur][0] = e->hw.hw_rptr;
                        if (e->rings.stats().nudges > 0u) {
                            h->idle_stuck_during_drain = false;
                            e->hw.rbbm_status = 0u;
                            e->hw.finishSwitch(cur ^ 1u);
                        }
                    } else {
                        e->hw.finishSwitch(e->rings.current() ^ 1u);
                    }
                } else {
                    const unsigned cur = e->rings.current();
                    NativeAdrenoRing &r = (cur == 0) ? e->r0 : e->r1;
                    if (r.lastSubmitted()) e->hw.advanceFence(cur, r.lastSubmitted());
                }
            }
            if (!e->device.running() && !e->rings.inFlight())
                break;
            gNowNs += 500000ull; /* 500 us step */
            ++iter;
            if ((gNowNs - start) >= limit)
                return -2;
        }
        e->device.retired();
        return 0;
    }
    static bool pmIsGxOn(void *) { return true; }
    static int pmReadReg(void *c, muyu_gpu_suspend::RegWin win, uint32_t off, uint32_t *out)
    {
        auto *h = static_cast<SuspendHarness *>(c);
        if (win == muyu_gpu_suspend::WinGpu && off == muyu_gpu_suspend::kGpuRegRbbmInt0Mask * 4u) {
            *out = h->rbbm_mask;
            return 0;
        }
        *out = 0u;
        return 0;
    }
    static int pmWriteReg(void *c, muyu_gpu_suspend::RegWin win, uint32_t off, uint32_t val)
    {
        auto *h = static_cast<SuspendHarness *>(c);
        if (win == muyu_gpu_suspend::WinGpu && off == muyu_gpu_suspend::kGpuRegRbbmInt0Mask * 4u)
            h->rbbm_mask = val;
        return 0;
    }
    static void pmBarrier(void *) {}
    static int pmHfiPrepareSlumber(void *c)
    {
        auto *h = static_cast<SuspendHarness *>(c);
        /* CRITICAL INVARIANT: GMU_PWR_COL_PREEMPT_KEEPALIVE (0x1f8c4) MUST be 0 before PREPARE_SLUMBER! */
        CHECK(h->env->hw.gmu_keepalive == 0u);
        CHECK(!h->env->rings.inFlight());
        CHECK(!h->env->device.running());
        return 0;
    }
    static int pmGateClocks(void *c, bool *col)
    {
        *col = static_cast<SuspendHarness *>(c)->cx_collapsed;
        return 0;
    }
    static int pmRestoreClocks(void *) { return 0; }
    static int pmWakeGmu(void *c, uint32_t)
    {
        return static_cast<SuspendHarness *>(c)->force_warm_wake_fail ? -1 : 0;
    }
    static int pmColdRestart(void *c)
    {
        return static_cast<SuspendHarness *>(c)->env->simulateColdRestart();
    }

    muyu_gpu_suspend::Ops ops()
    {
        muyu_gpu_suspend::Ops o{};
        o.nowUs = pmNowUs;
        o.isReady = pmIsReady;
        o.isPoisoned = pmIsPoisoned;
        o.pauseSubmits = pmPauseSubmits;
        o.drainSubmits = pmDrainSubmits;
        o.stopTimers = pmStopTimers;
        o.startTimers = pmStartTimers;
        o.setIrqEnabled = pmSetIrqEnabled;
        o.isGxOn = pmIsGxOn;
        o.readReg = pmReadReg;
        o.writeReg = pmWriteReg;
        o.barrier = pmBarrier;
        o.hfiPrepareSlumber = pmHfiPrepareSlumber;
        o.gateClocksAndCollapseCx = pmGateClocks;
        o.restoreCxAndClocks = pmRestoreClocks;
        o.wakeGmu = pmWakeGmu;
        o.coldRestart = pmColdRestart;
        o.pauseTimersForDrain = pmPauseTimersForDrain;
        o.resumeTimersAfterDrain = pmResumeTimersAfterDrain;
        return o;
    }
};

static void testS2IdleDualRingSuspendAndColdRestart()
{
    gNowNs = 5000000000ull;
    DualTurnipEnv env;
    env.init();

    auto *p_wk = new GpuPage{};
    auto *p_ws = new GpuPage{};
    GpuConnection *wk = env.device.open(p_wk, p_wk, 501, "com.apple.WebKit.GPU", false);
    GpuConnection *ws = env.device.open(p_ws, p_ws, 2, "WindowServer", true);

    GpuBoCreate ib_req{0, 16384, GpuBoNew, GpuBoNoCpu};
    GpuBoCreated ib_wk{}, ib_ws{};
    CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), ib_req, &ib_wk) == kIOReturnSuccess);
    CHECK(env.device.createBo(ws, reinterpret_cast<void *>(2), ib_req, &ib_ws) == kIOReturnSuccess);
    GpuQueueCreated q_wk{}, q_ws{};
    CHECK(env.device.createQueue(wk, &q_wk) == kIOReturnSuccess);
    CHECK(env.device.createQueue(ws, &q_ws) == kIOReturnSuccess);

    struct Submit1Ib { GpuSubmit h; GpuIb ib; };
    Submit1Ib wk_job{{q_wk.handle, 1, 0, 0, 0}, {ib_wk.iova, 4, 0}};
    Submit1Ib ws_job{{q_ws.handle, 1, 0, 0, 0}, {ib_ws.iova, 4, 0}};

    muyu_gpu_suspend::Machine pm;
    muyu_gpu_suspend::Config cfg{};
    cfg.enabled = true;
    cfg.hasHfiSlumber = true;
    cfg.collapseCxGdsc = true;
    cfg.drainTimeoutUs = 250000u;
    pm.configure(cfg);

    SuspendHarness h{};
    h.env = &env;
    const muyu_gpu_suspend::Ops ops = h.ops();

    /* Cycle 1: BOTH High (WindowServer) AND Low (WebKit.GPU) have in-flight work when s2idle starts! */
    uint64_t ws_v = 0, wk_v = 0;
    CHECK(env.device.submit(ws, &ws_job, sizeof(ws_job), &ws_v) == kIOReturnSuccess);
    CHECK(env.device.submit(wk, &wk_job, sizeof(wk_job), &wk_v) == kIOReturnSuccess);
    CHECK(env.rings.current() == MuyuGpuTurnipRings::High);
    CHECK(env.device.running());
    const uint32_t pre_sus_seq = env.maxSubmittedFence();

    bool collapsed = false;
    CHECK(pm.suspend(ops, &h, &collapsed) == muyu_gpu_suspend::ErrorCode::Ok);
    CHECK(collapsed);
    CHECK(pm.phase() == muyu_gpu_suspend::Phase::Suspended);
    CHECK(p_ws->slots[q_ws.value_slot] == ws_v); /* WindowServer drained! */
    CHECK(p_wk->slots[q_wk.value_slot] == wk_v); /* WebKit.GPU switched in and drained! */
    CHECK(env.hw.gmu_keepalive == 0u);
    CHECK(!env.rings.inFlight());
    CHECK(h.stale_preempt_irqs_ignored >= 1u);

    /* Resume triggers CX-collapse cold restart! */
    bool cold = false;
    CHECK(pm.resume(ops, &h, &cold) == muyu_gpu_suspend::ErrorCode::Ok);
    CHECK(cold && env.cold_restarts == 1u);
    CHECK(pm.phase() == muyu_gpu_suspend::Phase::Active);
    /* Verify post-cold-restart hardware & software invariants: */
    CHECK(env.rings.current() == MuyuGpuTurnipRings::High);
    CHECK(!env.rings.inFlight());
    CHECK(env.r0.current() && !env.r0.restorePending() && env.r0.context() == 0u);
    CHECK(!env.r1.current() && !env.r1.restorePending() && env.r1.context() == 0u);
    CHECK(env.r0.lastSubmitted() == pre_sus_seq && env.r1.lastSubmitted() == pre_sus_seq);
    CHECK(env.hw.memptrs[0][1] == pre_sus_seq && env.hw.memptrs[1][1] == pre_sus_seq);
    CHECK(env.hw.gmem_save_restore == 1u);
    CHECK(env.hw.preempt_smmu_info == 0ull);
    CHECK(env.hw.gmu_keepalive == 0u);
    CHECK((h.rbbm_mask & (1u << 8)) != 0u); /* CP_SW bit 8 preserved in RBBM_INT_0_MASK! */
    /* Verify Ring 0 was re-primed after cold restart (12 init + 32 prime = 44)! */
    CHECK(env.r0.writePointer() == 44u);
    CHECK(NativeAdrenoPreempt::recordWord(env.hw.record[0], 20u) == 44u);
    CHECK(NativeAdrenoPreempt::recordWord(env.hw.record[0], 24u) == 44u);
    CHECK(NativeAdrenoPreempt::recordWord(env.hw.record[1], 20u) == 0u);
    CHECK(NativeAdrenoPreempt::recordWord(env.hw.record[1], 24u) == 0u);
    /* Stale post-restart CP_SW with no switch in flight is a safe no-op. */
    env.device.preemptCompleted();
    CHECK(env.rings.current() == MuyuGpuTurnipRings::High && !env.rings.inFlight());

    /* Cycle 2: VERY FIRST post-cold-restart job is WebKit.GPU (Low/Ring 1) BEFORE WindowServer,
     * AND s2idle hits while the High->Low switch is ALREADY in flight and idle-stuck! */
    CHECK(env.device.submit(wk, &wk_job, sizeof(wk_job), &wk_v) == kIOReturnSuccess);
    CHECK(env.rings.inFlight()); /* Switch High->Low armed right after cold restart! */
    CHECK(env.hw.gmu_keepalive == 1u);
    h.idle_stuck_during_drain = true;
    const uint32_t nudges_before = env.rings.stats().nudges;

    CHECK(pm.suspend(ops, &h, &collapsed) == muyu_gpu_suspend::ErrorCode::Ok);
    CHECK(env.rings.stats().nudges > nudges_before); /* drainTurn() nudged idle-stuck SQE! */
    CHECK(p_wk->slots[q_wk.value_slot] == wk_v);
    CHECK(env.hw.gmu_keepalive == 0u);
    CHECK(!env.rings.inFlight());

    CHECK(pm.resume(ops, &h, &cold) == muyu_gpu_suspend::ErrorCode::Ok);
    CHECK(cold && env.cold_restarts == 2u);

    /* Cycle 3: Post-resume WebKit.GPU preempted by WindowServer -> 3rd s2idle cold restart -> verify still alive! */
    CHECK(env.device.submit(wk, &wk_job, sizeof(wk_job), &wk_v) == kIOReturnSuccess);
    env.hw.finishSwitch(1);
    env.device.preemptCompleted();
    CHECK(env.rings.current() == MuyuGpuTurnipRings::Low);

    const uint32_t hi_before = env.rings.stats().high_preempts;
    CHECK(env.device.submit(ws, &ws_job, sizeof(ws_job), &ws_v) == kIOReturnSuccess);
    CHECK(env.rings.stats().high_preempts == hi_before + 1u);
    /* Suspend while Low->High preemption switch is in flight with work on BOTH rings! */
    CHECK(pm.suspend(ops, &h, &collapsed) == muyu_gpu_suspend::ErrorCode::Ok);
    CHECK(p_ws->slots[q_ws.value_slot] == ws_v);
    CHECK(p_wk->slots[q_wk.value_slot] == wk_v);
    CHECK(pm.resume(ops, &h, &cold) == muyu_gpu_suspend::ErrorCode::Ok);
    CHECK(cold && env.cold_restarts == 3u);
    CHECK(pm.stats().suspends == 3u && pm.stats().resumes == 3u && pm.stats().failures == 0u);

    /* Cycle 4 (negative): Wedged preemption switch (> 100 ms timeout) during suspend drain aborts cleanly
     * with DrainTimeout, returns to Phase::Active, flags ring_failed for recovery, and does NOT strand pause! */
    CHECK(env.device.submit(wk, &wk_job, sizeof(wk_job), &wk_v) == kIOReturnSuccess);
    CHECK(env.rings.inFlight());
    h.force_switch_wedge = true;
    const uint32_t rf_before = env.ring_failed_calls;
    CHECK(pm.suspend(ops, &h, &collapsed) == muyu_gpu_suspend::ErrorCode::DrainTimeout);
    CHECK(pm.phase() == muyu_gpu_suspend::Phase::Active);
    CHECK(!pm.isPaused());
    CHECK(!env.power_gate.suspended());
    CHECK(env.ring_failed_calls >= rf_before + 1u);
    CHECK(env.rings.stats().timeouts >= 1u);

    /* Simulate hang recovery unwinding the wedged job and verifying healthy dual-ring resumes. */
    h.force_switch_wedge = false;
    env.device.halt(true);
    uint32_t replayed = 0;
    (void)env.device.rewind(false, &replayed);
    CHECK(env.simulateColdRestart() == 0);
    env.device.halt(false);
    env.device.retired();
    env.hw.finishSwitch(1);
    env.device.preemptCompleted();
    env.hw.advanceFence(1, env.r1.lastSubmitted());
    env.device.completed();
    env.device.retired();
    CHECK(p_wk->slots[q_wk.value_slot] == wk_v);

    env.device.close(wk);
    env.device.forget(wk);
    env.device.close(ws);
    env.device.forget(ws);
    drainHostCalls();
}

/* ---- Test 4 (Wave Z48): Multi-IB Low packet contiguity + atomic faultSnapshot + single-count timeout ---- */

static void testZ48MultiIbContiguityAndFaultSnapshot()
{
    gNowNs = 3000000000ull;
    DualTurnipEnv env;
    env.init();

    auto *p_wk = new GpuPage{};
    GpuConnection *wk = env.device.open(p_wk, p_wk, 829, "iconservicesagent", false);
    GpuBoCreated ib{};
    CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {0, 16384, GpuBoNew, GpuBoNoCpu}, &ib) == kIOReturnSuccess);
    GpuQueueCreated q{};
    CHECK(env.device.createQueue(wk, &q) == kIOReturnSuccess);

    /* Submit a 4-IB multi-chunk Turnip job onto Low (Ring 1): walk every PM4 packet and prove:
     * 1. All 4 CP_INDIRECT_BUFFER packets are strictly back-to-back (16 consecutive dwords),
     *    with ZERO intervening CP_THREAD_CONTROL (0x17) or CP_CONTEXT_SWITCH_YIELD (0x6b).
     * 2. RM6_IB1LIST_START (0x101) precedes IB0, and RM6_IB1LIST_END (0x100) precedes the
     *    single trailing CP_CONTEXT_SWITCH_YIELD (0x6b) at the end of the framed submission. */
    struct Submit4Ib { GpuSubmit h; GpuIb ib[4]; };
    Submit4Ib job4{
        {q.handle, 4, 0, 0, 0},
        {
            {ib.iova + 0, 16, 0},
            {ib.iova + 64, 24, 0},
            {ib.iova + 160, 12, 0},
            {ib.iova + 208, 20, 0},
        }
    };
    const uint32_t w0 = env.r1.writePointer();
    uint64_t v = 0;
    CHECK(env.device.submit(wk, &job4, sizeof(job4), &v) == kIOReturnSuccess && v == 1);
    const uint32_t w1 = env.r1.writePointer();

    /* Walk Ring 1 packets from w0 to w1 and verify exact positions of markers, IBs, and yield. */
    constexpr uint32_t kMask = uint32_t(sizeof(env.hw.ring_buf[1]) / 4u - 1u);
    uint32_t ib_offsets[4] = {};
    unsigned ib_seen = 0;
    uint32_t start_marker_off = UINT32_MAX;
    uint32_t end_marker_off = UINT32_MAX;
    uint32_t yield_off = UINT32_MAX;
    unsigned yield_count = 0;
    for (uint32_t cur = w0; cur != w1;) {
        uint32_t hdr = 0;
        env.r1.peekRing(cur, &hdr, 1u);
        const uint32_t type = hdr >> 28;
        if (type == 7u) {
            const uint32_t op = (hdr >> 16) & 0x7fu;
            const uint32_t cnt = hdr & 0x3fffu;
            if (op == GPU_PM4_CP_INDIRECT_BUFFER) {
                CHECK(ib_seen < 4u);
                CHECK(cnt == 3u);
                uint32_t payload[3] = {};
                env.r1.peekRing((cur + 1u) & kMask, payload, 3u);
                const uint64_t got_iova = uint64_t(payload[0]) | (uint64_t(payload[1]) << 32);
                CHECK(got_iova == job4.ib[ib_seen].iova);
                CHECK(payload[2] == job4.ib[ib_seen].dwords);
                ib_offsets[ib_seen++] = cur;
            } else if (op == 0x65u && cnt == 1u) {
                uint32_t m = 0;
                env.r1.peekRing((cur + 1u) & kMask, &m, 1u);
                if (m == 0x101u && start_marker_off == UINT32_MAX) start_marker_off = cur;
                if (m == 0x100u) end_marker_off = cur;
            } else if (op == GPU_PM4_CP_CONTEXT_SWITCH_YIELD) {
                ++yield_count;
                yield_off = cur;
            }
            cur = (cur + 1u + cnt) & kMask;
        } else if (type == 4u) {
            const uint32_t cnt = hdr & 0x7fu;
            cur = (cur + 1u + cnt) & kMask;
        } else {
            CHECK(false);
        }
    }
    CHECK(ib_seen == 4u);
    CHECK(ib_offsets[1] == ((ib_offsets[0] + 4u) & kMask));
    CHECK(ib_offsets[2] == ((ib_offsets[1] + 4u) & kMask));
    CHECK(ib_offsets[3] == ((ib_offsets[2] + 4u) & kMask));
    CHECK(start_marker_off < ib_offsets[0]);
    CHECK(end_marker_off > ib_offsets[3]);
    CHECK(yield_count == 1u);
    CHECK(yield_off == ((end_marker_off + 2u) & kMask));

    /* Verify atomic faultSnapshot() & single-count timeout guard when switch stays wedged. */
    uint32_t ring = 99, infl = 99, sw = 99, ok = 99, to = 99;
    env.rings.faultSnapshot(&ring, &infl, &sw, &ok, &to);
    CHECK(ring == MuyuGpuTurnipRings::High && env.rings.currentAtomic() == MuyuGpuTurnipRings::High);
    CHECK(infl == 1u && env.rings.inFlight());
    CHECK(sw == 1u && ok == 0u && to == 0u);

    /* Advance past 100 ms switch timeout and call turn() 3 times: timeout MUST be counted ONCE. */
    gNowNs += 150000000ull;
    CHECK(env.rings.turn(false, true) == kIOReturnTimeout);
    CHECK(env.rings.turn(false, true) == kIOReturnTimeout);
    CHECK(env.rings.turn(false, true) == kIOReturnTimeout);
    env.rings.faultSnapshot(&ring, &infl, &sw, &ok, &to);
    CHECK(to == 1u && env.rings.stats().timeouts == 1u);

    /* After restart(), in_flight_ clears and currentAtomic() returns to High while cumulative stats remain accurate. */
    CHECK(env.rings.restart(env.maxSubmittedFence()) == kIOReturnSuccess);
    env.rings.faultSnapshot(&ring, &infl, &sw, &ok, &to);
    CHECK(ring == MuyuGpuTurnipRings::High && infl == 0u && !env.rings.inFlight());
    CHECK(sw == 1u && ok == 0u && to == 1u);

    env.device.close(wk);
    env.device.forget(wk);
    drainHostCalls();
}

/* ---- Test 5 (P0-6 / P1-5): Fence slice, burst wake rate-limit, HFI drain before s2idle, TurnNs/PatienceNs clamp ---- */

static void testBurstWakeAndHfiDrainContract()
{
    CHECK(GPU_FENCE_WAIT_SLICE_US == 4000u);
    CHECK(gpuClampFenceWaitSliceUs(0u) == 500u);
    CHECK(gpuClampFenceWaitSliceUs(250u) == 500u);
    CHECK(gpuClampFenceWaitSliceUs(4000u) == 4000u);
    CHECK(gpuClampFenceWaitSliceUs(20000u) == 20000u);
    CHECK(gpuClampFenceWaitSliceUs(999999u) == 50000u);

    CHECK(MuyuGpuTurnipRings::TurnNs == UINT64_C(750000));
    CHECK(MuyuGpuTurnipRings::PatienceNs == UINT64_C(50000000));
    CHECK(MuyuGpuTurnipRings::clampTurnUs(10u) == 100u);
    CHECK(MuyuGpuTurnipRings::clampTurnUs(750u) == 750u);
    CHECK(MuyuGpuTurnipRings::clampTurnUs(2000u) == 2000u);
    CHECK(MuyuGpuTurnipRings::clampTurnUs(50000u) == 10000u);
    CHECK(MuyuGpuTurnipRings::clampPatienceMs(1u) == 10u);
    CHECK(MuyuGpuTurnipRings::clampPatienceMs(50u) == 50u);
    CHECK(MuyuGpuTurnipRings::clampPatienceMs(100u) == 100u);
    CHECK(MuyuGpuTurnipRings::clampPatienceMs(2000u) == 500u);

    /* Burst wake rate-limiter (mirrors MuyuGpuTurnipBridge.cpp svcPlaced()). */
    constexpr uint64_t kBurstMinNs = UINT64_C(3000000);
    uint64_t last_wake = 0;
    auto shouldWake = [&](bool enabled, bool is_idle, uint8_t level, uint8_t threshold, uint64_t now_ns) -> bool {
        if (is_idle) {
            __atomic_store_n(&last_wake, now_ns, __ATOMIC_RELEASE);
            return true;
        }
        if (!enabled || level >= threshold)
            return false;
        uint64_t prev = __atomic_load_n(&last_wake, __ATOMIC_RELAXED);
        while (now_ns < prev || (now_ns - prev) >= kBurstMinNs) {
            if (__atomic_compare_exchange_n(&last_wake, &prev, now_ns, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
                return true;
        }
        return false;
    };
    const uint8_t thresh = 8u; /* L8 = 900 MHz */
    uint64_t t = 1000000000ull;
    CHECK(shouldWake(true, true, 1u, thresh, t));           /* idle always wakes */
    CHECK(!shouldWake(true, false, 1u, thresh, t + 500000ull));  /* rate-limited < 3 ms */
    CHECK(!shouldWake(true, false, 1u, thresh, t + 2999999ull)); /* still < 3 ms */
    CHECK(shouldWake(true, false, 1u, thresh, t + 3000000ull));  /* wakes at >= 3 ms */
    CHECK(!shouldWake(true, false, 8u, thresh, t + 10000000ull)); /* at threshold -> no wake */
    CHECK(!shouldWake(false, false, 1u, thresh, t + 10000000ull)); /* rollback arg=0 -> no non-idle wake */
    CHECK(shouldWake(false, true, 1u, thresh, t + 10000000ull));   /* rollback arg=0 still wakes on idle */

    /* Single-slot latest-wins HFI queue + drain-before-s2idle contract. */
    struct HfiQueueModel {
        bool pm_paused = false;
        bool pending = false;
        uint8_t want_level = 0;
        bool in_flight = false;
        bool done_pending = false;
        bool done_poisoned = false;
        uint8_t done_level = 0;
        uint32_t executed = 0;

        void submit(uint8_t lvl) {
            if (pm_paused) return;
            pending = true;
            want_level = lvl;
        }
        void pauseForSuspend() {
            pm_paused = true;
            pending = false; /* drop unstarted stale DVFS vote before s2idle */
        }
        void resumeFromSuspend() {
            pm_paused = false;
            done_pending = false;
            done_poisoned = false;
        }
        bool startNext(uint8_t *out) {
            if (pm_paused || !pending) return false;
            *out = want_level;
            pending = false;
            in_flight = true;
            return true;
        }
        void finish(uint8_t lvl, bool ok, bool poisoned) {
            if (!pm_paused) {
                done_pending = true;
                done_level = lvl;
                if (poisoned) done_poisoned = true;
                (void)ok;
            }
            in_flight = false;
            ++executed;
        }
    } hfi;

    /* Latest-wins coalescing: rapid L4 -> L7 -> L11 executes only L11. */
    hfi.submit(4u);
    hfi.submit(7u);
    hfi.submit(11u);
    uint8_t popped = 0;
    CHECK(hfi.startNext(&popped) && popped == 11u);
    /* Pause for s2idle while L11 is in flight AND L5 is queued: L5 dropped, in_flight blocks drain. */
    hfi.submit(5u);
    hfi.pauseForSuspend();
    CHECK(!hfi.pending && hfi.in_flight);
    CHECK(!hfi.startNext(&popped));
    /* In-flight L11 completes: in_flight clears and stale completion is discarded while pm_paused. */
    hfi.finish(11u, true, false);
    CHECK(!hfi.in_flight && !hfi.done_pending && hfi.executed == 1u);
    /* Resume clears pause and accepts fresh votes again. */
    hfi.resumeFromSuspend();
    hfi.submit(8u);
    CHECK(hfi.startNext(&popped) && popped == 8u);
    /* Poisoned flag is sticky until drained/resumed. */
    hfi.finish(8u, false, true);
    CHECK(hfi.done_pending && hfi.done_poisoned);
    hfi.submit(6u);
    CHECK(hfi.startNext(&popped) && popped == 6u);
    hfi.finish(6u, true, false);
    CHECK(hfi.done_poisoned); /* never overwritten by non-poisoned result */
}

int main()
{
    testPrimingPollAndRearmGuard();
    testWindowServerVsWebKitRouting();
    testS2IdleDualRingSuspendAndColdRestart();
    testZ48MultiIbContiguityAndFaultSnapshot();
    testBurstWakeAndHfiDrainContract();
    for (A830Call *c : gCalls) delete c;
    printf("muyu_turnip_preempt_s2idle_host: ALL PASSED\n");
    return 0;
}
