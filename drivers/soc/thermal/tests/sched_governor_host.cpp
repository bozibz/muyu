// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: onepluspad-2pro-macos commit 9cf8c02 (tests/envelope_governor.cpp & tests/registered_callbacks.inc)
//
// Host unit tests (ASan + UBSan) for the ported erhai scheduler-driven governor
// and SM8635 (cliffs / muyu) 3-domain EPSS + SRB=1 + sched_perfcontrol backend.
#define MUYU_PERFCONTROL_HOST_TEST 1
#include "../Governor.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <mutex>
#include <thread>

#define CHECK(cond)                                                                                    \
    do {                                                                                               \
        if (!(cond)) {                                                                                 \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            std::abort();                                                                              \
        }                                                                                              \
    } while (0)

namespace {

using namespace muyu_thermal;
namespace scmi = muyu_thermal::governor;

// -----------------------------------------------------------------------------
// Part 1: Verbatim erhai Governor host unit tests (onepluspad-2pro-macos@9cf8c02)
// -----------------------------------------------------------------------------
constexpr uint32_t kPerfOpps[16] = {
    384000,  556800,  748800,  960000,  1152000, 1363200, 1555200, 1785600,
    1996800, 2227200, 2400000, 2745600, 2918400, 3072000, 3321600, 3532800,
};
constexpr uint32_t kPrimeOpps[16] = {
    1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600,
    2745600, 2841600, 3072000, 3321600, 3532800, 3801600, 4089600, 4320000,
};

governor::Domain makeDomain(const uint32_t (&table)[16])
{
    governor::Domain d{};
    d.count = 16;
    d.canSet = true;
    for (unsigned i = 0; i < 16; ++i) {
        d.levels[i].khz = table[i];
        d.levels[i].key = i;
        d.levels[i].latencyUs = 30;
    }
    return d;
}

void testMultiThreadContinuityAndSubordinateInteractiveFloor()
{
    const governor::Domain perf = makeDomain(kPerfOpps);
    const uint32_t maxKhz = perf.levels[15].khz;
    constexpr uint64_t kUs = 192ULL;

    governor::Tracker tr;
    tr.halfLife = 32000ULL * kUs;
    tr.base = 0;

    // 4 short pipeline threads (WindowServer, Metal encoder, IPC worker, driver workloop) rotating on CPU 0
    // every 400 us with zero idle time.
    governor::ThreadLoad pipeline[4]{};
    uint64_t now = 1000ULL * kUs;
    uint32_t curKhz = perf.levels[4].khz;   // start low (1.15 GHz)
    tr.contextSwitch(0, now, nullptr, &pipeline[0], curKhz, maxKhz);
    for (unsigned step = 1; step <= 400; ++step) {
        now += 400ULL * kUs;
        governor::ThreadLoad *off = &pipeline[(step - 1) % 4];
        governor::ThreadLoad *on = &pipeline[step % 4];
        tr.contextSwitch(0, now, off, on, curKhz, maxKhz);
        const uint32_t req = tr.domainDemandKhz(1ULL << 0, now, curKhz, maxKhz);
        curKhz = perf.levels[governor::slowestAtLeast(perf, req)].khz;
    }
    CHECK(pipeline[0].util < (governor::kUtilOne * 40) / 100);
    CHECK(curKhz == maxKhz);

    // Interactive burst floor test on CPU 1
    governor::ThreadLoad uiA{}, uiB{};
    uiA.stamp = 100ULL * kUs;
    uiA.util = governor::kUtilOne / 32;
    uiA.fiUtil = governor::kUtilOne / 32;
    uiB.stamp = 100ULL * kUs;
    uiB.util = governor::kUtilOne / 32;
    uiB.fiUtil = governor::kUtilOne / 32;

    uint64_t t1 = 500000ULL * kUs;
    const uint32_t lowCur = perf.levels[0].khz;   // 384 MHz
    tr.contextSwitch(1, t1, nullptr, &uiA, lowCur, maxKhz);
    t1 += 200ULL * kUs;
    tr.contextSwitch(1, t1, &uiA, &uiB, lowCur, maxKhz);
    t1 += 200ULL * kUs;
    tr.contextSwitch(1, t1, &uiB, &uiA, lowCur, maxKhz);

    CHECK(tr.coreInteractiveFloorKhz(1, t1) == governor::kInteractiveFloorKhz);
    const uint32_t boostedReq = tr.domainDemandKhz(1ULL << 1, t1, lowCur, maxKhz);
    CHECK(boostedReq >= governor::kInteractiveFloorKhz);

    // Thermal ceiling strictly dominates interactive floor!
    CHECK(tr.domainDemandKhz(1ULL << 1, t1, lowCur, maxKhz, 1152000u) == 1152000u);
    CHECK(tr.domainDemandKhz(1ULL << 1, t1, lowCur, maxKhz, 384000u) == 384000u);
    CHECK(governor::effectiveTargetKhz(960000u, 2400000u, governor::kInteractiveFloorKhz) == 960000u);
    CHECK(governor::effectiveTargetKhz(2400000u, 748800u, governor::kInteractiveFloorKhz) ==
          governor::kInteractiveFloorKhz);

    // Enter idle and let 300 ms pass: interactive floor decays to 0 and Perf drops back to 384 MHz minimum OPP!
    t1 += 100ULL * kUs;
    tr.contextSwitch(1, t1, &uiA, nullptr, lowCur, maxKhz);
    const uint64_t idleLater = t1 + 300000ULL * kUs;
    CHECK(tr.coreInteractiveFloorKhz(1, idleLater) == 0u);
    const uint32_t idleReq = tr.domainDemandKhz(1ULL << 1, idleLater, lowCur, maxKhz);
    CHECK(governor::slowestAtLeast(perf, idleReq) == 0u);
    CHECK(perf.levels[governor::slowestAtLeast(perf, idleReq)].khz == 384000u);
}

void testLowPowerCap()
{
    using governor::effectiveCapKhz;
    using governor::kLowPowerCapKhz;
    CHECK(effectiveCapKhz(0, true) == kLowPowerCapKhz);
    CHECK(effectiveCapKhz(3072000, true) == kLowPowerCapKhz);
    CHECK(effectiveCapKhz(1785600, true) == 1785600u);
    CHECK(effectiveCapKhz(0, false) == 0u);
    CHECK(effectiveCapKhz(3072000, false) == 3072000u);

    const governor::Domain perf = makeDomain(kPerfOpps), prime = makeDomain(kPrimeOpps);
    const unsigned perfCap = governor::fastestAtMost(perf, effectiveCapKhz(0, true));
    const unsigned primeCap = governor::fastestAtMost(prime, effectiveCapKhz(0, true));
    CHECK(perf.levels[perfCap].khz == 2400000u && prime.levels[primeCap].khz == 2246400u);
    CHECK(governor::fastestAtMost(prime, effectiveCapKhz(1785600, true)) == 3u);

    constexpr uint64_t kUs = 192ULL;
    governor::Tracker tr;
    tr.halfLife = 32000ULL * kUs;
    governor::ThreadLoad busy{};
    uint64_t now = 1000ULL * kUs;
    tr.contextSwitch(6, now, nullptr, &busy, kPrimeOpps[0], kPrimeOpps[15]);
    now += 200000ULL * kUs;
    CHECK(tr.liveKhz(6, now, kPrimeOpps[0], kPrimeOpps[15]) == kPrimeOpps[15]);
    CHECK(tr.domainDemandKhz(1ULL << 6, now, kPrimeOpps[0], kPrimeOpps[15], prime.levels[primeCap].khz, 1) == 2246400u);

    tr.boostInput(now, 200000ULL * kUs);
    CHECK(tr.domainDemandKhz(1ULL << 0, now, kPerfOpps[0], kPerfOpps[15], perf.levels[perfCap].khz, 0) == 2400000u);
    governor::SchedutilDomain ds;
    ds.maxLevel = primeCap;
    CHECK(ds.clampLevel(governor::slowestAtLeast(prime, governor::inputBoostTargetKhz(1))) == primeCap);
    ds.maxLevel = 15;
    CHECK(prime.levels[ds.clampLevel(governor::slowestAtLeast(prime, governor::inputBoostTargetKhz(1)))].khz == 2438400u);
}

void testUninterruptedQuantumRise()
{
    const auto domain = makeDomain(kPerfOpps);
    governor::Tracker tracker;
    tracker.halfLife = 32000;
    governor::SchedutilDomain policy;
    policy.upRateLimitAbs = governor::rateLimitUs(domain);
    policy.downRateLimitAbs = governor::downRateLimitUs(domain);
    policy.maxLevel = domain.count - 1;
    uint32_t reg = domain.levels[0].key;
    governor::FastChannel channel{&reg};

    constexpr uint64_t dispatch = 1000000;
    governor::ThreadLoad worker{dispatch, governor::kUtilOne * 25 / 32, governor::kUtilOne / 16, 0, 0};
    tracker.contextSwitch(0, dispatch, nullptr, &worker, kPerfOpps[0], kPerfOpps[15]);
    const auto target = [&](uint64_t now) {
        return governor::slowestAtLeast(domain, tracker.domainDemandKhz(1, now, kPerfOpps[0], kPerfOpps[15]));
    };
    CHECK(target(dispatch) == 0u);
    CHECK(target(dispatch + 500) == 0u);

    const uint64_t quantum = dispatch + 10000;
    const unsigned requested = target(quantum);
    uint64_t now = quantum;
    const auto clock = [&] { return now; };
    const auto rise = [&](unsigned level) {
        return policy.commitFast(channel, domain, level, clock, governor::FastRequest::RiseOnly);
    };
    CHECK(requested == 1u);
    CHECK(rise(requested) == 1 && reg == domain.levels[1].key);
    CHECK(tracker.coreInteractiveFloorKhz(0, quantum) == 0u);
    now += policy.upRateLimitAbs - 1;
    CHECK(rise(2) < 0);

    ++now;
    CHECK(policy.commitFast(channel, domain, 3, clock) == 3);
    now += policy.upRateLimitAbs;
    CHECK(rise(requested) < 0);
    policy.maxLevel = 2;
    CHECK(rise(4) < 0);

    CHECK(policy.commitFast(channel, domain, 2, clock) < 0);
    now += policy.downRateLimitAbs - policy.upRateLimitAbs - 1;
    CHECK(policy.commitFast(channel, domain, 2, clock) < 0);
    ++now;
    CHECK(policy.commitFast(channel, domain, 2, clock) == 2 && reg == domain.levels[2].key);
    policy.maxLevel = 1;
    CHECK(policy.commitFast(channel, domain, 1, clock, governor::FastRequest::Clamp) == 1 && reg == domain.levels[1].key);
}

void testDelayedSecondDomainWrite()
{
    const auto dom = makeDomain(kPrimeOpps);
    governor::SchedutilDomain policy[2]{};
    for (auto &ds : policy) {
        ds.upRateLimitAbs = 100;
        ds.downRateLimitAbs = 100;
        ds.maxLevel = dom.count - 1;
    }
    uint32_t reg[2]{};
    const governor::FastChannel fc0{&reg[0]}, fc1{&reg[1]};
    constexpr uint64_t pollSample = 1000;
    CHECK(policy[0].commitFast(fc0, dom, 1, [] { return pollSample; }) == 1);

    CHECK(policy[1].commitFast(fc1, dom, 2, [&] { return reg[1] == dom.levels[2].key ? 1310 : 1300; }) == 2);
    CHECK(policy[1].lastUpdate == 1310);
    uint64_t now = 1311;
    const auto clock = [&] { return now; };
    const auto rise = [&] { return policy[1].commitFast(fc1, dom, 3, clock, governor::FastRequest::RiseOnly); };
    CHECK(rise() < 0 && reg[1] == dom.levels[2].key);
    now = 1409;
    CHECK(rise() < 0 && policy[1].lastUpdate == 1310);
    ++now;
    CHECK(rise() == 3 && reg[1] == dom.levels[3].key && policy[1].lastUpdate == 1410);

    ++now;
    CHECK(policy[1].commitFast(fc1, dom, 1, clock, governor::FastRequest::SetUnknown) < 0);
    policy[1].maxLevel = 1;
    CHECK(policy[1].commitFast(fc1, dom, 1, clock, governor::FastRequest::Clamp) == 1);
    CHECK(reg[1] == dom.levels[1].key && policy[1].lastUpdate == now);
    now += 100;
    CHECK(policy[1].commitFast({}, dom, 0, clock) < 0 && policy[1].lastUpdate == 1411);
}

void testIdleReleaseAndPeriodicDaemonWakeDropsToMinOpp()
{
    const governor::Domain perf = makeDomain(kPerfOpps);
    const uint32_t maxKhz = perf.levels[15].khz;
    const uint32_t minKhz = perf.levels[0].khz;
    constexpr uint64_t kUs = 192ULL;

    governor::Tracker tr;
    tr.halfLife = 32000ULL * kUs;
    tr.base = 0;

    governor::ThreadLoad uiA{}, uiB{};
    uiA.stamp = 100ULL * kUs;
    uiA.util = governor::kUtilOne / 32;
    uiA.fiUtil = governor::kUtilOne / 32;
    uiB.stamp = 100ULL * kUs;
    uiB.util = governor::kUtilOne / 32;
    uiB.fiUtil = governor::kUtilOne / 32;

    uint64_t now = 100000ULL * kUs;
    tr.contextSwitch(0, now, nullptr, &uiA, minKhz, maxKhz);
    now += 200ULL * kUs;
    tr.contextSwitch(0, now, &uiA, &uiB, minKhz, maxKhz);
    now += 200ULL * kUs;
    tr.contextSwitch(0, now, &uiB, &uiA, minKhz, maxKhz);
    CHECK(tr.coreInteractiveFloorKhz(0, now) == governor::kInteractiveFloorKhz);

    now += 50ULL * kUs;
    tr.contextSwitch(0, now, &uiA, nullptr, governor::kInteractiveFloorKhz, maxKhz);
    CHECK(tr.coreInteractiveFloorKhz(0, now) == 0u);
    CHECK(governor::slowestAtLeast(perf, tr.domainDemandKhz(0x3FULL, now, governor::kInteractiveFloorKhz, maxKhz)) == 0u);

    governor::ThreadLoad bgA{}, bgB{};
    bgA.stamp = now;
    bgA.util = governor::kUtilOne / 64;
    bgA.fiUtil = governor::kUtilOne / 64;
    bgB.stamp = now;
    bgB.util = governor::kUtilOne / 64;
    bgB.fiUtil = governor::kUtilOne / 64;

    uint64_t t = now + 5000ULL * kUs;
    for (unsigned round = 0; round < 12; ++round) {
        const unsigned cpu = round % 6u;
        tr.contextSwitch(cpu, t, nullptr, &bgA, minKhz, maxKhz);
        t += 150ULL * kUs;
        tr.contextSwitch(cpu, t, &bgA, &bgB, minKhz, maxKhz);
        t += 150ULL * kUs;
        tr.contextSwitch(cpu, t, &bgB, nullptr, minKhz, maxKhz);
        CHECK(tr.domainInteractiveFloorKhz(0x3FULL, t) == 0u);
        t += 3000ULL * kUs;
    }
}

// -----------------------------------------------------------------------------
// Part 2: SM8635 3-domain EPSS + SchedulerCallbacks.inc + SRB=1 host tests
// -----------------------------------------------------------------------------
namespace sm8635_callbacks {

enum perfcontrol_event { CONTEXT_SWITCH, QUANTUM_EXPIRY, THREAD_GROUP_UPDATE, PERFCONTROL_ATTR_UPDATE };
enum {
    PERFCONTROL_CLASS_IDLE = 1,
    PERFCONTROL_CLASS_KERNEL = 2,
    PERFCONTROL_CLASS_REALTIME = 3,
    PERFCONTROL_CLASS_BACKGROUND = 4,
    PERFCONTROL_CLASS_UTILITY = 5,
    PERFCONTROL_CLASS_NONUI = 6,
    PERFCONTROL_CLASS_UI = 7,
    PERFCONTROL_CLASS_ABOVEUI = 8,
    SCHED_PERFCONTROL_CALLBACKS_VERSION_5 = 5,
};
struct perfcontrol_thread_data {
    int perfctl_class;
    void *perfctl_state;
    uint64_t scheduling_latency_at_same_basepri = 0;
};
struct perfcontrol_cpu_counters {};
struct perfcontrol_work_interval {
    uint64_t thread_id;
    uint16_t qos_class;
    uint16_t urgency;
    uint32_t flags;
    uint64_t work_interval_id;
    uint64_t start;
    uint64_t finish;
    uint64_t deadline;
    uint64_t next_start;
    uint64_t thread_group_id;
    void *thread_group_data;
    uint32_t create_flags;
};
using perfcontrol_state_t = void *;
using perfcontrol_work_interval_t = perfcontrol_work_interval *;
struct sched_perfcontrol_callbacks {
    unsigned version;
    void (*work_interval_notify)(perfcontrol_state_t, perfcontrol_work_interval_t);
    void (*csw)(perfcontrol_event, uint32_t, uint64_t, uint32_t, perfcontrol_thread_data *,
                perfcontrol_thread_data *, perfcontrol_cpu_counters *, uint64_t *);
    void (*state_update)(perfcontrol_event, uint32_t, uint64_t, uint32_t, perfcontrol_thread_data *, uint64_t *);
};
unsigned currentCpuNumber = 0;
int cpu_number() { return int(currentCpuNumber); }
int gCpuDeadlineDvfs = 0;
int gEdgeFrameRole = 0;
int gEdgeThreePset = 0;
int gBgQosEcorePin = 0;
sched_perfcontrol_callbacks installed{};
[[maybe_unused]] void sched_perfcontrol_register_callbacks(sched_perfcontrol_callbacks *table, unsigned bytes)
{
    CHECK(bytes == (table ? sizeof(governor::ThreadLoad) : 0));
    installed = table ? *table : sched_perfcontrol_callbacks{};
}
struct IOSimpleLock {
    bool held = false;
    unsigned misses = 0;
    void (*onLock)(void *) = nullptr;
    void *onLockCtx = nullptr;
};
using IOInterruptState = bool;
bool IOSimpleLockTryLock(IOSimpleLock *lock)
{
    if (lock->held) {
        ++lock->misses;
        return false;
    }
    lock->held = true;
    return true;
}
IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *lock)
{
    if (lock->onLock) {
        auto fn = lock->onLock;
        void *ctx = lock->onLockCtx;
        lock->onLock = nullptr;
        lock->onLockCtx = nullptr;
        fn(ctx);
    }
    CHECK(!lock->held);
    lock->held = true;
    return false;
}
void IOSimpleLockUnlock(IOSimpleLock *lock)
{
    CHECK(lock->held);
    lock->held = false;
}
void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *lock, IOInterruptState) { IOSimpleLockUnlock(lock); }

struct Dispatch {
    std::mutex irq, callback;
    bool skipIpi = false, slept = false;
    std::promise<bool> first;
    std::once_flag reported;
    std::future<void> stop;
    void report(bool waiting) {
        std::call_once(reported, [&] { first.set_value(waiting); });
    }
    void startStop();
};
Dispatch *remoteCpu;
bool stopOnClock;
uint64_t clockNow;
uint64_t mach_absolute_time()
{
    if (stopOnClock) {
        stopOnClock = false;
        remoteCpu->startStop();
    }
    return clockNow;
}
constexpr bool FALSE = false;
void cpu_broadcast_xcall_simple(bool self, void (*call)(void *), void *arg)
{
    CHECK(!self);
    if (remoteCpu && !remoteCpu->skipIpi) {
        remoteCpu->report(true);
        std::lock_guard<std::mutex> irq(remoteCpu->irq);
        call(arg);
    }
}
void IOSleep(unsigned)
{
    CHECK(remoteCpu && remoteCpu->skipIpi && !remoteCpu->slept);
    remoteCpu->slept = true;
    remoteCpu->report(true);
    std::lock_guard<std::mutex> callback(remoteCpu->callback);
}

int gCpuGovernor = 1;
static uint32_t gParked = 0;

#include "../SchedulerCallbacks.inc"

void Dispatch::startStop()
{
    stop = std::async(std::launch::async, [&] {
        unregisterPerfcontrol();
        report(false);
    });
    CHECK(first.get_future().get());
}

// SM8635 L_VAL tables (kHz = lval * 19200):
// dom0 (E-A520, 15 OPPs): idx 8 = 1344 MHz (70), idx 9 = 1478.4 MHz (77), idx 10 = 1593.6 MHz (83), idx 14 = 2016 MHz (105)
constexpr uint32_t kDom0Lval[15] = {16, 22, 30, 38, 46, 54, 60, 65, 70, 77, 83, 89, 95, 100, 105};
// dom1 (P-A720, 20 OPPs): idx 7 = 1401.6 MHz (73), idx 9 = 1593.6 MHz (83), idx 13 = 2073.6 MHz (108), idx 19 = 2803.2 MHz (146)
constexpr uint32_t kDom1Lval[20] = {20, 28, 36, 44, 52, 60, 66, 73, 78, 83, 89, 95, 101, 108, 115, 121, 128, 134, 141, 146};
// dom2 (Prime-X4, 18 OPPs): idx 5 = 1209.6 MHz (63), idx 6 = 1324.8 MHz (69), idx 8 = 1651.2 MHz (86), idx 9 = 1766.4 MHz (92), idx 12 = 2304 MHz (120), idx 17 = 3014.4 MHz (157)
constexpr uint32_t kDom2Lval[18] = {32, 38, 44, 50, 56, 63, 69, 77, 86, 92, 101, 110, 120, 128, 136, 144, 151, 157};

struct Sm8635EpssHarness {
    static constexpr uint32_t kPerfOff = 0x320u;
    static constexpr unsigned kCoresPerDom[3] = {3u, 4u, 1u};
    IOSimpleLock locks[3]{};
    uint32_t regs[3][0x100]{};

    Sm8635EpssHarness(bool srbDom1 = true)
    {
        clockNow = 0;
        gCpuGovernor = 1;
        schedState = {};
        tracker = {};
        schedState.domainCount = 3u;
        for (auto &cd : schedState.coreDomain) cd = -1;
        for (unsigned cpu = 0; cpu < 8u; ++cpu) {
            const int8_t d = governor::sm8635CoreDomain(cpu);
            schedState.coreDomain[cpu] = d;
            schedState.domainMask[d] |= uint64_t(1) << cpu;
        }
        auto setupDom = [&](unsigned d, const uint32_t *lvals, unsigned count, bool perCore, bool srb) {
            auto &dom = schedState.domains[d];
            dom.count = uint8_t(count);
            dom.canSet = true;
            for (unsigned i = 0; i < count; ++i) {
                dom.levels[i].key = i;
                dom.levels[i].value = lvals[i];
                dom.levels[i].khz = lvals[i] * 19200u;
                dom.levels[i].latencyUs = 30u;
            }
            std::memset(regs[d], 0xee, sizeof(regs[d]));
            for (unsigned i = 0; i < kCoresPerDom[d]; ++i)
                regs[d][(kPerfOff / 4u) + i] = 0u;
            schedState.fcLock[d] = &locks[d];
            schedState.ep[d].regs = regs[d];
            schedState.ep[d].perfStateOffset = kPerfOff;
            schedState.ep[d].slots = perCore ? kCoresPerDom[d] : 1u;
            schedState.ep[d].srb = srb;
            schedState.curKhz[d] = dom.levels[0].khz;
            schedState.maxKhz[d] = dom.levels[count - 1u].khz;
            schedState.sched[d].upRateLimitAbs = governor::upRateLimitUs(dom);
            schedState.sched[d].downRateLimitAbs = governor::downRateLimitUs(dom);
            schedState.sched[d].maxLevel = count - 1u;
            schedState.sched[d].nextLevel = 0u;
        };
        setupDom(0, kDom0Lval, 15, true, false);
        setupDom(1, kDom1Lval, 20, true, srbDom1);
        setupDom(2, kDom2Lval, 18, false, srbDom1);

        const bool srbFlags[3] = {false, srbDom1, srbDom1};
        tracker.halfLife = 32000ULL; // 32 ms in us units
        tracker.base = mach_absolute_time();
        tracker.configureSm8635(srbFlags);
        schedState.inputBoostDurationAbs = uint64_t(governor::kSm8635InputBoostDurationMs) * 1000ULL;
        schedState.fastSwitchReady = 1u;
        registerPerfcontrol();
        CHECK(installed.version == SCHED_PERFCONTROL_CALLBACKS_VERSION_5 &&
              installed.work_interval_notify && installed.csw && installed.state_update);
    }
    ~Sm8635EpssHarness()
    {
        unregisterPerfcontrol();
    }
    uint32_t perfSlot(unsigned d, unsigned coreSlot) const
    {
        return regs[d][(kPerfOff / 4u) + coreSlot];
    }
};

void testSm8635ThreeDomainEpssAndFallbackSwitch()
{
    Sm8635EpssHarness hw;
    CHECK(governor::sm8635CoreDomain(0) == 0 && governor::sm8635CoreDomain(2) == 0);
    CHECK(governor::sm8635CoreDomain(3) == 1 && governor::sm8635CoreDomain(6) == 1);
    CHECK(governor::sm8635CoreDomain(7) == 2 && governor::sm8635CoreDomain(8) == -1);
    CHECK(schedState.domainMask[0] == 0x07ULL && schedState.domainMask[1] == 0x78ULL && schedState.domainMask[2] == 0x80ULL);

    // Fallback mode (gCpuGovernor == 0) must never write EPSS perf_state from csw/quantum.
    gCpuGovernor = 0;
    clockNow = 100000;
    governor::ThreadLoad heavy{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
    perfcontrol_thread_data heavyT{PERFCONTROL_CLASS_NONUI, &heavy};
    perfcontrol_thread_data idleT{PERFCONTROL_CLASS_IDLE, nullptr};
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &idleT, &heavyT, nullptr, nullptr);
    boostInputNow();
    CHECK(hw.perfSlot(0, 0) == 0u && hw.perfSlot(1, 0) == 0u && hw.perfSlot(2, 0) == 0u);
    CHECK(schedState.levelChanges[0] == 0 && schedState.levelChanges[1] == 0 && schedState.levelChanges[2] == 0);

    // Switch back to scheduler-driven governor (gCpuGovernor == 1): each cluster drives its own EPSS domain
    // and writes all active per-core slots (3 for dom0, 4 for dom1, 1 for dom2) without touching adjacent words.
    gCpuGovernor = 1;
    clockNow += 10000;
    heavy.stamp = clockNow;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &idleT, &heavyT, nullptr, nullptr);
    CHECK(hw.perfSlot(0, 0) == 14u && hw.perfSlot(0, 1) == 14u && hw.perfSlot(0, 2) == 14u);
    CHECK(hw.perfSlot(0, 3) == 0xeeeeeeeeu);

    governor::ThreadLoad heavyP{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
    perfcontrol_thread_data heavyPT{PERFCONTROL_CLASS_NONUI, &heavyP};
    installed.csw(CONTEXT_SWITCH, 5, clockNow, 0, &idleT, &heavyPT, nullptr, nullptr);
    CHECK(hw.perfSlot(1, 0) == 19u && hw.perfSlot(1, 1) == 19u && hw.perfSlot(1, 2) == 19u && hw.perfSlot(1, 3) == 19u);

    governor::ThreadLoad heavyX{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
    perfcontrol_thread_data heavyXT{PERFCONTROL_CLASS_NONUI, &heavyX};
    installed.csw(CONTEXT_SWITCH, 7, clockNow, 0, &idleT, &heavyXT, nullptr, nullptr);
    CHECK(hw.perfSlot(2, 0) == 17u && hw.perfSlot(2, 1) == 0xeeeeeeeeu);

    // Quantum expiry on dom1 uses try-lock and only rises.
    hw.locks[1].held = true;
    schedState.sched[1].nextLevel = 5;
    schedState.curKhz[1] = schedState.domains[1].levels[5].khz;
    clockNow += 10000;
    installed.state_update(QUANTUM_EXPIRY, 5, clockNow, 0, &heavyPT, nullptr);
    CHECK(hw.locks[1].misses == 1u);
    hw.locks[1].held = false;
    installed.state_update(QUANTUM_EXPIRY, 5, clockNow, 0, &heavyPT, nullptr);
    CHECK(hw.perfSlot(1, 0) == 19u && hw.perfSlot(1, 3) == 19u);
}

void testSm8635InputBoostAndThermalCeiling()
{
    Sm8635EpssHarness hw;
    const auto &dom0 = schedState.domains[0];
    const auto &dom1 = schedState.domains[1];
    const auto &dom2 = schedState.domains[2];

    clockNow = 500000;
    boostInputNow();

    // Efficiency-knee SM8635 input-boost OPPs:
    // dom0=1478.4 MHz (idx 9, 704 mV below +96 mV cliff), dom1=2073.6 MHz (idx 13, 800 mV knee),
    // dom2=2304.0 MHz (idx 12, 800 mV knee), 200 ms hold.
    CHECK(governor::kSm8635InputBoostDurationMs == 200u);
    CHECK(hw.perfSlot(0, 0) == 9u && hw.perfSlot(0, 2) == 9u && dom0.levels[9].khz == 1478400u);
    CHECK(hw.perfSlot(1, 0) == 13u && hw.perfSlot(1, 3) == 13u && dom1.levels[13].khz == 2073600u);
    CHECK(hw.perfSlot(2, 0) == 12u && dom2.levels[12].khz == 2304000u);
    CHECK(schedState.inputBoosts == 1u);

    // Hold for kSm8635InputBoostDurationMs (200 ms) without redundant MMIO writes on repeated touch frames,
    // then immediately expire back to idle floor once the hold window elapses.
    const uint64_t holdUs = uint64_t(governor::kSm8635InputBoostDurationMs) * 1000ULL;
    clockNow += 50000;
    boostInputNow();
    CHECK(schedState.levelChanges[0] == 1u && schedState.levelChanges[1] == 1u && schedState.levelChanges[2] == 1u);
    CHECK(tracker.inputBoostFloorKhz(0, clockNow + holdUs - 1u) == 1478400u);
    CHECK(tracker.inputBoostFloorKhz(1, clockNow + holdUs - 1u) == 2073600u);
    CHECK(tracker.inputBoostFloorKhz(2, clockNow + holdUs - 1u) == 2304000u);
    CHECK(tracker.inputBoostFloorKhz(0, clockNow + holdUs) == 0u);
    CHECK(tracker.inputBoostFloorKhz(1, clockNow + holdUs) == 0u);
    CHECK(tracker.inputBoostFloorKhz(2, clockNow + holdUs) == 0u);

    // Decay back to minimum OPP after hold window elapses with no active load.
    const uint64_t afterHold = clockNow + holdUs;
    CHECK(tracker.domainDemandKhz(schedState.domainMask[0], afterHold, dom0.levels[9].khz,
                                  schedState.maxKhz[0], 0, 0) == 0u);
    CHECK(tracker.domainDemandKhz(schedState.domainMask[1], afterHold, dom1.levels[13].khz,
                                  schedState.maxKhz[1], 0, 1) == 0u);
    CHECK(tracker.domainDemandKhz(schedState.domainMask[2], afterHold, dom2.levels[12].khz,
                                  schedState.maxKhz[2], 0, 2) == 0u);

    // Thermal/battery boost gate (schedState.boostsAllowed == 0) suppresses boostInputNow() completely.
    clockNow = afterHold + 10000;
    for (unsigned d = 0; d < 3u; ++d) {
        schedState.sched[d].nextLevel = 0;
        schedState.curKhz[d] = schedState.domains[d].levels[0].khz;
        hw.regs[d][0x320u / 4u] = 0u;
    }
    schedState.boostsAllowed = 0u;
    const uint64_t boostsBeforeGate = schedState.inputBoosts;
    boostInputNow();
    CHECK(schedState.inputBoosts == boostsBeforeGate);
    CHECK(hw.perfSlot(0, 0) == 0u && hw.perfSlot(1, 0) == 0u && hw.perfSlot(2, 0) == 0u);
    CHECK(tracker.inputBoostFloorKhz(1, clockNow + 1000u) == 0u);
    schedState.boostsAllowed = 1u;

    // Low-power profile ceiling strictly suppresses input boost across all 3 domains.
    // Profile::Low limits = {48%, 48%, 40%} -> dom0 idx 6 (1152 MHz), dom1 idx 9 (1593.6 MHz), dom2 idx 6 (1324.8 MHz).
    for (unsigned d = 0; d < 3u; ++d) {
        schedState.sched[d].nextLevel = 0;
        schedState.curKhz[d] = schedState.domains[d].levels[0].khz;
    }
    schedState.sched[0].maxLevel = 6u;
    schedState.sched[1].maxLevel = 9u;
    schedState.sched[2].maxLevel = 6u;
    boostInputNow();
    CHECK(hw.perfSlot(0, 0) == 6u && hw.perfSlot(1, 0) == 9u && hw.perfSlot(2, 0) == 6u);

    // Thermal wall ceiling strictly caps input boost across all 3 domains.
    clockNow += holdUs + 50000;
    for (unsigned d = 0; d < 3u; ++d) {
        schedState.sched[d].nextLevel = 0;
        schedState.curKhz[d] = schedState.domains[d].levels[0].khz;
    }
    schedState.sched[0].maxLevel = 6u;  // Band 3 / Park cap
    schedState.sched[1].maxLevel = 9u;  // Band 2 / SRB 704 mV cap (1593.6 MHz)
    schedState.sched[2].maxLevel = 5u;  // Band 3 cap (1209.6 MHz)
    boostInputNow();
    CHECK(hw.perfSlot(0, 0) == 6u && hw.perfSlot(1, 0) == 9u && hw.perfSlot(2, 0) == 5u);

    // Emergency stage (LUT[0]) clamps even saturated demand.
    schedState.sched[1].maxLevel = 0u;
    CHECK(tracker.domainDemandKhz(schedState.domainMask[1], clockNow, dom1.levels[0].khz,
                                  schedState.maxKhz[1], dom1.levels[0].khz, 1) == dom1.levels[0].khz);

    // Live sysctl input-boost parser / formatter / atomic update validation edge cases.
    uint32_t vals[3] = {1u, 2u, 3u};
    CHECK(!governor::parseInputBoostKhz(nullptr, vals));
    CHECK(!governor::parseInputBoostKhz("", vals));
    CHECK(!governor::parseInputBoostKhz("1593600,2688000", vals));
    CHECK(!governor::parseInputBoostKhz("1593600,2688000,2899200,100", vals));
    CHECK(!governor::parseInputBoostKhz("1593600,,2899200", vals));
    CHECK(!governor::parseInputBoostKhz("-1593600,2688000,2899200", vals));
    CHECK(!governor::parseInputBoostKhz("+1593600,2688000,2899200", vals));
    CHECK(!governor::parseInputBoostKhz("1593600,2688000,2899200abc", vals));
    CHECK(!governor::parseInputBoostKhz("999999999999999,2688000,2899200", vals));
    CHECK(!governor::parseInputBoostKhz("200000,2688000,2899200", vals));  // below dom0 min 307200
    CHECK(!governor::parseInputBoostKhz("2016001,2688000,2899200", vals)); // above dom0 max 2016000
    CHECK(!governor::parseInputBoostKhz("1593600,300000,2899200", vals));  // below dom1 min 384000
    CHECK(!governor::parseInputBoostKhz("1593600,2803201,2899200", vals)); // above dom1 max 2803200
    CHECK(!governor::parseInputBoostKhz("1593600,2688000,500000", vals));  // below dom2 min 614400
    CHECK(!governor::parseInputBoostKhz("1593600,2688000,3014401", vals)); // above dom2 max 3014400
    // Failed parses must not mutate output array.
    CHECK(vals[0] == 1u && vals[1] == 2u && vals[2] == 3u);

    // Valid whitespace, exact min/max bounds, and 0 (disable per domain).
    CHECK(governor::parseInputBoostKhz(" 1478400, 2073600 , 2304000 \n", vals));
    CHECK(vals[0] == 1478400u && vals[1] == 2073600u && vals[2] == 2304000u);
    CHECK(governor::parseInputBoostKhz("307200,384000,614400", vals));
    CHECK(vals[0] == 307200u && vals[1] == 384000u && vals[2] == 614400u);
    CHECK(governor::parseInputBoostKhz("2016000,2803200,3014400", vals));
    CHECK(vals[0] == 2016000u && vals[1] == 2803200u && vals[2] == 3014400u);
    CHECK(governor::parseInputBoostKhz("0,2803200,0", vals));
    CHECK(vals[0] == 0u && vals[1] == 2803200u && vals[2] == 0u);

    // Formatter round-trip and small-buffer safety.
    char fmtBuf[64] = {};
    CHECK(governor::formatInputBoostKhz(vals, fmtBuf, sizeof(fmtBuf)) == 11u);
    CHECK(std::strcmp(fmtBuf, "0,2803200,0") == 0);
    char tiny[4] = {};
    CHECK(governor::formatInputBoostKhz(vals, tiny, sizeof(tiny)) == 0u && tiny[0] == '\0');
    CHECK(governor::formatInputBoostKhz(nullptr, fmtBuf, sizeof(fmtBuf)) == 0u);

    // Live atomic override applies cleanly via boostInputNow() and honors 0=disabled.
    tracker.setInputBoostKhz(vals);
    uint32_t readBack[3] = {};
    tracker.getInputBoostKhz(readBack);
    CHECK(readBack[0] == 0u && readBack[1] == 2803200u && readBack[2] == 0u);
    for (unsigned d = 0; d < 3u; ++d) {
        schedState.sched[d].maxLevel = dom0.count - 1u;
        schedState.sched[d].nextLevel = 0u;
        schedState.curKhz[d] = schedState.domains[d].levels[0].khz;
        hw.regs[d][0x320u / 4u] = 0u;
    }
    schedState.sched[1].maxLevel = dom1.count - 1u;
    schedState.sched[2].maxLevel = dom2.count - 1u;
    clockNow += holdUs + 50000;
    boostInputNow();
    CHECK(hw.perfSlot(0, 0) == 0u && hw.perfSlot(1, 0) == 19u && hw.perfSlot(2, 0) == 0u);
}

void testSm8635SrbBackgroundCapAndInteractiveFloor()
{
    Sm8635EpssHarness hw(true);
    const auto &dom0 = schedState.domains[0];
    const auto &dom1 = schedState.domains[1];
    const auto &dom2 = schedState.domains[2];

    clockNow = 1000000;
    perfcontrol_thread_data idleT{PERFCONTROL_CLASS_IDLE, nullptr};

    // 1. Background-only load on dom1 (CPU 3) with SRB=1 must stay <= idx 9 (1593.6 MHz @ 704 mV),
    //    preventing APC1 from raising dom2 above 704 mV. Similarly dom0 <= 1344 MHz (idx 8), dom2 <= 1324.8 MHz (idx 6).
    governor::ThreadLoad bg0{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
    governor::ThreadLoad bg1{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
    governor::ThreadLoad bg2{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
    perfcontrol_thread_data bg0T{PERFCONTROL_CLASS_BACKGROUND, &bg0};
    perfcontrol_thread_data bg1T{PERFCONTROL_CLASS_UTILITY, &bg1};
    perfcontrol_thread_data bg2T{PERFCONTROL_CLASS_BACKGROUND, &bg2};
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &idleT, &bg0T, nullptr, nullptr);
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &idleT, &bg1T, nullptr, nullptr);
    installed.csw(CONTEXT_SWITCH, 7, clockNow, 0, &idleT, &bg2T, nullptr, nullptr);
    CHECK(hw.perfSlot(0, 0) == 8u && dom0.levels[8].khz == 1344000u);
    CHECK(hw.perfSlot(1, 0) == 9u && dom1.levels[9].khz == 1593600u);
    CHECK(hw.perfSlot(2, 0) == 6u && dom2.levels[6].khz == 1324800u);

    // 2. Switching a NONUI thread onto dom1 immediately lifts the SRB background cap to full demand.
    clockNow += 5000;
    governor::ThreadLoad nonui{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
    perfcontrol_thread_data nonuiT{PERFCONTROL_CLASS_NONUI, &nonui};
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &bg1T, &nonuiT, nullptr, nullptr);
    CHECK(hw.perfSlot(1, 0) == 19u);

    // 3. Brief preemption of NONUI by BACKGROUND retains demand during the 4 ms grace window,
    //    then once > 4 ms passes with only BACKGROUND active, SRB cap re-engages (after 5 ms downRateLimit).
    clockNow += 200;
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &nonuiT, &bg1T, nullptr, nullptr);
    CHECK(tracker.domainDemandKhz(schedState.domainMask[1], clockNow, schedState.curKhz[1],
                                  schedState.maxKhz[1], 0, 1) == schedState.maxKhz[1]);
    clockNow += 6000;
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &bg1T, &bg1T, nullptr, nullptr);
    CHECK(hw.perfSlot(1, 0) == 9u && dom1.levels[9].khz == 1593600u);

    // 4. Interactive handoff burst on dom0 / dom1 / dom2 uses each domain's 704 mV floor (1478.4 / 1593.6 / 1651.2 MHz).
    clockNow += 50000;
    installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &bg0T, &idleT, nullptr, nullptr);
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &bg1T, &idleT, nullptr, nullptr);
    installed.csw(CONTEXT_SWITCH, 7, clockNow, 0, &bg2T, &idleT, nullptr, nullptr);
    clockNow += 50000;
    auto handoffTest = [&](unsigned cpu, unsigned dom, unsigned expectedIdx, uint32_t expectedKhz) {
        governor::ThreadLoad a{clockNow - 200, governor::kUtilOne / 32, governor::kUtilOne / 32, 0, 0};
        governor::ThreadLoad b{clockNow - 200, governor::kUtilOne / 32, governor::kUtilOne / 32, 0, 0};
        perfcontrol_thread_data aT{PERFCONTROL_CLASS_UI, &a}, bT{PERFCONTROL_CLASS_UI, &b};
        installed.csw(CONTEXT_SWITCH, cpu, clockNow, 0, &idleT, &aT, nullptr, nullptr);
        clockNow += 200;
        installed.csw(CONTEXT_SWITCH, cpu, clockNow, 0, &aT, &bT, nullptr, nullptr);
        clockNow += 200;
        installed.csw(CONTEXT_SWITCH, cpu, clockNow, 0, &bT, &aT, nullptr, nullptr);
        CHECK(tracker.coreInteractiveFloorKhz(cpu, clockNow, dom) == expectedKhz);
        // After the 500 us schedutil up_rate_limit_us elapses, the next handoff commits to EPSS MMIO.
        clockNow += 200;
        installed.csw(CONTEXT_SWITCH, cpu, clockNow, 0, &aT, &bT, nullptr, nullptr);
        CHECK(hw.perfSlot(dom, 0) >= expectedIdx);
        clockNow += 5000;
        installed.csw(CONTEXT_SWITCH, cpu, clockNow, 0, &bT, &idleT, nullptr, nullptr);
        CHECK(tracker.coreInteractiveFloorKhz(cpu, clockNow, dom) == 0u);
    };
    handoffTest(0, 0, 9u, 1478400u);
    handoffTest(4, 1, 9u, 1593600u);
    handoffTest(7, 2, 8u, 1651200u);

    // 5. Rapid wake (< 1 ms idle) boosts interactive floor after two wakes, while >= 2 ms idle clears stale burst.
    clockNow += 50000;
    governor::ThreadLoad rw{clockNow - 200, governor::kUtilOne / 32, governor::kUtilOne / 32, 0, 0};
    perfcontrol_thread_data rwT{PERFCONTROL_CLASS_UI, &rw};
    installed.csw(CONTEXT_SWITCH, 4, clockNow, 0, &idleT, &rwT, nullptr, nullptr);
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 4, clockNow, 0, &rwT, &idleT, nullptr, nullptr);
    clockNow += 500; // < 1 ms (halfLife >> 5 = 1000 us)
    installed.csw(CONTEXT_SWITCH, 4, clockNow, 0, &idleT, &rwT, nullptr, nullptr);
    CHECK(tracker.coreInteractiveFloorKhz(4, clockNow, 1) == 0u); // 256 < 512
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 4, clockNow, 0, &rwT, &idleT, nullptr, nullptr);
    clockNow += 500;
    installed.csw(CONTEXT_SWITCH, 4, clockNow, 0, &idleT, &rwT, nullptr, nullptr);
    CHECK(tracker.coreInteractiveFloorKhz(4, clockNow, 1) == 0u); // ~499 < 512
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 4, clockNow, 0, &rwT, &idleT, nullptr, nullptr);
    clockNow += 500;
    installed.csw(CONTEXT_SWITCH, 4, clockNow, 0, &idleT, &rwT, nullptr, nullptr);
    CHECK(tracker.coreInteractiveFloorKhz(4, clockNow, 1) == 1593600u); // 3 rapid wakes cross threshold 512
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 4, clockNow, 0, &rwT, &idleT, nullptr, nullptr);
    clockNow += 2500; // >= 2 ms idle clears stale burst
    installed.csw(CONTEXT_SWITCH, 4, clockNow, 0, &idleT, &rwT, nullptr, nullptr);
    CHECK(tracker.coreInteractiveFloorKhz(4, clockNow, 1) == 0u);
    CHECK((tracker.cores[4].burstSlot & 2047u) == 0u);
}

void testSm8635UnregisterDrainAndRestart(bool alreadyInside, bool skipIpi)
{
    Sm8635EpssHarness hw;
    Dispatch dispatch;
    remoteCpu = &dispatch;
    dispatch.skipIpi = skipIpi;
    governor::ThreadLoad load{};
    perfcontrol_thread_data worker{PERFCONTROL_CLASS_NONUI, &load};
    clockNow = 2000000;
    {
        std::lock_guard<std::mutex> irq(dispatch.irq);
        std::unique_lock<std::mutex> callback(dispatch.callback);
        const auto oldCsw = installed.csw;
        if (alreadyInside) stopOnClock = true;
        else dispatch.startStop();
        oldCsw(CONTEXT_SWITCH, 3, clockNow, 0, nullptr, &worker, nullptr, nullptr);
        CHECK(!installed.csw && !installed.state_update);
        CHECK(tracker.cores[3].rqRunning == alreadyInside);
        CHECK(dispatch.stop.wait_for(std::chrono::seconds(0)) == std::future_status::timeout);
        callback.unlock();
        if (skipIpi) dispatch.stop.wait();
    }
    dispatch.stop.get();
    CHECK(dispatch.slept == skipIpi);
    remoteCpu = nullptr;

    // Re-registering resets tracker.base so stale pre-restart stamps cannot corrupt demand.
    const uint64_t staleStamp = clockNow;
    clockNow = 3000000;
    tracker.base = clockNow;
    registerPerfcontrol();
    CHECK(installed.csw && installed.state_update);
    governor::ThreadLoad stale{staleStamp, governor::kUtilOne, governor::kUtilOne, governor::kUtilOne, 0};
    perfcontrol_thread_data staleT{PERFCONTROL_CLASS_NONUI, &stale};
    installed.csw(CONTEXT_SWITCH, 3, staleStamp, 0, nullptr, &staleT, nullptr, nullptr);
    CHECK(stale.stamp == staleStamp); // rejected by accepts(timestamp)
    ++clockNow;
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &staleT, nullptr, nullptr, nullptr);
    // Treated as fresh (util/fiUtil reset to 0.5) rather than growing over the mode-0 gap.
    CHECK(stale.util == governor::kUtilOne / 2 && stale.stamp == clockNow);
}

void testSm8635DiagnosticsAndDeferredSecondaryDomains()
{
    Sm8635EpssHarness hw(false);
    // Simulate boot state where dom0 is enabled (en=0x3) while dom1/dom2 are disabled (en=0x2)
    // prior to secondary CPU SMP bringup.
    schedState.domains[1] = {};
    schedState.ep[1] = {};
    schedState.maxKhz[1] = 0;
    schedState.sched[1].maxLevel = 0;
    schedState.domains[2] = {};
    schedState.ep[2] = {};
    schedState.maxKhz[2] = 0;
    schedState.sched[2].maxLevel = 0;
    const bool bootSrb[3] = {false, false, false};
    tracker.configureSm8635(bootSrb);

    clockNow = 4000000;
    governor::ThreadLoad worker{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
    perfcontrol_thread_data workerT{PERFCONTROL_CLASS_NONUI, &worker};
    perfcontrol_thread_data idleT{PERFCONTROL_CLASS_IDLE, nullptr};

    // Bad cpu id increments cswCpuIdBad; unready dom1/dom2 still increment cswSeen without committing.
    installed.csw(CONTEXT_SWITCH, 99, clockNow, 0, &idleT, &workerT, nullptr, nullptr);
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &idleT, &workerT, nullptr, nullptr);
    installed.csw(CONTEXT_SWITCH, 7, clockNow, 0, &idleT, &workerT, nullptr, nullptr);
    CHECK(schedState.cswCpuIdBad == 1u);
    CHECK(schedState.cswSeen[1] == 1u && schedState.cswUpdates[1] == 0u);
    CHECK(schedState.cswSeen[2] == 1u && schedState.cswUpdates[2] == 0u);

    // Late SMP enable: dom1/dom2 populate with srb=1 and immediately accept csw + input boost + SRB bg cap.
    auto enableDom = [&](unsigned d, const uint32_t *lvals, unsigned count) {
        auto &dom = schedState.domains[d];
        for (unsigned i = 0; i < count; ++i) {
            dom.levels[i].key = i;
            dom.levels[i].value = lvals[i];
            dom.levels[i].khz = lvals[i] * 19200u;
            dom.levels[i].latencyUs = 30u;
        }
        dom.canSet = true;
        schedState.ep[d].regs = hw.regs[d];
        schedState.ep[d].perfStateOffset = Sm8635EpssHarness::kPerfOff;
        schedState.ep[d].slots = 1u;
        schedState.ep[d].srb = true;
        schedState.maxKhz[d] = dom.levels[count - 1u].khz;
        schedState.curKhz[d] = dom.levels[0].khz;
        schedState.sched[d].nextLevel = 0u;
        schedState.sched[d].maxLevel = count - 1u;
        schedState.sched[d].lastUpdate = 0u;
        dom.count = uint8_t(count);
        schedState.sched[d].upRateLimitAbs = governor::upRateLimitUs(dom);
        schedState.sched[d].downRateLimitAbs = governor::downRateLimitUs(dom);
        dom.count = 0;
        __atomic_store_n(&dom.count, uint8_t(count), __ATOMIC_RELEASE);
    };
    enableDom(1, kDom1Lval, 20);
    enableDom(2, kDom2Lval, 18);
    __atomic_store_n(&tracker.bgSrbCapKhz[1], governor::kSm8635BgSrbCapKhz[1], __ATOMIC_RELEASE);
    __atomic_store_n(&tracker.bgSrbCapKhz[2], governor::kSm8635BgSrbCapKhz[2], __ATOMIC_RELEASE);

    clockNow += 10000;
    // Clear the 4 ms grace window from the earlier NONUI run before testing background SRB cap.
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &workerT, &idleT, nullptr, nullptr);
    installed.csw(CONTEXT_SWITCH, 7, clockNow, 0, &workerT, &idleT, nullptr, nullptr);
    clockNow += 5000;
    governor::ThreadLoad bg1{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
    governor::ThreadLoad bg2{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
    perfcontrol_thread_data bg1d{PERFCONTROL_CLASS_BACKGROUND, &bg1};
    perfcontrol_thread_data bg2d{PERFCONTROL_CLASS_BACKGROUND, &bg2};
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &idleT, &bg1d, nullptr, nullptr);
    installed.csw(CONTEXT_SWITCH, 7, clockNow, 0, &idleT, &bg2d, nullptr, nullptr);
    // With IdleDrop, workerT -> idleT sees domainIdle (target=0 == curTarget=0) and skips
    // the spurious idle ramp-up, so only idleT -> bg commits (cswUpdates == 1).
    CHECK(schedState.cswSeen[1] == 3u && schedState.cswUpdates[1] == 1u);
    CHECK(schedState.cswSeen[2] == 3u && schedState.cswUpdates[2] == 1u);
    CHECK(hw.perfSlot(1, 0) == 9u && hw.perfSlot(2, 0) == 6u);

    clockNow += 1000;
    boostInputNow();
    CHECK(hw.perfSlot(1, 0) == 13u && hw.perfSlot(2, 0) == 12u);
}

void testSm8635DebounceDownHoldAndCompositorFloor()
{
    static_assert(governor::kMinDownHoldUs == 0u, "Balanced downHold must be 0 ms");
    static_assert(governor::kPerfDownHoldUs == 16000u, "Performance opt-in downHold must be 16 ms");

    // 1. Balanced default (downHoldAbs = kMinDownHoldUs = 0) + FastRequest::IdleDrop:
    //    when the last active core switches to idle (domainIdle), drop immediately to OPP0
    //    bypassing the 5 ms downRateLimitUs (only respecting 500 us upRateLimitUs).
    {
        Sm8635EpssHarness hw(true);
        schedState.sched[1].downHoldAbs = governor::kMinDownHoldUs;
        schedState.sched[1].lowSinceAbs = 0;

        clockNow = 5000000;
        governor::ThreadLoad heavy{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
        perfcontrol_thread_data heavyT{PERFCONTROL_CLASS_UI, &heavy};
        perfcontrol_thread_data idleT{PERFCONTROL_CLASS_IDLE, nullptr};

        installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &idleT, &heavyT, nullptr, nullptr);
        const unsigned peakSlot = hw.perfSlot(1, 0);
        CHECK(peakSlot >= 13u);

        // Only 600 us elapsed (< 5000 us downRateLimitUs, >= 500 us upRateLimitUs):
        // switching the sole active core on dom1 to idle triggers IdleDrop -> OPP0 immediately!
        clockNow += 600;
        installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &heavyT, &idleT, nullptr, nullptr);
        CHECK(hw.perfSlot(1, 0) == 0u);

        // Even with noteCompositorActive called, compositorFloorKhz is 0 and never pins idle clusters.
        tracker.noteCompositorActive(clockNow, 200000);
        CHECK(tracker.compositorFloorKhz(1u, clockNow + 1000) == 0u);
        clockNow += 1000;
        installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &idleT, &idleT, nullptr, nullptr);
        CHECK(hw.perfSlot(1, 0) == 0u);
    }

    // 2. Opt-in Performance downHoldAbs (16 ms) holds across active low-demand threads,
    //    yet IdleDrop STILL drops immediately when all domain cores go idle.
    {
        Sm8635EpssHarness hw(true);
        schedState.sched[1].downHoldAbs = governor::kPerfDownHoldUs;
        schedState.sched[1].lowSinceAbs = 0;

        clockNow = 6000000;
        governor::ThreadLoad heavy{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
        perfcontrol_thread_data heavyT{PERFCONTROL_CLASS_UI, &heavy};
        perfcontrol_thread_data idleT{PERFCONTROL_CLASS_IDLE, nullptr};

        installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &idleT, &heavyT, nullptr, nullptr);
        const unsigned peakSlot = hw.perfSlot(1, 0);
        CHECK(peakSlot >= 13u);

        // Keep cpu 4 lightly active so domain is NOT idle; Performance 16 ms downHold holds < 16 ms.
        clockNow += 6000;
        installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &heavyT, &idleT, nullptr, nullptr);
        // That dropped to 0 via IdleDrop because cpu 4 wasn't running yet!
        CHECK(hw.perfSlot(1, 0) == 0u);

        // Run heavy on cpu 3 + background on cpu 4 simultaneously, then retire heavy on cpu 3.
        clockNow += 6000;
        heavy.stamp = clockNow;
        governor::ThreadLoad bg{clockNow, governor::kUtilOne / 8, governor::kUtilOne / 8, 0, 0};
        perfcontrol_thread_data bgT{PERFCONTROL_CLASS_BACKGROUND, &bg};
        installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &idleT, &heavyT, nullptr, nullptr);
        installed.csw(CONTEXT_SWITCH, 4, clockNow, 0, &idleT, &bgT, nullptr, nullptr);
        CHECK(hw.perfSlot(1, 0) == peakSlot);

        // Retire heavy on cpu 3 while cpu 4 still runs bgT -> domain NOT idle (not IdleDrop).
        clockNow += 6000;
        installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &heavyT, &idleT, nullptr, nullptr);
        // Let cpu 3's residual idle wall/fi decay well below peak, then sample via cpu 4 csw.
        clockNow += 60000;
        installed.csw(CONTEXT_SWITCH, 4, clockNow, 0, &idleT, &bgT, nullptr, nullptr);
        CHECK(hw.perfSlot(1, 0) == peakSlot); // latches lowSinceAbs
        clockNow += 9000; // 9 ms < 16 ms -> still held
        installed.csw(CONTEXT_SWITCH, 4, clockNow, 0, &idleT, &bgT, nullptr, nullptr);
        CHECK(hw.perfSlot(1, 0) == peakSlot);
        clockNow += 8000; // 17 ms >= 16 ms -> drops now!
        installed.csw(CONTEXT_SWITCH, 4, clockNow, 0, &idleT, &bgT, nullptr, nullptr);
        CHECK(hw.perfSlot(1, 0) < peakSlot);
    }

    // 3. Background util damping (ported S8E Schedutil.h):
    //    UTILITY/BACKGROUND threads start at 25% util, ignore fiEst/rqUtil carry-over,
    //    cap at 50% util, and never build interactive burst.
    {
        Sm8635EpssHarness hw(false); // SRB=0 so we test pure BG util damping without SRB cap
        clockNow = 7000000;
        perfcontrol_thread_data idleT{PERFCONTROL_CLASS_IDLE, nullptr};
        governor::ThreadLoad freshBg{};
        perfcontrol_thread_data freshBgT{PERFCONTROL_CLASS_BACKGROUND, &freshBg};

        installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &idleT, &freshBgT, nullptr, nullptr);
        CHECK((freshBg.flags & governor::kThreadFlagBackground) != 0u);
        CHECK(freshBg.util == governor::kUtilOne / 4);
        CHECK(freshBg.fiUtil == governor::kUtilOne / 4);
        // 25% util / 80% target = 31.25% maxKhz (~876 MHz), well below half-max (1401 MHz).
        CHECK(schedState.curKhz[1] < schedState.maxKhz[1] / 2u);

        // Even with saturated fiEst/util, BG thread caps at 50% slot (<= 62.5% maxKhz) and never hits max OPP.
        clockNow += 10000;
        governor::ThreadLoad satBg{clockNow, governor::kUtilOne, governor::kUtilOne, governor::kUtilOne, 0};
        perfcontrol_thread_data satBgT{PERFCONTROL_CLASS_UTILITY, &satBg};
        installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &freshBgT, &satBgT, nullptr, nullptr);
        CHECK((satBg.flags & governor::kThreadFlagBackground) != 0u);
        CHECK(hw.perfSlot(1, 0) < schedState.domains[1].count - 1u);
        CHECK(tracker.coreInteractiveFloorKhz(3, clockNow, 1u) == 0u);
    }
}

void testSm8635BusyFloorAndLaunchBoost()
{
    // 1. Ported S8E busyFloorKhz: respects measured per-core busy% when PELT lags.
    const governor::Domain perf = makeDomain(kPerfOpps);
    const governor::Domain empty{};
    CHECK(governor::busyFloorKhz(perf, 0u, -1) == 0u);
    CHECK(governor::busyFloorKhz(empty, 0u, 950) == 0u);
    CHECK(governor::busyFloorKhz(perf, 0u, 0) == perf.levels[0].khz);
    // 80% busy (800 permille) holds current OPP; 85% busy steps up; >= 90% jumps to max OPP.
    CHECK(governor::busyFloorKhz(perf, 4u, 800) == perf.levels[4].khz);
    CHECK(governor::busyFloorKhz(perf, 4u, 850) > perf.levels[4].khz);
    CHECK(governor::busyFloorKhz(perf, 0u, 900) == perf.levels[perf.count - 1u].khz);
    CHECK(governor::busyFloorKhz(perf, 0u, 1000) == perf.levels[perf.count - 1u].khz);

    // 2. Tracker 1500 ms app-launch boost floor: active during window, subordinate to thermalCapKhz,
    //    overrides bgSrbCapKhz while active, and releases cleanly on expiry.
    governor::Tracker tr;
    tr.halfLife = 32000ULL;
    tr.base = 1000ULL;
    const bool srb[3] = {false, true, true};
    tr.configureSm8635(srb);
    const uint64_t t0 = 100000ULL;
    CHECK(tr.launchBoostFloorKhz(0u, t0) == 0u);
    tr.noteLaunchBoost(t0, 1500000ULL);
    CHECK(tr.launchBoostFloorKhz(0u, t0) == governor::kSm8635InputBoostKhz[0]);
    CHECK(tr.launchBoostFloorKhz(1u, t0 + 500000ULL) == governor::kSm8635InputBoostKhz[1]);
    CHECK(tr.launchBoostFloorKhz(2u, t0 + 1499999ULL) == governor::kSm8635InputBoostKhz[2]);
    CHECK(tr.launchBoostFloorKhz(2u, t0 + 1500000ULL) == 0u);
    // domainDemandKhz elevates even with no active threads, and respects thermalCapKhz.
    CHECK(tr.domainDemandKhz(1ULL << 7, t0 + 1000ULL, 614400u, 3014400u, 3014400u, 2u) ==
          governor::kSm8635InputBoostKhz[2]);
    CHECK(tr.domainDemandKhz(1ULL << 7, t0 + 1000ULL, 614400u, 3014400u, 1800000u, 2u) == 1800000u);
}

void testSm8635DeadlineDvfsFormulaAndGating()
{
    // Pure formula checks (remaining_work / remaining_time, clamped to OPP & thermal ceiling).
    CHECK(governor::computeDeadlineFloorKhz(0, 5000, 1000000, 2803200) == 0u);
    CHECK(governor::computeDeadlineFloorKhz(4000, 4000, 1200000, 2803200) == 1200000u);
    // 4 ms work at 1.2 GHz with only 2 ms remaining requires 2.4 GHz.
    CHECK(governor::computeDeadlineFloorKhz(4000, 2000, 1200000, 2803200) == 2400000u);
    // 4 ms work at 1.2 GHz with 1 ms remaining clamps to maxKhz (2.8032 GHz).
    CHECK(governor::computeDeadlineFloorKhz(4000, 1000, 1200000, 2803200) == 2803200u);
    // Overrun (remainingTime == 0) requests maxKhz unless thermalCapKhz is lower.
    CHECK(governor::computeDeadlineFloorKhz(4000, 0, 1200000, 2803200) == 2803200u);
    CHECK(governor::computeDeadlineFloorKhz(4000, 0, 1200000, 2803200, 1593600u) == 1593600u);
    // Thermal cap strictly dominates normal formula output.
    CHECK(governor::computeDeadlineFloorKhz(4000, 2000, 1200000, 2803200, 1800000u) == 1800000u);

    // Integration checks with SchedulerCallbacks.inc + sysctl gating (default OFF).
    gCpuDeadlineDvfs = 0;
    currentCpuNumber = 3; // dom1 (P-A720)
    Sm8635EpssHarness hw;
    clockNow = 200000;
    // Start at OPP0 (384 MHz). Seed completed frame (4 ms work at 1.5 GHz, type 3).
    perfcontrol_work_interval wiFinish{};
    wiFinish.create_flags = (3u << 28);
    wiFinish.start = clockNow - 4000;
    wiFinish.finish = clockNow;
    wiFinish.deadline = clockNow - 500; // late finish (+500 us)
    schedState.curKhz[1] = 1500000u;
    installed.work_interval_notify(nullptr, &wiFinish);
    CHECK(tracker.deadline[1].notifyCount == 1u);
    CHECK(tracker.deadline[1].lateCount == 1u);
    CHECK(tracker.deadline[1].overrunCount == 1u);
    CHECK(tracker.deadline[1].typeNotify[3] == 1u);
    CHECK(tracker.deadline[1].typeLate[3] == 1u);

    // Default OFF: in-flight tight deadline counts telemetry but does NOT actuate EPSS.
    perfcontrol_work_interval wiTight{};
    wiTight.create_flags = (3u << 28);
    wiTight.start = clockNow;
    wiTight.finish = 0;
    wiTight.deadline = clockNow + 2000; // 4 ms work @ 1.5 GHz into 2 ms -> would need 2.8 GHz
    installed.work_interval_notify(nullptr, &wiTight);
    CHECK(tracker.deadline[1].notifyCount == 2u);
    CHECK(hw.perfSlot(1, 0) == 0u);
    CHECK(tracker.deadline[1].floorHits == 0u);

    // Enable sysctl: tight deadline raises dom1 EPSS floor, clamped to OPP table.
    gCpuDeadlineDvfs = 1;
    clockNow += 1000;
    wiTight.start = clockNow;
    wiTight.deadline = clockNow + 2500; // 4 ms * 1.5 GHz / 2.5 ms = 2.4 GHz
    installed.work_interval_notify(nullptr, &wiTight);
    CHECK(tracker.deadline[1].floorHits >= 1u);
    const unsigned dlSlot = hw.perfSlot(1, 0);
    CHECK(dlSlot >= 16u); // dom1 idx 16 = 2457.6 MHz >= 2400 MHz
    CHECK(schedState.domains[1].levels[dlSlot].khz >= 2400000u);

    // Thermal ceiling strictly overrides deadline floor even on overrun.
    schedState.sched[1].maxLevel = 9u; // 1593.6 MHz ceiling
    clockNow += 1000;
    wiTight.start = clockNow;
    wiTight.deadline = clockNow + 500;
    schedState.sched[1].nextLevel = 0u;
    schedState.sched[1].lastUpdate = 0u;
    installed.work_interval_notify(nullptr, &wiTight);
    CHECK(hw.perfSlot(1, 0) == 9u);

    // Finish without nextStart releases the active deadline floor.
    clockNow += 2000;
    wiFinish.start = clockNow - 1000;
    wiFinish.finish = clockNow;
    wiFinish.deadline = clockNow + 5000;
    wiFinish.next_start = 0;
    installed.work_interval_notify(nullptr, &wiFinish);
    CHECK(tracker.deadlineFloorKhz(1, clockNow + 100, 384000u, 2803200u) == 0u);

    // Stale overrun past grace window expires cleanly.
    wiTight.start = clockNow;
    wiTight.finish = 0;
    wiTight.deadline = clockNow + 2000;
    installed.work_interval_notify(nullptr, &wiTight);
    CHECK(tracker.deadlineFloorKhz(1, clockNow + 2500, 384000u, 2803200u) == 2803200u);
    CHECK(tracker.deadlineFloorKhz(1, clockNow + 20000, 384000u, 2803200u) == 0u);

    gCpuDeadlineDvfs = 0;
    currentCpuNumber = 0;
}

void testSm8635EdgeFrameRole()
{
    // Role classification against real XNU work_interval create_flags nibbles.
    CHECK(governor::classifyFrameRole(governor::kWiTypeCaRenderServer, 0, false) == governor::FrameRole::Compositor);
    CHECK(governor::classifyFrameRole(governor::kWiTypeFrameCompositor, 0, false) == governor::FrameRole::Compositor);
    CHECK(governor::classifyFrameRole(governor::kWiTypeCaClient, 0, false) == governor::FrameRole::CaRender);
    CHECK(governor::classifyFrameRole(governor::kWiTypeDefault, 0x21u, false) == governor::FrameRole::AppMain);
    CHECK(governor::classifyFrameRole(governor::kWiTypeDefault, 0x19u, false) == governor::FrameRole::AppMain);
    CHECK(governor::classifyFrameRole(governor::kWiTypeDefault, 0x11u, false) == governor::FrameRole::Background);
    CHECK(governor::classifyFrameRole(governor::kWiTypeCaClient, 0x21u, true) == governor::FrameRole::Background);

    // Clean-room uclamp bounds.
    CHECK(governor::clampUtilByRole(0u, governor::FrameRole::Compositor) == governor::kUtilOne / 2u);
    CHECK(governor::clampUtilByRole(governor::kUtilOne, governor::FrameRole::Background) ==
          (governor::kUtilOne * 3u) / 4u);

    // Integration: default OFF does not grant leases or raise EPSS.
    gEdgeFrameRole = 0;
    gCpuDeadlineDvfs = 0;
    frameRoleTracker.resetLeases();
    currentCpuNumber = 3; // dom1 (P-A720)
    Sm8635EpssHarness hw;
    clockNow = 300000;
    perfcontrol_work_interval wi{};
    wi.create_flags = governor::kWiTypeCaRenderServer;
    wi.start = clockNow;
    wi.finish = 0;
    wi.deadline = clockNow + 8333;
    installed.work_interval_notify(nullptr, &wi);
    CHECK(frameRoleTracker.activeMask(1, clockNow + 100) == 0u);
    CHECK(hw.perfSlot(1, 0) == 0u);

    // Enable edge-frame-role: Compositor lease raises dom1 floor to P-knee (1593.6 MHz).
    gEdgeFrameRole = 1;
    clockNow += 1000;
    wi.start = clockNow;
    wi.deadline = clockNow + 8333;
    installed.work_interval_notify(nullptr, &wi);
    CHECK(frameRoleTracker.activeMask(1, clockNow + 100) != 0u);
    CHECK(frameRoleTracker.leaseGrants >= 1u);
    CHECK(hw.perfSlot(1, 0) >= 9u);
    CHECK(schedState.domains[1].levels[hw.perfSlot(1, 0)].khz >= 1593600u);

    // Thermal ceiling strictly overrides role floor.
    schedState.sched[1].maxLevel = 5u;
    schedState.sched[1].nextLevel = 0u;
    schedState.sched[1].lastUpdate = 0u;
    clockNow += 1000;
    wi.start = clockNow;
    wi.deadline = clockNow + 8333;
    installed.work_interval_notify(nullptr, &wi);
    CHECK(hw.perfSlot(1, 0) == 5u);

    // Finish without next_start immediately revokes role lease.
    clockNow += 1000;
    wi.finish = clockNow;
    wi.next_start = 0;
    installed.work_interval_notify(nullptr, &wi);
    CHECK(frameRoleTracker.activeMask(1, clockNow + 100) == 0u);

    // Lease expires after ~halfLife (32 ms) without activity.
    clockNow += 1000;
    wi.finish = 0;
    wi.start = clockNow;
    installed.work_interval_notify(nullptr, &wi);
    CHECK(frameRoleTracker.activeFloorKhz(1, clockNow + 100, 2803200u) == 1593600u);
    CHECK(frameRoleTracker.activeFloorKhz(1, clockNow + tracker.halfLife + 1, 2803200u) == 0u);

    gEdgeFrameRole = 0;
    frameRoleTracker.resetLeases();
    currentCpuNumber = 0;
}

void testSm8635EdgeThreePsetAndBgQosPin()
{
    // 1. Default OFF: legacy 2-class hint, no E-core pin.
    {
        governor::ClusterPlacementInput in{};
        in.demandUtil = governor::kUtilOne / 4u;
        in.bgOrUtilQos = true;
        const auto d = governor::selectCluster(in);
        CHECK(!d.bgPinnedToE && d.reason == 0u && d.cluster == 1u);
    }

    // 2. Standalone PW2 Q3 (bg-qos-ecore-pin=1): utility/background/idle pinned to E-cores (0).
    {
        governor::ClusterPlacementInput in{};
        in.demandUtil = governor::kUtilOne; // even high util bg stays pinned to E-cores
        in.bgOrUtilQos = true;
        in.pinBgToEcore = true;
        const auto d = governor::selectCluster(in);
        CHECK(d.cluster == 0u && d.bgPinnedToE && d.reason == 1u);
    }

    // 3. edge-three-pset=1 merges PW2 Q3 E-core pin AND performs 3-cluster energy placement.
    {
        governor::ClusterPlacementInput bg{};
        bg.bgOrUtilQos = true;
        bg.edgeThreePset = true;
        const auto dbg = governor::selectCluster(bg);
        CHECK(dbg.cluster == 0u && dbg.bgPinnedToE && dbg.reason == 1u);

        // Light foreground fits E-core energy-optimally.
        governor::ClusterPlacementInput light{};
        light.demandUtil = governor::kUtilOne / 5u; // ~205/1024 <= 360
        light.edgeThreePset = true;
        const auto dlight = governor::selectCluster(light);
        CHECK(dlight.cluster == 0u && dlight.reason == 2u);

        // Medium foreground (Compositor) skips E and fits P (cluster 1).
        governor::ClusterPlacementInput mid{};
        mid.demandUtil = governor::kUtilOne / 2u;
        mid.role = governor::FrameRole::Compositor;
        mid.edgeThreePset = true;
        const auto dmid = governor::selectCluster(mid);
        CHECK(dmid.cluster == 1u && dmid.reason == 2u);

        // Heavy foreground goes to X4 (cluster 2) when unthrottled.
        governor::ClusterPlacementInput heavy{};
        heavy.demandUtil = (governor::kUtilOne * 9u) / 10u; // ~921/1024 > 760
        heavy.edgeThreePset = true;
        heavy.maxKhz[0] = 2000000u; heavy.deliverableKhz[0] = 2000000u;
        heavy.maxKhz[1] = 2800000u; heavy.deliverableKhz[1] = 2800000u;
        heavy.maxKhz[2] = 3000000u; heavy.deliverableKhz[2] = 3000000u;
        const auto dheavy = governor::selectCluster(heavy);
        CHECK(dheavy.cluster == 2u && dheavy.reason == 2u);

        // Thermal pressure feedback: single-counted clipping throttles X4 below P -> sheds to P (reason=3).
        heavy.deliverableKhz[2] = 1500000u; // effCap[2] = 512 < effCap[1] = 760
        const auto dshed = governor::selectCluster(heavy);
        CHECK(dshed.effCap[2] == 512u);
        CHECK(dshed.effCap[1] == 760u);
        CHECK(dshed.cluster == 1u && dshed.reason == 3u);
    }

    // 4. Integration via SchedulerCallbacks.inc csw hook.
    clusterPlacementStats = {};
    gEdgeThreePset = 1;
    gBgQosEcorePin = 0;
    Sm8635EpssHarness hw;
    clockNow = 400000;
    governor::ThreadLoad bgLoad{};
    perfcontrol_thread_data bgT{PERFCONTROL_CLASS_BACKGROUND, &bgLoad};
    perfcontrol_thread_data idleT{PERFCONTROL_CLASS_IDLE, nullptr};
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &idleT, &bgT, nullptr, nullptr);
    CHECK(clusterPlacementStats.bgEcorePins == 1u);
    CHECK(clusterPlacementStats.clusterPicks[0] == 1u);
    gEdgeThreePset = 0;
    gBgQosEcorePin = 0;
}

void testSm8635PartialDomainAndBootGovActivationLock()
{
    // Simulate XNU's non-recursive IOLock mutex (panics like lock_mtx.c:165 on recursive lock).
    struct NonRecursiveIOLock {
        bool held = false;
        std::thread::id owner{};
        unsigned lockCount = 0;
        void lock()
        {
            CHECK(!(held && owner == std::this_thread::get_id()));
            CHECK(!held);
            held = true;
            owner = std::this_thread::get_id();
            ++lockCount;
        }
        void unlock()
        {
            CHECK(held && owner == std::this_thread::get_id());
            held = false;
            owner = {};
        }
    };
    struct SwLockGuard {
        NonRecursiveIOLock *lk;
        explicit SwLockGuard(NonRecursiveIOLock *l) : lk(l) { lk->lock(); }
        ~SwLockGuard() { lk->unlock(); }
    };

    // Exercise the exact caller->probePendingEpssDomains->resetSchedStateForEnable(false)->registerPerfcontrol
    // contract mirrored from MuyuThermal.cpp, plus real SchedulerCallbacks.inc partial-domain behavior.
    auto runScenario = [&](bool allDomainsFirst) {
        NonRecursiveIOLock swLock;
        NonRecursiveIOLock *gGovSwitchLockSim = &swLock;
        int gCpuGovernorBootPendingSim = 1;
        unsigned gForceThermalSampleSim = 0;
        unsigned probeCalls = 0;
        unsigned registerCalls = 0;
        IOSimpleLock fcLocks[3]{};
        uint32_t regs[3][0x100]{};
        bool hwEnabled[3] = {true, allDomainsFirst, allDomainsFirst};

        clockNow = 100000;
        gCpuGovernor = 0;
        gCpuDeadlineDvfs = 0;
        gEdgeFrameRole = 0;
        gEdgeThreePset = 0;
        gBgQosEcorePin = 0;
        schedState = {};
        tracker = {};
        frameRoleTracker = {};
        clusterPlacementStats = {};
        schedState.domainCount = 3u;
        for (auto &cd : schedState.coreDomain) cd = -1;
        for (unsigned cpu = 0; cpu < 8u; ++cpu) {
            const int8_t d = governor::sm8635CoreDomain(cpu);
            schedState.coreDomain[cpu] = d;
            schedState.domainMask[d] |= uint64_t(1) << cpu;
        }
        for (unsigned d = 0; d < 3u; ++d) {
            schedState.fcLock[d] = &fcLocks[d];
            std::memset(regs[d], 0, sizeof(regs[d]));
        }
        tracker.halfLife = 32000ULL;
        tracker.base = clockNow;
        const bool srbInit[3] = {false, false, false};
        tracker.configureSm8635(srbInit);
        schedState.inputBoostDurationAbs = uint64_t(governor::kSm8635InputBoostDurationMs) * 1000ULL;

        const uint32_t *const lvalTables[3] = {kDom0Lval, kDom1Lval, kDom2Lval};
        const unsigned lvalCounts[3] = {15u, 20u, 18u};
        const unsigned coresPerDom[3] = {3u, 4u, 1u};
        const bool domSrb[3] = {false, true, true};
        const bool domPerCore[3] = {true, true, false};

        auto refreshSrb = [&] {
            const bool srb1 = schedState.ep[1].ready() && schedState.ep[1].srb;
            const bool srb2 = schedState.ep[2].ready() && schedState.ep[2].srb;
            __atomic_store_n(&tracker.bgSrbCapKhz[0], governor::kSm8635BgSrbCapKhz[0], __ATOMIC_RELEASE);
            __atomic_store_n(&tracker.bgSrbCapKhz[1], srb1 ? governor::kSm8635BgSrbCapKhz[1] : 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&tracker.bgSrbCapKhz[2], (srb1 || srb2) ? governor::kSm8635BgSrbCapKhz[2] : 0u, __ATOMIC_RELEASE);
        };

        std::function<void()> probePending;
        auto resetSchedStateForEnable = [&](bool doProbe) {
            if (doProbe) probePending();
            std::memset(tracker.cores, 0, sizeof(tracker.cores));
            __atomic_store_n(&tracker.inputBoostUntilAbs, 0ull, __ATOMIC_RELEASE);
            __atomic_store_n(&tracker.compositorActiveUntilAbs, 0ull, __ATOMIC_RELEASE);
            tracker.resetDeadlineActive();
            tracker.base = clockNow;
            for (unsigned d = 0; d < 3u; ++d) {
                if (!__atomic_load_n(&schedState.domains[d].count, __ATOMIC_ACQUIRE) ||
                    !schedState.ep[d].ready() || !schedState.fcLock[d])
                    continue;
                FcGuard guard(schedState.fcLock[d]);
                __atomic_store_n(&schedState.curKhz[d], schedState.domains[d].levels[0].khz, __ATOMIC_RELEASE);
                __atomic_store_n(&schedState.sched[d].nextLevel, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&schedState.sched[d].lastUpdate, 0ull, __ATOMIC_RELEASE);
            }
        };

        probePending = [&] {
            // Caller MUST already hold gGovSwitchLockSim; probePendingEpssDomains never acquires it.
            CHECK(gGovSwitchLockSim->held && gGovSwitchLockSim->owner == std::this_thread::get_id());
            ++probeCalls;
            bool newlyReady = false;
            bool anyReady = false;
            for (unsigned d = 0; d < 3u; ++d) {
                if (__atomic_load_n(&schedState.domains[d].count, __ATOMIC_ACQUIRE) && schedState.ep[d].ready()) {
                    anyReady = true;
                    continue;
                }
                if (!hwEnabled[d]) continue;
                governor::Domain parsed{};
                for (unsigned i = 0; i < lvalCounts[d]; ++i) {
                    parsed.levels[i].key = i;
                    parsed.levels[i].value = lvalTables[d][i];
                    parsed.levels[i].khz = lvalTables[d][i] * 19200u;
                    parsed.levels[i].latencyUs = 30u;
                }
                parsed.canSet = true;
                parsed.count = 0;
                {
                    FcGuard guard(schedState.fcLock[d]);
                    schedState.domains[d] = parsed;
                    schedState.ep[d].regs = regs[d];
                    schedState.ep[d].perfStateOffset = 0x320u;
                    schedState.ep[d].slots = domPerCore[d] ? coresPerDom[d] : 1u;
                    schedState.ep[d].srb = domSrb[d];
                    schedState.maxKhz[d] = parsed.levels[lvalCounts[d] - 1u].khz;
                    __atomic_store_n(&schedState.curKhz[d], parsed.levels[0].khz, __ATOMIC_RELEASE);
                    __atomic_store_n(&schedState.sched[d].nextLevel, 0u, __ATOMIC_RELEASE);
                    __atomic_store_n(&schedState.sched[d].maxLevel, lvalCounts[d] - 1u, __ATOMIC_RELEASE);
                    __atomic_store_n(&schedState.sched[d].lastUpdate, 0ull, __ATOMIC_RELEASE);
                    __atomic_store_n(&schedState.domains[d].count, uint8_t(lvalCounts[d]), __ATOMIC_RELEASE);
                }
                anyReady = true;
                newlyReady = true;
            }
            if (newlyReady) {
                refreshSrb();
                __atomic_store_n(&schedState.fastSwitchReady, anyReady ? 1u : 0u, __ATOMIC_RELEASE);
                if (anyReady && __atomic_load_n(&gCpuGovernorBootPendingSim, __ATOMIC_ACQUIRE) != 0 &&
                    gGovSwitchLockSim != nullptr) {
                    if (__atomic_exchange_n(&gCpuGovernorBootPendingSim, 0, __ATOMIC_ACQ_REL) != 0 &&
                        __atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) &&
                        __atomic_load_n(&gCpuGovernor, __ATOMIC_RELAXED) == 0) {
                        resetSchedStateForEnable(false);
                        __atomic_store_n(&gCpuGovernor, 1, __ATOMIC_RELEASE);
                        __atomic_store_n(&gForceThermalSampleSim, 1u, __ATOMIC_RELEASE);
                        registerPerfcontrol();
                        ++registerCalls;
                    }
                }
            }
        };

        // governorThread acquires gGovSwitchLock once and calls probePendingEpssDomains.
        {
            SwLockGuard guard(&swLock);
            probePending();
        }
        CHECK(swLock.lockCount == 1u);
        CHECK(probeCalls == 1u);
        CHECK(registerCalls == 1u);
        CHECK(gCpuGovernor == 1);
        CHECK(gCpuGovernorBootPendingSim == 0);
        CHECK(gForceThermalSampleSim == 1u);
        CHECK(schedState.fastSwitchReady == 1u);

        // Verify real SchedulerCallbacks.inc handles dom0-only safely (no div-by-zero or unready deref).
        clockNow += 5000;
        governor::ThreadLoad heavy{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
        perfcontrol_thread_data heavyT{PERFCONTROL_CLASS_NONUI, &heavy};
        perfcontrol_thread_data idleT{PERFCONTROL_CLASS_IDLE, nullptr};
        gCpuDeadlineDvfs = 1;
        gEdgeFrameRole = 1;
        gEdgeThreePset = 1;
        installed.csw(CONTEXT_SWITCH, 0, clockNow, 0, &idleT, &heavyT, nullptr, nullptr);
        CHECK(regs[0][0x320u / 4u] == 14u); // dom0 actuated cleanly

        // CPUs 3..7 with dom1/dom2 unready must be safe no-ops on EPSS MMIO.
        governor::ThreadLoad pLoad{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
        governor::ThreadLoad xLoad{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
        perfcontrol_thread_data pT{PERFCONTROL_CLASS_NONUI, &pLoad};
        perfcontrol_thread_data xT{PERFCONTROL_CLASS_NONUI, &xLoad};
        installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &idleT, &pT, nullptr, nullptr);
        installed.csw(CONTEXT_SWITCH, 7, clockNow, 0, &idleT, &xT, nullptr, nullptr);
        installed.state_update(QUANTUM_EXPIRY, 4, clockNow, 0, &pT, nullptr);
        installed.state_update(QUANTUM_EXPIRY, 7, clockNow, 0, &xT, nullptr);
        currentCpuNumber = 3;
        perfcontrol_work_interval wi{};
        wi.create_flags = governor::kWiTypeCaRenderServer;
        wi.start = clockNow;
        wi.deadline = clockNow + 8333;
        installed.work_interval_notify(nullptr, &wi);
        currentCpuNumber = 7;
        installed.work_interval_notify(nullptr, &wi);
        currentCpuNumber = 0;
        boostInputNow();
        if (!allDomainsFirst) {
            CHECK(regs[1][0x320u / 4u] == 0u && regs[2][0x320u / 4u] == 0u);
            CHECK(tracker.bgSrbCapKhz[1] == 0u && tracker.bgSrbCapKhz[2] == 0u);

            // Now dom1 and dom2 come online on a later governorThread probe pass.
            hwEnabled[1] = true;
            hwEnabled[2] = true;
            {
                SwLockGuard guard(&swLock);
                probePending();
            }
            CHECK(swLock.lockCount == 2u);
            CHECK(probeCalls == 2u);
            CHECK(registerCalls == 1u); // must NOT re-register
            CHECK(tracker.bgSrbCapKhz[1] == governor::kSm8635BgSrbCapKhz[1]);
            CHECK(tracker.bgSrbCapKhz[2] == governor::kSm8635BgSrbCapKhz[2]);

            // Late-arriving dom1/dom2 must now actuate cleanly on csw.
            clockNow += 5000;
            pLoad.stamp = clockNow;
            xLoad.stamp = clockNow;
            installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &idleT, &pT, nullptr, nullptr);
            installed.csw(CONTEXT_SWITCH, 7, clockNow, 0, &idleT, &xT, nullptr, nullptr);
            CHECK(regs[1][0x320u / 4u] == 19u && regs[2][0x320u / 4u] == 17u);
        } else {
            CHECK(regs[1][0x320u / 4u] == 19u && regs[2][0x320u / 4u] == 17u);
            CHECK(tracker.bgSrbCapKhz[1] == governor::kSm8635BgSrbCapKhz[1]);
            CHECK(tracker.bgSrbCapKhz[2] == governor::kSm8635BgSrbCapKhz[2]);
        }

        // Verify sysctl toggle path (1 -> 0 -> 1) under the same non-recursive mutex.
        {
            SwLockGuard guard(&swLock);
            gCpuGovernor = 0;
            unregisterPerfcontrol();
        }
        {
            SwLockGuard guard(&swLock);
            resetSchedStateForEnable(true);
            gCpuGovernor = 1;
            registerPerfcontrol();
            ++registerCalls;
        }
        CHECK(gCpuGovernor == 1 && registerCalls == 2u);

        unregisterPerfcontrol();
        gCpuDeadlineDvfs = 0;
        gEdgeFrameRole = 0;
        gEdgeThreePset = 0;
        gBgQosEcorePin = 0;
    };

    runScenario(false); // single-domain-first (exact live winZ28-16k sequence)
    runScenario(true);  // all-domains-ready on initial probe
}

void testCommitResultAccountingParkAndGating()
{
    Sm8635EpssHarness hw;
    gParked = 0;
    gCpuGovernor = 1;
    gEdgeFrameRole = 1;
    gCpuDeadlineDvfs = 1;
    clockNow = 1000000;

    // 1. CommitResult separates Applied, Skipped, and Failed.
    auto &dom = schedState.domains[0];
    auto &ds = schedState.sched[0];
    ds.upRateLimitAbs = 500;
    ds.downRateLimitAbs = 5000;
    ds.maxLevel = dom.count - 1;
    ds.nextLevel = 2;
    ds.lastUpdate = clockNow;

    governor::CommitResult res = governor::CommitResult::Failed;
    // Same level with Demand -> Skipped (NOT Failed).
    CHECK(ds.commitEpss(schedState.ep[0], dom, 2, [] { return clockNow; },
                        governor::FastRequest::Demand, &res) < 0);
    CHECK(res == governor::CommitResult::Skipped);
    // RiseOnly with lower level -> Skipped.
    CHECK(ds.commitEpss(schedState.ep[0], dom, 1, [] { return clockNow; },
                        governor::FastRequest::RiseOnly, &res) < 0);
    CHECK(res == governor::CommitResult::Skipped);
    // Inside rate-limit window -> Skipped.
    clockNow += 100;
    CHECK(ds.commitEpss(schedState.ep[0], dom, 4, [] { return clockNow; },
                        governor::FastRequest::Demand, &res) < 0);
    CHECK(res == governor::CommitResult::Skipped);
    // Unready channel -> Failed.
    governor::EpssChannel badEp{};
    clockNow += 1000;
    CHECK(ds.commitEpss(badEp, dom, 4, [] { return clockNow; },
                        governor::FastRequest::Demand, &res) < 0);
    CHECK(res == governor::CommitResult::Failed);
    // Out-of-bounds level with maxLevel raised -> Failed.
    ds.maxLevel = 99;
    CHECK(ds.commitEpss(schedState.ep[0], dom, 99, [] { return clockNow; },
                        governor::FastRequest::Clamp, &res) < 0);
    CHECK(res == governor::CommitResult::Failed);
    ds.maxLevel = dom.count - 1;

    // 2. Clamp bypasses rate limit AND nextLevel==target equality to force all slots to OPP 0.
    hw.regs[0][(0x320u / 4u) + 0] = 5;
    hw.regs[0][(0x320u / 4u) + 1] = 7;
    hw.regs[0][(0x320u / 4u) + 2] = 9;
    ds.nextLevel = 0;
    ds.lastUpdate = clockNow; // inside downRateLimitAbs
    CHECK(ds.commitEpss(schedState.ep[0], dom, 0, [] { return clockNow; },
                        governor::FastRequest::Clamp, &res) == 0);
    CHECK(res == governor::CommitResult::Applied);
    CHECK(hw.perfSlot(0, 0) == 0);
    CHECK(hw.perfSlot(0, 1) == 0);
    CHECK(hw.perfSlot(0, 2) == 0);

    // 3. resolveLoopTarget covers enteringDark, sticky high currentLevel, drifted HW slot,
    //    sticky HW live frequency, idle parked no-op, and critical override.
    bool useClamp = false;
    CHECK(governor::resolveLoopTarget(false, true, 0, 3, 5, useClamp, true, false, false) == 0u && useClamp);
    CHECK(governor::resolveLoopTarget(false, true, 3, 3, 5, useClamp, false, false, false) == 0u && useClamp);
    CHECK(governor::resolveLoopTarget(false, true, 0, 3, 0, useClamp, false, true, false) == 0u && useClamp);
    CHECK(governor::resolveLoopTarget(false, true, 0, 3, 0, useClamp, false, false, true) == 0u && useClamp);
    CHECK(governor::resolveLoopTarget(false, true, 0, 3, 0, useClamp, false, false, false) == 0u && !useClamp);
    CHECK(governor::resolveLoopTarget(true, false, 0, 0, 8, useClamp, false, false, false) == 0u && useClamp);
    CHECK(governor::resolveLoopTarget(false, false, 2, 10, 6, useClamp, false, false, false) == 6u && !useClamp);
    CHECK(governor::resolveLoopTarget(false, false, 9, 5, 6, useClamp, false, false, false) == 5u && useClamp);

    // 4. workIntervalNotify while gParked=1 records telemetry but must NOT grant lease or raise freq.
    gParked = 1;
    currentCpuNumber = 4; // dom1
    schedState.sched[1].nextLevel = 0;
    schedState.sched[1].maxLevel = 3;
    schedState.sched[1].lastUpdate = 0;
    hw.regs[1][0x320u / 4u] = 0;
    const uint64_t beforeNotify = tracker.deadline[1].notifyCount;
    const uint64_t beforeGrants = frameRoleTracker.leaseGrants;
    struct perfcontrol_work_interval wi{};
    wi.create_flags = governor::kWiTypeCaRenderServer;
    wi.start = clockNow;
    wi.deadline = clockNow + 8000;
    wi.finish = 0;
    workIntervalNotify(nullptr, &wi);
    CHECK(tracker.deadline[1].notifyCount == beforeNotify + 1);
    CHECK(frameRoleTracker.leaseGrants == beforeGrants);
    CHECK(schedState.sched[1].nextLevel == 0);
    CHECK(hw.perfSlot(1, 0) == 0);
    CHECK(schedState.commitFail[1] == 0);

    // 5. boostInputNow when unready channel fails increments commitFail; benign skip does not.
    gParked = 0;
    gEdgeFrameRole = 0;
    gCpuDeadlineDvfs = 0;
    schedState.sched[0].nextLevel = 0;
    schedState.sched[0].lastUpdate = 0;
    boostInputNow();
    CHECK(schedState.commitFail[0] == 0);
    CHECK(hw.perfSlot(0, 0) > 0);
    frameRoleTracker.resetLeases();
}

static void testFiEstDoesNotDecayOnPreemption()
{
    constexpr uint64_t kUs = 192ULL;
    governor::Tracker tr;
    tr.halfLife = 32000ULL * kUs;
    tr.base = 0;

    governor::ThreadLoad heavy{};
    heavy.stamp = 1000ULL * kUs;
    heavy.util = (governor::kUtilOne * 40u) / 100u;
    heavy.fiUtil = (governor::kUtilOne * 40u) / 100u;
    heavy.fiEst = (governor::kUtilOne * 90u) / 100u;

    // Short preemption switch-off must NOT decay fiEst.
    tr.contextSwitch(3, 1500ULL * kUs, &heavy, nullptr, kPerfOpps[15], kPerfOpps[15]);
    CHECK(heavy.fiEst == (governor::kUtilOne * 90u) / 100u);

    // Preempted switch-on within scheduling latency (or <= halfLife/16) must NOT decay fiEst.
    tr.contextSwitch(3, 2000ULL * kUs, nullptr, &heavy, kPerfOpps[15], kPerfOpps[15], true, 1000ULL * kUs);
    CHECK(heavy.fiEst == (governor::kUtilOne * 90u) / 100u);

    // Default onWait=0 also preserves fiEst across brief waits (<= halfLife/16 = 2 ms).
    tr.contextSwitch(3, 2500ULL * kUs, &heavy, nullptr, kPerfOpps[15], kPerfOpps[15]);
    tr.contextSwitch(3, 3500ULL * kUs, nullptr, &heavy, kPerfOpps[15], kPerfOpps[15]);
    CHECK(heavy.fiEst == (governor::kUtilOne * 90u) / 100u);

    // Actual sleep (> onWait / > halfLife/16) decays fiEst once toward fiUtil.
    const uint32_t beforeSleep = heavy.fiEst;
    tr.contextSwitch(3, 10000ULL * kUs, nullptr, &heavy, kPerfOpps[15], kPerfOpps[15], true, 1000ULL * kUs);
    CHECK(heavy.fiEst < beforeSleep);
    CHECK(heavy.fiEst > heavy.fiUtil);
}

static void testCswOnWaitPreemptionVsSleep()
{
    Sm8635EpssHarness hw;
    clockNow = 200000;
    perfcontrol_thread_data idleT{PERFCONTROL_CLASS_IDLE, nullptr};

    // Thread with high fiEst=90% and lower current fiUtil=40%.
    // tracker.halfLife is 32000 us, so halfLife >> 4 = 2000 us.
    governor::ThreadLoad worker{};
    worker.stamp = clockNow;
    worker.util = (governor::kUtilOne * 40u) / 100u;
    worker.fiUtil = (governor::kUtilOne * 40u) / 100u;
    worker.fiEst = (governor::kUtilOne * 90u) / 100u;
    perfcontrol_thread_data workerT{PERFCONTROL_CLASS_UI, &worker, 0};

    // 1. Preempted off CPU 3 for 5000 us (> halfLife/16 = 2000 us), while runnable the entire time
    //    (scheduling_latency_at_same_basepri == 5000): contextSwitch MUST forward onWait so fiEst does NOT decay!
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &workerT, &idleT, nullptr, nullptr);
    const uint32_t estBeforePreempt = worker.fiEst;
    clockNow += 5000;
    workerT.scheduling_latency_at_same_basepri = 5000;
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &idleT, &workerT, nullptr, nullptr);
    CHECK(worker.fiEst == estBeforePreempt);

    // 2. Also preserve fiEst when scheduling_latency_at_same_basepri exceeds wait time.
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &workerT, &idleT, nullptr, nullptr);
    clockNow += 4000;
    workerT.scheduling_latency_at_same_basepri = 4500;
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &idleT, &workerT, nullptr, nullptr);
    CHECK(worker.fiEst == estBeforePreempt);

    // 3. Actual sleep of 1500 us (< halfLife/16 = 2000 us, but > scheduling_latency_at_same_basepri = 100 us):
    //    with exact onWait forwarded, fiEst DOES decay once toward fiUtil!
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &workerT, &idleT, nullptr, nullptr);
    const uint32_t estBeforeShortSleep = worker.fiEst;
    clockNow += 1500;
    workerT.scheduling_latency_at_same_basepri = 100;
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &idleT, &workerT, nullptr, nullptr);
    CHECK(worker.fiEst < estBeforeShortSleep);
    CHECK(worker.fiEst > worker.fiUtil);

    // 4. Actual long sleep (6000 us > scheduling_latency_at_same_basepri = 5000 us): decays fiEst again.
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &workerT, &idleT, nullptr, nullptr);
    const uint32_t estBeforeLongSleep = worker.fiEst;
    clockNow += 6000;
    workerT.scheduling_latency_at_same_basepri = 5000;
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &idleT, &workerT, nullptr, nullptr);
    CHECK(worker.fiEst < estBeforeLongSleep);

    // 5. Null oncore (switch to idle with nullptr) must remain safe.
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &workerT, nullptr, nullptr, nullptr);
}

static void testSm8635BootWarmupSeparatedFromCompositorFloor()
{
    governor::Tracker tr;
    const bool srbFlags[3] = {true, true, true};
    tr.configureSm8635(srbFlags);
    const uint64_t t0 = 1000000ull;
    const uint64_t dur = 200000ull;
    tr.noteBootWarmup(t0, dur);
    // Boot warmup uses interactiveFloorKhz, NOT compositorFloorKhz (inputBoostTarget).
    for (unsigned d = 0; d < 3u; ++d) {
        CHECK(tr.compositorFloorKhz(d, t0 + 1000ull) == 0u);
        CHECK(tr.bootWarmupFloorKhz(d, t0 + 1000ull) == governor::kSm8635InteractiveFloorKhz[d]);
        CHECK(tr.bootWarmupFloorKhz(d, t0 + dur) == 0u);
    }
    const uint32_t bgCap = 1000000u;
    tr.bgSrbCapKhz[1] = bgCap;
    const uint32_t warmupDemand = tr.domainDemandKhz(0x78ull, t0 + 1000ull, 0u, 3014400u, 3014400u, 1u);
    CHECK(warmupDemand == governor::kSm8635InteractiveFloorKhz[1]);
    // Display-swap compositorFloorKhz is permanently disabled (0) so swaps never pin clusters or bypass bgSrbCapKhz.
    tr.noteCompositorActive(t0, dur);
    CHECK(tr.compositorFloorKhz(1u, t0 + 1000ull) == 0u);
    const uint32_t afterWarmupDemand = tr.domainDemandKhz(0x78ull, t0 + dur + 1000ull, 0u, 3014400u, 3014400u, 1u);
    CHECK(afterWarmupDemand == 0u);
}

static void testSm8635SplschedOnlyTouchesCpuEpss()
{
    // Regression (Z75-A): csw / QUANTUM_EXPIRY high-OPP jumps on P-A720 / Prime-X4
    // must commit ONLY the target CPU domain's EPSS perf_state (zero L3 MMIO / zero fast-burst locks).
    Sm8635EpssHarness hw(false);
    clockNow = 200000;
    perfcontrol_thread_data idleT{PERFCONTROL_CLASS_IDLE, nullptr};

    // Prime-X4 (dom2, cpu 7) jumping to 100% OPP at csw commits dom2 EPSS only.
    governor::ThreadLoad heavyX{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
    perfcontrol_thread_data heavyXT{PERFCONTROL_CLASS_NONUI, &heavyX};
    installed.csw(CONTEXT_SWITCH, 7, clockNow, 0, &idleT, &heavyXT, nullptr, nullptr);
    CHECK(hw.perfSlot(2, 0) == 17u);
    CHECK(schedState.curKhz[2] == schedState.maxKhz[2]);

    // P-A720 (dom1, cpu 4) jumping to 100% OPP at csw commits dom1 EPSS only.
    clockNow += 10000;
    governor::ThreadLoad heavyP{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
    perfcontrol_thread_data heavyPT{PERFCONTROL_CLASS_NONUI, &heavyP};
    installed.csw(CONTEXT_SWITCH, 4, clockNow, 0, &idleT, &heavyPT, nullptr, nullptr);
    CHECK(hw.perfSlot(1, 0) == 19u);
    CHECK(schedState.curKhz[1] == schedState.maxKhz[1]);

    // QUANTUM_EXPIRY rising to top OPP on Prime-X4 commits cleanly at splsched.
    clockNow += 50000;
    schedState.sched[2].nextLevel = 0;
    schedState.curKhz[2] = schedState.domains[2].levels[0].khz;
    installed.state_update(QUANTUM_EXPIRY, 7, clockNow, 0, &heavyXT, nullptr);
    CHECK(hw.perfSlot(2, 0) == 17u);
    CHECK(schedState.curKhz[2] == schedState.maxKhz[2]);
}

static void testIdleDropActiveCoreRaceGuardAndImmediateWakeRamp()
{
    Sm8635EpssHarness hw(true);
    schedState.sched[1].downHoldAbs = governor::kMinDownHoldUs;
    schedState.sched[1].lowSinceAbs = 0;

    clockNow = 9000000;
    governor::ThreadLoad heavy3{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
    governor::ThreadLoad heavy4{clockNow, governor::kUtilOne, governor::kUtilOne, 0, 0};
    perfcontrol_thread_data heavy3T{PERFCONTROL_CLASS_UI, &heavy3};
    perfcontrol_thread_data heavy4T{PERFCONTROL_CLASS_UI, &heavy4};
    perfcontrol_thread_data idleT{PERFCONTROL_CLASS_IDLE, nullptr};

    // Bring dom1 (CPUs 3..6) up to peak OPP on CPU 3.
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &idleT, &heavy3T, nullptr, nullptr);
    const unsigned peakSlot = hw.perfSlot(1, 0);
    CHECK(peakSlot >= 13u);
    CHECK(schedState.sched[1].idleDropped == 0u);

    // 1. Multi-core IdleDrop race guard:
    //    CPU 3 goes idle -> observes domainActiveCount()==0 outside fcLock[1], then right as
    //    CPU 3 acquires fcLock[1], CPU 4 wakes heavy4T (target == curTarget -> early return
    //    without acquiring fcLock[1]). Under fcLock[1], CPU 3 must re-check domainActiveCount()
    //    and abort the stale IdleDrop so dom1 stays at peakSlot while CPU 4 runs.
    clockNow += 600;
    heavy4.stamp = clockNow;
    struct RaceCtx {
        perfcontrol_thread_data *idle;
        perfcontrol_thread_data *heavy;
    } raceCtx{&idleT, &heavy4T};
    hw.locks[1].onLock = [](void *p) {
        auto *ctx = static_cast<RaceCtx *>(p);
        installed.csw(CONTEXT_SWITCH, 4, clockNow, 0, ctx->idle, ctx->heavy, nullptr, nullptr);
    };
    hw.locks[1].onLockCtx = &raceCtx;
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &heavy3T, &idleT, nullptr, nullptr);
    CHECK(hw.locks[1].onLock == nullptr);
    CHECK(tracker.domainActiveCount(schedState.domainMask[1]) == 1u);
    CHECK(hw.perfSlot(1, 0) == peakSlot);
    CHECK(schedState.sched[1].nextLevel == peakSlot);
    CHECK(schedState.sched[1].idleDropped == 0u);

    // Now retire CPU 4 too -> truly idle -> IdleDrop drops dom1 to OPP0 and sets idleDropped=1.
    clockNow += 600;
    installed.csw(CONTEXT_SWITCH, 4, clockNow, 0, &heavy4T, &idleT, nullptr, nullptr);
    CHECK(tracker.domainActiveCount(schedState.domainMask[1]) == 0u);
    CHECK(hw.perfSlot(1, 0) == 0u);
    CHECK(schedState.sched[1].nextLevel == 0u);
    CHECK(schedState.sched[1].idleDropped == 1u);

    // 2. <500 us wake-after-IdleDrop immediate ramp (csw wake):
    //    Only 100 us (< 500 us upRateLimitAbs) after IdleDrop, CPU 3 wakes heavy3T ->
    //    must bypass upRateLimitAbs, ramp immediately back to peakSlot, and clear idleDropped.
    clockNow += 100;
    heavy3.stamp = clockNow;
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &idleT, &heavy3T, nullptr, nullptr);
    CHECK(hw.perfSlot(1, 0) == peakSlot);
    CHECK(schedState.sched[1].nextLevel == peakSlot);
    CHECK(schedState.sched[1].idleDropped == 0u);

    // 3. IdleDrop itself must NOT chatter faster than upRateLimitAbs (500 us) after waking.
    clockNow += 100;
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &heavy3T, &idleT, nullptr, nullptr);
    CHECK(hw.perfSlot(1, 0) == peakSlot);
    CHECK(schedState.sched[1].idleDropped == 0u);

    // Once >= 500 us has elapsed since wake, IdleDrop commits to OPP0 and sets idleDropped=1.
    clockNow += 500;
    installed.csw(CONTEXT_SWITCH, 3, clockNow, 0, &idleT, &idleT, nullptr, nullptr);
    CHECK(hw.perfSlot(1, 0) == 0u);
    CHECK(schedState.sched[1].idleDropped == 1u);

    // 4. <500 us boostInputNow() after IdleDrop must also bypass upRateLimitAbs and clear idleDropped.
    clockNow += 50;
    boostInputNow();
    CHECK(hw.perfSlot(1, 0) == 13u);
    CHECK(schedState.sched[1].nextLevel == 13u);
    CHECK(schedState.sched[1].idleDropped == 0u);
}

}  // namespace sm8635_callbacks
}  // namespace

int main()
{
    // Part 1: erhai Governor host unit tests
    testMultiThreadContinuityAndSubordinateInteractiveFloor();
    testLowPowerCap();
    testUninterruptedQuantumRise();
    testDelayedSecondDomainWrite();
    testIdleReleaseAndPeriodicDaemonWakeDropsToMinOpp();

    // Part 2: SM8635 3-domain EPSS + SchedulerCallbacks + SRB=1 tests
    sm8635_callbacks::testSm8635ThreeDomainEpssAndFallbackSwitch();
    sm8635_callbacks::testSm8635InputBoostAndThermalCeiling();
    sm8635_callbacks::testSm8635SrbBackgroundCapAndInteractiveFloor();
    sm8635_callbacks::testSm8635UnregisterDrainAndRestart(false, false);
    sm8635_callbacks::testSm8635UnregisterDrainAndRestart(true, false);
    sm8635_callbacks::testSm8635UnregisterDrainAndRestart(true, true);
    sm8635_callbacks::testSm8635DiagnosticsAndDeferredSecondaryDomains();
    sm8635_callbacks::testSm8635DebounceDownHoldAndCompositorFloor();
    sm8635_callbacks::testSm8635BusyFloorAndLaunchBoost();
    sm8635_callbacks::testSm8635DeadlineDvfsFormulaAndGating();
    sm8635_callbacks::testSm8635EdgeFrameRole();
    sm8635_callbacks::testSm8635EdgeThreePsetAndBgQosPin();
    sm8635_callbacks::testSm8635PartialDomainAndBootGovActivationLock();
    sm8635_callbacks::testCommitResultAccountingParkAndGating();
    sm8635_callbacks::testFiEstDoesNotDecayOnPreemption();
    sm8635_callbacks::testCswOnWaitPreemptionVsSleep();
    sm8635_callbacks::testSm8635BootWarmupSeparatedFromCompositorFloor();
    sm8635_callbacks::testSm8635SplschedOnlyTouchesCpuEpss();
    sm8635_callbacks::testIdleDropActiveCoreRaceGuardAndImmediateWakeRamp();

    std::puts("sched_governor_host: ALL PASSED");
    return 0;
}
