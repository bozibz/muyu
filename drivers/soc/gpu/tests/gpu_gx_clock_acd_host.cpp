// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests (ASan + UBSan) for Z76-A:
//   - 3-mode sheng-gpu-acd (0=off, 1=stock, 2=mild) OPP/ACD table + HFI startup encoding/execution
//   - Post-ACD GX clock counter delta math (32/48/64-bit wrap, reset rejection, overflow safety)
//   - muyuGpuTurnipCanReadGx()-guarded MMIO reads and end-to-end sampleGxClock / sysctl formatting
//   - MuyuGpuTurnipDcvs active floor under muyu-thermal-performance=1 (uncapped 1100 MHz L11)
#include "AdrenoHfi.h"
#include "AdrenoHfiStartup.h"
#include "ShengGmuVotes.h"
#include "MuyuGpuGxClock.h"
#include "MuyuGpuGovernor.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int gFails = 0;
#define CHECK(expr)                                                            \
    do {                                                                       \
        if (!(expr)) {                                                         \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
            ++gFails;                                                          \
        }                                                                      \
    } while (0)

namespace {

// Minimal SM8635-compatible ARC/BCM cmd-db aux fixtures for ShengGmuBuildStartup().
const uint8_t kArcTable[] = {
    0x00, 0x00, 0x38, 0x00, 0x40, 0x00, 0x80, 0x00,
    0xc0, 0x00, 0xe0, 0x00, 0x00, 0x01, 0x40, 0x01,
    0x80, 0x01, 0x90, 0x01, 0xa0, 0x01, 0xb0, 0x01,
};
// unit=1000 (0x000003e8), width=4 (0x0004), vcd=0, pad=0
const uint8_t kBcmAux0[8] = {0xe8, 0x03, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00};
const uint8_t kBcmAux1[8] = {0xe8, 0x03, 0x00, 0x00, 0x04, 0x00, 0x01, 0x00};
const uint8_t kBcmAux2[8] = {0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x02, 0x00};

ShengGmuVoteInputs makeVoteInputs(unsigned acdMode)
{
    ShengGmuVoteInputs in{};
    in.chip_id = 0x43030b00u;
    in.gfx = {kArcTable, sizeof kArcTable};
    in.mx = {kArcTable, sizeof kArcTable};
    in.cx = {kArcTable, sizeof kArcTable};
    in.gmxc = {nullptr, 0};
    in.gmxc_present = 0u;
    in.sh0 = {0x50000u, {kBcmAux0, sizeof kBcmAux0}};
    in.mc0 = {0x50004u, {kBcmAux1, sizeof kBcmAux1}};
    in.acv = {0x50008u, {kBcmAux2, sizeof kBcmAux2}};
    in.cn0_address = 0x50030u;
    in.enable_acd = acdMode;
    in.enable_ifpc = 0u;
    return in;
}

struct AlignedShared {
    std::vector<uint8_t> backing;
    volatile uint32_t *ptr = nullptr;
    AlignedShared() : backing(16384 + 4096, 0)
    {
        uintptr_t raw = reinterpret_cast<uintptr_t>(backing.data());
        uintptr_t aligned = (raw + 4095u) & ~uintptr_t(4095u);
        ptr = reinterpret_cast<volatile uint32_t *>(aligned);
    }
};

struct MockHfiEnv {
    AlignedShared mem;
    uint64_t clock_us = 1000;
    std::vector<uint32_t> seen_msg_ids;

    static int onNotify(void *cookie)
    {
        auto *env = static_cast<MockHfiEnv *>(cookie);
        volatile uint32_t *q0 = env->mem.ptr + 6;
        volatile uint32_t *q1 = env->mem.ptr + 6 + 12;
        volatile uint32_t *data0 = env->mem.ptr + 1024;
        volatile uint32_t *data1 = env->mem.ptr + 2048;

        const uint32_t r0 = q0[10];
        const uint32_t w0 = q0[11];
        if (r0 != w0) {
            const uint32_t cmd_hdr = data0[r0];
            env->seen_msg_ids.push_back(cmd_hdr & 0xffu);
            q0[10] = w0;
            const uint32_t w1 = q1[11];
            const uint32_t seq = (cmd_hdr >> 20) & 0xfffu;
            data1[(w1 + 0) & 1023u] = (seq << 20) | (3u << 8) | 101u;
            data1[(w1 + 1) & 1023u] = cmd_hdr;
            data1[(w1 + 2) & 1023u] = 0u;
            data1[(w1 + 3) & 1023u] = 0xfafafafau;
            q1[11] = (w1 + 4u) & 1023u;
        }
        return 0;
    }
    static int nowUs(void *cookie, uint64_t *out)
    {
        *out = static_cast<MockHfiEnv *>(cookie)->clock_us;
        return 0;
    }
    static int waitUs(void *cookie, unsigned us)
    {
        static_cast<MockHfiEnv *>(cookie)->clock_us += us;
        return 0;
    }
    static int checkHealth(void *) { return 0; }
};

void testAcdModesAndStartup()
{
    // Mode resolution: 0=off, 1=stock, 2=mild, unknown -> fail-safe stock (1).
    CHECK(ShengGmuResolveAcdMode(0u) == SHENG_GMU_ACD_OFF);
    CHECK(ShengGmuResolveAcdMode(1u) == SHENG_GMU_ACD_STOCK);
    CHECK(ShengGmuResolveAcdMode(2u) == SHENG_GMU_ACD_MILD);
    CHECK(ShengGmuResolveAcdMode(3u) == SHENG_GMU_ACD_STOCK);
    CHECK(ShengGmuResolveAcdMode(99u) == SHENG_GMU_ACD_STOCK);
    CHECK(ShengGmuResolveAcdMode(UINT32_MAX) == SHENG_GMU_ACD_STOCK);

    // Nominal OPP MHz lookup.
    CHECK(ShengGmuOppMhz(0u) == 0u);
    CHECK(ShengGmuOppMhz(1u) == 255u);
    CHECK(ShengGmuOppMhz(7u) == 835u);
    CHECK(ShengGmuOppMhz(9u) == 950u);
    CHECK(ShengGmuOppMhz(10u) == 1000u);
    CHECK(ShengGmuOppMhz(11u) == 1100u);
    CHECK(ShengGmuOppMhz(12u) == 0u);

    // Per-level ACD word checks across all 3 modes.
    for (unsigned lvl = 0u; lvl <= 12u; ++lvl) {
        CHECK(ShengGmuAcdWordForLevel(SHENG_GMU_ACD_OFF, lvl) == 0u);
        CHECK(ShengGmuAcdWordForLevel(3u, lvl) == 0u);
    }
    CHECK(ShengGmuAcdWordForLevel(SHENG_GMU_ACD_STOCK, 0u) == 0u);
    CHECK(ShengGmuAcdWordForLevel(SHENG_GMU_ACD_STOCK, 1u) == 0x882f5ffdu);
    CHECK(ShengGmuAcdWordForLevel(SHENG_GMU_ACD_STOCK, 7u) == 0xa8285ffdu);
    CHECK(ShengGmuAcdWordForLevel(SHENG_GMU_ACD_STOCK, 8u) == 0xa8285ffdu);
    CHECK(ShengGmuAcdWordForLevel(SHENG_GMU_ACD_STOCK, 9u) == 0xa8285ffdu);
    CHECK(ShengGmuAcdWordForLevel(SHENG_GMU_ACD_STOCK, 10u) == 0xa02f5ffdu);
    CHECK(ShengGmuAcdWordForLevel(SHENG_GMU_ACD_STOCK, 11u) == 0xa02f5ffdu);
    CHECK(ShengGmuAcdWordForLevel(SHENG_GMU_ACD_STOCK, 12u) == 0u);

    // Mild ACD preserves L1..L9 verbatim and uses verified L7-L9 0xa8285ffd at L10 & L11.
    for (unsigned lvl = 1u; lvl <= 9u; ++lvl) {
        CHECK(ShengGmuAcdWordForLevel(SHENG_GMU_ACD_MILD, lvl) ==
              ShengGmuAcdWordForLevel(SHENG_GMU_ACD_STOCK, lvl));
    }
    CHECK(ShengGmuAcdWordForLevel(SHENG_GMU_ACD_MILD, 10u) == 0xa8285ffdu);
    CHECK(ShengGmuAcdWordForLevel(SHENG_GMU_ACD_MILD, 11u) == 0xa8285ffdu);

    // Mode 0 (off): zero ACD table, HFI startup skips ACD stages cleanly.
    {
        const ShengGmuVoteInputs in = makeVoteInputs(SHENG_GMU_ACD_OFF);
        AdrenoHfiStartupConfig cfg{};
        CHECK(ShengGmuBuildStartup(&in, &cfg) == AdrenoHfiStartupSuccess);
        CHECK(cfg.gpu_count == 12u);
        CHECK(cfg.acd_enable_mask == 0u);
        CHECK(cfg.acd_count == 0u);
        CHECK(cfg.acd_version == 0u);
        CHECK(cfg.acd_stride == 0u);
        for (unsigned i = 0; i < 32u; ++i)
            CHECK(cfg.acd_data[i] == 0u);
        CHECK(AdrenoHfiStartupValidate(&cfg) == AdrenoHfiStartupSuccess);

        MockHfiEnv env;
        AdrenoHfi hfi{};
        CHECK(AdrenoHfiInitializeStopped(&hfi, env.mem.ptr, 16384, 0x60800000ull, &env, MockHfiEnv::onNotify) ==
              AdrenoHfiSuccess);
        AdrenoHfiStartup startup{};
        AdrenoHfiStartupResult res{};
        const AdrenoHfiStartupServices svc{&env, MockHfiEnv::nowUs, MockHfiEnv::waitUs, MockHfiEnv::checkHealth,
                                           100, 100, 50000, 2000000};
        CHECK(AdrenoHfiStartupRun(&startup, &hfi, &cfg, &svc, &res) == AdrenoHfiStartupSuccess);
        CHECK(res.stage == AdrenoHfiStageComplete);
        CHECK((res.acknowledged_stages & (1u << AdrenoHfiStageAcdEnable)) == 0u);
        CHECK((res.acknowledged_stages & (1u << AdrenoHfiStageAcdTable)) == 0u);
        for (uint32_t id : env.seen_msg_ids) {
            CHECK(id != 7u);  // HFI_H2F_MSG_ACD never sent when acd=0
            CHECK(id != 11u); // FEATURE_CTRL(ACD/IFPC) never sent when acd=0 & ifpc=0
        }
    }

    // Mode 1 (stock): L7..L9 = 0xa8285ffd, L10..L11 = 0xa02f5ffd.
    {
        const ShengGmuVoteInputs in = makeVoteInputs(SHENG_GMU_ACD_STOCK);
        AdrenoHfiStartupConfig cfg{};
        CHECK(ShengGmuBuildStartup(&in, &cfg) == AdrenoHfiStartupSuccess);
        CHECK(cfg.acd_enable_mask == 0x0ffeu);
        CHECK(cfg.acd_count == 11u);
        CHECK(cfg.acd_version == 1u);
        CHECK(cfg.acd_stride == 1u);
        CHECK(cfg.acd_data[6] == 0xa8285ffdu);  // L7 (835 MHz)
        CHECK(cfg.acd_data[7] == 0xa8285ffdu);  // L8 (900 MHz)
        CHECK(cfg.acd_data[8] == 0xa8285ffdu);  // L9 (950 MHz)
        CHECK(cfg.acd_data[9] == 0xa02f5ffdu);  // L10 (1000 MHz)
        CHECK(cfg.acd_data[10] == 0xa02f5ffdu); // L11 (1100 MHz)
        for (unsigned i = 11u; i < 32u; ++i)
            CHECK(cfg.acd_data[i] == 0u);

        uint32_t msgId = 0u, payload[159] = {};
        size_t words = 0u;
        CHECK(AdrenoHfiStartupEncode(&cfg, AdrenoHfiStageAcdTable, &msgId, payload, 159, &words) ==
              AdrenoHfiStartupSuccess);
        CHECK(msgId == 7u && words == 36u);
        CHECK(payload[0] == 1u && payload[1] == 0x0ffeu && payload[2] == 1u && payload[3] == 11u);
        CHECK(payload[4 + 9] == 0xa02f5ffdu && payload[4 + 10] == 0xa02f5ffdu);
    }

    // Mode 2 (mild): L1..L9 stock, L10..L11 = verified L7-L9 0xa8285ffd; HFI startup completes cleanly.
    {
        const ShengGmuVoteInputs in = makeVoteInputs(SHENG_GMU_ACD_MILD);
        AdrenoHfiStartupConfig cfg{};
        CHECK(ShengGmuBuildStartup(&in, &cfg) == AdrenoHfiStartupSuccess);
        CHECK(cfg.acd_enable_mask == 0x0ffeu);
        CHECK(cfg.acd_count == 11u);
        CHECK(cfg.acd_version == 1u);
        CHECK(cfg.acd_stride == 1u);
        CHECK(cfg.acd_data[0] == 0x882f5ffdu);  // L1
        CHECK(cfg.acd_data[6] == 0xa8285ffdu);  // L7
        CHECK(cfg.acd_data[8] == 0xa8285ffdu);  // L9
        CHECK(cfg.acd_data[9] == 0xa8285ffdu);  // L10 mild
        CHECK(cfg.acd_data[10] == 0xa8285ffdu); // L11 mild

        uint32_t msgId = 0u, payload[159] = {};
        size_t words = 0u;
        CHECK(AdrenoHfiStartupEncode(&cfg, AdrenoHfiStageAcdTable, &msgId, payload, 159, &words) ==
              AdrenoHfiStartupSuccess);
        CHECK(msgId == 7u && words == 36u);
        CHECK(payload[4 + 9] == 0xa8285ffdu && payload[4 + 10] == 0xa8285ffdu);

        MockHfiEnv env;
        AdrenoHfi hfi{};
        CHECK(AdrenoHfiInitializeStopped(&hfi, env.mem.ptr, 16384, 0x60800000ull, &env, MockHfiEnv::onNotify) ==
              AdrenoHfiSuccess);
        AdrenoHfiStartup startup{};
        AdrenoHfiStartupResult res{};
        const AdrenoHfiStartupServices svc{&env, MockHfiEnv::nowUs, MockHfiEnv::waitUs, MockHfiEnv::checkHealth,
                                           100, 100, 50000, 2000000};
        CHECK(AdrenoHfiStartupRun(&startup, &hfi, &cfg, &svc, &res) == AdrenoHfiStartupSuccess);
        CHECK(res.stage == AdrenoHfiStageComplete);
        CHECK((res.acknowledged_stages & (1u << AdrenoHfiStageAcdEnable)) != 0u);
        CHECK((res.acknowledged_stages & (1u << AdrenoHfiStageAcdTable)) != 0u);
    }

    // Invalid mode 3 in ShengGmuBuildStartup must fail closed and leave output untouched.
    {
        const ShengGmuVoteInputs in = makeVoteInputs(3u);
        AdrenoHfiStartupConfig cfg{};
        cfg.gpu_count = 7u;
        CHECK(ShengGmuBuildStartup(&in, &cfg) == AdrenoHfiStartupInvalid);
        CHECK(cfg.gpu_count == 7u);
    }
}

void testGxCounterMathAndWraps()
{
    using namespace muyu_gpu_gx_clock;

    constexpr uint64_t kWin8Ms = 8000000ull;

    // 1. Nominal busy frequencies & ACD-drooped clock.
    bool valid = false;
    CHECK(computeGxMhz(1000ull, 1000ull + 8800000ull, kWin8Ms, &valid) == 1100u && valid);
    CHECK(computeGxMhz(1000ull, 1000ull + 7600000ull, kWin8Ms, &valid) == 950u && valid);
    CHECK(computeGxMhz(1000ull, 1000ull + 7096000ull, kWin8Ms, &valid) == 887u && valid);
    CHECK(computeGxMhz(1000ull, 1000ull + 2040000ull, kWin8Ms, &valid) == 255u && valid);

    // 2. Idle / clock-gated zero delta -> 0 MHz (valid=true).
    CHECK(computeGxMhz(0x12345678ull, 0x12345678ull, kWin8Ms, &valid) == 0u && valid);

    // 3. 32-bit wraparound (LO wraps with HI == 0).
    {
        const uint64_t c0 = 0xFFFFF000ull;
        const uint64_t c1 = uint32_t(c0 + 8800000ull); // wraps past 2^32
        CHECK(c1 < c0);
        CHECK(computeGxMhz(c0, c1, kWin8Ms, &valid) == 1100u && valid);
    }

    // 4. 48-bit wraparound (A7xx RBBM_PERFCTR 48-bit counter width).
    {
        const uint64_t c0 = 0x0000FFFFFFFFF000ull;
        const uint64_t c1 = (c0 + 8800000ull) & kMask48;
        CHECK(c1 < c0);
        CHECK(computeGxMhz(c0, c1, kWin8Ms, &valid) == 1100u && valid);
    }

    // 5. 64-bit wraparound.
    {
        const uint64_t c0 = 0xFFFFFFFFFFFFF000ull;
        const uint64_t c1 = c0 + 8800000ull;
        CHECK(c1 < c0);
        CHECK(computeGxMhz(c0, c1, kWin8Ms, &valid) == 1100u && valid);
    }

    // 6. Hardware counter reset (IFPC collapse or GPU reset mid-window): c1 < c0 far from wrap boundary.
    CHECK(computeGxMhz(0x0000001050000000ull, 0x500ull, kWin8Ms, &valid) == 0u && !valid);
    CHECK(computeGxMhz(0x50000000ull, 0x100ull, kWin8Ms, &valid) == 0u && !valid);

    // 7. Bus abort / implausible jump (> 3000 MHz sanity ceiling).
    CHECK(computeGxMhz(0x1000ull, 0xdeadbeefull, kWin8Ms, &valid) == 0u && !valid);

    // 8. Zero dtNs guard (no divide-by-zero).
    CHECK(computeGxMhz(100ull, 200ull, 0ull, &valid) == 0u && !valid);

    // 9. Very large delta / dtNs overflow-safe branch (no UB or 64-bit wrap).
    {
        const uint64_t hugeDtNs = UINT64_C(20000000000000000); // 2e16 ns
        const uint64_t hugeDelta = UINT64_C(22000000000000000); // 1100 MHz
        CHECK(computeGxMhz(0ull, hugeDelta, hugeDtNs, &valid) == 1100u && valid);
    }

    // 10. XO busy % calculation (19.2 MHz = 153,600 ticks in 8 ms).
    CHECK(computeXoBusyPct(1000ull, 1000ull, kWin8Ms) == 0u);
    CHECK(computeXoBusyPct(1000ull, 500ull, kWin8Ms) == 0u);
    CHECK(computeXoBusyPct(1000ull, 1000ull + 76800ull, kWin8Ms) == 50u);
    CHECK(computeXoBusyPct(1000ull, 1000ull + 153600ull, kWin8Ms) == 100u);
    CHECK(computeXoBusyPct(1000ull, 1000ull + 300000ull, kWin8Ms) == 100u);
    CHECK(computeXoBusyPct(1000ull, 1000ull + 153600ull, 0ull) == 0u);
}

void testGuardedMmioAndSampling()
{
    using namespace muyu_gpu_gx_clock;

    // 1. Power-state guard: NEVER touches GX MMIO when suspended, cx_on=false, or gx_on=false.
    {
        unsigned reads = 0u, writes = 0u;
        auto rd = [&](uint32_t) -> uint32_t { ++reads; return 0u; };
        auto wr = [&](uint32_t, uint32_t) { ++writes; };
        uint64_t cycles = 123u;
        CHECK(!readGxAlwaysCountGuarded(true, true, true, rd, wr, true, &cycles) && cycles == 0ull);
        CHECK(!readGxAlwaysCountGuarded(false, false, true, rd, wr, true, &cycles) && cycles == 0ull);
        CHECK(!readGxAlwaysCountGuarded(false, true, false, rd, wr, true, &cycles) && cycles == 0ull);
        CHECK(reads == 0u && writes == 0u);
    }

    // 2. Selector & PERFCTR_CNTL arming on t0 vs mismatch rejection on t1.
    {
        uint32_t cntl = 0u;
        uint32_t sel13 = 7u;
        uint32_t lo = 0x12345678u;
        uint32_t hi = 0x0000abcd;
        auto rd = [&](uint32_t reg) -> uint32_t {
            if (reg == kRegRbbmPerfctrCntl) return cntl;
            if (reg == kRegCpPerfctrSel13) return sel13;
            if (reg == kRegRbbmPerfctrCp13Lo) return lo;
            if (reg == kRegRbbmPerfctrCp13Hi) return hi;
            return 0xdeadbeefu;
        };
        auto wr = [&](uint32_t reg, uint32_t val) {
            if (reg == kRegRbbmPerfctrCntl) cntl = val;
            if (reg == kRegCpPerfctrSel13) sel13 = val;
        };
        uint64_t cycles = 0ull;
        // t1 (allowArmSelector=false) refuses when CNTL=0 or SEL!=0.
        CHECK(!readGxAlwaysCountGuarded(false, true, true, rd, wr, false, &cycles));
        // t0 (allowArmSelector=true) enables CNTL bit0 and selects CP_ALWAYS_COUNT (0).
        CHECK(readGxAlwaysCountGuarded(false, true, true, rd, wr, true, &cycles));
        CHECK((cntl & 1u) == 1u && sel13 == 0u);
        CHECK(cycles == ((uint64_t(hi) << 32) | lo));
        // If selector changes mid-window, t1 rejects cleanly.
        sel13 = 5u;
        CHECK(!readGxAlwaysCountGuarded(false, true, true, rd, wr, false, &cycles));
    }

    // 3. Unstable hi/lo/hi read retries and recovers on stable second attempt.
    {
        unsigned hiReads = 0u;
        auto rd = [&](uint32_t reg) -> uint32_t {
            if (reg == kRegRbbmPerfctrCp13Hi) {
                ++hiReads;
                return hiReads == 1u ? 1u : 2u; // first attempt tears 1->2, second reads 2->2
            }
            if (reg == kRegRbbmPerfctrCp13Lo) return 0x42u;
            return 0u;
        };
        uint64_t val = 0ull;
        CHECK(readPerfCounter64(rd, kRegRbbmPerfctrCp13Lo, &val));
        CHECK(val == ((UINT64_C(2) << 32) | 0x42u));
    }

    // 4. End-to-end sampleGxClock + formatGxClockSample across busy, parked, mid-window suspend, and restart.
    struct MockSampler {
        bool awake0 = true;
        bool awake1 = true;
        uint32_t epoch0 = 1u;
        uint32_t epoch1 = 1u;
        uint32_t voteLevel = 11u;
        uint32_t acdMode = SHENG_GMU_ACD_MILD;
        uint64_t cycles0 = 1000000ull;
        uint64_t cycles1 = 1000000ull + 8720000ull; // 1090 MHz over 8 ms
        uint64_t xo0 = 50000ull;
        uint64_t xo1 = 50000ull + 152064ull; // 99% busy
        unsigned calls = 0u;
        unsigned sleeps = 0u;

        static void readMeta(void *c, GxClockSample *out)
        {
            auto *m = static_cast<MockSampler *>(c);
            out->vote_level = m->voteLevel;
            out->vote_mhz = ShengGmuOppMhz(m->voteLevel);
            out->acd_mode = m->acdMode;
            out->acd_word = ShengGmuAcdWordForLevel(m->acdMode, m->voteLevel);
        }
        static bool snapshot(void *c, bool allowArm, GxClockSnapshot *out)
        {
            auto *m = static_cast<MockSampler *>(c);
            const unsigned idx = m->calls++;
            if (idx == 0u) {
                CHECK(allowArm);
                if (!m->awake0) return false;
                out->now_ns = 1000000000ull;
                out->cycles = m->cycles0;
                out->xo_busy_ticks = m->xo0;
                out->epoch = m->epoch0;
            } else {
                CHECK(!allowArm);
                if (!m->awake1) return false;
                out->now_ns = 1008000000ull;
                out->cycles = m->cycles1;
                out->xo_busy_ticks = m->xo1;
                out->epoch = m->epoch1;
            }
            out->vote_level = m->voteLevel;
            out->vote_mhz = ShengGmuOppMhz(m->voteLevel);
            out->acd_mode = m->acdMode;
            out->acd_word = ShengGmuAcdWordForLevel(m->acdMode, m->voteLevel);
            return true;
        }
        static void sleepMs(void *c, uint32_t)
        {
            ++static_cast<MockSampler *>(c)->sleeps;
        }
    };

    // 4a. Awake busy L11 with mild ACD.
    {
        MockSampler m;
        const GxClockSampleOps ops{&m, MockSampler::readMeta, MockSampler::snapshot, MockSampler::sleepMs};
        const GxClockSample s = sampleGxClock(ops);
        CHECK(m.sleeps == 1u);
        CHECK(s.gx_on == 1u && s.gx_mhz == 1090u && s.busy_pct == 99u);
        CHECK(s.vote_level == 11u && s.vote_mhz == 1100u);
        CHECK(s.acd_mode == 2u && s.acd_word == 0xa8285ffdu);
        char buf[160] = {};
        const size_t n = formatGxClockSample(s, buf, sizeof buf);
        CHECK(n == std::strlen(buf));
        CHECK(std::string(buf) ==
              "gx_mhz=1090 vote_level=11 vote_mhz=1100 acd_mode=2 acd_word=0xa8285ffd busy_pct=99 gx_on=1");

        // Small buffer truncation safety (never writes out of bounds, always NUL-terminated).
        char tiny[16] = {};
        const size_t tn = formatGxClockSample(s, tiny, sizeof tiny);
        CHECK(tn == 15u && tiny[15] == '\0');
    }

    // 4b. Parked/IFPC-off -> zero sleep, gx_mhz=0, gx_on=0, metadata preserved.
    {
        MockSampler m;
        m.awake0 = false;
        m.acdMode = SHENG_GMU_ACD_OFF;
        const GxClockSampleOps ops{&m, MockSampler::readMeta, MockSampler::snapshot, MockSampler::sleepMs};
        const GxClockSample s = sampleGxClock(ops);
        CHECK(m.sleeps == 0u);
        CHECK(s.gx_on == 0u && s.gx_mhz == 0u && s.busy_pct == 0u);
        CHECK(s.vote_level == 11u && s.vote_mhz == 1100u && s.acd_mode == 0u && s.acd_word == 0u);
        char buf[160] = {};
        (void)formatGxClockSample(s, buf, sizeof buf);
        CHECK(std::string(buf) ==
              "gx_mhz=0 vote_level=11 vote_mhz=1100 acd_mode=0 acd_word=0x0 busy_pct=0 gx_on=0");
    }

    // 4c. Mid-window collapse/suspend (t0 awake, t1 parked) -> clean 0 MHz / gx_on=0.
    {
        MockSampler m;
        m.awake1 = false;
        const GxClockSampleOps ops{&m, MockSampler::readMeta, MockSampler::snapshot, MockSampler::sleepMs};
        const GxClockSample s = sampleGxClock(ops);
        CHECK(m.sleeps == 1u);
        CHECK(s.gx_on == 0u && s.gx_mhz == 0u && s.busy_pct == 0u);
    }

    // 4d. Mid-window GPU restart epoch bump -> clean 0 MHz / gx_on=0.
    {
        MockSampler m;
        m.epoch1 = 2u;
        const GxClockSampleOps ops{&m, MockSampler::readMeta, MockSampler::snapshot, MockSampler::sleepMs};
        const GxClockSample s = sampleGxClock(ops);
        CHECK(s.gx_on == 0u && s.gx_mhz == 0u && s.busy_pct == 0u);
    }
}

void testPerformanceModeUncappedL11()
{
    // Verify stock sheng-gpu-acd=1 (0xa02f5ffd at L10/L11) default contract is preserved.
    static_assert(SHENG_GMU_ACD_STOCK == 1u);
    CHECK(ShengGmuResolveAcdMode(SHENG_GMU_ACD_STOCK) == SHENG_GMU_ACD_STOCK);
    CHECK(ShengGmuAcdWordForLevel(SHENG_GMU_ACD_STOCK, 10u) == 0xa02f5ffdu);
    CHECK(ShengGmuAcdWordForLevel(SHENG_GMU_ACD_STOCK, 11u) == 0xa02f5ffdu);

    // Verify muyu-thermal-performance=1 resolves active floor to L11 (1100 MHz) with no hidden cap.
    const unsigned perfFloor = muyuGpuResolveActiveFloorLevel(/*perfProfile=*/true, false, 0u, 11u);
    CHECK(perfFloor == 11u);
    MuyuGpuTurnipDcvs::setRuntimeActiveFloor(uint8_t(perfFloor), kMuyuGpuDefaultActiveHoldMs);

    MuyuGpuTurnipDcvs dcvs;
    MuyuGpuTurnipDcvsConfig cfg{};
    cfg.floorLevel = 1u;
    cfg.topLevel = 11u;
    dcvs.init(cfg, 1u, 1000000000ull);
    CHECK(dcvs.activeFloorLevel() == 11u);

    // Cool CPU (cpuStage == 0): first active submit immediately requests L11 (1100 MHz).
    dcvs.noteSubmit(1001000000ull);
    const MuyuGpuTurnipDcvsDecision dec = dcvs.step(1002000000ull, 2000000ull, 2000000ull, true, 1u);
    CHECK(dec.wantLevel == 11u);
    CHECK(dec.activeFloorHeld);
    CHECK(MuyuGpuTurnipDcvs::khzOf(dec.wantLevel) == 1100000u);

    // Hot CPU (cpuStage >= 1): light UI compositor frames (10%, 40%, queueDepth=1) MUST NOT engage
    // activeFloor=11 (prevents simultaneous 100 C CPU 8T + 1100 MHz idle-UI GPU spike).
    MuyuGpuTurnipDcvs hotCpu;
    hotCpu.setCpuThermalStage(1u);
    uint64_t t = 2000000000ull;
    hotCpu.init(cfg, 1u, t, /*preserveCeilings=*/true);
    CHECK(hotCpu.cpuThermalStage() == 1u);

    hotCpu.noteSubmit(t);
    t += 16000000ull;
    auto dLight10 = hotCpu.step(t, 16000000ull, 1600000ull /* 10% */, false, 1u);
    CHECK(!dLight10.activeFloorHeld && dLight10.wantLevel < 11u);
    hotCpu.commitVote(dLight10.wantLevel, t, true);

    hotCpu.noteSubmit(t);
    t += 16000000ull;
    auto dLight44 = hotCpu.step(t, 16000000ull, 7040000ull /* 44% */, false, 1u);
    CHECK(!dLight44.activeFloorHeld && dLight44.wantLevel < 11u);
    hotCpu.commitVote(dLight44.wantLevel, t, true);

    // Hot CPU + real GPU load (busy >= 45%) engages L11 (1100 MHz) cleanly!
    hotCpu.noteSubmit(t);
    t += 16000000ull;
    auto dHeavy45 = hotCpu.step(t, 16000000ull, 7200000ull /* 45% */, true, 1u);
    CHECK(dHeavy45.activeFloorHeld && dHeavy45.wantLevel == 11u);
    hotCpu.commitVote(dHeavy45.wantLevel, t, true);

    // Performance smooth GPU thermal caps (L10=1000 MHz, L7=835 MHz NOM_L1, L1=255 MHz) bound L11
    // immediately even on a short 2 ms mid-window thermal wakeup (without waiting for 16 ms XO window).
    hotCpu.setCeilingSlot(0u, 10u);
    t += 2000000ull;
    auto dCap10 = hotCpu.step(t, 2000000ull, 2000000ull, true, 2u);
    CHECK(dCap10.wantLevel == 10u && dCap10.voteChanged && MuyuGpuTurnipDcvs::khzOf(dCap10.wantLevel) == 1000000u);
    hotCpu.commitVote(dCap10.wantLevel, t, true);
    hotCpu.setCeilingSlot(0u, 7u);
    t += 2000000ull;
    auto dCap7 = hotCpu.step(t, 2000000ull, 2000000ull, true, 2u);
    CHECK(dCap7.wantLevel == 7u && dCap7.voteChanged && MuyuGpuTurnipDcvs::khzOf(dCap7.wantLevel) == 835000u);
    hotCpu.commitVote(dCap7.wantLevel, t, true);
    hotCpu.setCeilingSlot(0u, 1u);
    t += 2000000ull;
    auto dCap1 = hotCpu.step(t, 2000000ull, 2000000ull, true, 2u);
    CHECK(dCap1.wantLevel == 1u && dCap1.voteChanged && MuyuGpuTurnipDcvs::khzOf(dCap1.wantLevel) == 255000u);
    hotCpu.commitVote(dCap1.wantLevel, t, true);
    t += 2000000ull;
    auto dSteady = hotCpu.step(t, 2000000ull, 2000000ull, true, 2u);
    CHECK(dSteady.wantLevel == 1u && !dSteady.voteChanged);

    // Hot CPU + queueDepth >= 2 engages L11 immediately even on a short 2 ms tick!
    MuyuGpuTurnipDcvs hotQ;
    hotQ.init(cfg, 1u, t);
    hotQ.setCpuThermalStage(2u);
    hotQ.noteSubmit(t);
    t += 2000000ull;
    auto dQueue2 = hotQ.step(t, 2000000ull, 400000ull, true, 2u);
    CHECK(dQueue2.activeFloorHeld && dQueue2.wantLevel == 11u);

    MuyuGpuTurnipDcvs::setRuntimeActiveFloor(0u, kMuyuGpuDefaultActiveHoldMs);
}

} // namespace

int main()
{
    testAcdModesAndStartup();
    testGxCounterMathAndWraps();
    testGuardedMmioAndSampling();
    testPerformanceModeUncappedL11();
    if (gFails)
        return 1;
    std::puts("gpu_gx_clock_acd_host: ALL PASSED");
    return 0;
}
