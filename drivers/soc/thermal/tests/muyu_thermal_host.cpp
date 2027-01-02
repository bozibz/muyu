// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adversarial host unit tests for SM8635 MuyuThermalGuard (ASan + UBSan).
#include "../MuyuThermalGuard.h"
#include <cstdio>
#include <cstdlib>

using namespace muyu_thermal;

static int gFails = 0;
#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        ++gFails; \
    } \
} while (0)

static uint32_t makeStatus(int32_t deci, bool valid = true) {
    uint32_t raw = static_cast<uint32_t>(deci) & kTsensTempMask;
    if (valid) raw |= kTsensValidBit;
    return raw;
}

static __attribute__((noinline)) void testPerfGpuLadder();
static __attribute__((noinline)) void testGpuCpuDecouple();

int main() {
    // 1. Sign extension and plausible bounds
    {
        int32_t t = 0;
        CHECK(decodeTsensStatus(makeStatus(315, true), t) && t == 315);
        CHECK(decodeTsensStatus(makeStatus(-105, true), t) && t == -105);
        CHECK(!decodeTsensStatus(makeStatus(315, false), t));
        CHECK(!decodeTsensStatus(makeStatus(-250, true), t)); // below -20.0 C
        CHECK(!decodeTsensStatus(makeStatus(1450, true), t)); // above 140.0 C
    }

    // 2. Linux tsens-v2 3-read retry (VALID clear, identical pair fallback, transient glitch)
    {
        unsigned calls = 0;
        int32_t t = 0;
        // Read 0 invalid (500), read 1 valid (512) -> accepts 512
        bool ok = readTsensSensor([&](uint32_t off) {
            CHECK(off == kTsensStatusBase + 12u);
            return calls++ == 0 ? makeStatus(500, false) : makeStatus(512, true);
        }, 3u, t);
        CHECK(ok && t == 512 && calls == 2u);

        // All 3 invalid, reads[0] == reads[1] == 640 -> accepts 640
        calls = 0;
        ok = readTsensSensor([&](uint32_t) {
            ++calls;
            return makeStatus(640, false);
        }, 0u, t);
        CHECK(ok && t == 640 && calls == 3u);

        // All 3 invalid and distinct -> rejected
        calls = 0;
        ok = readTsensSensor([&](uint32_t) {
            return makeStatus(400 + int32_t(calls++) * 10, false);
        }, 1u, t);
        CHECK(!ok && calls == 3u);
    }

    // 3. SM8635 sensor mapping (tsens0 CPU P/Prime, tsens1 CPU E + GPU s8..11)
    {
        uint32_t r0[kTsens0Count] = {};
        uint32_t r1[kTsens1Count] = {};
        for (unsigned i = 0; i < kTsens0Count; ++i) r0[i] = makeStatus(450);
        for (unsigned i = 0; i < kTsens1Count; ++i) r1[i] = makeStatus(420);
        r0[5] = makeStatus(612);   // cpu-1-* (P-A720)
        r0[12] = makeStatus(835);  // cpu-2-0-1 (Prime-X4)
        r1[2] = makeStatus(534);   // cpu-0-1 (E-A520)
        r1[9] = makeStatus(790);   // gpuss-1
        auto s = sampleSm8635Tsens(
            true, [&](uint32_t off) { return r0[(off - kTsensStatusBase) / 4u]; },
            true, [&](uint32_t off) { return r1[(off - kTsensStatusBase) / 4u]; },
            false, [](uint32_t) { CHECK(false); return 0u; });
        CHECK(s.validCount == kTsens0Count + kTsens1Count);
        CHECK(s.socMaxDeci == 835 && s.hottestCtrl == 0 && s.hottestSensor == 12);
        CHECK(s.cpuMaxDeci == 835);
        CHECK(s.cpu0Deci == 534);
        CHECK(s.cpu1Deci == 612);
        CHECK(s.cpu2Deci == 835);
        CHECK(s.gpuMaxDeci == 790);
    }

    // All 35 channels, including the last TSENS2 status word. A local hot spot
    // must clamp all CPU domains and the GPU even under compositor demand.
    {
        static_assert(kTsens0Base == 0x0c228000 && kTsens1Base == 0x0c229000 && kTsens2Base == 0x0c22a000);
        static_assert(kTsens0Count == 14 && kTsens1Count == 16 && kTsens2Count == 5);
        unsigned reads = 0;
        auto s = sampleSm8635Tsens(
            true, [](uint32_t) { return makeStatus(420); },
            true, [](uint32_t) { return makeStatus(450); },
            true, [&](uint32_t off) {
                CHECK(off == 0xa0u + 4u * reads);
                ++reads;
                return makeStatus(off == 0xb0u ? 1050 : 410);
            });
        CHECK(reads == 5 && s.validCount == 35);
        CHECK(s.hottestCtrl == 2 && s.hottestSensor == 4 && s.socMaxDeci == 1050);
        CHECK(s.cpuMaxDeci == 450 && s.gpuMaxDeci == 450);
        ThermalGuardState guard{};
        SmoothThermalState smooth{};
        auto decision = guard.update(s, 90);
        CHECK(decision.stage == 3 && decision.gpuCapLevel == 1);
        SmartCpuGovInput input{90, 65, 80, 15, false, false, true, {}};
        auto caps = smooth.update(s, decision);
        auto targets = computeSmartDomainCpuPcts(input, caps);
        for (auto pct : targets.pct) CHECK(pct == 1);
        input.basePct = 0;
        targets = computeSmartDomainCpuPcts(input, caps);
        for (auto pct : targets.pct) CHECK(pct == 0);
    }

    {
        CHECK(!frameDemand(9, 8, 50, 6));
        CHECK(!frameDemand(9, 9, 50, 6));
        CHECK(!frameDemand(9, 10, 0, 6));
        CHECK(!frameDemand(9, 14, 1000, 6));
        CHECK(frameDemand(9, 15, 1000, 6));
        CHECK(frameDemand(4, 5, 250, 4));
        CHECK(!frameDemand(4, 5, 251, 4));
    }

    // 4. Full 4-stage escalation + hysteresis cooldown
    {
        ThermalGuardState g{};
        auto mk = [](int32_t soc, int32_t gpu) {
            ThermalSample s{};
            s.socMaxDeci = soc;
            s.cpuMaxDeci = soc;
            s.gpuMaxDeci = gpu;
            s.validCount = 30;
            return s;
        };

        auto d = g.update(mk(500, 480), 85);
        CHECK(d.stage == 0 && d.cpuPct == 85 && d.gpuCapLevel == 0 && !d.changed);

        // 84 C is still Nominal (no unnecessary throttle during brief bursts)
        d = g.update(mk(840, 790), 85);
        CHECK(d.stage == 0 && d.cpuPct == 85 && d.gpuCapLevel == 0 && !d.changed);

        // GPU triggers Warm (86.0 C) while CPU/SoC is 88.0 C: CPU stays uncapped (85%).
        d = g.update(mk(880, 860), 85);
        CHECK(d.stage == 1 && d.cpuStage == 0 && d.cpuPct == 85 && d.gpuCapLevel == kWarmGpuCapLevel && d.changed);

        // Hysteresis holds Warm at 85.0 / 79.0 C
        d = g.update(mk(850, 790), 85);
        CHECK(d.stage == 1 && !d.changed);

        // Sudden spike straight to Emergency (105.5 C)
        d = g.update(mk(1055, 940), 85);
        CHECK(d.stage == 3 && d.cpuPct == kEmergCpuPct && d.gpuCapLevel == kEmergGpuCapLevel && d.changed);

        // Holds Emergency at 99.0 C
        d = g.update(mk(990, 910), 85);
        CHECK(d.stage == 3 && !d.changed);

        // Drops to Hot at 97.5 / 89.5 C
        d = g.update(mk(975, 895), 85);
        CHECK(d.stage == 2 && d.cpuPct == kHotCpuCapPct && d.gpuCapLevel == kHotGpuCapLevel && d.changed);

        // Drops to Warm at 91.0 / 84.0 C
        d = g.update(mk(910, 840), 85);
        CHECK(d.stage == 1 && d.cpuPct == kWarmCpuCapPct && d.gpuCapLevel == kWarmGpuCapLevel && d.changed);

        // Returns to Nominal at 83.0 / 77.0 C
        d = g.update(mk(830, 770), 85);
        CHECK(d.stage == 0 && d.cpuPct == 85 && d.gpuCapLevel == 0 && d.changed);
        CHECK(g.peakDeci == 1055);
    }

    // 5. Unreadable sensor fallback & recovery
    {
        ThermalGuardState g{};
        ThermalSample empty{};
        CHECK(g.update(empty, 85).stage == 0);
        CHECK(g.update(empty, 85).stage == 0);
        auto d = g.update(empty, 85); // 3rd failed poll before everValid -> fallback stage 1
        CHECK(d.stage == 1 && d.unreadableFallback && d.changed && d.cpuPct == kWarmCpuCapPct && d.gpuCapLevel == kWarmGpuCapLevel);

        // Recovers cleanly when sensors return cool readings
        ThermalSample ok{};
        ok.socMaxDeci = 450;
        ok.cpuMaxDeci = 450;
        ok.gpuMaxDeci = 420;
        ok.validCount = 20;
        d = g.update(ok, 85);
        CHECK(d.stage == 0 && !d.unreadableFallback && d.changed && d.cpuPct == 85 && d.gpuCapLevel == 0);
    }

    // 5b. Partial sensor quorum. One valid channel can still escalate a hot
    // reading, but repeated lone-channel samples enter bounded fallback until
    // at least two channels are valid again.
    {
        ThermalGuardState g{};
        ThermalSample one{};
        one.validCount = 1;
        one.socMaxDeci = 1080;
        one.cpuMaxDeci = 1080;
        CHECK(g.update(one, 85).stage == 3);
        ThermalSample coolOne{};
        coolOne.validCount = 1;
        coolOne.socMaxDeci = 450;
        coolOne.cpuMaxDeci = 450;
        CHECK(!g.update(coolOne, 85).unreadableFallback);
        CHECK(!g.update(coolOne, 85).unreadableFallback);
        CHECK(!g.update(coolOne, 85).unreadableFallback);
        CHECK(g.update(coolOne, 85).unreadableFallback);
        ThermalSample quorum = coolOne;
        quorum.validCount = kMinimumValidSensors;
        auto recovered = g.update(quorum, 85);
        CHECK(!recovered.unreadableFallback && recovered.stage == 0);
    }

    // 6. targetLutIndex boundary checks (including Emergency -> LUT[0])
    {
        CHECK(targetLutIndex(20, kEmergCpuPct) == 0u);
        CHECK(targetLutIndex(20, 75u) == 14u);
        CHECK(targetLutIndex(15, 75u) == 10u);
        CHECK(targetLutIndex(18, 75u) == 12u);
        CHECK(targetLutIndex(20, 30u) == 5u);
        CHECK(targetLutIndex(2, 50u) == 1u);
        CHECK(targetLutIndex(1, 75u) == 0u);
    }

    // 7. Decoupled CPU Warm vs GPU Warm/Hot/Emergency behavior
    {
        auto mk = [](int32_t soc, int32_t gpu) {
            ThermalSample s{};
            s.socMaxDeci = soc;
            s.cpuMaxDeci = soc;
            s.gpuMaxDeci = gpu;
            s.validCount = 30;
            return s;
        };
        ThermalGuardState g{};

        // CPU-only Warm (94 C SoC, 68 C GPU): trims CPU to 75%, keeps GPU uncapped (0)
        auto d = g.update(mk(940, 680), 85);
        CHECK(d.stage == 1 && d.cpuPct == kWarmCpuCapPct && kWarmCpuCapPct == 75u && d.gpuCapLevel == 0 && d.changed);

        // CPU Hot (99.5 C SoC, 70 C GPU): drops CPU to 40%, keeps GPU UNCAPPED (0) — decoupled from cpuStage < 3!
        d = g.update(mk(995, 700), 85);
        CHECK(d.stage == 2 && d.cpuPct == kHotCpuCapPct && d.gpuCapLevel == 0 && d.changed);

        // Cooldown to Nominal
        d = g.update(mk(800, 650), 85);
        CHECK(d.stage == 0 && d.cpuPct == 85 && d.gpuCapLevel == 0 && d.changed);

        // GPU Warm (88 C CPU/SoC, 86 C GPU): caps GPU to 7, keeps CPU at 85% (decoupled from gpuStage < 3)
        d = g.update(mk(880, 860), 85);
        CHECK(d.stage == 1 && d.cpuStage == 0 && d.cpuPct == 85 && d.gpuCapLevel == kWarmGpuCapLevel && d.changed);

        // Emergency (105.5 C SoC, 94 C GPU): caps both CPU and GPU to emergency (1)
        d = g.update(mk(1055, 940), 85);
        CHECK(d.stage == 3 && d.cpuPct == kEmergCpuPct && d.gpuCapLevel == kEmergGpuCapLevel && d.changed);
    }

    // 8. Activity-aware per-domain CPU EPSS policy
    {
        auto eq = [](const CpuEpssTargets &a, uint32_t p0, uint32_t p1, uint32_t p2) {
            return a.pct[0] == p0 && a.pct[1] == p1 && a.pct[2] == p2;
        };
        CHECK(eq(computeDomainCpuPcts(0, 70, 45, true, 75), 0, 0, 0));
        CHECK(eq(computeDomainCpuPcts(0, 70, 45, false, 75), 0, 0, 0));
        CHECK(eq(computeDomainCpuPcts(85, 70, 45, true, 85), 85, 85, 70));
        CHECK(eq(computeDomainCpuPcts(85, 70, 45, true, 75), 75, 75, 70));
        CHECK(eq(computeDomainCpuPcts(85, 70, 45, true, 40), 40, 40, 40));
        CHECK(eq(computeDomainCpuPcts(85, 70, 45, false, 85), 45, 45, 45));
        CHECK(eq(computeDomainCpuPcts(85, 70, 0, false, 85), 85, 85, 70));
        CHECK(eq(computeDomainCpuPcts(85, 70, 45, false, 40), 40, 40, 40));
        CHECK(eq(computeDomainCpuPcts(85, 70, 45, true, kEmergCpuPct), kEmergCpuPct, kEmergCpuPct, kEmergCpuPct));
        CHECK(eq(computeDomainCpuPcts(85, 70, 45, false, kEmergCpuPct), kEmergCpuPct, kEmergCpuPct, kEmergCpuPct));
    }

    // 9. Smart per-cluster governor: touch/drag decoupled from Prime-X4, mid tier for light taps
    {
        auto eq = [](const CpuEpssTargets &a, uint32_t p0, uint32_t p1, uint32_t p2) {
            return a.pct[0] == p0 && a.pct[1] == p1 && a.pct[2] == p2;
        };
        const CpuEpssTargets uncapped{{100, 100, 100}};

        // Idle screen, no cpu activity -> dom0=40, dom1=40, dom2=35
        SmartCpuGovInput in{};
        in.basePct = 85;
        in.midPct = 65;
        in.primePct = 65;
        in.idlePct = 40;
        CHECK(eq(computeSmartDomainCpuPcts(in, uncapped), 40, 40, 35));

        // Single light tap: dom0 capped at kDom0InteractiveMaxPct=65, dom1=85, Prime-X4 boosts to 65%
        in.touchActive = true;
        CHECK(eq(computeSmartDomainCpuPcts(in, uncapped), 65, 85, 65));

        // Sustained drag: dom0 capped at kDom0InteractiveMaxPct=65, dom1=85, Prime-X4 boosts to 65%
        in.sustainedDrag = true;
        CHECK(eq(computeSmartDomainCpuPcts(in, uncapped), 65, 85, 65));

        // Compositor busy without touch: dom0 capped at 65, dom1=85, Prime-X4 boosts to 65%
        in.touchActive = false;
        in.sustainedDrag = false;
        in.compositorBusy = true;
        CHECK(eq(computeSmartDomainCpuPcts(in, uncapped), 65, 85, 65));

        // Thermal caps still clamp interactive boost cleanly (Band 1 58/70/72, Band 2 58/48/53)
        SmartCpuGovInput ramBootIn{95, 85, 95, 15, true, false, true, {}};
        CHECK(eq(computeSmartDomainCpuPcts(ramBootIn, uncapped), 65, 95, 95));
        CHECK(eq(computeSmartDomainCpuPcts(ramBootIn, CpuEpssTargets{{58, 70, 72}}), 58, 70, 72));
        CHECK(eq(computeSmartDomainCpuPcts(ramBootIn, CpuEpssTargets{{58, 48, 53}}), 58, 48, 53));

        // Independent perfPct override (dom1 A720) + compositor-only busy% gating
        SmartCpuGovInput idleComp{70, 48, 72, 15, false, false, true,
                                  CoreActivityDelta{0, 0, 0, 1000, true, 10, 3, 0}, 70};
        CHECK(eq(computeSmartDomainCpuPcts(idleComp, uncapped), 15, 15, 15));
        SmartCpuGovInput idleCompE{65, 48, 72, 15, false, false, true,
                                   CoreActivityDelta{0, 0, 0, 1000, true, 21, 3, 0}, 80};
        CHECK(eq(computeSmartDomainCpuPcts(idleCompE, uncapped), 48, 15, 15));
        SmartCpuGovInput activeComp{65, 48, 65, 15, false, false, true,
                                    CoreActivityDelta{0, 0, 0, 1000, true, 40, 50, 20}, 80};
        CHECK(eq(computeSmartDomainCpuPcts(activeComp, uncapped), 65, 80, 65));
        SmartCpuGovInput touchLowBusy{65, 48, 65, 15, true, false, true,
                                      CoreActivityDelta{0, 0, 0, 1000, true, 5, 5, 0}, 80};
        CHECK(eq(computeSmartDomainCpuPcts(touchLowBusy, uncapped), 65, 80, 65));
        // Synthetic 120 Hz drag (no hardware touch IRQ, low E/X busy, high P busy) holds dom0/dom2 steady
        SmartCpuGovInput dragNoTouch{65, 48, 72, 15, false, false, true,
                                     CoreActivityDelta{0, 0, 0, 1000, true, 8, 43, 4}, 95};
        CHECK(eq(computeSmartDomainCpuPcts(dragNoTouch, uncapped), 65, 95, 65));
    }

    // 10. SRB & voltage-cliff aware CPU burst policy: background clamped below 800 mV, interactive bursts open
    {
        auto eq = [](const CpuEpssTargets &a, uint32_t p0, uint32_t p1, uint32_t p2) {
            return a.pct[0] == p0 && a.pct[1] == p1 && a.pct[2] == p2;
        };
        const CpuEpssTargets uncapped{{100, 100, 100}};

        SmartCpuGovInput in{};
        in.basePct = 85;
        in.midPct = 65;
        in.primePct = 65;
        in.idlePct = 40;
        // Baseline XNU idle tick/SGI noise (eRate=2200, pRate=650, xRate=5 over 1000 ms) must stay at idlePct!
        in.activity = CoreActivityDelta{2200, 650, 5, 1000};
        CHECK(eq(computeSmartDomainCpuPcts(in, uncapped), 40, 40, 35));

        // Non-interactive moderate P-core + E-core activity (eRate=3000, pRate=1200, xRate=0) stays <= 58/48%
        in.activity = CoreActivityDelta{600, 240, 0, 200};
        CHECK(eq(computeSmartDomainCpuPcts(in, uncapped), 58, 48, 35));

        // Non-interactive heavy P-core load (pRate=2750/s) clamps dom1 at 48% to avoid SRB boosting dom2 to 828 mV!
        in.activity = CoreActivityDelta{600, 550, 0, 200};
        CHECK(eq(computeSmartDomainCpuPcts(in, uncapped), 58, 48, 35));

        // Non-interactive moderate c7 spill (xRate=100/s) -> Prime-X4 steps to 40%
        in.activity = CoreActivityDelta{600, 550, 20, 200};
        CHECK(eq(computeSmartDomainCpuPcts(in, uncapped), 58, 48, 40));

        // Non-interactive heavy c7 spill (xRate=350/s) + heavy E load (eRate=5500/s) -> 58/48/40%
        in.activity = CoreActivityDelta{1100, 550, 70, 200};
        CHECK(eq(computeSmartDomainCpuPcts(in, uncapped), 58, 48, 40));

        // Interactive heavy c7 spill (touchActive) -> dom0=65%, dom1=base(85%), Prime-X4 opens to primePct=65%
        in.touchActive = true;
        CHECK(eq(computeSmartDomainCpuPcts(in, uncapped), 65, 85, 65));
        in.touchActive = false;

        // Interactive sustainedDrag with Wave 18 boot-args (base=70, mid=48, prime=55, idle=15) & exact LUT cliffs
        SmartCpuGovInput dragGov{70, 48, 55, 15, true, true, false, CoreActivityDelta{1100, 550, 70, 200}};
        CHECK(eq(computeSmartDomainCpuPcts(dragGov, uncapped), 65, 70, 55));
        CHECK(targetLutIndex(15, 65) == 9u);
        CHECK(targetLutIndex(15, 58) == 8u);
        CHECK(targetLutIndex(20, 70) == 13u);
        CHECK(targetLutIndex(20, 48) == 9u);

        // Spill ends -> immediately drops back to 40/40/35
        in.activity = CoreActivityDelta{10, 5, 0, 200};
        CHECK(eq(computeSmartDomainCpuPcts(in, uncapped), 40, 40, 35));

        // Read-only / idlePct=0 compatibility
        in.idlePct = 0;
        CHECK(eq(computeSmartDomainCpuPcts(in, uncapped), 85, 85, 65));
        in.basePct = 0;
        CHECK(eq(computeSmartDomainCpuPcts(in, uncapped), 0, 0, 0));
    }

    // 11. Smooth proportional thermal taper (77/83/90 C) + 4 C hysteresis + hard stage integration
    {
        auto eq = [](const CpuEpssTargets &a, uint32_t p0, uint32_t p1, uint32_t p2) {
            return a.pct[0] == p0 && a.pct[1] == p1 && a.pct[2] == p2;
        };
        auto mk = [](int32_t soc, int32_t gpu) {
            ThermalSample s{};
            s.socMaxDeci = soc;
            s.cpuMaxDeci = soc;
            s.gpuMaxDeci = gpu;
            s.validCount = 30;
            return s;
        };
        ThermalGuardState hard{};
        SmoothThermalState smooth{};

        // Verify LUT index mapping crosses below the 800 mV (idx 10..13) plateau cleanly.
        CHECK(targetLutIndex(20, 48) == 9);
        CHECK(targetLutIndex(20, 27) == 5);
        CHECK(targetLutIndex(20, 15) == 2);
        CHECK(targetLutIndex(15, 15) == 2);

        // 76.5 C -> Band 0 uncapped
        auto caps = smooth.update(mk(765, 600), hard.update(mk(765, 600), 85));
        CHECK(smooth.band == 0 && eq(caps, 85, 85, 85));

        // 77.5 C -> Band 1 lands on 800 mV plateau (58/70/72%), GPU uncapped
        auto hd = hard.update(mk(775, 620), 85);
        caps = smooth.update(mk(775, 620), hd);
        CHECK(smooth.band == 1 && hd.gpuCapLevel == 0 && eq(caps, 58, 70, 72));

        // 74.5 C jitter -> stays Band 1 (exit <= 73.0 C)
        caps = smooth.update(mk(745, 620), hard.update(mk(745, 620), 85));
        CHECK(smooth.band == 1 && eq(caps, 58, 70, 72));

        // Interactive WindowServer / touch in Band 1 holds 58/70/72%
        SmartCpuGovInput band1Interactive{80, 70, 72, 15, true, false, true, {}};
        CHECK(eq(computeSmartDomainCpuPcts(band1Interactive, caps), 58, 70, 72));

        // 83.5 C -> Band 2 trims 58/48/53% (dom0 1344@676mV, dom1 1594@704mV, dom2 1766@724mV)
        hd = hard.update(mk(835, 650), 85);
        caps = smooth.update(mk(835, 650), hd);
        CHECK(smooth.band == 2 && hd.gpuCapLevel == 0 && eq(caps, 58, 48, 53));

        // 90.5 C -> Band 3 tapers 43/37/30%, hard Warm stage starts at 92 C
        hd = hard.update(mk(905, 700), 85);
        caps = smooth.update(mk(905, 700), hd);
        CHECK(smooth.band == 3 && hd.stage == 0 && hd.gpuCapLevel == 0 && eq(caps, 43, 37, 30));

        // Single-step cooldown from Band 3 at 72.5 C (prevents sawtooth 3 -> 0 jump)
        hd = hard.update(mk(725, 580), 85);
        caps = smooth.update(mk(725, 580), hd);
        CHECK(smooth.band == 2 && hd.stage == 0 && eq(caps, 58, 48, 53));
        hd = hard.update(mk(725, 580), 85);
        caps = smooth.update(mk(725, 580), hd);
        CHECK(smooth.band == 1 && hd.stage == 0 && eq(caps, 58, 70, 72));
        hd = hard.update(mk(725, 580), 85);
        caps = smooth.update(mk(725, 580), hd);
        CHECK(smooth.band == 0 && hd.stage == 0 && eq(caps, 85, 85, 85));

        // 12. Emergency 105.5 C overrides even heavy load + sustained drag
        hd = hard.update(mk(1055, 720), 85);
        caps = smooth.update(mk(1055, 720), hd);
        CHECK(eq(caps, kEmergCpuPct, kEmergCpuPct, kEmergCpuPct));
        SmartCpuGovInput dragIn{85, 65, 65, 40, true, true, true, CoreActivityDelta{500, 500, 500, 200}};
        CHECK(eq(computeSmartDomainCpuPcts(dragIn, caps), kEmergCpuPct, kEmergCpuPct, kEmergCpuPct));
    }

    // 13. BusDcvsState tier transitions & SM8635 BCM constants
    {
        const auto pIdle = busParamsForTier(BusTier::Idle);
        const auto pMid = busParamsForTier(BusTier::Mid);
        const auto pHigh = busParamsForTier(BusTier::High);
        CHECK(pIdle.mc0Data == 0x60478824u && pIdle.sh1Data == 0x20000001u && pIdle.sh0Data == 0x604791dbu);
        CHECK(pMid.mc0Data == 0x612c1724u && pMid.sh1Data == 0x20000001u && pMid.sh0Data == 0x612c23b7u);
        CHECK(pHigh.mc0Data == 0x62582f6du && pHigh.sh1Data == 0x20000001u && pHigh.sh0Data == 0x6258378au);

        BusDcvsState bus{};
        CHECK(bus.tier == BusTier::High);
        CHECK(!bus.update(1499ull, false, false));
        CHECK(bus.tier == BusTier::High);
        CHECK(bus.update(1500ull, false, false));
        CHECK(bus.tier == BusTier::Mid);
        CHECK(!bus.update(2999ull, false, false));
        CHECK(bus.tier == BusTier::Mid);
        CHECK(bus.update(3000ull, false, false));
        CHECK(bus.tier == BusTier::Idle);

        // Instant promotion from Idle -> Mid, then Mid -> High
        CHECK(bus.update(3100ull, false, true));
        CHECK(bus.tier == BusTier::Mid);
        CHECK(bus.update(3150ull, true, false));
        CHECK(bus.tier == BusTier::High);

        // Hold High across quiet -> Mid -> Idle, then instant Idle -> High
        CHECK(bus.update(4650ull, false, false) && bus.tier == BusTier::Mid);
        CHECK(bus.update(6150ull, false, false) && bus.tier == BusTier::Idle);
        CHECK(bus.update(6200ull, true, false) && bus.tier == BusTier::High);
    }

    // 14. True cpuidle busy% decouples CPU/Bus DCVS from WFI/IPI noise + dynamic RPMh CX/MX corners
    {
        auto eq = [](const CpuEpssTargets &a, uint32_t p0, uint32_t p1, uint32_t p2) {
            return a.pct[0] == p0 && a.pct[1] == p1 && a.pct[2] == p2;
        };
        const CpuEpssTargets uncapped{{100, 100, 100}};

        // Even with 10,000 events/s WFI/IPI noise on P/E/X cores, low true busy % (5/5/2%) drops to idlePct (15/15/15)!
        SmartCpuGovInput noisyIdle{};
        noisyIdle.basePct = 70;
        noisyIdle.midPct = 48;
        noisyIdle.primePct = 55;
        noisyIdle.idlePct = 15;
        noisyIdle.activity = CoreActivityDelta{10000, 10000, 3000, 1000, true, 5, 5, 2};
        CHECK(eq(computeSmartDomainCpuPcts(noisyIdle, uncapped), 15, 15, 15));

        bool hi = true, mid = true;
        evalBusDemand(false, false, false, false, noisyIdle.activity, hi, mid);
        CHECK(!hi && !mid); // allows BusTier::Mid -> BusTier::Idle!

        // Moderate P-core busy (30%) -> mid demand, background dom1=48%
        noisyIdle.activity = CoreActivityDelta{0, 0, 0, 1000, true, 15, 30, 5};
        CHECK(eq(computeSmartDomainCpuPcts(noisyIdle, uncapped), 15, 48, 15));
        evalBusDemand(false, false, false, false, noisyIdle.activity, hi, mid);
        CHECK(!hi && mid);

        // Heavy P-core busy (60%) -> high demand for bus, background SRB cap keeps dom1 <= 48%, dom2 <= 40%
        noisyIdle.activity = CoreActivityDelta{0, 0, 0, 1000, true, 70, 60, 55};
        CHECK(eq(computeSmartDomainCpuPcts(noisyIdle, uncapped), 58, 48, 40));
        evalBusDemand(false, false, false, false, noisyIdle.activity, hi, mid);
        CHECK(hi && mid);

        // RPMh CX/MX corners per BusTier
        const auto cI = rpmhCornersForBusTier(BusTier::Idle);
        const auto cM = rpmhCornersForBusTier(BusTier::Mid);
        const auto cH = rpmhCornersForBusTier(BusTier::High);
        CHECK(cI.cxVlvl == 128u && cI.mxVlvl == 192u);
        CHECK(cM.cxVlvl == 192u && cM.mxVlvl == 192u);
        CHECK(cH.cxVlvl == 256u && cH.mxVlvl == 256u);
    }

    // 15. Event-driven thermal-state mapping (0=Nominal, 1=Moderate, 2=Trapping, 3=Sleeping)
    //     and transition-only publishing gate
    {
        CHECK(thermalStateFromBandStage(0u, 0u, false) == 0u);
        CHECK(thermalStateFromBandStage(0u, 1u, false) == 0u);
        CHECK(thermalStateFromBandStage(0u, 2u, false) == 1u);
        CHECK(thermalStateFromBandStage(0u, 3u, false) == 1u);
        CHECK(thermalStateFromBandStage(1u, 0u, false) == 1u);
        CHECK(thermalStateFromBandStage(1u, 1u, false) == 1u);
        CHECK(thermalStateFromBandStage(1u, 3u, false) == 1u);
        CHECK(thermalStateFromBandStage(2u, 0u, false) == 2u);
        CHECK(thermalStateFromBandStage(2u, 3u, false) == 2u);
        CHECK(thermalStateFromBandStage(3u, 0u, false) == 3u);
        CHECK(thermalStateFromBandStage(3u, 3u, false) == 3u);
        // Missing previously-hot critical sensor forces Sleeping regardless of stage/band
        CHECK(thermalStateFromBandStage(0u, 0u, true) == 3u);
        CHECK(thermalStateFromBandStage(1u, 2u, true) == 3u);

        ThermalStatePublisher pub{};
        CHECK(pub.update(0u));   // initial publish
        CHECK(!pub.update(0u));  // duplicate suppressed
        CHECK(pub.update(1u));   // 0 -> 1 transition
        CHECK(!pub.update(1u));  // duplicate suppressed
        CHECK(pub.update(2u));   // 1 -> 2 transition
        CHECK(pub.update(3u));   // 2 -> 3 transition
        CHECK(!pub.update(3u));  // duplicate suppressed
        CHECK(pub.update(0u));   // cooldown 3 -> 0 transition
    }

    // 16. Lock 5: sleep-set RPMh vote release (MC0/SH1/SH0/cx.lvl/mx.lvl = 0 in SLEEP set=2)
    {
        CHECK(kRpmhStateActive == 0u && kRpmhStateWake == 1u && kRpmhStateSleep == 2u);
        RpmhSleepVote votes[5] = {};
        CHECK(buildBusSleepReleaseVotes(false, 0x30004u, 0x30008u, votes) == 3u);
        CHECK(votes[0].addr == 0x50000u && votes[0].data == 0u && votes[0].wait == 1u);
        CHECK(votes[1].addr == 0x50008u && votes[1].data == 0u && votes[1].wait == 0u);
        CHECK(votes[2].addr == 0x50004u && votes[2].data == 0u && votes[2].wait == 1u);

        CHECK(buildBusSleepReleaseVotes(true, 0x30004u, 0x30008u, votes) == 5u);
        CHECK(votes[3].addr == 0x30004u && votes[3].data == 0u && votes[3].wait == 1u);
        CHECK(votes[4].addr == 0x30008u && votes[4].data == 0u && votes[4].wait == 1u);
        CHECK(buildBusSleepReleaseVotes(true, 0u, 0x30008u, votes) == 3u);
        CHECK(buildBusSleepReleaseVotes(false, 0u, 0u, nullptr) == 0u);
    }

    // 17. Thermal-charge coordination hysteresis (68/40 C enter -> 1500 mA, 63/37 C exit -> 0 mA)
    {
        ThermalChargeState tc{};
        uint32_t cap = 999u;

        // Disabled or unplugged -> stays uncapped.
        CHECK(!tc.evaluate(false, true, true, 750, 450, cap) && cap == 0u);
        CHECK(!tc.evaluate(true, true, false, 750, 450, cap) && cap == 0u);
        CHECK(!tc.evaluate(true, false, true, 750, 450, cap) && cap == 0u);

        // Below both thresholds -> no change.
        CHECK(!tc.evaluate(true, true, true, 679, 399, cap) && cap == 0u);

        // SoC >= 68.0 C enters throttle.
        CHECK(tc.evaluate(true, true, true, 680, 350, cap) && cap == 1500u);
        tc.commit(cap);
        CHECK(tc.throttled);

        // Inside hysteresis band (SoC 65.0 C, bat 35.0 C) -> stays throttled.
        CHECK(!tc.evaluate(true, true, true, 650, 350, cap) && cap == 1500u);
        CHECK(!tc.evaluate(true, true, true, 631, 370, cap) && cap == 1500u);

        // Both sensors missing while throttled -> stay latched safe.
        CHECK(!tc.evaluate(true, true, true, -2049, -2049, cap) && cap == 1500u);

        // Both cool (SoC <= 63.0 C && battery <= 37.0 C) -> restore uncapped.
        CHECK(tc.evaluate(true, true, true, 630, 370, cap) && cap == 0u);
        tc.commit(cap);
        CHECK(!tc.throttled);

        // Battery >= 40.0 C alone enters throttle.
        CHECK(tc.evaluate(true, true, true, 450, 400, cap) && cap == 1500u);
        tc.commit(cap);
        // Battery 37.1 C keeps throttle latched even though SoC is cool.
        CHECK(!tc.evaluate(true, true, true, 450, 371, cap) && cap == 1500u);
        // Battery drops to 37.0 C with SoC <= 63.0 C -> restores uncapped.
        CHECK(tc.evaluate(true, true, true, 600, 370, cap) && cap == 0u);
        tc.commit(cap);
        CHECK(!tc.throttled);

        // Unplug while throttled restores uncapped immediately.
        CHECK(tc.evaluate(true, true, true, 700, 350, cap) && cap == 1500u);
        tc.commit(cap);
        CHECK(tc.evaluate(true, true, false, 700, 450, cap) && cap == 0u);
        tc.commit(cap);
        CHECK(!tc.throttled);

        // Disabling while throttled restores uncapped immediately.
        CHECK(tc.evaluate(true, true, true, 700, 350, cap) && cap == 1500u);
        tc.commit(cap);
        CHECK(tc.evaluate(false, true, true, 700, 350, cap) && cap == 0u);
        tc.commit(cap);
        CHECK(!tc.throttled);
    }

    // 18. Stock full-turbo 100% OPP mapping (E 2016.0 / P 2803.2 / Prime X4 3014.4 MHz)
    //     and strict thermal hysteresis step-down from 100%.
    {
        auto eq = [](const CpuEpssTargets &a, uint32_t p0, uint32_t p1, uint32_t p2) {
            return a.pct[0] == p0 && a.pct[1] == p1 && a.pct[2] == p2;
        };
        auto lvalMhz10 = [](uint32_t lval) { return lval * 192u; }; // MHz * 10
        constexpr uint32_t kDom0Lval[15] = {16, 22, 30, 38, 46, 54, 60, 65, 70, 77, 83, 89, 95, 100, 105};
        constexpr uint32_t kDom1Lval[20] = {20, 28, 36, 44, 52, 60, 66, 73, 78, 83, 89, 95, 101, 108, 115, 121, 128, 134, 141, 146};
        constexpr uint32_t kDom2Lval[18] = {32, 38, 44, 50, 56, 63, 69, 77, 86, 92, 101, 110, 120, 128, 136, 144, 151, 157};

        // Old 95% ceiling stopped one OPP short on every SM8635 cluster.
        CHECK(lvalMhz10(kDom0Lval[targetLutIndex(15, 95u)]) == 19200u);
        CHECK(lvalMhz10(kDom1Lval[targetLutIndex(20, 95u)]) == 27072u);
        CHECK(lvalMhz10(kDom2Lval[targetLutIndex(18, 95u)]) == 28992u);

        // 100% maps to the exact SM8635 stock top OPP on all 3 domains.
        CHECK(targetLutIndex(15, 100u) == 14u && lvalMhz10(kDom0Lval[14]) == 20160u);
        CHECK(targetLutIndex(20, 100u) == 19u && lvalMhz10(kDom1Lval[19]) == 28032u);
        CHECK(targetLutIndex(18, 100u) == 17u && lvalMhz10(kDom2Lval[17]) == 30144u);

        // Idle mode with 100% max still idles at 15/15/15.
        SmartCpuGovInput idle100{100u, 65u, 100u, 15u, false, false, false, CoreActivityDelta{0, 0, 0, 1000, true, 2, 2, 1}, 100u};
        CHECK(eq(computeSmartDomainCpuPcts(idle100, SmoothThermalState::capsForBand(0)), 15u, 15u, 15u));

        // Fixed mode (idlePct=0) reaches 100/100/100 when cool.
        SmartCpuGovInput full100{100u, 65u, 100u, 0u, false, false, false, {}, 100u};
        auto mk = [](int32_t soc, int32_t gpu) {
            ThermalSample s{};
            s.socMaxDeci = soc;
            s.cpuMaxDeci = soc;
            s.gpuMaxDeci = gpu;
            s.validCount = 30;
            return s;
        };
        ThermalGuardState hard{};
        SmoothThermalState smooth{};

        // 50.0 C -> Band 0, Stage 0 -> 100/100/100
        auto hd = hard.update(mk(500, 480), 100u);
        auto caps = smooth.update(mk(500, 480), hd);
        CHECK(smooth.band == 0u && hd.stage == 0u && eq(computeSmartDomainCpuPcts(full100, caps), 100u, 100u, 100u));

        // 77.5 C -> Band 1 -> 58/70/72
        hd = hard.update(mk(775, 620), 100u);
        caps = smooth.update(mk(775, 620), hd);
        CHECK(smooth.band == 1u && hd.stage == 0u && eq(computeSmartDomainCpuPcts(full100, caps), 58u, 70u, 72u));

        // 83.5 C -> Band 2 -> 58/48/53
        hd = hard.update(mk(835, 650), 100u);
        caps = smooth.update(mk(835, 650), hd);
        CHECK(smooth.band == 2u && hd.stage == 0u && eq(computeSmartDomainCpuPcts(full100, caps), 58u, 48u, 53u));

        // 90.5 C -> Band 3 -> 43/37/30
        hd = hard.update(mk(905, 700), 100u);
        caps = smooth.update(mk(905, 700), hd);
        CHECK(smooth.band == 3u && hd.stage == 0u && eq(computeSmartDomainCpuPcts(full100, caps), 43u, 37u, 30u));

        // 92.5 C -> Stage 1 (Warm, hard 75%) stays bounded by Band 3 (43/37/30)
        hd = hard.update(mk(925, 700), 100u);
        caps = smooth.update(mk(925, 700), hd);
        CHECK(smooth.band == 3u && hd.stage == 1u && hd.cpuPct == kWarmCpuCapPct &&
              eq(computeSmartDomainCpuPcts(full100, caps), 43u, 37u, 30u));

        // 99.5 C -> Stage 2 (Hot, hard 40%) clamps dom0 from 43 -> 40
        hd = hard.update(mk(995, 720), 100u);
        caps = smooth.update(mk(995, 720), hd);
        CHECK(smooth.band == 3u && hd.stage == 2u && hd.cpuPct == kHotCpuCapPct &&
              eq(computeSmartDomainCpuPcts(full100, caps), 40u, 37u, 30u));

        // 105.5 C -> Stage 3 (Emergency) -> 1/1/1
        hd = hard.update(mk(1055, 740), 100u);
        caps = smooth.update(mk(1055, 740), hd);
        CHECK(smooth.band == 3u && hd.stage == 3u && hd.cpuPct == kEmergCpuPct &&
              eq(computeSmartDomainCpuPcts(full100, caps), 1u, 1u, 1u));

        // Inside Emergency exit hysteresis (99.0 C) -> stays 1/1/1
        hd = hard.update(mk(990, 700), 100u);
        caps = smooth.update(mk(990, 700), hd);
        CHECK(hd.stage == 3u && eq(computeSmartDomainCpuPcts(full100, caps), 1u, 1u, 1u));

        // Stepwise cooldown: hard stage follows exit hysteresis (98/92/84 C),
        // smooth band steps down 1 band per sample (3 -> 2 -> 1 -> 0) to prevent sawtooth jumps.
        hd = hard.update(mk(975, 700), 100u);
        caps = smooth.update(mk(975, 700), hd);
        CHECK(hd.stage == 2u && smooth.band == 3u && eq(computeSmartDomainCpuPcts(full100, caps), 40u, 37u, 30u));
        hd = hard.update(mk(910, 700), 100u);
        caps = smooth.update(mk(910, 700), hd);
        CHECK(hd.stage == 1u && smooth.band == 3u && eq(computeSmartDomainCpuPcts(full100, caps), 43u, 37u, 30u));
        hd = hard.update(mk(700, 600), 100u);
        caps = smooth.update(mk(700, 600), hd);
        CHECK(hd.stage == 0u && smooth.band == 2u && eq(computeSmartDomainCpuPcts(full100, caps), 58u, 48u, 53u));
        hd = hard.update(mk(700, 600), 100u);
        caps = smooth.update(mk(700, 600), hd);
        CHECK(hd.stage == 0u && smooth.band == 1u && eq(computeSmartDomainCpuPcts(full100, caps), 58u, 70u, 72u));
        hd = hard.update(mk(700, 600), 100u);
        caps = smooth.update(mk(700, 600), hd);
        CHECK(hd.stage == 0u && smooth.band == 0u && eq(computeSmartDomainCpuPcts(full100, caps), 100u, 100u, 100u));
    }

    // 19. Performance-profile smooth thermal burst window (84/89/94 C) vs default (77/83/90 C),
    //     immediate tightening on drop back to Balanced, and hard ThermalGuardState override invariants.
    {
        auto eq = [](const CpuEpssTargets &a, uint32_t p0, uint32_t p1, uint32_t p2) {
            return a.pct[0] == p0 && a.pct[1] == p1 && a.pct[2] == p2;
        };
        auto mk = [](int32_t soc, int32_t gpu) {
            ThermalSample s{};
            s.socMaxDeci = soc;
            s.cpuMaxDeci = soc;
            s.gpuMaxDeci = gpu;
            s.validCount = 30;
            return s;
        };

        // Hard safety invariants must remain untouched.
        static_assert(kWarmSocEnter == 920 && kWarmGpuEnter == 860 && kWarmCpuCapPct == 75u);
        static_assert(kHotSocEnter == 990 && kHotGpuEnter == 920 && kHotCpuCapPct == 40u);
        static_assert(kEmergSocEnter == 1050 && kEmergGpuEnter == 970 && kEmergCpuPct == 1u);

        // (a) Default/Balanced thresholds and caps remain exact at every boundary.
        CHECK(SmoothThermalState::stepSmoothBand(0u, 769, false) == 0u);
        CHECK(SmoothThermalState::stepSmoothBand(0u, 770, false) == 1u);
        CHECK(SmoothThermalState::stepSmoothBand(1u, 731, false) == 1u);
        CHECK(SmoothThermalState::stepSmoothBand(1u, 730, false) == 0u);
        CHECK(SmoothThermalState::stepSmoothBand(1u, 829, false) == 1u);
        CHECK(SmoothThermalState::stepSmoothBand(1u, 830, false) == 2u);
        CHECK(SmoothThermalState::stepSmoothBand(2u, 791, false) == 2u);
        CHECK(SmoothThermalState::stepSmoothBand(2u, 790, false) == 1u);
        CHECK(SmoothThermalState::stepSmoothBand(2u, 899, false) == 2u);
        CHECK(SmoothThermalState::stepSmoothBand(2u, 900, false) == 3u);
        CHECK(SmoothThermalState::stepSmoothBand(3u, 861, false) == 3u);
        CHECK(SmoothThermalState::stepSmoothBand(3u, 860, false) == 2u);
        CHECK(eq(SmoothThermalState::capsForBand(1u), 58u, 70u, 72u));
        CHECK(eq(SmoothThermalState::capsForBand(2u), 58u, 48u, 53u));
        CHECK(eq(SmoothThermalState::capsForBand(3u), 43u, 37u, 30u));

        // (b) Performance burst thresholds (92/96/100 C smooth, 94/100/105 C hard CPU) enter/exit cleanly.
        static_assert(kPerfWarmSocEnter == 940 && kPerfWarmSocExit == 860);
        static_assert(kPerfHotSocEnter == 1000 && kPerfHotSocExit == 930);
        static_assert(kPerfEmergSocEnter == 1050 && kPerfEmergSocExit == 980);
        static_assert(kSmoothPerfB1Enter == 920 && kSmoothPerfB1Exit == 880);
        static_assert(kSmoothPerfB2Enter == 960 && kSmoothPerfB2Exit == 920);
        static_assert(kSmoothPerfB3Enter == 1000 && kSmoothPerfB3Exit == 960);
        CHECK(SmoothThermalState::stepSmoothBand(0u, 919, true) == 0u);
        CHECK(SmoothThermalState::stepSmoothBand(0u, 920, true) == 1u);
        CHECK(SmoothThermalState::stepSmoothBand(1u, 881, true) == 1u);
        CHECK(SmoothThermalState::stepSmoothBand(1u, 880, true) == 0u);
        CHECK(SmoothThermalState::stepSmoothBand(1u, 959, true) == 1u);
        CHECK(SmoothThermalState::stepSmoothBand(1u, 960, true) == 2u);
        CHECK(SmoothThermalState::stepSmoothBand(2u, 921, true) == 2u);
        CHECK(SmoothThermalState::stepSmoothBand(2u, 920, true) == 1u);
        CHECK(SmoothThermalState::stepSmoothBand(2u, 999, true) == 2u);
        CHECK(SmoothThermalState::stepSmoothBand(2u, 1000, true) == 3u);
        CHECK(SmoothThermalState::stepSmoothBand(3u, 961, true) == 3u);
        CHECK(SmoothThermalState::stepSmoothBand(3u, 960, true) == 2u);
        CHECK(eq(SmoothThermalState::capsForBand(0u, true), 100u, 100u, 100u));
        CHECK(eq(SmoothThermalState::capsForBand(1u, true), 75u, 80u, 85u));
        CHECK(eq(SmoothThermalState::capsForBand(2u, true), 60u, 60u, 65u));
        CHECK(eq(SmoothThermalState::capsForBand(3u, true), 43u, 37u, 30u));

        // End-to-end Performance progression + single-step cooldown.
        // 91.5 C stays full uncapped; 92..93.9 C stays stage=0 Band 1 (75/80/85);
        // 94.0 C enters Warm (stage=1), 96.0 C Band 2, 100.0 C Hot (stage=2) & Band 3,
        // while cool GPU (< 94 C) stays UNCAPPED (gpuCapLevel=0) across CPU Warm & Hot!
        ThermalGuardState hard{};
        SmoothThermalState smooth{};
        auto hd = hard.update(mk(915, 650), 100u, true);
        auto caps = smooth.update(mk(915, 650), hd, true);
        CHECK(smooth.band == 0u && hd.stage == 0u && hd.gpuCapLevel == 0u && eq(caps, 100u, 100u, 100u));

        hd = hard.update(mk(920, 660), 100u, true);
        caps = smooth.update(mk(920, 660), hd, true);
        CHECK(smooth.band == 1u && hd.stage == 0u && hd.gpuCapLevel == 0u && eq(caps, 75u, 80u, 85u));

        hd = hard.update(mk(939, 680), 100u, true);
        caps = smooth.update(mk(939, 680), hd, true);
        CHECK(smooth.band == 1u && hd.stage == 0u && hd.gpuCapLevel == 0u && eq(caps, 75u, 80u, 85u));

        hd = hard.update(mk(940, 690), 100u, true);
        caps = smooth.update(mk(940, 690), hd, true);
        CHECK(smooth.band == 1u && hd.stage == 1u && hd.cpuPct == kWarmCpuCapPct && hd.gpuCapLevel == 0u &&
              eq(caps, 75u, 75u, 75u));

        hd = hard.update(mk(960, 700), 100u, true);
        caps = smooth.update(mk(960, 700), hd, true);
        CHECK(smooth.band == 2u && hd.stage == 1u && hd.cpuPct == kWarmCpuCapPct && hd.gpuCapLevel == 0u &&
              eq(caps, 60u, 60u, 65u));

        hd = hard.update(mk(1000, 720), 100u, true);
        caps = smooth.update(mk(1000, 720), hd, true);
        CHECK(smooth.band == 3u && hd.stage == 2u && hd.cpuPct == kHotCpuCapPct && hd.gpuCapLevel == 0u &&
              eq(caps, 40u, 37u, 30u));

        // Cooldown exits Performance Hot at <= 93.0 C and Warm at <= 86.0 C.
        hd = hard.update(mk(931, 700), 100u, true);
        CHECK(hd.stage == 2u && hd.gpuCapLevel == 0u);
        hd = hard.update(mk(930, 700), 100u, true);
        CHECK(hd.stage == 1u && hd.gpuCapLevel == 0u);
        hd = hard.update(mk(861, 680), 100u, true);
        CHECK(hd.stage == 1u && hd.gpuCapLevel == 0u);

        // Single-step cooldown under Performance mode (3 -> 2 -> 1 -> 0 at 75.0 C).
        hd = hard.update(mk(750, 600), 100u, true);
        caps = smooth.update(mk(750, 600), hd, true);
        CHECK(hd.stage == 0u && smooth.band == 2u && eq(caps, 60u, 60u, 65u));
        hd = hard.update(mk(750, 600), 100u, true);
        caps = smooth.update(mk(750, 600), hd, true);
        CHECK(smooth.band == 1u && eq(caps, 75u, 80u, 85u));
        hd = hard.update(mk(750, 600), 100u, true);
        caps = smooth.update(mk(750, 600), hd, true);
        CHECK(smooth.band == 0u && eq(caps, 100u, 100u, 100u));

        // (c) Dropping from Performance back to Balanced immediately enforces tighter thresholds & caps.
        // 82.0 C: Perf band 0 (100/100/100) -> Balanced band 1 (58/70/72).
        hard = {};
        smooth = {};
        hd = hard.update(mk(820, 650), 100u, true);
        caps = smooth.update(mk(820, 650), hd, true);
        CHECK(smooth.band == 0u && eq(caps, 100u, 100u, 100u));
        hd = hard.update(mk(820, 650), 100u, false);
        caps = smooth.update(mk(820, 650), hd, false);
        CHECK(smooth.band == 1u && eq(caps, 58u, 70u, 72u));

        // 85.0 C: Perf band 0 (100/100/100) -> Balanced band 2 (58/48/53).
        hard = {};
        smooth = {};
        hd = hard.update(mk(850, 650), 100u, true);
        caps = smooth.update(mk(850, 650), hd, true);
        CHECK(smooth.band == 0u && eq(caps, 100u, 100u, 100u));
        hd = hard.update(mk(850, 650), 100u, false);
        caps = smooth.update(mk(850, 650), hd, false);
        CHECK(smooth.band == 2u && eq(caps, 58u, 48u, 53u));

        // 92.5 C: Perf band 1 (stage=0, 75/80/85) -> Balanced Warm stage=1 & band 3 (43/37/30).
        hard = {};
        smooth = {};
        hd = hard.update(mk(925, 700), 100u, true);
        caps = smooth.update(mk(925, 700), hd, true);
        CHECK(hd.stage == 0u && smooth.band == 1u && eq(caps, 75u, 80u, 85u));
        hd = hard.update(mk(925, 700), 100u, false);
        caps = smooth.update(mk(925, 700), hd, false);
        CHECK(hd.stage == 1u && smooth.band == 3u && eq(caps, 43u, 37u, 30u));

        // 81.0 C while in Perf band 1 (92.0 C -> 75/80/85) -> Balanced stays band 1 with tighter caps (58/70/72).
        hard = {};
        smooth = {};
        hd = hard.update(mk(920, 650), 100u, true);
        caps = smooth.update(mk(920, 650), hd, true);
        CHECK(smooth.band == 1u && eq(caps, 75u, 80u, 85u));
        hd = hard.update(mk(810, 650), 100u, false);
        caps = smooth.update(mk(810, 650), hd, false);
        CHECK(smooth.band == 1u && eq(caps, 58u, 70u, 72u));

        // Sensor-absent tick when switching from Performance to Balanced still drops caps immediately.
        hard = {};
        smooth = {};
        hd = hard.update(mk(920, 650), 100u, true);
        caps = smooth.update(mk(920, 650), hd, true);
        CHECK(smooth.band == 1u && eq(caps, 75u, 80u, 85u));
        ThermalSample empty{};
        caps = smooth.update(empty, hd, false);
        CHECK(smooth.band == 1u && eq(caps, 58u, 70u, 72u));

        // (d) Hard ThermalGuardState limits ALWAYS override Performance burst window.
        // GPU triggers Performance Warm (92.0 C) while CPU is 92.0 C (Perf band 1 -> {75,80,85}, cpuStage=0) -> CPU hard cap stays 100%, GPU Warm (10).
        hard = {};
        smooth = {};
        hd = hard.update(mk(920, 920), 100u, true);
        caps = smooth.update(mk(920, 920), hd, true);
        CHECK(hd.stage == 1u && hd.cpuStage == 0u && hd.cpuPct == 100u && hd.gpuCapLevel == kPerfWarmGpuCapLevel &&
              eq(caps, 75u, 80u, 85u));

        // SoC hits Performance Warm (94.0 C) with cool GPU -> stage 1 + band 1 clamped to {75,75,75}, GPU uncapped!
        hard = {};
        smooth = {};
        hd = hard.update(mk(940, 700), 100u, true);
        caps = smooth.update(mk(940, 700), hd, true);
        CHECK(hd.stage == 1u && hd.cpuPct == kWarmCpuCapPct && hd.gpuCapLevel == 0u && eq(caps, 75u, 75u, 75u));

        // GPU hits Performance Hot (96.0 C) while CPU is 96.0 C (Perf Warm cpuStage=1, Perf band 2 -> {60,60,65}) -> CPU hard cap stays 75%, GPU Hot (7 = 835 MHz NOM_L1).
        hard = {};
        smooth = {};
        hd = hard.update(mk(960, 960), 100u, true);
        caps = smooth.update(mk(960, 960), hd, true);
        CHECK(hd.stage == 2u && hd.cpuStage == 1u && hd.cpuPct == kWarmCpuCapPct && hd.gpuCapLevel == kPerfHotGpuCapLevel &&
              eq(caps, 60u, 60u, 65u));

        // SoC hits Performance Hot (100.0 C) with cool GPU -> stage 2 + band 3 clamped to 40/37/30, GPU UNCAPPED (0)!
        hard = {};
        smooth = {};
        hd = hard.update(mk(1000, 720), 100u, true);
        caps = smooth.update(mk(1000, 720), hd, true);
        CHECK(hd.stage == 2u && hd.cpuPct == kHotCpuCapPct && hd.gpuCapLevel == 0u && eq(caps, 40u, 37u, 30u));

        // SoC 104.9 C in Performance stays stage 2 (Emergency is 105.0 C, 10 C margin below 115 C HW TSENS reset).
        hd = hard.update(mk(1049, 720), 100u, true);
        caps = smooth.update(mk(1049, 720), hd, true);
        CHECK(hd.stage == 2u && hd.cpuPct == kHotCpuCapPct && hd.gpuCapLevel == 0u && eq(caps, 40u, 37u, 30u));

        // SoC hits Performance Emergency (105.0 C) -> forced to 1/1/1 AND GPU Emergency (1); holds at 98.5 C, exits to Hot at 98.0 C.
        hd = hard.update(mk(1050, 720), 100u, true);
        caps = smooth.update(mk(1050, 720), hd, true);
        CHECK(hd.stage == 3u && hd.cpuPct == kEmergCpuPct && hd.gpuCapLevel == kEmergGpuCapLevel && eq(caps, 1u, 1u, 1u));
        hd = hard.update(mk(985, 720), 100u, true);
        CHECK(hd.stage == 3u && hd.gpuCapLevel == kEmergGpuCapLevel);
        hd = hard.update(mk(980, 720), 100u, true);
        CHECK(hd.stage == 2u && hd.gpuCapLevel == 0u);

        // GPU hits Performance Emergency (101.0 C) while SoC is cool (60.0 C) in Perf mode -> forced to 1/1/1 & GPU=1.
        hard = {};
        smooth = {};
        hd = hard.update(mk(600, 1010), 100u, true);
        caps = smooth.update(mk(600, 1010), hd, true);
        CHECK(hd.stage == 3u && hd.cpuPct == kEmergCpuPct && hd.gpuCapLevel == kEmergGpuCapLevel &&
              eq(caps, 1u, 1u, 1u));
    }

    // 20. Anti-oscillation 15 ms spike debounce + minimum dwell (eliminates CPU & GPU 15 ms thrashing)
    {
        auto eq = [](const CpuEpssTargets &a, uint32_t p0, uint32_t p1, uint32_t p2) {
            return a.pct[0] == p0 && a.pct[1] == p1 && a.pct[2] == p2;
        };
        auto mk = [](int32_t soc, int32_t gpu) {
            ThermalSample s{};
            s.socMaxDeci = soc;
            s.cpuMaxDeci = soc;
            s.gpuMaxDeci = gpu;
            s.validCount = 35;
            return s;
        };

        ThermalGuardState hard{};
        SmoothThermalState smooth{};

        // Establish steady Warm stage=1, Perf band=2 via sustained 96.5 C (3 samples @ 15 ms = 30 ms).
        for (uint64_t t = 0; t <= 30; t += 15) {
            auto hd = hard.update(mk(965, 720), 100u, true, t);
            smooth.update(mk(965, 720), hd, true, t);
        }
        CHECK(hard.stage == 1u && smooth.band == 2u && !hard.hasPendingUp() && !smooth.hasPendingUp());

        // Reproduce 15 ms flip-flop across Hot/Band 3 boundary (100.1 C <-> 92.5 C) for 20 cycles.
        // Single-sample spikes MUST NOT thrash stage 1 <-> 2 or band 2 <-> 3!
        for (unsigned i = 0; i < 20u; ++i) {
            const uint64_t tSpike = 100ull + uint64_t(i) * 30ull;
            const uint64_t tDip = tSpike + 15ull;
            auto hd1 = hard.update(mk(1001, 720), 100u, true, tSpike);
            auto c1 = smooth.update(mk(1001, 720), hd1, true, tSpike);
            CHECK(hd1.stage == 1u && smooth.band == 2u && hd1.gpuCapLevel == 0u && eq(c1, 60u, 60u, 65u));
            CHECK(hard.hasPendingUp() && smooth.hasPendingUp());

            auto hd2 = hard.update(mk(925, 720), 100u, true, tDip);
            auto c2 = smooth.update(mk(925, 720), hd2, true, tDip);
            CHECK(hd2.stage == 1u && smooth.band == 2u && hd2.gpuCapLevel == 0u && eq(c2, 60u, 60u, 65u));
            CHECK(!hard.hasPendingUp() && !smooth.hasPendingUp());
        }

        // Real sustained 100.1 C (3 consecutive 15 ms samples) cleanly enters stage=2, band=3,
        // AND keeps cool GPU (72.0 C) UNCAPPED (gpuCapLevel == 0)!
        uint64_t t = 1000ull;
        auto hd = hard.update(mk(1001, 720), 100u, true, t);
        smooth.update(mk(1001, 720), hd, true, t);
        CHECK(hd.stage == 1u && smooth.band == 2u && hd.gpuCapLevel == 0u);
        t += 15ull;
        hd = hard.update(mk(1001, 720), 100u, true, t);
        smooth.update(mk(1001, 720), hd, true, t);
        CHECK(hd.stage == 1u && smooth.band == 2u && hd.gpuCapLevel == 0u);
        t += 15ull; // t = 1030
        hd = hard.update(mk(1001, 720), 100u, true, t);
        auto caps = smooth.update(mk(1001, 720), hd, true, t);
        CHECK(hd.stage == 2u && smooth.band == 3u && hd.gpuCapLevel == 0u && eq(caps, 40u, 37u, 30u));

        // Brief 15 ms dip to 92.5 C after entering stage=2 MUST hold stage=2/band=3 during dwell!
        hd = hard.update(mk(925, 720), 100u, true, 1045ull);
        caps = smooth.update(mk(925, 720), hd, true, 1045ull);
        CHECK(hd.stage == 2u && smooth.band == 3u);
        // Bounce back to 100.1 C resets cooldown timer and stays stable at stage=2/band=3.
        hd = hard.update(mk(1001, 720), 100u, true, 1060ull);
        caps = smooth.update(mk(1001, 720), hd, true, 1060ull);
        CHECK(hd.stage == 2u && smooth.band == 3u);

        // Sustained cooldown at 92.5 C: holds until >= 500 ms dwell (1530) AND >= 300 ms continuous cool.
        hd = hard.update(mk(925, 720), 100u, true, 1200ull);
        smooth.update(mk(925, 720), hd, true, 1200ull);
        CHECK(hd.stage == 2u && smooth.band == 3u);
        hd = hard.update(mk(925, 720), 100u, true, 1500ull); // cool=300ms, dwell=470ms < 500ms
        smooth.update(mk(925, 720), hd, true, 1500ull);
        CHECK(hd.stage == 2u && smooth.band == 3u);
        hd = hard.update(mk(925, 720), 100u, true, 1530ull); // cool=330ms >= 300ms, dwell=500ms >= 500ms
        caps = smooth.update(mk(925, 720), hd, true, 1530ull);
        CHECK(hd.stage == 1u && smooth.band == 2u && hd.gpuCapLevel == 0u && eq(caps, 60u, 60u, 65u));

        // Performance Emergency (105.0 C SoC or 105.0 C GPU) ALWAYS escalates immediately on sample 1!
        ThermalGuardState emergHard{};
        SmoothThermalState emergSmooth{};
        hd = emergHard.update(mk(1050, 700), 100u, true, 2000ull);
        caps = emergSmooth.update(mk(1050, 700), hd, true, 2000ull);
        CHECK(hd.stage == 3u && hd.cpuPct == kEmergCpuPct && hd.gpuCapLevel == kEmergGpuCapLevel && eq(caps, 1u, 1u, 1u));

        // Switching Performance -> Balanced at 92.5 C SoC immediately enforces Balanced Warm (stage=1) in timed mode!
        ThermalGuardState swCpu{};
        hd = swCpu.update(mk(925, 700), 100u, true, 3000ull);
        CHECK(hd.stage == 0u);
        hd = swCpu.update(mk(925, 700), 100u, false, 3015ull);
        CHECK(hd.stage == 1u && hd.cpuPct == kWarmCpuCapPct && hd.gpuCapLevel == 0u);
    }

    // 21. Profile::Performance GPU thresholds (Warm 92/86 C -> L10 1000 MHz, Hot 96/91 C -> L7 835 MHz NOM_L1,
    //     Emerg 101/95 C -> L1 255 MHz, 14 C below SM8635 115 C HW TSENS reset), clean decoupling from CPU
    //     Warm/Hot, single-sample small-delta debounce, and rapid dT/dt (+8 C, >= 88 C) burst protection.
    testPerfGpuLadder();

    // 22. Decoupled GPU->CPU thermal policy (P0-1), emergency backstops, invalid-CPU fallback, cpuCouple rollback.
    testGpuCpuDecouple();

    if (gFails) {
        std::fprintf(stderr, "muyu_thermal_host: %d failure(s)\n", gFails);
        return 1;
    }
    std::printf("muyu_thermal_host: ALL PASSED\n");
    return 0;
}

static __attribute__((noinline)) void testPerfGpuLadder() {
    {
        auto mk = [](int32_t soc, int32_t gpu) {
            ThermalSample s{};
            s.socMaxDeci = soc;
            s.cpuMaxDeci = soc;
            s.gpuMaxDeci = gpu;
            s.validCount = 35;
            return s;
        };

        // Compile-time safety & monotonicity invariants (SM8635 HW TSENS Stage-3 cold reset is 115.0 C).
        static_assert(kPerfWarmGpuEnter == 920 && kPerfWarmGpuExit == 860);
        static_assert(kPerfHotGpuEnter == 960 && kPerfHotGpuExit == 910);
        static_assert(kPerfEmergGpuEnter == 1010 && kPerfEmergGpuExit == 950);
        static_assert(kPerfEmergGpuEnter <= 1010); // >= 14.0 C headroom below 115.0 C HW reset
        static_assert(kCriticalDeci - kPerfEmergGpuEnter >= 60); // >= 6.0 C below 107.0 C critical
        static_assert(kPerfWarmGpuExit < kPerfWarmGpuEnter);
        static_assert(kPerfHotGpuExit < kPerfHotGpuEnter);
        static_assert(kPerfEmergGpuExit < kPerfEmergGpuEnter);
        static_assert(kPerfWarmGpuEnter < kPerfHotGpuEnter && kPerfHotGpuEnter < kPerfEmergGpuEnter);
        static_assert(kPerfWarmGpuExit < kPerfHotGpuExit && kPerfHotGpuExit < kPerfEmergGpuExit);
        static_assert(kPerfHotGpuExit < kPerfWarmGpuEnter && kPerfEmergGpuExit < kPerfHotGpuEnter);
        static_assert(kPerfWarmGpuCapLevel == 10u && kPerfHotGpuCapLevel == 7u);
        static_assert(kPerfWarmGpuCapLevel > kPerfHotGpuCapLevel && kPerfHotGpuCapLevel > kEmergGpuCapLevel);
        static_assert(kWarmGpuEnter == 860 && kWarmGpuExit == 780);
        static_assert(kHotGpuEnter == 920 && kHotGpuExit == 850);
        static_assert(kEmergGpuEnter == 970 && kEmergGpuExit == 900);
        static_assert(kWarmGpuCapLevel == 7u && kHotGpuCapLevel == 4u && kEmergGpuCapLevel == 1u);
        static_assert(kPerfWarmGpuEnter >= kWarmGpuEnter && kPerfHotGpuEnter >= kHotGpuEnter &&
                      kPerfEmergGpuEnter >= kEmergGpuEnter);
        static_assert(kPerfWarmGpuCapLevel >= kWarmGpuCapLevel && kPerfHotGpuCapLevel >= kHotGpuCapLevel);

        // Direct gpuCapForStage ladder verification: Performance (10/7/1) vs Balanced (7/4/1).
        CHECK(ThermalGuardState::gpuCapForStage(0u, false) == 0u);
        CHECK(ThermalGuardState::gpuCapForStage(1u, false) == 7u);
        CHECK(ThermalGuardState::gpuCapForStage(2u, false) == 4u);
        CHECK(ThermalGuardState::gpuCapForStage(3u, false) == 1u);
        CHECK(ThermalGuardState::gpuCapForStage(0u, true) == 0u);
        CHECK(ThermalGuardState::gpuCapForStage(1u, true) == 10u);
        CHECK(ThermalGuardState::gpuCapForStage(2u, true) == 7u);
        CHECK(ThermalGuardState::gpuCapForStage(3u, true) == 1u);

        // In Balanced/Battery (perfProfile=false), 86/92/97 C GPU caps to 7 (835) / 4 (633) / 1 (255 MHz).
        ThermalGuardState bal{};
        auto dBal = bal.update(mk(880, 860), 100u, false);
        CHECK(dBal.stage == 1u && dBal.gpuCapLevel == kWarmGpuCapLevel);
        dBal = bal.update(mk(880, 920), 100u, false);
        CHECK(dBal.stage == 2u && dBal.gpuCapLevel == kHotGpuCapLevel);
        dBal = bal.update(mk(880, 970), 100u, false);
        CHECK(dBal.stage == 3u && dBal.gpuCapLevel == kEmergGpuCapLevel);

        // In Performance (perfProfile=true), 86.0 C .. 91.9 C GPU stays UNCAPPED (0),
        // even when CPU/SoC is Hot (100.0 C, cpuStage=2)!
        ThermalGuardState perf{};
        auto d = perf.update(mk(880, 860), 100u, true);
        CHECK(d.stage == 0u && d.cpuStage == 0u && d.gpuCapLevel == 0u);
        d = perf.update(mk(919, 919), 100u, true);
        CHECK(d.stage == 0u && d.cpuStage == 0u && d.gpuCapLevel == 0u);
        d = perf.update(mk(1000, 916), 100u, true); // CPU Hot 100 C, GPU 91.6 C -> GPU UNCAPPED!
        CHECK(d.stage == 2u && d.cpuStage == 2u && perf.cpuStage == 2u && perf.gpuStage == 0u && d.gpuCapLevel == 0u);
        d = perf.update(mk(940, 688), 100u, true);  // CPU Warm 94 C, GPU 68.8 C -> GPU UNCAPPED!
        CHECK(d.stage == 2u && d.cpuStage == 2u && perf.gpuStage == 0u && d.gpuCapLevel == 0u);

        // Reset and check exact Performance GPU Warm/Hot/Emergency boundaries (10/7/1) in untimed mode.
        perf = {};
        // 92.0 C enters Performance Warm GPU cap (10 = 1000 MHz); holds at 86.1 C; exits at 86.0 C.
        d = perf.update(mk(920, 920), 100u, true);
        CHECK(d.stage == 1u && d.gpuCapLevel == kPerfWarmGpuCapLevel);
        d = perf.update(mk(880, 861), 100u, true);
        CHECK(d.stage == 1u && d.gpuCapLevel == kPerfWarmGpuCapLevel);
        d = perf.update(mk(830, 860), 100u, true);
        CHECK(d.stage == 0u && d.gpuCapLevel == 0u);

        // 92.0..95.9 C stays Warm (10 = 1000 MHz); 96.0 C enters Performance Hot GPU cap (7 = 835 MHz NOM_L1).
        d = perf.update(mk(900, 945), 100u, true);
        CHECK(d.stage == 1u && d.gpuCapLevel == kPerfWarmGpuCapLevel);
        d = perf.update(mk(900, 959), 100u, true);
        CHECK(d.stage == 1u && d.gpuCapLevel == kPerfWarmGpuCapLevel);
        d = perf.update(mk(900, 960), 100u, true);
        CHECK(d.stage == 2u && d.gpuCapLevel == kPerfHotGpuCapLevel);
        // Holds Hot at 91.1 C; exits to Warm (10) at 91.0 C.
        d = perf.update(mk(900, 911), 100u, true);
        CHECK(d.stage == 2u && d.gpuCapLevel == kPerfHotGpuCapLevel);
        d = perf.update(mk(900, 910), 100u, true);
        CHECK(d.stage == 1u && d.gpuCapLevel == kPerfWarmGpuCapLevel);

        // 98.0 C and 100.9 C stay Hot (7 = 835 MHz); 101.0 C triggers Performance GPU Emergency (1 = 255 MHz);
        // holds at 95.1 C, exits to Hot (7) at 95.0 C.
        d = perf.update(mk(900, 980), 100u, true);
        CHECK(d.stage == 2u && d.gpuCapLevel == kPerfHotGpuCapLevel);
        d = perf.update(mk(900, 1009), 100u, true);
        CHECK(d.stage == 2u && d.gpuCapLevel == kPerfHotGpuCapLevel);
        d = perf.update(mk(600, 1010), 100u, true);
        CHECK(d.stage == 3u && d.gpuCapLevel == kEmergGpuCapLevel && d.cpuPct == kEmergCpuPct);
        d = perf.update(mk(600, 951), 100u, true);
        CHECK(d.stage == 3u && d.gpuCapLevel == kEmergGpuCapLevel);
        d = perf.update(mk(600, 950), 100u, true);
        CHECK(d.stage == 2u && d.gpuCapLevel == kPerfHotGpuCapLevel);

        // Smooth benchmark ramp through 72.0 -> 91.9 C (30 ms / 15 ms steps, small delta < +8 C) stays
        // completely uncapped (L11 = 1100 MHz, zero peak regression) and reports changed == false on steady samples.
        ThermalGuardState ramp{};
        uint64_t tRamp = 1000ull;
        for (int32_t g = 720; g <= 915; g += 15) {
            d = ramp.update(mk(850, g), 100u, true, tRamp);
            CHECK(d.stage == 0u && d.gpuCapLevel == 0u && !d.changed);
            tRamp += 30ull;
        }
        // Steady-state fast polling at 91.5 C causes ZERO state/cap transitions (zero ceiling/RPMh spam).
        for (int i = 0; i < 10; ++i) {
            d = ramp.update(mk(850, 915), 100u, true, tRamp);
            CHECK(d.stage == 0u && d.gpuCapLevel == 0u && !d.changed);
            tRamp += 15ull;
        }

        // Small single-sample transient GPU fluctuation (< +8.0 C) across 92.0 / 96.0 C is debounced.
        ThermalGuardState gpuTimed{};
        d = gpuTimed.update(mk(900, 900), 100u, true, 1000ull);
        CHECK(d.stage == 0u && d.gpuCapLevel == 0u);
        d = gpuTimed.update(mk(935, 935), 100u, true, 1015ull); // +3.5 C < +8.0 C -> debounced
        CHECK(d.stage == 0u && d.gpuCapLevel == 0u && gpuTimed.gpuDebounce.hasPendingUp());
        d = gpuTimed.update(mk(905, 905), 100u, true, 1030ull);
        CHECK(d.stage == 0u && d.gpuCapLevel == 0u && !gpuTimed.gpuDebounce.hasPendingUp());

        d = gpuTimed.update(mk(970, 970), 100u, true, 1045ull); // +6.5 C < +8.0 C -> debounced
        CHECK(d.stage == 0u && d.gpuCapLevel == 0u && gpuTimed.gpuDebounce.hasPendingUp());
        d = gpuTimed.update(mk(905, 905), 100u, true, 1060ull);
        CHECK(d.stage == 0u && d.gpuCapLevel == 0u && !gpuTimed.gpuDebounce.hasPendingUp());

        // Sustained 3 consecutive 15 ms GPU polls >= 96.0 C cleanly enters Hot (gpuCapLevel=7, 835 MHz NOM_L1).
        d = gpuTimed.update(mk(965, 965), 100u, true, 2000ull);
        CHECK(d.gpuCapLevel == 0u);
        d = gpuTimed.update(mk(975, 975), 100u, true, 2015ull);
        CHECK(d.gpuCapLevel == 0u);
        d = gpuTimed.update(mk(985, 985), 100u, true, 2030ull);
        CHECK(d.stage == 2u && gpuTimed.gpuStage == 2u && d.gpuCapLevel == kPerfHotGpuCapLevel && d.changed);
        d = gpuTimed.update(mk(990, 990), 100u, true, 2045ull);
        CHECK(d.stage == 2u && gpuTimed.gpuStage == 2u && d.gpuCapLevel == kPerfHotGpuCapLevel && !d.changed);

        // Rapid dT/dt burst protection: sharp >= +8.0 C single-sample jump landing >= 88.0 C
        // immediately engages Stage 1 (88..95.9 C -> L10 1000 MHz) or Stage 2 (>= 96 C -> L7 835 MHz)
        // on sample 1 (0 ms debounce) so a heat-soaked 758 GFLOPS burst can NEVER overshoot 105 C!
        ThermalGuardState burst1{};
        d = burst1.update(mk(650, 650), 100u, true, 1000ull);
        CHECK(d.stage == 0u && d.gpuCapLevel == 0u);
        d = burst1.update(mk(890, 890), 100u, true, 1500ull); // +24.0 C jump in 500 ms -> immediate Stage 1 (L10)
        CHECK(d.stage == 1u && burst1.gpuStage == 1u && d.gpuCapLevel == kPerfWarmGpuCapLevel && d.changed);
        d = burst1.update(mk(975, 975), 100u, true, 1515ull); // +8.5 C jump -> immediate Stage 2 (L7)
        CHECK(d.stage == 2u && burst1.gpuStage == 2u && d.gpuCapLevel == kPerfHotGpuCapLevel && d.changed);

        ThermalGuardState burst2{};
        d = burst2.update(mk(650, 650), 100u, true, 2000ull);
        CHECK(d.stage == 0u && d.gpuCapLevel == 0u);
        d = burst2.update(mk(970, 970), 100u, true, 2500ull); // +32.0 C shock -> direct Stage 2 (L7 835 MHz)
        CHECK(d.stage == 2u && burst2.gpuStage == 2u && d.gpuCapLevel == kPerfHotGpuCapLevel && d.changed);

        // A large gap (> 1000 ms, e.g. suspend/resume) does NOT falsely trigger dT/dt burst.
        ThermalGuardState gapGuard{};
        d = gapGuard.update(mk(500, 500), 100u, true, 1000ull);
        CHECK(d.stage == 0u && d.gpuCapLevel == 0u);
        d = gapGuard.update(mk(890, 890), 100u, true, 3000ull); // 2000 ms gap -> normal check, < 92 C stays stage 0
        CHECK(d.stage == 0u && d.gpuCapLevel == 0u);

        // True >= 101.0 C GPU Emergency ALWAYS escalates immediately on sample 1 (0 ms delay) in timed mode!
        ThermalGuardState gpuEmergTimed{};
        d = gpuEmergTimed.update(mk(700, 1010), 100u, true, 3000ull);
        CHECK(d.stage == 3u && d.gpuCapLevel == kEmergGpuCapLevel && d.cpuPct == kEmergCpuPct);

        // Sustained CPU Hot (cpuStage == 2 at >= 100.0 C) escalates to Emergency (>= 105.0 C)
        // with ZERO debounce on sample 1 in timed mode (protecting against 115 C HW TSENS reset).
        ThermalGuardState cpuEmergTimed{};
        d = cpuEmergTimed.update(mk(1010, 700), 100u, true, 4000ull);
        CHECK(d.cpuStage == 0u);
        d = cpuEmergTimed.update(mk(1010, 700), 100u, true, 4015ull);
        CHECK(d.cpuStage == 0u);
        d = cpuEmergTimed.update(mk(1010, 700), 100u, true, 4030ull);
        CHECK(d.cpuStage == 2u && d.stage == 2u && d.gpuCapLevel == 0u);
        d = cpuEmergTimed.update(mk(1050, 700), 100u, true, 4045ull);
        CHECK(d.cpuStage == 3u && d.stage == 3u && d.cpuPct == kEmergCpuPct &&
              d.gpuCapLevel == kEmergGpuCapLevel && d.changed);

        // Switching Performance -> Balanced immediately tightens GPU cap (even when gpuStage stays 1 or 2!).
        ThermalGuardState sw{};
        d = sw.update(mk(850, 880), 100u, true, 1000ull);
        CHECK(d.stage == 0u && d.gpuCapLevel == 0u);
        d = sw.update(mk(850, 880), 100u, false, 1015ull);
        CHECK(d.stage == 1u && d.gpuCapLevel == kWarmGpuCapLevel && d.changed);

        ThermalGuardState swWarm{};
        d = swWarm.update(mk(850, 925), 100u, true);
        CHECK(d.stage == 1u && d.gpuCapLevel == kPerfWarmGpuCapLevel);
        d = swWarm.update(mk(850, 910), 100u, false); // stays stage 1, but Balanced tightens 10 -> 7!
        CHECK(d.stage == 1u && d.gpuCapLevel == kWarmGpuCapLevel && d.changed);

        ThermalGuardState swHot{};
        d = swHot.update(mk(850, 965), 100u, true);
        CHECK(d.stage == 2u && d.gpuCapLevel == kPerfHotGpuCapLevel);
        d = swHot.update(mk(850, 940), 100u, false); // stays stage 2, but Balanced tightens 7 -> 4!
        CHECK(d.stage == 2u && d.gpuCapLevel == kHotGpuCapLevel && d.changed);

        // Unreadable sensor fallback in Performance mode still drops to conservative L7 (835 MHz).
        ThermalGuardState unr{};
        ThermalSample empty{};
        for (int i = 0; i < 3; ++i) d = unr.update(empty, 100u, true);
        CHECK(d.unreadableFallback && d.stage == 1u && d.gpuCapLevel == kWarmGpuCapLevel);
    }
}

static __attribute__((noinline)) void testGpuCpuDecouple() {
    auto eq = [](const CpuEpssTargets &a, uint32_t p0, uint32_t p1, uint32_t p2) {
        return a.pct[0] == p0 && a.pct[1] == p1 && a.pct[2] == p2;
    };
    auto mkSplit = [](int32_t cpu, int32_t gpu, int32_t soc) {
        ThermalSample s{};
        s.cpuMaxDeci = cpu;
        s.gpuMaxDeci = gpu;
        s.socMaxDeci = soc;
        s.validCount = 35;
        return s;
    };

    // GPU 97.0 C + CPU 72.0 C in Performance mode: GPU capped to Hot L7 (835 MHz), CPU stays 100% / band 0.
    {
        ThermalGuardState hard{};
        SmoothThermalState smooth{};
        const auto s = mkSplit(720, 970, 970);
        auto hd = hard.update(s, 100u, true);
        auto caps = smooth.update(s, hd, true);
        CHECK(hd.stage == 2u && hd.cpuStage == 0u && hard.gpuStage == 2u);
        CHECK(hd.cpuPct == 100u && hd.gpuCapLevel == kPerfHotGpuCapLevel && hd.changed);
        CHECK(smooth.band == 0u && eq(caps, 100u, 100u, 100u));
        // Perf->Bal cutback helper uses CPU temp, not GPU socMaxDeci.
        CHECK(SmoothThermalState::stepSmoothBand(smooth.band, cpuDomainTempDeci(s), false) == 0u);

        // If CPU independently climbs to Warm (94.0 C) while GPU is already Hot (stage stays 2),
        // d.changed must fire because effective CPU cap changed 100 -> 75.
        const auto sCpuWarm = mkSplit(940, 970, 970);
        hd = hard.update(sCpuWarm, 100u, true);
        caps = smooth.update(sCpuWarm, hd, true);
        CHECK(hd.stage == 2u && hd.cpuStage == 1u && hd.cpuPct == kWarmCpuCapPct && hd.changed);
        CHECK(hd.gpuCapLevel == kPerfHotGpuCapLevel && eq(caps, 75u, 75u, 75u));
    }

    // (a) GPU 101.0 C Emergency + CPU 72.0 C triggers emergency CPU clamp; cooling GPU to 95.0 C releases CPU.
    {
        ThermalGuardState hard{};
        SmoothThermalState smooth{};
        const auto sEmerg = mkSplit(720, 1010, 1010);
        auto hd = hard.update(sEmerg, 100u, true);
        auto caps = smooth.update(sEmerg, hd, true);
        CHECK(hd.stage == 3u && hd.cpuStage == 0u && hard.gpuStage == 3u);
        CHECK(hd.cpuPct == kEmergCpuPct && hd.gpuCapLevel == kEmergGpuCapLevel && hd.changed);
        CHECK(eq(caps, kEmergCpuPct, kEmergCpuPct, kEmergCpuPct));

        const auto sCool = mkSplit(720, 950, 950);
        hd = hard.update(sCool, 100u, true);
        caps = smooth.update(sCool, hd, true);
        CHECK(hd.stage == 2u && hd.cpuStage == 0u && hard.gpuStage == 2u);
        CHECK(hd.cpuPct == 100u && hd.gpuCapLevel == kPerfHotGpuCapLevel && hd.changed);
        CHECK(smooth.band == 0u && eq(caps, 100u, 100u, 100u));
    }

    // (b) Whole-SoC emergency backstop: non-CPU/GPU hotspot >= 105.0 C clamps CPU & GPU with exit hysteresis.
    {
        ThermalGuardState hard{};
        SmoothThermalState smooth{};
        const auto sSocHot = mkSplit(720, 720, 1050);
        auto hd = hard.update(sSocHot, 100u, true);
        auto caps = smooth.update(sSocHot, hd, true);
        CHECK(hd.stage == 3u && hd.cpuStage == 3u && hd.cpuPct == kEmergCpuPct && hd.gpuCapLevel == kEmergGpuCapLevel);
        CHECK(eq(caps, kEmergCpuPct, kEmergCpuPct, kEmergCpuPct));

        // Exit hysteresis: 99.0 C (> kPerfEmergSocExit 98.0 C) keeps Emergency latched even though CPU/GPU are 72 C.
        const auto sHold = mkSplit(720, 720, 990);
        hd = hard.update(sHold, 100u, true);
        caps = smooth.update(sHold, hd, true);
        CHECK(hd.stage == 3u && hd.cpuStage == 3u && hd.cpuPct == kEmergCpuPct && hd.gpuCapLevel == kEmergGpuCapLevel);
        CHECK(eq(caps, kEmergCpuPct, kEmergCpuPct, kEmergCpuPct));

        // Cooldown to 98.0 C releases Emergency cleanly.
        const auto sExit = mkSplit(720, 720, 980);
        hd = hard.update(sExit, 100u, true);
        caps = smooth.update(sExit, hd, true);
        CHECK(hd.stage == 0u && hd.cpuStage == 0u && hd.cpuPct == 100u && hd.gpuCapLevel == 0u);
        CHECK(eq(caps, 100u, 100u, 100u));
    }

    // (c) All-CPU-invalid fallback: uses socMaxDeci when cpuMaxDeci is kTempInvalidDeci.
    {
        ThermalGuardState hard{};
        SmoothThermalState smooth{};
        const auto sNoCpu = mkSplit(kTempInvalidDeci, 600, 950);
        CHECK(cpuDomainTempDeci(sNoCpu) == 950);
        auto hd = hard.update(sNoCpu, 100u, true);
        auto caps = smooth.update(sNoCpu, hd, true);
        CHECK(hd.stage == 1u && hd.cpuStage == 1u && hd.cpuPct == kWarmCpuCapPct && hd.gpuCapLevel == 0u);
        CHECK(smooth.band == 1u && eq(caps, 75u, 75u, 75u));
        CHECK(SmoothThermalState::stepSmoothBand(0u, cpuDomainTempDeci(sNoCpu), false) == 3u);
    }

    // (d) Rollback mode (cpuCouple=true): restores legacy coupled GPU->CPU Warm/Hot throttling.
    {
        ThermalGuardState hard{};
        hard.cpuCouple = true;
        SmoothThermalState smooth{};
        smooth.cpuCouple = true;
        const auto s = mkSplit(720, 970, 970);
        auto hd = hard.update(s, 100u, true);
        auto caps = smooth.update(s, hd, true);
        CHECK(hd.stage == 2u && hd.cpuStage == 1u && hard.gpuStage == 2u);
        CHECK(hd.cpuPct == kHotCpuCapPct && hd.gpuCapLevel == kPerfHotGpuCapLevel);
        CHECK(smooth.band == 2u && eq(caps, 40u, 40u, 40u));
    }

    // Unreadable quorum fallback still clamps both CPU (75%) and GPU (7) when decoupled.
    {
        ThermalGuardState hard{};
        ThermalSample empty{};
        ThermalDecision hd{};
        for (int i = 0; i < 3; ++i) hd = hard.update(empty, 100u, true);
        CHECK(hd.unreadableFallback && hd.stage == 1u && hd.cpuStage == 1u);
        CHECK(hd.cpuPct == kWarmCpuCapPct && hd.gpuCapLevel == kWarmGpuCapLevel);
    }

    // Performance GPU thresholds match MuyuThermal boot log (92/96/101 C, not stale 93/97/102 C).
    static_assert(kPerfWarmGpuEnter == 920);
    static_assert(kPerfHotGpuEnter == 960);
    static_assert(kPerfEmergGpuEnter == 1010);
}
