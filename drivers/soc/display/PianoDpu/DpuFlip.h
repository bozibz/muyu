// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoDpu B1b: zero-copy scanout (.2 and 8). The pipes the boot loader left scanning the boot
// framebuffer (the B1a survey's path) are pointed at another buffer by their source address and stride alone, with one CTL flush; the
// hardware latches the new values at the next frame start (video mode: no START) and CTL_FLUSH reads back 0 for the pipes' bits once
// it did. Below 4 GiB nothing of XNU's: a surface is reached through the DPU's SMMU bank (DpuSmmu.h).
//
// Portable (host tests in tests/dpu_flip_host.cpp): the hardware is an Hw object (the kernel's is in DpuFlip.cpp):
//   uint32_t rd(uint64_t pa); void wr(uint64_t pa, uint32_t v); void barrier()   MDSS/DPU registers (physical addresses)
//   uint32_t smmuRd(uint32_t off); void smmuWr(uint32_t off, uint32_t v)        the apps SMMU (offsets from kSmmu)
//   uint64_t nowUs(); void delayUs(uint32_t); void sleepMs(uint32_t)
//   void vsyncArm(); bool waitVsync(uint32_t us)   the vsync wake-up (true: the interrupt woke it; polled: false after ~1 ms)
//   void attachIrq()                                the MDSS SPI's handler (serviceIrq), once, after setup() found the line low
//   bool irqLive(); void irqMiss(); void irqDelivered(); uint32_t takeIrqBits()   the SPI's state, the status bits its handler cleared
//   uint64_t irqCount()                             the SPI's entries so far (for the summary)
//   void clean(const void *p, size_t n)            the CPU caches over [p, p + n) to the point of coherency (the tables)
//   bool allocTables(uint64_t **cpu, uint64_t *pa); bool allocGuard(uint64_t *pa)
//   uint64_t surfaceLength(const PianoDpuFlipRequest &)                         the memory's length
//   bool surfaceMap(const PianoDpuFlipRequest &, uint64_t *pages, unsigned max, unsigned *count, void **cookie, const char **why)
//                                                prepared (wired), listed as 4 KiB pages, the clean alias made
//   bool surfaceClean(void *cookie, uint64_t offset, uint64_t bytes)             legacy clean through the alias
//   uint32_t surfaceCacheMode(void *cookie)                                      IOSurface allocation mode (0 if unknown)
//   CleanPages surfaceAttributes(const uint64_t *pages, unsigned count)          live physical cache attributes
//   bool surfaceCleanPhysical(const uint64_t *ptes, uint64_t offset, uint64_t bytes)  PoC clean through the DRAM aperture
//   void surfaceRelease(void *cookie)
//   bool testBuffer(uint64_t *pages, unsigned max, unsigned *count, void **cookie)   level 3's 3200x2136 pattern, drawn and cleaned
//   void note(const char *fmt, ...)                 one "PianoDpu: ..." line
// Every entry point is called with the caller's lock held (one flip at a time).
//
// Safety (any one of them puts the boot framebuffer back and turns flips off for the boot; the caller copies from then on): a latch
// that does not come within piano-dpu-latch ms, an SMMU fault (FSR) seen at a latch or by the watch, an underrun (TOP INTR 26/28)
// seen at a latch or by the watch. The revert points the pipes at the boot framebuffer and waits for that latch; only once it
// latched is the translation put back as found and the surfaces let go (with a pipe that may still fetch a window, the window and its
// memory stay: translation off would turn its IOVA into a physical address).
#pragma once
#include <stdint.h>
#include <stddef.h>
#ifdef KERNEL
#include <libkern/libkern.h>   // snprintf
#else
#include <stdio.h>
#endif
#include "DpuClean.h"
#include "DpuCompose.h"
#include "DpuCursor.h"
#include "DpuDirectScanout.h"
#include "DpuSmmu.h"
#include "DpuCadence.h"
#include "DpuScale.h"
#include "DpuYuvQseed.h"
#include "PianoDpuFlipClient.h"

namespace pianodpu {
namespace flip {

// ------------------------------------------------------------------------------------------------------------------ facts
// TOP0 interrupts (msm dpu_hw_interrupts: INTR_EN +0x10, INTR_STATUS +0x14, INTR_CLEAR +0x18; the status latches whether or not the
// bit is enabled, msm clears every set bit and masks by the enable afterwards): INTF1 vsync 27, underruns INTF1 26 / INTF2 28.
constexpr uint32_t kTopIntrClear = 0x018;
constexpr uint32_t kVsyncIntf1 = 1u << 27, kUnderrunBits = 1u << 26 | 1u << 28;
// MDSS HW_INTR_STATUS bit 0: the DPU (its hwirq 0); the MDSS line is GIC SPI 83, level high (DT display-subsystem@ae00000).
constexpr uint32_t kMdssIntrMdp = 1u << 0;
constexpr uint32_t kSpiMdss = 83;
constexpr uint32_t kFormatAlphaEnable = 1u << 8;   // SRC_FORMAT SRCC3_EN: per-pixel alpha
constexpr uint32_t kFourccBgra = 0x42475241u;      // 'BGRA'
constexpr uint32_t kShiftRows = 64;                // level 2: the boot framebuffer shown 64 rows lower
constexpr uint32_t kRowAlign = 64;                 // rows and offsets: multiples of 64 bytes (the policy: see checkSurface)
constexpr uint32_t kCursorFormatBgra = cursor::kFormatBgra;
constexpr uint32_t kCursorUnpackBgra = cursor::kUnpackBgra;
constexpr uint32_t kUbwcUnpackRgba = 0x03010002u;     // R=2, G=0, B=1, A=3 (Adreno TILE6_3 / UBWC4 WZYX order)
constexpr uint32_t kLmBlendOpPremul = cursor::kBlendOpPlaceholder;      // premul-alpha candidate 0x600; live opaque LM0/1=0x00000400u (kBlendModeVerified=false)
constexpr uint32_t kLmConstAlphaFull = cursor::kConstAlphaPlaceholder;  // live SM8635 8-bit FG=0xff, BG=0x00 (0x00ff0000u)
constexpr uint32_t kUbwcStaticRgb4 = 0x40000000u;     // DPU 10.x / UBWC 4.0 RGB static control
constexpr uint32_t kOpModeBwcEn = 1u << 0;            // SSPP_SRC_OP_MODE MDSS_MDP_OP_BWC_EN
constexpr uint32_t kFetchConfigReset = 0x00000087u;   // DPU_FETCH_CONFIG_RESET_VALUE
constexpr uint32_t kUbwcErrorClear = 1u << 31;        // SSPP_UBWC_ERROR_STATUS clear bit
constexpr uint32_t kCtlFlushSelfBit = cursor::kCtlFlushSelfBit;
constexpr uint32_t kDefaultVsyncSliceUs = 12000u;
constexpr uint32_t kVsyncSliceMarginUs = 3000u;
// Stretched 30 Hz still-frame period (33.334 ms) + margin (3 ms) -> 36.334 ms floor (erhai 317c6d55):
// ensures waitLatch() outlasts one full 30 Hz stretched frame even when INTF_VSYNC_PERIOD_F0 still
// reflects the 120 Hz base rate (8.334 ms) or reads 0 (12 ms fallback), preventing false VSync misses.
constexpr uint32_t kStillPeriodUs = (1000000u + kStillHz - 1u) / kStillHz;
constexpr uint32_t kStretchedVsyncSliceFloorUs = kStillPeriodUs + kVsyncSliceMarginUs;

constexpr uint32_t vsyncSliceUs(uint32_t periodUs, bool stretched = false)
{
  const uint32_t base = periodUs ? periodUs + kVsyncSliceMarginUs : kDefaultVsyncSliceUs;
  return (stretched && base < kStretchedVsyncSliceFloorUs) ? kStretchedVsyncSliceFloorUs : base;
}

constexpr uint64_t alignUp64(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

// Hybrid CPU-page / 4 KiB DPU SMMU aperture helpers (shared by DpuFlip.cpp and host unit tests).
constexpr uint64_t kDpuSmmuPageBytes = 4096;
constexpr bool validCpuPageSize(uint64_t ps)
{
  return ps >= kDpuSmmuPageBytes && (ps & (ps - 1)) == 0;
}
template <class ContainsPa, class ValidPage>
inline bool aperturePageForSize(uint64_t pa, uint64_t ps, ContainsPa containsPa, ValidPage validPage)
{
  // DPU/SMMU hardware descriptors are 4 KiB pages; under 16 KiB CPU pages,
  // +4K/+8K/+12K subpages belong to the same CPU ppnum_t (pa / ps).
  if (!validCpuPageSize(ps) || (pa & (kDpuSmmuPageBytes - 1)) != 0) return false;
  const uint64_t pn = pa / ps;
  return pn <= UINT32_MAX && containsPa(pa) && validPage(uint32_t(pn));
}
template <class ContainsPa, class ValidPage>
inline bool aperturePageCachedForSize(uint64_t pa, uint64_t ps, uint32_t &lastValidPn, bool &haveValidPn,
                                      ContainsPa containsPa, ValidPage validPage)
{
  if (!validCpuPageSize(ps) || (pa & (kDpuSmmuPageBytes - 1)) != 0) return false;
  const uint64_t pn = pa / ps;
  if (pn > UINT32_MAX || !containsPa(pa)) return false;
  const uint32_t pn32 = uint32_t(pn);
  if (haveValidPn && pn32 == lastValidPn) return true;
  if (!validPage(pn32)) return false;
  lastValidPn = pn32;
  haveValidPn = true;
  return true;
}

using cursor::setCtlDmaStage;

// The SPI handler: what the MDSS line carries now. Clears the DPU's enabled status bits (the line drops) and returns them; 0 is a
// stray (the caller's storm guard counts it).
template <class Rd, class Wr>
uint32_t serviceIrq(Rd rd, Wr wr)
{
  if (!(rd(kMdss + kMdssIntrStatus) & kMdssIntrMdp)) return 0;
  const uint32_t mine = rd(kMdp + kTopIntrStatus) & rd(kMdp + kTopIntrEn);
  if (mine) wr(kMdp + kTopIntrClear, mine);
  return mine;
}

// --------------------------------------------------------------------------------------------------------------- the path
// One pipe of the boot framebuffer's path, as found (what the revert writes back) and where each of its rects starts in it.
struct PipeState {
  unsigned pipe = 0;          // kPipes index
  bool multirect = false;     // rect 1 fetches too (SRC1, YSTRIDE0's upper half, SRC_FORMAT_REC1)
  uint32_t addr[2] = {0, 0}, offset[2] = {0, 0}, ystride0 = 0, format[2] = {0, 0};
  uint32_t srcXy = 0, src2Addr = 0, ystride1 = 0, ubwcStatic = 0;
  uint32_t opMode = 0, fetchConfig = 0, unpack = 0;
  uint32_t originX = 0, originY = 0;
};
using CursorMixer = cursor::MixerSlot;
struct FlipPath {
  bool ok = false;
  const char *why = nullptr;
  int ctl = -1;
  uint32_t flushMask = 0;
  unsigned count = 0;         // pipes
  PipeState pipe[4];
  unsigned rects = 0;
  bool alpha = false;         // a rect's format uses per-pixel alpha: cleared while a surface is shown
  bool counter = false;       // INTF1's frame counter runs
  // HW cursor pipe allocation on dual-LM DPU 10.x paths (DpuCursor.h)
  cursor::Plan cursorPlan{};
  // 3-layer HW overlay MPO allocation (DMA1 [+ DMA2]; DMA3/DMA4 strictly reserved for PianoDp)
  compose::OverlayPlan overlayPlan{};
  uint64_t flushPa() const { return kMdp + kCtlBase + kCtlStride * unsigned(ctl) + kCtlFlush; }
};
inline FlipPath flipPath(const Survey &s, uint32_t flushOverride, bool multiLayerEnabled = false)
{
  FlipPath f;
  if (!s.clocks.readable) {
    f.why = "the display clocks' gate is closed: nothing was surveyed";
    return f;
  }
  const Path p = viewPath(s);
  f.ctl = p.ctl;
  f.alpha = p.alpha;
  f.counter = viewIntf(s.intfs[1]).frameCounter;
  if (p.ctl < 0) f.why = "no CTL drives INTF1/INTF2";
  else if (!p.view.video) f.why = "the CTL is in command mode (a flip there needs START)";
  else if (!p.splashRects) f.why = "no pipe fetches the boot framebuffer";
  else if (!p.flippable) f.why = "the boot framebuffer's pipes need more than an address change ('BGRA' linear, boot stride)";
  else if (!p.stagedOk) f.why = "a pipe of the boot framebuffer is not staged in the CTL's mixers";
  if (f.why) return f;
  for (unsigned i = 0; i < kPipeCount; ++i) {
    if (!((p.splashPipes >> i) & 1u)) continue;
    const PipeRegs &r = s.pipes[i];
    const PipeView v = viewPipe(r);
    if (v.rect1 && !(v.fromSplash[0] && v.fromSplash[1])) {
      f.why = "a multirect pipe with one rect outside the boot framebuffer";
      return f;
    }
    if (f.count == 4) {
      f.why = "more than four pipes fetch the boot framebuffer";
      return f;
    }
    PipeState &ps = f.pipe[f.count++];
    ps.pipe = i;
    ps.multirect = v.rect1;
    ps.ystride0 = r.ystride[0];
    ps.format[0] = r.format;
    ps.format[1] = r.format1;
    ps.srcXy = r.srcXy;
    ps.src2Addr = r.addr[2];
    ps.ystride1 = r.ystride[1];
    ps.ubwcStatic = r.ubwcStatic;
    ps.opMode = r.opMode;
    ps.fetchConfig = r.fetchConfig;
    ps.unpack = r.unpack;
    ps.originX = v.origin[0].valid ? v.origin[0].x : 0u;
    ps.originY = v.origin[0].valid ? v.origin[0].y : 0u;
    if (f.count == 1) {
      // Strip UBWC4 HBB bits [20:18] so linear DMA cursor inherits 0x87 rather than VIG0's 0xc0087.
      f.cursorPlan.refFetchConfig = r.fetchConfig ? (r.fetchConfig & ~(7u << 18)) : cursor::kDmaFetchConfig;
      f.cursorPlan.refQosCtrl = r.qos ? r.qos : cursor::kDmaQosCtrl;
    }
    for (unsigned k = 0; k < (v.rect1 ? 2u : 1u); ++k) {
      ps.addr[k] = v.addr[k];
      ps.offset[k] = v.addr[k] - uint32_t(kSplash);
      ++f.rects;
    }
  }
  f.flushMask = flushOverride ? flushOverride : flipFlushMask(p.splashPipes);
  // Allocate ONE spare non-VIG DMA pipe staged on BOTH LM0 and LM1 (SM8635 Source-Split HW cursor).
  const uint32_t refFetch = f.cursorPlan.refFetchConfig;
  const uint32_t refQos = f.cursorPlan.refQosCtrl;
  cursor::capable(s, f.ctl, p.view.lms, p.splashPipes, f.cursorPlan);
  f.cursorPlan.refFetchConfig = refFetch;
  f.cursorPlan.refQosCtrl = refQos;
  // Allocate spare internal DMA pipes (DMA1 [+ DMA2]) for 3-layer overlay MPO ONLY when piano-dpu-multilayer=1,
  // reserving DMA3/DMA4 for PianoDp and leaving DMA1/DMA2 completely untouched in default 2-layer mode.
  if (multiLayerEnabled) {
    compose::overlayCapable(s, f.ctl, p.view.lms, p.splashPipes, f.cursorPlan, f.overlayPlan,
                            /*reserveExternalDpPipes=*/true);
    f.overlayPlan.refFetchConfig = refFetch;
    f.overlayPlan.refQosCtrl = refQos;
  }
  f.ok = true;
  return f;
}

// Where the pipes fetch: the address of the boot framebuffer's pixel (0, 0) in the buffer shown, and its row bytes. A rect that starts
// at offset o in the boot framebuffer (row o / 12800, byte o % 12800) starts at the same row and byte of that buffer.
struct Target {
  uint32_t base = uint32_t(kSplash), stride = kSplashStride;
  bool surface = false;       // not the boot framebuffer (the alpha bit cleared when the path has one)
  uint32_t sourceX = 0, sourceY = 0, sourceWidth = kPanelWidth, sourceHeight = kPanelHeight;
  bool ubwc = false;
  uint32_t metaBase = 0, metaStride = 0;
};
using CursorTarget = cursor::RequestTarget;
using OverlayTargetReq = compose::OverlayRequestTarget;
constexpr uint32_t rectAddress(uint32_t offset, const Target &t)
{
  return t.base + (offset / kSplashStride) * t.stride + offset % kSplashStride;
}
inline bool isScaled(const Target &t)
{
  return t.surface && (t.sourceWidth != kPanelWidth || t.sourceHeight != kPanelHeight || t.sourceX || t.sourceY);
}
inline bool sameScale(const Target &a, const Target &b)
{
  const bool sa = isScaled(a), sb = isScaled(b);
  if (!sa && !sb) return true;
  return sa == sb && a.sourceX == b.sourceX && a.sourceY == b.sourceY &&
         a.sourceWidth == b.sourceWidth && a.sourceHeight == b.sourceHeight;
}
inline bool sameTarget(const Target &a, const Target &b)
{
  return a.base == b.base && a.stride == b.stride && a.surface == b.surface &&
         a.sourceX == b.sourceX && a.sourceY == b.sourceY &&
         a.sourceWidth == b.sourceWidth && a.sourceHeight == b.sourceHeight &&
         a.ubwc == b.ubwc && a.metaBase == b.metaBase && a.metaStride == b.metaStride;
}

// The surface rules (linear 'BGRA' or 2-plane UBWC4 'BGRA' requests NativeGopDisplay sends).
struct Need {
  uint32_t result = kPianoDpuFlipShown;
  uint64_t bytes = 0;         // linear: from offset to last row end; UBWC4: aligned data plane bytes
  uint64_t metaBytes = 0;     // UBWC4: aligned meta plane bytes
  bool ubwc = false;
};
inline Need checkSurface(const PianoDpuFlipRequest &r, bool ubwcEnabled = false)
{
  Need n;
  if (r.size < sizeof(PianoDpuFlipRequest) || r.version != kPianoDpuFlipVersion) {
    n.result = kPianoDpuFlipVersionMismatch;
    return n;
  }
  const uint32_t w = r.sourceWidth ? r.sourceWidth : kPanelWidth, h = r.sourceHeight ? r.sourceHeight : kPanelHeight;
  const bool isUbwc = (r.flags & kPianoDpuFlipFlagUbwc4) != 0;
  n.ubwc = isUbwc;
  if (isUbwc) {
    if (!ubwcEnabled || r.format != kFourccBgra) n.result = kPianoDpuFlipFormat;
    else if (r.planes != 2) n.result = kPianoDpuFlipPlanes;
    else if (!w || !h || w > 8192 || h > 8192 || r.width < 64 || r.height < 16 || r.width > 8192 || r.height > 8192 ||
             uint64_t(r.sourceX) + w > r.width || uint64_t(r.sourceY) + h > r.height)
      n.result = kPianoDpuFlipSize;
    else {
      const uint64_t minRow = alignUp64(uint64_t(r.width) * 4ull, 256);
      const uint64_t minMetaRow = alignUp64((uint64_t(r.width) + 15ull) / 16ull, 64);
      if (r.rowBytes > 0xffff || r.rowBytes < minRow || (r.rowBytes % 256) ||
          r.metaRowBytes > 0xffff || r.metaRowBytes < minMetaRow || (r.metaRowBytes % 64))
        n.result = kPianoDpuFlipStride;
      else if ((r.offset % 4096) || (r.metaOffset % 4096))
        n.result = kPianoDpuFlipAlign;
    }
    if (n.result != kPianoDpuFlipShown) return n;
    n.bytes = alignUp64(r.rowBytes * alignUp64(r.height, 16), 4096);
    const uint64_t metaRows = alignUp64((r.height + 3) / 4, 16);
    n.metaBytes = alignUp64(uint64_t(r.metaRowBytes) * metaRows, 4096);
    const uint64_t slotLimit = smmu::kSlotBytes - smmu::kGuardPages * 4096ull;
    if (r.offset > slotLimit || r.metaOffset > slotLimit ||
        n.bytes + 4096 > slotLimit - r.offset || n.metaBytes + 4096 > slotLimit - r.metaOffset ||
        !(r.offset + n.bytes <= r.metaOffset || r.metaOffset + n.metaBytes <= r.offset))
      n.result = kPianoDpuFlipSize;
    return n;
  }
  if (r.format != kFourccBgra) n.result = kPianoDpuFlipFormat;
  else if (r.planes > 1) n.result = kPianoDpuFlipPlanes;
  else if (!w || !h || w > 8192 || h > 8192 || r.width > 8192 || r.height > 8192 ||
           uint64_t(r.sourceX) + w > r.width || uint64_t(r.sourceY) + h > r.height) n.result = kPianoDpuFlipSize;
  else if (r.rowBytes > 0xffff || r.width > r.rowBytes / 4 || r.rowBytes % kRowAlign) n.result = kPianoDpuFlipStride;
  else if (r.offset % kRowAlign) n.result = kPianoDpuFlipAlign;
  if (n.result != kPianoDpuFlipShown) return n;
  n.bytes = (uint64_t(r.sourceY) + h - 1) * r.rowBytes + (uint64_t(r.sourceX) + w) * 4;
  if (r.offset > smmu::kSlotBytes || r.offset + n.bytes + 4096 > smmu::kSlotBytes - smmu::kGuardPages * 4096ull)
    n.result = kPianoDpuFlipSize;
  return n;
}

inline uint32_t checkCursor(const PianoDpuFlipRequest &r, bool enabled, bool capable, uint64_t *bytesOut)
{
  if (!(r.flags & kPianoDpuFlipFlagCursorPresent)) {
    *bytesOut = 0;
    return kPianoDpuFlipShown;
  }
  if (!enabled || !capable) return kPianoDpuFlipCursorOff;
  if (!r.cursorSurface || !r.cursorMemory) return kPianoDpuFlipMemory;
  if (!r.cursorWidth || !r.cursorHeight || r.cursorWidth > cursor::kMaxDim || r.cursorHeight > cursor::kMaxDim ||
      r.cursorDstX < 0 || r.cursorDstY < 0 || r.cursorSrcW <= 0 || r.cursorSrcH <= 0 ||
      r.cursorSrcX < 0 || r.cursorSrcY < 0 ||
      uint64_t(r.cursorDstX) + uint64_t(r.cursorSrcW) > kPanelWidth ||
      uint64_t(r.cursorDstY) + uint64_t(r.cursorSrcH) > kPanelHeight ||
      uint64_t(r.cursorSrcX) + uint64_t(r.cursorSrcW) > r.cursorWidth ||
      uint64_t(r.cursorSrcY) + uint64_t(r.cursorSrcH) > r.cursorHeight)
    return kPianoDpuFlipSize;
  if (r.cursorRowBytes > 0xffff || r.cursorRowBytes < r.cursorWidth * 4 || (r.cursorRowBytes % kRowAlign))
    return kPianoDpuFlipStride;
  if (r.cursorOffset % kRowAlign) return kPianoDpuFlipAlign;
  const uint64_t need = (uint64_t(r.cursorSrcY) + uint64_t(r.cursorSrcH) - 1) * r.cursorRowBytes +
                        (uint64_t(r.cursorSrcX) + uint64_t(r.cursorSrcW)) * 4;
  if (r.cursorOffset > smmu::kCursorSlotBytes ||
      r.cursorOffset + need + 4096 > smmu::kCursorSlotBytes - smmu::kGuardPages * 4096ull)
    return kPianoDpuFlipSize;
  *bytesOut = need;
  return kPianoDpuFlipShown;
}

inline uint32_t checkOverlay(const PianoDpuFlipRequest &r, bool enabled, const compose::OverlayPlan &plan,
                             uint64_t *bytesOut)
{
  if (!(r.flags & kPianoDpuFlipFlagOverlayPresent)) {
    *bytesOut = 0;
    return kPianoDpuFlipShown;
  }
  if (!enabled || !plan.capable) return kPianoDpuFlipOverlayOff;
  if (!r.overlaySurface || !r.overlayMemory) return kPianoDpuFlipMemory;
  // SM8635 DMA1/DMA2 overlay pipes have no hardware UBWC4 decoder; UBWC4 stays strictly on VIG0/VIG1.
  if (r.flags & kPianoDpuFlipFlagOverlayUbwc4) return kPianoDpuFlipOverlayOff;
  if (r.overlayFormat != kFourccBgra) return kPianoDpuFlipFormat;
  if (r.overlayPlanes > 1u) return kPianoDpuFlipPlanes;
  if (!r.overlayWidth || !r.overlayHeight || r.overlayWidth > 8192u || r.overlayHeight > 8192u ||
      r.overlaySrcX < 0 || r.overlaySrcY < 0 || r.overlaySrcW <= 0 || r.overlaySrcH <= 0 ||
      r.overlayDstX < 0 || r.overlayDstY < 0 || r.overlayDstW <= 0 || r.overlayDstH <= 0 ||
      r.overlaySrcW != r.overlayDstW || r.overlaySrcH != r.overlayDstH ||
      uint64_t(r.overlaySrcX) + uint64_t(r.overlaySrcW) > r.overlayWidth ||
      uint64_t(r.overlaySrcY) + uint64_t(r.overlaySrcH) > r.overlayHeight ||
      uint64_t(r.overlayDstX) + uint64_t(r.overlayDstW) > kPanelWidth ||
      uint64_t(r.overlayDstY) + uint64_t(r.overlayDstH) > kPanelHeight)
    return kPianoDpuFlipSize;
  if (r.overlayRowBytes > 0xffffu || r.overlayRowBytes < r.overlayWidth * 4u || (r.overlayRowBytes % kRowAlign))
    return kPianoDpuFlipStride;
  if (r.overlayOffset % kRowAlign) return kPianoDpuFlipAlign;
  const uint64_t need = (uint64_t(r.overlaySrcY) + uint64_t(r.overlaySrcH) - 1ull) * r.overlayRowBytes +
                        (uint64_t(r.overlaySrcX) + uint64_t(r.overlaySrcW)) * 4ull;
  if (r.overlayOffset > smmu::kOverlaySlotBytes ||
      r.overlayOffset + need + 4096ull > smmu::kOverlaySlotBytes - smmu::kGuardPages * 4096ull)
    return kPianoDpuFlipSize;
  // Dry-run pipe/split planner to fail-closed reject <4px seam slivers or missing second pipe before SMMU mapping.
  OverlayTargetReq dry{};
  dry.active = true;
  dry.base = smmu::overlaySlotIova(0);
  dry.stride = r.overlayRowBytes;
  dry.srcX = r.overlaySrcX;
  dry.srcY = r.overlaySrcY;
  dry.srcW = r.overlaySrcW;
  dry.srcH = r.overlaySrcH;
  dry.dstX = r.overlayDstX;
  dry.dstY = r.overlayDstY;
  dry.dstW = r.overlayDstW;
  dry.dstH = r.overlayDstH;
  if (!compose::planOverlay(plan, dry).visible()) return kPianoDpuFlipOverlayOff;
  *bytesOut = need;
  return kPianoDpuFlipShown;
}

// The boot loader's translation of the splash, walked every 2 MiB and at its last page (a bank with translation on is taken over
// only when it maps the boot framebuffer to itself: the switch through "off" then changes nothing on the panel).
template <class Load64>
bool splashIdentity(const SmmuBank &b, Load64 load64, unsigned *walks, uint64_t *badIova)
{
  *walks = 0;
  for (uint64_t at = kSplash;; at += 0x200000) {
    const uint64_t iova = at < kSplash + kSplashBytes ? at : kSplash + kSplashBytes - 0x1000;
    const Walk w = walk(b, iova, load64);
    ++*walks;
    if (!w.ok || w.pa != iova) {
      *badIova = iova;
      return false;
    }
    if (at >= kSplash + kSplashBytes) return true;
  }
}

// --------------------------------------------------------------------------------------------------------------- the engine
struct Config {
  uint32_t level = 1;         // piano-dpu-flip: 1 reflush, 2 + shifted flip, 3 + SMMU in place and a test pattern, 4 serve flips
  bool irq = true;            // piano-dpu-irq: the vsync interrupt (else CTL_FLUSH polled every ~1 ms)
  uint32_t clean = 1;         // piano-dpu-clean: 0 never, 1 through a cacheable alias when one can be made, 2 required
  bool cleanSkip = false;     // piano-dpu-clean-skip=1|2: strict cleans, WC-preserving aperture
  uint32_t cleanSkipPolicy = 0;  // 0 off, 1 strict WC metadata + pmap, 2 + pmap-WC fallback when metadata==0
  bool forceFullClean = false;  // same-boot control for the conditional policy
  uint32_t flush = 0;         // piano-dpu-flush: a CTL_FLUSH mask instead of the pipes' bits (0)
  bool underrun = true;       // piano-dpu-underrun: an underrun reverts
  uint32_t latchMs = 84;      // piano-dpu-latch: the latch timeout (84 ms, Linux kickoff timeout)
  uint32_t watchS = 10;       // piano-dpu-watch: the fault/underrun check while a surface is shown (0 off)
  uint32_t reflushes = 3;     // level 1
  uint32_t holdMs = 2000;     // levels 2 and 3: how long the shifted picture / the pattern stays
  uint32_t minuteMs = 60000;  // level 3: the second fault check
  uint32_t summaryS = 60;     // the rate-limited summary line
  uint32_t detailFlips = 8;   // flips logged one by one
  uint32_t cadenceS = 0;      // piano-dpu-cadence=S (default 0 off): a "cadence N:" line every S s of flips (DpuCadence.h)
  uint32_t cleanThreads = 1;  // piano-dpu-clean-threads=N (1..8, default 1): the clean of a flip split over N threads (DpuFlip.cpp)
  bool cursorEnabled = true;  // piano-dpu-cursor (default 1 on; piano-dpu-cursor=0 disables): HW cursor pipe on dual-LM DPU 10.x
  bool ubwcEnabled = false;   // piano-dpu-ubwc (runtime default 2 on, =0 off): 2-plane UBWC4 'BGRA' zero-copy scanout
  bool cursorDiagnostics = false; // piano-dpu-cursor-diagnostics=1: bounded post-latch register snapshots
  bool cursorRewriteCtl = false; // piano-dpu-cursor-rewrite-ctl=1: rewrite both LM/CTL cursor state while visible
  bool cursorCopyQos = false; // piano-dpu-cursor-copy-qos=1: DMA0/1 only, while active
  bool cursorFullClean = false; // piano-dpu-cursor-full-clean=1: clean the whole cursor backing on each use
  bool cursorStraightAlpha = true; // default straight alpha (0x602); piano-dpu-cursor-premul-alpha=1 or piano-dpu-cursor-straight-alpha=0 for premul (0x600)
  uint32_t cursorWarmupUbwcFlips = cursor::kDefaultUbwcWarmupFlips; // clean non-reuse UBWC primary flips required before HW cursor stages on UBWC
  uint32_t maxConsecutiveNonCursorUnderrun = 3; // consecutive non-cursor underruns before reverting B1b (reset on clean flip)
  uint32_t wakeGraceFlips = 6;                  // post-wake grace window armed by notePanelWake()
  cursor::FaultPolicy cursorFaultPolicy{}; // configurable missed-latch / underrun grading thresholds
  // Runtime controls are written by machdep sysctls and consumed at the start of a flip transaction.
  // They are separate uint32_t words so the sysctl side never races a bool store.
  uint32_t cursorRewriteCtlLive = 0;
  uint32_t cursorCopyQosLive = 0;
  uint32_t cursorFullCleanLive = 0;
  uint32_t cursorEnabledLive = 1;
  uint32_t cursorPipeLive = 0;       // 0: DMA0/1, 1: DMA2/3 (selection is gated)
  uint32_t cursorRearmPending = 0;   // write-only request, consumed by the flip thread
  uint32_t cursorPipePending = 0;
  uint32_t cursorPipe = 0;
  bool cursorLab = false;
  bool runtimeControlsInitialized = false;
  // Wave 3 V3 DPU default-OFF gates (DpuDirectScanout.h / DpuYuvQseed.h / DpuCompose.h).
  direct_scanout::Config directScanout{};
  yuv_qseed::Config yuvQseed{};
  compose::Config compose{};
  uint32_t v3DirectScanoutLive = 0;   // machdep.piano_dpu_direct_scanout (default 0 OFF)
  uint32_t v3YuvLive = 0;             // machdep.piano_dpu_yuv (default 0 OFF)
  uint32_t v3QseedExactLive = 0;      // machdep.piano_dpu_qseed_exact (default 0 OFF)
  uint32_t v3MultiLayerLive = 0;      // machdep.piano_dpu_multilayer (default 0 OFF)
};

enum class State : uint8_t { off, ready, failed };

struct Latch {
  bool ok = false;
  uint32_t us = 0, irqs = 0, slices = 0, flush = 0, flushVerify = 0;
  uint64_t latchTimeAbs = 0, latchSeq = 0;
};

// DRM-style vblank off delay for INTF1 vsync IRQ (kVsyncIntf1): keep the IRQ armed across active swaps
// and turn it off after `idleLeft` consecutive vsync interrupts with no flip in flight or new activity.
struct VblankGate {
  bool flipBusy = false;
  uint32_t idleLeft = 0;
  bool enabled = false;

  bool wanted() const { return flipBusy || idleLeft > 0; }
  bool beginFlip(uint32_t keepFrames)
  {
    flipBusy = true;
    if (keepFrames > idleLeft) idleLeft = keepFrames;
    const bool turnOn = !enabled;
    enabled = true;
    return turnOn;
  }
  bool endFlip()
  {
    flipBusy = false;
    if (idleLeft > 0) return false;
    const bool turnOff = enabled;
    enabled = false;
    return turnOff;
  }
  bool activity(uint32_t frames)
  {
    if (frames > idleLeft) idleLeft = frames;
    const bool turnOn = !enabled && wanted();
    if (turnOn) enabled = true;
    return turnOn;
  }
  bool onVsyncIrq()
  {
    if (flipBusy) return false;
    if (idleLeft > 0 && --idleLeft > 0) return false;
    const bool turnOff = enabled;
    enabled = false;
    return turnOff;
  }
  bool disable()
  {
    flipBusy = false;
    idleLeft = 0;
    const bool turnOff = enabled;
    enabled = false;
    return turnOff;
  }
};

// piano-dpu-cadence: what a period of flips showed (the 120 Hz analysis, private notes GPU-120.md: the interval between two latched
// flips of new surfaces is the presented cadence; the CPU part before the flush decides whether one period of 8.333 ms is enough).
struct Cadence {
  Hist interval, clean, latch, work, arrive;
  uint64_t lastLatchUs = 0, windowStartUs = 0, flips = 0, reshows = 0, gaps = 0, lines = 0;
  static constexpr uint64_t kGapUs = 100000;   // a longer interval is idle, not a cadence: counted, not in the histogram
  void reset(uint64_t now)
  {
    interval.clear();
    clean.clear();
    latch.clear();
    work.clear();
    arrive.clear();
    windowStartUs = now;
    flips = reshows = gaps = 0;
  }
};

struct Stats {
  uint64_t flips = 0, reshows = 0, toBoot = 0, maps = 0, evictions = 0, cleans = 0, uncleaned = 0;
  uint64_t latchUs = 0, latchMaxUs = 0, mapUs = 0, cleanUs = 0, workUs = 0, copyUs = 0;
  uint64_t refused[kPianoDpuFlipResults] = {};
  uint64_t windowStartUs = 0, windowFlips = 0, windowRefused = 0;
  uint64_t cleanSkips = 0, cleanInits = 0, cleanFailures = 0, aliasFailures = 0, cleanCheckUs = 0;
  uint64_t cleanFull = 0, cleanPolicyWrites = 0, cleanUnderruns = 0;
  uint64_t cleanReasons[unsigned(CleanReason::count)] = {};
  uint64_t cursorFlips = 0, cursorHides = 0, ubwcFlips = 0;
  uint64_t overlayFlips = 0, overlayHides = 0, threeLayerFlips = 0;
  uint64_t cursorFullCleans = 0;
  uint64_t cursorDeferredWarmup = 0;
  uint64_t cursorTransientRefusals = 0;
  uint64_t ubwcTransientRefusals = 0;
  uint64_t transientUnderruns = 0;
  uint64_t panelWakes = 0;
  uint64_t latchTimeouts = 0, lateLatches = 0;
  uint64_t revertReadbackMismatches = 0, revertMismatchEvents = 0;

  void recordCleanShown(CleanEpoch::Action action)
  {
    if (action == CleanEpoch::Action::skipped) ++cleanSkips;
    else if (action == CleanEpoch::Action::initialized) ++cleanInits;
    else if (action == CleanEpoch::Action::fallback) ++cleanFull;
  }

  template<class Line>
  void formatClean(Line line) const
  {
    const auto n = [](uint64_t value) { return static_cast<unsigned long long>(value); };
    line("clean: shown %llu maps %llu evictions %llu passes %llu init %llu skip %llu failed %llu alias-failed %llu without %llu",
         n(flips + reshows), n(maps), n(evictions), n(cleans), n(cleanInits), n(cleanSkips), n(cleanFailures), n(aliasFailures), n(uncleaned));
    const auto reason = [&](CleanReason r) { return n(cleanReasons[unsigned(r)]); };
    line("clean: fallback forced %llu handoff %llu unknown-mode %llu mode %llu attrs %llu backing %llu init-clean %llu",
         reason(CleanReason::forced), reason(CleanReason::handoff), reason(CleanReason::unknownMode), reason(CleanReason::mode),
         reason(CleanReason::attributes), reason(CleanReason::backing), reason(CleanReason::initialClean));
    line("clean: pixel-us %llu check-us %llu", n(cleanUs), n(cleanCheckUs));
  }
};

struct CleanQualification {
  int policy = -1;   // -1 legacy, 0 strict full clean, 1 verified-WC skip, 2 + pmap-WC fallback
  bool serving = false;
  uint32_t pendingUnderruns = 0;   // acknowledged by the IRQ, not yet consumed by the flip/watch path
};

template <class Hw>
class Flipper {
 public:
  constexpr explicit Flipper(Hw &h) : hw(h) {}   // constant-initialized as a kernel global: no static constructor

  Hw &hw;
  Config cfg;
  FlipPath path;
  State state = State::off;
  bool smmuOn = false;
  smmu::BankPlan plan;
  smmu::BankRegs found;
  smmu::Tables tables;
  smmu::Slots slots;
  smmu::CursorSlots cursorSlots;
  smmu::OverlaySlots overlaySlots;
  uint64_t guardPa = 0;
  scale::Saved scaling[4];
  bool scaleReady = false;
  Target current;             // what the pipes fetch (latched)
  Target programmed;          // shadow register state, including a flush that has not latched
  bool programmedValid = false;
  CursorTarget currentCursor;
  CursorTarget programmedCursor;
  bool programmedCursorValid = false;
  cursor::Target programmedCursorTarget{};
  uint8_t programmedCursorStage = 0;  // 0=inactive, cursorPlan.ctlStage (2-layer), or overlayPlan.cursorTopCtlStage (3-layer)
  OverlayTargetReq currentOverlay;
  OverlayTargetReq programmedOverlay;
  bool programmedOverlayValid = false;
  compose::OverlayTarget programmedOverlayTarget{};
  bool cursorForceRewrite = false;   // force full cursor QoS/LM/CTL rewrite after power/timing discontinuity
  bool overlayForceRewrite = false;  // force full overlay pipe/LM/CTL rewrite or unstage after power/timing discontinuity
  uint32_t ctlLayer[2] = {}, ctlLayerExt[2] = {}, ctlLayerExt2[2] = {}, ctlLayerExt4[2] = {};
  uint32_t ctlFetchActive = 0;
  uint32_t lastFlushMask = 0;
  bool unlatched = false;     // programmed was flushed but has not been seen to latch (a latch timeout)
  uint32_t pendingFlushMask = 0;
  uint32_t intrEn = 0;        // TOP INTR_EN as this driver keeps it
  uint32_t baseEn = 0;        // bits enabled whenever we run (the underruns, when their status does not latch by itself)
  VblankGate vblank;
  uint32_t vblankKeepFrames = 0;
  // SM8635 INTF_AVR_CONTROL live stretching stays off until verified (待对照 muyu 实时 FDT/厂商模块核实).
  // When enabled, a stretched 30 Hz front porch exits only on the next VSync IRQ (frameStarted()), never mid-porch.
  bool stretches = false;     // timing engines prepared for still()
  bool stretched = false;     // the frames are currently long (30 Hz VFP stretch active)
  bool leaving = false;       // clear stretch on the next VSync IRQ
  bool steady = false;        // suppress still() while active (e.g. stylus/steady rate)
  bool rawLatch = true;       // TOP INTR_STATUS latches the vsync with its enable off
  uint32_t foundIntrEn = 0;
  uint32_t mdssBefore = 0;    // MDSS HW_INTR_STATUS after the DPU's enables went off: another block holds the line when not 0
  const char *failure = nullptr;
  Stats st;
  Cadence cad;
  CleanEpoch cleanEpochs[smmu::kSlots];
  uint64_t backingBytes[smmu::kSlots] = {};
  CleanEpoch cursorCleanEpochs[smmu::kCursorSlots];
  uint64_t cursorBackingBytes[smmu::kCursorSlots] = {};
  CleanEpoch overlayCleanEpochs[smmu::kOverlaySlots];
  uint64_t overlayBackingBytes[smmu::kOverlaySlots] = {};
  uint64_t *pages = nullptr;   // kSlotPages entries, the caller's (kSlotPages * 8 bytes: not in the kext's __DATA)
  uint32_t cursorDiagnosticLines = 0;
  uint32_t latchDiagnosticLines = 0;
  uint32_t lastTop = 0, lastIrq = 0;
  uint64_t splitFrames = 0;
  bool faultLogged = false;
  bool ubwcFaultLogged = false;
  bool ubwcCursorOnlyReuse = false;
  bool revertComplete = false;
  bool rearmDeferredLogged = false;
  uint32_t lastDeferredPipe = UINT32_MAX;
  cursor::FaultTracker cursorFaults{};
  cursor::WarmupGate cursorWarmup{};
  cursor::State cursorState = cursor::State::disabled;
  uint32_t consecutiveNonCursorUnderruns = 0;
  uint32_t wakeGraceFlips = 0;
  uint32_t lastUbwcPipeErrors[4] = {};
  bool bootUbwcCaptured = false;
  uint32_t bootMdssUbwcStatic = 0, bootMdssUbwcCtrl2 = 0, bootMdssUbwcPredMode = 0;
  // DPU 10.x uses CREQ_LUT_0/1, not the legacy 32-bit LUT at 0x68 (offsets shared with DpuCursor.h).
  static constexpr const uint32_t (&qosOffsets)[5] = cursor::kQosOffsets;
  using QosValues = cursor::QosValues;
  QosValues bootQos[4] = {};
  QosValues readQos(uint64_t pb) { return cursor::readQos(hw, pb); }
  bool split(const CursorTarget &ct) const {
    return path.cursorPlan.capable && ct.active && ct.dstX < path.cursorPlan.seamX &&
           ct.dstX + ct.srcW > path.cursorPlan.seamX;
  }
  void consumeRuntimeCursorControls()
  {
    if (!cfg.runtimeControlsInitialized) return; // host model tests set Config directly
    cfg.cursorRewriteCtl = __atomic_load_n(&cfg.cursorRewriteCtlLive, __ATOMIC_ACQUIRE) != 0;
    cfg.cursorCopyQos = __atomic_load_n(&cfg.cursorCopyQosLive, __ATOMIC_ACQUIRE) != 0;
    cfg.cursorFullClean = __atomic_load_n(&cfg.cursorFullCleanLive, __ATOMIC_ACQUIRE) != 0;
    cfg.cursorEnabled = __atomic_load_n(&cfg.cursorEnabledLive, __ATOMIC_ACQUIRE) != 0;
    cfg.compose.multiLayerEnabled = __atomic_load_n(&cfg.v3MultiLayerLive, __ATOMIC_ACQUIRE) != 0;
    const uint32_t requestedPipe = __atomic_load_n(&cfg.cursorPipeLive, __ATOMIC_ACQUIRE);
    if (requestedPipe != cfg.cursorPipe) {
      cfg.cursorPipePending = requestedPipe;
      if (requestedPipe != lastDeferredPipe) {
        lastDeferredPipe = requestedPipe;
        if (!cfg.cursorLab || state != State::failed || !revertComplete ||
            currentCursor.active || programmedCursorTarget.active) {
          hw.note("cursor pipe change deferred while active (requested=%u current=%u)", requestedPipe, cfg.cursorPipe);
        } else {
          // Path allocation is fixed during ladder().  Do not mutate it at run time.
          // The pending value is retained for a future rearm that can rebuild the path.
          hw.note("cursor pipe change pending (requested=%u current=%u): rearm required", requestedPipe, cfg.cursorPipe);
        }
      }
    } else {
      lastDeferredPipe = UINT32_MAX;
    }
    if (__atomic_exchange_n(&cfg.cursorRearmPending, 0u, __ATOMIC_ACQ_REL)) {
      if (!cfg.cursorLab) {
        // Never write cursorRearmPending back to 1 when lab mode is disabled,
        // otherwise every subsequent flip logs a deferred message forever.
        rearmDeferredLogged = false;
        hw.note("cursor rearm ignored (piano-dpu-cursor-lab=0)");
      } else if (state != State::failed || !revertComplete ||
                 currentCursor.active || programmedCursorTarget.active) {
        if (!rearmDeferredLogged) {
          rearmDeferredLogged = true;
          hw.note("cursor rearm deferred while active");
        }
        __atomic_store_n(&cfg.cursorRearmPending, 1u, __ATOMIC_RELEASE);
      } else {
        rearmDeferredLogged = false;
        faultLogged = false;
        ubwcFaultLogged = false;
        cursorDiagnosticLines = 0;
        latchDiagnosticLines = 0;
        cursorFaults.resetAll();
        cursorWarmup.reset();
        hw.note("cursor rearm accepted at a safe frame boundary; lab restart pending");
      }
    } else {
      rearmDeferredLogged = false;
    }
  }
  void faultSnapshot(const char *why, uint32_t f, uint32_t u, uint32_t ue = 0, bool cursorOnlyReuse = false,
                     bool prevFrameUbwc = false) {
    const bool ubwc = ue != 0;
    if ((!ubwc && (!cfg.cursorDiagnostics || faultLogged)) || (ubwc && ubwcFaultLogged) || !path.ok) return;
    if (ubwc) ubwcFaultLogged = true;
    else faultLogged = true;
    const auto &ct = programmedCursor;
    const uint64_t cb = kMdp + kCtlBase + kCtlStride * unsigned(path.ctl);
    const uint32_t flush = hw.rd(path.flushPa()), fetch = hw.rd(cb + kCtlFetchActive);
    hw.note("cursor fault %s top=%#x irq=%#x underrun=%#x intf1=%u intf2=%u fsr=%#x fetch=%#x flush=%#x mask=%#x ubwc=%#x cursor-only-fFlippedSurface=%u prev-frame-ubwc=%u",
            why, lastTop, lastIrq, u, (u >> 26) & 1u, (u >> 28) & 1u, f, fetch, flush, lastFlushMask, ue, cursorOnlyReuse,
            unsigned(prevFrameUbwc));
    hw.note("cursor fault dst=%d,%d src=%d,%d %dx%d split=%u prior-split=%llu A=%u B=%u C=%u ubwc=%#x cursor-only-fFlippedSurface=%u",
            ct.dstX, ct.dstY, ct.srcX, ct.srcY, ct.srcW, ct.srcH, unsigned(split(ct)),
            (unsigned long long)splitFrames, cfg.cursorRewriteCtl, cfg.cursorFullClean, cfg.cursorCopyQos, ue, cursorOnlyReuse);
    for (unsigned i = 0; i < 2 && path.cursorPlan.capable; ++i) {
      const auto &ms = path.cursorPlan.mixer[i];
      const uint64_t b = cb + 4u * ms.lm;
      hw.note("cursor fault %s lm=%u stage=%u layer=%#x ext=%#x ext2=%#x ext4=%#x",
              kPipes[path.cursorPlan.pipe].name, ms.lm, path.cursorPlan.ctlStage, hw.rd(b + kCtlLayerBase), hw.rd(b + kCtlLayerExtBase),
              hw.rd(b + kCtlLayerExt2Base), hw.rd(b + kCtlLayerExt4Base));
    }
    for (unsigned i = 0; i < 4; ++i) {
      const auto &pipe = kPipes[i];
      const uint64_t b = kMdp + pipe.base;
      const auto q = readQos(b);
      const auto &orig = bootQos[i];
      hw.note("cursor fault %s danger=%#x safe=%#x creq0=%#x creq1=%#x cdp=%#x qos=%#x fetchcfg=%#x",
              pipe.name, q.v[0], q.v[1], q.v[2], q.v[3], q.v[4], hw.rd(b + kQosCtrl), hw.rd(b + kFetchConfig));
      if (pipe.vig) {
        hw.note("UBWC fault %s err=%#x src0=%#x src2=%#x ystride=%#x/%#x static=%#x op=%#x fetch=%#x",
                pipe.name, lastUbwcPipeErrors[i], hw.rd(b + kSrc0Addr), hw.rd(b + kSrc2Addr),
                hw.rd(b + kYStride0), hw.rd(b + kYStride1), hw.rd(b + kUbwcStatic), hw.rd(b + kOpMode),
                hw.rd(b + kFetchConfig));
        continue;
      }
      hw.note("cursor fault %s boot danger=%#x safe=%#x creq0=%#x creq1=%#x cdp=%#x",
              pipe.name, orig.v[0], orig.v[1], orig.v[2], orig.v[3], orig.v[4]);
      hw.note("cursor fault %s src-size=%#x src-xy=%#x out-size=%#x out-xy=%#x addr=%#x stride=%#x fmt=%#x unpack=%#x op=%#x",
              pipe.name, hw.rd(b + kSrcSize), hw.rd(b + kSrcXy), hw.rd(b + kOutSize), hw.rd(b + kOutXy),
              hw.rd(b + kSrc0Addr), hw.rd(b + kYStride0), hw.rd(b + kSrcFormat), hw.rd(b + kUnpack), hw.rd(b + kOpMode));
      hw.note("cursor fault %s pixext c0=%#x/%#x/%#x c1c2=%#x/%#x/%#x c3=%#x/%#x/%#x", pipe.name,
              hw.rd(b+0x100), hw.rd(b+0x104), hw.rd(b+0x108), hw.rd(b+0x110), hw.rd(b+0x114), hw.rd(b+0x118),
              hw.rd(b+0x120), hw.rd(b+0x124), hw.rd(b+0x128));
    }
  }

  void notePanelWake()
  {
    wakeGraceFlips = cfg.wakeGraceFlips;
    consecutiveNonCursorUnderruns = 0;
    ++st.panelWakes;
    hw.note("panel wake: armed %u-flip transient underrun grace window", wakeGraceFlips);
  }

  void resetCleanEpochs()
  {
    for (auto &epoch : cleanEpochs) epoch = {};
    for (auto &epoch : cursorCleanEpochs) epoch = {};
    for (auto &epoch : overlayCleanEpochs) epoch = {};
  }

  void invalidateCleanEpochs(bool resetCursorWarmup = false)
  {
    resetCleanEpochs();
    programmedValid = false;  // timing/power discontinuities also invalidate register assumptions
    programmedCursorValid = false;
    programmedOverlayValid = false;
    if (currentCursor.active || programmedCursor.active || programmedCursorTarget.active)
      cursorForceRewrite = true;
    if (currentOverlay.active || programmedOverlay.active || programmedOverlayTarget.visible())
      overlayForceRewrite = true;
    unlatched = false;
    pendingFlushMask = 0;
    if (resetCursorWarmup) cursorWarmup.reset();
  }

  // Cleanly unstage cursor & overlay DMA pipes before light/cold panel sleep so VBIF AXI halt,
  // cold::capture(), and cold::powerOn() never observe live cursor/overlay IOVAs or stale DMA fetches.
  bool parkCursorForSleep()
  {
    if (state != State::ready) return true;
    if (unlatched) {
      const uint32_t mask = pendingFlushMask ? pendingFlushMask : path.flushMask;
      if (hw.rd(path.flushPa()) & mask) (void)waitLatch(0, mask);
    }
    settle();
    if (!path.cursorPlan.capable && !path.overlayPlan.capable) return true;
    const bool anyCursor = currentCursor.active || programmedCursor.active || programmedCursorTarget.active;
    const bool anyOverlay = currentOverlay.active || programmedOverlay.active || programmedOverlayTarget.visible();
    if (!anyCursor && !anyOverlay) {
      cursorSlots.shown = cursorSlots.pending = -1;
      overlaySlots.shown = overlaySlots.pending = -1;
      cursorState = cursor::nextState(cfg.cursorEnabled, path.cursorPlan.capable, false, false);
      return true;
    }
    const Latch l = flushTo(current, CursorTarget{}, /*forceRestore=*/false, /*cursorOnlyReuse=*/true,
                            /*cursorDirtyPixels=*/false, OverlayTargetReq{});
    if (l.ok) {
      cursorSlots.shown = cursorSlots.pending = -1;
      overlaySlots.shown = overlaySlots.pending = -1;
      cursorState = cursor::nextState(cfg.cursorEnabled, path.cursorPlan.capable, false, false);
      if (anyCursor) ++st.cursorHides;
      if (anyOverlay) ++st.overlayHides;
      hw.note("panel sleep: parked HW %s (latched in %u us)",
              (anyCursor && anyOverlay) ? "cursor+overlay" : anyOverlay ? "overlay" : "cursor", l.us);
      return true;
    }
    cursorForceRewrite = true;
    if (anyOverlay) overlayForceRewrite = true;
    hw.note("panel sleep: HW cursor/overlay park did not latch in %u ms (flush %08x); continuing sleep", cfg.latchMs, l.flush);
    return false;
  }

  // --------------------------------------------------------------------------------------------- the interrupt enables
  void writeEn(uint32_t v)
  {
    hw.withIntrLock([&] {
      intrEn = v;
      hw.wr(kMdp + kTopIntrEn, v);
      hw.barrier();
    });
  }
  void vsyncOn()
  {
    hw.vsyncArm();   // first: an interrupt right after the enable already counts
    hw.withIntrLock([&] {
      if (vblank.beginFlip(vblankKeepFrames)) {
        hw.wr(kMdp + kTopIntrClear, kVsyncIntf1);
        intrEn |= kVsyncIntf1;
        hw.wr(kMdp + kTopIntrEn, intrEn);
        hw.barrier();
      }
    });
  }
  void vsyncOff()
  {
    hw.withIntrLock([&] {
      if (vblank.endFlip()) {
        intrEn &= ~kVsyncIntf1;
        hw.wr(kMdp + kTopIntrEn, intrEn);
        hw.wr(kMdp + kTopIntrClear, kVsyncIntf1);
        hw.barrier();
      }
    });
  }
  // With nothing new to show, the panel's frames stretch via INTF_AVR_CONTROL. A long frame is never cut short
  // mid-porch (the touch controller scans during VFP and a watchdog reset occurs when the porch is cut short);
  // instead leaving=true defers clearing INTF_AVR_CONTROL until the next frame start (frameStarted() on VSync IRQ).
  void still(bool on)
  {
    if (on && stretches && !steady) stretch(true);
    else leaving = stretched;
  }
  // VSync interrupt handler hook, called under the interrupt lock. True when idle delay expired and VSync IRQ can turn off.
  bool frameStarted()
  {
    if (leaving) stretch(false);
    if (!vblank.onVsyncIrq()) return false;
    still(true);
    return true;
  }
  // Hold the panel at its base rate (waiting for any active 30 Hz stretch to finish at VSync) before sleep or mode changes.
  void hold()
  {
    if (!stretches && !__atomic_load_n(&stretched, __ATOMIC_ACQUIRE)) return;
    vsyncOn();
    hw.withIntrLock([&] { still(false); });
    for (uint32_t ms = 0; __atomic_load_n(&stretched, __ATOMIC_ACQUIRE) && ms < cfg.latchMs; ++ms) hw.sleepMs(1);
  }
  void stretch(bool on)
  {
    for (unsigned i = 1; i <= 2; ++i) hw.wr(kMdp + kIntfBase + kIntfStride * i + kIntfAvrControl, on ? 1u : 0u);
    hw.barrier();
    leaving = false;
    __atomic_store_n(&stretched, on, __ATOMIC_RELEASE);
  }
  // Underrun bits since the last call (the raw status, and what the handler cleared), cleared.
  uint32_t underruns()
  {
    lastTop = hw.rd(kMdp + kTopIntrStatus);
    lastIrq = hw.takeIrqBits();
    const uint32_t bits = (lastTop | lastIrq) & kUnderrunBits;
    if (bits) {
      if (cfg.cleanSkip) ++st.cleanUnderruns;
      hw.wr(kMdp + kTopIntrClear, bits);
      hw.barrier();
    }
    return bits;
  }
  uint32_t fsr() { return smmuOn ? hw.smmuRd(plan.cb + smmu::kFsr) : 0; }
  uint32_t ubwcErrors()
  {
    uint32_t err = 0;
    for (auto &v : lastUbwcPipeErrors) v = 0;
    for (unsigned i = 0; i < path.count; ++i) {
      const unsigned pipe = path.pipe[i].pipe;
      const uint64_t b = kMdp + kPipes[pipe].base;
      const uint32_t v = hw.rd(b + kUbwcError);
      lastUbwcPipeErrors[pipe] = v;
      if (v) {
        err |= v;
        hw.wr(b + kUbwcError, kUbwcErrorClear);
      }
    }
    return err;
  }
  uint32_t frames() { return hw.rd(kMdp + kIntfBase + kIntfStride + kIntfFrameCount); }
  uint32_t vsyncPeriodUs()
  {
    const uint32_t periodClks = hw.rd(kMdp + kIntfBase + kIntfStride + kIntfVsyncPeriod);
    if (!periodClks || periodClks == 0xffffffffu) return 0u;
    const uint64_t us = (uint64_t(periodClks) * 1000000ull + kBoardLinkPixelClockHz - 1ull) / kBoardLinkPixelClockHz;
    return (us >= 4000ull && us <= 50000ull) ? uint32_t(us) : 0u;
  }
  // Effective latch wait slice: raises to >= 30 Hz frame + margin while stretched (erhai 317c6d55).
  uint32_t latchSliceUs()
  {
    return vsyncSliceUs(vsyncPeriodUs(), __atomic_load_n(&stretched, __ATOMIC_ACQUIRE));
  }

  // ------------------------------------------------------------------------------------------------- program and latch
  // Vertical downscaling raises the per-pipe clock floor by src_h / dst_h (Linux dpu_plane.c _dpu_plane_calc_clk and
  // dpu_core_perf.c dpu_core_perf_adjusted_mode_clk, clk_inefficiency_factor = 105 in catalog/dpu_12_0_sm8750.h).
  // On Erhai (dst_w = 848 per pipe, vtotal = 2658, 120 Hz), 150% (src_h = 3200 -> dst_h = 2400) needs 360.64 MHz raw /
  // 378.67 MHz adjusted. Boot leaves DISP_CC_MDSS_MDP_CLK fixed at SM8750's top OPP of 575 MHz (disp_cc_pll0 = 1725 MHz
  // div 3, MMCX NOM_L1), leaving 34.1% headroom with no runtime clock vote change required.
  uint32_t program(const Target &t, const CursorTarget &ct = CursorTarget{}, bool forceRestore = false,
                   bool cursorOnlyReuse = false, bool cursorDirtyPixels = false,
                   const OverlayTargetReq &ot = OverlayTargetReq{})
  {
    const bool scaleChanged = !programmedValid || !sameScale(programmed, t);
    const bool restoreLinear = !t.ubwc && (forceRestore || !programmedValid || programmed.ubwc);
    const uint32_t blendOp = cfg.cursorStraightAlpha ? cursor::kBlendOpStraightAlpha : cursor::kBlendOpPremulAlpha;
    const bool overlayActive = currentOverlay.active || programmedOverlay.active || programmedOverlayTarget.visible();
    const compose::OverlayTarget plannedOverlay =
        (forceRestore || !path.overlayPlan.capable) ? compose::OverlayTarget{} : compose::planOverlay(path.overlayPlan, ot);
    const bool rewriteOverlayCtl = overlayForceRewrite && (plannedOverlay.visible() || overlayActive);
    const bool overlayNeedsProgram = path.overlayPlan.capable && (forceRestore || rewriteOverlayCtl ||
        (!programmedOverlayValid ? (plannedOverlay.visible() || overlayActive)
                                 : !(programmedOverlay == ot) || !(programmedOverlayTarget == plannedOverlay)));
    const uint8_t desiredCursorStage =
        (path.cursorPlan.capable && !forceRestore && ct.active)
            ? uint8_t(plannedOverlay.visible() ? path.overlayPlan.cursorTopCtlStage : path.cursorPlan.ctlStage)
            : 0u;
    const bool cursorStageChanged = path.cursorPlan.capable && !forceRestore && ct.active &&
                                    programmedCursorTarget.active && programmedCursorStage != desiredCursorStage;
    const bool cursorActive = currentCursor.active || programmedCursor.active || programmedCursorTarget.active;
    const bool rewriteCursorCtl = ((cfg.cursorRewriteCtl || cursorForceRewrite) && (ct.active || cursorActive)) ||
                                  cursorStageChanged;
    const bool blendChanged = ct.active && programmedCursorValid && programmedCursorTarget.active &&
                              programmedCursorTarget.blendOp != blendOp;
    const bool cursorNeedsProgram = path.cursorPlan.capable && (forceRestore || rewriteCursorCtl || blendChanged ||
        (cursorDirtyPixels && ct.active) ||
        (!programmedCursorValid ? (ct.active || cursorActive) : !(programmedCursor == ct)));
    // On a cursor-only reuse of an already-latched, unchanged primary+overlay target, leave primary SSPP
    // registers (and kUbwcError) untouched and emit only the cursor DMA/LM/CTL flush bits.
    const bool baseUnchanged = !forceRestore && !scaleChanged &&
        programmedValid && sameTarget(programmed, t) && sameTarget(current, t);
    const bool skipPrimary = cursorOnlyReuse && baseUnchanged && (cursorNeedsProgram || overlayNeedsProgram);
    if (!skipPrimary) {
      for (unsigned i = 0; i < path.count; ++i) {
        const PipeState &ps = path.pipe[i];
        const uint64_t b = kMdp + kPipes[ps.pipe].base;
        const uint32_t clear = t.surface && path.alpha ? kFormatAlphaEnable : 0;
        if (t.ubwc) {
          const bool scaled = scaleReady && isScaled(t);
          if (scaleReady && (scaleChanged || forceRestore)) {
            if (scaled)
              scale::program(hw, b, scaling[i], t.sourceWidth, t.sourceHeight, kPanelWidth, kPanelHeight, t.sourceX, t.sourceY);
            else
              scale::restore(hw, b, scaling[i]);
          }
          const uint32_t fetchCfg = (ps.fetchConfig ? (ps.fetchConfig & ~(7u << 18)) : kFetchConfigReset) | (kMdssUbwcHbbCode << 18);
          hw.wr(b + kFetchConfig, fetchCfg);
          hw.wr(b + kSrc0Addr, t.base);
          hw.wr(b + kSrc2Addr, t.metaBase);
          if (!scaled)
            hw.wr(b + kSrcXy, ((t.sourceY + ps.originY) << 16) | (t.sourceX + ps.originX));
          hw.wr(b + kYStride0, (ps.ystride0 & 0xffff0000u) | (t.stride & 0xffffu));
          hw.wr(b + kYStride1, (ps.ystride1 & 0xffff0000u) | (t.metaStride & 0xffffu));
          hw.wr(b + kUbwcStatic, kUbwcStaticRgb4);
          hw.wr(b + kSrcFormat, (ps.format[0] & ~(clear | (3u << 30))) | (2u << 30));
          hw.wr(b + kUnpack, kUbwcUnpackRgba);
          // Keep QSEED pixel-extension (bit 31) with MDSS_MDP_OP_BWC_EN when scaled; verify live on SM8635 (待对照 muyu 实时 FDT/厂商模块核实).
          hw.wr(b + kOpMode, ps.opMode | (scaled ? (1u << 31) : 0u) | kOpModeBwcEn);
          hw.wr(b + kUbwcError, kUbwcErrorClear);
        } else {
          if (restoreLinear) {
            hw.wr(b + kFetchConfig, ps.fetchConfig);
            if (!(scaleReady && isScaled(t))) {
              hw.wr(b + kSrcXy, ps.srcXy);
              hw.wr(b + kOpMode, ps.opMode);
            }
            hw.wr(b + kSrc2Addr, ps.src2Addr);
            hw.wr(b + kYStride1, ps.ystride1);
            hw.wr(b + kUbwcStatic, ps.ubwcStatic);
            hw.wr(b + kUnpack, ps.unpack);
          }
          if (scaleReady && (scaleChanged || forceRestore)) {
            if (isScaled(t))
              scale::program(hw, b, scaling[i], t.sourceWidth, t.sourceHeight, kPanelWidth, kPanelHeight, t.sourceX, t.sourceY);
            else
              scale::restore(hw, b, scaling[i]);
          }
          hw.wr(b + kSrc0Addr, (scaleReady && isScaled(t)) ? t.base : rectAddress(ps.offset[0], t));
          if (ps.multirect) hw.wr(b + kSrc1Addr, rectAddress(ps.offset[1], t));
          hw.wr(b + kYStride0, ps.multirect ? t.stride << 16 | t.stride : (ps.ystride0 & 0xffff0000u) | t.stride);
          hw.wr(b + kSrcFormat, ps.format[0] & ~clear);
          if (ps.multirect) hw.wr(b + kSrcFormatRec1, ps.format[1] & ~clear);
        }
      }
    }
    uint32_t flushMask = skipPrimary ? 0u : path.flushMask;
    const uint64_t ctlBase = kMdp + kCtlBase + kCtlStride * unsigned(path.ctl);
    if (overlayNeedsProgram) {
      compose::programOverlay(hw, ctlBase, path.overlayPlan, ctlLayer, ctlLayerExt, ctlLayerExt2, ctlLayerExt4,
                              ctlFetchActive, programmedOverlayTarget, programmedOverlayValid, plannedOverlay,
                              rewriteOverlayCtl, forceRestore, flushMask);
      programmedOverlay = forceRestore ? OverlayTargetReq{} : ot;
      programmedOverlayValid = true;
    }
    if (cursorNeedsProgram) {
      cursor::Plan activeCursorPlan = path.cursorPlan;
      if (!forceRestore && path.overlayPlan.capable) {
        const bool useTopStage = ct.active ? plannedOverlay.visible()
                                           : (programmedCursorStage == path.overlayPlan.cursorTopCtlStage);
        if (useTopStage) {
          activeCursorPlan.ctlStage = path.overlayPlan.cursorTopCtlStage;
          activeCursorPlan.mixer[0] = path.overlayPlan.cursorTopMixer[0];
          activeCursorPlan.mixer[1] = path.overlayPlan.cursorTopMixer[1];
        } else if (programmedCursorStage == path.overlayPlan.cursorTopCtlStage) {
          // Cursor moved down from top stage (7) to normal stage (6) as overlay turned off: restore stage 7 LM blend regs.
          const uint32_t topStOff = lmStage(path.overlayPlan.cursorTopCtlStage - 2u);
          for (unsigned idx = 0; idx < 2u; ++idx) {
            const auto &tm = path.overlayPlan.cursorTopMixer[idx];
            const uint64_t lmBase = kMdp + kLmBase + kLmStride * tm.lm;
            hw.wr(lmBase + topStOff + kLmConstAlpha, tm.savedAlpha);
            hw.wr(lmBase + topStOff + kLmBlendOp, tm.savedOp);
            flushMask |= 1u << kLmFlushBit[tm.lm];
          }
          flushMask |= kCtlFlushSelfBit;
        }
      }
      // If cursor is hiding from stage 6 while overlay now owns stage 6 (2-layer cursor-on -> overlay-on + cursor-off),
      // skip restoring LM_BLEND4 to savedOp (0x400) so programOverlay()'s blendOp (e.g. 0x600 premul) is preserved!
      const bool skipCursorLmRestore = !forceRestore && !ct.active && path.overlayPlan.capable &&
                                       plannedOverlay.visible() &&
                                       activeCursorPlan.ctlStage == path.overlayPlan.overlayCtlStage;
      const cursor::Target planned = forceRestore ? cursor::Target{} : cursor::plan(activeCursorPlan, ct, cursorDirtyPixels, blendOp);
      cursor::program(hw, ctlBase, activeCursorPlan, ctlLayer, ctlLayerExt, ctlLayerExt2, ctlLayerExt4,
                      ctlFetchActive, programmedCursorTarget, programmedCursorValid, planned, rewriteCursorCtl,
                      cfg.cursorCopyQos, forceRestore, flushMask, blendOp, skipCursorLmRestore);
      programmedCursor = forceRestore ? CursorTarget{} : ct;
      programmedCursorValid = true;
      programmedCursorStage = (forceRestore || !planned.visible()) ? 0u : uint8_t(activeCursorPlan.ctlStage);
    }
    if (!flushMask) flushMask = path.flushMask;
    // Follow staged values, not current: rollback must restore a failed flush too.
    programmed = t;
    programmedValid = true;
    lastFlushMask = flushMask;
    hw.barrier();
    hw.wr(path.flushPa(), flushMask);
    hw.barrier();
    return flushMask;
  }
  Latch waitLatch(uint64_t beforeSeq = 0, uint32_t expectedMask = 0)
  {
    const uint32_t waitMask = expectedMask ? expectedMask : path.flushMask;
    Latch l;
    bool sawRawVsyncPending = false;
    const uint64_t t0 = hw.nowUs(), limit = uint64_t(cfg.latchMs) * 1000;
    for (;;) {
      l.flush = hw.rd(path.flushPa());
      const uint64_t dt = hw.nowUs() - t0;
      l.us = uint32_t(dt);
      if (!(l.flush & waitMask)) {
        l.ok = true;
        l.flushVerify = cfg.cursorDiagnostics ? hw.rd(path.flushPa()) : l.flush;
        const uint64_t seqNow = hw.lastVsyncSeq();
        const uint64_t tsNow = hw.lastVsyncAbs();
        if (cfg.cursorDiagnostics && latchDiagnosticLines < 16 &&
            ((!tsNow) || (seqNow == beforeSeq) || (l.flushVerify & waitMask))) {
          ++latchDiagnosticLines;
          hw.note("latch diag %u flush-zero mask=%#x flush=%#x verify=%#x vsync-seq=%llu->%llu irqs=%u ts=%llu",
                  latchDiagnosticLines, waitMask, l.flush, l.flushVerify, (unsigned long long)beforeSeq,
                  (unsigned long long)seqNow, l.irqs, (unsigned long long)tsNow);
        }
        if (tsNow && (l.irqs > 0 || seqNow != beforeSeq)) {
          l.latchTimeAbs = tsNow;
          l.latchSeq = seqNow;
        }
        return l;
      }
      if (dt >= limit) return l;
      const bool live = hw.irqLive();
      const uint64_t irqBefore = hw.irqCount();
      const uint64_t before = hw.nowUs();
      const uint32_t sliceUs = latchSliceUs();
      ++l.slices;
      const bool woke = hw.waitVsync(uint32_t(limit - dt < sliceUs ? limit - dt : sliceUs));
      if (woke) {
        ++l.irqs;
        hw.irqDelivered();
      } else if (live && hw.nowUs() - before >= sliceUs) {
        if (hw.irqCount() != irqBefore) {
          // VSync IRQ arrived right at the slice timeout boundary: count delivery, not a miss.
          ++l.irqs;
          hw.irqDelivered();
        } else {
          const uint32_t rawStatus = hw.rd(kMdp + kTopIntrStatus);
          if (rawStatus & kVsyncIntf1) {
            // Raw VSync latched without waking waitVsync: clear the latched bit and re-check
            // CTL_FLUSH before deciding whether SPI 83 actually missed delivery.
            hw.wr(kMdp + kTopIntrClear, kVsyncIntf1);
            hw.barrier();
            if (hw.rd(path.flushPa()) & waitMask) {
              // Stale VSync / mask race before this flip latched: re-arm once without false irqMiss().
              if (!sawRawVsyncPending) {
                sawRawVsyncPending = true;
                hw.vsyncArm();
              } else {
                hw.irqMiss();
                if (__atomic_load_n(&stretched, __ATOMIC_ACQUIRE) && !hw.irqLive())
                  hw.withIntrLock([&] { stretches = false; stretch(false); });
              }
            } else {
              // Flip latched on VSync while SPI 83 failed to wake waitVsync.
              hw.irqMiss();
              if (__atomic_load_n(&stretched, __ATOMIC_ACQUIRE) && !hw.irqLive())
                hw.withIntrLock([&] { stretches = false; stretch(false); });
            }
          } else {
            hw.irqMiss();
            if (__atomic_load_n(&stretched, __ATOMIC_ACQUIRE) && !hw.irqLive())
              hw.withIntrLock([&] { stretches = false; stretch(false); });
          }
        }
      }
    }
  }
  // One flush to t + ct + ot with the vsync interrupt on for it. current follows only a latch.
  // PR #30 (94af491449): arm VBlank BEFORE sampling beforeSeq so waking from an idle VBlank disarm
  // window never reads a stale/unarmed counter before programming CTL_FLUSH.
  Latch flushTo(const Target &t, const CursorTarget &ct = CursorTarget{}, bool forceRestore = false,
                bool cursorOnlyReuse = false, bool cursorDirtyPixels = false,
                const OverlayTargetReq &ot = OverlayTargetReq{})
  {
    vsyncOn();
    const uint64_t beforeSeq = hw.lastVsyncSeq();
    const uint32_t mask = program(t, ct, forceRestore, cursorOnlyReuse, cursorDirtyPixels, ot);
    hw.withIntrLock([&] { still(false); });
    const Latch l = waitLatch(beforeSeq, mask);
    vsyncOff();
    if (!l.ok && cfg.cursorDiagnostics && !faultLogged) faultSnapshot("timeout", fsr(), underruns());
    if (l.ok) {
      current = t;
      currentCursor = forceRestore ? CursorTarget{} : ct;
      currentOverlay = forceRestore ? OverlayTargetReq{} : ot;
      cursorForceRewrite = false;
      overlayForceRewrite = false;
      unlatched = false;
      pendingFlushMask = 0;
    } else {
      unlatched = true;
      pendingFlushMask |= mask;
    }
    return l;
  }
  // A flush that timed out may have latched since: read back CTL_FLUSH before picking a window.
  void settle()
  {
    const uint32_t mask = pendingFlushMask ? pendingFlushMask : path.flushMask;
    if (!unlatched || (hw.rd(path.flushPa()) & mask)) return;
    unlatched = false;
    pendingFlushMask = 0;
    if (programmedValid) current = programmed;
    if (slots.pending >= 0) {
      slots.shown = programmed.surface ? slots.pending : -1;
      slots.pending = -1;
    } else if (programmedValid && !programmed.surface) {
      slots.shown = -1;
    }
    if (programmedCursorValid) {
      currentCursor = programmedCursor;
      cursorForceRewrite = false;
    }
    if (cursorSlots.pending >= 0) {
      cursorSlots.shown = programmedCursor.active ? cursorSlots.pending : -1;
      cursorSlots.pending = -1;
    } else if (programmedCursorValid && !programmedCursor.active) {
      cursorSlots.shown = -1;
    }
    if (programmedOverlayValid) {
      currentOverlay = programmedOverlay;
      overlayForceRewrite = false;
    }
    if (overlaySlots.pending >= 0) {
      overlaySlots.shown = programmedOverlay.active ? overlaySlots.pending : -1;
      overlaySlots.pending = -1;
    } else if (programmedOverlayValid && !programmedOverlay.active) {
      overlaySlots.shown = -1;
    }
    cursorState = cursor::nextState(cfg.cursorEnabled, path.cursorPlan.capable, currentCursor.active, false);
    ++st.lateLatches;
  }
  void noteLatchTimeout(const Latch &l, const char *what)
  {
    if (++st.latchTimeouts <= 8 || st.latchTimeouts % 1000 == 0)
      hw.note("%s did not latch in %u ms (ctl%d flush %08x, %u vsync interrupts): that frame refused, left programmed (%llu so far)",
              what, cfg.latchMs, path.ctl, l.flush, l.irqs, (unsigned long long)st.latchTimeouts);
  }

  // ------------------------------------------------------------------------------------------------------------ setup
  // The path from the survey, the DPU's interrupt enables off (this driver's from now on), their status cleared, then 20 ms:
  // whether the vsync status latches with its enable off (the latch wait and the underrun check rely on it), the underrun
  // baseline, the frame counter. True when the path can be flipped.
  bool setup(const Survey &s)
  {
    programmedValid = false;
    programmedCursorValid = false;
    programmedOverlayValid = false;
    cursorForceRewrite = false;
    overlayForceRewrite = false;
    unlatched = false;
    pendingFlushMask = 0;
    currentCursor = CursorTarget{};
    programmedCursor = CursorTarget{};
    programmedCursorTarget = cursor::Target{};
    programmedCursorStage = 0;
    currentOverlay = OverlayTargetReq{};
    programmedOverlay = OverlayTargetReq{};
    programmedOverlayTarget = compose::OverlayTarget{};
    splitFrames = 0;
    faultLogged = false;
    path = flipPath(s, cfg.flush, cfg.compose.multiLayerEnabled);
    if (!path.ok) {
      hw.note("B1b: not flippable: %s", path.why);
      return false;
    }
    for (unsigned idx = 0; idx < 2; ++idx) {
      ctlLayer[idx] = path.cursorPlan.savedLayer[idx];
      ctlLayerExt[idx] = path.cursorPlan.savedLayerExt[idx];
      ctlLayerExt2[idx] = path.cursorPlan.savedLayerExt2[idx];
      ctlLayerExt4[idx] = path.cursorPlan.savedLayerExt4[idx];
    }
    ctlFetchActive = path.cursorPlan.savedFetchActive;
    if (path.cursorPlan.capable) {
      cursor::capturePipe(hw, kMdp + kPipes[path.cursorPlan.pipe].base, path.cursorPlan.savedPipe);
    }
    if (path.overlayPlan.capable) {
      for (unsigned i = 0; i < path.overlayPlan.pipeCount; ++i)
        cursor::capturePipe(hw, kMdp + kPipes[path.overlayPlan.pipe[i]].base, path.overlayPlan.savedPipe[i]);
    }
    cursorFaults.policy = cfg.cursorFaultPolicy;
    cursorFaults.resetAll();
    consecutiveNonCursorUnderruns = 0;
    wakeGraceFlips = 0;
    cursorWarmup.required = cfg.cursorWarmupUbwcFlips;
    cursorWarmup.resetAll();
    cursorState = cursor::nextState(cfg.cursorEnabled, path.cursorPlan.capable, false, false);
    // Support both SM8635 2xViG (VIG0+VIG1) and SM8750 4xViG full-panel QSEED scaling paths.
    scaleReady = (path.count == 2 || path.count == 4);
    uint32_t qseedFailVer = 0;
    for (unsigned i = 0; i < path.count && scaleReady; ++i) {
      const PipeState &ps = path.pipe[i];
      const uint64_t pb = kMdp + kPipes[ps.pipe].base;
      const bool vigOk = kPipes[ps.pipe].vig && !ps.multirect;
      if (!vigOk) {
        scaleReady = false;
        break;
      }
      if (!scale::capture(hw, pb, scaling[i], kPanelWidth, kPanelHeight, ps.offset[0] != 0, ps.originX, ps.originY)) {
        qseedFailVer = hw.rd(pb + 0xa00);
        scaleReady = false;
      }
    }
    if (scaleReady) {
      programmed = Target{};
      programmedValid = true;
    }
    if (cfg.cursorDiagnostics || cfg.cursorCopyQos || path.cursorPlan.capable)
      for (unsigned i = 0; i < 4; ++i) bootQos[i] = readQos(kMdp + kPipes[i].base);
    hw.note("QSEED full-panel scaling (%ux pipes): %s%s (qseed-ver=%#x); hw-cursor %s (%s on LM%u+LM%u, ctl stage %u); overlay-mpo %s (%s%s%s stages %u/%u, dp-reserved=DMA3+DMA4); ubwc4 %s",
            path.count,
            scaleReady ? "ready" : "unsupported boot geometry",
            (!scaleReady && qseedFailVer) ? " [version mismatch]" : "",
            qseedFailVer,
            (cfg.cursorEnabled && path.cursorPlan.capable) ? "ready" : !cfg.cursorEnabled ? "off" : "no spare pipe",
            path.cursorPlan.capable ? kPipes[path.cursorPlan.pipe].name : "-",
            path.cursorPlan.capable ? path.cursorPlan.mixer[0].lm : 0u,
            path.cursorPlan.capable ? path.cursorPlan.mixer[1].lm : 0u,
            path.cursorPlan.capable ? path.cursorPlan.ctlStage : 0u,
            (cfg.compose.multiLayerEnabled && path.overlayPlan.capable) ? "ready"
                : !cfg.compose.multiLayerEnabled ? "off" : "no spare pipe",
            path.overlayPlan.capable ? kPipes[path.overlayPlan.pipe[0]].name : "-",
            (path.overlayPlan.capable && path.overlayPlan.pipeCount >= 2u) ? "+" : "",
            (path.overlayPlan.capable && path.overlayPlan.pipeCount >= 2u) ? kPipes[path.overlayPlan.pipe[1]].name : "",
            path.overlayPlan.capable ? path.overlayPlan.overlayCtlStage : 0u,
            path.overlayPlan.capable ? path.overlayPlan.cursorTopCtlStage : 0u,
            cfg.ubwcEnabled ? "ready" : "off");
    if (cfg.ubwcEnabled) {
      const uint32_t prevStatic = hw.rd(kMdss + kMdssUbwcStatic);
      const uint32_t prevCtrl2 = hw.rd(kMdss + kMdssUbwcCtrl2);
      const uint32_t prevPred = hw.rd(kMdss + kMdssUbwcPredMode);
      bootMdssUbwcStatic = prevStatic;
      bootMdssUbwcCtrl2 = prevCtrl2;
      bootMdssUbwcPredMode = prevPred;
      bootUbwcCaptured = true;
      hw.wr(kMdss + kMdssUbwcStatic, kMdssUbwcStaticVal);
      hw.wr(kMdss + kMdssUbwcCtrl2, kMdssUbwcCtrl2Val);
      hw.wr(kMdss + kMdssUbwcPredMode, kMdssUbwcPredModeVal);
      hw.barrier();
      const uint32_t nowStatic = hw.rd(kMdss + kMdssUbwcStatic);
      const uint32_t nowCtrl2 = hw.rd(kMdss + kMdssUbwcCtrl2);
      const uint32_t nowPred = hw.rd(kMdss + kMdssUbwcPredMode);
      hw.note("B1b: ubwc4 mdss decoder: static %08x->%08x ctrl2 %08x->%08x pred %08x->%08x",
              prevStatic, nowStatic, prevCtrl2, nowCtrl2, prevPred, nowPred);
    }
    foundIntrEn = hw.rd(kMdp + kTopIntrEn);
    writeEn(0);
    hw.wr(kMdp + kTopIntrClear, 0xffffffffu);
    hw.barrier();
    mdssBefore = hw.rd(kMdss + kMdssIntrStatus);
    const uint32_t f0 = frames();
    hw.sleepMs(35);   // >= 2 frames even at 60 Hz (16.67 ms/frame) so raw VSync latch & frame counter move
    const uint32_t status = hw.rd(kMdp + kTopIntrStatus), f1 = frames();
    rawLatch = (status & kVsyncIntf1) != 0;
    hw.wr(kMdp + kTopIntrClear, status);
    baseEn = rawLatch ? 0 : kUnderrunBits;
    if (baseEn) writeEn(baseEn);
    char list[64];
    size_t n = 0;
    list[0] = 0;
    for (unsigned i = 0; i < path.count && n < sizeof list; ++i)
      n += size_t(snprintf(list + n, sizeof list - n, "%s%s%s", i ? "+" : "", kPipes[path.pipe[i].pipe].name,
                           path.pipe[i].multirect ? " (2 rects)" : ""));
    hw.note("B1b: path %s, ctl%d flush %08x%s, alpha %s; dpu intr en was %08x (now %08x), status in 35 ms %08x (vsync %s with its "
            "enable off, underrun %s), mdss status %08x%s; intf1 frames %u -> %u%s",
            list, path.ctl, path.flushMask, cfg.flush ? " (piano-dpu-flush)" : "", path.alpha ? "on: cleared while a surface is shown" : "off",
            foundIntrEn, intrEn, status, rawLatch ? "latches" : "does NOT latch (underruns enabled to latch)",
            (status & kUnderrunBits) ? "SET" : "clear", mdssBefore, mdssBefore ? " (another block holds the line: no interrupt)" : "",
            f0, f1, path.counter ? "" : " (counter off)");
    if (cfg.underrun && (status & kUnderrunBits)) {
      hw.note("B1b: an underrun before any flip: the check would mean nothing (piano-dpu-underrun=0 ignores underruns); stopped");
      return false;
    }
    return true;
  }
  bool interruptWanted() const { return cfg.irq && !mdssBefore; }

  // ------------------------------------------------------------------------------------------------- the ladder steps
  // Step 1: the boot framebuffer's own addresses written again and flushed: latched, the frame counter moving, no underrun.
  bool reflush(unsigned n, unsigned of)
  {
    const uint32_t f0 = frames();
    const Latch l = flushTo(Target{});
    const uint32_t f1 = frames(), u = underruns();
    const bool pass = l.ok && (!path.counter || f1 != f0) && !(cfg.underrun && u);
    hw.note("flip 1: reflush %u/%u: ctl%d flush %08x %s in %u us (%u vsync interrupts, %u waits), frames %u -> %u, underrun %s: %s", n,
            of, path.ctl, path.flushMask, l.ok ? "latched" : "did NOT latch", l.us, l.irqs, l.slices, f0, f1, u ? "SET" : "none",
            pass ? "pass" : "FAIL");
    if (!pass) fail(!l.ok ? "the reflush did not latch" : u ? "an underrun at the reflush" : "the frame counter stopped");
    return pass;
  }
  // Step 2: the boot framebuffer 64 rows lower for holdMs (a visible jolt, no SMMU), then back.
  bool shift()
  {
    const Target down{uint32_t(kSplash) + kShiftRows * kSplashStride, kSplashStride, false};
    const Latch a = flushTo(down);
    hw.note("flip 2: the boot framebuffer + %u rows (address %08x): %s in %u us; held %u ms", kShiftRows, rectAddress(path.pipe[0].offset[0], down),
            a.ok ? "latched" : "did NOT latch", a.us, cfg.holdMs);
    if (!a.ok) {
      revert("the shifted flip did not latch");
      return false;
    }
    hw.sleepMs(cfg.holdMs);
    const uint32_t u = underruns();
    const Latch b = flushTo(Target{});
    hw.note("flip 2: back to the boot framebuffer: %s in %u us; underrun %s: %s", b.ok ? "latched" : "did NOT latch", b.us, u ? "SET" : "none",
            b.ok && !(cfg.underrun && u) ? "pass" : "FAIL");
    if (!b.ok) {
      revert("the flip back did not latch");
      return false;
    }
    if (cfg.underrun && u) {
      fail("an underrun while shifted");
      return false;
    }
    return true;
  }

  // Step 3 (and 4): the bank in place. smmuLevel: piano-dpu-smmu; identityVerified: the boot loader's tables (when translation is on)
  // map the boot framebuffer to itself.
  bool smmuStart(const SmmuSurvey &m, bool identityVerified)
  {
    SmmuIo io{hw};
    const uint32_t idr0 = io.rd(smmu::kIdr0), idr2 = io.rd(smmu::kIdr2);
    plan = smmu::planBank(m, idr0, idr2, identityVerified);
    if (!plan.ok) {
      hw.note("smmu: not taken: %s (route %s)", plan.why, routeName(plan.route));
      return false;
    }
    const bool allocOverlay = cfg.compose.multiLayerEnabled && path.overlayPlan.capable;
    const unsigned needPages = smmu::tablePagesFor(allocOverlay);
    const uint64_t needBytes = smmu::tableBytesFor(allocOverlay);
    tables.stage = plan.stage;
    tables.overlayEnabled = allocOverlay;
    tables.tablePages = needPages;
    const bool gotTables = [&] {
      if constexpr (requires { hw.allocTables(&tables.cpu, &tables.pa, needBytes); })
        return hw.allocTables(&tables.cpu, &tables.pa, needBytes);
      else
        return hw.allocTables(&tables.cpu, &tables.pa);
    }();
    if (!gotTables || !hw.allocGuard(&guardPa)) {
      hw.note("smmu: no memory for the tables (%u pages, physically contiguous) or the guard page", needPages);
      return false;
    }
    smmu::buildTables(tables, [&](const void *p, size_t n) { hw.clean(p, n); });
    const Walk splash = smmu::lookup(tables, uint32_t(kSplash)), end = smmu::lookup(tables, uint32_t(kSplash + kSplashBytes - 4));
    const Walk window = smmu::lookup(tables, smmu::kWindowBase), low = smmu::lookup(tables, 0x1000);
    if (!splash.ok || splash.pa != kSplash || !end.ok || end.pa != kSplash + kSplashBytes - 4 || window.ok || low.ok) {
      hw.note("smmu: our own table does not translate as built: not taken");
      return false;
    }
    found = smmu::readBank(io, plan.cb);
    if ((found.sctlr & smmu::kSctlrM) != (route(m) == Route::bankOn ? smmu::kSctlrM : 0u)) {
      hw.note("smmu: bank %u's SCTLR changed since the survey (now %08x): not taken", plan.bank, found.sctlr);
      return false;
    }
    hw.note("smmu: bank %u (group %u, %s, cbar %08x cba2r %08x) as found: sctlr %08x tcr %08x tcr2 %08x ttbr0 %08x%08x mair0 %08x; idr0 %08x "
            "idr2 %08x (output %u bits); our table at %#llx (%u pages): identity 0x80000000-0xffffffff, windows %#x + %u x %u MiB, "
            "cursor %#x + %u x %u MiB%s",
            plan.bank, plan.group, plan.stage == smmu::Stage::s1 ? "stage 1" : "stage 2", plan.cbar, plan.cba2r, found.sctlr, found.tcr,
            found.tcr2, found.ttbr0hi, found.ttbr0lo, found.mair0, idr0, idr2, smmu::kPaBits[plan.pasize], (unsigned long long)tables.pa,
            needPages, smmu::kWindowBase, smmu::kSlots, smmu::kSlotBytes >> 20,
            smmu::kCursorWindowBase, smmu::kCursorSlots, smmu::kCursorSlotBytes >> 20,
            allocOverlay ? ", overlay 0x24000000 + 4 x 32 MiB" : "");
    const smmu::EnableResult r = smmu::enableBank(plan, found, tables.pa, 50000, io);
    const smmu::BankRegs now = smmu::readBank(io, plan.cb);
    if (!r.ok) {
      hw.note("smmu: translation NOT on: %s; fsr %08x far %08x%08x fsynr0 %08x after %u us; bank %s (sctlr %08x ttbr0 %08x%08x)", r.why, r.fsr,
              r.farHi, r.farLo, r.fsynr0, r.watchedUs, r.restored ? "back as found" : "NOT as found", now.sctlr, now.ttbr0hi, now.ttbr0lo);
      return false;
    }
    smmuOn = true;
    hw.note("smmu: translation on in place: sctlr %08x tcr %08x tcr2 %08x ttbr0 %08x%08x mair0 %08x; fsr 0 for %u us of the display's "
            "own fetches", now.sctlr, now.tcr, now.tcr2, now.ttbr0hi, now.ttbr0lo, now.mair0, r.watchedUs);
    return true;
  }
  bool smmuStop(const char *why)
  {
    if (!smmuOn) return true;
    SmmuIo io{hw};
    const bool ok = smmu::restoreBank(plan, found, io);
    const smmu::BankRegs now = smmu::readBank(io, plan.cb);
    hw.note("smmu: translation back as found (%s): %s (sctlr %08x ttbr0 %08x%08x tcr %08x)", why, ok ? "done" : "readback DIFFERS",
            now.sctlr, now.ttbr0hi, now.ttbr0lo, now.tcr);
    if (ok) smmuOn = false;
    return ok;
  }

  enum class SlotPool : uint8_t { base = 0, cursor = 1, overlay = 2 };
  // Map pages into a base, cursor, or overlay slot (TLB synced), checked through our own tables.
  bool mapSlotPages(SlotPool pool, unsigned s, unsigned count, const char **why)
  {
    auto cleanCb = [&](const void *p, size_t n) { hw.clean(p, n); };
    const bool ok = pool == SlotPool::cursor  ? smmu::mapCursorSlot(tables, s, pages, count, guardPa, cleanCb, why)
                  : pool == SlotPool::overlay ? smmu::mapOverlaySlot(tables, s, pages, count, guardPa, cleanCb, why)
                                              : smmu::mapSlot(tables, s, pages, count, guardPa, cleanCb, why);
    if (!ok) return false;
    SmmuIo io{hw};
    const uint32_t iovaBase = pool == SlotPool::cursor  ? smmu::cursorSlotIova(s)
                            : pool == SlotPool::overlay ? smmu::overlaySlotIova(s)
                                                        : smmu::slotIova(s);
    const Walk first = smmu::lookup(tables, iovaBase), last = smmu::lookup(tables, iovaBase + (count - 1) * 4096u + 4092u);
    const Walk guard = smmu::lookup(tables, iovaBase + count * 4096u);
    const bool synced = smmu::tlbSync(io, plan.cb);
    if (!first.ok || first.pa != pages[0] || !last.ok || last.pa != pages[count - 1] + 4092 || !guard.ok || guard.pa != guardPa || !synced) {
      *why = synced ? "the window does not translate as written" : "TLB sync timeout";
      if (pool == SlotPool::cursor) smmu::unmapCursorSlot(tables, s, cleanCb);
      else if (pool == SlotPool::overlay) smmu::unmapOverlaySlot(tables, s, cleanCb);
      else smmu::unmapSlot(tables, s, cleanCb);
      smmu::tlbSync(io, plan.cb);
      return false;
    }
    return true;
  }
  bool mapPages(unsigned s, unsigned count, const char **why) { return mapSlotPages(SlotPool::base, s, count, why); }
  void unmapSlotPages(SlotPool pool, unsigned s)
  {
    SmmuIo io{hw};
    auto cleanCb = [&](const void *p, size_t n) { hw.clean(p, n); };
    if (pool == SlotPool::cursor) smmu::unmapCursorSlot(tables, s, cleanCb);
    else if (pool == SlotPool::overlay) smmu::unmapOverlaySlot(tables, s, cleanCb);
    else smmu::unmapSlot(tables, s, cleanCb);
    smmu::tlbSync(io, plan.cb);
  }
  void unmap(unsigned s) { unmapSlotPages(SlotPool::base, s); }

  // Step 3: the test pattern at IOVA 0x10000000 for holdMs and back, then the minute's fault check, then the bank as found.
  bool pattern()
  {
    unsigned count = 0;
    void *cookie = nullptr;
    if (!hw.testBuffer(pages, smmu::kSlotPages - smmu::kGuardPages, &count, &cookie)) {
      hw.note("flip 3: no test buffer");
      return false;
    }
    const char *why = nullptr;
    if (!mapPages(0, count, &why)) {
      hw.note("flip 3: the test buffer not mapped: %s", why);
      hw.surfaceRelease(cookie);
      return false;
    }
    slots.take(0, cookie, nullptr, cookie, count);
    slots.pending = 0;
    const Latch a = flushTo(Target{smmu::slotIova(0), kSplashStride, true});
    const uint32_t f = fsr(), u = underruns();
    hw.note("flip 3: the test pattern (8 colour bars, a white border, a checker at the top left) at iova %#x (%u pages): %s in %u us, "
            "fsr %08x, underrun %s; held %u ms", smmu::slotIova(0), count, a.ok ? "latched" : "did NOT latch", a.us, f, u ? "SET" : "none",
            cfg.holdMs);
    if (!a.ok || (f & smmu::kFsrFaults) || (cfg.underrun && u)) {
      revert(!a.ok ? "the test pattern did not latch" : (f & smmu::kFsrFaults) ? "an SMMU fault on the test pattern" : "an underrun on the test pattern");
      return false;
    }
    slots.shown = 0;
    slots.pending = -1;
    hw.sleepMs(cfg.holdMs);
    const uint32_t f2 = fsr(), u2 = underruns();
    const Latch b = flushTo(Target{});
    hw.note("flip 3: back to the boot framebuffer: %s in %u us; fsr %08x, underrun %s while shown", b.ok ? "latched" : "did NOT latch", b.us,
            f2, u2 ? "SET" : "none");
    if (!b.ok || (f2 & smmu::kFsrFaults) || (cfg.underrun && u2)) {
      revert(!b.ok ? "the flip back did not latch" : (f2 & smmu::kFsrFaults) ? "an SMMU fault on the test pattern" : "an underrun on the test pattern");
      return false;
    }
    slots.shown = -1;
    unmap(0);
    slots.clear(0);
    hw.surfaceRelease(cookie);
    hw.note("flip 3: translation stays on with the identity blocks for %u s, then the fault status again", cfg.minuteMs / 1000);
    hw.sleepMs(cfg.minuteMs);
    const uint32_t f3 = fsr(), u3 = underruns();
    const bool pass = !(f3 & smmu::kFsrFaults) && !(cfg.underrun && u3);
    hw.note("flip 3: after %u s: fsr %08x, underrun %s: %s", cfg.minuteMs / 1000, f3, u3 ? "SET" : "none", pass ? "pass" : "FAIL");
    if (!pass) {
      revert((f3 & smmu::kFsrFaults) ? "an SMMU fault with the identity table" : "an underrun with the identity table");
      return false;
    }
    smmuStop("step 3 done");
    return true;
  }

  // The steps of cfg.level, in order; a failure stops them. Level 4 ends ready to serve.
  bool ladder(const Survey &s, const SmmuSurvey &m, bool identityVerified)
  {
    st.windowStartUs = hw.nowUs();
    if (!pages) {
      hw.note("B1b: no page list (%u entries)", smmu::kSlotPages);
      return false;
    }
    if (!setup(s)) return false;
    if (interruptWanted()) hw.attachIrq();   // the DPU's enables are off and the MDSS line is low: attaching raises nothing
    const unsigned n = cfg.level == 1 ? (cfg.reflushes ? cfg.reflushes : 1) : 1;
    for (unsigned i = 1; i <= n; ++i) {
      if (!reflush(i, n)) return false;
      if (i < n) hw.sleepMs(1000);
    }
    if (cfg.level == 1) {
      hw.note("B1b step 1 passed: %u reflushes latched; the next image takes piano-dpu-flip=2", n);
      return true;
    }
    if (cfg.level == 2) {
      if (!shift()) return false;
      hw.note("B1b step 2 passed; the next image takes piano-dpu-flip=3");
      return true;
    }
    if (!smmuStart(m, identityVerified)) {
      fail("the SMMU bank was not taken");
      return false;
    }
    if (cfg.level == 3) {
      if (!pattern()) return false;
      hw.note("B1b step 3 passed; the next image takes piano-dpu-flip=4 with native-gop-display-flip=1");
      return true;
    }
    state = State::ready;
    hw.note("B1b: serving flips (NativeGopDisplay with native-gop-display-flip=1): %u windows, clean %u, latch timeout %u ms, watch %u s, "
            "vsync %s; a window's surface is prepared with its own direction (read-only only when refused)", smmu::kSlots, cfg.clean,
            cfg.latchMs, cfg.watchS, hw.irqLive() ? "interrupt" : "polled");
    return true;
  }

  // ------------------------------------------------------------------------------------------------------- the service
  void evict(unsigned s)
  {
    unmapSlotPages(SlotPool::base, s);
    hw.surfaceRelease(slots.slot[s].cookie);
    slots.clear(s);
    cleanEpochs[s] = {};
    ++st.evictions;
  }
  void evictCursor(unsigned s)
  {
    unmapSlotPages(SlotPool::cursor, s);
    hw.surfaceRelease(cursorSlots.slot[s].cookie);
    cursorSlots.clear(s);
    cursorCleanEpochs[s] = {};
    ++st.evictions;
  }
  void evictOverlay(unsigned s)
  {
    unmapSlotPages(SlotPool::overlay, s);
    hw.surfaceRelease(overlaySlots.slot[s].cookie);
    overlaySlots.clear(s);
    overlayCleanEpochs[s] = {};
    ++st.evictions;
  }
  uint32_t refuse(PianoDpuFlipRequest &r, uint32_t why)
  {
    ++st.refused[why < kPianoDpuFlipResults ? why : 0];
    ++st.windowRefused;
    r.result = why;
    summary(false);
    return why;
  }
  static PianoDpuFlipRequest makeCursorReq(const PianoDpuFlipRequest &r)
  {
    PianoDpuFlipRequest cr{};
    cr.size = sizeof(cr);
    cr.version = kPianoDpuFlipVersion;
    cr.surface = const_cast<void *>(r.cursorSurface);
    cr.memory = r.cursorMemory;
    cr.offset = r.cursorOffset;
    cr.rowBytes = r.cursorRowBytes;
    cr.width = r.cursorWidth;
    cr.height = r.cursorHeight;
    cr.format = kFourccBgra;
    cr.planes = 1;
    return cr;
  }
  static PianoDpuFlipRequest makeOverlayReq(const PianoDpuFlipRequest &r)
  {
    PianoDpuFlipRequest ovr{};
    ovr.size = sizeof(ovr);
    ovr.version = kPianoDpuFlipVersion;
    ovr.surface = const_cast<void *>(r.overlaySurface);
    ovr.memory = r.overlayMemory;
    ovr.offset = r.overlayOffset;
    ovr.rowBytes = r.overlayRowBytes;
    ovr.width = r.overlayWidth;
    ovr.height = r.overlayHeight;
    ovr.format = r.overlayFormat;
    ovr.planes = r.overlayPlanes ? r.overlayPlanes : 1u;
    return ovr;
  }
  static uint32_t overlayBlendOp(const PianoDpuFlipRequest &r)
  {
    if (r.flags & kPianoDpuFlipFlagOverlayOpaque) return cursor::kBlendOpOpaque;
    if (r.flags & kPianoDpuFlipFlagOverlayStraightAlpha) return cursor::kBlendOpStraightAlpha;
    return cursor::kBlendOpPremulAlpha;
  }
  template <unsigned N>
  uint32_t mapAndCleanSlot(SlotPool pool, smmu::SlotBank<N> &bank, CleanEpoch (&epochs)[N], uint64_t (&lengths)[N],
                           const PianoDpuFlipRequest &mapReq, const PianoDpuFlipRequest &cleanReq, uint64_t spanEnd,
                           uint64_t cleanOff, uint64_t cleanBytes, uint64_t metaOff, uint64_t metaBytes,
                           unsigned maxSlotPages, bool producerComplete, bool &mappedOut, int &slotOut,
                           CleanEpoch::Action &actionOut, uint64_t t0)
  {
    const bool isCursor = pool == SlotPool::cursor;
    const bool isOverlay = pool == SlotPool::overlay;
    if (cfg.cleanSkip)
      for (unsigned i = 0; i < N; ++i)
        if (bank.slot[i].key == mapReq.surface && bank.slot[i].key2 != mapReq.memory) epochs[i] = {};
    int s = bank.find(mapReq.surface, mapReq.memory);
    const uint64_t length = hw.surfaceLength(mapReq);
    const bool spanFits = spanEnd <= length;
    if (s >= 0 && (length != lengths[s] || !spanFits)) {
      epochs[s] = {};
      if (cfg.cleanSkip) ++st.cleanReasons[unsigned(CleanReason::backing)];
      return kPianoDpuFlipSize;
    }
    if (!spanFits || length > uint64_t(maxSlotPages) * 4096)
      return kPianoDpuFlipSize;
    mappedOut = false;
    if (s < 0) {
      s = bank.victim();
      if (s < 0) return kPianoDpuFlipSlots;
      if (bank.slot[s].key) {
        if (isCursor) evictCursor(unsigned(s));
        else if (isOverlay) evictOverlay(unsigned(s));
        else evict(unsigned(s));
      }
      unsigned count = 0;
      void *cookie = nullptr;
      const char *why = "?";
      if (!hw.surfaceMap(mapReq, pages, maxSlotPages, &count, &cookie, &why)) {
        hw.note("flip: a %llux%llu surface not mapped: %s", (unsigned long long)mapReq.width, (unsigned long long)mapReq.height, why);
        return kPianoDpuFlipMemory;
      }
      if (uint64_t(count) * 4096 < spanEnd) {
        hw.surfaceRelease(cookie);
        return kPianoDpuFlipSize;
      }
      if (!mapSlotPages(pool, unsigned(s), count, &why)) {
        hw.note("flip: a %llux%llu surface not mapped into %s window %d: %s", (unsigned long long)mapReq.width,
                (unsigned long long)mapReq.height, isCursor ? "cursor" : isOverlay ? "overlay" : "base", s, why);
        hw.surfaceRelease(cookie);
        return kPianoDpuFlipMemory;
      }
      bank.take(unsigned(s), mapReq.surface, mapReq.memory, cookie, count);
      lengths[s] = length;
      epochs[s] = {};
      mappedOut = true;
      ++st.maps;
      st.mapUs += hw.nowUs() - t0;
    }
    const uint64_t c0 = hw.nowUs();
    actionOut = CleanEpoch::Action::refused;
    if (cfg.cleanSkip) {
      const uint64_t *ptes = isCursor ? tables.cursorSlotL3(unsigned(s))
                           : isOverlay ? tables.overlaySlotL3(unsigned(s))
                                       : tables.slotL3(unsigned(s));
      actionOut = cleanSlotForFlip(bank.slot[s], epochs[s], lengths[s], ptes, cleanReq, cleanOff, cleanBytes,
                                   metaOff, metaBytes, producerComplete, mappedOut,
                                   isCursor && cfg.cursorFullClean);
      if (actionOut == CleanEpoch::Action::refused) return kPianoDpuFlipClean;
    } else if (cfg.clean || (isCursor && cfg.cursorFullClean)) {
      const bool wholeCursor = isCursor && cfg.cursorFullClean;
      bool cleaned = wholeCursor ? hw.surfaceClean(bank.slot[s].cookie, 0, length)
                                : hw.surfaceClean(bank.slot[s].cookie, cleanOff, cleanBytes);
      if (cleaned && metaBytes) cleaned = hw.surfaceClean(bank.slot[s].cookie, metaOff, metaBytes);
      st.cleanUs += hw.nowUs() - c0;
      if (cleaned) {
        ++st.cleans;
        if (wholeCursor) ++st.cursorFullCleans;
      }
      else {
        ++st.aliasFailures;
        if (cfg.clean >= 2) return kPianoDpuFlipClean;
        if (!st.uncleaned++) hw.note("flip: no cacheable alias of a surface to clean the caches with: flipped without (piano-dpu-clean=2 copies instead)");
      }
    }
    slotOut = s;
    return kPianoDpuFlipShown;
  }
  bool canReuseBaseForCursorOnly(const PianoDpuFlipRequest &r) const
  {
    if (unlatched || slots.pending >= 0 || overlaySlots.pending >= 0 || slots.shown < 0 || !programmedValid) return false;
    if ((r.flags & kPianoDpuFlipFlagCursorOnlyReuse) == 0 ||
        (r.flags & kPianoDpuFlipFlagCursorPresent) == 0)
      return false;
    const bool reqOverlay = (r.flags & kPianoDpuFlipFlagOverlayPresent) != 0;
    if (reqOverlay != currentOverlay.active || reqOverlay != programmedOverlay.active) return false;
    if (reqOverlay) {
      if (!cfg.compose.multiLayerEnabled || !path.overlayPlan.capable || overlaySlots.shown < 0) return false;
      const unsigned os = unsigned(overlaySlots.shown);
      if (overlaySlots.slot[os].key != r.overlaySurface || overlaySlots.slot[os].key2 != r.overlayMemory) return false;
      OverlayTargetReq ot{};
      ot.active = true;
      ot.ubwc4 = (r.flags & kPianoDpuFlipFlagOverlayUbwc4) != 0;
      ot.base = smmu::overlaySlotIova(os) + uint32_t(r.overlayOffset);
      ot.stride = r.overlayRowBytes;
      ot.blendOp = overlayBlendOp(r);
      ot.srcX = r.overlaySrcX;
      ot.srcY = r.overlaySrcY;
      ot.srcW = r.overlaySrcW;
      ot.srcH = r.overlaySrcH;
      ot.dstX = r.overlayDstX;
      ot.dstY = r.overlayDstY;
      ot.dstW = r.overlayDstW;
      ot.dstH = r.overlayDstH;
      if (!(currentOverlay == ot) || !programmedOverlayValid || !(programmedOverlay == ot)) return false;
    }
    const unsigned s = unsigned(slots.shown);
    if (slots.slot[s].key != r.surface || slots.slot[s].key2 != r.memory) return false;
    const bool reqUbwc = (r.flags & kPianoDpuFlipFlagUbwc4) != 0;
    if (reqUbwc != current.ubwc || reqUbwc != programmed.ubwc) return false;
    const uint32_t sw = r.sourceWidth ? r.sourceWidth : kPanelWidth;
    const uint32_t sh = r.sourceHeight ? r.sourceHeight : kPanelHeight;
    const Target t{smmu::slotIova(s) + uint32_t(r.offset), uint32_t(r.rowBytes), true, r.sourceX, r.sourceY, sw, sh,
                   reqUbwc, reqUbwc ? smmu::slotIova(s) + uint32_t(r.metaOffset) : 0u,
                   reqUbwc ? r.metaRowBytes : 0u};
    return sameTarget(current, t) && sameTarget(programmed, t);
  }
  uint32_t flipCursorOnly(PianoDpuFlipRequest &r, bool producerComplete, uint64_t t0)
  {
    uint64_t cursorBytes = 0;
    const uint32_t cursorErr = checkCursor(r, cfg.cursorEnabled, path.cursorPlan.capable, &cursorBytes);
    if (cursorErr != kPianoDpuFlipShown) {
      cursorState = cursor::nextState(cfg.cursorEnabled, path.cursorPlan.capable, currentCursor.active, false);
      return refuse(r, cursorErr);
    }
    cursorWarmup.required = cfg.cursorWarmupUbwcFlips;
    const PianoDpuFlipRequest cr = makeCursorReq(r);
    // Clean only the cursor glyph rows when not full-cleaning so large cursor surfaces skip unused rows.
    uint64_t cOff = r.cursorOffset;
    uint64_t cBytes = cursorBytes;
    if (!cfg.cursorFullClean && r.cursorSrcH > 0 && r.cursorRowBytes > 0) {
      const uint64_t rowOff = uint64_t(r.cursorSrcY) * r.cursorRowBytes;
      const uint64_t glyphBytes = uint64_t(r.cursorSrcH) * r.cursorRowBytes;
      if (rowOff <= cursorBytes && glyphBytes > 0 && glyphBytes <= cursorBytes - rowOff) {
        cOff = r.cursorOffset + rowOff;
        cBytes = glyphBytes;
      }
    }
    bool cursorMapped = false;
    int cs = -1;
    CleanEpoch::Action cursorAction = CleanEpoch::Action::refused;
    const uint32_t cMapErr = mapAndCleanSlot(
        SlotPool::cursor, cursorSlots, cursorCleanEpochs, cursorBackingBytes, cr, cr,
        r.cursorOffset + cursorBytes, cOff, cBytes, 0, 0,
        smmu::kCursorSlotPages - smmu::kGuardPages, producerComplete, cursorMapped, cs, cursorAction, t0);
    if (cMapErr != kPianoDpuFlipShown) return refuse(r, cMapErr);
    CursorTarget ct{};
    ct.active = true;
    ct.base = smmu::cursorSlotIova(unsigned(cs)) + uint32_t(r.cursorOffset);
    ct.stride = r.cursorRowBytes;
    ct.srcX = r.cursorSrcX;
    ct.srcY = r.cursorSrcY;
    ct.srcW = r.cursorSrcW;
    ct.srcH = r.cursorSrcH;
    ct.dstX = r.cursorDstX;
    ct.dstY = r.cursorDstY;
    const Target t = current;
    const OverlayTargetReq ot = currentOverlay;
    const CursorTarget prevCursor = currentCursor;
    const int prevCursorSlotShown = cursorSlots.shown;
    const bool prevUbwcCursorOnlyReuse = ubwcCursorOnlyReuse;
    const bool cursorDirtyPixels = true;
    cursorSlots.pending = cs;
    const uint64_t p0 = hw.nowUs();
    uint32_t prePipeErr[4] = {};
    const uint32_t preUe = t.ubwc ? ubwcErrors() : 0u;
    if (preUe)
      for (unsigned i = 0; i < 4; ++i) prePipeErr[i] = lastUbwcPipeErrors[i];
    cursorFaults.policy = cfg.cursorFaultPolicy;
    const Latch l = flushTo(t, ct, false, true, cursorDirtyPixels, ot);
    r.latchUs = l.us;
    if (!l.ok) {
      cursorWarmup.reset();
      ubwcCursorOnlyReuse = false;
      const auto act = cursorFaults.record(cursor::FaultKind::missedLatch, true);
      if (act == cursor::FaultAction::rejectFrame) {
        ++st.cursorTransientRefusals;
        noteLatchTimeout(l, "a cursor flip");
        return refuse(r, kPianoDpuFlipCursorTransient);
      }
      noteLatchTimeout(l, "a flip");
      return refuse(r, kPianoDpuFlipLatch);
    }
    const uint32_t f = fsr(), u = underruns(), postUe = t.ubwc ? ubwcErrors() : 0u;
    const uint32_t ue = preUe | postUe;
    const bool ubwcFromPrevFrame = (preUe != 0u && postUe == 0u);
    if (ubwcFromPrevFrame)
      for (unsigned i = 0; i < 4; ++i) lastUbwcPipeErrors[i] = prePipeErr[i];
    if ((f & smmu::kFsrFaults) || (cfg.underrun && u))
      faultSnapshot((f & smmu::kFsrFaults) ? "smmu" : "underrun", f, u);
    if (f & smmu::kFsrFaults) {
      cursorWarmup.reset();
      cursorFaults.record(cursor::FaultKind::smmuFault, true);
      cursorState = cursor::State::failed;
      revert("an SMMU fault at a cursor flip");
      return refuse(r, kPianoDpuFlipFault);
    }
    if (ue) {
      cursorWarmup.reset();
      cursorFaults.policy = cfg.cursorFaultPolicy;
      const auto act = cursorFaults.record(cursor::FaultKind::ubwcError, !ubwcFromPrevFrame);
      faultSnapshot("ubwc", f, u, ue, true, ubwcFromPrevFrame);
      if (act == cursor::FaultAction::rejectFrame) {
        bool restored = true;
        if (!(prevCursor == ct)) {
          const Latch rl = flushTo(t, prevCursor, /*forceRestore=*/false, false, false, ot);
          restored = rl.ok;
          if (restored) {
            cursorSlots.shown = prevCursorSlotShown;
            ubwcCursorOnlyReuse = prevUbwcCursorOnlyReuse;
          }
        }
        if (restored) {
          cursorSlots.pending = -1;
          cursorState = cursor::nextState(cfg.cursorEnabled, path.cursorPlan.capable, currentCursor.active, false);
          ++st.ubwcTransientRefusals;
          return refuse(r, kPianoDpuFlipUbwcTransient);
        }
      }
      cursorState = cursor::State::failed;
      revert("a UBWC decode error at a cursor flip");
      return refuse(r, kPianoDpuFlipUbwc);
    }
    bool transientUnderrun = false;
    if (cfg.underrun && u) {
      const auto act = cursorFaults.record(cursor::FaultKind::underrun, true);
      if (act == cursor::FaultAction::rejectFrame) {
        transientUnderrun = true;
        ++st.transientUnderruns;
      } else {
        cursorWarmup.reset();
        cursorState = cursor::State::failed;
        revert("an underrun at a cursor flip");
        return refuse(r, kPianoDpuFlipUnderrun);
      }
    }
    if (!transientUnderrun)
      cursorFaults.resetConsecutive();
    cursorSlots.shown = cs;
    cursorSlots.pending = -1;
    ubwcCursorOnlyReuse = true;
    cursorState = cursor::nextState(cfg.cursorEnabled, path.cursorPlan.capable, true, false);
    r.outFlags |= kPianoDpuFlipOutCursorShown;
    if (ot.active) r.outFlags |= kPianoDpuFlipOutOverlayShown;
    if (transientUnderrun) r.outFlags |= kPianoDpuFlipOutTransientUnderrun;
    ++st.cursorFlips;
    if (ot.active) ++st.threeLayerFlips;
    if (split(ct)) ++splitFrames;
    r.latched = 1;
    r.latchTimeAbs = l.latchTimeAbs;
    r.latchSeq = l.latchSeq;
    const uint64_t work = p0 - t0;
    r.result = kPianoDpuFlipShown;
    r.workUs = uint32_t(work);
    ++st.flips;
    if (cfg.cleanSkip) st.recordCleanShown(cursorAction);
    ++st.windowFlips;
    st.latchUs += l.us;
    if (l.us > st.latchMaxUs) st.latchMaxUs = l.us;
    st.workUs += work;
    st.copyUs += r.copyUs ? r.copyUs : 39000;
    summary(false);
    return r.result;
  }
  uint32_t flipSurface(PianoDpuFlipRequest &r, bool producerComplete = false)
  {
    const uint64_t t0 = hw.nowUs();
    consumeRuntimeCursorControls();
    r.latchUs = r.workUs = 0;
    r.outFlags = 0;
    if (state != State::ready) return refuse(r, kPianoDpuFlipOff);
    cursorWarmup.required = cfg.cursorWarmupUbwcFlips;
    if (canReuseBaseForCursorOnly(r) && cursorWarmup.allowForBase(cfg.ubwcEnabled, current.ubwc))
      return flipCursorOnly(r, producerComplete, t0);
    const Need need = checkSurface(r, cfg.ubwcEnabled);
    if (need.result != kPianoDpuFlipShown) return refuse(r, need.result);
    uint64_t overlayBytes = 0;
    const bool overlayPresent = (r.flags & kPianoDpuFlipFlagOverlayPresent) != 0;
    const uint32_t overlayErr = checkOverlay(r, cfg.compose.multiLayerEnabled, path.overlayPlan, &overlayBytes);
    if (overlayErr != kPianoDpuFlipShown) return refuse(r, overlayErr);
    uint64_t cursorBytes = 0;
    const uint32_t cursorErr = checkCursor(r, cfg.cursorEnabled, path.cursorPlan.capable, &cursorBytes);
    const bool cursorPresent = (r.flags & kPianoDpuFlipFlagCursorPresent) != 0;
    bool cursorPrepFailed = false;
    if (cursorErr != kPianoDpuFlipShown) {
      cursorState = cursor::nextState(cfg.cursorEnabled, path.cursorPlan.capable, currentCursor.active, false);
      if (!need.ubwc) return refuse(r, cursorErr);
      // Nobody can CPU-compose a UBWC frame with the cursor: hide cursor and still flip the UBWC base.
      ++st.refused[cursorErr < kPianoDpuFlipResults ? cursorErr : 0];
      cursorPrepFailed = true;
    }
    cursorWarmup.required = cfg.cursorWarmupUbwcFlips;
    const bool cursorWarmupAllowed = cursorWarmup.allowForBase(cfg.ubwcEnabled, need.ubwc);
    bool cursorStageWanted = cursorPresent && !cursorPrepFailed && cursorWarmupAllowed;
    if (cursorPresent && !cursorPrepFailed && !cursorWarmupAllowed) {
      cursorWarmup.noteDeferred();
      ++st.cursorDeferredWarmup;
    }
    const uint32_t sw = r.sourceWidth ? r.sourceWidth : kPanelWidth, sh = r.sourceHeight ? r.sourceHeight : kPanelHeight;
    if (sw != kPanelWidth || sh != kPanelHeight || r.sourceX || r.sourceY) {
      if (!scaleReady) return refuse(r, kPianoDpuFlipSize);
      for (unsigned i = 0; i < path.count; ++i)
        if (!scale::supported(scaling[i], sw, sh, kPanelWidth, kPanelHeight)) return refuse(r, kPianoDpuFlipSize);
    }
    if (need.ubwc) {
      for (unsigned i = 0; i < path.count; ++i)
        if (path.pipe[i].multirect) return refuse(r, kPianoDpuFlipFormat);
    }
    const uint64_t baseSpanEnd = need.ubwc
        ? (r.offset + need.bytes > r.metaOffset + need.metaBytes ? r.offset + need.bytes : r.metaOffset + need.metaBytes)
        : (r.offset + need.bytes);
    bool mapped = false;
    int s = -1;
    CleanEpoch::Action action = CleanEpoch::Action::refused;
    const uint32_t baseErr = mapAndCleanSlot(
        SlotPool::base, slots, cleanEpochs, backingBytes, r, r, baseSpanEnd,
        r.offset, need.bytes, need.ubwc ? r.metaOffset : 0, need.ubwc ? need.metaBytes : 0,
        smmu::kSlotPages - smmu::kGuardPages, producerComplete, mapped, s, action, t0);
    if (baseErr != kPianoDpuFlipShown) return refuse(r, baseErr);
    int os = -1;
    OverlayTargetReq ot{};
    if (overlayPresent) {
      bool ovMapped = false;
      CleanEpoch::Action ovAction = CleanEpoch::Action::refused;
      const PianoDpuFlipRequest ovr = makeOverlayReq(r);
      const uint32_t ovMapErr = mapAndCleanSlot(
          SlotPool::overlay, overlaySlots, overlayCleanEpochs, overlayBackingBytes, ovr, ovr,
          r.overlayOffset + overlayBytes, r.overlayOffset, overlayBytes, 0, 0,
          smmu::kOverlaySlotPages - smmu::kGuardPages, producerComplete, ovMapped, os, ovAction, t0);
      if (ovMapErr != kPianoDpuFlipShown) return refuse(r, ovMapErr);
      ot.active = true;
      ot.ubwc4 = false;
      ot.base = smmu::overlaySlotIova(unsigned(os)) + uint32_t(r.overlayOffset);
      ot.stride = r.overlayRowBytes;
      ot.blendOp = overlayBlendOp(r);
      ot.srcX = r.overlaySrcX;
      ot.srcY = r.overlaySrcY;
      ot.srcW = r.overlaySrcW;
      ot.srcH = r.overlaySrcH;
      ot.dstX = r.overlayDstX;
      ot.dstY = r.overlayDstY;
      ot.dstW = r.overlayDstW;
      ot.dstH = r.overlayDstH;
    }
    int cs = -1;
    CursorTarget ct{};
    if (cursorStageWanted) {
      bool cursorMapped = false;
      CleanEpoch::Action cursorAction = CleanEpoch::Action::refused;
      const PianoDpuFlipRequest cr = makeCursorReq(r);
      const uint32_t cMapErr = mapAndCleanSlot(
          SlotPool::cursor, cursorSlots, cursorCleanEpochs, cursorBackingBytes, cr, cr,
          r.cursorOffset + cursorBytes, r.cursorOffset, cursorBytes, 0, 0,
          smmu::kCursorSlotPages - smmu::kGuardPages, producerComplete, cursorMapped, cs, cursorAction, t0);
      if (cMapErr != kPianoDpuFlipShown) {
        if (!need.ubwc) return refuse(r, cMapErr);
        // Nobody can CPU-compose a UBWC frame with the cursor: hide cursor and still flip the UBWC base.
        ++st.refused[cMapErr < kPianoDpuFlipResults ? cMapErr : 0];
        cs = -1;
        ct = CursorTarget{};
        cursorStageWanted = false;
      } else {
        ct.active = true;
        ct.base = smmu::cursorSlotIova(unsigned(cs)) + uint32_t(r.cursorOffset);
        ct.stride = r.cursorRowBytes;
        ct.srcX = r.cursorSrcX;
        ct.srcY = r.cursorSrcY;
        ct.srcW = r.cursorSrcW;
        ct.srcH = r.cursorSrcH;
        ct.dstX = r.cursorDstX;
        ct.dstY = r.cursorDstY;
      }
    }
    const uint64_t cDone = hw.nowUs();
    const Target t{smmu::slotIova(unsigned(s)) + uint32_t(r.offset), uint32_t(r.rowBytes), true, r.sourceX, r.sourceY, sw, sh,
                   need.ubwc, need.ubwc ? smmu::slotIova(unsigned(s)) + uint32_t(r.metaOffset) : 0u,
                   need.ubwc ? r.metaRowBytes : 0u};
    const bool cursorOnlyReuse = (r.flags & kPianoDpuFlipFlagCursorOnlyReuse) != 0;
    const bool cursorDirtyPixels = cursorOnlyReuse && ct.active;
    const uint32_t wantedBlendOp = cfg.cursorStraightAlpha ? cursor::kBlendOpStraightAlpha : cursor::kBlendOpPremulAlpha;
    const bool cursorBlendSame = !ct.active || !programmedCursorTarget.active || programmedCursorTarget.blendOp == wantedBlendOp;
    const bool cursorSame = (currentCursor == ct) && programmedCursorValid && (programmedCursor == ct) &&
                            (!ct.active || cs == cursorSlots.shown) && !cursorDirtyPixels && cursorBlendSame;
    const bool overlaySame = (currentOverlay == ot) && programmedOverlayValid && (programmedOverlay == ot) &&
                             (!ot.active || os == overlaySlots.shown);
    if (!unlatched && slots.pending < 0 && cursorSlots.pending < 0 && overlaySlots.pending < 0 &&
        !((cfg.cursorRewriteCtl || cursorForceRewrite) && ct.active) && !overlayForceRewrite &&
        s == slots.shown && sameTarget(current, t) &&
        programmedValid && sameTarget(programmed, t) && cursorSame && overlaySame) {
      ++st.reshows;
      if (cfg.cleanSkip) st.recordCleanShown(action);
      if (cfg.cadenceS) ++cad.reshows;
      ++st.windowFlips;
      if (ct.active) r.outFlags |= kPianoDpuFlipOutCursorShown;
      if (ot.active) r.outFlags |= kPianoDpuFlipOutOverlayShown;
      r.result = kPianoDpuFlipShown;
      r.workUs = uint32_t(hw.nowUs() - t0);
      st.workUs += r.workUs;
      st.copyUs += r.copyUs ? r.copyUs : 39000;
      if (cfg.cleanSkip) summary(false);
      return r.result;
    }
    const Target prevTarget = current;
    const CursorTarget prevCursor = currentCursor;
    const OverlayTargetReq prevOverlay = currentOverlay;
    const int prevSlotShown = slots.shown;
    const int prevCursorSlotShown = cursorSlots.shown;
    const int prevOverlaySlotShown = overlaySlots.shown;
    const bool prevUbwcCursorOnlyReuse = ubwcCursorOnlyReuse;
    slots.pending = s;
    if (cs >= 0) cursorSlots.pending = cs;
    if (os >= 0) overlaySlots.pending = os;
    const uint64_t p0 = hw.nowUs();
    const bool wasCursorActive = currentCursor.active;
    const bool wasOverlayActive = currentOverlay.active;
    const bool cursorInvolved = cursorStageWanted || wasCursorActive;
    // When cursorOnlyReuse will skip reprogramming primary SSPP (and thus skip clearing kUbwcError),
    // sample & clear any sticky UBWC_ERR before flushTo() so a previous frame's error is not
    // misattributed to this cursor-only flip.
    uint32_t prePipeErr[4] = {};
    const uint32_t preUe = (cursorOnlyReuse && t.ubwc && programmedValid &&
                            sameTarget(programmed, t) && sameTarget(current, t))
                               ? ubwcErrors()
                               : 0u;
    if (preUe) {
      for (unsigned i = 0; i < 4; ++i) prePipeErr[i] = lastUbwcPipeErrors[i];
    }
    cursorFaults.policy = cfg.cursorFaultPolicy;
    const Latch l = flushTo(t, ct, false, cursorOnlyReuse, cursorDirtyPixels, ot);
    r.latchUs = l.us;
    if (!l.ok) {
      cursorWarmup.reset();
      ubwcCursorOnlyReuse = false;
      const auto act = cursorFaults.record(cursor::FaultKind::missedLatch, cursorInvolved);
      if (act == cursor::FaultAction::rejectFrame) {
        // Keep slots.pending, cursorSlots.pending, and unlatched/programmed state pinned so
        // settle() promotes ownership if hardware latches late.
        ++st.cursorTransientRefusals;
        noteLatchTimeout(l, "a cursor flip");
        hw.note("flip: transient cursor missed latch (%u/%u, total %llu): frame refused, staying ready",
                cursorFaults.stats.consecutiveMissedLatch, cfg.cursorFaultPolicy.maxConsecutiveMissedLatch,
                (unsigned long long)cursorFaults.stats.missedLatchFrames);
        return refuse(r, kPianoDpuFlipCursorTransient);
      }
      // Non-fatal per-frame latch timeout: keep B1b ready, keep pending window pinned, and let
      // settle() reconcile late latches on the next request instead of killing zero-copy for the boot.
      noteLatchTimeout(l, "a flip");
      return refuse(r, kPianoDpuFlipLatch);
    }
    const uint32_t f = fsr(), u = underruns(), postUe = t.ubwc ? ubwcErrors() : 0u;
    const uint32_t ue = preUe | postUe;
    const bool ubwcFromPrevFrame = (preUe != 0u && postUe == 0u);
    if (ubwcFromPrevFrame) {
      for (unsigned i = 0; i < 4; ++i) lastUbwcPipeErrors[i] = prePipeErr[i];
    }
    if ((f & smmu::kFsrFaults) || (cfg.underrun && u))
      faultSnapshot((f & smmu::kFsrFaults) ? "smmu" : "underrun", f, u);
    if (!faultLogged && cfg.cursorDiagnostics && cursorInvolved && path.cursorPlan.capable && cursorDiagnosticLines < 16) {
      const uint64_t cb = kMdp + kCtlBase + kCtlStride * unsigned(path.ctl);
      hw.note("cursor diag %u: dst %d,%d src %d,%d %dx%d slot %d off %llu bytes %llu row %u latch %u us flush %#x fsr %#x underrun %#x ubwc %#x rewrite %u full-clean %u",
              cursorDiagnosticLines, ct.dstX, ct.dstY, ct.srcX, ct.srcY, ct.srcW, ct.srcH, cs,
              (unsigned long long)r.cursorOffset, (unsigned long long)cursorBytes, r.cursorRowBytes, l.us, lastFlushMask, f, u, ue,
              cfg.cursorRewriteCtl, cfg.cursorFullClean);
      hw.note("cursor diag %u ref-fetchcfg %#x ref-qos %#x", cursorDiagnosticLines,
              path.cursorPlan.refFetchConfig, path.cursorPlan.refQosCtrl);
      const uint64_t pb = kMdp + kPipes[path.cursorPlan.pipe].base;
      for (unsigned idx = 0; idx < 2; ++idx) {
        const CursorMixer &ms = path.cursorPlan.mixer[idx];
        hw.note("cursor diag %u mixer %u pipe %u lm %u stage %u ctl %#x ext %#x ext2 %#x ext4 %#x fetch %#x flush %#x",
                cursorDiagnosticLines, idx, kPipes[path.cursorPlan.pipe].id, ms.lm, path.cursorPlan.ctlStage,
                hw.rd(cb + kCtlLayerBase + 4u * ms.lm), hw.rd(cb + kCtlLayerExtBase + 4u * ms.lm),
                hw.rd(cb + kCtlLayerExt2Base + 4u * ms.lm), hw.rd(cb + kCtlLayerExt4Base + 4u * ms.lm),
                hw.rd(cb + kCtlFetchActive), lastFlushMask);
      }
      hw.note("cursor diag %u pipe %s src-size %#x src-xy %#x out-size %#x out-xy %#x addr %#x stride %#x format %#x unpack %#x opmode %#x fetchcfg %#x qos %#x",
              cursorDiagnosticLines, kPipes[path.cursorPlan.pipe].name, hw.rd(pb + kSrcSize), hw.rd(pb + kSrcXy),
              hw.rd(pb + kOutSize), hw.rd(pb + kOutXy), hw.rd(pb + kSrc0Addr), hw.rd(pb + kYStride0),
              hw.rd(pb + kSrcFormat), hw.rd(pb + kUnpack), hw.rd(pb + kOpMode), hw.rd(pb + kFetchConfig), hw.rd(pb + kQosCtrl));
      for (unsigned i = 0; i < path.count; ++i) {
        const PipeState &ps = path.pipe[i];
        const uint64_t primaryPb = kMdp + kPipes[ps.pipe].base;
        hw.note("cursor diag %u primary pipe %u format %#x unpack %#x opmode %#x fetchcfg %#x qos %#x",
                cursorDiagnosticLines, kPipes[ps.pipe].id, hw.rd(primaryPb + kSrcFormat), hw.rd(primaryPb + kUnpack),
                hw.rd(primaryPb + kOpMode), hw.rd(primaryPb + kFetchConfig), hw.rd(primaryPb + kQosCtrl));
      }
      hw.note("cursor diag %u pipe %s pixext c0 %#x/%#x/%#x c1c2 %#x/%#x/%#x c3 %#x/%#x/%#x",
              cursorDiagnosticLines, kPipes[path.cursorPlan.pipe].name, hw.rd(pb + 0x100), hw.rd(pb + 0x104), hw.rd(pb + 0x108),
              hw.rd(pb + 0x110), hw.rd(pb + 0x114), hw.rd(pb + 0x118),
              hw.rd(pb + 0x120), hw.rd(pb + 0x124), hw.rd(pb + 0x128));
      ++cursorDiagnosticLines;
    }
    if (f & smmu::kFsrFaults) {
      cursorWarmup.reset();
      cursorFaults.record(cursor::FaultKind::smmuFault, cursorInvolved);
      cursorState = cursor::State::failed;
      hw.note("flip: SMMU fault: fsr %08x far %08x%08x fsynr0 %08x", f, hw.smmuRd(plan.cb + smmu::kFarHi), hw.smmuRd(plan.cb + smmu::kFarLo),
              hw.smmuRd(plan.cb + smmu::kFsynr0));
      revert("an SMMU fault at a flip");
      return refuse(r, kPianoDpuFlipFault);
    }
    if (ue) {
      cursorWarmup.reset();
      cursorFaults.policy = cfg.cursorFaultPolicy;
      const auto act = cursorFaults.record(cursor::FaultKind::ubwcError, cursorInvolved && !ubwcFromPrevFrame);
      if (ubwcFromPrevFrame) {
        hw.note("flip: pre-existing UBWC error %08x from previous frame latched before cursor-only reuse flip", preUe);
      }
      faultSnapshot("ubwc", f, u, ue, cursorOnlyReuse, ubwcFromPrevFrame);
      if (act == cursor::FaultAction::rejectFrame) {
        // Transient UBWC_ERR: ubwcErrors() already wrote kUbwcErrorClear on each affected pipe.
        // Reject only this frame and keep the previous safe frame on screen instead of killing B1B.
        bool restored = true;
        const bool restoreForce = !prevTarget.ubwc;
        const CursorTarget restoreCursor = restoreForce ? CursorTarget{} : prevCursor;
        const OverlayTargetReq restoreOverlay = restoreForce ? OverlayTargetReq{} : prevOverlay;
        if (!sameTarget(prevTarget, t) || !(restoreCursor == ct) || !(restoreOverlay == ot)) {
          const Latch rl = flushTo(prevTarget, restoreCursor, /*forceRestore=*/restoreForce, false, false, restoreOverlay);
          restored = rl.ok;
          if (restored) {
            slots.shown = prevSlotShown;
            cursorSlots.shown = restoreForce ? -1 : prevCursorSlotShown;
            overlaySlots.shown = restoreForce ? -1 : prevOverlaySlotShown;
            ubwcCursorOnlyReuse = prevUbwcCursorOnlyReuse;
          }
        }
        if (restored) {
          slots.pending = -1;
          cursorSlots.pending = -1;
          overlaySlots.pending = -1;
          cursorState = cursor::nextState(cfg.cursorEnabled, path.cursorPlan.capable, currentCursor.active, false);
          ++st.ubwcTransientRefusals;
          hw.note("flip: transient UBWC error %08x (%u/%u, total %llu): error cleared, frame rejected, keeping previous safe frame",
                  ue, cursorFaults.stats.consecutiveUbwcErrors, cfg.cursorFaultPolicy.maxConsecutiveUbwcError,
                  (unsigned long long)cursorFaults.stats.nonFatalUbwcErrors);
          return refuse(r, kPianoDpuFlipUbwcTransient);
        }
        hw.note("flip: UBWC error %08x restore to previous safe frame failed to latch; escalating to revert", ue);
      }
      cursorState = cursor::State::failed;
      hw.note("flip: UBWC error %08x at a flip (%u/%u)", ue,
              cursorFaults.stats.consecutiveUbwcErrors, cfg.cursorFaultPolicy.maxConsecutiveUbwcError);
      revert("a UBWC decode error at a flip");
      return refuse(r, kPianoDpuFlipUbwc);
    }
    bool transientUnderrun = false;
    if (cfg.underrun && u) {
      if (cursorInvolved) {
        const auto act = cursorFaults.record(cursor::FaultKind::underrun, true);
        if (act == cursor::FaultAction::rejectFrame) {
          // Hardware already latched (l.ok == true) and underruns() already cleared TOP INTR_CLEAR
          // and drained IRQ-sticky bits: complete the flip as shown with kPianoDpuFlipOutTransientUnderrun
          // (matching non-cursor transient underruns) so NativeGopDisplay stays aligned with live scanout
          // instead of triggering bootBackAndSkip (-v console flash) on UBWC4 base frames.
          // Leave cursorFaults consecutive counter and cursorWarmup untouched on this underrun flip.
          transientUnderrun = true;
          ++st.transientUnderruns;
          hw.note("flip: transient cursor underrun %08x (%u/%u, total %llu): frame kept latched, staying ready",
                  u, cursorFaults.stats.consecutiveUnderruns, cfg.cursorFaultPolicy.maxConsecutiveUnderrun,
                  (unsigned long long)cursorFaults.stats.nonFatalUnderruns);
        }
      } else {
        ++consecutiveNonCursorUnderruns;
        const bool inWakeGrace = wakeGraceFlips > 0;
        if (inWakeGrace) --wakeGraceFlips;
        const uint32_t cap = cfg.maxConsecutiveNonCursorUnderrun;
        if (cap > 1 && consecutiveNonCursorUnderruns < cap) {
          // Hardware already latched (l.ok == true) and underruns() already cleared TOP INTR_CLEAR
          // and drained IRQ-sticky bits: finish the flip as shown with kPianoDpuFlipOutTransientUnderrun
          // so callers stay aligned with live scanout (no -v flash or double-compose).
          // Leave cursorFaults untouched on an underrun.
          transientUnderrun = true;
          ++st.transientUnderruns;
          hw.note("flip: transient underrun %08x (%u/%u, wake=%u, total %llu): frame kept latched, staying ready",
                  u, consecutiveNonCursorUnderruns, cap, unsigned(inWakeGrace),
                  (unsigned long long)st.transientUnderruns);
        } else {
          cursorWarmup.reset();
          cursorFaults.record(cursor::FaultKind::underrun, false);
          cursorState = cursor::State::failed;
          hw.note("flip: underrun %08x at a flip", u);
          revert("an underrun at a flip");
          return refuse(r, kPianoDpuFlipUnderrun);
        }
      }
      if (!transientUnderrun) {
        cursorWarmup.reset();
        cursorState = cursor::State::failed;
        hw.note("flip: underrun %08x at a flip", u);
        revert("an underrun at a flip");
        return refuse(r, kPianoDpuFlipUnderrun);
      }
    }
    const bool wasWarmupReady = cursorWarmup.ready();
    if (!transientUnderrun) {
      cursorFaults.resetConsecutive();
      consecutiveNonCursorUnderruns = 0;
      if (wakeGraceFlips > 0) --wakeGraceFlips;
      cursorWarmup.onCleanFlip(t.ubwc, cursorOnlyReuse);
      if (!wasWarmupReady && cursorWarmup.ready() && cfg.cursorEnabled && path.cursorPlan.capable && cfg.ubwcEnabled)
        hw.note("cursor warmup complete: %u clean UBWC primary flips; HW cursor armed", cursorWarmup.required);
    }
    slots.shown = s;
    slots.pending = -1;
    cursorSlots.shown = cs;
    ubwcCursorOnlyReuse = cursorOnlyReuse;
    cursorSlots.pending = -1;
    overlaySlots.shown = os;
    overlaySlots.pending = -1;
    cursorState = cursor::nextState(cfg.cursorEnabled, path.cursorPlan.capable, ct.active, false);
    if (ct.active) {
      r.outFlags |= kPianoDpuFlipOutCursorShown;
      ++st.cursorFlips;
      if (split(ct)) ++splitFrames;
    } else if (wasCursorActive) {
      ++st.cursorHides;
    }
    if (ot.active) {
      r.outFlags |= kPianoDpuFlipOutOverlayShown;
      ++st.overlayFlips;
      if (ct.active) ++st.threeLayerFlips;
    } else if (wasOverlayActive) {
      ++st.overlayHides;
    }
    if (transientUnderrun) r.outFlags |= kPianoDpuFlipOutTransientUnderrun;
    if (t.ubwc) ++st.ubwcFlips;
    r.latched = 1;
    r.latchTimeAbs = l.latchTimeAbs;
    r.latchSeq = l.latchSeq;
    const uint64_t work = p0 - t0;   // map + clean: the CPU's part (the latch is a wait)
    const uint64_t cleanUs = cDone - t0;
    r.result = kPianoDpuFlipShown;
    r.workUs = uint32_t(work);
    ++st.flips;
    if (cfg.cleanSkip) st.recordCleanShown(action);
    ++st.windowFlips;
    st.latchUs += l.us;
    if (l.us > st.latchMaxUs) st.latchMaxUs = l.us;
    st.workUs += work;
    st.copyUs += r.copyUs ? r.copyUs : 39000;
    if (cfg.cadenceS) cadenceFlip(hw.nowUs(), t0, cleanUs, l.us, work);
    if (st.flips <= cfg.detailFlips)
      hw.note("flip %llu: %llux%llu row %llu%s -> window %d iova %#x%s, overlay=%s, cursor=%s, ctl%d flush %08x latched in %u us (%u vsync "
              "interrupts)", (unsigned long long)st.flips, (unsigned long long)r.width, (unsigned long long)r.height,
              (unsigned long long)r.rowBytes, t.ubwc ? " (UBWC4)" : "", s, t.base, mapped ? " (mapped now)" : "",
              ot.active ? "hw" : "off", ct.active ? "hw" : "off", path.ctl, lastFlushMask, l.us, l.irqs);
    summary(false);
    return r.result;
  }
  // Back to the boot framebuffer (the caller copied a frame there); also unstages any HW cursor and overlay.
  uint32_t toBoot(PianoDpuFlipRequest &r)
  {
    r.result = kPianoDpuFlipShown;
    r.latchUs = r.workUs = r.outFlags = 0;
    if (!unlatched && sameTarget(current, Target{}) && programmedValid && sameTarget(programmed, Target{}) && slots.pending < 0 &&
        currentCursor == CursorTarget{} && programmedCursorValid && programmedCursor == CursorTarget{} && cursorSlots.pending < 0 &&
        currentOverlay == OverlayTargetReq{} && programmedOverlayValid && programmedOverlay == OverlayTargetReq{} && overlaySlots.pending < 0) {
      resetCleanEpochs();  // CPU composition / boot fallback invalidates pinned cache-attribute assumptions
      return r.result;
    }
    if (state != State::ready) {
      invalidateCleanEpochs();
      return r.result = kPianoDpuFlipOff;
    }
    const bool wasCursorActive = currentCursor.active;
    const bool wasOverlayActive = currentOverlay.active;
    const Latch l = flushTo(Target{}, CursorTarget{}, false, false, false, OverlayTargetReq{});
    r.latchUs = l.us;
    if (!l.ok) {
      // Non-fatal: keep slots.pending / cursorSlots.pending / overlaySlots.pending pinned in case an earlier unlatched flip
      // latched right before this flush; settle() clears shown and pending once boot-back latches.
      noteLatchTimeout(l, "the flip back to the boot framebuffer");
      r.result = kPianoDpuFlipLatch;
      return r.result;
    }
    slots.shown = slots.pending = -1;
    cursorSlots.shown = cursorSlots.pending = -1;
    overlaySlots.shown = overlaySlots.pending = -1;
    invalidateCleanEpochs(/*resetCursorWarmup=*/true);
    cursorState = cursor::nextState(cfg.cursorEnabled, path.cursorPlan.capable, false, false);
    if (wasCursorActive) ++st.cursorHides;
    if (wasOverlayActive) ++st.overlayHides;
    r.latched = 1;
    r.latchTimeAbs = l.latchTimeAbs;
    r.latchSeq = l.latchSeq;
    ++st.toBoot;
    return r.result;
  }
  uint32_t request(PianoDpuFlipRequest &r, bool producerComplete = false)
  {
    if (r.size < sizeof(PianoDpuFlipRequest) || r.version != kPianoDpuFlipVersion) {
      if (pianoDpuFlipResultFits(r.size)) r.result = kPianoDpuFlipVersionMismatch;
      return kPianoDpuFlipVersionMismatch;
    }
    r.latched = 0;
    r.outFlags = 0;
    r.latchTimeAbs = 0;
    r.latchSeq = 0;
    if (state == State::ready) settle();
    return r.surface ? flipSurface(r, producerComplete) : toBoot(r);
  }

  // The watch while a surface is shown (the caller's thread, every cfg.watchS): a fault, UBWC error, or underrun reverts.
  void watch()
  {
    if (state == State::ready) settle();
    if (state == State::ready && (slots.shown >= 0 || cursorSlots.shown >= 0 || overlaySlots.shown >= 0)) {
      const uint32_t f = fsr(), u = underruns(), ue = current.ubwc ? ubwcErrors() : 0u;
      if ((f & smmu::kFsrFaults) || (cfg.underrun && u))
        faultSnapshot("watch", f, u);
      if (f & smmu::kFsrFaults) {
        cursorWarmup.reset();
        cursorFaults.record(cursor::FaultKind::smmuFault, cursorSlots.shown >= 0);
        cursorState = cursor::State::failed;
        hw.note("watch: SMMU fault: fsr %08x far %08x%08x fsynr0 %08x", f, hw.smmuRd(plan.cb + smmu::kFarHi), hw.smmuRd(plan.cb + smmu::kFarLo),
                hw.smmuRd(plan.cb + smmu::kFsynr0));
        revert("an SMMU fault while a surface was shown");
      } else if (ue) {
        cursorWarmup.reset();
        cursorFaults.policy = cfg.cursorFaultPolicy;
        const auto act = cursorFaults.record(cursor::FaultKind::ubwcError, cursorSlots.shown >= 0);
        faultSnapshot("ubwc", f, u, ue, ubwcCursorOnlyReuse);
        if (act == cursor::FaultAction::rejectFrame) {
          ++st.ubwcTransientRefusals;
          hw.note("watch: transient UBWC error %08x (%u/%u, total %llu): error cleared, staying ready",
                  ue, cursorFaults.stats.consecutiveUbwcErrors, cfg.cursorFaultPolicy.maxConsecutiveUbwcError,
                  (unsigned long long)cursorFaults.stats.nonFatalUbwcErrors);
        } else {
          cursorState = cursor::State::failed;
          hw.note("watch: UBWC error %08x while a surface was shown (%u/%u)", ue,
                  cursorFaults.stats.consecutiveUbwcErrors, cfg.cursorFaultPolicy.maxConsecutiveUbwcError);
          revert("a UBWC decode error while a surface was shown");
        }
      } else if (cfg.underrun && u) {
        cursorFaults.policy = cfg.cursorFaultPolicy;
        if (cursorSlots.shown >= 0) {
          const auto act = cursorFaults.record(cursor::FaultKind::underrun, true);
          if (act == cursor::FaultAction::rejectFrame) {
            ++st.cursorTransientRefusals;
            hw.note("watch: transient cursor underrun %08x (%u/%u, total %llu): staying ready",
                    u, cursorFaults.stats.consecutiveUnderruns, cfg.cursorFaultPolicy.maxConsecutiveUnderrun,
                    (unsigned long long)cursorFaults.stats.nonFatalUnderruns);
          } else {
            cursorWarmup.reset();
            cursorState = cursor::State::failed;
            hw.note("watch: underrun %08x while a surface was shown", u);
            revert("an underrun while a surface was shown");
          }
        } else {
          ++consecutiveNonCursorUnderruns;
          const bool inWakeGrace = wakeGraceFlips > 0;
          if (inWakeGrace) --wakeGraceFlips;
          const uint32_t cap = cfg.maxConsecutiveNonCursorUnderrun;
          if (cap > 1 && consecutiveNonCursorUnderruns < cap) {
            ++st.transientUnderruns;
            hw.note("watch: transient underrun %08x (%u/%u, wake=%u, total %llu): staying ready",
                    u, consecutiveNonCursorUnderruns, cap, unsigned(inWakeGrace),
                    (unsigned long long)st.transientUnderruns);
          } else {
            cursorWarmup.reset();
            cursorFaults.record(cursor::FaultKind::underrun, false);
            cursorState = cursor::State::failed;
            hw.note("watch: underrun %08x while a surface was shown", u);
            revert("an underrun while a surface was shown");
          }
        }
      } else {
        consecutiveNonCursorUnderruns = 0;
        cursorFaults.resetConsecutive();
      }
    }
    summary(false);
  }
  bool watching() const { return state == State::ready && (slots.shown >= 0 || cursorSlots.shown >= 0 || overlaySlots.shown >= 0) && cfg.watchS; }

  // piano-dpu-cadence: one latched flip of a new surface at latchedUs (just after its latch: the presented time to within the wake-up),
  // whose request reached the flip at arrivedUs (after the caller's GPU fence wait): arrive = arrivedUs - the previous latch, so a
  // late frame (the producer's) and a slow flip (map, clean, the latch wait: ours) tell apart.
  void cadenceFlip(uint64_t latchedUs, uint64_t arrivedUs, uint64_t cleanUs, uint64_t latchUs, uint64_t workUs)
  {
    if (!cad.windowStartUs) cad.reset(latchedUs);
    if (cad.lastLatchUs) {
      const uint64_t d = latchedUs - cad.lastLatchUs;
      if (d < Cadence::kGapUs) {
        cad.interval.add(d);
        if (arrivedUs >= cad.lastLatchUs) cad.arrive.add(arrivedUs - cad.lastLatchUs);
      } else {
        ++cad.gaps;
      }
    }
    cad.lastLatchUs = latchedUs;
    ++cad.flips;
    cad.clean.add(cleanUs);
    cad.latch.add(latchUs);
    cad.work.add(workUs);
    cadenceReport(false);
  }
  // "cadence N:" every cfg.cadenceS s with flips in it (or force with any): the intervals' percentiles and bands, new frames per second;
  // then "cadence N cpu:": the clean's, the latch wait's, the CPU part's and the arrival's percentiles. Values in us; bands <=9.5,
  // 9.5-12.5, 12.5-18, 18-26, 26-35, >35 ms.
  void cadenceReport(bool force)
  {
    const uint64_t now = hw.nowUs();
    if (!cfg.cadenceS || !cad.windowStartUs || !cad.flips) return;
    const uint64_t span = now - cad.windowStartUs;
    if (!force && span < uint64_t(cfg.cadenceS) * 1000000) return;
    uint64_t band[6];
    cad.interval.bands(band);
    const Hist &i = cad.interval;
    // Keep each line well under the console's 256-byte line (gpu-hz120-1: one 400-byte line lost its tail on the console).
    ++cad.lines;
    hw.note("cadence %llu: %llu ms: %llu flips (%llu.%01llu/s), %llu again, %llu gaps; iv n %llu p50 %llu p95 %llu p99 %llu max %llu mean %llu us; "
            "bands %llu/%llu/%llu/%llu/%llu/%llu; thr %u",
            (unsigned long long)cad.lines, (unsigned long long)(span / 1000), (unsigned long long)cad.flips,
            (unsigned long long)(span ? cad.flips * 1000000 / span : 0), (unsigned long long)(span ? cad.flips * 10000000 / span % 10 : 0),
            (unsigned long long)cad.reshows, (unsigned long long)cad.gaps, (unsigned long long)i.n, (unsigned long long)i.pct(500),
            (unsigned long long)i.pct(950), (unsigned long long)i.pct(990), (unsigned long long)i.maxUs,
            (unsigned long long)(i.n ? i.sumUs / i.n : 0), (unsigned long long)band[0], (unsigned long long)band[1],
            (unsigned long long)band[2], (unsigned long long)band[3], (unsigned long long)band[4], (unsigned long long)band[5],
            cfg.cleanThreads);
    hw.note("cadence %llu cpu: clean p50 %llu p95 %llu; latch p50 %llu p95 %llu; work p50 %llu p95 %llu p99 %llu; arrive p50 %llu p95 %llu "
            "p99 %llu us",
            (unsigned long long)cad.lines, (unsigned long long)cad.clean.pct(500), (unsigned long long)cad.clean.pct(950),
            (unsigned long long)cad.latch.pct(500), (unsigned long long)cad.latch.pct(950), (unsigned long long)cad.work.pct(500),
            (unsigned long long)cad.work.pct(950), (unsigned long long)cad.work.pct(990), (unsigned long long)cad.arrive.pct(500),
            (unsigned long long)cad.arrive.pct(950), (unsigned long long)cad.arrive.pct(990));
    // Latch times cover this interval. Clean counters are cumulative and include cursor planes.
    const auto n = [](uint64_t value) { return static_cast<unsigned long long>(value); };
    hw.note("cadence %llu latch-us: mean %llu max %llu; clean-skip=%u cumulative passes %llu init %llu skip %llu full %llu",
            n(cad.lines), n(cad.latch.sumUs / cad.flips), n(cad.latch.maxUs), unsigned(cfg.cleanSkip && !cfg.forceFullClean),
            n(st.cleans), n(st.cleanInits), n(st.cleanSkips), n(st.cleanFull));
    hw.note("cadence %llu cumulative: clean-us %llu failed %llu alias-failed %llu without %llu ubwc %llu cursor %llu cursor-full-clean %llu",
            n(cad.lines), n(st.cleanUs), n(st.cleanFailures), n(st.aliasFailures), n(st.uncleaned), n(st.ubwcFlips),
            n(st.cursorFlips), n(st.cursorFullCleans));
    cad.reset(now);
  }

  // At most one line per cfg.summaryS, and only when something happened in it (or force).
  void summary(bool force)
  {
    if (force) cadenceReport(true);
    if (!cfg.summaryS) return;
    const uint64_t now = hw.nowUs();
    if (!force && (now - st.windowStartUs < uint64_t(cfg.summaryS) * 1000000 || (!st.windowFlips && !st.windowRefused))) return;
    const uint64_t saved = st.copyUs > st.workUs ? st.copyUs - st.workUs : 0;
    hw.note("flips: %llu in the last %llu s (%llu in all: latch mean %llu us max %llu us; %llu shown again; %llu maps mean %llu us; "
            "%llu cleans mean %llu us, %llu without; %llu back to the boot framebuffer; overlay %llu, 3layer %llu); refused: format %llu planes %llu size %llu stride %llu "
            "align %llu memory %llu slots %llu clean %llu off %llu cursor-off %llu cursor-transient %llu overlay-off %llu; "
            "latch-timeouts %llu (%llu late), revert-mismatch %llu missed-latch %llu nonfatal-underrun %llu underrun-transient %llu; copies avoided %llu, CPU time saved ~%llu ms (copies at %llu us mean "
            "minus %llu ms of flip work); vsync interrupts %llu (%s); state %s",
            (unsigned long long)st.windowFlips, (unsigned long long)((now - st.windowStartUs) / 1000000), (unsigned long long)st.flips,
            (unsigned long long)(st.flips ? st.latchUs / st.flips : 0), (unsigned long long)st.latchMaxUs, (unsigned long long)st.reshows,
            (unsigned long long)st.maps, (unsigned long long)(st.maps ? st.mapUs / st.maps : 0), (unsigned long long)st.cleans,
            (unsigned long long)(st.cleans ? st.cleanUs / st.cleans : 0), (unsigned long long)st.uncleaned, (unsigned long long)st.toBoot,
            (unsigned long long)st.overlayFlips, (unsigned long long)st.threeLayerFlips,
            (unsigned long long)st.refused[kPianoDpuFlipFormat], (unsigned long long)st.refused[kPianoDpuFlipPlanes],
            (unsigned long long)st.refused[kPianoDpuFlipSize], (unsigned long long)st.refused[kPianoDpuFlipStride],
            (unsigned long long)st.refused[kPianoDpuFlipAlign], (unsigned long long)st.refused[kPianoDpuFlipMemory],
            (unsigned long long)st.refused[kPianoDpuFlipSlots], (unsigned long long)st.refused[kPianoDpuFlipClean],
            (unsigned long long)st.refused[kPianoDpuFlipOff], (unsigned long long)st.refused[kPianoDpuFlipCursorOff],
            (unsigned long long)st.refused[kPianoDpuFlipCursorTransient], (unsigned long long)st.refused[kPianoDpuFlipOverlayOff],
            (unsigned long long)st.latchTimeouts, (unsigned long long)st.lateLatches,
            (unsigned long long)st.revertReadbackMismatches,
            (unsigned long long)cursorFaults.stats.missedLatchFrames, (unsigned long long)cursorFaults.stats.nonFatalUnderruns,
            (unsigned long long)st.transientUnderruns,
            (unsigned long long)(st.flips + st.reshows), (unsigned long long)(saved / 1000),
            (unsigned long long)(st.flips + st.reshows ? st.copyUs / (st.flips + st.reshows) : 0), (unsigned long long)(st.workUs / 1000),
            (unsigned long long)hw.irqCount(), hw.irqLive() ? "live" : "polled",
            state == State::ready ? "serving" : state == State::failed ? "off for the boot (copies)" : "not serving");
    st.formatClean([&](auto... args) { hw.note(args...); });
    st.windowStartUs = now;
    st.windowFlips = st.windowRefused = 0;
  }

  // ------------------------------------------------------------------------------------------------------- the safety
  // No flip from now on (nothing on the panel to undo).
  void fail(const char *why)
  {
    if (state != State::failed) hw.note("B1b off for the boot: %s", why);
    state = State::failed;
    failure = why;
  }
  // The boot framebuffer back, then (once latched) the translation as found and the surfaces let go; flips off for the boot.
  void revert(const char *why)
  {
    revertComplete = false;
    wakeGraceFlips = 0;
    cursorState = cursor::State::failed;
    hw.note("revert: %s: the pipes back to the boot framebuffer", why);
    fail(why);
    if (!path.ok || path.ctl < 0) {
      hw.note("revert: no surveyed path to restore: retaining all surface mappings and cursor slots");
      return;
    }
    const Latch l = flushTo(Target{}, CursorTarget{}, /*forceRestore=*/true);
    if (!l.ok) {
      hw.note("revert: the boot framebuffer did NOT latch (flush %08x after %u us): translation and windows left as they are", l.flush, l.us);
      return;
    }
    unsigned mismatchCount = 0;
    auto reportMismatch = [&](const char *block, const char *field, uint32_t off, uint32_t expected, uint32_t actual) {
      ++mismatchCount;
      ++st.revertReadbackMismatches;
      if (mismatchCount <= 16)
        hw.note("revert mismatch: %s %s (+%#x) expected=%#x actual=%#x", block, field, off, expected, actual);
    };
    const uint64_t cb = kMdp + kCtlBase + kCtlStride * unsigned(path.ctl);
    if (path.overlayPlan.capable) {
      compose::verifyOverlayRegs(hw, path.overlayPlan, reportMismatch);
    }
    if (path.cursorPlan.capable) {
      cursor::verifyStageRegs(hw, cb, path.cursorPlan, reportMismatch);
      const Pipe &pipe = kPipes[path.cursorPlan.pipe];
      cursor::verifyPipeRegs(hw, kMdp + pipe.base, pipe.name, path.cursorPlan.savedPipe,
                             /*checkQos=*/true, /*checkPixExt=*/true, reportMismatch);
    }
    for (unsigned i = 0; i < path.count; ++i) {
      const PipeState &ps = path.pipe[i];
      const Pipe &pipe = kPipes[ps.pipe];
      const uint64_t b = kMdp + pipe.base;
      auto chk = [&](const char *field, uint32_t off, uint32_t expected) {
        const uint32_t actual = hw.rd(b + off);
        if (actual != expected) reportMismatch(pipe.name, field, off, expected, actual);
      };
      chk("src0_addr", kSrc0Addr, ps.addr[0]);
      if (ps.multirect) chk("src1_addr", kSrc1Addr, ps.addr[1]);
      chk("src_xy", kSrcXy, ps.srcXy);
      chk("unpack", kUnpack, ps.unpack);
      const uint32_t restoredStride = ps.multirect ? (kSplashStride << 16 | kSplashStride)
                                                   : ((ps.ystride0 & 0xffff0000u) | kSplashStride);
      chk("ystride0", kYStride0, restoredStride);
      chk("src2_addr", kSrc2Addr, ps.src2Addr);
      chk("ystride1", kYStride1, ps.ystride1);
      chk("ubwc_static", kUbwcStatic, ps.ubwcStatic);
      chk("op_mode", kOpMode, ps.opMode);
      chk("fetch_config", kFetchConfig, ps.fetchConfig);
      chk("src_format", kSrcFormat, ps.format[0]);
      if (ps.multirect) chk("src_format_rec1", kSrcFormatRec1, ps.format[1]);
    }
    if (bootUbwcCaptured) {
      hw.wr(kMdss + kMdssUbwcStatic, bootMdssUbwcStatic);
      hw.wr(kMdss + kMdssUbwcCtrl2, bootMdssUbwcCtrl2);
      hw.wr(kMdss + kMdssUbwcPredMode, bootMdssUbwcPredMode);
      hw.barrier();
      auto chkMdss = [&](const char *field, uint32_t off, uint32_t expected) {
        const uint32_t actual = hw.rd(kMdss + off);
        if (actual != expected) reportMismatch("MDSS", field, off, expected, actual);
      };
      chkMdss("ubwc_static", kMdssUbwcStatic, bootMdssUbwcStatic);
      chkMdss("ubwc_ctrl2", kMdssUbwcCtrl2, bootMdssUbwcCtrl2);
      chkMdss("ubwc_pred_mode", kMdssUbwcPredMode, bootMdssUbwcPredMode);
    }
    if (mismatchCount) {
      ++st.revertMismatchEvents;
      resetCleanEpochs();
      hw.note("revert: register readback mismatch (%u field(s), %llu total) after flush %#x: retaining all surface mappings and cursor slots",
              mismatchCount, (unsigned long long)st.revertReadbackMismatches, lastFlushMask);
      return;
    }
    slots.shown = slots.pending = -1;
    cursorSlots.shown = cursorSlots.pending = -1;
    overlaySlots.shown = overlaySlots.pending = -1;
    const bool restored = smmuStop("revert");
    for (unsigned i = 0; i < smmu::kSlots; ++i) {
      if (!slots.slot[i].key) continue;
      if (!restored) unmapSlotPages(SlotPool::base, i);
      hw.surfaceRelease(slots.slot[i].cookie);
      slots.clear(i);
      cleanEpochs[i] = {};
    }
    for (unsigned i = 0; i < smmu::kCursorSlots; ++i) {
      if (!cursorSlots.slot[i].key) continue;
      if (!restored) unmapSlotPages(SlotPool::cursor, i);
      hw.surfaceRelease(cursorSlots.slot[i].cookie);
      cursorSlots.clear(i);
      cursorCleanEpochs[i] = {};
    }
    for (unsigned i = 0; i < smmu::kOverlaySlots; ++i) {
      if (!overlaySlots.slot[i].key) continue;
      if (!restored) unmapSlotPages(SlotPool::overlay, i);
      hw.surfaceRelease(overlaySlots.slot[i].cookie);
      overlaySlots.clear(i);
      overlayCleanEpochs[i] = {};
    }
    hw.withIntrLock([&] {
      vblankKeepFrames = 0;
      vblank.disable();
      intrEn = baseEn;
      hw.wr(kMdp + kTopIntrEn, baseEn);
      hw.barrier();
    });
    hw.note("revert: done in %u us: the boot framebuffer on the panel, the translation %s, every window let go; copies from now on", l.us,
            restored ? "back as found" : "left on (identity)");
    revertComplete = true;
  }

 private:
  CleanEpoch::Action cleanSlotForFlip(const smmu::Slot &slot, CleanEpoch &epoch, uint64_t backingLen, const uint64_t *ptes,
                                      const PianoDpuFlipRequest &r, uint64_t cleanOff, uint64_t cleanBytes,
                                      uint64_t metaOff, uint64_t metaBytes, bool producerComplete, bool mapped,
                                      bool forceWholeBacking = false)
  {
    const bool reportMap = mapped && st.maps <= cfg.detailFlips;
    const uint32_t skipPolicy = cfg.cleanSkipPolicy ? cfg.cleanSkipPolicy : (cfg.cleanSkip ? 1u : 0u);
    uint32_t mode = 0;
    uint32_t mapAttr = 0;
    CleanPages attrs{};
    const auto readMapAttr = [&]() -> uint32_t {
      if constexpr (requires { hw.surfaceMapCacheAttribute(slot.cookie); }) {
        return hw.surfaceMapCacheAttribute(slot.cookie);
      } else {
        return 0u;
      }
    };
    const auto verify = [&] {
      const uint64_t start = hw.nowUs();
      mode = hw.surfaceCacheMode(slot.cookie);
      mapAttr = readMapAttr();
      const CleanReason meta = cleanMetadataEligibility(mode, mapAttr, skipPolicy);
      if (reportMap || meta == CleanReason::eligible) attrs = hw.surfaceAttributes(ptes, slot.pages);
      st.cleanCheckUs += hw.nowUs() - start;
      return cleanEligibility(mode, mapAttr, skipPolicy, attrs);
    };
    const auto verifySample = [&] {
      const uint64_t start = hw.nowUs();
      uint64_t sample[kCleanSpotCheckPages];
      const unsigned sampleCount = fillSpotCheckPtes(ptes, slot.pages, epoch.sampleCursor, sample);
      attrs = sampleCount ? hw.surfaceAttributes(sample, sampleCount) : CleanPages{};
      st.cleanCheckUs += hw.nowUs() - start;
      return cleanEligibility(mode, mapAttr, skipPolicy, attrs);
    };
    CleanReason reason = CleanReason::eligible;
    if (cfg.forceFullClean || forceWholeBacking) reason = CleanReason::forced;
    else if (!producerComplete) reason = CleanReason::handoff;
    if (reason == CleanReason::eligible) {
      if (epoch.initialized) {
        // Static IOSurface cache mode alone does not detect live pmap pp_attr downgrades
        // (e.g. from another holder mapping the backing copyback). Spot-check a bounded
        // rotating sample of live page attributes on every steady-state flip; any mismatch
        // resets the epoch and falls back to a full clean.
        mode = hw.surfaceCacheMode(slot.cookie);
        mapAttr = readMapAttr();
        reason = cleanMetadataEligibility(mode, mapAttr, skipPolicy);
        if (reason == CleanReason::eligible) reason = verifySample();
      } else {
        reason = verify();
      }
    } else if (reportMap) {
      verify();
    }
    const auto clean = [&](bool wholeBacking) {
      const uint64_t start = hw.nowUs();
      bool ok = true;
      if (wholeBacking || forceWholeBacking) {
        ok = hw.surfaceCleanPhysical(ptes, 0, backingLen);
      } else {
        ok = hw.surfaceCleanPhysical(ptes, cleanOff, cleanBytes);
        if (ok && metaBytes) ok = hw.surfaceCleanPhysical(ptes, metaOff, metaBytes);
      }
      st.cleanUs += hw.nowUs() - start;
      if (ok) {
        ++st.cleans;
        if (forceWholeBacking) ++st.cursorFullCleans;
      }
      else ++st.cleanFailures;
      return ok;
    };
    const auto result = epoch.prepare(reason, clean, verify, [&] { hw.barrier(); });
    if (result.reason != CleanReason::eligible) ++st.cleanReasons[unsigned(result.reason)];
    if (reportMap)
      hw.note("clean map %llu: span %u off %u row %u mode %#x map %#x policy %u WC/other/unknown %u/%u/%u init %u reason %s",
              static_cast<unsigned long long>(st.maps), unsigned(backingLen), unsigned(r.offset), unsigned(r.rowBytes), mode,
              mapAttr, skipPolicy, attrs.wc, attrs.other, attrs.unknown, result.action == CleanEpoch::Action::initialized,
              cleanReasonName(result.reason));
    return result.action;
  }

  struct SmmuIo {
    Hw &hw;
    uint32_t rd(uint32_t off) { return hw.smmuRd(off); }
    void wr(uint32_t off, uint32_t v) { hw.smmuWr(off, v); }
    void delayUs(uint32_t us) { hw.delayUs(us); }
  };
  static const char *routeName(Route r)
  {
    return r == Route::bankOff ? "bank-off" : r == Route::bankOn ? "bank-on" : r == Route::bypass ? "bypass" : r == Route::none ? "none"
           : r == Route::unread ? "unread" : r == Route::fault ? "fault" : r == Route::bankUnread ? "bank unread" : "other";
  }
};

}  // namespace flip
}  // namespace pianodpu
