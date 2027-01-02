// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests (ASan + UBSan) for SM8635 LLCC v50 configuration, activation, readback, and GBIF routing.
#include "../../package/MuyuGpuLlcc.h"
#include "../../package/MuyuGpuDcvsPolicy.h"
#include <cstdio>
#include <map>

using namespace muyu_gpu_llcc;

static int gFails = 0;
#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        ++gFails; \
    } \
} while (0)

namespace {

struct FakeLlccHw {
    uint32_t hwInfo = 0x05000000u;
    uint32_t status0 = 0x404004e9u;  // banks = 4
    std::map<uint32_t, uint32_t> bcast;
    std::map<uint32_t, uint32_t> gpu;
    uint32_t bcastWrites = 0;
    uint32_t gpuWrites = 0;
    bool injectAttrMismatchOn11 = false;
    bool injectTimeoutOn9 = false;
    bool injectTimeoutOn18 = false;
    bool injectTimeoutOn31 = false;
    bool injectBusErrorBank0 = false;
    bool injectBusErrorBcastWrite = false;
    uint32_t delayUs = 0;

    FakeLlccHw() {
        for (uint32_t scid : {1u, 9u, 11u, 12u, 18u, 31u}) {
            bcast[(scid << 12) + kActStatusOff] = kStatusIdle;
        }
    }

    static int rdBank0(void *ctx, uint32_t off, uint32_t *out) {
        auto *s = static_cast<FakeLlccHw *>(ctx);
        if (s->injectBusErrorBank0) return -1;
        if (off == kOffCommonHwInfo) { *out = s->hwInfo; return 0; }
        if (off == kOffCommonStatus0) { *out = s->status0; return 0; }
        return -1;
    }
    static int rdBcast(void *ctx, uint32_t off, uint32_t *out) {
        auto *s = static_cast<FakeLlccHw *>(ctx);
        if (s->injectAttrMismatchOn11 && off == kOffAttr0Base + 8u * 11u) {
            *out = 0xdeadbeefu;
            return 0;
        }
        auto it = s->bcast.find(off);
        *out = (it != s->bcast.end()) ? it->second : 0u;
        return 0;
    }
    static int wrBcast(void *ctx, uint32_t off, uint32_t val) {
        auto *s = static_cast<FakeLlccHw *>(ctx);
        if (s->injectBusErrorBcastWrite) return -1;
        ++s->bcastWrites;
        s->bcast[off] = val;
        for (uint32_t scid : {1u, 9u, 11u, 12u, 18u, 31u}) {
            const uint32_t base = scid << 12;
            if (off == base + kActCtrlOff && val == kActCtrlAct) {
                const bool timedOut = (scid == 9u && s->injectTimeoutOn9) ||
                                      (scid == 18u && s->injectTimeoutOn18) ||
                                      (scid == 31u && s->injectTimeoutOn31);
                if (timedOut) {
                    s->bcast[base + kActStatusOff] = kStatusIdle;
                } else {
                    s->bcast[base + kActStatusOff] = kStatusActComplete | kStatusActive;
                }
            }
        }
        return 0;
    }
    static int rdGpu(void *ctx, uint32_t reg, uint32_t *out) {
        auto *s = static_cast<FakeLlccHw *>(ctx);
        auto it = s->gpu.find(reg);
        *out = (it != s->gpu.end()) ? it->second : 0u;
        return 0;
    }
    static int wrGpu(void *ctx, uint32_t reg, uint32_t val) {
        auto *s = static_cast<FakeLlccHw *>(ctx);
        ++s->gpuWrites;
        s->gpu[reg] = val;
        return 0;
    }
    static void bar(void *) {}
    static void dly(void *ctx, uint32_t us) { static_cast<FakeLlccHw *>(ctx)->delayUs += us; }
};

}  // namespace

int main() {
    const Ops ops{
        FakeLlccHw::rdBank0, FakeLlccHw::rdBcast, FakeLlccHw::wrBcast,
        FakeLlccHw::rdGpu, FakeLlccHw::wrGpu, FakeLlccHw::bar, FakeLlccHw::dly,
    };

    // 1. Mode 0 (rollback): touches zero MMIO registers.
    {
        FakeLlccHw hw{};
        Telemetry tel{};
        CHECK(initAndActivate(0u, &ops, &hw, &tel) == true);
        CHECK(hw.bcastWrites == 0u && tel.mode == 0u);
    }

    // 2. Mode 2 (read-only probe): captures live metadata, writes nothing.
    {
        FakeLlccHw hw{};
        Telemetry tel{};
        CHECK(initAndActivate(2u, &ops, &hw, &tel) == true);
        CHECK(hw.bcastWrites == 0u);
        CHECK(tel.hwInfo == 0x05000000u && tel.numBanks == 4u);
        CHECK(tel.scidBefore[1] == kStatusIdle && !tel.scid9Ok);
    }

    // 3. Mode 3 (full SM8635 v50 init + activate + readback verify + GBIF SCACHE for all 6 cliffs_data slices).
    {
        static_assert(kSliceCount == 6u, "SM8635 LLCC must configure all 6 verified cliffs_data slices");
        FakeLlccHw hw{};
        Telemetry tel{};
        CHECK(initAndActivate(3u, &ops, &hw, &tel) == true);
        CHECK(tel.numBanks == 4u);
        CHECK(tel.attrReadbackOk && tel.wrReadbackOk);
        CHECK(tel.scid1Ok && tel.scid9Ok && tel.scid11Ok && tel.scid18Ok && tel.scid31Ok);
        CHECK(tel.wrAfter == (1u << 9) && tel.wrCacheAfter == (1u << 9));
        // Verify exact cliffs_data attributes for all 6 SM8635 slices (CPUSS=1, GPU=9, GPUHTW=11,
        // ISLAND1=12, MMUHWT=18, WRCACHE=31).
        CHECK(kSlices[kSliceIdxCpuss].scid == 1u && kSlices[kSliceIdxCpuss].maxCapKiB == 3200u);
        CHECK(kSlices[kSliceIdxGpu].scid == 9u && kSlices[kSliceIdxGpu].maxCapKiB == 3200u &&
              kSlices[kSliceIdxGpu].wrScid == 1u && kSlices[kSliceIdxGpu].wrCache == 1u);
        CHECK(kSlices[kSliceIdxGpuHtw].scid == 11u && kSlices[kSliceIdxGpuHtw].maxCapKiB == 256u);
        CHECK(kSlices[kSliceIdxIsland1].scid == 12u && kSlices[kSliceIdxIsland1].maxCapKiB == 3328u &&
              !kSlices[kSliceIdxIsland1].activate);
        CHECK(kSlices[kSliceIdxMmuHwt].scid == 18u && kSlices[kSliceIdxMmuHwt].maxCapKiB == 512u &&
              kSlices[kSliceIdxMmuHwt].prio == 1u && kSlices[kSliceIdxMmuHwt].fixed == 1u &&
              kSlices[kSliceIdxMmuHwt].bonusWays == 0x3fffu && kSlices[kSliceIdxMmuHwt].resWays == 0u &&
              kSlices[kSliceIdxMmuHwt].activate);
        CHECK(kSlices[kSliceIdxWrCache].scid == 31u && kSlices[kSliceIdxWrCache].maxCapKiB == 512u &&
              kSlices[kSliceIdxWrCache].prio == 1u && kSlices[kSliceIdxWrCache].fixed == 1u &&
              kSlices[kSliceIdxWrCache].bonusWays == 0x3fffu && kSlices[kSliceIdxWrCache].resWays == 0u &&
              kSlices[kSliceIdxWrCache].activate);
        for (uint32_t i = 0; i < kSliceCount; ++i) {
            const SliceCfg &c = kSlices[i];
            CHECK((c.scid << 12) + kActClearOff < kBroadcastSize);
            CHECK(kOffAttr2Base + 4u * c.scid < kBroadcastSize);
            CHECK(hw.bcast[kOffAttr0Base + 8u * c.scid] == c.resWays);
            CHECK(hw.bcast[kOffAttr1Base + 8u * c.scid] == computeAttr1(c, 4u));
            CHECK(hw.bcast[kOffAttr2Base + 4u * c.scid] == c.bonusWays);
        }
        CHECK(tel.scid12Attr[0] == 0x1fffu);
        CHECK(tel.scid12Attr[1] == computeAttr1(kSlices[kSliceIdxIsland1], 4u));
        // SCID 12 (ISLAND1) must NEVER be activated by GPU init; SCID 18 & 31 MUST be activated.
        CHECK(hw.bcast[(12u << 12) + kActStatusOff] == kStatusIdle);
        CHECK((hw.bcast[(18u << 12) + kActStatusOff] & kStatusActive) != 0u);
        CHECK((hw.bcast[(31u << 12) + kActStatusOff] & kStatusActive) != 0u);

        CHECK(applyGbifScache(&ops, &hw, &tel) == true);
        CHECK(tel.gbifOk && tel.gbifCntl0Rb == kGbifScacheCntl0Gpu && tel.gbifCntl1Rb == kGbifScacheCntl1Gpu);

        volatile uint32_t words[16] = {};
        exportTelemetryWords(tel, words);
        CHECK(words[0] == 3u && words[3] == 4u);
        CHECK(words[12] == 0xffu);
        CHECK(words[13] == kGbifScacheCntl0Gpu && words[14] == kGbifScacheCntl1Gpu);
    }

    // 4. Invalid numBanks (0 or >4) must fail before any broadcast writes.
    {
        FakeLlccHw hw{};
        hw.status0 = 0x004004e9u;  // banks = 0
        Telemetry tel{};
        CHECK(initAndActivate(3u, &ops, &hw, &tel) == false);
        CHECK(hw.bcastWrites == 0u);
    }

    // 5. Attribute readback mismatch is flagged cleanly.
    {
        FakeLlccHw hw{};
        hw.injectAttrMismatchOn11 = true;
        Telemetry tel{};
        CHECK(initAndActivate(3u, &ops, &hw, &tel) == true);
        CHECK(!tel.attrReadbackOk && tel.wrReadbackOk);
    }

    // 6. Mode 1 & Mode 3 activation timeout on SCID 9 returns false cleanly.
    {
        FakeLlccHw hw{};
        hw.injectTimeoutOn9 = true;
        Telemetry tel{};
        CHECK(initAndActivate(1u, &ops, &hw, &tel) == false);
        CHECK(!tel.scid9Ok && hw.delayUs > 0u);
    }

    // 7. Post-s2idle reverifyAndReactivate(): intact slices -> zero MMIO writes; cleared slices -> re-activated.
    {
        FakeLlccHw hw{};
        Telemetry tel{};
        CHECK(initAndActivate(3u, &ops, &hw, &tel) == true);
        hw.bcastWrites = 0u;
        bool reactivated = true;
        Telemetry tel2{};
        CHECK(reverifyAndReactivate(3u, &ops, &hw, &tel2, &reactivated) == true);
        CHECK(!reactivated);
        CHECK(hw.bcastWrites == 0u);
        CHECK(tel2.scid1Ok && tel2.scid9Ok && tel2.scid11Ok && tel2.scid18Ok && tel2.scid31Ok &&
              tel2.attrReadbackOk && tel2.wrReadbackOk);

        // Simulate llcc-off s2idle wiping SCID 9 & 11 back to idle + zeroing attrs.
        hw.bcast[(9u << 12) + kActStatusOff] = kStatusIdle;
        hw.bcast[(11u << 12) + kActStatusOff] = kStatusIdle;
        hw.bcast[kOffWrScidEn] = 0u;
        Telemetry tel3{};
        CHECK(reverifyAndReactivate(3u, &ops, &hw, &tel3, &reactivated) == true);
        CHECK(reactivated);
        CHECK(hw.bcastWrites > 0u);
        CHECK(tel3.scid1Ok && tel3.scid9Ok && tel3.scid11Ok && tel3.scid18Ok && tel3.scid31Ok &&
              tel3.attrReadbackOk && tel3.wrReadbackOk);

        // Simulate llcc-off s2idle losing MMUHWT (SCID 18) or WRCACHE (SCID 31) alone -> triggers reactivation.
        hw.bcastWrites = 0u;
        hw.bcast[(18u << 12) + kActStatusOff] = kStatusIdle;
        hw.bcast[(31u << 12) + kActStatusOff] = kStatusIdle;
        Telemetry tel4{};
        CHECK(reverifyAndReactivate(3u, &ops, &hw, &tel4, &reactivated) == true);
        CHECK(reactivated);
        CHECK(hw.bcastWrites > 0u);
        CHECK(tel4.scid18Ok && tel4.scid31Ok && tel4.attrReadbackOk && tel4.wrReadbackOk);
    }

    // 8. Z72-C: GpuPowerProbe boot-arg normalization (`muyu-gpu-llcc=1` -> full 6-slice v50 mode 3)
    //    and TZ/bus slice-rejection safety (never crashes, fails closed on SCID 9 / bus faults).
    {
        CHECK(muyu_gpu_dcvs::resolveLlccBootMode(0u) == 0u);   // rollback off
        CHECK(muyu_gpu_dcvs::resolveLlccBootMode(1u) == 3u);   // enabled -> full 6-slice v50
        CHECK(muyu_gpu_dcvs::resolveLlccBootMode(2u) == 2u);   // read-only telemetry probe
        CHECK(muyu_gpu_dcvs::resolveLlccBootMode(3u) == 3u);   // explicit v50-init
        CHECK(muyu_gpu_dcvs::resolveLlccBootMode(4u) == 0u);   // invalid -> fail-closed

        // muyu-gpu-llcc=1 resolved via GpuPowerProbe activates ALL 5 active SCIDs (1, 9, 11, 18, 31)
        // and leaves ISLAND1 (12) attrs-only, then reverifyAndReactivate() works identically after s2idle.
        FakeLlccHw hw{};
        Telemetry tel{};
        const unsigned modeFromArg1 = muyu_gpu_dcvs::resolveLlccBootMode(1u);
        CHECK(initAndActivate(modeFromArg1, &ops, &hw, &tel) == true);
        CHECK(tel.scid1Ok && tel.scid9Ok && tel.scid11Ok && tel.scid18Ok && tel.scid31Ok);
        CHECK(hw.bcast[(12u << 12) + kActStatusOff] == kStatusIdle);

        // TZ rejects non-GPU slice (e.g. MMUHWT=18 or WRCACHE=31): no crash, GPU SCID 9 stays active,
        // rejected slices are cleanly flagged false in telemetry.
        FakeLlccHw tzPartial{};
        tzPartial.injectTimeoutOn18 = true;
        tzPartial.injectTimeoutOn31 = true;
        Telemetry telPartial{};
        CHECK(initAndActivate(modeFromArg1, &ops, &tzPartial, &telPartial) == true);
        CHECK(telPartial.scid1Ok && telPartial.scid9Ok && telPartial.scid11Ok);
        CHECK(!telPartial.scid18Ok && !telPartial.scid31Ok);

        // TZ/bus rejects bank0 read or broadcast write -> returns false cleanly with zero crash.
        FakeLlccHw busErr0{};
        busErr0.injectBusErrorBank0 = true;
        Telemetry telErr0{};
        CHECK(initAndActivate(modeFromArg1, &ops, &busErr0, &telErr0) == false);
        CHECK(busErr0.bcastWrites == 0u);

        FakeLlccHw busErrWr{};
        busErrWr.injectBusErrorBcastWrite = true;
        Telemetry telErrWr{};
        CHECK(initAndActivate(modeFromArg1, &ops, &busErrWr, &telErrWr) == false);

        // Post-s2idle wake where TZ rejects SCID 9 reactivation -> returns false cleanly (caller clears active).
        FakeLlccHw wakeFail{};
        Telemetry telWakeInit{};
        CHECK(initAndActivate(modeFromArg1, &ops, &wakeFail, &telWakeInit) == true);
        wakeFail.bcast[(9u << 12) + kActStatusOff] = kStatusIdle;
        wakeFail.injectTimeoutOn9 = true;
        bool reactivated = false;
        Telemetry telWakeFail{};
        CHECK(reverifyAndReactivate(modeFromArg1, &ops, &wakeFail, &telWakeFail, &reactivated) == false);
        CHECK(reactivated && !telWakeFail.scid9Ok);
    }

    if (gFails) {
        std::fprintf(stderr, "muyu_gpu_llcc_host: %d failure(s)\n", gFails);
        return 1;
    }
    std::printf("muyu_gpu_llcc_host: ALL PASSED\n");
    return 0;
}
