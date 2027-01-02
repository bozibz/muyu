// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adversarial ASan/UBSan host unit tests for MuyuThermal.cpp policies:
//   1. Rank #2: demand-aware DarkParkPolicy (prevents dark-mode OPP0/Idle-bus pinning during SystemWillSleep / SSH)
//   2. Full 9-OPP DDR (547..4224 MHz) & 6-OPP LLCC (300..1066 MHz) DRV-2 BCM vote fidelity
#define MUYU_THERMAL_POLICY_HOST_TEST 1
#include "../MuyuThermal.cpp"

#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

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

static CoreActivityDelta makeBusyPct(uint8_t e, uint8_t p, uint8_t x) {
    CoreActivityDelta a{};
    a.hasBusyPct = true;
    a.eBusyPct = e;
    a.pBusyPct = p;
    a.xBusyPct = x;
    a.dtMs = 250ull;
    return a;
}

static CoreActivityDelta makeEventRates(uint32_t ePerSec, uint32_t pPerSec, uint32_t xPerSec) {
    CoreActivityDelta a{};
    a.hasBusyPct = false;
    a.dtMs = 1000ull;
    a.eEvents = ePerSec;
    a.pEvents = pPerSec;
    a.xEvents = xPerSec;
    return a;
}

static void testDarkParkPolicy() {
    // 1. Screen ON -> never parked even if completely idle.
    {
        DarkParkPolicy p{};
        const auto idle = makeBusyPct(0, 0, 0);
        CHECK(!p.update(false, false, 0, idle, 0));
        CHECK(!p.update(false, false, 10000, idle, 0));
        CHECK(!p.parked);
    }

    // 2. displaysleep=10 while SystemWillSleep / Safari / WebKit / SSH is busy (!gSystemSleeping):
    //    must NOT pin OPP0 / Idle-bus while busy, then cleanly park 1500 ms after load settles.
    {
        DarkParkPolicy p{};
        const auto busyStorm = makeBusyPct(60, 45, 35);
        const auto lightBusy = makeBusyPct(10, 18, 5); // pBusyPct >= 15 keeps unparked
        const auto idle = makeBusyPct(5, 3, 2);

        // Panel blanks at t=10000 while SystemWillSleep storm runs for 4 seconds.
        CHECK(!p.update(true, false, 10000, busyStorm, 700));
        CHECK(!p.update(true, false, 12000, busyStorm, 600));
        CHECK(!p.update(true, false, 14000, lightBusy, 100));

        // Load settles at t=15000 -> starts 1500 ms quiet countdown.
        CHECK(!p.update(true, false, 15000, idle, 80));
        CHECK(!p.update(true, false, 16000, idle, 50));
        CHECK(!p.update(true, false, 16499, idle, 50));

        // At t=16500 (1500 ms sustained quiet) -> cleanly enters darkPark!
        CHECK(p.update(true, false, 16500, idle, 50));
        CHECK(p.parked);
    }

    // 3. Genuine idle screen-off (no storm) parks cleanly after exactly kQuietSettleMs (1500 ms).
    {
        DarkParkPolicy p{};
        const auto idle = makeBusyPct(4, 2, 1);
        CHECK(!p.update(true, false, 1000, idle, 0));
        CHECK(!p.update(true, false, 2499, idle, 0));
        CHECK(p.update(true, false, 2500, idle, 0));
        CHECK(p.parked);
    }

    // 4. Transient busy spike during settle resets quiet timer (no premature park).
    {
        DarkParkPolicy p{};
        const auto idle = makeBusyPct(2, 1, 0);
        const auto spike = makeBusyPct(26, 0, 0);
        CHECK(!p.update(true, false, 1000, idle, 0));
        CHECK(!p.update(true, false, 2000, idle, 0));
        CHECK(!p.update(true, false, 2200, spike, 0)); // resets quiet timer
        CHECK(!p.update(true, false, 2300, idle, 0));  // quiet restarts at 2300
        CHECK(!p.update(true, false, 3799, idle, 0));
        CHECK(p.update(true, false, 3800, idle, 0));
    }

    // 5. PELT-only demand signal keeps unparked even before cpuidle busy% arrives.
    {
        DarkParkPolicy p{};
        const auto noBusy = makeEventRates(0, 0, 0);
        CHECK(!p.update(true, false, 1000, noBusy, 300)); // >= 250 permille
        CHECK(!p.update(true, false, 5000, noBusy, 250));
        CHECK(!p.update(true, false, 6000, noBusy, 100)); // quiet begins at 6000
        CHECK(p.update(true, false, 7500, noBusy, 100));
    }

    // 6. Event-rate fallback when !hasBusyPct.
    {
        DarkParkPolicy p{};
        CHECK(!p.update(true, false, 1000, makeEventRates(3000, 0, 0), 0));
        CHECK(!p.update(true, false, 3000, makeEventRates(0, 1200, 0), 0));
        CHECK(!p.update(true, false, 5000, makeEventRates(0, 0, 100), 0));
        CHECK(!p.update(true, false, 6000, makeEventRates(500, 100, 10), 0));
        CHECK(p.update(true, false, 7500, makeEventRates(500, 100, 10), 0));
    }

    // 7. Hysteresis once parked: minor background timer ticks do NOT unpark,
    //    but heavy delayed SystemWillSleep / SSH burst DOES unpark and later re-parks.
    {
        DarkParkPolicy p{};
        const auto idle = makeBusyPct(5, 2, 1);
        CHECK(!p.update(true, false, 1000, idle, 0));
        CHECK(p.update(true, false, 2500, idle, 0));

        // Moderate 1 s periodic tick below wake threshold (<40 E, <25 P, <25 X, <450 PELT) stays parked!
        CHECK(p.update(true, false, 3500, makeBusyPct(30, 18, 18), 350));
        CHECK(p.parked);

        // Heavy SSH / delayed SystemWillSleep burst unparks immediately!
        CHECK(!p.update(true, false, 4500, makeBusyPct(10, 30, 5), 100));
        CHECK(!p.parked);

        // Once quiet again for 1500 ms, cleanly re-parks.
        CHECK(!p.update(true, false, 5000, idle, 0));
        CHECK(p.update(true, false, 6500, idle, 0));

        // PELT wake threshold (>= 450 permille) also unparks cleanly.
        CHECK(!p.update(true, false, 7500, idle, 450));
        CHECK(!p.parked);
    }

    // 8. gSystemSleeping == true ALWAYS parks immediately even under 100% CPU load.
    {
        DarkParkPolicy p{};
        const auto maxLoad = makeBusyPct(100, 100, 100);
        CHECK(!p.update(true, false, 1000, maxLoad, 1000));
        CHECK(p.update(true, true, 1005, maxLoad, 1000));
        CHECK(p.parked);
        // Screen turns back on after wake -> immediately unparked.
        CHECK(!p.update(false, false, 2000, maxLoad, 1000));
        CHECK(!p.parked);
    }
}

static void testBusOppEncoding() {
    // 1. All 9 SM8635 DDR OPPs: strictly ascending, <= 0x3fff, COMMIT|VALID, verified peaks.
    static constexpr uint32_t kExpectedDdrMhz[MUYU_BUS_DDR_LEVEL_COUNT] = {
        547u, 768u, 1555u, 1708u, 2092u, 2736u, 3187u, 3686u, 4224u
    };
    static constexpr uint32_t kExpectedMc0Y[MUYU_BUS_DDR_LEVEL_COUNT] = {
        0x0824u, 0x0b6eu, 0x1724u, 0x196bu, 0x1f22u, 0x28b7u, 0x2f6du, 0x36dau, 0x3edcu
    };
    uint32_t prevX = 0u, prevY = 0u;
    for (uint32_t i = 0u; i < MUYU_BUS_DDR_LEVEL_COUNT; ++i) {
        const auto v = encodeBusOppVote(i, 0u);
        CHECK(v.ddrIdx == i);
        CHECK(v.ddrMhz == kExpectedDdrMhz[i]);
        CHECK(v.mc0Addr == kBcmMc0Addr && v.sh0Addr == kBcmSh0Addr && v.sh1Addr == kBcmSh1Addr);
        CHECK(v.sh1Data == kSh1ActiveWord);
        CHECK((v.mc0Data & 0x60000000u) == 0x60000000u);
        const uint32_t x = (v.mc0Data >> 14) & 0x3fffu;
        const uint32_t y = v.mc0Data & 0x3fffu;
        CHECK(y == kExpectedMc0Y[i]);
        CHECK(x > prevX && y > prevY);
        CHECK(x < y && y <= 0x3fffu);
        prevX = x;
        prevY = y;
    }

    // 2. All 6 SM8635 LLCC OPPs: strictly ascending, <= 0x3fff, COMMIT|VALID, independent of DDR!
    static constexpr uint32_t kExpectedLlccX10[MUYU_BUS_LLCC_LEVEL_COUNT] = {
        3000u, 4665u, 6000u, 8060u, 9330u, 10660u
    };
    static constexpr uint32_t kExpectedSh0Y[MUYU_BUS_LLCC_LEVEL_COUNT] = {
        0x11dcu, 0x1bc5u, 0x23b7u, 0x2ffau, 0x378au, 0x3f74u
    };
    prevX = prevY = 0u;
    const uint32_t mc0AtFloor = encodeBusOppVote(0u, 0u).mc0Data;
    for (uint32_t j = 0u; j < MUYU_BUS_LLCC_LEVEL_COUNT; ++j) {
        const auto v = encodeBusOppVote(0u, j);
        CHECK(v.llccIdx == j);
        CHECK(v.llccMhzX10 == kExpectedLlccX10[j]);
        CHECK(v.mc0Data == mc0AtFloor);
        CHECK((v.sh0Data & 0x60000000u) == 0x60000000u);
        const uint32_t x = (v.sh0Data >> 14) & 0x3fffu;
        const uint32_t y = v.sh0Data & 0x3fffu;
        CHECK(y == kExpectedSh0Y[j]);
        CHECK(x > prevX && y > prevY);
        CHECK(x < y && y <= 0x3fffu);
        prevX = x;
        prevY = y;
    }

    // 3. Out-of-bounds indices strictly clamp to live OPP table max (never OOB!).
    {
        const auto maxValid = encodeBusOppVote(8u, 5u);
        const auto oob = encodeBusOppVote(99u, 77u);
        CHECK(oob.ddrIdx == 8u && oob.ddrMhz == 4224u);
        CHECK(oob.llccIdx == 5u && oob.llccMhzX10 == 10660u);
        CHECK(oob.mc0Data == maxValid.mc0Data && oob.sh0Data == maxValid.sh0Data);
        CHECK(oob.railTier == BusTier::High);
    }

    // 4. Rail tier tracks max(DDR tier, LLCC tier) so CX/MX are never under-voted.
    {
        CHECK(railTierForBusOpps(0u, 0u) == BusTier::Idle);
        CHECK(railTierForBusOpps(1u, 1u) == BusTier::Idle);
        CHECK(railTierForBusOpps(0u, 2u) == BusTier::Mid);  // LLCC 600 MHz lifts rail to Mid
        CHECK(railTierForBusOpps(0u, 4u) == BusTier::High); // LLCC 933 MHz lifts rail to High
        CHECK(railTierForBusOpps(2u, 0u) == BusTier::Mid);  // DDR 1555 MHz lifts rail to Mid
        CHECK(railTierForBusOpps(5u, 0u) == BusTier::High); // DDR 2736 MHz lifts rail to High
        CHECK(railTierForBusOpps(8u, 5u) == BusTier::High);
    }

    // 5. Dynamic cmd-db BcmAux honored when valid; bogus/tiny units rejected safely.
    {
        muyu_rpmh::BcmAux customMc0 = {{'M', 'C', '0', '\0'}, 0x50010u, 8400000u, 16u, 0u};
        muyu_rpmh::BcmAux bogusSh0 = {{'S', 'H', '0', '\0'}, 0x50004u, 1050u, 16u, 1u}; // below 100k sanity floor
        const auto v = encodeBusOppVote(8u, 5u, &customMc0, &bogusSh0);
        CHECK(v.mc0Addr == 0x50010u);
        CHECK((v.mc0Data & 0x3fffu) == 8046u); // half of 16092 since unit doubled
        CHECK(v.sh0Addr == kBcmSh0Addr);
        CHECK((v.sh0Data & 0x3fffu) == 0x3f74u); // fell back to verified 1,050,000 unit
    }

    // 6. End-to-end MuyuBusArbiter + hysteresis + computeCpuBusVoteKbps reaches 3686 & 4224 MHz DDR and all LLCC tiers.
    {
        struct muyu_bus_arbiter arb = MUYU_BUS_ARBITER_INIT;
        struct muyu_bus_hysteresis hyst = MUYU_BUS_HYST_INIT;
        struct muyu_bus_decision dec = MUYU_BUS_DECISION_INIT;
        CHECK(muyu_bus_init(&arb) == MUYU_BUS_OK);

        // Idle darkPark -> floor 547 / 300
        CHECK(computeCpuBusVoteKbps(true, true, true, makeBusyPct(95, 95, 95)) == 0ull);

        // 144 Hz display scanout (~5.9 GB/s) + idle CPU -> DDR 547 MHz, LLCC 466.5 MHz (llcc_idx=1)
        const struct muyu_bus_vote disp144 = {3937076ull, 5905614ull, true, true};
        CHECK(muyu_bus_vote(&arb, MUYU_BUS_CLIENT_DISPLAY, &disp144, &dec) == MUYU_BUS_OK);
        CHECK(muyu_bus_hyst_update(&hyst, &dec, 1000ull));
        CHECK(hyst.cur_ddr_idx == 0u && hyst.cur_llcc_idx == 1u);

        // Light CPU active -> 10 GB/s + 3.94 GB/s disp = 13.94 GB/s -> DDR 1555 MHz, LLCC 933 MHz
        const uint64_t lightCpu = computeCpuBusVoteKbps(false, false, false, makeBusyPct(30, 12, 5));
        CHECK(lightCpu == 10000000ull);
        const struct muyu_bus_vote cpuLight = {lightCpu, lightCpu, true, true};
        CHECK(muyu_bus_vote(&arb, MUYU_BUS_CLIENT_CPU, &cpuLight, &dec) == MUYU_BUS_OK);
#if MUYU_BUS_HYST_UP_MS > 0
        CHECK(!muyu_bus_hyst_update(&hyst, &dec, 1005ull)); // within up-hysteresis
        CHECK(muyu_bus_hyst_update(&hyst, &dec, 1005ull + MUYU_BUS_HYST_UP_MS + 2ull));
#else
        CHECK(muyu_bus_hyst_update(&hyst, &dec, 1005ull)); // immediate ramp when MUYU_BUS_HYST_UP_MS == 0
#endif
        CHECK(hyst.cur_ddr_idx == 2u && hyst.cur_llcc_idx == 4u);

        // High CPU (45 GB/s) + display (3.94 GB/s) + UFS/GPU (8 GB/s) = 56.94 GB/s -> DDR idx 7 (3686 MHz)!
        const uint64_t highCpu = computeCpuBusVoteKbps(false, true, false, makeBusyPct(40, 60, 50));
        CHECK(highCpu == 45000000ull);
        const struct muyu_bus_vote cpuHigh = {highCpu, highCpu, true, true};
        const struct muyu_bus_vote ufsVote = {8000000ull, 8000000ull, false, true};
        CHECK(muyu_bus_vote(&arb, MUYU_BUS_CLIENT_CPU, &cpuHigh, &dec) == MUYU_BUS_OK);
        CHECK(muyu_bus_vote(&arb, MUYU_BUS_CLIENT_UFS, &ufsVote, &dec) == MUYU_BUS_OK);
#if MUYU_BUS_HYST_UP_MS > 0
        CHECK(!muyu_bus_hyst_update(&hyst, &dec, 1020ull));
        CHECK(muyu_bus_hyst_update(&hyst, &dec, 1020ull + MUYU_BUS_HYST_UP_MS + 2ull));
#else
        CHECK(muyu_bus_hyst_update(&hyst, &dec, 1020ull));
#endif
        CHECK(hyst.cur_ddr_idx == 7u && hyst.cur_llcc_idx == 5u);
        const auto v3686 = encodeBusOppVote(hyst.cur_ddr_idx, hyst.cur_llcc_idx);
        CHECK(v3686.ddrMhz == 3686u && v3686.llccMhzX10 == 10660u);

        // Saturated P+Prime (60 GB/s) -> DDR idx 8 (4224 MHz)!
        const uint64_t peakCpu = computeCpuBusVoteKbps(false, true, false, makeBusyPct(50, 90, 90));
        CHECK(peakCpu == 60000000ull);
        const struct muyu_bus_vote cpuPeak = {peakCpu, peakCpu, true, true};
        CHECK(muyu_bus_vote(&arb, MUYU_BUS_CLIENT_CPU, &cpuPeak, &dec) == MUYU_BUS_OK);
#if MUYU_BUS_HYST_UP_MS > 0
        CHECK(!muyu_bus_hyst_update(&hyst, &dec, 1040ull));
        CHECK(muyu_bus_hyst_update(&hyst, &dec, 1040ull + MUYU_BUS_HYST_UP_MS + 2ull));
#else
        CHECK(muyu_bus_hyst_update(&hyst, &dec, 1040ull));
#endif
        CHECK(hyst.cur_ddr_idx == 8u && hyst.cur_llcc_idx == 5u);
        const auto v4224 = encodeBusOppVote(hyst.cur_ddr_idx, hyst.cur_llcc_idx);
        CHECK(v4224.ddrMhz == 4224u && (v4224.mc0Data & 0x3fffu) == 0x3edcu);

        // Single saturated P-core (pBusyPct=25 cluster avg, pMaxBusyPct=95) triggers highDemand + 60 GB/s!
        CoreActivityDelta singleP = makeBusyPct(5, 25, 0);
        singleP.pMaxBusyPct = 95;
        bool hiSingleP = false, midSingleP = false;
        evalBusDemand(false, false, false, false, singleP, hiSingleP, midSingleP);
        CHECK(hiSingleP);
        CHECK(computeCpuBusVoteKbps(false, hiSingleP, midSingleP, singleP) == 60000000ull);

        // Single saturated Prime-X4 core (xBusyPct=95) also unlocks 60 GB/s!
        const CoreActivityDelta singleX = makeBusyPct(5, 5, 95);
        bool hiSingleX = false, midSingleX = false;
        evalBusDemand(false, false, false, false, singleX, hiSingleX, midSingleX);
        CHECK(hiSingleX);
        CHECK(computeCpuBusVoteKbps(false, hiSingleX, midSingleX, singleX) == 60000000ull);

        // 4 lightly-loaded P-cores (pBusyPct=20, pMaxBusyPct=25) stay at light/mid, NOT 60 GB/s!
        CoreActivityDelta spreadP = makeBusyPct(5, 20, 0);
        spreadP.pMaxBusyPct = 25;
        bool hiSpread = false, midSpread = false;
        evalBusDemand(false, false, false, false, spreadP, hiSpread, midSpread);
        CHECK(!hiSpread);
        CHECK(computeCpuBusVoteKbps(false, hiSpread, midSpread, spreadP) == 10000000ull);

        // 7. Wave z83c bus DCVS hysteresis & compositor decoupling:
        //    - compositorBusy alone MUST NOT force highDemand (or midDemand) in Balanced or Performance.
        //    - Performance 1T saturation (xBusyPct >= 45 || pMaxBusyPct >= 45) still votes 60 GB/s.
        //    - updateBusHysteresis applies erhai's 8 ms rise debounce + 64 ms down-hold (down from 0 / 400 ms).
        {
            CHECK(kBusHystUpMs == 8ull);
            CHECK(kBusHystDownMs == 64ull);

            // Display swap (compositorBusy=true) with idle CPU must NOT force highDemand or midDemand!
            CoreActivityDelta compIdle = makeBusyPct(5, 2, 1);
            compIdle.pMaxBusyPct = 3;
            bool hiComp = true, midComp = true;
            evalBusDemand(false, false, false, true, compIdle, hiComp, midComp, false);
            CHECK(!hiComp && !midComp);
            evalBusDemand(false, false, false, true, compIdle, hiComp, midComp, true);
            CHECK(!hiComp && !midComp);
            CoreActivityDelta compIdleEv{};
            compIdleEv.dtMs = 1000ull;
            evalBusDemand(false, false, false, true, compIdleEv, hiComp, midComp, false);
            CHECK(!hiComp && !midComp);

            CoreActivityDelta perf1tX = makeBusyPct(2, 5, 45);
            bool hiPerf = false, midPerf = false;
            // Balanced/Battery stays conservative at 45% X4 (not highDemand).
            evalBusDemand(false, false, false, false, perf1tX, hiPerf, midPerf, false);
            CHECK(!hiPerf && midPerf);
            CHECK(computeCpuBusVoteKbps(false, hiPerf, midPerf, perf1tX, false) == 20000000ull);
            // Performance 1T X4 at 45% immediately triggers highDemand + 60 GB/s (4224 MHz DDR + 1066 MHz LLCC)!
            evalBusDemand(false, false, false, false, perf1tX, hiPerf, midPerf, true);
            CHECK(hiPerf);
            CHECK(computeCpuBusVoteKbps(false, hiPerf, midPerf, perf1tX, true) == 60000000ull);

            // Performance single P-core at pMaxBusyPct=45% (cluster avg 12%) also unlocks 60 GB/s!
            CoreActivityDelta perf1tP = makeBusyPct(2, 12, 0);
            perf1tP.pMaxBusyPct = 45;
            evalBusDemand(false, false, false, false, perf1tP, hiPerf, midPerf, true);
            CHECK(hiPerf);
            CHECK(computeCpuBusVoteKbps(false, hiPerf, midPerf, perf1tP, true) == 60000000ull);

            // Truly idle CPU (maxBusy < 15%, e.g. e=5, p=2, x=1) votes 0 KB/s even in Performance!
            CoreActivityDelta perfIdle = makeBusyPct(5, 2, 1);
            perfIdle.pMaxBusyPct = 3;
            evalBusDemand(false, false, false, false, perfIdle, hiPerf, midPerf, true);
            CHECK(!hiPerf && !midPerf);
            CHECK(computeCpuBusVoteKbps(false, hiPerf, midPerf, perfIdle, true) == 0ull);

            // 8 ms rise debounce + 64 ms ramp-down hold (matching erhai Sm8750BandwidthVotes):
            // brief <8 ms spike is ignored; sustained >=8 ms commits 4224/1066; idle drops at +64 ms.
            struct muyu_bus_arbiter arb2 = MUYU_BUS_ARBITER_INIT;
            struct muyu_bus_hysteresis hyst2 = MUYU_BUS_HYST_INIT;
            struct muyu_bus_decision dec2 = MUYU_BUS_DECISION_INIT;
            CHECK(muyu_bus_init(&arb2) == MUYU_BUS_OK);
            CHECK(muyu_bus_vote(&arb2, MUYU_BUS_CLIENT_DISPLAY, &disp144, &dec2) == MUYU_BUS_OK);
            CHECK(updateBusHysteresis(&hyst2, &dec2, 1000ull));
            CHECK(hyst2.cur_ddr_idx == 0u && encodeBusOppVote(hyst2.cur_ddr_idx, hyst2.cur_llcc_idx).ddrMhz == 547u);

            const struct muyu_bus_vote v60 = {60000000ull, 60000000ull, true, true};
            const struct muyu_bus_vote vIdle = {0ull, 0ull, false, false};
            // Transient <8 ms spike is debounced and cancelled when load drops back to idle.
            CHECK(muyu_bus_vote(&arb2, MUYU_BUS_CLIENT_CPU, &v60, &dec2) == MUYU_BUS_OK);
            CHECK(!updateBusHysteresis(&hyst2, &dec2, 1001ull));
            CHECK(hyst2.up_pending && hyst2.cur_ddr_idx == 0u);
            CHECK(!updateBusHysteresis(&hyst2, &dec2, 1008ull)); // 7 ms < 8 ms -> still pending
            CHECK(hyst2.up_pending && hyst2.cur_ddr_idx == 0u);
            CHECK(muyu_bus_vote(&arb2, MUYU_BUS_CLIENT_CPU, &vIdle, &dec2) == MUYU_BUS_OK);
            CHECK(!updateBusHysteresis(&hyst2, &dec2, 1009ull));
            CHECK(!hyst2.up_pending && hyst2.cur_ddr_idx == 0u);

            // Sustained >=8 ms burst commits 4224 MHz DDR + 1066 MHz LLCC!
            CHECK(muyu_bus_vote(&arb2, MUYU_BUS_CLIENT_CPU, &v60, &dec2) == MUYU_BUS_OK);
            CHECK(!updateBusHysteresis(&hyst2, &dec2, 1020ull));
            CHECK(hyst2.up_pending && hyst2.cur_ddr_idx == 0u);
            CHECK(updateBusHysteresis(&hyst2, &dec2, 1028ull)); // +8 ms -> commits!
            CHECK(!hyst2.up_pending && hyst2.cur_ddr_idx == 8u && hyst2.cur_llcc_idx == 5u);

            // Idle CPU vote holds through +63 ms, then drops cleanly at +64 ms to 547 MHz DDR.
            CHECK(muyu_bus_vote(&arb2, MUYU_BUS_CLIENT_CPU, &vIdle, &dec2) == MUYU_BUS_OK);
            CHECK(!updateBusHysteresis(&hyst2, &dec2, 2000ull));
            CHECK(hyst2.down_pending && hyst2.cur_ddr_idx == 8u && hyst2.cur_llcc_idx == 5u);
            CHECK(!updateBusHysteresis(&hyst2, &dec2, 2063ull));
            CHECK(hyst2.down_pending && hyst2.cur_ddr_idx == 8u && hyst2.cur_llcc_idx == 5u);
            // Re-burst cancels pending drop; new idle starts fresh 64 ms window.
            CHECK(muyu_bus_vote(&arb2, MUYU_BUS_CLIENT_CPU, &v60, &dec2) == MUYU_BUS_OK);
            CHECK(!updateBusHysteresis(&hyst2, &dec2, 2064ull));
            CHECK(!hyst2.down_pending && hyst2.cur_ddr_idx == 8u && hyst2.cur_llcc_idx == 5u);
            CHECK(muyu_bus_vote(&arb2, MUYU_BUS_CLIENT_CPU, &vIdle, &dec2) == MUYU_BUS_OK);
            CHECK(!updateBusHysteresis(&hyst2, &dec2, 3000ull));
            CHECK(!updateBusHysteresis(&hyst2, &dec2, 3063ull));
            CHECK(hyst2.cur_ddr_idx == 8u && hyst2.cur_llcc_idx == 5u);
            CHECK(updateBusHysteresis(&hyst2, &dec2, 3064ull));
            CHECK(!hyst2.down_pending && hyst2.cur_ddr_idx == 0u &&
                  encodeBusOppVote(hyst2.cur_ddr_idx, hyst2.cur_llcc_idx).ddrMhz == 547u);

            // Performance profile bus hysteresis: 0 ms immediate ramp-up + 400 ms DDR down-hold (Z74).
            CHECK(kPerfBusHystUpMs == 0ull && kPerfBusHystDownMs == 400ull);
            struct muyu_bus_hysteresis hystPerf = MUYU_BUS_HYST_INIT;
            CHECK(updateBusHysteresis(&hystPerf, &dec2, 4000ull, kPerfBusHystDownMs, kPerfBusHystUpMs));
            CHECK(hystPerf.cur_ddr_idx == 0u);
            CHECK(muyu_bus_vote(&arb2, MUYU_BUS_CLIENT_CPU, &v60, &dec2) == MUYU_BUS_OK);
            CHECK(updateBusHysteresis(&hystPerf, &dec2, 4001ull, kPerfBusHystDownMs, kPerfBusHystUpMs));
            CHECK(!hystPerf.up_pending && hystPerf.cur_ddr_idx == 8u && hystPerf.cur_llcc_idx == 5u);
            CHECK(muyu_bus_vote(&arb2, MUYU_BUS_CLIENT_CPU, &vIdle, &dec2) == MUYU_BUS_OK);
            CHECK(!updateBusHysteresis(&hystPerf, &dec2, 5000ull, kPerfBusHystDownMs, kPerfBusHystUpMs));
            CHECK(hystPerf.down_pending && hystPerf.cur_ddr_idx == 8u && hystPerf.cur_llcc_idx == 5u);
            CHECK(!updateBusHysteresis(&hystPerf, &dec2, 5399ull, kPerfBusHystDownMs, kPerfBusHystUpMs));
            CHECK(hystPerf.down_pending && hystPerf.cur_ddr_idx == 8u && hystPerf.cur_llcc_idx == 5u);
            CHECK(updateBusHysteresis(&hystPerf, &dec2, 5400ull, kPerfBusHystDownMs, kPerfBusHystUpMs));
            CHECK(!hystPerf.down_pending && hystPerf.cur_ddr_idx == 0u &&
                  encodeBusOppVote(hystPerf.cur_ddr_idx, hystPerf.cur_llcc_idx).ddrMhz == 547u);
        }

        // 8. Dual-profile BusDCVS poll cadence (Z74-fix): Profile::Performance screen-on (!panelDark)
        //    polls at 25 ms (zero splsched wakeups), while Balanced/Battery and panelDark keep
        //    conservative 250 ms idle / 50 ms interactive / 200 ms darkPark / 1000 ms s2idle.
        {
            CHECK(kPerfScreenOnPollMs == 25ull);
            // Performance + screen on (!panelDark): 25 ms regardless of interactive flag.
            CHECK(governorPollIntervalMs(false, false, false, false, true) == 25ull);
            CHECK(governorPollIntervalMs(false, false, false, true, true) == 25ull);
            // Performance + panelDark (screen off, settling): keeps 250 ms.
            CHECK(governorPollIntervalMs(false, false, true, false, true) == 250ull);
            // Balanced/Battery (!perfMode): keeps 250 ms idle and 50 ms interactive.
            CHECK(governorPollIntervalMs(false, false, false, false, false) == 250ull);
            CHECK(governorPollIntervalMs(false, false, false, true, false) == 50ull);
            CHECK(governorPollIntervalMs(false, false, true, false, false) == 250ull);
            // Dark-parked (with or without sysSleeping): 200 ms / 1000 ms even if perfMode=true.
            CHECK(governorPollIntervalMs(true, false, true, false, true) == 200ull);
            CHECK(governorPollIntervalMs(true, true, true, false, true) == 1000ull);
            CHECK(governorPollIntervalMs(true, false, true, false, false) == 200ull);
            CHECK(governorPollIntervalMs(true, true, true, false, false) == 1000ull);
        }
    }
}

static void testWaveS0WakeThrottleCacheAndLaunchBoost() {
    // 1. InputWakeThrottle: eliminates 125 Hz touch signalChange() storm while atomically
    //    updating the frame-hold timestamp on every 8 ms touch event.
    {
        InputWakeThrottle th{};
        uint64_t frameStamp = 0ull;
        uint32_t wakes = 0u;
        // Simulate 1 second of 125 Hz (8 ms) touch events starting at t = 1000 ms.
        for (uint64_t t = 1000ull; t <= 2000ull; t += 8ull) {
            if (th.shouldWake(t, &frameStamp)) ++wakes;
            CHECK(frameStamp == t); // frame-hold timestamp ALWAYS updated immediately
        }
        // First wake at 1000, then every >= 200 ms (1200, 1400, 1600, 1800, 2000) -> 6 wakes (<= 5 Hz steady-state) vs 126!
        CHECK(wakes == 6u);
        // Out-of-order / slightly older timestamp does not regress frameStamp or spuriously wake.
        CHECK(!th.shouldWake(1950ull, &frameStamp));
        CHECK(frameStamp == 2000ull);
        // Reset (panel wake / sleep resume) allows immediate wakeup on next touch.
        th.reset();
        CHECK(th.shouldWake(2008ull, &frameStamp));
        CHECK(frameStamp == 2008ull);
    }

    // 2. BusVoteChangeTracker: suppresses redundant signalChange() when effective decision is unchanged.
    {
        BusVoteChangeTracker tr{};
        struct muyu_bus_arbiter arb = MUYU_BUS_ARBITER_INIT;
        struct muyu_bus_decision dec = MUYU_BUS_DECISION_INIT;
        CHECK(muyu_bus_init(&arb) == MUYU_BUS_OK);
        const struct muyu_bus_vote vDisp = {6000000ull, 6000000ull, false, true};
        CHECK(muyu_bus_vote(&arb, MUYU_BUS_CLIENT_DISPLAY, &vDisp, &dec) == MUYU_BUS_OK);
        CHECK(tr.changed(dec));   // first vote wakes
        CHECK(!tr.changed(dec));  // identical repeat does NOT wake

        // Repeated identical votes from another client below display/CPU floor do NOT wake.
        const struct muyu_bus_vote vUfsLow = {1000000ull, 1000000ull, false, true};
        CHECK(muyu_bus_vote(&arb, MUYU_BUS_CLIENT_UFS, &vUfsLow, &dec) == MUYU_BUS_OK);
        CHECK(!tr.changed(dec));  // ddr_idx, llcc_idx, disp_*, gpu_kbps all unchanged

        // Higher GPU vote changes gpu_kbps / ddr_idx -> wakes once, then suppresses repeats.
        const struct muyu_bus_vote vGpu = {20000000ull, 20000000ull, true, true};
        CHECK(muyu_bus_vote(&arb, MUYU_BUS_CLIENT_GPU, &vGpu, &dec) == MUYU_BUS_OK);
        CHECK(tr.changed(dec));
        CHECK(!tr.changed(dec));

        // Display MM0 bandwidth change wakes even if ddr_idx stays dominated by GPU.
        const struct muyu_bus_vote vDisp2 = {9000000ull, 9000000ull, false, true};
        CHECK(muyu_bus_vote(&arb, MUYU_BUS_CLIENT_DISPLAY, &vDisp2, &dec) == MUYU_BUS_OK);
        CHECK(tr.changed(dec));
        CHECK(!tr.changed(dec));

        // observe() syncs CPU vote changes; reset() forces next vote to wake.
        tr.observe(dec);
        CHECK(!tr.changed(dec));
        tr.reset();
        CHECK(tr.changed(dec));

        // deinit() (pre-start / torn-down lock) safely falls back to returning true without crashing.
        tr.deinit();
        CHECK(tr.changed(dec));
        CHECK(tr.changed(dec));
        tr.reset();
        tr.observe(dec);
        CHECK(tr.changed(dec));

        // init() restores deduplication cleanly.
        CHECK(tr.init());
        CHECK(tr.changed(dec));
        CHECK(!tr.changed(dec));

        // Multi-threaded contention across changed() / observe() / reset() under ASan+UBSan.
        std::vector<std::thread> workers;
        for (unsigned tid = 0; tid < 4u; ++tid) {
            workers.emplace_back([&tr, tid]() {
                for (unsigned i = 0; i < 500u; ++i) {
                    struct muyu_bus_decision d = MUYU_BUS_DECISION_INIT;
                    d.ddr_idx = (i + tid) % 4u;
                    d.llcc_idx = (i + tid) % 3u;
                    d.disp_avg_kbps = uint64_t((i % 5u) * 1000000ull);
                    d.disp_peak_kbps = d.disp_avg_kbps * 2ull;
                    d.gpu_kbps = uint64_t(((i + tid) % 6u) * 2000000ull);
                    (void)tr.changed(d);
                    if ((i % 17u) == 0u) tr.observe(d);
                    if ((i % 53u) == 0u) tr.reset();
                }
            });
        }
        for (auto &w : workers) w.join();
    }

    // 3. BatteryLookupCachePolicy: caches AppleSmartBattery lookup for 10 s instead of 1 s scans.
    {
        BatteryLookupCachePolicy cache{};
        // Initial boot: needs lookup at t = 0.
        CHECK(cache.needsLookup(0ull, false, false));
        cache.recordResult(0ull, false); // not attached yet during early boot
        CHECK(!cache.needsLookup(500ull, false, false));
        CHECK(cache.needsLookup(1000ull, false, false)); // 1 s early-boot retry
        cache.recordResult(1000ull, true); // found!
        // Cached hit holds for full 10 s (no IORegistry scan at 2s..10.999s).
        CHECK(!cache.needsLookup(2000ull, true, false));
        CHECK(!cache.needsLookup(10999ull, true, false));
        CHECK(cache.needsLookup(11000ull, true, false)); // 10 s TTL expired
        // Inactive service forces immediate re-lookup even within TTL.
        cache.recordResult(11000ull, true);
        CHECK(!cache.needsLookup(12000ull, true, false));
        CHECK(cache.needsLookup(12000ull, true, true));
        // Post-boot miss backs off for full 10 s (never 1 Hz scan on batteryless setups).
        cache.recordResult(20000ull, false);
        CHECK(!cache.needsLookup(25000ull, false, false));
        CHECK(cache.needsLookup(30000ull, false, false));
    }

    // 4. App-launch boost (KAUTH_FILEOP_EXEC 1500 ms) path filter and policy.
    {
        CHECK(isAppLaunchPath("/Applications/Safari.app/Contents/MacOS/Safari"));
        CHECK(isAppLaunchPath("/System/Applications/Notes.app/Contents/MacOS/Notes"));
        CHECK(!isAppLaunchPath("/Applications/Foo.app/Contents/XPCServices/Helper.xpc/Contents/MacOS/Helper"));
        CHECK(!isAppLaunchPath("/System/Library/Frameworks/WebKit.framework/Versions/A/XPCServices/com.apple.WebKit.WebContent.xpc/Contents/MacOS/WebContent"));
        CHECK(!isAppLaunchPath("/usr/bin/ls"));
        CHECK(!isAppLaunchPath(nullptr));
        CHECK(!isAppLaunchPath(""));

        LaunchBoostPolicy lb{};
        CHECK(lb.activeUntilMs(1000ull, false) == 0ull);
        CHECK(lb.floorKhz(1u, 1000ull, 0u, false) == 0u);
        // First trigger returns true (wakes governorThread) and holds for 1500 ms.
        CHECK(lb.trigger(1000ull, false));
        CHECK(lb.activeUntilMs(1000ull, false) == 2500ull);
        // Re-trigger while active extends deadline without spurious extra wake.
        CHECK(!lb.trigger(1200ull, false));
        CHECK(lb.activeUntilMs(1200ull, false) == 2700ull);
        // Subordinate to thermal cap in both kHz and pct modes.
        CHECK(lb.floorKhz(2u, 2000ull, 3014400u, false) == kLaunchBoostFloorKhz[2]);
        CHECK(lb.floorKhz(2u, 2000ull, 1800000u, false) == 1800000u);
        CHECK(lb.floorPct(1u, 2000ull, 60u, false) == 60u);
        // Clean expiry at deadline.
        CHECK(lb.activeUntilMs(2699ull, false) == 2700ull);
        CHECK(lb.activeUntilMs(2700ull, false) == 0ull);
        CHECK(lb.floorKhz(1u, 2700ull, 0u, false) == 0u);
        // Blocked during sleep/darkPark/disabled.
        CHECK(!lb.trigger(3000ull, true));
        CHECK(lb.suppressed == 1ull && lb.activeUntilMs(3000ull, false) == 0ull);
        CHECK(lb.trigger(3000ull, false));
        CHECK(lb.activeUntilMs(3100ull, true) == 0ull); // cleared on entering dark/sleep
        CHECK(lb.activeUntilMs(3100ull, false) == 0ull);
    }
}

static void testBusCommit() {
    BusCommit s;
    uint64_t now = 0;
    const BusTarget low = BusTarget::indexed(0, 0);
    const BusTarget high = BusTarget::indexed(8, 5);
    CHECK(BusTarget::indexed(~0u, ~0u) == high);
    for (auto t : {high, low, BusTarget::legacy(BusTier::Mid), BusTarget::legacy(BusTier::High)}) {
        const auto first = s.begin(t, now);
        CHECK(first != 0 && !s.confirmed && !s.begin(t, now));
        CHECK(!s.finish(first, 49, now));
        CHECK(!s.confirmed && s.failures == 1 && s.retryAt > now);
        CHECK(!s.begin(t, now));
        now = s.retryAt;
        const auto retry = s.begin(t, now);
        CHECK(retry && retry != first);
        CHECK(!s.finish(first, 0, now) && !s.confirmed);
        CHECK(s.finish(retry, 0, now) && s.confirmed && s.applied == t);
        CHECK(!s.retryAt && !s.begin(t, ++now));
    }
    const auto stale = s.begin(high, ++now);
    const auto changed = s.begin(low, ++now);
    CHECK(!s.finish(stale, 0, now) && !s.confirmed);
    s.invalidate();  // system sleep
    CHECK(!s.finish(changed, 0, now));
    const auto replay = s.begin(s.target, now);
    CHECK(!s.finish(replay, 49, now) && !s.confirmed);
    now = s.retryAt;
    CHECK(s.finish(s.begin(low, now), 0, now) && s.applied == low);
    for (unsigned i = 0; i < BusCommit::kAttemptLimit; ++i) {
        const auto id = s.begin(high, now);
        CHECK(id && !s.finish(id, 6, now));
        CHECK(!s.confirmed && s.applied == low);
        now += 1000;
    }
    CHECK(!s.retryAt && !s.begin(high, now));
    CHECK(s.begin(low, now));  // unknown hardware: re-send even the last good value
}

static void testCpuBusBurst() {
    CpuBusBurst b{};
    for (unsigned flags = 0; flags < 8; ++flags) {
        const bool frames = flags & 1u, touch = flags & 2u, dragging = flags & 4u;
        CHECK(!b.allowed(0,frames,touch,dragging));
        CHECK(b.allowed(1,frames,touch,dragging));
        CHECK(b.allowed(2,frames,touch,dragging) == (flags == 0));
        CHECK(!b.allowed(3,frames,touch,dragging));
        CHECK(!b.allowed(~0u,frames,touch,dragging));
    }
    auto migrating = makeBusyPct(10,22,0);
    migrating.pMaxBusyPct = 46u;
    // A Turnip submit inside the hold interval must discard both the
    // supplemental vote and sampling boost even without a fresh CPU sample.
    b.observe(10,b.allowed(2,false,false,false),true,makeBusyPct(0,50,0));
    CHECK(b.peak && b.tracking);
    b.observe(18,b.allowed(2,true,false,false),false,migrating);
    CHECK(!b.peak && !b.tracking && !b.priorBusy && !b.sampleMs);
    CHECK(b.pollMs(250,b.allowed(2,true,false,false))==250);
    b.observe(20,b.allowed(2,false,false,false),false,migrating);
    CHECK(!b.peak && !b.tracking);
    b.observe(50,true,true,migrating);
    CHECK(!b.peak && b.tracking && b.pollMs(250,true)==50);
    b.observe(58,true,false,migrating);
    CHECK(!b.peak);
    b.observe(100,true,true,migrating);
    CHECK(b.peak && b.pollMs(25,true)==25);
    b.observe(108,true,false,migrating);
    CHECK(b.peak);
    b.observe(109,false,false,migrating); // eligibility lost before next load tick
    CHECK(!b.peak && !b.tracking && b.pollMs(250,false)==250);
    b.observe(150,true,true,migrating);
    CHECK(!b.peak);
    b.observe(301,true,true,migrating);
    CHECK(!b.peak);
    b.observe(351,true,true,migrating);
    CHECK(b.peak);
    b.observe(100,true,false,migrating);
    CHECK(!b.peak && !b.tracking);
    b.observe(250,true,true,makeBusyPct(0,38,0));
    CHECK(b.peak);
    b.observe(401,true,false,migrating);
    CHECK(!b.peak);
    b.observe(500,true,true,makeBusyPct(100,0,75));
    CHECK(b.peak);
    b.observe(550,true,true,makeBusyPct(100,0,0));
    CHECK(!b.peak && b.tracking);
    auto single = makeBusyPct(0,19,0);
    single.pMaxBusyPct = 75;
    b.observe(600,true,true,single);
    CHECK(b.peak);
    b.observe(650,true,true,makeEventRates(9999,9999,9999));
    CHECK(!b.peak && !b.tracking);
    b.observe(700,true,true,makeBusyPct(0,0,0));
    CHECK(!b.peak && !b.tracking && b.pollMs(250,true)==100);
    for (unsigned p=0; p<=100; p+=5)
        for (unsigned x=0; x<=100; x+=5) {
            auto sample=makeBusyPct(0,p,x);
            sample.pMaxBusyPct = static_cast<uint8_t>(p);
            b.observe(1000,false,true,sample);
            CHECK(!b.peak && !b.tracking);
            b.observe(1050,true,true,sample);
            CHECK(b.peak == (4*p+x>=150 || p>=75 || x>=75));
            b.observe(1100,true,true,sample);
            CHECK(b.peak == (4*p+x>=85 || x>=75));
            b.observe(1150,true,true,makeBusyPct(0,0,101));
            CHECK(!b.peak && !b.tracking);
        }
}

int main() {
    testCpuBusBurst();
    testBusCommit();
    testDarkParkPolicy();
    testBusOppEncoding();
    testWaveS0WakeThrottleCacheAndLaunchBoost();
    if (gFails != 0) {
        std::fprintf(stderr, "muyu_dark_bus_opp_host: %d FAILURES\n", gFails);
        return 1;
    }
    std::printf("muyu_dark_bus_opp_host: ALL PASSED\n");
    return 0;
}
