// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests (ASan + UBSan) for SM8635 dynamic sched_edge CLPC-like feedback
// (MuyuSchedEdgeDynamic.h + faithful XNU sched_edge_config_verify() invariant checks).
#include "../MuyuSchedEdgeDynamic.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

using namespace muyu_sched_edge;

namespace {

int gFailures = 0;

#define CHECK(expr)                                                               \
    do {                                                                          \
        if (!(expr)) {                                                            \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);  \
            ++gFailures;                                                          \
        }                                                                         \
    } while (0)

// SM8635 pset ID layout: pset 0 = E (3x A520), pset 1 = M (4x A720), pset 2 = P (1x X4).
constexpr uint32_t kNumPsets = 3u;
constexpr uint32_t kPsetTypeById[kNumPsets] = {kPsetE, kPsetM, kPsetP};

struct EdgeMatrix {
    EdgeParams e[kNumPsets][kNumPsets][kBucketMax]{};
};

EdgeMatrix buildMatrix(EdgeProfile profile) {
    EdgeMatrix m{};
    for (uint32_t src = 0; src < kNumPsets; ++src) {
        for (uint32_t dst = 0; dst < kNumPsets; ++dst) {
            for (uint32_t b = 0; b < kBucketMax; ++b) {
                EdgeParams p = edgeParamsForProfile(profile, kPsetTypeById[src], kPsetTypeById[dst], b);
                // Mirror CONFIG_SCHED_PERF_ISLANDS P->M weight adjustment in sched_clutch.c
                if (kPsetTypeById[src] == kPsetP && kPsetTypeById[dst] == kPsetM) {
                    CHECK(p.weight >= dst);
                    p.weight -= dst;
                }
                m.e[src][dst][b] = p;
            }
        }
    }
    return m;
}

// Exact mirror of XNU sched_edge_config_verify_non_decreasing_qos_strictness().
bool verifyNonDecreasingQos(const EdgeMatrix &m) {
    bool pass = true;
    for (uint32_t src = 0; src < kNumPsets; ++src) {
        for (uint32_t dst = 0; dst < kNumPsets; ++dst) {
            for (uint32_t b = 1; b < kBucketMax; ++b) {
                const auto &cur = m.e[src][dst][b];
                const auto &hi = m.e[src][dst][b - 1];
                if ((cur.migrationAllowed && !hi.migrationAllowed) ||
                    (cur.stealAllowed && !hi.stealAllowed)) {
                    std::fprintf(stderr, "QoS strictness violation src=%u dst=%u b=%u\n", src, dst, b);
                    pass = false;
                }
            }
        }
    }
    return pass;
}

// Exact mirror of XNU sched_edge_config_verify_transitive_traverse().
bool verifyTransitiveTraverse(const EdgeMatrix &m, uint32_t dst, uint32_t curr,
                              uint32_t qos, bool visited[kNumPsets]) {
    if (visited[curr]) return true;
    visited[curr] = true;
    bool pass = true;
    for (uint32_t next = 0; next < kNumPsets; ++next) {
        if (next == curr) continue;
        if (m.e[next][curr][qos].migrationAllowed) {
            if (next != dst) {
                const auto &direct = m.e[next][dst][qos];
                if (!direct.migrationAllowed || !direct.stealAllowed) {
                    std::fprintf(stderr, "Transitivity violation next=%u -> curr=%u -> dst=%u qos=%u\n",
                                 next, curr, dst, qos);
                    pass = false;
                }
            }
            pass = verifyTransitiveTraverse(m, dst, next, qos, visited) && pass;
        }
    }
    return pass;
}

// Exact mirror of XNU sched_edge_config_verify().
bool schedEdgeConfigVerify(const EdgeMatrix &m) {
    bool pass = verifyNonDecreasingQos(m);
    for (uint32_t dst = 0; dst < kNumPsets; ++dst) {
        for (uint32_t b = 0; b < kBucketMax; ++b) {
            bool visited[kNumPsets] = {};
            pass = verifyTransitiveTraverse(m, dst, dst, b, visited) && pass;
        }
    }
    return pass;
}

void testAllProfilesPassVerify() {
    for (EdgeProfile prof : {EdgeProfile::Balanced, EdgeProfile::Low, EdgeProfile::Performance}) {
        const EdgeMatrix m = buildMatrix(prof);
        CHECK(schedEdgeConfigVerify(m));
    }
}

void testBalancedMatchesExactStaticZ68dDefaults() {
    // Exact static v-z68d weights: P->M=16, M->P=24 (FIXPRI..DF), M->E=48, P->E=64, E->M=64, E->P=80 (FIXPRI..DF).
    for (uint32_t b = 0; b < kBucketMax; ++b) {
        const auto pm = edgeParamsForProfile(EdgeProfile::Balanced, kPsetP, kPsetM, b);
        const auto me = edgeParamsForProfile(EdgeProfile::Balanced, kPsetM, kPsetE, b);
        const auto pe = edgeParamsForProfile(EdgeProfile::Balanced, kPsetP, kPsetE, b);
        const auto em = edgeParamsForProfile(EdgeProfile::Balanced, kPsetE, kPsetM, b);
        const auto mp = edgeParamsForProfile(EdgeProfile::Balanced, kPsetM, kPsetP, b);
        const auto ep = edgeParamsForProfile(EdgeProfile::Balanced, kPsetE, kPsetP, b);
        CHECK(pm.weight == 16u && pm.migrationAllowed && pm.stealAllowed);
        CHECK(me.weight == 48u && me.migrationAllowed && me.stealAllowed);
        CHECK(pe.weight == 64u && pe.migrationAllowed && pe.stealAllowed);
        CHECK(em.weight == 64u && em.migrationAllowed && em.stealAllowed);
        if (b <= kBucketDf) {
            CHECK(mp.weight == 24u && mp.migrationAllowed && mp.stealAllowed);
            CHECK(ep.weight == 80u && ep.migrationAllowed && ep.stealAllowed);
        } else {
            CHECK(!mp.migrationAllowed && !mp.stealAllowed);
            CHECK(!ep.migrationAllowed && !ep.stealAllowed);
        }
    }
}

void testLowProfileDiscouragesEtoMandX4Wake() {
    // Low profile blocks UT/BG E->M completely and raises FIXPRI..DF E->M/E->P/M->P.
    for (uint32_t b = kBucketUt; b < kBucketMax; ++b) {
        const auto em = edgeParamsForProfile(EdgeProfile::Low, kPsetE, kPsetM, b);
        const auto ep = edgeParamsForProfile(EdgeProfile::Low, kPsetE, kPsetP, b);
        const auto mp = edgeParamsForProfile(EdgeProfile::Low, kPsetM, kPsetP, b);
        CHECK(!em.migrationAllowed && !em.stealAllowed);
        CHECK(!ep.migrationAllowed && !ep.stealAllowed);
        CHECK(!mp.migrationAllowed && !mp.stealAllowed);
    }
    const auto emDf = edgeParamsForProfile(EdgeProfile::Low, kPsetE, kPsetM, kBucketDf);
    const auto epDf = edgeParamsForProfile(EdgeProfile::Low, kPsetE, kPsetP, kBucketDf);
    const auto meDf = edgeParamsForProfile(EdgeProfile::Low, kPsetM, kPsetE, kBucketDf);
    const auto mpDf = edgeParamsForProfile(EdgeProfile::Low, kPsetM, kPsetP, kBucketDf);
    const auto balEm = edgeParamsForProfile(EdgeProfile::Balanced, kPsetE, kPsetM, kBucketDf);
    const auto balEp = edgeParamsForProfile(EdgeProfile::Balanced, kPsetE, kPsetP, kBucketDf);
    CHECK(emDf.migrationAllowed && emDf.weight > balEm.weight);
    CHECK(epDf.migrationAllowed && epDf.weight > balEp.weight && epDf.weight > emDf.weight);
    // In Low power, saturated M prefers spilling to E (32) before waking Super X4 (56).
    CHECK(meDf.weight < mpDf.weight);
}

void testPerformanceProfileEnablesResponsiveMtoPAndProtectsX4FromUtBg() {
    for (uint32_t b = 0; b <= kBucketDf; ++b) {
        const auto mp = edgeParamsForProfile(EdgeProfile::Performance, kPsetM, kPsetP, b);
        const auto pm = edgeParamsForProfile(EdgeProfile::Performance, kPsetP, kPsetM, b);
        const auto me = edgeParamsForProfile(EdgeProfile::Performance, kPsetM, kPsetE, b);
        const auto balMp = edgeParamsForProfile(EdgeProfile::Balanced, kPsetM, kPsetP, b);
        CHECK(mp.migrationAllowed && mp.stealAllowed && mp.weight < balMp.weight);
        CHECK(mp.weight == 12u && pm.weight == 12u);
        CHECK(mp.weight < me.weight); // M spills onto X4 well before E-cores on 4-5T bursts
    }
    for (uint32_t b = kBucketUt; b < kBucketMax; ++b) {
        const auto mp = edgeParamsForProfile(EdgeProfile::Performance, kPsetM, kPsetP, b);
        const auto ep = edgeParamsForProfile(EdgeProfile::Performance, kPsetE, kPsetP, b);
        CHECK(!mp.migrationAllowed && !mp.stealAllowed);
        CHECK(!ep.migrationAllowed && !ep.stealAllowed);
    }
}

void testThermalProfileMappingAndRollback() {
    // armcpu-edge-dynamic=0 MUST always select Balanced (exact v-z68d static defaults).
    CHECK(selectProfile(ThermalProfile::Low, false, 0, false) == EdgeProfile::Balanced);
    CHECK(selectProfile(ThermalProfile::Park, true, 4, false) == EdgeProfile::Balanced);
    CHECK(selectProfile(ThermalProfile::Performance, false, 0, false) == EdgeProfile::Balanced);

    // Dynamic=1 mappings.
    CHECK(selectProfile(ThermalProfile::Low, false, 0, true) == EdgeProfile::Low);
    CHECK(selectProfile(ThermalProfile::Park, false, 0, true) == EdgeProfile::Low);
    CHECK(selectProfile(ThermalProfile::Performance, true, 0, true) == EdgeProfile::Low);
    CHECK(selectProfile(ThermalProfile::AC, false, 3, true) == EdgeProfile::Low);
    CHECK(selectProfile(ThermalProfile::Performance, false, 0, true) == EdgeProfile::Performance);
    CHECK(selectProfile(ThermalProfile::Performance, false, 1, true) == EdgeProfile::Performance);
    CHECK(selectProfile(ThermalProfile::Performance, false, 2, true) == EdgeProfile::Balanced);
    CHECK(selectProfile(ThermalProfile::AC, false, 0, true) == EdgeProfile::Balanced);
    CHECK(selectProfile(ThermalProfile::Battery, false, 0, true) == EdgeProfile::Balanced);
    CHECK(selectProfile(ThermalProfile::Unknown, false, 0, true) == EdgeProfile::Balanced);

    // Controller deduplication & rollback transition behavior.
    Controller ctrl{};
    uint32_t applied = 99u;
    uint32_t calls = 0u;
    auto apply = [&](uint32_t p) -> bool {
        applied = p;
        ++calls;
        return true;
    };

    CHECK(ctrl.sync(ThermalProfile::Performance, false, 0, true, apply));
    CHECK(applied == uint32_t(EdgeProfile::Performance) && calls == 1u);
    // Steady state: zero kernel calls.
    CHECK(!ctrl.sync(ThermalProfile::Performance, false, 0, true, apply));
    CHECK(calls == 1u);
    // Drop to Low on darkPark.
    CHECK(ctrl.sync(ThermalProfile::Performance, true, 0, true, apply));
    CHECK(applied == uint32_t(EdgeProfile::Low) && calls == 2u);
    // Rollback armcpu-edge-dynamic=0 restores Balanced immediately.
    CHECK(ctrl.sync(ThermalProfile::Low, true, 0, false, apply));
    CHECK(applied == uint32_t(EdgeProfile::Balanced) && calls == 3u);
    CHECK(std::strcmp(profileName(applied), "balanced") == 0);
}

} // namespace

int main() {
    testAllProfilesPassVerify();
    testBalancedMatchesExactStaticZ68dDefaults();
    testLowProfileDiscouragesEtoMandX4Wake();
    testPerformanceProfileEnablesResponsiveMtoPAndProtectsX4FromUtBg();
    testThermalProfileMappingAndRollback();
    if (gFailures != 0) {
        std::fprintf(stderr, "muyu_sched_edge_dynamic_host: %d failures\n", gFailures);
        return 1;
    }
    std::printf("muyu_sched_edge_dynamic_host: ALL PASSED\n");
    return 0;
}
