// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../Governor.h"
#include "../../../common/power/MuyuTimerRegistry.h"
#include <cassert>
#include <cstdio>
#include <cstring>

using namespace muyu_thermal;

static ThermalSample sample(int32_t camera, bool valid = true) {
    auto word = [](int32_t t) { return kTsensValidBit | uint32_t(t); };
    return sampleSm8635Tsens(
        true, [&](uint32_t) { return word(420); },
        true, [&](uint32_t off) {
            switch ((off - kTsensStatusBase) / 4) {
                case 12: return word(500);
                case 13: return word(510);
                case 14: return word(520);
                case 15: return valid ? word(camera) : uint32_t(camera);
                default: return word(440);
            }
        },
        true, [&](uint32_t off) { return word(off == kTsensStatusBase ? 610 : 560); });
}

static void profiles() {
    Power p{};
    const CpuEpssTargets full{{100,100,100}}, zero{}, emergency{{1,1,1}};
    auto check = [&](Profile mode, uint32_t e, uint32_t big, uint32_t prime) {
        const CpuEpssTargets expected{{e,big,prime}};
        assert(limitTargets(full, mode) == expected);
        assert(limitTargets(zero, mode) == zero);
        assert(limitTargets(emergency, mode) == emergency);
    };
    assert(profile(p, false, false) == Profile::Unknown);
    p.valid = true;
    p.percent = 70;
    check(profile(p, false, false), 100,85,80);
    p.ac = true;
    check(profile(p, false, false), 100,85,80);
    p.high = true;
    check(profile(p, false, false), 100,100,100);
    p.low = true;
    check(profile(p, false, false), 48,48,40);
    check(profile(p, true, false), 25,20,15);
    p.ac = p.low = false;
    p.percent = 15;
    assert(profile(p, false, false) == Profile::Low);
    p.percent = 18;
    assert(profile(p, false, true) == Profile::Low);
    // With explicit p.high=true (muyu-thermal-performance=1 / HighPowerMode=1),
    // battery above low-battery hysteresis unlocks full Performance (100/100/100).
    assert(profile(p, false, false) == Profile::Performance);
    check(profile(p, false, false), 100,100,100);
    p.percent = 19;
    assert(profile(p, false, true) == Profile::Performance);
    p.high = false;
    p.percent = 18;
    assert(profile(p, false, false) == Profile::Battery);
    p.percent = 19;
    assert(profile(p, false, true) == Profile::Battery);
    p.high = true;
    p.percent = 0;
    assert(profile(p, false, false) == Profile::Low);
    p.ac = true;
    assert(profile(p, false, true) == Profile::Performance);
    const SmartCpuGovInput boost{80, 70, 72, 15, true, true, true, {}};
    const auto target = computeSmartDomainCpuPcts(boost, full);
    const auto parked = limitTargets(target, Profile::Park);
    assert(parked.pct[1] == 20 && parked.pct[2] == 15);
    assert(limitTargets(target, Profile::AC) == target);
}

static void protection() {
    const auto hot = sample(1070);
    assert(hot.validCount == 35 && hot.videoDeci == 500 && hot.ddrDeci == 510);
    assert(hot.cameraDeci == 1070 && hot.aossDeci == 610 && hot.modemDeci == 560);
    assert(hot.criticalMask == (1ull << 29) && !sample(1069).criticalMask);
    const auto suspect = sample(1090, false);
    assert(suspect.socMaxDeci == 1090 && !suspect.criticalMask);
    // Compile-time invariants for eliminating the 500 ms TSENS GPU blind window.
    static_assert(Protection::kPerfGpuFastEnter <= 750);
    static_assert(Protection::kBalGpuFastEnter <= 750);
    static_assert(Protection::kPerfGpuFastExit < Protection::kPerfGpuFastEnter);
    static_assert(Protection::kPerfGpuFastEnter < Protection::kPerfGpuUrgentEnter);
    static_assert(Protection::kGpuWatchPollMs >= 25u && Protection::kGpuWatchPollMs <= 50u);
    static_assert(Protection::kUrgentPollMs == 15u);

    Protection p{};
    auto cool = sample(550);
    assert(p.intervalMs(false) == 500 && p.intervalMs(true) == 1000);
    // Balanced warm-GPU watch (72.0 C enter / 66.0 C exit -> 30 ms) and urgent (82.0 C / 78.0 C -> 15 ms).
    cool.gpuMaxDeci = 719;
    p.update(0, cool, 0, 0);
    assert(!p.fast && !p.gpuWatch && p.intervalMs(false) == 500u && p.intervalMs(true) == 1000u);
    cool.gpuMaxDeci = 720;
    p.update(500, cool, 0, 0);
    assert(!p.fast && p.gpuWatch && p.intervalMs(false) == Protection::kGpuWatchPollMs &&
           p.intervalMs(true) == Protection::kGpuWatchPollMs);
    cool.gpuMaxDeci = 780;
    p.update(530, cool, 0, 0);
    assert(!p.fast && p.gpuWatch && p.intervalMs(false) == Protection::kGpuWatchPollMs);
    cool.gpuMaxDeci = 819;
    p.update(560, cool, 0, 0);
    assert(!p.fast && p.gpuWatch && p.intervalMs(false) == Protection::kGpuWatchPollMs);
    cool.gpuMaxDeci = 820;
    p.update(590, cool, 0, 0);
    assert(p.fast && p.gpuWatch && p.intervalMs(true) == 15u);
    cool.gpuMaxDeci = 780;
    p.update(605, cool, 0, 0);
    assert(p.fast && p.intervalMs(false) == 15u);
    cool.gpuMaxDeci = 779;
    p.update(620, cool, 0, 0);
    assert(!p.fast && p.gpuWatch && p.intervalMs(false) == Protection::kGpuWatchPollMs);
    cool.gpuMaxDeci = 660;
    p.update(650, cool, 0, 0);
    assert(!p.fast && p.gpuWatch && p.intervalMs(false) == Protection::kGpuWatchPollMs);
    cool.gpuMaxDeci = 659;
    p.update(680, cool, 0, 0);
    assert(!p.fast && !p.gpuWatch && p.intervalMs(false) == 500u && p.intervalMs(true) == 1000u);
    p.update(695, cool, 0, 1);
    assert(!p.fast && !p.gpuWatch && p.bandFast && p.intervalMs(false) == 100u && p.intervalMs(true) == 100u);
    p.update(710, cool, 1, 0);
    assert(p.fast && !p.bandFast && p.intervalMs(false) == 15u && p.intervalMs(true) == 15u);
    p.update(725, cool, 0, 0);
    assert(!p.fast && !p.gpuWatch && !p.bandFast && p.intervalMs(false) == 500u && p.intervalMs(true) == 1000u);
    p.update(740, sample(1000), 0, 0);
    assert(p.fast);
    ThermalGuardState guard{};
    const auto decision = guard.update(hot, 80);
    assert(decision.gpuCapLevel == 1 && decision.cpuPct == 1);
    for (unsigned i = 0; i < 1000; i += 10) assert(!p.update(600+i, hot, 3, 3));
    assert(p.update(1600, hot, 3, 3));
    assert(!p.update(1610, hot, 3, 3) && p.sustained);
    assert(!p.update(1620, suspect, 3, 3) && !p.sustained && p.missingHot);
    assert(!p.update(1630, cool, 0, 0) && !p.missingHot);
    auto other = hot;
    other.criticalMask = 1ull << 34;
    for (unsigned i = 0; i < 200; ++i) assert(!p.update(1700+i*15, i%2 ? other : hot, 3, 3));
    for (unsigned i = 0; i < 65; ++i) assert(!p.update(5000+i*15, hot, 3, 3));
    assert(p.update(6100, hot, 3, 3)); // a 140 ms scheduling stall retains coverage
    assert(!p.update(6400, hot, 3, 3)); // lost coverage over a sleep or long stall
    assert(!p.update(6415, cool, 0, 0));

    // Single 15 ms critical TSENS spike and rapid hot/cool oscillation MUST NOT trigger shutdown.
    Protection sp{};
    assert(!sp.update(1000, hot, 3, 3, true));
    assert(!sp.update(1015, cool, 0, 0, true));
    assert(!sp.sustained && !sp.missingHot);
    for (unsigned i = 0; i < 80; ++i) {
        const uint64_t t = 2000ull + uint64_t(i) * 30ull;
        assert(!sp.update(t, hot, 3, 3, true));
        assert(!sp.update(t + 15ull, cool, 0, 0, true));
    }
    assert(!sp.sustained);

    // Fewer than kCriticalMinSamples (5) consecutive samples cannot trigger shutdown even with max gaps.
    Protection minSamp{};
    assert(!minSamp.update(10000, hot, 3, 3, true)); // streak=1, dt=0
    assert(!minSamp.update(10250, hot, 3, 3, true)); // streak=2, dt=250
    assert(!minSamp.update(10500, hot, 3, 3, true)); // streak=3, dt=500
    assert(!minSamp.update(10750, hot, 3, 3, true)); // streak=4, dt=750
    assert(minSamp.update(11000, hot, 3, 3, true));  // streak=5, dt=1000 -> qualifies!
    assert(minSamp.sustained);

    // Performance mode GPU fast-poll thresholds:
    // - Warm-GPU watch: 72.0 C enter / 66.0 C exit -> 30 ms (eliminates 500 ms blind window!)
    // - Urgent watch:   86.0 C enter / 82.0 C exit -> 15 ms (6 C before Perf Warm 92 C)
    // Cooling below 82.0 C steps down to 30 ms watch (NEVER straight back to 500 ms!).
    Protection perfFast{};
    auto perfCool = sample(550);
    perfCool.gpuMaxDeci = 719;
    perfFast.update(0, perfCool, 0, 0, true);
    assert(!perfFast.fast && !perfFast.gpuWatch && perfFast.intervalMs(false) == 500u);
    perfCool.gpuMaxDeci = 720;
    perfFast.update(500, perfCool, 0, 0, true);
    assert(!perfFast.fast && perfFast.gpuWatch && perfFast.intervalMs(false) == Protection::kGpuWatchPollMs);
    perfCool.gpuMaxDeci = 790;
    perfFast.update(530, perfCool, 0, 0, true);
    assert(!perfFast.fast && perfFast.gpuWatch && perfFast.intervalMs(false) == Protection::kGpuWatchPollMs);
    perfCool.gpuMaxDeci = 859;
    perfFast.update(560, perfCool, 0, 0, true);
    assert(!perfFast.fast && perfFast.gpuWatch && perfFast.intervalMs(false) == Protection::kGpuWatchPollMs);
    perfCool.gpuMaxDeci = 860;
    perfFast.update(590, perfCool, 0, 0, true);
    assert(perfFast.fast && perfFast.gpuWatch && perfFast.intervalMs(false) == 15u);
    perfCool.gpuMaxDeci = 820;
    perfFast.update(605, perfCool, 0, 0, true);
    assert(perfFast.fast && perfFast.intervalMs(false) == 15u);
    perfCool.gpuMaxDeci = 819;
    perfFast.update(620, perfCool, 0, 0, true);
    assert(!perfFast.fast && perfFast.gpuWatch && perfFast.intervalMs(false) == Protection::kGpuWatchPollMs);
    perfCool.gpuMaxDeci = 660;
    perfFast.update(650, perfCool, 0, 0, true);
    assert(!perfFast.fast && perfFast.gpuWatch && perfFast.intervalMs(false) == Protection::kGpuWatchPollMs);
    perfCool.gpuMaxDeci = 659;
    perfFast.update(680, perfCool, 0, 0, true);
    assert(!perfFast.fast && !perfFast.gpuWatch && perfFast.intervalMs(false) == 500u);

    // Sharp dT/dt GPU jump (+8.0 C in one sample) immediately enters 30 ms watch (>= 65.0 C)
    // or 15 ms urgent (>= 84.0 C), and resets cleanly across a > 2500 ms sleep gap.
    Protection burstProt{};
    auto bSample = sample(550);
    bSample.gpuMaxDeci = 580;
    burstProt.update(1000, bSample, 0, 0, true);
    assert(!burstProt.fast && !burstProt.gpuWatch);
    bSample.gpuMaxDeci = 660; // +8.0 C jump landing >= 65.0 C -> immediate 30 ms watch
    burstProt.update(1500, bSample, 0, 0, true);
    assert(!burstProt.fast && burstProt.gpuWatch && burstProt.intervalMs(false) == Protection::kGpuWatchPollMs);
    bSample.gpuMaxDeci = 840; // +18.0 C jump landing >= 84.0 C -> immediate 15 ms urgent
    burstProt.update(1530, bSample, 0, 0, true);
    assert(burstProt.fast && burstProt.intervalMs(false) == 15u);

    Protection sleepGapProt{};
    bSample.gpuMaxDeci = 500;
    sleepGapProt.update(1000, bSample, 0, 0, true);
    bSample.gpuMaxDeci = 670; // +17.0 C after 5000 ms suspend gap -> stale delta ignored, stays 500 ms
    sleepGapProt.update(6000, bSample, 0, 0, true);
    assert(!sleepGapProt.fast && !sleepGapProt.gpuWatch && sleepGapProt.intervalMs(false) == 500u);
}

static void accounting() {
    assert(adjustedBusy(100, 40, 100, 10) == 50);
    assert(adjustedBusy(100, 75, 100, 1) == 24); // own work must not trigger the 25% governor threshold
    assert(adjustedBusy(100, 95, 100, 6) == 0);
    assert(adjustedBusy(100, 105, 100, 1) == 0);
    assert(adjustedBusy(0, 0, 0, 0) == 0);
    assert(adjustedBusy(1920, 960, 2400, 240) == 40);
    assert(adjustedBusy(1920, 960, 2400, 2401) == 0);
    ClampMonitor m{};
    m.observe(0, 2000, 1500, true);
    m.observe(99, 2000, 1500, true);
    assert(!m.episodes);
    m.observe(100, 2000, 1500, true);
    m.observe(200, 2000, 1500, true);
    m.observe(300, 2000, 1650, true);
    assert(m.episodes == 1 && m.clamped);
    m.observe(400, 2000, 1700, true);
    assert(!m.clamped);
    m.observe(500, 2000, 1200, true);
    m.observe(600, 1800, 1200, true);
    m.observe(700, 1800, 1200, false);
    m.observe(800, 1800, 1200, true);
    m.observe(3000, 1800, 1200, true);
    assert(m.episodes == 1);
    m.observe(3100, 1800, 1200, true);
    assert(m.episodes == 2);
    assert(m.lowLiveSamples == 10);
}

static void warmupDarkPolicy() {
    Power p{};
    p.valid = true;
    p.percent = 70;
    const CpuEpssTargets uncapped{{100, 100, 100}};

    // (a) Early boot (< 35s) with implicit display-dark and gBlanked=0 must not park,
    //     must stay in bootWarmup, must not drop CPU to 15/15/15, and must not force BusTier::Idle.
    {
        const bool dark = effectiveDark(true, false, 10000ull);
        const bool warmup = isBootWarmup(dark, 10000ull);
        assert(!dark && warmup);
        assert(profile(p, dark, false) == Profile::Battery);
        const SmartCpuGovInput gov{70, 48, 55, 15, warmup, false, warmup, {}};
        const auto target = limitTargets(computeSmartDomainCpuPcts(gov, uncapped), profile(p, dark, false));
        assert(target.pct[0] == 65 && target.pct[1] == 70 && target.pct[2] == 55);
        bool high = false, mid = false;
        evalBusDemand(warmup, warmup, false, warmup, {}, high, mid);
        BusDcvsState bus{};
        bus.update(10000ull, high, mid);
        assert(high && bus.tier == BusTier::High);
        // Boundary: 34999ms is still within warmup.
        assert(!effectiveDark(true, false, kBootWarmupMs - 1ull));
        assert(isBootWarmup(effectiveDark(true, false, kBootWarmupMs - 1ull), kBootWarmupMs - 1ull));
    }

    // (b) Early boot (< 35s) with explicit manual blank (gBlanked=1) parks immediately.
    {
        const bool dark = effectiveDark(false, true, 10000ull);
        const bool warmup = isBootWarmup(dark, 10000ull);
        assert(dark && !warmup);
        assert(profile(p, dark, false) == Profile::Park);
        assert(effectiveDark(true, true, 0ull));
        const SmartCpuGovInput gov{70, 48, 55, 15, false, false, false, {}};
        const auto target = limitTargets(computeSmartDomainCpuPcts(gov, uncapped), profile(p, dark, false));
        assert(target.pct[0] == 15 && target.pct[1] == 15 && target.pct[2] == 15);
    }

    // (c) After warmup (>= 35s), display-dark parks normally and clears warmup.
    {
        const bool dark = effectiveDark(true, false, kBootWarmupMs);
        const bool warmup = isBootWarmup(dark, kBootWarmupMs);
        assert(dark && !warmup);
        assert(profile(p, dark, false) == Profile::Park);
        assert(!effectiveDark(false, false, kBootWarmupMs));
        BusDcvsState bus{};
        if (dark) bus.tier = BusTier::Idle;
        assert(bus.tier == BusTier::Idle);
    }

    // (d) Thermal critical / missingHot / thermal cap protection is unaffected by warmup or dark state.
    {
        const bool dark = effectiveDark(true, false, 10000ull);
        const bool warmup = isBootWarmup(dark, 10000ull);
        assert(!dark && warmup);
        ThermalGuardState guard{};
        SmoothThermalState smooth{};
        Protection prot{};

        const auto hot = sample(1070);
        const auto emergDec = guard.update(hot, 70);
        const auto emergCaps = smooth.update(hot, emergDec);
        prot.update(10000ull, hot, emergDec.stage, smooth.band);
        assert(prot.intervalMs(dark) == 15u && prot.intervalMs(true) == 15u);
        const SmartCpuGovInput gov{70, 48, 55, 15, warmup, false, warmup, {}};
        const CpuEpssTargets emergency{{1, 1, 1}};
        assert(limitTargets(computeSmartDomainCpuPcts(gov, emergCaps), profile(p, dark, false)) == emergency);

        // Disappearing critical channel (missingHot) retains emergency {1,1,1} cap and 15ms polling.
        const auto suspect = sample(1090, false);
        prot.update(10015ull, suspect, emergDec.stage, smooth.band);
        assert(prot.missingHot && prot.intervalMs(dark) == 15u);
        const CpuEpssTargets missingCaps = prot.missingHot ? emergency : emergCaps;
        assert(limitTargets(computeSmartDomainCpuPcts(gov, missingCaps), profile(p, dark, false)) == emergency);

        // Warm/Band 2 thermal cap still clamps CPU targets during boot warmup.
        const auto warmCaps = CpuEpssTargets{{58, 48, 40}};
        const auto warmTarget = limitTargets(computeSmartDomainCpuPcts(gov, warmCaps), profile(p, dark, false));
        assert(warmTarget.pct[0] == 58 && warmTarget.pct[1] == 48 && warmTarget.pct[2] == 40);
    }
}

static void gov1PrimeAndPowerMode() {
    // Regression: gov=1 must not clamp prime=72 down to base=65.
    assert(gov1EffPrimePct(0, 72u, 65u) == 72u);
    assert(gov1EffPrimePct(0, 55u, 65u) == 55u);
    assert(gov1EffPrimePct(0, 0u, 65u) == 65u);
    assert(gov1EffPrimePct(80, 72u, 65u) == 80u);
    assert(gov1EffPrimePct(15, 72u, 65u) == 15u);
    assert(gov1EffPrimePct(95, 72u, 65u) == 95u);
    assert(gov1EffPrimePct(100, 72u, 65u) == 100u);
    assert(gov1EffPrimePct(14, 72u, 65u) == 72u); // out-of-range override ignored
    assert(gov1EffPrimePct(101, 72u, 65u) == 72u);

    // machdep.muyu_cpu_cap_{eff,perf,prime} bounds validation (0 or 15..100).
    assert(isValidCpuCapPct(0));
    assert(isValidCpuCapPct(15));
    assert(isValidCpuCapPct(95));
    assert(isValidCpuCapPct(100));
    assert(!isValidCpuCapPct(-1));
    assert(!isValidCpuCapPct(1));
    assert(!isValidCpuCapPct(14));
    assert(!isValidCpuCapPct(101));

    assert(resolveCpuCapOverride(0, 80u) == 80u);
    assert(resolveCpuCapOverride(14, 80u) == 80u);
    assert(resolveCpuCapOverride(101, 80u) == 80u);
    assert(resolveCpuCapOverride(15, 80u) == 15u);
    assert(resolveCpuCapOverride(95, 80u) == 95u);
    assert(resolveCpuCapOverride(100, 80u) == 100u);

    // machdep.muyu_cpu_cap_eff override in legacy polling mode.
    const CpuEpssTargets uncapped{{100, 100, 100}};
    const CpuEpssTargets band1Caps{{58, 70, 72}};
    const CpuEpssTargets emergCaps{{1, 1, 1}};
    // Default (0) preserves existing idle/background/interactive dom0 values.
    assert(applyLegacyEffCapOverride(65u, 85u, 0, 15u, true, false, uncapped) == 65u);
    assert(applyLegacyEffCapOverride(15u, 85u, 0, 15u, false, false, uncapped) == 15u);
    // 100% unlocks E-cluster (dom0) for interactive or fixed (idlePct=0) mode.
    assert(applyLegacyEffCapOverride(65u, 85u, 100, 15u, true, false, uncapped) == 100u);
    assert(applyLegacyEffCapOverride(85u, 85u, 100, 0u, false, false, uncapped) == 100u);
    // 100% leaves idle (15%) and non-interactive background (58%) untouched.
    assert(applyLegacyEffCapOverride(15u, 85u, 100, 15u, false, false, uncapped) == 15u);
    assert(applyLegacyEffCapOverride(58u, 85u, 100, 15u, false, false, uncapped) == 58u);
    // Lower override (45%) clamps background down without raising idle (15%).
    assert(applyLegacyEffCapOverride(58u, 85u, 45, 15u, false, false, uncapped) == 45u);
    assert(applyLegacyEffCapOverride(15u, 85u, 45, 15u, false, false, uncapped) == 15u);
    // Thermal caps, emergency, missingHot, and read-only basePct=0 always win.
    assert(applyLegacyEffCapOverride(65u, 85u, 100, 15u, true, false, band1Caps) == 58u);
    assert(applyLegacyEffCapOverride(1u, 85u, 100, 15u, true, false, emergCaps) == 1u);
    assert(applyLegacyEffCapOverride(1u, 85u, 100, 15u, true, true, uncapped) == 1u);
    assert(applyLegacyEffCapOverride(0u, 0u, 100, 0u, true, false, uncapped) == 0u);
    // Park and Low profiles still clamp even when dom0 override requests 100%.
    assert(limitTargets(CpuEpssTargets{{100, 100, 100}}, Profile::Park) == (CpuEpssTargets{{25, 20, 15}}));
    assert(limitTargets(CpuEpssTargets{{100, 100, 100}}, Profile::Low) == (CpuEpssTargets{{48, 48, 40}}));

    // kern.muyu_power_mode bounds validation (0=auto, 1=low, 2=high).
    assert(isValidPowerMode(0));
    assert(isValidPowerMode(1));
    assert(isValidPowerMode(2));
    assert(!isValidPowerMode(-1));
    assert(!isValidPowerMode(3));
    assert(!isValidPowerMode(100));

    // CPU profile mapping preserves Park and enforces Low / High cleanly.
    const CpuEpssTargets req{{100, 100, 100}};
    assert(applyPowerMode(Profile::Battery, 0) == Profile::Battery);
    assert(applyPowerMode(Profile::AC, 0) == Profile::AC);
    assert(applyPowerMode(Profile::Performance, 0) == Profile::Performance);
    assert(applyPowerMode(Profile::Park, 0) == Profile::Park);

    assert(applyPowerMode(Profile::Performance, 1) == Profile::Low);
    assert(applyPowerMode(Profile::AC, 1) == Profile::Low);
    assert(applyPowerMode(Profile::Battery, 1) == Profile::Low);
    assert(applyPowerMode(Profile::Park, 1) == Profile::Park);
    assert(limitTargets(req, applyPowerMode(Profile::Performance, 1)) == (CpuEpssTargets{{48, 48, 40}}));

    assert(applyPowerMode(Profile::Battery, 2) == Profile::Performance);
    assert(applyPowerMode(Profile::AC, 2) == Profile::Performance);
    assert(applyPowerMode(Profile::Low, 2) == Profile::Performance);
    assert(applyPowerMode(Profile::Park, 2) == Profile::Park);
    assert(limitTargets(req, applyPowerMode(Profile::Battery, 2)) == (CpuEpssTargets{{100, 100, 100}}));

    // GPU cap mapping: Low caps at kWarmGpuCapLevel (7) unless thermal cap is stricter.
    assert(applyPowerModeGpuCap(0u, 0) == 0u);
    assert(applyPowerModeGpuCap(kHotGpuCapLevel, 0) == kHotGpuCapLevel);
    assert(applyPowerModeGpuCap(0u, 1) == kWarmGpuCapLevel);
    assert(applyPowerModeGpuCap(kHotGpuCapLevel, 1) == kHotGpuCapLevel);
    assert(applyPowerModeGpuCap(kEmergGpuCapLevel, 1) == kEmergGpuCapLevel);
    assert(applyPowerModeGpuCap(0u, 2) == 0u);
    assert(applyPowerModeGpuCap(kWarmGpuCapLevel, 2) == kWarmGpuCapLevel);
}

static void batteryCapsAndThermalSafety() {
    Power p{};
    p.valid = true;
    p.ac = false;
    p.percent = 75;
    const CpuEpssTargets full{{100, 100, 100}};

    // Unplugged default (Auto) must NOT slash P/X4 to 70%/60%.
    assert(profile(p, false, false) == Profile::Battery);
    assert(limitTargets(full, applyPowerMode(profile(p, false, false), int(PowerMode::Auto))) ==
           (CpuEpssTargets{{100, 85, 80}}));
    // Cool input-boost headroom: when thermally cool (stage==0, band==0), AC/Battery/Unknown do not
    // clip input boost below 100%, while Park and Low still clamp strictly.
    assert(limitTargets(full, Profile::Battery, true) == (CpuEpssTargets{{100, 100, 100}}));
    assert(limitTargets(full, Profile::AC, true) == (CpuEpssTargets{{100, 100, 100}}));
    assert(limitTargets(full, Profile::Unknown, true) == (CpuEpssTargets{{100, 100, 100}}));
    assert(limitTargets(full, Profile::Low, true) == (CpuEpssTargets{{48, 48, 40}}));
    assert(limitTargets(full, Profile::Park, true) == (CpuEpssTargets{{25, 20, 15}}));
    // Explicit kern.muyu_power_mode=1 (Low) and =2 (High) control battery envelope.
    assert(limitTargets(full, applyPowerMode(profile(p, false, false), int(PowerMode::Low))) ==
           (CpuEpssTargets{{48, 48, 40}}));
    assert(limitTargets(full, applyPowerMode(profile(p, false, false), int(PowerMode::High))) ==
           (CpuEpssTargets{{100, 100, 100}}));
    // Low-battery hysteresis (<=15% enter, <=18% hold) still forces Low.
    p.percent = 15;
    assert(limitTargets(full, profile(p, false, false)) == (CpuEpssTargets{{48, 48, 40}}));
    p.percent = 18;
    assert(limitTargets(full, profile(p, false, true)) == (CpuEpssTargets{{48, 48, 40}}));
    p.percent = 19;
    assert(limitTargets(full, profile(p, false, true)) == (CpuEpssTargets{{100, 85, 80}}));
    // Park always overrides power_mode=High.
    assert(limitTargets(full, applyPowerMode(Profile::Park, int(PowerMode::High))) ==
           (CpuEpssTargets{{25, 20, 15}}));
    // Thermal safety bands and hard stages still strictly clamp Battery and High.
    ThermalGuardState guard{};
    SmoothThermalState smooth{};
    // Non-CPU 92 C hotspot (camera only, CPU 44 C) does not throttle CPU below emergency backstop.
    const auto camWarm = sample(920);
    const auto camWarmDec = guard.update(camWarm, 100);
    const auto camWarmCaps = smooth.update(camWarm, camWarmDec, false);
    assert(camWarmDec.cpuStage == 0u && camWarmDec.cpuPct == 100u && smooth.band == 0u &&
           camWarmCaps == (CpuEpssTargets{{100, 100, 100}}));
    auto warm = sample(920);
    warm.cpuMaxDeci = 920;
    const auto warmDec = guard.update(warm, 100);
    const auto warmCaps = smooth.update(warm, warmDec, false);
    const SmartCpuGovInput burst{100, 65, 100, 15, true, true, true, {}};
    const auto batWarm = limitTargets(computeSmartDomainCpuPcts(burst, warmCaps), Profile::Battery);
    assert(batWarm.pct[0] <= 43u && batWarm.pct[1] <= 37u && batWarm.pct[2] <= 30u);
    const auto emerg = sample(1070);
    const auto emergDec = guard.update(emerg, 100);
    const auto emergCaps = smooth.update(emerg, emergDec, true);
    assert(limitTargets(computeSmartDomainCpuPcts(burst, emergCaps),
                        applyPowerMode(Profile::Battery, int(PowerMode::High))) ==
           (CpuEpssTargets{{1, 1, 1}}));
}

static void lowLiveAndSnapshotAccuracy() {
    // Transient low-live reads count separately and do not trigger episodes or lowLiveSamples.
    ClampMonitor m{};
    m.observe(0, 1478, 902, true, true);
    m.observe(250, 1478, 902, true, true);
    assert(m.lowLiveSamples == 0 && m.episodes == 0 && m.transientLowSamples == 2);
    // Genuine non-transient stuck frequency still counts in both lowLiveSamples and episodes.
    m.observe(500, 1478, 902, true, false);
    m.observe(650, 1478, 902, true, false);
    assert(m.lowLiveSamples == 2 && m.episodes == 1 && m.transientLowSamples == 2);

    // Mock EPSS register window (1 KiB = 256 words).
    uint32_t regs[256] = {};
    auto setLut = [&](unsigned idx, uint32_t lval) { regs[0x100u / 4u + idx] = lval; };
    setLut(0, 19); // 365 MHz
    setLut(1, 47); // 902 MHz
    setLut(2, 77); // 1478 MHz
    setLut(3, 83); // 1594 MHz
    uint32_t req = 0, live = 0;
    bool transient = false;
    unsigned delays = 0;

    // Disabled domain returns false.
    assert(!sampleEpssDomainSnapshot([&](unsigned w) { return regs[w]; }, 3u, 40u, req, live, transient,
                                     [&](uint32_t) { ++delays; }));
    assert(delays == 0);

    // Steady domain matching request skips settle delay.
    regs[0x000u / 4u] = 1u;
    regs[0x320u / 4u + 0] = 2u; // 1478 MHz
    regs[0x020u / 4u] = 77u;    // 1478 MHz
    assert(sampleEpssDomainSnapshot([&](unsigned w) { return regs[w]; }, 3u, 40u, req, live, transient,
                                    [&](uint32_t) { ++delays; }));
    assert(req == 1478u && live == 1478u && !transient && delays == 0);

    // Concurrent request change during settle delay is flagged transient.
    regs[0x320u / 4u + 0] = 2u; // 1478 MHz
    regs[0x020u / 4u] = 47u;    // 902 MHz
    assert(sampleEpssDomainSnapshot([&](unsigned w) { return regs[w]; }, 3u, 40u, req, live, transient,
                                    [&](uint32_t) {
                                        ++delays;
                                        regs[0x320u / 4u + 0] = 3u; // concurrent raise to 1594
                                        regs[0x020u / 4u] = 83u;
                                    }));
    assert(delays == 1 && transient && req == 1594u && live == 1594u);

    // Recently committed PLL ramp still below 80% is flagged transient.
    regs[0x320u / 4u + 0] = 2u; // 1478 MHz
    regs[0x020u / 4u] = 47u;    // 902 MHz
    delays = 0;
    assert(sampleEpssDomainSnapshot([&](unsigned w) { return regs[w]; }, 3u, 40u, req, live, transient,
                                    [&](uint32_t) { ++delays; }, 150u, true));
    assert(delays == 1 && transient && req == 1478u && live == 902u);

    // Persistent stuck live (not recently committed, request unchanged) is NOT transient.
    delays = 0;
    assert(sampleEpssDomainSnapshot([&](unsigned w) { return regs[w]; }, 3u, 40u, req, live, transient,
                                    [&](uint32_t) { ++delays; }, 150u, false));
    assert(delays == 1 && !transient && req == 1478u && live == 902u);
}

static void pmicSentinelAndTimerRegistry() {
    Power p{};
    assert(p.pmic == kTempInvalidDeci && p.battery == kTempInvalidDeci);
    assert(kTempInvalidDeci == -2049);
    assert(!isValidPmicDeci(kTempInvalidDeci));
    assert(!isValidPmicDeci(kPmicMinDeci - 1));
    assert(!isValidPmicDeci(kPmicMaxDeci + 1));
    assert(isValidPmicDeci(kPmicMinDeci));
    assert(isValidPmicDeci(350));
    assert(isValidPmicDeci(kPmicMaxDeci));
    assert(!isValidTempDeci(kTempInvalidDeci));
    assert(isValidTempDeci(0));
    assert(isValidTempDeci(444));

    char buf[16] = {};
    formatDeciOrNA(p.pmic, isValidPmicDeci(p.pmic), buf, sizeof(buf));
    assert(std::strcmp(buf, "n/a") == 0);
    formatDeciOrNA(375, isValidPmicDeci(375), buf, sizeof(buf));
    assert(std::strcmp(buf, "375") == 0);
    formatDeciOrNA(0, isValidPmicDeci(0), buf, sizeof(buf));
    assert(std::strcmp(buf, "0") == 0);
    formatDeciOrNA(-125, isValidPmicDeci(-125), buf, sizeof(buf));
    assert(std::strcmp(buf, "-125") == 0);

    // Default-enabled timer registry records thermal.gov_loop fires and tracks active flag.
    struct muyu_timer_registry reg = MUYU_TIMER_REGISTRY_INIT;
    const int32_t slot = muyu_timer_register(&reg, "thermal.gov_loop", "MuyuThermal",
                                             250000u, 25000u, false, true);
    assert(slot >= 0);
    assert(muyu_timer_record_fire(&reg, slot) == MUYU_TIMER_OK);
    assert(muyu_timer_record_fire(&reg, slot) == MUYU_TIMER_OK);
    struct muyu_timer_entry snap{};
    assert(muyu_timer_get(&reg, slot, &snap) == MUYU_TIMER_OK);
    assert(snap.fire_count == 2u && snap.active);
    assert(muyu_timer_set_active(&reg, slot, false) == MUYU_TIMER_OK);
    assert(muyu_timer_get(&reg, slot, &snap) == MUYU_TIMER_OK);
    assert(!snap.active && snap.fire_count == 2u);
}

static void schedGovernorBusyFloorAndDownHold() {
    static_assert(governor::kMinDownHoldUs == 0u);
    static_assert(governor::kPerfDownHoldUs == 16000u);
    governor::Domain dom{};
    const uint32_t khz[5] = {614400u, 1324800u, 1996800u, 2688000u, 3014400u};
    dom.count = 5u;
    for (unsigned i = 0; i < 5u; ++i) {
        dom.levels[i].key = i;
        dom.levels[i].khz = khz[i];
    }
    assert(governor::busyFloorKhz(dom, 0u, -1) == 0u);
    assert(governor::busyFloorKhz(dom, 0u, 0) == 614400u);
    assert(governor::busyFloorKhz(dom, 2u, 800) == 1996800u);
    assert(governor::busyFloorKhz(dom, 2u, 850) == 2688000u);
    assert(governor::busyFloorKhz(dom, 0u, 900) == 3014400u);
    assert(governor::busyFloorKhz(dom, 99u, 500) == 3014400u);

    // Thermal / battery boost gate: allowed when cool on AC or battery > 20%;
    // gated off when thermal band >= 1, stage >= 1, missingHot, Low/Park, dark/sleep, or battery <= 20%.
    Power acPower{};
    acPower.valid = true;
    acPower.ac = true;
    acPower.percent = 50;
    assert(boostsAllowedForState(Profile::AC, 0u, 0u, false, false, false, false, acPower));
    assert(boostsAllowedForState(Profile::Performance, 0u, 0u, false, false, false, false, acPower));
    assert(!boostsAllowedForState(Profile::AC, 0u, 1u, false, false, false, false, acPower));
    assert(!boostsAllowedForState(Profile::Performance, 0u, 1u, false, false, false, false, acPower));
    assert(!boostsAllowedForState(Profile::AC, 1u, 0u, false, false, false, false, acPower));
    assert(!boostsAllowedForState(Profile::AC, 0u, 0u, true, false, false, false, acPower));
    assert(!boostsAllowedForState(Profile::AC, 0u, 0u, false, true, false, false, acPower));
    assert(!boostsAllowedForState(Profile::AC, 0u, 0u, false, false, true, false, acPower));
    assert(!boostsAllowedForState(Profile::AC, 0u, 0u, false, false, false, true, acPower));
    assert(!boostsAllowedForState(Profile::Low, 0u, 0u, false, false, false, false, acPower));
    assert(!boostsAllowedForState(Profile::Park, 0u, 0u, false, false, false, false, acPower));

    Power battLow{};
    battLow.valid = true;
    battLow.ac = false;
    battLow.percent = 20;
    assert(!boostsAllowedForState(Profile::Battery, 0u, 0u, false, false, false, false, battLow));
    battLow.percent = 21;
    assert(boostsAllowedForState(Profile::Battery, 0u, 0u, false, false, false, false, battLow));
    assert(!boostsAllowedForState(Profile::Battery, 0u, 1u, false, false, false, false, battLow));
}

int main() {
    profiles();
    protection();
    accounting();
    warmupDarkPolicy();
    gov1PrimeAndPowerMode();
    batteryCapsAndThermalSafety();
    lowLiveAndSnapshotAccuracy();
    pmicSentinelAndTimerRegistry();
    schedGovernorBusyFloorAndDownHold();
    std::puts("governor_host: ALL PASSED");
}
