/* SPDX-License-Identifier: MIT */
/* Host unit tests (ASan/UBSan) for Wave Z49 live Turnip preemption observability:
 *  1. preempt=0 (turnip inactive & turnip active single-ring) snapshot & formatting
 *  2. preempt=1 full counter coverage (preempt_sw, ok, hi, ulow, clow, nudge, to, fail)
 *     + mid-switch in_flight=1 + restart() counter preservation + GpuDevice::describe() append
 *  3. Concurrent lock-free seqlock snapshot consistency stress test (writer + reader threads)
 *  4. Buffer truncation & boundary safety (NULL, size=0/1, tight capacities, missing trailing '\n') */
#define MUYU_GPU_CORE_HOST_TEST 1
#include <atomic>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <vector>

#include "AdrenoPM4.h"
#include "GpuDevice.h"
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
static std::atomic<uint64_t> gNowNs{1000000000ull};
uint64_t a830Now(void) { return gNowNs.load(std::memory_order_relaxed); }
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
void a830SleepUs(uint32_t us) { gNowNs.fetch_add(uint64_t(us) * 1000ull, std::memory_order_relaxed); }
void a830DelayUs(uint32_t us) { gNowNs.fetch_add(uint64_t(us) * 1000ull, std::memory_order_relaxed); }

size_t GpuCpuPageBytes() { return 16384u; }
bool GpuCpuPagesFit() { return true; }
IOReturn GpuCacheMaintain(void *, size_t, GpuCacheOperation) { return kIOReturnSuccess; }
IOReturn GpuCacheMaintainPhysical(const GpuSpan *, size_t, GpuCacheOperation) { return kIOReturnSuccess; }
IOReturn GpuCacheSetWriteCombined(const GpuSpan *, size_t, bool, bool) { return kIOReturnSuccess; }
IOReturn GpuCacheReassertWriteCombined(const GpuSpan *, size_t, uint32_t *, bool) { return kIOReturnSuccess; }
IOReturn GpuCacheRestoreDefault(const GpuSpan *, size_t, bool) { return kIOReturnSuccess; }
bool GpuPagesUncached(const GpuSpan *, size_t) { return false; }

static uint64_t gNextPhys = 0x300000000ull;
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
        if (posix_memalign(reinterpret_cast<void **>(&buf), a > 16384 ? 16384 : a, bytes) != 0 || !buf)
            abort();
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

static void checkCond(bool cond, const char *msg, int line)
{
    if (!cond) {
        fprintf(stderr, "FAIL muyu_turnip_preempt_observability_host line %d: %s\n", line, msg);
        exit(1);
    }
}
#define CHECK(expr) checkCond((expr), #expr, __LINE__)

/* ---- Minimal Fake A735 Hardware ---- */

struct FakeSmmu {
    static int rd32(void *, size_t, uint32_t *v) { *v = 0u; return 0; }
    static int rd64(void *, size_t, uint64_t *v) { *v = 0ull; return 0; }
    static int wr32(void *, size_t, uint32_t) { return 0; }
    static int wr64(void *, size_t, uint64_t) { return 0; }
    static int bar(void *) { return 0; }
    static IOReturn verify(void *, unsigned) { return kIOReturnSuccess; }
    static IOReturn fault(void *, unsigned) { return kIOReturnSuccess; }
};

struct FakeHw {
    alignas(4096) uint32_t ring_buf[2][8192] = {};
    alignas(4096) uint32_t memptrs[2][1024] = {};
    alignas(4096) uint8_t record[2][4096] = {};
    alignas(4096) uint8_t smmu_info[2][4096] = {};

    uint32_t hw_rptr = 0;
    uint32_t hw_wptr = 0;
    uint32_t rbbm_status = 0;
    uint32_t preempt_cntl = 0;
    uint32_t gmu_keepalive = 0;
    uint32_t loaded_ring = 0;
    bool fail_trigger = false;

    static int ringWr32(void *c, uint32_t reg, uint32_t val)
    {
        auto *hw = static_cast<FakeHw *>(c);
        if (reg == 0x0807) {
            hw->hw_wptr = val;
            hw->hw_rptr = val;
            hw->memptrs[hw->loaded_ring][0] = val;
        }
        return 0;
    }
    static int ringRd32(void *c, uint32_t reg, uint32_t *val)
    {
        auto *hw = static_cast<FakeHw *>(c);
        if (reg == 0x0806) *val = hw->hw_rptr;
        else if (reg == 0x0807) *val = hw->hw_wptr;
        else if (reg == 0x0210) *val = hw->rbbm_status;
        else if (reg == 0x08a0) *val = hw->preempt_cntl;
        else *val = 0u;
        return 0;
    }
    static int preemptWr32(void *c, uint32_t reg, uint32_t val)
    {
        auto *hw = static_cast<FakeHw *>(c);
        if (reg == 0x08a0 && hw->fail_trigger && (val & 1u))
            return -1;
        if (reg == 0x08a0) hw->preempt_cntl = val;
        return 0;
    }
    static int gmuWr32(void *c, uint32_t reg, uint32_t val)
    {
        auto *hw = static_cast<FakeHw *>(c);
        if (reg == 0x1f8c4) hw->gmu_keepalive = val;
        return 0;
    }
    static int gmuRd32(void *, uint32_t, uint32_t *val) { *val = 0u; return 0; }
    static int bar(void *) { return 0; }
    static int pub(void *, const volatile uint32_t *, size_t) { return 0; }
    static int acq(void *, volatile uint32_t *, size_t) { return 0; }
    static uint64_t nowUs(void *) { return gNowNs.load(std::memory_order_relaxed) / 1000ull; }

    void finishSwitch(uint32_t target)
    {
        loaded_ring = target;
        preempt_cntl &= ~1u;
        hw_wptr = NativeAdrenoPreempt::recordWptr(record[target]);
        hw_rptr = hw_wptr;
        memptrs[target][0] = hw_wptr;
    }
};

static MuyuGpuTurnipPreemptStats toBridgeStats(bool turnipActive, const MuyuGpuTurnipRingsSnapshot &snap)
{
    MuyuGpuTurnipPreemptStats out{};
    out.turnip_active = turnipActive ? 1u : 0u;
    out.preempt_active = snap.active;
    out.ring = snap.ring;
    out.in_flight = snap.in_flight;
    out.preempt_sw = snap.switches;
    out.ok = snap.completed;
    out.hi = snap.high_preempts;
    out.ulow = snap.uncontested_low;
    out.clow = snap.contested_low;
    out.nudge = snap.nudges;
    out.to = snap.timeouts;
    out.fail = snap.trigger_failures;
    return out;
}

static void setupRings(FakeHw &hw, NativeAdrenoRing &r0, NativeAdrenoRing &r1, MuyuGpuTurnipRings &rings)
{
    const NativeAdrenoRingIo rio{&hw, FakeHw::ringWr32, FakeHw::ringRd32, FakeHw::bar, nullptr, nullptr};
    const NativeAdrenoRingCache rcache{&hw, FakeHw::pub, FakeHw::acq};
    CHECK(r0.attach(&rio, &rcache, hw.ring_buf[0], sizeof(hw.ring_buf[0]), 0x200000ull,
                    hw.memptrs[0], sizeof(hw.memptrs[0]), 0x300000ull) == kIOReturnSuccess);
    CHECK(r1.attachSecondary(&rio, &rcache, hw.ring_buf[1], sizeof(hw.ring_buf[1]), 0x30000000ull,
                             hw.memptrs[1], sizeof(hw.memptrs[1]), 0x30008000ull) == kIOReturnSuccess);
    CHECK(r0.setPreempt(0x10000000ull, 0x20000000ull, 0x300008ull) == kIOReturnSuccess);
    CHECK(r1.setPreempt(0x10600000ull, 0x20001000ull, 0x30008008ull) == kIOReturnSuccess);

    MuyuGpuTurnipRingsConfig rcfg{};
    rcfg.ring[0] = &r0;
    rcfg.ring[1] = &r1;
    rcfg.io = {&hw, FakeHw::preemptWr32, FakeHw::ringRd32, FakeHw::bar, &hw, FakeHw::gmuWr32, FakeHw::gmuRd32};
    rcfg.pages.record[0] = 0x10000000ull;
    rcfg.pages.record[1] = 0x10600000ull;
    rcfg.pages.smmu_info[0] = 0x20000000ull;
    rcfg.pages.smmu_info[1] = 0x20001000ull;
    rcfg.pages.record_cpu[0] = hw.record[0];
    rcfg.pages.record_cpu[1] = hw.record[1];
    rcfg.pages.smmu_cpu[0] = hw.smmu_info[0];
    rcfg.pages.smmu_cpu[1] = hw.smmu_info[1];
    rcfg.ttbr0 = 0x200000000ull | (2ull << 48);
    rcfg.asid = 2u;
    rcfg.now_us = FakeHw::nowUs;
    rcfg.clock_cookie = &hw;
    CHECK(rings.init(rcfg) == kIOReturnSuccess);
}

/* ---- Test 1: preempt=0 formatting & GpuDevice::describe() integration ---- */
static void testPreemptZeroAndDescribe()
{
    char buf[256] = {};

    /* Turnip inactive (legacy mode) */
    MuyuGpuTurnipPreemptStats inactive{};
    size_t n = muyuGpuTurnipFormatPreemptStats(inactive, buf, sizeof buf);
    const char *wantInactive =
        "turnip=0 preempt=0 ring=0 in_flight=0 preempt_sw=0 ok=0 hi=0 ulow=0 clow=0 nudge=0 to=0 fail=0";
    CHECK(strcmp(buf, wantInactive) == 0);
    CHECK(n == strlen(wantInactive));

    /* Turnip active, preempt=0 (single-ring) */
    MuyuGpuTurnipPreemptStats singleRing{};
    singleRing.turnip_active = 1u;
    n = muyuGpuTurnipFormatPreemptStats(singleRing, buf, sizeof buf);
    const char *wantSingle =
        "turnip=1 preempt=0 ring=0 in_flight=0 preempt_sw=0 ok=0 hi=0 ulow=0 clow=0 nudge=0 to=0 fail=0";
    CHECK(strcmp(buf, wantSingle) == 0);
    CHECK(n == strlen(wantSingle));

    /* Start a real GpuDevice in single-ring mode (preempt=0) and verify describe() + append! */
    FakeHw hw{};
    NativeAdrenoRing r0;
    const NativeAdrenoRingIo rio{&hw, FakeHw::ringWr32, FakeHw::ringRd32, FakeHw::bar, nullptr, nullptr};
    const NativeAdrenoRingCache rcache{&hw, FakeHw::pub, FakeHw::acq};
    CHECK(r0.attach(&rio, &rcache, hw.ring_buf[0], sizeof(hw.ring_buf[0]), 0x200000ull,
                    hw.memptrs[0], sizeof(hw.memptrs[0]), 0x300000ull) == kIOReturnSuccess);

    FakeSmmu smmu;
    GpuSpace space;
    GpuSpaceConfig sc{39u, 40u, UINT64_C(1) << 39, 0x100000000ull, UINT64_C(1) << 39, true};
    uint64_t rootPhys = 0;
    CHECK(space.prepare(sc, &rootPhys) == kIOReturnSuccess);
    ArmSmmu4KIo smmuIo{&smmu, 0x40000u, FakeSmmu::rd32, FakeSmmu::rd64, FakeSmmu::wr32, FakeSmmu::wr64, FakeSmmu::bar};
    CHECK(space.attach({{&smmu, &smmuIo, FakeSmmu::verify, FakeSmmu::fault}, 0u, 2u, 0x20000u}) == kIOReturnSuccess);

    GpuDevice dev;
    GpuDeviceConfig dcfg{};
    dcfg.ring = &r0;
    dcfg.space = &space;
    dcfg.info = muyuGpuBuildA735Info({true, true, true, UINT64_C(8) << 30}, &dcfg.render_reserve);
    dcfg.output_bits = 40u;
    dcfg.services = {
        nullptr,
        [](void *) -> IOReturn { return kIOReturnSuccess; },
        [](void *) {},
        [](void *) -> bool { return true; },
        [](void *) {},
        [](void *) -> bool { return false; },
        [](void *) {},
        [](const char *) {},
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr
    };
    CHECK(dev.start(dcfg) == kIOReturnSuccess);
    dev.setClock(1000ull, a830Now());

    char desc[4096] = {};
    const size_t baseLen = dev.describe(desc, sizeof desc);
    CHECK(baseLen > 0u);
    CHECK(strstr(desc, "wired ") != nullptr);
    const size_t fullLen = muyuGpuTurnipAppendDescribePreempt(desc, baseLen, sizeof desc, singleRing);
    CHECK(fullLen > baseLen);
    CHECK(fullLen == strlen(desc));
    CHECK(strstr(desc, "preempt: active=0 ring=0 in_flight=0 preempt_sw=0 ok=0 hi=0 ulow=0 clow=0 nudge=0 to=0 fail=0\n") != nullptr);
}

/* ---- Test 2: preempt=1 full counter lifecycle + restart preservation + describe() ---- */
static void testPreemptOneLifecycle()
{
    FakeHw hw{};
    NativeAdrenoRing r0, r1;
    MuyuGpuTurnipRings rings;

    /* Before init(): snapshot reports active=0 and all zeros. */
    MuyuGpuTurnipRingsSnapshot snap{};
    rings.statsSnapshot(&snap);
    CHECK(snap.active == 0u && snap.switches == 0u && snap.completed == 0u);

    setupRings(hw, r0, r1, rings);

    /* Right after init(): active=1, ring=0, in_flight=0, all counters 0. */
    rings.statsSnapshot(&snap);
    CHECK(snap.active == 1u && snap.ring == 0u && snap.in_flight == 0u);
    CHECK(snap.switches == 0u && snap.completed == 0u && snap.high_preempts == 0u);
    CHECK(snap.uncontested_low == 0u && snap.contested_low == 0u && snap.nudges == 0u);
    CHECK(snap.timeouts == 0u && snap.trigger_failures == 0u);

    /* 1) Uncontested High -> Low switch (ulow=1). */
    CHECK(rings.turn(false, true) == kIOReturnSuccess);
    rings.statsSnapshot(&snap);
    CHECK(snap.active == 1u && snap.ring == 0u && snap.in_flight == 1u);
    CHECK(snap.switches == 1u && snap.completed == 0u && snap.uncontested_low == 0u);

    hw.finishSwitch(1u);
    CHECK(rings.complete(false, true));
    rings.statsSnapshot(&snap);
    CHECK(snap.ring == 1u && snap.in_flight == 0u);
    CHECK(snap.switches == 1u && snap.completed == 1u && snap.uncontested_low == 1u);

    /* 2) High preempts Low (hi=1). */
    CHECK(rings.turn(true, true) == kIOReturnSuccess);
    rings.statsSnapshot(&snap);
    CHECK(snap.in_flight == 1u && snap.switches == 2u && snap.high_preempts == 1u);

    hw.finishSwitch(0u);
    CHECK(rings.complete(true, true));
    rings.statsSnapshot(&snap);
    CHECK(snap.ring == 0u && snap.in_flight == 0u && snap.completed == 2u && snap.high_preempts == 1u);

    /* 3) Contested High -> Low after PatienceNs (clow=1). */
    CHECK(rings.turn(true, true) == kIOReturnSuccess);
    gNowNs.fetch_add(MuyuGpuTurnipRings::PatienceNs + 1000000ull, std::memory_order_relaxed);
    CHECK(rings.turn(true, true) == kIOReturnSuccess);
    hw.finishSwitch(1u);
    CHECK(rings.complete(true, true));
    rings.statsSnapshot(&snap);
    CHECK(snap.ring == 1u && snap.switches == 3u && snap.completed == 3u && snap.contested_low == 1u);

    /* 4) Idle-stuck nudge (nudge=1) during Low -> High switch. */
    gNowNs.fetch_add(MuyuGpuTurnipRings::TurnNs + 1000000ull, std::memory_order_relaxed);
    CHECK(rings.turn(true, true) == kIOReturnSuccess); /* sw=4, hi=2 */
    hw.rbbm_status = 1u; /* idle-stuck condition: RBBM_STATUS & ~1 == 0 and RPTR == WPTR */
    hw.hw_rptr = hw.hw_wptr;
    gNowNs.fetch_add(uint64_t(MuyuGpuTurnipRings::NudgeFirstUs + 100u) * 1000ull, std::memory_order_relaxed);
    CHECK(rings.turn(true, true) == kIOReturnSuccess);
    rings.statsSnapshot(&snap);
    CHECK(snap.in_flight == 1u && snap.nudges == 1u);

    hw.finishSwitch(0u);
    CHECK(rings.complete(true, false));
    rings.statsSnapshot(&snap);
    CHECK(snap.ring == 0u && snap.in_flight == 0u && snap.switches == 4u && snap.completed == 4u && snap.nudges == 1u);

    /* 5) Switch timeout (to=1) followed by restart() -> counters persist, ring=0, in_flight=0. */
    CHECK(rings.turn(false, true) == kIOReturnSuccess); /* sw=5 */
    gNowNs.fetch_add(uint64_t(MuyuGpuTurnipRings::SwitchTimeoutUs + 1000u) * 1000ull, std::memory_order_relaxed);
    CHECK(rings.turn(false, true) == kIOReturnTimeout);
    rings.statsSnapshot(&snap);
    CHECK(snap.in_flight == 1u && snap.timeouts == 1u && snap.switches == 5u && snap.completed == 4u);

    CHECK(rings.restart(10u) == kIOReturnSuccess);
    rings.statsSnapshot(&snap);
    CHECK(snap.active == 1u && snap.ring == 0u && snap.in_flight == 0u);
    CHECK(snap.switches == 5u && snap.completed == 4u && snap.timeouts == 1u);

    /* 6) Trigger failure (fail=1). */
    hw.fail_trigger = true;
    CHECK(rings.turn(false, true) == kIOReturnIOError);
    hw.fail_trigger = false;
    rings.statsSnapshot(&snap);
    CHECK(snap.in_flight == 0u && snap.trigger_failures == 1u);

    /* Snapshot must match stats() 1:1 across all 8 counters. */
    const MuyuGpuTurnipRingsStats st = rings.stats();
    CHECK(snap.switches == st.switches && snap.completed == st.completed &&
          snap.high_preempts == st.high_preempts && snap.uncontested_low == st.uncontested_low &&
          snap.contested_low == st.contested_low && snap.nudges == st.nudges &&
          snap.timeouts == st.timeouts && snap.trigger_failures == st.trigger_failures);

    /* Verify exact formatting for sysctl and describe(). */
    const MuyuGpuTurnipPreemptStats bridge = toBridgeStats(true, snap);
    char sysBuf[256] = {};
    const size_t sysLen = muyuGpuTurnipFormatPreemptStats(bridge, sysBuf, sizeof sysBuf);
    const char *wantSys =
        "turnip=1 preempt=1 ring=0 in_flight=0 preempt_sw=5 ok=4 hi=2 ulow=1 clow=1 nudge=1 to=1 fail=1";
    CHECK(strcmp(sysBuf, wantSys) == 0);
    CHECK(sysLen == strlen(wantSys));

    char descBuf[512] = "wired 12 MiB of 6144\n";
    const size_t descLen = muyuGpuTurnipAppendDescribePreempt(descBuf, strlen(descBuf), sizeof descBuf, bridge);
    const char *wantDesc =
        "wired 12 MiB of 6144\n"
        "preempt: active=1 ring=0 in_flight=0 preempt_sw=5 ok=4 hi=2 ulow=1 clow=1 nudge=1 to=1 fail=1\n";
    CHECK(strcmp(descBuf, wantDesc) == 0);
    CHECK(descLen == strlen(wantDesc));
}

/* ---- Test 3: Multi-threaded lock-free seqlock consistency stress test ---- */
static bool snapshotConsistent(const MuyuGpuTurnipRingsSnapshot &s, const MuyuGpuTurnipRingsSnapshot &prev)
{
    if (s.completed > s.switches) return false;
    if (s.switches - s.completed > 1u) return false;
    if (s.in_flight != (s.switches - s.completed)) return false;
    if (s.uncontested_low + s.contested_low > s.completed) return false;
    if (s.high_preempts > s.switches + s.trigger_failures) return false;
    if (s.switches < prev.switches || s.completed < prev.completed ||
        s.high_preempts < prev.high_preempts || s.uncontested_low < prev.uncontested_low ||
        s.contested_low < prev.contested_low || s.nudges < prev.nudges ||
        s.timeouts < prev.timeouts || s.trigger_failures < prev.trigger_failures) {
        return false;
    }
    return true;
}

static void testConcurrentLockFreeConsistency()
{
    FakeHw hw{};
    NativeAdrenoRing r0, r1;
    MuyuGpuTurnipRings rings;
    setupRings(hw, r0, r1, rings);

    std::atomic<bool> done{false};
    std::atomic<uint64_t> reads{0};
    std::atomic<uint64_t> fallback_retries{0};

    /* Under heavy parallel CPU saturation, the writer thread can be OS-preempted mid-publishStats()
     * for longer than the 64-iteration wait-free seqlock spin budget in MuyuGpuTurnipRings::statsSnapshot().
     * When that wait-free fallback triggers, single-field bounds still hold; yielding lets the writer
     * finish publishStats() so the next seqlock read MUST immediately observe a torn-free snapshot. */
    std::thread reader([&]() {
        MuyuGpuTurnipRingsSnapshot prev{};
        uint64_t iter = 0;
        while (!done.load(std::memory_order_acquire)) {
            MuyuGpuTurnipRingsSnapshot s{};
            rings.statsSnapshot(&s);
            CHECK(s.active == 1u);
            CHECK(s.ring <= 1u);
            CHECK(s.in_flight <= 1u);
            CHECK(snapshotConsistent(s, prev));
            /* Cross-field invariants that fail on torn snapshots: */
            CHECK(s.completed <= s.switches);
            CHECK(s.switches - s.completed <= 1u);
            CHECK(s.in_flight == (s.switches - s.completed));
            CHECK(s.uncontested_low + s.contested_low <= s.completed);
            CHECK(s.high_preempts <= s.switches + s.trigger_failures);
            /* Monotonicity across every counter: */
            CHECK(s.switches >= prev.switches);
            CHECK(s.completed >= prev.completed);
            CHECK(s.high_preempts >= prev.high_preempts);
            CHECK(s.uncontested_low >= prev.uncontested_low);
            CHECK(s.contested_low >= prev.contested_low);
            CHECK(s.nudges >= prev.nudges);
            CHECK(s.timeouts >= prev.timeouts);
            CHECK(s.trigger_failures >= prev.trigger_failures);
            // A fault report must also describe a single published generation.
            uint32_t ring, pending, sw, ok, timeouts;
            rings.faultSnapshot(&ring, &pending, &sw, &ok, &timeouts);
            CHECK(ring <= 1u && pending <= 1u && timeouts == 0u);
            CHECK(sw >= s.switches && ok >= s.completed && sw - ok == pending);
            prev = s;
            reads.fetch_add(1u, std::memory_order_relaxed);
            if ((++iter & 63u) == 0u)
                std::this_thread::yield();
        }
    });

    constexpr uint32_t kCycles = 2000u;
    for (uint32_t i = 0; i < kCycles; ++i) {
        if ((i % 7u) == 0u) {
            hw.fail_trigger = true;
            CHECK(rings.turn(false, true) == kIOReturnIOError);
            hw.fail_trigger = false;
        }
        /* High -> Low */
        CHECK(rings.turn(false, true) == kIOReturnSuccess);
        hw.finishSwitch(1u);
        CHECK(rings.complete(false, true));
        /* Low -> High */
        CHECK(rings.turn(true, false) == kIOReturnSuccess);
        hw.finishSwitch(0u);
        CHECK(rings.complete(true, false));
        if ((i & 31u) == 0u)
            std::this_thread::yield();
    }

    done.store(true, std::memory_order_release);
    reader.join();

    MuyuGpuTurnipRingsSnapshot finalSnap{};
    rings.statsSnapshot(&finalSnap);
    CHECK(finalSnap.active == 1u && finalSnap.ring == 0u && finalSnap.in_flight == 0u);
    CHECK(finalSnap.switches == kCycles * 2u);
    CHECK(finalSnap.completed == kCycles * 2u);
    CHECK(finalSnap.uncontested_low == kCycles);
    CHECK(finalSnap.high_preempts == kCycles);
    CHECK(finalSnap.trigger_failures == (kCycles + 6u) / 7u);
    CHECK(reads.load(std::memory_order_relaxed) > 0u);
    CHECK(reads.load(std::memory_order_relaxed) > fallback_retries.load(std::memory_order_relaxed));
}

/* ---- Test 4: Boundary & truncation safety under ASan/UBSan ---- */
static void testBufferBoundaries()
{
    MuyuGpuTurnipPreemptStats st{1u, 1u, 1u, 1u, 12345u, 12344u, 6000u, 5000u, 1344u, 7u, 1u, 2u};

    CHECK(muyuGpuTurnipFormatPreemptStats(st, nullptr, 128u) == 0u);
    char tiny[1] = {'X'};
    CHECK(muyuGpuTurnipFormatPreemptStats(st, tiny, 0u) == 0u);
    CHECK(tiny[0] == 'X');
    CHECK(muyuGpuTurnipFormatPreemptStats(st, tiny, 1u) == 0u);
    CHECK(tiny[0] == '\0');

    for (size_t cap : {2u, 8u, 16u, 32u, 64u, 100u, 128u}) {
        std::vector<char> b(cap, 'Z');
        const size_t n = muyuGpuTurnipFormatPreemptStats(st, b.data(), b.size());
        CHECK(n < cap);
        CHECK(b[n] == '\0');
        CHECK(strlen(b.data()) == n);
    }

    /* Missing trailing newline in existing describe() buffer gets a newline inserted. */
    char desc[256] = "line1 without nl";
    const size_t n = muyuGpuTurnipAppendDescribePreempt(desc, strlen(desc), sizeof desc, st);
    CHECK(n < sizeof desc && desc[n] == '\0');
    CHECK(strncmp(desc, "line1 without nl\npreempt: active=1 ", 35) == 0);

    /* used >= capacity clamps cleanly without out-of-bounds write. */
    char tight[12] = "0123456789A";
    const size_t tn = muyuGpuTurnipAppendDescribePreempt(tight, 99u, sizeof tight, st);
    CHECK(tn == sizeof(tight) - 1u && tight[sizeof(tight) - 1u] == '\0');

    CHECK(muyuGpuTurnipAppendDescribePreempt(nullptr, 0u, 64u, st) == 0u);
    CHECK(muyuGpuTurnipAppendDescribePreempt(tiny, 0u, 0u, st) == 0u);
}

static void testLastCpFaultSnapshot()
{
    MuyuGpuLastFaultStore store{};
    MuyuGpuLastFaultSnapshot snap{};
    store.read(&snap);
    CHECK(snap.count == 0u);

    char buf[256] = {};
    size_t n = muyuGpuFormatLastFault(snap, buf, sizeof buf);
    CHECK(n == 7u && strcmp(buf, "count=0") == 0);

    /* Simulate Z53 cpi=0x2001 (BIT(0) CP_OPCODE_ERROR | BIT(13) A7xx BV replica) snapshot. */
    MuyuGpuLastFaultSnapshot ev1{};
    ev1.irq_status = 0x200u;
    ev1.cpi = 0x2001u;
    ev1.cpf = 0x0u;
    ev1.prot = 0x0u;
    ev1.rbbm = 0x80000001u;
    ev1.swc = 0x0u;
    ev1.ring = 1u;
    ev1.in_flight = 0u;
    ev1.preempt_sw = 5055u;
    ev1.preempt_ok = 5055u;
    ev1.preempt_to = 0u;
    store.record(ev1);

    store.read(&snap);
    CHECK(snap.count == 1u);
    CHECK(snap.irq_status == 0x200u && snap.cpi == 0x2001u && snap.cpf == 0u && snap.prot == 0u);
    CHECK(snap.rbbm == 0x80000001u && snap.ring == 1u && snap.preempt_sw == 5055u && snap.preempt_ok == 5055u);

    n = muyuGpuFormatLastFault(snap, buf, sizeof buf);
    CHECK(n > 0u && n < sizeof buf && buf[n] == '\0');
    CHECK(strcmp(buf, "count=1 st=0x200 cpi=0x2001 cpf=0x0 prot=0x0 rbbm=0x80000001 swc=0x0 ring=1 in_flight=0 preempt_sw=5055/5055/0") == 0);

    /* Second event increments monotonic count while replacing last fault details. */
    MuyuGpuLastFaultSnapshot ev2 = ev1;
    ev2.cpi = 0x8u;
    ev2.prot = 0x1234u;
    ev2.ring = 0u;
    ev2.preempt_sw = 5100u;
    store.record(ev2);
    store.read(&snap);
    CHECK(snap.count == 2u && snap.cpi == 0x8u && snap.prot == 0x1234u && snap.ring == 0u && snap.preempt_sw == 5100u);

    /* Buffer boundary safety. */
    CHECK(muyuGpuFormatLastFault(snap, nullptr, 64u) == 0u);
    char tiny[1] = {'Q'};
    CHECK(muyuGpuFormatLastFault(snap, tiny, 0u) == 0u && tiny[0] == 'Q');
    CHECK(muyuGpuFormatLastFault(snap, tiny, 1u) == 0u && tiny[0] == '\0');
    for (size_t cap : {2u, 10u, 32u, 64u, 128u}) {
        std::vector<char> b(cap, 'Z');
        const size_t len = muyuGpuFormatLastFault(snap, b.data(), b.size());
        CHECK(len < cap && b[len] == '\0' && strlen(b.data()) == len);
    }
}

int main()
{
    testPreemptZeroAndDescribe();
    testPreemptOneLifecycle();
    testConcurrentLockFreeConsistency();
    testBufferBoundaries();
    testLastCpFaultSnapshot();
    for (A830Call *c : gCalls) delete c;
    gCalls.clear();
    printf("PASS: muyu_turnip_preempt_observability_host (preempt=0, preempt=1 lifecycle, seqlock concurrent stress, boundaries, last_cp_fault)\n");
    return 0;
}
