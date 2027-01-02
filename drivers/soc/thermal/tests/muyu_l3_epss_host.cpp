// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests (ASan + UBSan) for SM8635 independent L3 EPSS scaling (MuyuL3Epss.h)
// and integration with MuyuThermal.cpp DarkParkPolicy.
#define MUYU_THERMAL_POLICY_HOST_TEST 1
#include "../MuyuThermal.cpp"

#include <cstdint>
#include <cstdio>
#include <cstring>

using namespace muyu_l3;
using namespace muyu_thermal;
using namespace muyu_thermal_policy;

static int gFails = 0;
#define CHECK(expr)                                                                 \
    do {                                                                            \
        if (!(expr)) {                                                              \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);    \
            ++gFails;                                                               \
        }                                                                           \
    } while (0)

struct FakeL3Mmio {
    uint32_t regs[kMapBytes / 4u] = {};
    uint32_t writeCount = 0u;
    uint32_t lastWriteOff = 0u;
    uint32_t lastWriteVal = 0u;

    uint32_t read32(uint32_t off) const {
        if (off >= kMapBytes || (off & 3u) != 0u) return 0xffffffffu;
        return regs[off / 4u];
    }

    void write32(uint32_t off, uint32_t val) {
        CHECK(off == kVoteOffset);
        if (off < kMapBytes && (off & 3u) == 0u) {
            regs[off / 4u] = val;
        }
        ++writeCount;
        lastWriteOff = off;
        lastWriteVal = val;
    }

    void loadStandardSm8635Lut(bool duplicateSentinel) {
        std::memset(regs, 0, sizeof(regs));
        // Representative 16-entry SM8635 L3 EPSS L_VAL table (307.2 MHz .. 2150.4 MHz)
        // with upper metadata bits on some entries to verify 0x3ff masking.
        static constexpr uint32_t kLvals[16] = {
            16u, 24u, 32u, 40u, 48u, 56u, 64u, 72u,
            80u, 86u, 92u, 96u, 100u, 104u, 108u, 112u,
        };
        for (uint32_t i = 0u; i < 16u; ++i) {
            const uint32_t meta = (i & 1u) ? 0x80000400u : 0x40000000u;
            regs[(kLutOffset / 4u) + i] = meta | kLvals[i];
        }
        if (duplicateSentinel) {
            for (uint32_t i = 16u; i < kMaxLutEntries; ++i) {
                regs[(kLutOffset / 4u) + i] = kLvals[15];
            }
        }
    }

    void loadLive11EntrySm8635Lut() {
        std::memset(regs, 0, sizeof(regs));
        // Live SM8635 11-entry L3 EPSS LUT (365 MHz .. 1594 MHz; idx 4 = 902 MHz, idx 10 = 1594 MHz).
        static constexpr uint32_t kLvals[11] = {
            19u, 25u, 32u, 40u, 47u, 53u, 60u, 65u, 70u, 77u, 83u,
        };
        for (uint32_t i = 0u; i < 11u; ++i) {
            regs[(kLutOffset / 4u) + i] = 0x40000000u | kLvals[i];
        }
        for (uint32_t i = 11u; i < kMaxLutEntries; ++i) {
            regs[(kLutOffset / 4u) + i] = kLvals[10];
        }
    }
};

static void testLutParsing() {
    // 1. Normal LUT with zero sentinel and upper metadata bits.
    {
        FakeL3Mmio hw{};
        hw.loadStandardSm8635Lut(false);
        const Lut lut = parseLut([&hw](uint32_t off) { return hw.read32(off); });
        CHECK(lut.valid);
        CHECK(lut.count == 16u);
        CHECK(lut.lval[0] == 16u && lut.freqKhz[0] == 307200u && lut.minMhz() == 307u);
        CHECK(lut.lval[15] == 112u && lut.freqKhz[15] == 2150400u && lut.maxMhz() == 2150u);
        CHECK(lut.freqMhzAt(0u) == 307u);
        CHECK(lut.freqMhzAt(15u) == 2150u);
        CHECK(lut.freqMhzAt(99u) == 2150u); // OOB clamps safely
    }

    // 2. Duplicate sentinel (Qualcomm EPSS standard table padding).
    {
        FakeL3Mmio hw{};
        hw.loadStandardSm8635Lut(true);
        const Lut lut = parseLut([&hw](uint32_t off) { return hw.read32(off); });
        CHECK(lut.valid);
        CHECK(lut.count == 16u);
        CHECK(lut.minKhz() == 307200u);
        CHECK(lut.maxKhz() == 2150400u);
    }

    // 3. Full 40-entry strictly monotonic LUT (boundary check).
    {
        uint32_t words[kMaxLutEntries] = {};
        for (uint32_t i = 0u; i < kMaxLutEntries; ++i) {
            words[i] = 16u + i * 2u; // 307.2 MHz .. 1804.8 MHz
        }
        const Lut lut = parseLutWords(words, kMaxLutEntries);
        CHECK(lut.valid);
        CHECK(lut.count == kMaxLutEntries);
        CHECK(lut.freqKhz[0] == 16u * kXoKhz);
        CHECK(lut.freqKhz[39] == (16u + 78u) * kXoKhz);
    }

    // 4. Empty LUT (all zeros) -> fail closed.
    {
        FakeL3Mmio hw{};
        Controller ctrl{};
        CHECK(!ctrl.init([&hw](uint32_t off) { return hw.read32(off); }));
        CHECK(!ctrl.ready());
        CHECK(ctrl.lut.count == 0u);
        CHECK(ctrl.currentMhz() == 0u && ctrl.maxMhz() == 0u);
        DemandInput in{};
        in.profile = Profile::Performance;
        CHECK(!ctrl.update(in, [&hw](uint32_t off, uint32_t val) { hw.write32(off, val); }));
        CHECK(!ctrl.parkForSleep([&hw](uint32_t off, uint32_t val) { hw.write32(off, val); }));
        CHECK(hw.writeCount == 0u);
    }

    // 5. Dead MMIO (0xffffffff) -> fail closed.
    {
        FakeL3Mmio hw{};
        for (auto &w : hw.regs) w = 0xffffffffu;
        const Lut lut = parseLut([&hw](uint32_t off) { return hw.read32(off); });
        CHECK(!lut.valid && lut.count == 0u);
    }

    // 6. Single-entry LUT (zero or duplicate after entry 0) -> fail closed.
    {
        const uint32_t singleZero[4] = {16u, 0u, 0u, 0u};
        const uint32_t singleDup[4] = {16u, 16u, 16u, 16u};
        CHECK(!parseLutWords(singleZero, 4u).valid);
        CHECK(!parseLutWords(singleDup, 4u).valid);
        CHECK(!parseLutWords(nullptr, 0u).valid);
    }

    // 7. Non-monotonic decreasing LUT -> fail closed.
    {
        const uint32_t nonMono[5] = {16u, 48u, 32u, 64u, 0u};
        const Lut lut = parseLutWords(nonMono, 5u);
        CHECK(!lut.valid && lut.count == 0u);
    }

    // 8. Implausible frequency (> 5 GHz, e.g. lval=0x3ff) -> fail closed.
    {
        const uint32_t bogus[4] = {16u, 32u, 0x3ffu, 0u};
        const Lut lut = parseLutWords(bogus, 4u);
        CHECK(!lut.valid && lut.count == 0u);
    }
}

static void testPerformanceMaxLockAndFastRamp() {
    FakeL3Mmio hw{};
    hw.loadStandardSm8635Lut(true);
    const Lut lut = parseLut([&hw](uint32_t off) { return hw.read32(off); });
    CHECK(lut.valid && lut.count == 16u);
    const uint32_t topIdx = lut.count - 1u;

    // 1. Performance profile is demand-driven: idle/light load (<25% busy, low DDR/GPU)
    //    drops to low/mid LUT instead of permanently locking to max frequency.
    {
        DemandInput in{};
        in.profile = Profile::Performance;
        in.hasBusyPct = true;
        CHECK(computeTargetIndex(lut, in) == 0u);

        // Light load (<25% busy, low DDR idx 1) stays in low/mid LUT.
        in.eBusyPct = 15u;
        in.pBusyPct = 10u;
        in.xBusyPct = 8u;
        in.pMaxBusyPct = 20u;
        in.hasDdrIdx = true;
        in.ddrIdx = 1u;
        in.ddrRatioPermille = ratioPermille(1u, 8u);
        CHECK(computeTargetIndex(lut, in) <= 4u);

        // Live 11-entry SM8635 LUT (365..1594 MHz): idle/light stays 365-768 MHz (idx 0..3),
        // active burst (P/X >= 40%, DDR >= 6, or GPU active) immediately ramps to 1594 MHz (idx 10).
        FakeL3Mmio hw11{};
        hw11.loadLive11EntrySm8635Lut();
        const Lut lut11 = parseLut([&hw11](uint32_t off) { return hw11.read32(off); });
        CHECK(lut11.valid && lut11.count == 11u);
        CHECK(lut11.minMhz() == 365u && lut11.freqMhzAt(4u) == 902u && lut11.maxMhz() == 1594u);

        DemandInput trueIdle11{};
        trueIdle11.profile = Profile::Performance;
        trueIdle11.hasBusyPct = true;
        trueIdle11.eBusyPct = 5u;
        trueIdle11.pBusyPct = 2u;
        trueIdle11.xBusyPct = 1u;
        trueIdle11.pMaxBusyPct = 3u;
        trueIdle11.hasDdrIdx = true;
        trueIdle11.ddrIdx = 0u;
        trueIdle11.ddrRatioPermille = 0u;
        const uint32_t trueIdleIdx = computeTargetIndex(lut11, trueIdle11);
        CHECK(trueIdleIdx == 0u && lut11.freqMhzAt(trueIdleIdx) == 365u);

        trueIdle11.eBusyPct = 10u;
        trueIdle11.pBusyPct = 8u;
        trueIdle11.xBusyPct = 5u;
        trueIdle11.pMaxBusyPct = 14u;
        const uint32_t quietIdleIdx = computeTargetIndex(lut11, trueIdle11);
        CHECK(quietIdleIdx <= 1u && lut11.freqMhzAt(quietIdleIdx) >= 365u && lut11.freqMhzAt(quietIdleIdx) <= 518u);

        DemandInput idle11{};
        idle11.profile = Profile::Performance;
        idle11.hasBusyPct = true;
        idle11.eBusyPct = 12u;
        idle11.pBusyPct = 8u;
        idle11.xBusyPct = 5u;
        idle11.pMaxBusyPct = 15u;
        idle11.hasDdrIdx = true;
        idle11.ddrIdx = 2u;
        idle11.ddrRatioPermille = ratioPermille(2u, 8u);
        const uint32_t lightIdx = computeTargetIndex(lut11, idle11);
        CHECK(lightIdx <= 3u && lut11.freqMhzAt(lightIdx) >= 365u && lut11.freqMhzAt(lightIdx) <= 768u);

        // Compositor-only light load still stays <= 768 MHz (idx 3).
        idle11.compositorBusy = true;
        const uint32_t compIdx = computeTargetIndex(lut11, idle11);
        CHECK(compIdx == 3u && lut11.freqMhzAt(compIdx) <= 768u);

        // Moderate load (30% P-busy) ramps smoothly into mid-high LUT before full burst.
        DemandInput mod11{};
        mod11.profile = Profile::Performance;
        mod11.hasBusyPct = true;
        mod11.pBusyPct = 30u;
        mod11.pMaxBusyPct = 30u;
        const uint32_t modIdx = computeTargetIndex(lut11, mod11);
        CHECK(modIdx >= 5u && modIdx < 10u);

        // E-cluster-only background load does not spike L3 to 1594 MHz.
        DemandInput eOnly11{};
        eOnly11.profile = Profile::Performance;
        eOnly11.hasBusyPct = true;
        eOnly11.eBusyPct = 80u;
        eOnly11.pBusyPct = 5u;
        eOnly11.xBusyPct = 2u;
        CHECK(computeTargetIndex(lut11, eOnly11) == 4u);

        // Burst triggers: pBusy >= 40%, xBusy >= 40%, single P-core >= 40%, DDR idx >= 6, or active GPU -> 1594 MHz!
        DemandInput burstP{};
        burstP.profile = Profile::Performance;
        burstP.hasBusyPct = true;
        burstP.pBusyPct = 40u;
        CHECK(computeTargetIndex(lut11, burstP) == 10u && lut11.freqMhzAt(10u) == 1594u);

        DemandInput burstX{};
        burstX.profile = Profile::Performance;
        burstX.hasBusyPct = true;
        burstX.xBusyPct = 40u;
        CHECK(computeTargetIndex(lut11, burstX) == 10u);

        DemandInput burstPMax{};
        burstPMax.profile = Profile::Performance;
        burstPMax.hasBusyPct = true;
        burstPMax.pBusyPct = 15u;
        burstPMax.pMaxBusyPct = 40u;
        CHECK(computeTargetIndex(lut11, burstPMax) == 10u);

        // Idle CPU (<25% busy) + high DDR idx>=6 or tiny gpu_kbps > 0 MUST NOT pin L3 to 1594 MHz!
        DemandInput idleDdrPin{};
        idleDdrPin.profile = Profile::Performance;
        idleDdrPin.hasBusyPct = true;
        idleDdrPin.eBusyPct = 5u;
        idleDdrPin.pBusyPct = 2u;
        idleDdrPin.xBusyPct = 1u;
        idleDdrPin.hasDdrIdx = true;
        idleDdrPin.ddrIdx = 6u;
        idleDdrPin.ddrRatioPermille = ratioPermille(6u, 8u);
        CHECK(computeTargetIndex(lut11, idleDdrPin) == 0u && lut11.freqMhzAt(0u) == 365u);

        DemandInput idleTinyGpu{};
        idleTinyGpu.profile = Profile::Performance;
        idleTinyGpu.hasBusyPct = true;
        idleTinyGpu.eBusyPct = 10u;
        idleTinyGpu.pBusyPct = 8u;
        idleTinyGpu.xBusyPct = 5u;
        idleTinyGpu.gpuActive = true;
        idleTinyGpu.gpuBoostPermille = 100u; // < 250 (25%)
        CHECK(computeTargetIndex(lut11, idleTinyGpu) <= 2u);

        // Active CPU (>= 25% busy) with DDR idx >= 6 OR heavy GPU (>= 25% boost) ramps to 1594 MHz!
        DemandInput burstDdr{};
        burstDdr.profile = Profile::Performance;
        burstDdr.hasBusyPct = true;
        burstDdr.pBusyPct = 25u;
        burstDdr.hasDdrIdx = true;
        burstDdr.ddrIdx = 6u;
        burstDdr.ddrRatioPermille = ratioPermille(6u, 8u);
        CHECK(computeTargetIndex(lut11, burstDdr) == 10u);

        DemandInput burstGpu{};
        burstGpu.profile = Profile::Performance;
        burstGpu.hasBusyPct = true;
        burstGpu.gpuActive = true;
        burstGpu.gpuBoostPermille = 250u;
        CHECK(computeTargetIndex(lut11, burstGpu) == 10u);

        // Thermal tapering under Performance burst:
        // SmoothBand=1 keeps L3 uncapped (100% -> 1594 MHz); stage=1/band=2 -> idx 6 (65%);
        // stage=2 / band=3 -> idx 4 (40%, 902 MHz).
        burstP.smoothBand = 1u;
        CHECK(computeTargetIndex(lut11, burstP) == 10u && lut11.freqMhzAt(10u) == 1594u);
        burstP.smoothBand = 2u;
        CHECK(computeTargetIndex(lut11, burstP) == 6u);
        burstP.smoothBand = 0u;
        burstP.thermalStage = 1u;
        CHECK(computeTargetIndex(lut11, burstP) == 6u);
        burstP.thermalStage = 2u;
        burstP.smoothBand = 3u;
        CHECK(computeTargetIndex(lut11, burstP) == 4u && lut11.freqMhzAt(4u) == 902u);
    }

    // 2. Balanced/Battery: single-core latency bench on Prime-X4 ramps immediately to top LUT.
    {
        DemandInput in{};
        in.profile = Profile::Balanced;
        in.hasBusyPct = true;
        in.xBusyPct = 95u;
        CHECK(computeTargetIndex(lut, in) == topIdx);

        in.profile = Profile::Battery;
        in.xBusyPct = kPxActiveXBusyPct;
        CHECK(computeTargetIndex(lut, in) == topIdx);
    }

    // 3. Balanced/Battery: single saturated P-core (pMaxBusyPct >= 50, cluster avg only 15%) ramps to top LUT.
    {
        DemandInput in{};
        in.profile = Profile::Battery;
        in.hasBusyPct = true;
        in.pBusyPct = 15u;
        in.pMaxBusyPct = 90u;
        CHECK(computeTargetIndex(lut, in) == topIdx);
    }

    // 4. Balanced: P-cluster active (pBusyPct >= 20) or high P/X4 frequency ratio (>= 650) ramps to top LUT.
    {
        DemandInput in{};
        in.profile = Profile::Balanced;
        in.hasBusyPct = true;
        in.pBusyPct = 20u;
        CHECK(computeTargetIndex(lut, in) == topIdx);

        DemandInput freqIn{};
        freqIn.profile = Profile::Balanced;
        freqIn.pRatioPermille = 650u;
        CHECK(computeTargetIndex(lut, freqIn) == topIdx);

        DemandInput xFreqIn{};
        xFreqIn.profile = Profile::Battery;
        xFreqIn.xRatioPermille = 700u;
        CHECK(computeTargetIndex(lut, xFreqIn) == topIdx);
    }

    // 5. Balanced/Battery: boostActive (touch/input/storage/boot warmup) ramps immediately to top LUT.
    {
        DemandInput in{};
        in.profile = Profile::Battery;
        in.boostActive = true;
        CHECK(computeTargetIndex(lut, in) == topIdx);
    }
}

static void testBalancedAndBatterySmoothScaling() {
    FakeL3Mmio hw{};
    hw.loadStandardSm8635Lut(true);
    const Lut lut = parseLut([&hw](uint32_t off) { return hw.read32(off); });
    CHECK(lut.valid && lut.count == 16u); // maxIdx = 15

    // 1. Completely idle Balanced/Battery -> LUT index 0.
    {
        DemandInput in{};
        in.profile = Profile::Balanced;
        in.hasBusyPct = true;
        CHECK(computeTargetIndex(lut, in) == 0u);
        in.profile = Profile::Battery;
        CHECK(computeTargetIndex(lut, in) == 0u);
    }

    // 2. E-cluster only scales by E ratio * 0.5 (never locks to max).
    {
        DemandInput in{};
        in.profile = Profile::Battery;
        in.hasBusyPct = true;
        in.eBusyPct = 90u;
        in.eRatioPermille = 1000u; // 1000 * 0.5 = 500 -> (500 * 15 + 500) / 1000 = 8
        CHECK(computeTargetIndex(lut, in) == 8u);

        in.eRatioPermille = 400u; // 400 * 0.5 = 200 -> (200 * 15 + 500) / 1000 = 3
        CHECK(computeTargetIndex(lut, in) == 3u);
    }

    // 3. Light P/X4 ratio beats E * 0.5 smoothly.
    {
        DemandInput in{};
        in.profile = Profile::Balanced;
        in.hasBusyPct = true;
        in.eRatioPermille = 400u; // eHalf = 200
        in.pRatioPermille = 400u; // (400 * 15 + 500) / 1000 = 6
        CHECK(computeTargetIndex(lut, in) == 6u);

        in.xRatioPermille = 600u; // (600 * 15 + 500) / 1000 = 9
        CHECK(computeTargetIndex(lut, in) == 9u);
    }

    // 4. DDR and GPU boost scale L3 smoothly when active (>= 25% CPU or GPU), while idle ignores stale high DDR.
    {
        DemandInput idleHighDdr{};
        idleHighDdr.profile = Profile::Balanced;
        idleHighDdr.hasBusyPct = true;
        idleHighDdr.eBusyPct = 5u;
        idleHighDdr.eRatioPermille = 200u;
        idleHighDdr.pRatioPermille = 150u;
        idleHighDdr.ddrRatioPermille = 750u;
        CHECK(computeTargetIndex(lut, idleHighDdr) == 2u); // driven by pRatio 150, NOT stale DDR 750

        DemandInput in{};
        in.profile = Profile::Balanced;
        in.hasBusyPct = true;
        in.eBusyPct = 30u; // >= 25% active CPU allows DDR scaling
        in.eRatioPermille = 200u;
        in.pRatioPermille = 150u;
        in.ddrRatioPermille = 750u; // (750 * 15 + 500) / 1000 = 11
        CHECK(computeTargetIndex(lut, in) == 11u);

        in.gpuBoostPermille = 850u; // (850 * 15 + 500) / 1000 = 13
        CHECK(computeTargetIndex(lut, in) == 13u);
    }

    // 5. Compositor busy does NOT pin quiet idle (< 12% busy), but provides moderate floor when active (>= 12%).
    {
        DemandInput in{};
        in.profile = Profile::Battery;
        in.hasBusyPct = true;
        in.compositorBusy = true;
        CHECK(computeTargetIndex(lut, in) == 0u);
        in.eBusyPct = 15u;
        CHECK(computeTargetIndex(lut, in) == 8u); // (500 * 15 + 500) / 1000 = 8
    }

    // 6. Low-power profile never locks to top LUT and caps at 50% (idx 7).
    {
        DemandInput in{};
        in.profile = Profile::Low;
        in.hasBusyPct = true;
        in.pBusyPct = 90u;
        in.xBusyPct = 90u;
        in.pRatioPermille = 1000u;
        in.xRatioPermille = 1000u;
        in.boostActive = true;
        CHECK(computeTargetIndex(lut, in) == 7u); // (15 * 50) / 100 = 7
    }
}

static void testDarkParkAndThermalDownscaling() {
    FakeL3Mmio hw{};
    hw.loadStandardSm8635Lut(true);
    const Lut lut = parseLut([&hw](uint32_t off) { return hw.read32(off); });
    CHECK(lut.valid && lut.count == 16u); // maxIdx = 15

    // 1. DarkPark / Profile::Park immediately parks L3 to index 0 even under Performance + boost.
    {
        DemandInput in{};
        in.profile = Profile::Performance;
        in.boostActive = true;
        in.darkPark = true;
        CHECK(computeTargetIndex(lut, in) == 0u);

        in.darkPark = false;
        in.profile = Profile::Park;
        CHECK(computeTargetIndex(lut, in) == 0u);
    }

    // 2. End-to-end DarkParkPolicy + L3 controller: stays active while busy after blank,
    //    parks cleanly to index 0 after 1500 ms quiet, unparks on wake burst.
    {
        Controller ctrl{};
        CHECK(ctrl.init([&hw](uint32_t off) { return hw.read32(off); }));
        DarkParkPolicy dp{};
        CoreActivityDelta busy{};
        busy.hasBusyPct = true;
        busy.pBusyPct = 40u;
        CoreActivityDelta idle{};
        idle.hasBusyPct = true;
        idle.eBusyPct = 2u;

        // Panel blanks at t=1000 while busy -> not parked -> L3 stays at top (15).
        bool parked = dp.update(true, false, 1000ull, busy, 500u);
        CHECK(!parked);
        DemandInput in{};
        in.profile = Profile::Performance;
        in.hasBusyPct = true;
        in.pBusyPct = busy.pBusyPct;
        in.darkPark = parked;
        ctrl.update(in, [&hw](uint32_t off, uint32_t val) { hw.write32(off, val); });
        CHECK(ctrl.currentIdx() == 15u);

        // Quiet for 1500 ms -> enters darkPark -> L3 drops to index 0!
        CHECK(!dp.update(true, false, 2000ull, idle, 0u));
        parked = dp.update(true, false, 3500ull, idle, 0u);
        CHECK(parked);
        in.pBusyPct = idle.pBusyPct;
        in.darkPark = parked;
        ctrl.update(in, [&hw](uint32_t off, uint32_t val) { hw.write32(off, val); });
        CHECK(ctrl.currentIdx() == 0u);
        CHECK(hw.regs[kVoteOffset / 4u] == 0u);

        // Wake burst while panel still dark -> unparks -> L3 ramps back up!
        parked = dp.update(true, false, 4500ull, busy, 500u);
        CHECK(!parked);
        in.pBusyPct = busy.pBusyPct;
        in.darkPark = parked;
        ctrl.update(in, [&hw](uint32_t off, uint32_t val) { hw.write32(off, val); });
        CHECK(ctrl.currentIdx() == 15u);
    }

    // 3. Thermal guard downscaling overrides Performance and boost monotonically.
    {
        DemandInput in{};
        in.profile = Profile::Performance;
        in.boostActive = true;

        // Nominal -> 15 (100%)
        CHECK(computeTargetIndex(lut, in) == 15u);

        // Smooth band 1 -> 15 (100%, uncapped L3 through Band 1)
        in.smoothBand = 1u;
        CHECK(computeTargetIndex(lut, in) == 15u);

        // Smooth band 2 -> 9 (65%)
        in.smoothBand = 2u;
        CHECK(computeTargetIndex(lut, in) == 9u);

        // Hard stage 1 (Warm) even with smoothBand=0 -> 9 (65%)
        in.smoothBand = 0u;
        in.thermalStage = 1u;
        CHECK(computeTargetIndex(lut, in) == 9u);

        // Hard stage 2 (Hot) / Smooth band 3 -> 6 (40%)
        in.thermalStage = 2u;
        CHECK(computeTargetIndex(lut, in) == 6u);
        in.thermalStage = 0u;
        in.smoothBand = 3u;
        CHECK(computeTargetIndex(lut, in) == 6u);

        // Hard stage 3 (Emergency) -> 0
        in.smoothBand = 0u;
        in.thermalStage = 3u;
        CHECK(computeTargetIndex(lut, in) == 0u);

        // Missing hot critical sensor -> 0
        in.thermalStage = 0u;
        in.missingHot = true;
        CHECK(computeTargetIndex(lut, in) == 0u);

        // Cooling recovery restores top LUT index.
        in.missingHot = false;
        CHECK(computeTargetIndex(lut, in) == 15u);
    }
}

static void testWriteCachingAndS2idleRestore() {
    FakeL3Mmio hw{};
    hw.loadStandardSm8635Lut(true);
    hw.regs[kVoteOffset / 4u] = 4u; // pretend firmware booted L3 at idx 4

    Controller ctrl{};
    CHECK(ctrl.init([&hw](uint32_t off) { return hw.read32(off); }));
    CHECK(ctrl.ready());
    CHECK(ctrl.bootIdx == 4u);
    CHECK(ctrl.currentIdx() == 4u);
    CHECK(!ctrl.cacheValid);

    auto writeFn = [&hw](uint32_t off, uint32_t val) { hw.write32(off, val); };

    // 1. First update always commits to 0x17d90090 (even if matching bootIdx).
    DemandInput perf{};
    perf.profile = Profile::Performance;
    perf.hasBusyPct = true;
    perf.pBusyPct = 50u;
    CHECK(ctrl.update(perf, writeFn));
    CHECK(hw.writeCount == 1u);
    CHECK(hw.lastWriteOff == kVoteOffset && hw.lastWriteVal == 15u);
    CHECK(ctrl.currentIdx() == 15u && ctrl.currentMhz() == 2150u);
    CHECK(ctrl.writes == 1ull && ctrl.skips == 0ull);

    // 2. Repeated identical updates emit ZERO MMIO writes (cache suppresses redundancy).
    for (int i = 0; i < 50; ++i) {
        CHECK(!ctrl.update(perf, writeFn));
    }
    CHECK(hw.writeCount == 1u);
    CHECK(ctrl.writes == 1ull && ctrl.skips == 50ull);

    // 3. s2idle sleep parks L3 to index 0 and invalidates cache.
    CHECK(ctrl.parkForSleep(writeFn));
    CHECK(hw.writeCount == 2u);
    CHECK(hw.lastWriteVal == 0u);
    CHECK(ctrl.currentIdx() == 0u && ctrl.currentMhz() == 307u);
    CHECK(!ctrl.cacheValid);

    // 4. Simulate hardware losing/resetting vote register during s2idle, then resume!
    hw.regs[kVoteOffset / 4u] = 0x99u;
    ctrl.onResume();
    CHECK(!ctrl.cacheValid);

    // Even if post-resume target is 0 (e.g. darkPark still active), cache invalidation
    // guarantees the hardware vote register is explicitly restored!
    DemandInput parkedIn{};
    parkedIn.profile = Profile::Park;
    parkedIn.darkPark = true;
    CHECK(ctrl.update(parkedIn, writeFn));
    CHECK(hw.writeCount == 3u);
    CHECK(hw.regs[kVoteOffset / 4u] == 0u);

    // Screen turns on after wake under Performance -> restores full 2150 MHz immediately!
    CHECK(ctrl.update(perf, writeFn));
    CHECK(hw.writeCount == 4u);
    CHECK(hw.regs[kVoteOffset / 4u] == 15u);
    CHECK(ctrl.currentIdx() == 15u && ctrl.currentMhz() == 2150u);

    // 5. Out-of-bounds applyIndex clamps safely to max LUT index.
    CHECK(!ctrl.applyIndex(999u, writeFn)); // already cached at 15
    CHECK(ctrl.applyIndex(999u, writeFn, /*forceWrite=*/true));
    CHECK(hw.lastWriteVal == 15u);
}

int main() {
    testLutParsing();
    testPerformanceMaxLockAndFastRamp();
    testBalancedAndBatterySmoothScaling();
    testDarkParkAndThermalDownscaling();
    testWriteCachingAndS2idleRestore();
    if (gFails != 0) {
        std::fprintf(stderr, "muyu_l3_epss_host: %d FAILURES\n", gFails);
        return 1;
    }
    std::printf("muyu_l3_epss_host: ALL PASSED\n");
    return 0;
}
