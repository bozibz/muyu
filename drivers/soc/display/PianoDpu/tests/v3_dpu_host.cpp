// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit & adversarial invariant tests for Wave 3 V3 DPU building blocks:
//   Stage a: DpuDirectScanout.h (fullscreen BGRA linear + UBWC4 direct scanout, fast-flip)
//   Stage b: DpuYuvQseed.h (NV12/P010 CSC10, exact whole-pixel split spans, separable LUTs)
//   Stage c: DpuCompose.h (SM8635 DPU 10.x multi-layer allocator, arbitration invariants, UBWC scrub)
#include <stdint.h>
#include <stdio.h>
#include <map>
#include <vector>
#include "DpuCompose.h"
#include "DpuDirectScanout.h"
#include "DpuYuvQseed.h"

static int gFailures = 0;
#define CHECK(expr)                                                                 \
  do {                                                                              \
    if (!(expr)) {                                                                  \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);               \
      ++gFailures;                                                                  \
    }                                                                               \
  } while (0)

using namespace pianodpu;

struct FakeMmio {
  std::map<uint64_t, uint32_t> regs;
  std::vector<uint64_t> writeOrder;
  uint32_t rd(uint64_t pa) const {
    auto it = regs.find(pa);
    return it == regs.end() ? 0u : it->second;
  }
  void wr(uint64_t pa, uint32_t v) {
    regs[pa] = v;
    writeOrder.push_back(pa);
  }
};

// ---------------------------------------------------------------------------------------------------- Stage a tests
static void testStageADirectScanout() {
  using namespace direct_scanout;
  Config cfg{};  // default OFF
  CHECK(!cfg.enabled && !cfg.allowUbwc4 && !cfg.allowWithHwCursor);

  Candidate linear{};
  linear.format = kFourccBgra;
  linear.planes = 1;
  linear.width = kPanelWidth;
  linear.height = kPanelHeight;
  linear.srcW = kPanelWidth;
  linear.srcH = kPanelHeight;
  linear.dstW = kPanelWidth;
  linear.dstH = kPanelHeight;
  linear.rowBytes = kSplashStride;
  linear.offset = 0;

  // Default OFF rejects even valid fullscreen surface.
  Tracker tr{};
  auto d = tr.step(cfg, linear);
  CHECK(!d.bypassGpu && d.reason == RejectReason::disabled);

  // Enabled linear fullscreen bypasses GPU; second identical layout takes fastFlip.
  cfg.enabled = true;
  d = tr.step(cfg, linear);
  CHECK(d.bypassGpu && !d.fastFlip && d.reason == RejectReason::none);
  CHECK(d.dataBytes == uint64_t(kPanelHeight - 1) * kSplashStride + uint64_t(kPanelWidth) * 4);
  CHECK(d.metaBytes == 0);

  d = tr.step(cfg, linear);
  CHECK(d.bypassGpu && d.fastFlip);
  CHECK(tr.stats.bypassed == 2 && tr.stats.fastFlips == 1 && tr.stats.fullPrograms == 1);

  // Occlusion, alpha blend, cursor conflict, non-fullscreen, scaled all reject and clear layout cache.
  auto bad = linear;
  bad.occluded = true;
  d = tr.step(cfg, bad);
  CHECK(!d.bypassGpu && d.reason == RejectReason::occluded);

  d = tr.step(cfg, linear);
  CHECK(d.bypassGpu && !d.fastFlip);  // cache was invalidated by reject

  bad = linear; bad.hasAlphaBlend = true;
  CHECK(evaluate(cfg, bad).reason == RejectReason::alphaBlend);
  bad = linear; bad.cursorActive = true;
  CHECK(evaluate(cfg, bad).reason == RejectReason::cursorConflict);
  cfg.allowWithHwCursor = true;
  CHECK(evaluate(cfg, bad).bypassGpu);
  bad = linear; bad.dstX = 1;
  CHECK(evaluate(cfg, bad).reason == RejectReason::notFullscreen);
  bad = linear; bad.srcW = 1920; bad.srcH = 1080;
  CHECK(evaluate(cfg, bad).reason == RejectReason::scaledNotAllowed);
  bad = linear; bad.format = 0x34323076u;  // NV12 belongs in Stage b
  CHECK(evaluate(cfg, bad).reason == RejectReason::formatUnsupported);
  bad = linear; bad.offset = 32;  // unaligned
  CHECK(evaluate(cfg, bad).reason == RejectReason::alignmentInvalid);
  bad = linear; bad.rowBytes = kSplashStride + 32;  // not 64 B aligned
  CHECK(evaluate(cfg, bad).reason == RejectReason::strideInvalid);
  bad = linear; bad.offset = cfg.slotLimitBytes;
  CHECK(evaluate(cfg, bad).reason == RejectReason::spanOverflow);

  // UBWC4 2-plane validation.
  Candidate ubwc = linear;
  ubwc.ubwc4 = true;
  ubwc.planes = 2;
  ubwc.rowBytes = uint32_t(alignUp(uint64_t(kPanelWidth) * 4, kUbwcDataRowAlign));
  ubwc.metaRowBytes = uint32_t(alignUp((uint64_t(kPanelWidth) + 15) / 16, kUbwcMetaRowAlign));
  ubwc.metaOffset = 0;
  ubwc.offset = 0x100000;  // 1 MiB data offset >= aligned meta plane size
  CHECK(evaluate(cfg, ubwc).reason == RejectReason::ubwcDisabled);

  cfg.allowUbwc4 = true;
  ubwc.pipeMultirect = true;
  CHECK(evaluate(cfg, ubwc).reason == RejectReason::ubwcMultirect);
  ubwc.pipeMultirect = false;
  ubwc.planes = 1;
  CHECK(evaluate(cfg, ubwc).reason == RejectReason::planesInvalid);
  ubwc.planes = 2;
  ubwc.offset = 0x1000;  // overlaps meta plane starting at 0
  CHECK(evaluate(cfg, ubwc).reason == RejectReason::planeOverlap);
  ubwc.offset = 0x100000;
  d = tr.step(cfg, ubwc);
  CHECK(d.bypassGpu && !d.fastFlip && d.metaBytes > 0 && d.dataBytes > 0);
  d = tr.step(cfg, ubwc);
  CHECK(d.bypassGpu && d.fastFlip);
  // Changing metaRowBytes breaks fastFlip.
  ubwc.metaRowBytes += kUbwcMetaRowAlign;
  d = tr.step(cfg, ubwc);
  CHECK(d.bypassGpu && !d.fastFlip);

  // Sub-macrotile UBWC4 (< 64 px wide or < 16 px tall) must be rejected.
  Candidate tinyUbwc = ubwc;
  tinyUbwc.width = tinyUbwc.srcW = tinyUbwc.dstW = 48;
  tinyUbwc.height = tinyUbwc.srcH = tinyUbwc.dstH = 64;
  tinyUbwc.rowBytes = 256;
  tinyUbwc.metaRowBytes = 64;
  CHECK(evaluate(cfg, tinyUbwc, nullptr, 48, 64).reason == RejectReason::geometryInvalid);
  tinyUbwc.width = tinyUbwc.srcW = tinyUbwc.dstW = 64;
  tinyUbwc.height = tinyUbwc.srcH = tinyUbwc.dstH = 8;
  CHECK(evaluate(cfg, tinyUbwc, nullptr, 64, 8).reason == RejectReason::geometryInvalid);
}

// ---------------------------------------------------------------------------------------------------- Stage b tests
static void testStageBYuvAndQseed() {
  using namespace yuv_qseed;
  Config cfg{};  // default OFF
  CHECK(!cfg.yuvEnabled && !cfg.qseedExactEnabled && !cfg.separableLutEnabled);
  CHECK(!kCsc10VerifiedOnSm8635 && !kQseedVersionVerifiedOnSm8635);

  // Only ViG0/ViG1 support YUV.
  CHECK(pipeSupportsYuv(0) && pipeSupportsYuv(1));
  for (unsigned p = 2; p < kPipeCount; ++p) CHECK(!pipeSupportsYuv(p));

  // NV12 1920x1080 video range BT.709 valid surface.
  YuvCrop crop{0, 0, 1920, 1080, 0, 0, 3200, 2136};
  YuvPlaneDesc nv12[2] = {
      {0, 1920, 1920, 1080, 1, 1920 * 1080},
      {1920 * 1080, 1920, 960, 540, 2, 1920 * 540},
  };
  YuvSurface surf{};
  CHECK(validateYuv(kFourccNv12Video, crop, nv12, 4u << 20, 709, surf));
  CHECK(surf.enabled() && !surf.tenBit && !surf.fullRange && surf.matrix == 709);
  const uint32_t fmtNv12 = encodeYuvSrcFormat(surf);
  const Csc10Regs csc709 = encodeCsc10Regs(surf);
  CHECK(csc709.opMode == 3u && csc709.preBias[0] == 0xffc0u && csc709.preBias[1] == 0xfe00u);

  // P010 full range BT.2020 valid surface.
  YuvPlaneDesc p010[2] = {
      {0, 3840, 1920, 1080, 2, 3840 * 1080},
      {3840 * 1080, 3840, 960, 540, 4, 3840 * 540},
  };
  CHECK(validateYuv(kFourccP010Full, crop, p010, 8u << 20, 2020, surf));
  CHECK(surf.tenBit && surf.fullRange && surf.matrix == 2020);
  CHECK(encodeYuvSrcFormat(surf) != fmtNv12);
  const Csc10Regs csc2020 = encodeCsc10Regs(surf);
  CHECK(csc2020.preBias[0] == 0u && csc2020.preClamp[0] == 1023u);

  // Reject odd crops, bad matrix, overlapping planes, bad alignment, oversized backing.
  YuvCrop oddCrop{1, 0, 1920, 1080, 0, 0, 3200, 2136};
  CHECK(!validateYuv(kFourccNv12Video, oddCrop, nv12, 4u << 20, 709, surf));
  CHECK(!validateYuv(kFourccNv12Video, crop, nv12, 4u << 20, 600, surf));
  YuvPlaneDesc overlap[2] = {nv12[0], {1024, 1920, 960, 540, 2, 1920 * 540}};
  CHECK(!validateYuv(kFourccNv12Video, crop, overlap, 4u << 20, 709, surf));
  YuvPlaneDesc badAlign[2] = {{32, 1920, 1920, 1080, 1, 1920 * 1080}, nv12[1]};
  CHECK(!validateYuv(kFourccNv12Video, crop, badAlign, 4u << 20, 709, surf));
  CHECK(!validateYuv(kFourccNv12Video, crop, nv12, 128u << 20, 709, surf));

  // Exact whole-pixel source split spans (erhai 48a2484): zero overlap, zero gaps, initPhase == 0.
  // Test SM8635 dual-LM (1600+1600 = 3200) across 150/175/200/225/250% HiDPI scales + 1920x1080 video.
  const uint32_t widths[] = {1280, 1600, 1828, 2134, 2560, 3200, 4268, 4800};
  const uint32_t dualBegins[2] = {0, 1600};
  const uint32_t dualCounts[2] = {1600, 1600};
  for (uint32_t sw : widths) {
    CHECK(verifySplitPartition(sw, 3200, dualBegins, dualCounts, 2));
    ExactAxis a0{}, a1{};
    CHECK(splitAxisExact(sw, 3200, 0, 1600, a0));
    CHECK(splitAxisExact(sw, 3200, 1600, 1600, a1));
    CHECK(a0.first == 0 && a0.first + a0.count == a1.first && a1.first + a1.count == sw);
    CHECK(a0.initPhase == 0 && a1.initPhase == 0);
  }
  // Also verify 4-pipe split partition (like erhai 4x848=3392) for 150/175/225/250%.
  const uint32_t qBegins[4] = {0, 848, 1696, 2544};
  const uint32_t qCounts[4] = {848, 848, 848, 848};
  CHECK(verifySplitPartition(4522, 3392, qBegins, qCounts, 4));
  CHECK(verifySplitPartition(3876, 3392, qBegins, qCounts, 4));
  CHECK(verifySplitPartition(3015, 3392, qBegins, qCounts, 4));
  CHECK(verifySplitPartition(2714, 3392, qBegins, qCounts, 4));
  // Out-of-bounds (>4x) rejected.
  ExactAxis badAx{};
  CHECK(!splitAxisExact(800, 3201, 0, 1600, badAx));
  CHECK(!splitAxisExact(0, 3200, 0, 1600, badAx));

  // Separable LUT row selection thresholds (erhai 9a63df6).
  CHECK(lutRow(kUnitStep / 2, kUnitStep) == 0);          // upscale / 1:1
  CHECK(lutRow(kUnitStep + 1, kUnitStep) == 1);          // just above 1.0 -> linear
  CHECK(lutRow(kUnitStep * 5 / 4 - 1, kUnitStep) == 1);
  CHECK(lutRow(kUnitStep * 5 / 4, kUnitStep) == 2);
  CHECK(lutRow(kUnitStep * 3 / 2, kUnitStep) == 3);
  CHECK(lutRow(kUnitStep * 7 / 4, kUnitStep) == 4);
  CHECK(lutRow(kUnitStep * 2, kUnitStep) == 5);
  CHECK(lutRow(kUnitStep * 5 / 2, kUnitStep) == 6);
  CHECK(lutRow(kUnitStep * 3, kUnitStep) == 7);
  CHECK(lutRow(kUnitStep * 7 / 2, kUnitStep) == 8);
  CHECK(lutRow(kUnitStep * 4, kUnitStep) == 9);
  CHECK(lutRow(kUnitStep * 1, kUnitStep * 4) == 9);      // max(stepX, stepY)

  // Clean-room separable LUT table invariants: every word across all 10 rows x 33 phases sums to 256!
  const SepLutTable tbl = buildCleanSeparableLuts();
  CHECK(tbl.words[0][0] == 0u);  // phase 0 identity encoded as 0x00000000
  CHECK(tbl.words[1][0] == 0u);
  for (unsigned row = 0; row < kSepLuts; ++row) {
    for (unsigned p = 0; p < kSepLutWords; ++p) {
      const int32_t sum = sepLutWordSum(tbl.words[row][p]);
      if (sum != 256) {
        fprintf(stderr, "LUT row=%u phase=%u word=%#x sum=%d (expected 256)\n", row, p, tbl.words[row][p], sum);
      }
      CHECK(sum == 256);
    }
  }
  // Linear row 1 midpoint (p=32 -> frac=0.5) must be exactly (0, 128, 128, 0) = 0x00808000!
  CHECK(tbl.words[1][32] == 0x00808000u);

  // programExact accepts SM8635 live 0x3003 (and 0x3002/0x3004), stays completely silent when default-OFF or unverified.
  CHECK(isSupportedQseedVersion(kQseed4Sm8635Version));
  FakeMmio mmio;
  const uint64_t vig0 = kMdp + kPipes[0].base;
  mmio.regs[vig0 + kQseedOffset] = kQseed4Sm8635Version;
  CHECK(programExact(mmio, vig0, cfg, 4800, 3204, 3200, 2136, 0, 1600, 0, 2136) == kSepLuts);
  CHECK(mmio.writeOrder.empty());

  cfg.qseedExactEnabled = true;
  cfg.separableLutEnabled = true;
  CHECK(programExact(mmio, vig0, cfg, 4800, 3204, 3200, 2136, 0, 1600, 0, 2136) == kSepLuts);
  CHECK(mmio.writeOrder.empty());  // blocked by !kQseedVersionVerifiedOnSm8635 && !allowUnverifiedHw

  // Host simulation with allowUnverifiedHw=true verifies exact register sequence + LUT swap + initPhase=0.
  cfg.allowUnverifiedHw = true;
  const unsigned row = programExact(mmio, vig0, cfg, 4800, 3204, 3200, 2136, 0, 1600, 0, 2136);
  CHECK(row == 3u);  // 1.5x downscale -> row 3 ([1.5, 1.75))
  CHECK(mmio.rd(vig0 + 0xa90) == 0u && mmio.rd(vig0 + 0xa94) == 0u);
  CHECK(mmio.rd(vig0 + kQseedLutCtrl) == kQseedLutSwap);
  CHECK(mmio.rd(vig0 + kQseedOpMode) == kOpModeSeparableOpaque);
  CHECK(mmio.rd(vig0 + kQseedLutY) == tbl.words[row][0]);
  CHECK(mmio.rd(vig0 + kQseedLutY + 4u * 32u) == tbl.words[row][32]);
  // Verify LUT_SWAP was written after all 33 LUT words and before OP_MODE.
  CHECK(mmio.writeOrder.size() >= 2 &&
        mmio.writeOrder[mmio.writeOrder.size() - 2] == vig0 + kQseedLutCtrl &&
        mmio.writeOrder[mmio.writeOrder.size() - 1] == vig0 + kQseedOpMode);
}

// ---------------------------------------------------------------------------------------------------- Stage c tests
static void testStageCMultiLayerAndInvariants() {
  using namespace compose;
  Config cfg{};  // default OFF
  CHECK(!cfg.multiLayerEnabled && !cfg.smartDmaEnabled && !cfg.allowUnverifiedDmaCursor);
  CHECK(!dmaCursorRegsVerified());

  LayerInput layers[kMaxLayers]{};
  layers[0] = {true, LayerKind::primary, true, false, false, {0, 0, 3200, 2136, 0, 0, 3200, 2136}};
  Plan plan{};
  Violation reason = kVioNone;

  // Single primary layer allowed even with multiLayerEnabled=false.
  CHECK(allocate(cfg, 3200, 2136, 2, layers, plan, &reason));
  CHECK(plan.count == 2 && plan.lmMask == 0x3u);
  CtlRegs ctl = buildCtlStaging(plan);
  uint32_t flush = computeFlushMask(plan);
  CHECK(validateArbitration(plan, ctl, flush) == kVioNone);

  // Adding a second content layer fails when multiLayerEnabled=false.
  layers[1] = {true, LayerKind::video, false, true, false, {100, 100, 1920, 1080, 100, 100, 1920, 1080}};
  CHECK(!allocate(cfg, 3200, 2136, 2, layers, plan, &reason));
  CHECK(reason == kVioPipeOverflow);

  // With multiLayerEnabled=true, YUV video gets ViG0/ViG1 while unscaled RGB primary uses DMA pipes!
  cfg.multiLayerEnabled = true;
  CHECK(allocate(cfg, 3200, 2136, 2, layers, plan, &reason));
  CHECK(plan.count == 4);
  for (unsigned i = 0; i < plan.count; ++i) {
    if (plan.items[i].kind == LayerKind::video) CHECK(kPipes[plan.items[i].pipe].vig);
    if (plan.items[i].kind == LayerKind::primary) CHECK(!kPipes[plan.items[i].pipe].vig);
  }
  ctl = buildCtlStaging(plan);
  flush = computeFlushMask(plan);
  CHECK(validateArbitration(plan, ctl, flush) == kVioNone);

  // Verify cursor gate blocks unverified DMA cursor registers (historical 0x14000000 root cause).
  layers[2] = {true, LayerKind::cursor, false, false, false, {0, 0, 64, 64, 1580, 500, 64, 64}};
  CHECK(!allocate(cfg, 3200, 2136, 2, layers, plan, &reason));
  CHECK(reason == kVioUnverifiedDmaCursorRegs);

  // Even if allowUnverifiedDmaCursor=true, cross-LM x=1600 straddle stays blocked unless allowCrossLmCursor=true.
  cfg.allowUnverifiedDmaCursor = true;
  CHECK(!allocate(cfg, 3200, 2136, 2, layers, plan, &reason));
  CHECK(reason == kVioUnverifiedDmaCursorRegs);

  cfg.allowCrossLmCursor = true;
  CHECK(allocate(cfg, 3200, 2136, 2, layers, plan, &reason));
  CHECK(plan.usesDmaCursor && plan.cursorStraddlesLm && plan.count == 6);
  ctl = buildCtlStaging(plan);
  flush = computeFlushMask(plan);
  // Strict validation flags unverified DMA cursor unless caller explicitly passes verified=true.
  CHECK((validateArbitration(plan, ctl, flush, false) & kVioUnverifiedDmaCursorRegs) != 0);
  CHECK(validateArbitration(plan, ctl, flush, true) == kVioNone);

  // Adversarial invariant checks: missing flush bit, fetch-active mismatch, cursor not topmost.
  CHECK((validateArbitration(plan, ctl, flush & ~cursor::kCtlFlushSelfBit, true) & kVioSplitFlushIncomplete) != 0);
  CtlRegs badCtl = ctl;
  badCtl.fetchActive ^= 1u;
  CHECK((validateArbitration(plan, badCtl, flush, true) & kVioFetchActiveMismatch) != 0);
  Plan badPlan = plan;
  badPlan.items[4].ctlStage = 2;  // drop cursor below primary
  CHECK((validateArbitration(badPlan, ctl, flush, true) & kVioCursorNotTopmost) != 0);

  // SmartDMA multi-rect eligibility: vertical disjoint >=2 lines -> TIME_MX; horizontal -> PARALLEL; UBWC rejected.
  Assign a{}, b{};
  MrMode mode = kSolo;
  a.lm = 0; a.sw = 200; a.sh = 100; a.outX0 = 0; a.outX1 = 200; a.outY0 = 0; a.outY1 = 100;
  b.lm = 0; b.sw = 200; b.sh = 100; b.outX0 = 0; b.outX1 = 200; b.outY0 = 102; b.outY1 = 202;
  CHECK(canShareMr(a, b, mode) && mode == kTimeMx);
  b.outY0 = 101; b.outY1 = 201;  // only 1-line gap: fails TIME_MX, overlaps X -> rejected
  CHECK(!canShareMr(a, b, mode));
  b.outX0 = 200; b.outX1 = 400;  // horizontally disjoint (unscaled 200x100) -> PARALLEL
  CHECK(canShareMr(a, b, mode) && mode == kParallel);
  a.ubwc4 = true;
  CHECK(!canShareMr(a, b, mode));

  // Residual UBWC4 VIG0/VIG1 scrub invariant (docs/known-issues.md exact snapshot values).
  CHECK(!isPipeStateCleanLinear(0x40000000u, 0x100000u, 0x80000001u, 0xc0087u));  // active UBWC4
  CHECK(!isPipeStateCleanLinear(0xc0000101u, 0u, 0x80000000u, 0xc0087u));         // stale HBB in fetch_config
  CHECK(isPipeStateCleanLinear(0u, 0u, 0x80000000u, 0x87u));

  FakeMmio mmio;
  const uint64_t vig0 = kMdp + kPipes[0].base;
  mmio.regs[vig0 + kUbwcStatic] = 0xc0000101u;
  mmio.regs[vig0 + kSrc2Addr] = 0x10200000u;
  mmio.regs[vig0 + kYStride1] = 0x100u;
  mmio.regs[vig0 + kFetchConfig] = 0xc0087u;
  mmio.regs[vig0 + kOpMode] = 0x80000001u;
  scrubPipeToLinear(mmio, vig0);
  CHECK(isPipeStateCleanLinear(mmio.rd(vig0 + kUbwcStatic), mmio.rd(vig0 + kSrc2Addr),
                               mmio.rd(vig0 + kOpMode), mmio.rd(vig0 + kFetchConfig)));
  CHECK(mmio.rd(vig0 + kYStride1) == 0u && mmio.rd(vig0 + kUbwcError) == kUbwcErrorClear);

  // SM8635 external DP pipe reservation (DMA3/DMA4) and strict ViG-only UBWC4 invariant.
  {
    Config dpCfg{};
    dpCfg.multiLayerEnabled = true;
    dpCfg.reserveExternalDpPipes = true;
    dpCfg.strictVigForUbwc = true;
    dpCfg.allowUnverifiedDmaCursor = true;
    LayerInput l3[kMaxLayers]{};
    // UBWC4 primary (VIG0+VIG1) + linear fullscreen overlay (DMA1+DMA2) + single-LM cursor (DMA0): 5 pipes, 0 DP pipes!
    l3[0] = {true, LayerKind::primary, true, false, false, {0, 0, 3200, 2136, 0, 0, 3200, 2136}};
    l3[1] = {true, LayerKind::overlay, false, false, false, {0, 0, 3200, 2136, 0, 0, 3200, 2136}};
    l3[2] = {true, LayerKind::cursor, false, false, false, {0, 0, 64, 64, 400, 300, 64, 64}};
    Plan p3{};
    Violation v3 = kVioNone;
    CHECK(allocate(dpCfg, 3200, 2136, 2, l3, p3, &v3));
    CHECK(p3.count == 5u);
    for (unsigned i = 0; i < p3.count; ++i) {
      CHECK(!isExternalDpReservedPipe(p3.items[i].pipe));
      if (p3.items[i].ubwc4) CHECK(kPipes[p3.items[i].pipe].vig);
    }
    // Second UBWC4 layer overflows 2-ViG SM8635 budget under strictVigForUbwc=true!
    l3[1].ubwc4 = true;
    CHECK(!allocate(dpCfg, 3200, 2136, 2, l3, p3, &v3));
    CHECK(v3 == kVioPipeOverflow);
  }

  // OverlayPlan / planOverlay: single-pipe Source-Split vs dual-pipe DMA1+DMA2 split + fail-closed checks.
  {
    OverlayPlan op{};
    op.capable = true;
    op.sourceSplit = true;
    op.pipeCount = 2u;
    op.pipe[0] = 3u;  // DMA1
    op.pipe[1] = 4u;  // DMA2
    op.overlayCtlStage = 6u;
    op.cursorTopCtlStage = 7u;
    op.seamX = 1600;
    op.panelWidth = 3200;
    op.panelHeight = 2136;

    // Midline-crossing <=1600 -> single-pipe Source-Split on DMA1 (pair-global outX).
    OverlayRequestTarget r1{};
    r1.active = true; r1.base = 0x24000000u; r1.stride = 4096u;
    r1.srcW = r1.dstW = 1024; r1.srcH = r1.dstH = 600; r1.dstX = 1200; r1.dstY = 300;
    const OverlayTarget t1 = planOverlay(op, r1);
    CHECK(t1.visible() && t1.sliceCount == 1u && t1.slice[0].pipeSlot == 0u &&
          t1.slice[0].lmMask == 0x3u && t1.slice[0].outX == 1200u);

    // Wide fullscreen 3200x2136 -> dual-pipe split DMA1 [0..1600) + DMA2 [1600..3200).
    OverlayRequestTarget r2 = r1;
    r2.srcW = r2.dstW = 3200; r2.srcH = r2.dstH = 2136; r2.dstX = 0; r2.dstY = 0;
    const OverlayTarget t2 = planOverlay(op, r2);
    CHECK(t2.visible() && t2.sliceCount == 2u);
    CHECK(t2.slice[0].pipeSlot == 0u && t2.slice[0].outX == 0u && t2.slice[0].w == 1600u);
    CHECK(t2.slice[1].pipeSlot == 1u && t2.slice[1].outX == 1600u && t2.slice[1].srcX == 1600u && t2.slice[1].w == 1600u);

    // Fail-closed rejections: UBWC4 on DMA, scaled, <4px seam sliver, out-of-bounds.
    OverlayRequestTarget rBad = r1; rBad.ubwc4 = true;
    CHECK(!planOverlay(op, rBad).visible());
    rBad = r1; rBad.dstW = 1200;
    CHECK(!planOverlay(op, rBad).visible());
    rBad = r2; rBad.dstX = 1598; rBad.dstW = rBad.srcW = 1602;
    CHECK(!planOverlay(op, rBad).visible());
    rBad = r1; rBad.dstX = 2500;
    CHECK(!planOverlay(op, rBad).visible());
  }
}

int main() {
  testStageADirectScanout();
  testStageBYuvAndQseed();
  testStageCMultiLayerAndInvariants();
  if (gFailures) {
    fprintf(stderr, "FAILED: %d check(s)\n", gFailures);
    return 1;
  }
  printf("ALL V3 DPU STAGE A/B/C HOST TESTS PASSED!\n");
  return 0;
}
