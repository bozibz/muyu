// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests (ASan + UBSan) for SM8635 predictive cpuidle governor wiring
// (mirrors osfmk/arm64/piano_cpuidle_pred.h and drivers/common/power/MuyuCpuidleGov.h).
#include "../../../common/power/MuyuCpuidleGov.h"

#include <cstdio>
#include <cstdint>

namespace {

int gFailures = 0;

#define CHECK(expr)                                                               \
    do {                                                                          \
        if (!(expr)) {                                                            \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);  \
            ++gFailures;                                                          \
        }                                                                         \
    } while (0)

// Exact overflow-free counter-to-us helper matching piano_cpuidle_pred_ticks_to_us().
uint64_t ticksToUs(uint64_t t0, uint64_t t1, uint64_t freqHz, bool *clampedOut) {
    if (t1 <= t0 || freqHz == 0ULL) {
        if (clampedOut) *clampedOut = true;
        return 0ULL;
    }
    const uint64_t delta = t1 - t0;
    if (delta > MUYU_CPUIDLE_GOV_MAX_SPAN_US) {
        if (clampedOut) *clampedOut = true;
        return 0ULL;
    }
    const uint64_t secs = delta / freqHz;
    const uint64_t rem = delta % freqHz;
    if (clampedOut) *clampedOut = false;
    return (secs * 1000000ULL) + ((rem * 1000000ULL) / freqHz);
}

void testTicksToUsOverflowAndClamp() {
    bool clamped = false;
    // 19.2 MHz SM8635 CNTVCT_EL0: 19,200 ticks == 1000 us.
    CHECK(ticksToUs(1000ULL, 1000ULL + 19200ULL, 19200000ULL, &clamped) == 1000ULL && !clamped);
    // 100 days uptime delta without 64-bit multiplication overflow:
    const uint64_t hundredDaysTicks = 19200000ULL * 86400ULL * 100ULL;
    CHECK(ticksToUs(500ULL, 500ULL + hundredDaysTicks, 19200000ULL, &clamped) == 8640000000000ULL && !clamped);
    // Zero / inverted / zero-freq / wrapped spans clamp cleanly.
    CHECK(ticksToUs(100ULL, 100ULL, 19200000ULL, &clamped) == 0ULL && clamped);
    CHECK(ticksToUs(200ULL, 100ULL, 19200000ULL, &clamped) == 0ULL && clamped);
    CHECK(ticksToUs(100ULL, 200ULL, 0ULL, &clamped) == 0ULL && clamped);
    CHECK(ticksToUs(0ULL, UINT64_MAX, 19200000ULL, &clamped) == 0ULL && clamped);
}

void testRollbackModeZeroExactLegacyBypass() {
    struct muyu_cpuidle_gov gov {};
    muyu_cpuidle_gov_init(&gov);
    muyu_cpuidle_gov_set_mode(&gov, MUYU_CPUIDLE_GOV_MODE_LEGACY);

    // Feed a heavy short-intercept storm on CPU 0 (E-core).
    for (int i = 0; i < 8; ++i) {
        muyu_cpuidle_gov_record(&gov, 0u, 20000u, 400u, false);
    }

    struct muyu_cpuidle_gov_input in {};
    in.cpu = 0u;
    in.max_level = MUYU_CPUIDLE_STATE_L3_OFF;
    in.timer_us = 20000u;
    in.all_timer_us = 20000u;
    in.idle_mask = 0xffu;
    in.all_mask = 0xffu;
    in.latency_limit_us = UINT32_MAX;

    // Mode 0 (muyu-cpuidle-gov=0 rollback) MUST NOT cap below hard_level.
    const auto d0 = muyu_cpuidle_gov_select(&gov, &in);
    CHECK(d0.level == MUYU_CPUIDLE_STATE_L3_OFF);
    CHECK(d0.hard_level == MUYU_CPUIDLE_STATE_L3_OFF);
    CHECK(!d0.predicted_capped);
    CHECK(gov.cpus[0].stats.blocked_by_predicted_short == 0u);
}

void testPredictiveStormCapAndQuietRecovery() {
    struct muyu_cpuidle_gov gov {};
    muyu_cpuidle_gov_init(&gov);
    muyu_cpuidle_gov_set_mode(&gov, MUYU_CPUIDLE_GOV_MODE_PREDICTIVE);

    struct muyu_cpuidle_gov_input in {};
    in.cpu = 0u;
    in.max_level = MUYU_CPUIDLE_STATE_L3_OFF;
    in.timer_us = 20000u;
    in.all_timer_us = 20000u;
    in.idle_mask = 0xffu;
    in.all_mask = 0xffu;
    in.latency_limit_us = UINT32_MAX;

    // Cold start (empty ring) enters hard_level cleanly.
    const auto cold = muyu_cpuidle_gov_select(&gov, &in);
    CHECK(cold.level == MUYU_CPUIDLE_STATE_L3_OFF && !cold.predicted_capped);

    // Non-timer intercept storm (~400 us wakes when 20 ms planned) caps down to WFI.
    for (int i = 0; i < 6; ++i) {
        muyu_cpuidle_gov_record(&gov, 0u, 20000u, 400u, false);
    }
    const auto storm = muyu_cpuidle_gov_select(&gov, &in);
    CHECK(storm.hard_level == MUYU_CPUIDLE_STATE_L3_OFF);
    CHECK(storm.level == MUYU_CPUIDLE_STATE_WFI);
    CHECK(storm.predicted_capped);
    CHECK(gov.cpus[0].stats.blocked_by_predicted_short == 1u);

    // Unanimous 8/8 quiet timer-hit recovery restores full l3-off depth without stale lock-in.
    for (int i = 0; i < 8; ++i) {
        muyu_cpuidle_gov_record(&gov, 0u, 20000u, 18000u, true);
    }
    const auto recovered = muyu_cpuidle_gov_select(&gov, &in);
    CHECK(recovered.level == MUYU_CPUIDLE_STATE_L3_OFF);
    CHECK(!recovered.predicted_capped);
}

void testStrictDownwardCapAndApc1Guard() {
    struct muyu_cpuidle_gov gov {};
    muyu_cpuidle_gov_init(&gov);
    muyu_cpuidle_gov_set_mode(&gov, MUYU_CPUIDLE_GOV_MODE_PREDICTIVE);

    // CPU 7 (X4 Prime) capped to pc (level 1) under default apc1_railpc=0.
    // Even after long quiet hits, predictor can NEVER exceed hard_level (1).
    for (int i = 0; i < 8; ++i) {
        muyu_cpuidle_gov_record(&gov, 7u, 50000u, 45000u, true);
    }
    struct muyu_cpuidle_gov_input in {};
    in.cpu = 7u;
    in.max_level = MUYU_CPUIDLE_STATE_PC; // APC1 rail-pc guard
    in.timer_us = 50000u;
    in.all_timer_us = 50000u;
    in.idle_mask = 0xffu;
    in.all_mask = 0xffu;
    in.latency_limit_us = UINT32_MAX;

    const auto d = muyu_cpuidle_gov_select(&gov, &in);
    CHECK(d.level <= d.hard_level);
    CHECK(d.level == MUYU_CPUIDLE_STATE_PC);
    CHECK(!d.predicted_capped);

    // Latency hold blocks pc (X4 pc exit = 1200 us > 500 us) -> WFI.
    in.latency_limit_us = 500u;
    const auto dLat = muyu_cpuidle_gov_select(&gov, &in);
    CHECK(dLat.hard_level == MUYU_CPUIDLE_STATE_WFI);
    CHECK(dLat.level == MUYU_CPUIDLE_STATE_WFI);
}

void testSm8635CxRetBinOrder() {
    const auto *tab = muyu_cpuidle_gov_states_e();
    // cx-ret residency (8550) < l3-off residency (9144): 8800 us must classify into rail-pc (2), NOT cx-ret (4).
    CHECK(muyu_cpuidle_gov_bin_for_us(tab, 8800u) == MUYU_CPUIDLE_STATE_RAIL_PC);
    CHECK(muyu_cpuidle_gov_bin_for_us(tab, 9200u) == MUYU_CPUIDLE_STATE_CX_RET);
    CHECK(muyu_cpuidle_gov_bin_for_us(tab, 11000u) == MUYU_CPUIDLE_STATE_LLCC_OFF);
}

} // namespace

int main() {
    testTicksToUsOverflowAndClamp();
    testRollbackModeZeroExactLegacyBypass();
    testPredictiveStormCapAndQuietRecovery();
    testStrictDownwardCapAndApc1Guard();
    testSm8635CxRetBinOrder();
    if (gFailures != 0) {
        std::fprintf(stderr, "muyu_cpuidle_pred_host: %d failures\n", gFailures);
        return 1;
    }
    std::printf("muyu_cpuidle_pred_host: ALL PASSED\n");
    return 0;
}
