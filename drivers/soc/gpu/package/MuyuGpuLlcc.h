// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++20 SM8635 (cliffs / muyu, qcom,llcc-v50) GPU LLCC system-cache module.
// Verified 100% bit-for-bit against live SM8635 hardware telemetry, live FDT
// (/soc/cache-controller@25000000: compatible="qcom,cliffs-llcc","qcom,llcc-v50",
// cap-based-alloc-and-pwr-collapse), and stock llcc-qcom.ko cliffs_data (17 x 52 B).
// Zero IOKit dependencies so ASan/UBSan host unit tests exercise exact kernel logic.
#pragma once

#include <stdint.h>

namespace muyu_gpu_llcc {

// SM8635 LLCC hardware windows & offsets (verified on device DBGC log: status0=0x404004e9, banks=4).
static constexpr uint64_t kBank0CommonPhys = 0x25034000ull;
static constexpr uint32_t kBank0CommonSize = 0x1000u;
static constexpr uint64_t kBroadcastPhys = 0x25800000ull;
static constexpr uint32_t kBroadcastSize = 0x22000u;

static constexpr uint32_t kOffCommonHwInfo = 0x000u;
static constexpr uint32_t kOffCommonStatus0 = 0x00cu;
static constexpr uint32_t kOffAttr0Base = 0x21000u;       // + 8 * scid
static constexpr uint32_t kOffAttr1Base = 0x21004u;       // + 8 * scid
static constexpr uint32_t kOffAttr2Base = 0x21100u;       // + 4 * scid
static constexpr uint32_t kOffDisCap = 0x21f00u;
static constexpr uint32_t kOffWrScidEn = 0x21f20u;
static constexpr uint32_t kOffWrScidCacheEn = 0x21f2cu;

static constexpr uint32_t kActCtrlOff = 0x0u;
static constexpr uint32_t kActStatusOff = 0x4u;
static constexpr uint32_t kActClearOff = 0x8u;
static constexpr uint32_t kActCtrlAct = 0x2u;
static constexpr uint32_t kActCtrlTrig = 0x1u;
static constexpr uint32_t kStatusActive = 0x1u;
static constexpr uint32_t kStatusIdle = 0x2u;
static constexpr uint32_t kStatusActComplete = 0x10u;

// Adreno 735 (A740-gen) GBIF_SCACHE routing registers (dword offsets in GPU window):
// CNTL1 = all six 5-bit slots set to SCID 9 (0x1294a529); CNTL0 = enable bit 8 | (9 << 10) (0x2500).
static constexpr uint32_t kGbifScacheCntl0Reg = 0x3c01u;
static constexpr uint32_t kGbifScacheCntl1Reg = 0x3c02u;
static constexpr uint32_t kGbifScacheCntl0Gpu = 0x00002500u;
static constexpr uint32_t kGbifScacheCntl1Gpu = 0x1294a529u;

struct SliceCfg {
    uint32_t scid;
    uint32_t maxCapKiB;
    uint32_t prio;
    uint32_t fixed;
    uint32_t bonusWays;
    uint32_t resWays;
    uint32_t cacheMode;
    uint32_t probeWays;
    uint32_t wrScid;
    uint32_t wrCache;
    bool activate;
};

// Live-verified SM8635 stock llcc-qcom.ko `cliffs_data` slices (17 x 52 B table in .rodata,
// matching DT compatible = "qcom,cliffs-llcc", "qcom,llcc-v50"; note `cliffs7_data` only
// differs on ISLAND1=2048 KiB/res=0x00ff for reduced-cache SKU).
// Indices 0..3 preserve existing Telemetry.scidBefore/After slot layout for GpuPowerProbe.cpp:
//   [0] CPUSS   (usecase 1,  SCID 1,  3200 KiB, prio=0, fixed=0, bonus=0x3fff, res=0x0000, act_init=1)
//   [1] GPU     (usecase 12, SCID 9,  3200 KiB, prio=1, fixed=0, bonus=0x3fff, res=0x0000, wr_scid=1, wr_cache=1)
//   [2] GPUHTW  (usecase 11, SCID 11,  256 KiB, prio=1, fixed=1, bonus=0x3fff, res=0x0000)
//   [3] ISLAND1 (usecase 46, SCID 12, 3328 KiB, prio=7, fixed=1, bonus=0x0000, res=0x1fff, attrs only)
//   [4] MMUHWT  (usecase 13, SCID 18,  512 KiB, prio=1, fixed=1, bonus=0x3fff, res=0x0000, act_init=1)
//   [5] WRCACHE (usecase 31, SCID 31,  512 KiB, prio=1, fixed=1, bonus=0x3fff, res=0x0000, act_init=1)
static constexpr uint32_t kSliceCount = 6u;
static constexpr uint32_t kSliceIdxCpuss = 0u;
static constexpr uint32_t kSliceIdxGpu = 1u;
static constexpr uint32_t kSliceIdxGpuHtw = 2u;
static constexpr uint32_t kSliceIdxIsland1 = 3u;
static constexpr uint32_t kSliceIdxMmuHwt = 4u;
static constexpr uint32_t kSliceIdxWrCache = 5u;

static constexpr SliceCfg kSlices[kSliceCount] = {
    {1u,  3200u, 0u, 0u, 0x3fffu, 0x0000u, 0u, 0u, 0u, 0u, true},   // CPUSS   (usecase 1)
    {9u,  3200u, 1u, 0u, 0x3fffu, 0x0000u, 0u, 0u, 1u, 1u, true},   // GPU     (usecase 12)
    {11u, 256u,  1u, 1u, 0x3fffu, 0x0000u, 0u, 0u, 0u, 0u, true},   // GPUHTW  (usecase 11)
    {12u, 3328u, 7u, 1u, 0x0000u, 0x1fffu, 0u, 0u, 0u, 0u, false},  // ISLAND1 (usecase 46, attrs only)
    {18u, 512u,  1u, 1u, 0x3fffu, 0x0000u, 0u, 0u, 0u, 0u, true},   // MMUHWT  (usecase 13, act_init=1)
    {31u, 512u,  1u, 1u, 0x3fffu, 0x0000u, 0u, 0u, 0u, 0u, true},   // WRCACHE (usecase 31, act_init=1)
};

struct Ops {
    int (*readBank0)(void *cookie, uint32_t off, uint32_t *out);
    int (*readBcast)(void *cookie, uint32_t off, uint32_t *out);
    int (*writeBcast)(void *cookie, uint32_t off, uint32_t val);
    int (*readGpu)(void *cookie, uint32_t reg, uint32_t *out);
    int (*writeGpu)(void *cookie, uint32_t reg, uint32_t val);
    void (*barrier)(void *cookie);
    void (*delayUs)(void *cookie, uint32_t us);
};

struct Telemetry {
    uint32_t mode = 0;
    uint32_t hwInfo = 0;
    uint32_t status0 = 0;
    uint32_t numBanks = 0;
    uint32_t disCap = 0;
    uint32_t wrBefore = 0;
    uint32_t wrCacheBefore = 0;
    uint32_t wrAfter = 0;
    uint32_t wrCacheAfter = 0;
    uint32_t scidBefore[kSliceCount] = {};   // {1, 9, 11, 12, 18, 31}
    uint32_t scidAfter[kSliceCount] = {};
    uint32_t scid12Attr[3] = {};
    bool attrReadbackOk = false;
    bool wrReadbackOk = false;
    bool scid1Ok = false;
    bool scid9Ok = false;
    bool scid11Ok = false;
    bool scid18Ok = false;
    bool scid31Ok = false;
    uint32_t gbifCntl0Rb = 0;
    uint32_t gbifCntl1Rb = 0;
    bool gbifOk = false;
};

inline uint32_t computeAttr1(const SliceCfg &c, uint32_t numBanks) {
    if (!numBanks) return 0u;
    const uint32_t capPerBankLines = ((c.maxCapKiB << 10) / numBanks) >> 6;
    return c.cacheMode | (c.probeWays << 2) | (c.fixed << 3) | (c.prio << 4) | (capPerBankLines << 16);
}

inline bool activateSliceV50(const Ops *ops, void *cookie, uint32_t scid, bool v50Handshake, uint32_t *outSt) {
    const uint32_t base = scid << 12;
    uint32_t st = 0;
    if (ops->readBcast(cookie, base + kActStatusOff, &st) != 0) return false;
    if (v50Handshake && (st & kStatusActive) != 0u && (st & kStatusIdle) == 0u) {
        if (outSt) *outSt = st;
        return true;
    }
    if (ops->writeBcast(cookie, base + kActCtrlOff, kActCtrlAct | kActCtrlTrig) != 0) return false;
    ops->barrier(cookie);
    if (ops->writeBcast(cookie, base + kActCtrlOff, kActCtrlAct) != 0) return false;
    ops->barrier(cookie);

    const uint32_t maxPolls = v50Handshake ? 2000u : 500u;
    for (uint32_t i = 0; i < maxPolls; ++i) {
        if (ops->readBcast(cookie, base + kActStatusOff, &st) != 0) return false;
        if ((st & kStatusActComplete) != 0u) break;
        ops->delayUs(cookie, 10u);
    }
    if (!v50Handshake) {
        if (outSt) *outSt = st;
        return (st & kStatusActComplete) != 0u;
    }
    for (uint32_t i = 0; i < 2000u && (st & kStatusIdle) != 0u; ++i) {
        ops->delayUs(cookie, 10u);
        if (ops->readBcast(cookie, base + kActStatusOff, &st) != 0) return false;
    }
    if (ops->writeBcast(cookie, base + kActClearOff, 1u) != 0) return false;
    ops->barrier(cookie);
    if (ops->readBcast(cookie, base + kActStatusOff, &st) != 0) return false;
    if (outSt) *outSt = st;
    return (st & kStatusActive) != 0u && (st & kStatusIdle) == 0u;
}

inline bool initAndActivate(unsigned mode, const Ops *ops, void *cookie, Telemetry *out) {
    if (!out) return false;
    *out = Telemetry{};
    out->mode = mode;
    if (mode == 0u) return true;  // rollback: disabled, zero MMIO touches
    if (!ops || !ops->readBank0 || !ops->readBcast || !ops->writeBcast || !ops->barrier || !ops->delayUs)
        return false;

    if (ops->readBank0(cookie, kOffCommonHwInfo, &out->hwInfo) != 0 ||
        ops->readBank0(cookie, kOffCommonStatus0, &out->status0) != 0 ||
        ops->readBcast(cookie, kOffDisCap, &out->disCap) != 0 ||
        ops->readBcast(cookie, kOffWrScidEn, &out->wrBefore) != 0 ||
        ops->readBcast(cookie, kOffWrScidCacheEn, &out->wrCacheBefore) != 0) {
        return false;
    }
    out->numBanks = (out->status0 >> 28) & 0xfu;
    for (uint32_t i = 0; i < kSliceCount; ++i) {
        const uint32_t s = kSlices[i].scid;
        if (ops->readBcast(cookie, (s << 12) + kActStatusOff, &out->scidBefore[i]) != 0) return false;
        out->scidAfter[i] = out->scidBefore[i];
    }
    out->wrAfter = out->wrBefore;
    out->wrCacheAfter = out->wrCacheBefore;
    (void)ops->readBcast(cookie, kOffAttr0Base + 8u * 12u, &out->scid12Attr[0]);
    (void)ops->readBcast(cookie, kOffAttr1Base + 8u * 12u, &out->scid12Attr[1]);
    (void)ops->readBcast(cookie, kOffAttr2Base + 4u * 12u, &out->scid12Attr[2]);

    if (mode == 2u) return true;  // read-only telemetry probe

    if (mode == 1u) {
        out->scid9Ok = activateSliceV50(ops, cookie, 9u, false, &out->scidAfter[1]);
        out->scid11Ok = activateSliceV50(ops, cookie, 11u, false, &out->scidAfter[2]);
        return out->scid9Ok;
    }

    if (mode != 3u) return false;
    if (out->numBanks < 1u || out->numBanks > 4u) return false;

    uint32_t wrScid = out->wrBefore;
    uint32_t wrCache = out->wrCacheBefore;
    for (uint32_t i = 0; i < kSliceCount; ++i) {
        const SliceCfg &c = kSlices[i];
        const uint32_t attr1 = computeAttr1(c, out->numBanks);
        if (ops->writeBcast(cookie, kOffAttr1Base + 8u * c.scid, attr1) != 0) return false;
        ops->barrier(cookie);
        if (ops->writeBcast(cookie, kOffAttr0Base + 8u * c.scid, c.resWays) != 0) return false;
        ops->barrier(cookie);
        if (ops->writeBcast(cookie, kOffAttr2Base + 4u * c.scid, c.bonusWays) != 0) return false;
        ops->barrier(cookie);
        const uint32_t bit = 1u << c.scid;
        if (c.wrScid) wrScid |= bit; else wrScid &= ~bit;
        if (c.wrCache) wrCache |= bit; else wrCache &= ~bit;
    }
    if (ops->writeBcast(cookie, kOffWrScidEn, wrScid) != 0) return false;
    ops->barrier(cookie);
    if (ops->writeBcast(cookie, kOffWrScidCacheEn, wrCache) != 0) return false;
    ops->barrier(cookie);

    // Readback verification for all 6 configured slices + WRSC bitmaps.
    bool attrOk = true;
    for (uint32_t i = 0; i < kSliceCount; ++i) {
        const SliceCfg &c = kSlices[i];
        uint32_t rb0 = 0, rb1 = 0, rb2 = 0;
        if (ops->readBcast(cookie, kOffAttr0Base + 8u * c.scid, &rb0) != 0 ||
            ops->readBcast(cookie, kOffAttr1Base + 8u * c.scid, &rb1) != 0 ||
            ops->readBcast(cookie, kOffAttr2Base + 4u * c.scid, &rb2) != 0) {
            return false;
        }
        if (rb0 != c.resWays || rb1 != computeAttr1(c, out->numBanks) || rb2 != c.bonusWays)
            attrOk = false;
        if (c.scid == 12u) {
            out->scid12Attr[0] = rb0;
            out->scid12Attr[1] = rb1;
            out->scid12Attr[2] = rb2;
        }
    }
    out->attrReadbackOk = attrOk;
    if (ops->readBcast(cookie, kOffWrScidEn, &out->wrAfter) != 0 ||
        ops->readBcast(cookie, kOffWrScidCacheEn, &out->wrCacheAfter) != 0) {
        return false;
    }
    out->wrReadbackOk = (out->wrAfter == wrScid) && (out->wrCacheAfter == wrCache);

    out->scid1Ok = activateSliceV50(ops, cookie, 1u, true, &out->scidAfter[kSliceIdxCpuss]);
    out->scid9Ok = activateSliceV50(ops, cookie, 9u, true, &out->scidAfter[kSliceIdxGpu]);
    out->scid11Ok = activateSliceV50(ops, cookie, 11u, true, &out->scidAfter[kSliceIdxGpuHtw]);
    out->scid18Ok = activateSliceV50(ops, cookie, 18u, true, &out->scidAfter[kSliceIdxMmuHwt]);
    out->scid31Ok = activateSliceV50(ops, cookie, 31u, true, &out->scidAfter[kSliceIdxWrCache]);
    return out->scid9Ok;
}

// Post-s2idle (llcc-off) read-first verification + safe idempotent v50 reactivation.
// Live SM8635 FDT (/soc/cache-controller@25000000) sets `cap-based-alloc-and-pwr-collapse`,
// confirming LLCC power-collapses during `llcc-off` s2idle so reverifyAndReactivate() is
// required on resume to restore slice attributes and activation when lost.
// If SCID 9 & SCID 11 (and SCID 1/18/31 + attrs/WRSC for all 6 slices in mode 3) are already
// active & intact, performs zero MMIO writes and returns true (*reactivated = false).
// Otherwise re-runs verified initAndActivate() using only proven v50 registers (*reactivated = true).
inline bool reverifyAndReactivate(unsigned mode, const Ops *ops, void *cookie,
                                  Telemetry *out, bool *reactivated) {
    if (reactivated) *reactivated = false;
    if (!out) return false;
    if (mode == 0u || mode == 2u) {
        *out = Telemetry{};
        out->mode = mode;
        return true;
    }
    if (!ops || !ops->readBank0 || !ops->readBcast || !ops->writeBcast || !ops->barrier || !ops->delayUs)
        return false;

    Telemetry probe{};
    probe.mode = mode;
    if (ops->readBank0(cookie, kOffCommonHwInfo, &probe.hwInfo) != 0 ||
        ops->readBank0(cookie, kOffCommonStatus0, &probe.status0) != 0 ||
        ops->readBcast(cookie, kOffDisCap, &probe.disCap) != 0 ||
        ops->readBcast(cookie, kOffWrScidEn, &probe.wrBefore) != 0 ||
        ops->readBcast(cookie, kOffWrScidCacheEn, &probe.wrCacheBefore) != 0) {
        return false;
    }
    probe.numBanks = (probe.status0 >> 28) & 0xfu;
    for (uint32_t i = 0; i < kSliceCount; ++i) {
        const uint32_t s = kSlices[i].scid;
        if (ops->readBcast(cookie, (s << 12) + kActStatusOff, &probe.scidBefore[i]) != 0) return false;
        probe.scidAfter[i] = probe.scidBefore[i];
    }
    const auto isActive = [](uint32_t st) {
        return (st & kStatusActive) != 0u && (st & kStatusIdle) == 0u;
    };
    bool intact = isActive(probe.scidBefore[kSliceIdxGpu]) && isActive(probe.scidBefore[kSliceIdxGpuHtw]);
    if (mode == 3u) {
        intact = intact && (probe.numBanks >= 1u && probe.numBanks <= 4u) &&
                 isActive(probe.scidBefore[kSliceIdxCpuss]) &&
                 isActive(probe.scidBefore[kSliceIdxMmuHwt]) &&
                 isActive(probe.scidBefore[kSliceIdxWrCache]);
        for (uint32_t i = 0; intact && i < kSliceCount; ++i) {
            const SliceCfg &c = kSlices[i];
            uint32_t rb0 = 0, rb1 = 0, rb2 = 0;
            if (ops->readBcast(cookie, kOffAttr0Base + 8u * c.scid, &rb0) != 0 ||
                ops->readBcast(cookie, kOffAttr1Base + 8u * c.scid, &rb1) != 0 ||
                ops->readBcast(cookie, kOffAttr2Base + 4u * c.scid, &rb2) != 0) {
                return false;
            }
            if (rb0 != c.resWays || rb1 != computeAttr1(c, probe.numBanks) || rb2 != c.bonusWays)
                intact = false;
            if (c.scid == 12u) {
                probe.scid12Attr[0] = rb0;
                probe.scid12Attr[1] = rb1;
                probe.scid12Attr[2] = rb2;
            }
            const uint32_t bit = 1u << c.scid;
            if (((probe.wrBefore & bit) != 0u) != (c.wrScid != 0u)) intact = false;
            if (((probe.wrCacheBefore & bit) != 0u) != (c.wrCache != 0u)) intact = false;
        }
    }
    if (intact) {
        probe.wrAfter = probe.wrBefore;
        probe.wrCacheAfter = probe.wrCacheBefore;
        probe.attrReadbackOk = (mode == 3u);
        probe.wrReadbackOk = (mode == 3u);
        probe.scid1Ok = isActive(probe.scidBefore[kSliceIdxCpuss]);
        probe.scid9Ok = true;
        probe.scid11Ok = true;
        probe.scid18Ok = isActive(probe.scidBefore[kSliceIdxMmuHwt]);
        probe.scid31Ok = isActive(probe.scidBefore[kSliceIdxWrCache]);
        *out = probe;
        return true;
    }
    if (reactivated) *reactivated = true;
    return initAndActivate(mode, ops, cookie, out);
}

inline bool applyGbifScache(const Ops *ops, void *cookie, Telemetry *out) {
    if (!ops || !ops->writeGpu || !ops->readGpu || !ops->barrier || !out) return false;
    if (ops->writeGpu(cookie, kGbifScacheCntl1Reg, kGbifScacheCntl1Gpu) != 0 ||
        ops->writeGpu(cookie, kGbifScacheCntl0Reg, kGbifScacheCntl0Gpu) != 0) {
        return false;
    }
    ops->barrier(cookie);
    if (ops->readGpu(cookie, kGbifScacheCntl0Reg, &out->gbifCntl0Rb) != 0 ||
        ops->readGpu(cookie, kGbifScacheCntl1Reg, &out->gbifCntl1Rb) != 0) {
        return false;
    }
    out->gbifOk = (out->gbifCntl0Rb == kGbifScacheCntl0Gpu && out->gbifCntl1Rb == kGbifScacheCntl1Gpu);
    return out->gbifOk;
}

inline void exportTelemetryWords(const Telemetry &t, volatile uint32_t *out) {
    out[0] = t.mode;
    out[1] = t.hwInfo;
    out[2] = t.status0;
    out[3] = t.numBanks;
    out[4] = t.disCap;
    out[5] = t.wrBefore;
    out[6] = t.wrAfter;
    out[7] = t.wrCacheAfter;
    out[8] = t.scidBefore[1];
    out[9] = t.scidAfter[1];
    out[10] = t.scidBefore[2];
    out[11] = t.scidAfter[2];
    out[12] = (t.attrReadbackOk ? 1u : 0u) | (t.wrReadbackOk ? 2u : 0u) |
              (t.scid1Ok ? 4u : 0u) | (t.scid9Ok ? 8u : 0u) |
              (t.scid11Ok ? 16u : 0u) | (t.gbifOk ? 32u : 0u) |
              (t.scid18Ok ? 64u : 0u) | (t.scid31Ok ? 128u : 0u);
    out[13] = t.gbifCntl0Rb;
    out[14] = t.gbifCntl1Rb;
    out[15] = t.scid12Attr[0];
}

}  // namespace muyu_gpu_llcc
