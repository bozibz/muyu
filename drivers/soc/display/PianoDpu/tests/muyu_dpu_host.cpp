// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adversarial host tests for SM8635 (muyu) PianoDpu: clock gate, DPU 10.x CTL_LAYER staging,
// SMMU stream 0x1c00 identity/window tables, 60 Hz & 120 Hz hardware VSync, cleanSkip, and safety reverts.
#include <assert.h>
#include <functional>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include <vector>

#include "DpuAhbVote.h"
#include "DpuFlip.h"
#include "DpuModeSwitch.h"
#include "DpuNightShift.h"
#include "DpuPanel.h"
#include "DpuPcc.h"
#include "DpuRefresh.h"
#include "DpuSurvey.h"
#include "SurfacePixels.h"

using namespace pianodpu;

namespace pianodpu::smmu {
static uint64_t gDramBase = 0x80000000ull;
static uint64_t gDramEnd = 0x380000000ull;  // 12 GiB upper bound
bool managedPage(uint64_t pa) { return !(pa & 0xfffu) && pa >= gDramBase && pa < gDramEnd; }
uint64_t dramEnd() { return gDramEnd; }
}  // namespace pianodpu::smmu

static int gFailures = 0;
#define CHECK(cond)                                                                         \
  do {                                                                                      \
    if (!(cond)) {                                                                          \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
      ++gFailures;                                                                          \
    }                                                                                       \
  } while (0)

struct FakeGccLock {
  bool locked = false;
  bool fail = false;
  bool take(unsigned *tries) {
    *tries = 1;
    if (fail) return false;
    assert(!locked);
    locked = true;
    return true;
  }
  void give() {
    assert(locked);
    locked = false;
  }
};

// Bounded MMIO model of SM8635 MDSS/DPU 10.x + DISPCC + GCC + apps_smmu.
struct Sm8635Model {
  std::unordered_map<uint64_t, uint32_t> mmio;
  std::unordered_map<uint32_t, uint32_t> smmu;
  uint64_t nowUsVal = 1000;
  uint32_t framePeriodUs = 16667;  // 60 Hz default!
  uint64_t nextFrameUs = 16667;
  uint32_t frameCount = 100;
  uint32_t topIntrEn = 0;
  uint32_t topIntrStatus = 0;
  uint32_t ctl0Flush = 0;
  bool stuckFlush = false;
  bool deadIrq = false;
  bool irqAttached = false;
  bool irqDead = false;
  uint32_t missRun = 0;
  uint32_t totalMisses = 0;
  uint64_t irqCountVal = 0;
  uint64_t vsyncSeq = 0;
  uint64_t vsyncAbs = 0;
  uint32_t stickyBits = 0;
  bool vsyncPendingWake = false;
  std::vector<uint64_t> tableBuf;
  uint64_t allocTableBytes = 0;
  uint64_t tablePa = 0x100000000ull;
  uint64_t guardPa = 0x100200000ull;
  bool allWc = true;
  unsigned fullChecks = 0, spotChecks = 0, cacheModeChecks = 0;
  uint32_t surfMode = flip::kSurfaceWriteCombined;
  uint64_t physCleanCalls = 0;
  uint64_t aliasCleanCalls = 0;
  uint64_t lastAliasCleanOffset = UINT64_MAX, lastAliasCleanBytes = 0;
  bool quiet = true;
  unsigned faultHeaders = 0;
  char faultHeader[256] = {};
  std::string lastCadenceCleanLine;
  unsigned rearmDeferredLines = 0;
  unsigned rearmIgnoredLines = 0;
  unsigned pipeDeferredLines = 0;
  unsigned revertMismatchLines = 0;
  unsigned vigWrites = 0;
  unsigned dma1Writes = 0;
  unsigned dma2Writes = 0;
  unsigned ubwcErrClears = 0;
  std::unordered_map<uint64_t, uint32_t> readOverrides;
  std::vector<std::string> ubwcFaultLines;
  std::function<bool()> onVsyncIrq;

  static constexpr uint32_t kCbOff = 128 * 4096 + 3 * 4096;  // pages=128, bank=3

  Sm8635Model() {
    // GCC & DISPCC clocks: hardware-gated AHB + running HF AXI + powered MDSS GDSC + running clocks
    mmio[kGcc + kGccDispAhb] = 0x88000003u;
    mmio[kGcc + kGccDispHfAxi] = 0x08200001u;
    mmio[kDispCc + kCcMdssGdsc] = 0x80000000u;
    mmio[kDispCc + kCcAhb] = 0x00000001u;
    mmio[kDispCc + kCcNonGdscAhb] = 0x00000001u;
    mmio[kDispCc + kCcMdp] = 0x00000001u;
    mmio[kDispCc + kCcVsync] = 0x00000001u;
    mmio[kDispCc + kCcPclk0] = 0x00000001u;
    mmio[kDispCc + kCcPclk1] = 0x00000001u;
    mmio[kDispCc + kCcByte0] = 0x00000001u;
    mmio[kDispCc + kCcByte1] = 0x00000001u;
    mmio[kDispCc + kCcEsc0] = 0x00000001u;
    mmio[kDispCc + kCcMdpRcg] = 0x00000000u;
    mmio[kDispCc + kCcMdpRcg + 4] = 0x00000505u;

    // MDSS 10.x (SM8635 cliffs)
    mmio[kMdss + kMdssHwVersion] = 0xa0020000u;
    mmio[kMdss + kMdssIntrStatus] = 0u;

    // DMA0 (left half 1600x2136 @ 0,0) and DMA1 (right half 1600x2136 @ 1600,0) scanning kSplash
    // Linear 32-bit BGRA, 8-8-8-8, opaque (SRCC3_EN = 0), stride = 12800
    const uint32_t bgraFmt = (3u << 0) | (3u << 2) | (3u << 4) | (3u << 6) | (3u << 9) | (3u << 12) | (1u << 17);
    const uint32_t bgraUnpack = (1u << 0) | (0u << 8) | (2u << 16) | (3u << 24);  // B, G, R, A
    const uint64_t dma0 = kMdp + kPipes[2].base;
    const uint64_t dma1 = kMdp + kPipes[3].base;
    mmio[dma0 + kSrcSize] = (kPanelHeight << 16) | (kPanelWidth / 2);
    mmio[dma0 + kOutSize] = (kPanelHeight << 16) | (kPanelWidth / 2);
    mmio[dma0 + kSrc0Addr] = uint32_t(kSplash);
    mmio[dma0 + kYStride0] = kSplashStride;
    mmio[dma0 + kSrcFormat] = bgraFmt;
    mmio[dma0 + kUnpack] = bgraUnpack;
    mmio[dma1 + kSrcSize] = (kPanelHeight << 16) | (kPanelWidth / 2);
    mmio[dma1 + kOutSize] = (kPanelHeight << 16) | (kPanelWidth / 2);
    mmio[dma1 + kSrc0Addr] = uint32_t(kSplash + (kPanelWidth / 2) * 4);
    mmio[dma1 + kYStride0] = kSplashStride;
    mmio[dma1 + kSrcFormat] = bgraFmt;
    mmio[dma1 + kUnpack] = bgraUnpack;

    // CTL0: video mode, INTF1+INTF2 active (0x6), DPU 10.x CTL_LAYER(0) stages DMA0 stage 1, CTL_LAYER(1) stages DMA1 stage 1
    // Note CTL_LAYER_ACTIVE (0x130) and CTL_PIPE_ACTIVE (0x12c) are 0 on SM8635 DPU 10.x!
    const uint64_t ctl0 = kMdp + kCtlBase;
    mmio[ctl0 + kCtlTop] = 0xf0000000u;  // video mode, group 15
    mmio[ctl0 + kCtlIntfActive] = 0x6u;  // INTF1 + INTF2
    mmio[ctl0 + kCtlIntfMaster] = 0x2u;  // INTF1 master
    mmio[ctl0 + kCtlFetchActive] = (1u << 0) | (1u << 1);  // DMA0 + DMA1
    mmio[ctl0 + kCtlLayerBase + 0] = 1u << 18;  // DMA0 rect0 at stage 1 on LM0
    mmio[ctl0 + kCtlLayerBase + 4] = 1u << 21;  // DMA1 rect0 at stage 1 on LM1
    mmio[ctl0 + kCtlDscActive] = 0x3u;
    mmio[ctl0 + kCtlLayerActive] = 0u;
    mmio[ctl0 + kCtlPipeActive] = 0u;

    // LM0 / LM1 outputs
    mmio[kMdp + kLmBase + kLmOutSize] = (kPanelHeight << 16) | (kPanelWidth / 2);
    mmio[kMdp + kLmBase + kLmStride + kLmOutSize] = (kPanelHeight << 16) | (kPanelWidth / 2);
    mmio[kMdp + kLmBase + kLmStride + kLmOpMode] = 1u << 31;

    // INTF1 / INTF2 enabled with frame counters
    for (unsigned i = 1; i <= 2; ++i) {
      const uint64_t ib = kMdp + kIntfBase + kIntfStride * i;
      mmio[ib + kIntfEn] = 1u;
      mmio[ib + kIntfStatus] = 1u;
      mmio[ib + kIntfCountEn] = 3u;
      mmio[ib + kIntfHsyncCtl] = (1000u << 16) | 16u;
      mmio[ib + kIntfVsyncPeriod] = 2310u * 1000u;
    }

    // apps_smmu: 127 groups, 64 banks, 128 pages (NUMPAGENDXB=6 -> 1<<7=128)
    smmu[0x000] = 0x00200000u;
    smmu[0x020] = 0x6000007fu;  // S1TS, S2TS, 127 groups
    smmu[0x024] = (6u << 28) | 64u;
    smmu[0x028] = (1u << 12) | (2u << 4);  // 4K AArch64, 40-bit OAS
    // Group 7: SMR valid, id=0x1c00, mask=0x2 -> S2CR translate bank 3
    smmu[0x800 + 4 * 7] = 0x80000000u | (0x2u << 16) | kStreamDpu;
    smmu[0xc00 + 4 * 7] = 3u;
    // Unrelated group 2: SM8750 0x800 should NOT match on SM8635!
    smmu[0x800 + 4 * 2] = 0x80000000u | (0x2u << 16) | 0x800u;
    smmu[0xc00 + 4 * 2] = 9u;
    // Bank 3: stage 1 + stage 2 bypass, VA64, SCTLR.M = 0 (bankOff)
    smmu[0x1000 + 4 * 3] = 1u << 16;
    smmu[0x1800 + 4 * 3] = 1u;
    smmu[kCbOff + smmu::kSctlr] = 0x000000e0u;
  }

  void checkBounds(uint64_t pa) const {
    const bool ok =
        (pa >= kMdss && pa <= kMdp + kMdpBytes - 4) ||
        (pa >= kDsi[0] && pa < kDsi[0] + kDsiBytes) || (pa >= kDsi[1] && pa < kDsi[1] + kDsiBytes) ||
        (pa >= kDsiPhy[0] && pa < kDsiPhy[0] + 0xa00) || (pa >= kDsiPhy[1] && pa < kDsiPhy[1] + 0xa00) ||
        (pa >= kDsiPll[0] && pa < kDsiPll[0] + kDsiPllBytes) || (pa >= kDsiPll[1] && pa < kDsiPll[1] + kDsiPllBytes) ||
        (pa >= kDispCc && pa < kDispCc + 0x20000) || (pa >= kGcc && pa < kGcc + 0x100000);
    CHECK(ok);
  }

  void advanceTo(uint64_t targetUs) {
    while (nextFrameUs <= targetUs) {
      nowUsVal = nextFrameUs;
      ++frameCount;
      topIntrStatus |= flip::kVsyncIntf1;
      if (!stuckFlush && ctl0Flush) ctl0Flush = 0;
      if (irqAttached && !deadIrq && (topIntrEn & flip::kVsyncIntf1)) {
        const uint32_t bits = flip::serviceIrq(
            [&](uint64_t pa) { return rd(pa); },
            [&](uint64_t pa, uint32_t v) { wr(pa, v); });
        if (bits) {
          ++irqCountVal;
          stickyBits |= bits;
          if (bits & flip::kVsyncIntf1) {
            ++vsyncSeq;
            vsyncAbs = nowUsVal * 24;
            vsyncPendingWake = true;
            if (onVsyncIrq && onVsyncIrq()) topIntrEn &= ~flip::kVsyncIntf1;
          }
        }
      }
      nextFrameUs += framePeriodUs;
    }
    if (targetUs > nowUsVal) nowUsVal = targetUs;
  }

  uint32_t rd(uint64_t pa) {
    checkBounds(pa);
    auto ov = readOverrides.find(pa);
    if (ov != readOverrides.end()) return ov->second;
    if (pa == kMdss + kMdssIntrStatus) return (topIntrStatus & topIntrEn) ? flip::kMdssIntrMdp : 0u;
    if (pa == kMdp + kTopIntrEn) return topIntrEn;
    if (pa == kMdp + kTopIntrStatus) return topIntrStatus;
    if (pa == kMdp + kCtlBase + kCtlFlush) return ctl0Flush;
    if (pa == slices::intfReg(1, kIntfLineCount) || pa == slices::intfReg(2, kIntfLineCount)) {
      const uint32_t dsiTotal = mmio[slices::dsiReg(0, kDsiTotal)];
      const uint32_t vt = dsiTotal ? ((dsiTotal >> 16) + 1u) : 2310u;
      if (!framePeriodUs) return 0u;
      const uint64_t rem = nextFrameUs > nowUsVal ? (nextFrameUs - nowUsVal) : 0;
      const uint64_t elapsed = framePeriodUs > rem ? (framePeriodUs - rem) : 0;
      return uint32_t((elapsed * vt) / framePeriodUs) % vt;
    }
    if (pa == kMdp + kIntfBase + kIntfStride + kIntfFrameCount ||
        pa == kMdp + kIntfBase + 2 * kIntfStride + kIntfFrameCount)
      return frameCount;
    auto it = mmio.find(pa);
    return it == mmio.end() ? 0u : it->second;
  }
  void wr(uint64_t pa, uint32_t v) {
    checkBounds(pa);
    if (pa == kMdp + kTopIntrEn) { topIntrEn = v; return; }
    if (pa == kMdp + flip::kTopIntrClear) { topIntrStatus &= ~v; return; }
    if (pa == kMdp + kCtlBase + kCtlFlush) { ctl0Flush |= v; return; }
    for (unsigned i = 0; i < kPipeCount; ++i) {
      if (pa == kMdp + kPipes[i].base + kUbwcError) {
        if (v & flip::kUbwcErrorClear) {
          if (kPipes[i].vig) ++ubwcErrClears;
          mmio[pa] = 0u;
        }
        return;
      }
      if (kPipes[i].vig && pa >= kMdp + kPipes[i].base && pa < kMdp + kPipes[i].base + 0x344u) {
        ++vigWrites;
      }
      if (i == 3u && pa >= kMdp + kPipes[i].base && pa < kMdp + kPipes[i].base + 0x344u) {
        ++dma1Writes;
      }
      if (i == 4u && pa >= kMdp + kPipes[i].base && pa < kMdp + kPipes[i].base + 0x344u) {
        ++dma2Writes;
      }
    }
    mmio[pa] = v;
  }
  void barrier() {}

  uint32_t smmuRd(uint32_t off) {
    CHECK(off < kSmmuBytes && !(off & 3u));
    auto it = smmu.find(off);
    return it == smmu.end() ? 0u : it->second;
  }
  void smmuWr(uint32_t off, uint32_t v) {
    CHECK(off >= kCbOff && off < kCbOff + 0x1000 && !(off & 3u));
    if (off == kCbOff + smmu::kFsr) {
      smmu[off] &= ~v;
      return;
    }
    if (off == kCbOff + smmu::kTlbiAll || off == kCbOff + smmu::kTlbSync) {
      CHECK(v != 0);
      return;
    }
    smmu[off] = v;
  }

  uint64_t nowUs() const { return nowUsVal; }
  void delayUs(uint32_t us) { advanceTo(nowUsVal + us); }
  void sleepMs(uint32_t ms) { advanceTo(nowUsVal + uint64_t(ms) * 1000); }

  template <class Fn>
  void withIntrLock(Fn &&fn) { fn(); }
  uint64_t lastVsyncAbs() const { return vsyncAbs; }
  uint64_t lastVsyncSeq() const { return vsyncSeq; }
  void attachIrq() { irqAttached = true; }
  bool irqLive() const { return irqAttached && !irqDead; }
  void irqMiss() {
    ++totalMisses;
    if (++missRun >= 3) irqDead = true;
  }
  void irqDelivered() { missRun = 0; }
  uint64_t irqCount() const { return irqCountVal; }
  uint32_t takeIrqBits() { uint32_t b = stickyBits; stickyBits = 0; return b; }
  void vsyncArm() { vsyncPendingWake = false; }
  bool waitVsync(uint32_t us) {
    if (!irqLive()) {
      advanceTo(nowUsVal + 1000);
      return false;
    }
    if (vsyncPendingWake) {
      vsyncPendingWake = false;
      return true;
    }
    const uint64_t deadline = nowUsVal + us;
    if (nextFrameUs <= deadline && !deadIrq && (topIntrEn & flip::kVsyncIntf1)) {
      advanceTo(nextFrameUs);
      if (vsyncPendingWake) {
        vsyncPendingWake = false;
        return true;
      }
    }
    advanceTo(deadline);
    return false;
  }

  void clean(const void *, size_t) {}
  bool allocTables(uint64_t **cpu, uint64_t *pa, uint64_t bytes = smmu::kBaseTableBytes) {
    allocTableBytes = bytes;
    tableBuf.assign(size_t(bytes / sizeof(uint64_t)), 0);
    *cpu = tableBuf.data();
    *pa = tablePa;
    return true;
  }
  bool allocGuard(uint64_t *pa) {
    *pa = guardPa;
    return true;
  }
  uint64_t surfaceLength(const PianoDpuFlipRequest &r) {
    uint64_t len = r.offset + r.height * r.rowBytes;
    if (r.flags & kPianoDpuFlipFlagUbwc4) {
      const uint64_t dataBytes = flip::alignUp64(r.rowBytes * flip::alignUp64(r.height, 16), 4096);
      const uint64_t metaBytes = flip::alignUp64(uint64_t(r.metaRowBytes) * flip::alignUp64((r.height + 3) / 4, 16), 4096);
      const uint64_t dEnd = r.offset + dataBytes;
      const uint64_t mEnd = r.metaOffset + metaBytes;
      len = dEnd > mEnd ? dEnd : mEnd;
    }
    return len;
  }
  bool surfaceMap(const PianoDpuFlipRequest &r, uint64_t *pages, unsigned max, unsigned *count, void **cookie, const char **why) {
    const uint64_t bytes = surfaceLength(r);
    const unsigned n = unsigned((bytes + 4095) / 4096);
    if (n > max) { *why = "too big"; return false; }
    static uint64_t nextSlot = 0;
    const uint64_t base = 0x120000000ull + (nextSlot++ % 16) * 0x2000000ull;
    for (unsigned i = 0; i < n; ++i) pages[i] = base + uint64_t(i) * 4096;
    *count = n;
    *cookie = r.surface;
    return true;
  }
  void useVigSplash() {
    const uint32_t bgraFmt = (3u << 0) | (3u << 2) | (3u << 4) | (3u << 6) | (3u << 9) | (3u << 12) | (1u << 17);
    const uint32_t bgraUnpack = (1u << 0) | (0u << 8) | (2u << 16) | (3u << 24);
    const uint64_t vig0 = kMdp + kPipes[0].base, vig1 = kMdp + kPipes[1].base;
    const uint64_t dma0 = kMdp + kPipes[2].base, dma1 = kMdp + kPipes[3].base;
    for (uint64_t b : {dma0, dma1}) {
      mmio[b + kSrcSize] = mmio[b + kOutSize] = mmio[b + kSrc0Addr] = mmio[b + kYStride0] = mmio[b + kSrcFormat] = mmio[b + kUnpack] = 0u;
    }
    mmio[vig0 + kSrcSize] = (kPanelHeight << 16) | (kPanelWidth / 2);
    mmio[vig0 + kOutSize] = (kPanelHeight << 16) | (kPanelWidth / 2);
    mmio[vig0 + kSrc0Addr] = uint32_t(kSplash);
    mmio[vig0 + kYStride0] = kSplashStride;
    mmio[vig0 + kSrcFormat] = bgraFmt;
    mmio[vig0 + kUnpack] = bgraUnpack;
    mmio[vig0 + kOpMode] = 0x80000000u;
    mmio[vig0 + kFetchConfig] = 0x87u;
    mmio[vig0 + kUbwcStatic] = 0xc0000101u;
    mmio[vig1 + kSrcSize] = (kPanelHeight << 16) | (kPanelWidth / 2);
    mmio[vig1 + kOutSize] = (kPanelHeight << 16) | (kPanelWidth / 2);
    mmio[vig1 + kSrc0Addr] = uint32_t(kSplash + (kPanelWidth / 2) * 4);
    mmio[vig1 + kYStride0] = kSplashStride;
    mmio[vig1 + kSrcFormat] = bgraFmt;
    mmio[vig1 + kUnpack] = bgraUnpack;
    mmio[vig1 + kOpMode] = 0x80000000u;
    mmio[vig1 + kFetchConfig] = 0x87u;
    mmio[vig1 + kUbwcStatic] = 0xc0000101u;
    const uint64_t ctl0 = kMdp + kCtlBase;
    mmio[ctl0 + kCtlFetchActive] = (1u << 16) | (1u << 17);  // VIG0 + VIG1
    mmio[ctl0 + kCtlLayerBase + 0] = 1u << 0;  // VIG0 rect0 at stage 1 on LM0
    mmio[ctl0 + kCtlLayerBase + 4] = 1u << 3;  // VIG1 rect0 at stage 1 on LM1
  }
  bool surfaceClean(void *, uint64_t offset, uint64_t bytes) {
    ++aliasCleanCalls;
    lastAliasCleanOffset = offset;
    lastAliasCleanBytes = bytes;
    return true;
  }
  uint32_t surfMapAttr = 0;
  uint32_t surfaceCacheMode(void *) { ++cacheModeChecks; return surfMode; }
  uint32_t surfaceMapCacheAttribute(void *) { return surfMapAttr; }
  flip::CleanPages surfaceAttributes(const uint64_t *, unsigned count) {
    if (count > flip::kCleanSpotCheckPages) ++fullChecks;
    else ++spotChecks;
    return allWc ? flip::CleanPages{count, 0, 0} : flip::CleanPages{0, count, 0};
  }
  bool surfaceCleanPhysical(const uint64_t *, uint64_t, uint64_t) { ++physCleanCalls; return true; }
  void surfaceRelease(void *) {}
  bool testBuffer(uint64_t *pages, unsigned max, unsigned *count, void **cookie) {
    PianoDpuFlipRequest r{};
    r.surface = reinterpret_cast<void *>(0x42);
    r.height = kPanelHeight;
    r.rowBytes = kSplashStride;
    const char *why = nullptr;
    return surfaceMap(r, pages, max, count, cookie, &why);
  }
  void note(const char *fmt, ...) {
    if (strstr(fmt, "cursor rearm deferred while active")) ++rearmDeferredLines;
    if (strstr(fmt, "cursor rearm ignored")) ++rearmIgnoredLines;
    if (strstr(fmt, "cursor pipe change deferred")) ++pipeDeferredLines;
    if (strstr(fmt, "revert mismatch:")) ++revertMismatchLines;
    if (strstr(fmt, "cursor fault %s top=")) {
      ++faultHeaders;
      va_list args;
      va_start(args, fmt);
      vsnprintf(faultHeader, sizeof(faultHeader), fmt, args);
      va_end(args);
    }
    va_list ap;
    va_start(ap, fmt);
    if (strstr(fmt, "clean-skip=")) {
      char line[512] = {};
      va_list copy;
      va_copy(copy, ap);
      vsnprintf(line, sizeof(line), fmt, copy);
      va_end(copy);
      lastCadenceCleanLine = line;
    }
    if (strstr(fmt, "UBWC fault")) {
      char line[512] = {};
      va_list copy;
      va_copy(copy, ap);
      vsnprintf(line, sizeof(line), fmt, copy);
      va_end(copy);
      ubwcFaultLines.emplace_back(line);
    }
    if (quiet) { va_end(ap); return; }
    printf("PianoDpu: ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
  }
};

static void testClockGateAndAhbVote() {
  Sm8635Model m;
  unsigned loads = 0;
  // Without hwGatedAhb, 0x88000003 blocks DISPCC/MDSS loads
  ClockGate g0 = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &loads, false);
  CHECK(!g0.readable && loads == 2);
  // With piano-dpu-ahb-vote=1, no store needed when CLK_ENABLE already set, gate passes
  FakeGccLock lock;
  unsigned stores = 0;
  AhbVote v1 = ahbVote(1, [&](uint64_t pa) { return m.rd(pa); },
                       [&](uint64_t pa, uint32_t val) { ++stores; m.wr(pa, val); },
                       [&](unsigned us) { m.delayUs(us); }, lock);
  CHECK(v1.on && !v1.wrote && stores == 0);
  loads = 0;
  ClockGate g1 = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &loads, true);
  CHECK(g1.readable && g1.gccDispAxi == 0x08200001u && g1.gdsc == 0x80000000u);
  // GDSC off blocks MDSS reads
  m.mmio[kDispCc + kCcMdssGdsc] = 0u;
  ClockGate g2 = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &loads, true);
  CHECK(!g2.readable);
}

static void testDpu10xStagingAndSurvey() {
  Sm8635Model m;
  Survey s;
  s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
  CHECK(s.clocks.readable);
  surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
  const Path p = viewPath(s);
  CHECK(p.ctl == 0 && p.ctlCount == 1 && p.dualDsi);
  CHECK(p.splashPipes == ((1u << 2) | (1u << 3)));  // DMA0 + DMA1
  CHECK(p.splashRects == 2 && p.flippable && p.stagedOk);
  CHECK(p.view.lms == 0x3u);
  CHECK(flipFlushMask(p.splashPipes) == ((1u << 11) | (1u << 12)));

  // Test stage 8 crossing CTL_LAYER_EXT for VIG0, VIG1, DMA0, DMA1 + rect1 in EXT2/EXT3/EXT4 + DMA2/3/4
  CtlRegs c{};
  c.layerExt[0] = 0x1u | 0x4u | 0x10000u | 0x40000u;  // stage 8 (low 3 bits = 0, ext bit = 1) for VIG0, VIG1, DMA0, DMA1
  CHECK(ctlPipeStage(c, 0, 0, 0) == 8);  // VIG0
  CHECK(ctlPipeStage(c, 0, 1, 0) == 8);  // VIG1
  CHECK(ctlPipeStage(c, 0, 2, 0) == 8);  // DMA0
  CHECK(ctlPipeStage(c, 0, 3, 0) == 8);  // DMA1
  c.layerExt2[1] = (2u << 0) | (3u << 4) | (4u << 8) | (5u << 12) | (6u << 16) | (7u << 20);
  CHECK(ctlPipeStage(c, 1, 4, 0) == 2);  // DMA2 rect0
  CHECK(ctlPipeStage(c, 1, 5, 0) == 3);  // DMA3 rect0
  CHECK(ctlPipeStage(c, 1, 2, 1) == 4);  // DMA0 rect1
  CHECK(ctlPipeStage(c, 1, 3, 1) == 5);  // DMA1 rect1
  CHECK(ctlPipeStage(c, 1, 4, 1) == 6);  // DMA2 rect1
  CHECK(ctlPipeStage(c, 1, 5, 1) == 7);  // DMA3 rect1
  c.layerExt3[2] = (2u << 0) | (3u << 4);
  CHECK(ctlPipeStage(c, 2, 0, 1) == 2);  // VIG0 rect1
  CHECK(ctlPipeStage(c, 2, 1, 1) == 3);  // VIG1 rect1
  c.layerExt4[3] = (2u << 0) | (5u << 8);
  CHECK(ctlPipeStage(c, 3, 6, 0) == 2);  // DMA4 rect0
  CHECK(ctlPipeStage(c, 3, 6, 1) == 5);  // DMA4 rect1

  // The cursor programming helper must encode exactly the stage bits decoded above.
  uint32_t encodedLayer = 0, encodedExt = 0, encodedExt2 = 0, encodedExt4 = 0;
  flip::setCtlDmaStage(encodedLayer, encodedExt, encodedExt2, encodedExt4, 0, 9);
  c = {};
  c.layer[0] = encodedLayer;
  c.layerExt[0] = encodedExt;
  CHECK(ctlPipeStage(c, 0, 2, 0) == 9);
  encodedLayer = encodedExt = encodedExt2 = encodedExt4 = 0;
  flip::setCtlDmaStage(encodedLayer, encodedExt, encodedExt2, encodedExt4, 1, 15);
  c = {};
  c.layer[1] = encodedLayer;
  c.layerExt[1] = encodedExt;
  CHECK(ctlPipeStage(c, 1, 3, 0) == 15);
  CHECK(flip::kCtlFlushSelfBit == (1u << 17));

  // Negative test: unstaged splash pipe must fail flipPath()
  s.ctls[0].layer[1] = 0;  // unstage DMA1 from LM1
  const flip::FlipPath bad = flip::flipPath(s, 0);
  CHECK(!bad.ok);
}

static void testSmmu0x1c00AndFlips(uint32_t periodUs) {
  Sm8635Model m;
  m.framePeriodUs = periodUs;
  Survey s;
  s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
  surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
  SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });
  CHECK(!sm.error && sm.count == 1 && sm.found[0].group == 7);
  CHECK(route(sm) == Route::bankOff);

  flip::Flipper<Sm8635Model> f(m);
  std::vector<uint64_t> pageBuf(smmu::kSlotPages);
  f.pages = pageBuf.data();
  f.cfg.level = 4;
  f.cfg.cleanSkip = true;
  f.cfg.irq = true;
  CHECK(f.ladder(s, sm, false));
  CHECK(f.state == flip::State::ready);
  CHECK(f.rawLatch);
  CHECK(m.irqLive() && m.totalMisses == 0);
  CHECK(!f.scaleReady);  // SM8635 has 2 VIG pipes (no 4-VIG QSEED4)
  CHECK(m.mmio.find(kMdss + kMdssUbwcStatic) == m.mmio.end());
  CHECK(m.mmio.find(kMdss + kMdssUbwcCtrl2) == m.mmio.end());
  CHECK(m.mmio.find(kMdss + kMdssUbwcPredMode) == m.mmio.end());

  // 20 consecutive zero-copy flips across 3 IOSurfaces
  int surfObjs[3] = {1, 2, 3};
  int memObjs[3] = {11, 12, 13};
  const auto show = [&](unsigned i) {
    PianoDpuFlipRequest req{};
    req.size = sizeof(req);
    req.version = kPianoDpuFlipVersion;
    req.surface = &surfObjs[i % 3];
    req.memory = &memObjs[i % 3];
    req.offset = 0;
    req.rowBytes = kSplashStride;
    req.width = kPanelWidth;
    req.height = kPanelHeight;
    req.format = flip::kFourccBgra;
    req.planes = 1;
    const uint32_t res = f.request(req, true);
    CHECK(res == kPianoDpuFlipShown && req.latched == 1 && req.latchSeq > 0 && req.latchTimeAbs > 0);
  };
  for (unsigned i = 0; i < 20; ++i) show(i);
  CHECK(m.irqLive() && m.totalMisses == 0);
  CHECK(f.st.flips == 20 && f.st.maps == 3 && f.st.cleanInits == 3 && f.st.cleanSkips == 17);
  CHECK(m.physCleanCalls == 3);  // only once per new WC backing!
  // Initial bind performs pre-clean verify() + post-clean TOCTOU verify() (2 full walks per slot);
  // steady-state flips perform O(1) live pmap spot-checks (no blind trust in static cache mode).
  CHECK(m.fullChecks == 6 && m.spotChecks == 17 && m.cacheModeChecks == 23);

  // Steady-state live spot-check immediately detects a pmap attribute downgrade (no blind trust).
  m.allWc = false;
  show(20);
  CHECK(m.fullChecks == 6 && m.spotChecks == 18 && m.physCleanCalls == 4 && f.st.cleanFull == 1);
  CHECK(f.st.cleanReasons[unsigned(flip::CleanReason::attributes)] == 1);
  m.allWc = true;
  show(21);
  show(20);
  // surf[0] was cleared by spot-check fallback (re-inits with 2 full walks); surf[2] stayed initialized (spot-check).
  CHECK(m.fullChecks == 8 && m.spotChecks == 19 && m.physCleanCalls == 5 && f.st.cleanInits == 4 && f.st.cleanSkips == 18);
  f.invalidateCleanEpochs();
  show(22);
  CHECK(m.fullChecks == 10 && m.physCleanCalls == 6 && f.st.cleanInits == 5);

  // VblankGate: verify idle countdown turns off kVsyncIntf1
  f.vblankKeepFrames = 2;
  CHECK(f.vblank.activity(2));
  CHECK(!f.vblank.onVsyncIrq());
  CHECK(f.vblank.onVsyncIrq());
  CHECK(!f.vblank.enabled);

  f.cfg.cursorDiagnostics = true;
  // Inject SMMU fault on watch() -> verify clean revert back to kSplash and SMMU restored
  m.smmu[Sm8635Model::kCbOff + smmu::kFsr] = 0x2u;
  f.watch();
  CHECK(m.faultHeaders == 1 && strstr(m.faultHeader, "fsr=0x2"));
  CHECK(f.state == flip::State::failed);
  CHECK(!f.smmuOn);
  CHECK((m.smmuRd(Sm8635Model::kCbOff + smmu::kSctlr) & smmu::kSctlrM) == 0);
  CHECK(m.mmio[kMdp + kPipes[2].base + kSrc0Addr] == uint32_t(kSplash));
  CHECK(m.mmio[kMdp + kPipes[3].base + kSrc0Addr] == uint32_t(kSplash + (kPanelWidth / 2) * 4));
}

static void testUnderrunAndDeadIrqFallback() {
  // Raw INTF1, IRQ-cleared INTF2, and stuck flush, all after normal log quota.
  for (unsigned mode = 0; mode < 3; ++mode) {
    Sm8635Model m;
    Survey s;
    s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
    surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
    SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });
    flip::Flipper<Sm8635Model> f(m);
    std::vector<uint64_t> pageBuf(smmu::kSlotPages);
    f.pages = pageBuf.data();
    f.cfg.level = 4;
    CHECK(f.ladder(s, sm, false));
    f.cfg.cursorDiagnostics = true;
    f.cursorDiagnosticLines = 16;
    if (!mode) m.topIntrStatus |= 1u << 26;
    else if (mode == 1) m.stickyBits |= 1u << 28;
    else m.stuckFlush = true;
    int s0 = 1, s1 = 2, s2 = 3, m0 = 10;
    PianoDpuFlipRequest req{};
    req.size = sizeof(req);
    req.version = kPianoDpuFlipVersion;
    req.surface = &s0;
    req.memory = &m0;
    req.rowBytes = kSplashStride;
    req.width = kPanelWidth;
    req.height = kPanelHeight;
    req.format = flip::kFourccBgra;
    req.planes = 1;
    CHECK(f.request(req, true) == (mode == 2 ? kPianoDpuFlipLatch : kPianoDpuFlipShown));
    CHECK(m.faultHeaders == 1);
    CHECK(strstr(m.faultHeader, mode == 2 ? "timeout" : mode ? "intf1=0 intf2=1" : "intf1=1 intf2=0"));
    if (mode == 2) {
      // Non-fatal per-frame latch timeout keeps B1b ready and recovers via settle() once flush clears.
      CHECK(f.state == flip::State::ready && f.smmuOn && f.unlatched && f.st.latchTimeouts == 1 && f.slots.pending == 0);
      m.stuckFlush = false;
      m.ctl0Flush = 0;
      req.surface = &s1;
      CHECK(f.request(req, true) == kPianoDpuFlipShown && !f.unlatched && f.st.lateLatches == 1 && f.slots.shown == 1);
      continue;
    }
    CHECK(req.latched == 1 && (req.outFlags & kPianoDpuFlipOutTransientUnderrun));
    CHECK(f.state == flip::State::ready && f.smmuOn && f.slots.shown == 0 && f.slots.pending == -1);
    CHECK(f.st.transientUnderruns == 1 && f.consecutiveNonCursorUnderruns == 1);
    // 2nd consecutive underrun stays ready (kept latched); 3rd escalates to permanent revert.
    if (!mode) m.topIntrStatus |= 1u << 26;
    else m.stickyBits |= 1u << 28;
    req.surface = &s1;
    CHECK(f.request(req, true) == kPianoDpuFlipShown);
    CHECK(req.latched == 1 && (req.outFlags & kPianoDpuFlipOutTransientUnderrun));
    CHECK(f.state == flip::State::ready && f.st.transientUnderruns == 2 && f.consecutiveNonCursorUnderruns == 2);
    if (!mode) m.topIntrStatus |= 1u << 26;
    else m.stickyBits |= 1u << 28;
    req.surface = &s2;
    CHECK(f.request(req, true) == kPianoDpuFlipUnderrun);
    CHECK(f.state == flip::State::failed && !f.smmuOn);
  }
  // 2. Dead IRQ -> MissGuard falls back to polling cleanly without breaking flips
  {
    Sm8635Model m;
    m.framePeriodUs = 16667;
    Survey s;
    s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
    surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
    SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });
    flip::Flipper<Sm8635Model> f(m);
    std::vector<uint64_t> pageBuf(smmu::kSlotPages);
    f.pages = pageBuf.data();
    f.cfg.level = 4;
    f.cfg.latchMs = 120;
    CHECK(f.ladder(s, sm, false));
    m.deadIrq = true;
    int s0 = 1, s1 = 2, s2 = 3, m0 = 10;
    void *surfs[3] = {&s0, &s1, &s2};
    for (int i = 0; i < 3; ++i) {
      PianoDpuFlipRequest req{};
      req.size = sizeof(req);
      req.version = kPianoDpuFlipVersion;
      req.surface = surfs[i];
      req.memory = &m0;
      req.rowBytes = kSplashStride;
      req.width = kPanelWidth;
      req.height = kPanelHeight;
      req.format = flip::kFourccBgra;
      req.planes = 1;
      CHECK(f.request(req, true) == kPianoDpuFlipShown);
    }
    CHECK(!m.irqLive());
    CHECK(f.state == flip::State::ready);
  }
}

static void testHwCursorAndUbwc4() {
  // 1. VIG0+VIG1 real-hardware splash selects DMA0+DMA1 for HW cursor, handles x=1600 straddle,
  //    2-slot ping-pong, hide, revert, and UBWC4 2-plane programming + error auto-revert.
  Sm8635Model m;
  m.useVigSplash();
  m.framePeriodUs = 8333;
  Survey s;
  s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
  surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
  SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });

  flip::Flipper<Sm8635Model> f(m);
  std::vector<uint64_t> pageBuf(smmu::kSlotPages);
  f.pages = pageBuf.data();
  f.cfg.level = 4;
  f.cfg.cursorEnabled = true;
  f.cfg.ubwcEnabled = true;
  f.cfg.cursorWarmupUbwcFlips = 0;  // isolate register/split/revert tests from warmup gate
  CHECK(!f.cfg.cursorCopyQos);
  f.cfg.cursorCopyQos = true;
  for (auto off : f.qosOffsets) m.mmio[kMdp + kPipes[0].base + off] = off;
  f.cfg.cursorRewriteCtl = true;
  f.cfg.cursorFullClean = true;
  f.cfg.cursorDiagnostics = true;
  // Runtime sysctl values are consumed atomically at the transaction boundary.
  // Keep the model's live words in sync so the remainder of this test exercises
  // the same path as a booted kext with machdep controls enabled.
  f.cfg.runtimeControlsInitialized = true;
  f.cfg.cursorEnabledLive = 1;
  f.cfg.cursorCopyQosLive = 1;
  f.cfg.cursorRewriteCtlLive = 1;
  f.cfg.cursorFullCleanLive = 1;
  f.consumeRuntimeCursorControls();
  CHECK(f.cfg.cursorEnabled && f.cfg.cursorCopyQos && f.cfg.cursorRewriteCtl && f.cfg.cursorFullClean);
  f.cfg.cursorPipeLive = 1;
  f.cfg.cursorRearmPending = 1;
  f.consumeRuntimeCursorControls();
  f.consumeRuntimeCursorControls();
  CHECK(f.cfg.cursorPipePending == 1 && f.cfg.cursorPipe == 0);
  CHECK(f.cfg.cursorRearmPending == 0); // lab=0 clears pending rearm instead of looping every frame
  CHECK(m.rearmIgnoredLines == 1 && m.rearmDeferredLines == 0 && m.pipeDeferredLines == 1);
  f.cfg.cursorLab = true;
  f.cfg.cursorRearmPending = 1;
  f.state = flip::State::ready;
  f.revertComplete = false;
  f.consumeRuntimeCursorControls();
  f.consumeRuntimeCursorControls();
  CHECK(f.cfg.cursorRearmPending == 1 && m.rearmDeferredLines == 1); // deferred once while active
  f.state = flip::State::failed;
  f.revertComplete = true;
  f.consumeRuntimeCursorControls();
  CHECK(f.cfg.cursorRearmPending == 0); // lab rearm is accepted only after revert
  CHECK(f.ladder(s, sm, false));
  CHECK(f.path.cursorPlan.capable);
  CHECK(f.path.cursorPlan.pipe == 2);  // single DMA0 pipe for LM0+LM1 Source-Split pair
  CHECK(f.path.cursorPlan.mixer[0].lm == 0 && f.path.cursorPlan.mixer[1].lm == 1);
  CHECK(m.mmio[kMdss + kMdssUbwcStatic] == kMdssUbwcStaticVal);
  CHECK(m.mmio[kMdss + kMdssUbwcCtrl2] == kMdssUbwcCtrl2Val);
  CHECK(m.mmio[kMdss + kMdssUbwcPredMode] == kMdssUbwcPredModeVal);

  int base0 = 1, baseMem0 = 11, base1 = 2, baseMem1 = 12;
  int cur0 = 100, curMem0 = 110, cur1 = 101, curMem1 = 111, cur2 = 102, curMem2 = 112;

  // Cursor straddling x = 1600 (dstX=1580, srcW=64 -> left 20 px on DMA0/LM0, right 44 px on DMA1/LM1)
  PianoDpuFlipRequest req{};
  req.size = sizeof(req);
  req.version = kPianoDpuFlipVersion;
  req.surface = &base0;
  req.memory = &baseMem0;
  req.rowBytes = kSplashStride;
  req.width = kPanelWidth;
  req.height = kPanelHeight;
  req.format = flip::kFourccBgra;
  req.planes = 1;
  // Establish the hidden state before showing a glyph on the left LM.
  CHECK(f.request(req, true) == kPianoDpuFlipShown);
  req.flags = kPianoDpuFlipFlagCursorPresent;
  req.cursorSurface = &cur0;
  req.cursorMemory = &curMem0;
  req.cursorOffset = 0;
  req.cursorRowBytes = 256;
  req.cursorWidth = 64;
  req.cursorHeight = 64;
  req.cursorSrcX = 0;
  req.cursorSrcY = 0;
  req.cursorSrcW = 64;
  req.cursorSrcH = 64;
  req.cursorDstX = 200;
  req.cursorDstY = 100;
  CHECK(f.request(req, true) == kPianoDpuFlipShown);
  CHECK((m.mmio[kMdp + kCtlBase + kCtlFetchActive] & 0x3u) == 0x1u);
  CHECK(m.lastAliasCleanOffset == 0 && m.lastAliasCleanBytes == 64u * 256u);
  CHECK(f.st.cursorFullCleans == 1);

  // Move across the LM boundary at x=1600: single DMA0 pipe keeps global outX=1580, w=64 (ZERO x=1600 split!).
  // Pure cursor move flushes ONLY DMA0 (no LM0/LM1 or CTL_SELF flush bits) and never touches DMA1.
  req.cursorDstX = 1580;
  CHECK(f.request(req, true) == kPianoDpuFlipShown);
  CHECK((req.outFlags & kPianoDpuFlipOutCursorShown) != 0);
  CHECK(f.slots.used() == 1 && f.cursorSlots.used() == 1);
  CHECK(f.cursorSlots.shown == 0);

  const uint64_t dma0 = kMdp + kPipes[2].base;
  const uint64_t dma1 = kMdp + kPipes[3].base;
  CHECK(f.splitFrames == 1);  // telemetry still records seam-crossing frames
  for (auto off : f.qosOffsets) CHECK(m.mmio[dma0 + off] == off && m.mmio[dma1 + off] == 0u);
  CHECK(m.mmio[dma0 + kSrcSize] == ((64u << 16) | 64u));
  CHECK(m.mmio[dma0 + kSrcXy] == 0u);
  CHECK(m.mmio[dma0 + kOutXy] == ((100u << 16) | 1580u));
  CHECK(m.mmio[dma0 + kSrc0Addr] == smmu::cursorSlotIova(0));
  CHECK(m.mmio[dma0 + kSrcFormat] == flip::kCursorFormatBgra);
  CHECK(m.mmio[dma0 + kOpMode] == cursor::kOpModePeOverrideBit);
  CHECK(m.mmio[dma1 + kSrcSize] == 0u && m.mmio[dma1 + kSrc0Addr] == 0u && m.mmio[dma1 + kOpMode] == 0u);
  CHECK(m.mmio[kMdp + kLmBase + lmStage(0) + kLmBlendOp] == flip::kLmBlendOpPremul);
  CHECK(m.mmio[kMdp + kLmBase + lmStage(0) + kLmConstAlpha] == flip::kLmConstAlphaFull);
  CHECK(m.mmio[kMdp + kLmBase + lmStage(0) + kLmConstAlpha] == cursor::kConstAlpha8BitFgFull);
  CHECK(m.mmio[kMdp + kLmBase + kLmStride + lmStage(0) + kLmBlendOp] == flip::kLmBlendOpPremul);
  CHECK((m.mmio[kMdp + kCtlBase + kCtlFetchActive] & 0x3u) == 0x1u);
  // Note: this test runs with f.cfg.cursorRewriteCtl == true (line 725), so CTL/LM rewrite is explicitly forced.
  CHECK((f.lastFlushMask & (1u << kPipes[2].flushBit)) != 0u);
  CHECK((f.lastFlushMask & (1u << kLmFlushBit[0])) != 0u);
  CHECK((f.lastFlushMask & (1u << kLmFlushBit[1])) != 0u);
  CHECK((f.lastFlushMask & cursor::kCtlFlushSelfBit) != 0u);

  // Move cursor entirely onto left half (cur1) + ping-pong slot 1; DMA0 stays staged on BOTH LM0+LM1,
  // DMA1 remains untouched.
  req.cursorSurface = &cur1;
  req.cursorMemory = &curMem1;
  req.cursorDstX = 200;
  CHECK(f.request(req, true) == kPianoDpuFlipShown && f.cursorSlots.shown == 1);
  CHECK(f.slots.used() == 1);  // base slot NOT evicted by cursor!
  CHECK((f.lastFlushMask & (1u << kPipes[2].flushBit)) != 0u);
  CHECK((f.lastFlushMask & (1u << kLmFlushBit[0])) != 0u);
  CHECK((m.mmio[kMdp + kCtlBase + kCtlFetchActive] & 0x3u) == 0x1u);

  for (auto off : f.qosOffsets) CHECK(m.mmio[dma1 + off] == 0);
  // 3rd cursor glyph takes slot 2 cleanly without evicting earlier cursor slots (kCursorSlots == 16).
  req.cursorSurface = &cur2;
  req.cursorMemory = &curMem2;
  CHECK(f.request(req, true) == kPianoDpuFlipShown && f.cursorSlots.shown == 2);
  CHECK(f.cursorSlots.used() == 3);

  // Move fully onto the right LM (x=2000): still single DMA0 pipe with pair-global outX=2000!
  req.cursorDstX = 2000;
  CHECK(f.request(req, true) == kPianoDpuFlipShown);
  CHECK((m.mmio[kMdp + kCtlBase + kCtlFetchActive] & 0x3u) == 0x1u);
  CHECK(m.mmio[dma0 + kOutXy] == ((100u << 16) | 2000u));

  // Hide cursor while keeping base surface -> DMA0 unstaged from BOTH LM0+LM1.
  req.flags = 0;
  req.cursorSurface = nullptr;
  req.cursorMemory = nullptr;
  CHECK(f.request(req, true) == kPianoDpuFlipShown);
  CHECK((req.outFlags & kPianoDpuFlipOutCursorShown) == 0);
  CHECK(f.cursorSlots.shown == -1);
  CHECK((m.mmio[kMdp + kCtlBase + kCtlFetchActive] & 0x3u) == 0x0u);

  req.flags = kPianoDpuFlipFlagCursorPresent;
  req.cursorSurface = &cur0;
  req.cursorMemory = &curMem0;
  req.cursorRowBytes = 260;
  CHECK(f.request(req, true) == kPianoDpuFlipStride);
  req.cursorRowBytes = 256;

  req.flags = kPianoDpuFlipFlagCursorPresent;
  req.cursorSurface = &cur0;
  req.cursorMemory = &curMem0;
  req.cursorSrcX = 63;
  req.cursorSrcY = 0;
  req.cursorSrcW = 1;
  req.cursorSrcH = 1;
  req.cursorDstX = 0;
  req.cursorDstY = 0;
  CHECK(f.request(req, true) == kPianoDpuFlipShown);
  CHECK(m.mmio[dma0 + kSrcSize] == ((1u << 16) | 1u));
  CHECK(m.mmio[dma0 + kSrcXy] == 63u);
  CHECK((m.mmio[kMdp + kCtlBase + kCtlFetchActive] & 0x3u) == 0x1u);

  req.cursorSurface = &cur1;
  req.cursorMemory = &curMem1;
  req.cursorSrcX = 0;
  req.cursorSrcY = 63;
  req.cursorDstX = int32_t(kPanelWidth) - 1;
  req.cursorDstY = int32_t(kPanelHeight) - 1;
  CHECK(f.request(req, true) == kPianoDpuFlipShown);
  CHECK(m.mmio[dma0 + kSrcSize] == ((1u << 16) | 1u));
  CHECK(m.mmio[dma0 + kSrcXy] == (63u << 16));
  CHECK(m.mmio[dma0 + kOutXy] == (((kPanelHeight - 1u) << 16) | (kPanelWidth - 1u)));
  CHECK((m.mmio[kMdp + kCtlBase + kCtlFetchActive] & 0x3u) == 0x1u);

  req.flags = 0;
  req.cursorSurface = nullptr;
  req.cursorMemory = nullptr;
  CHECK(f.request(req, true) == kPianoDpuFlipShown);
  CHECK((m.mmio[kMdp + kCtlBase + kCtlFetchActive] & 0x3u) == 0x0u);

  // UBWC4 2-plane flip on VIG0+VIG1: identical base IOVA + meta IOVA, split via SRC_XY!
  req = {};
  req.size = sizeof(req);
  req.version = kPianoDpuFlipVersion;
  req.surface = &base1;
  req.memory = &baseMem1;
  req.format = flip::kFourccBgra;
  req.planes = 2;
  req.width = kPanelWidth;
  req.height = kPanelHeight;
  req.offset = 0x24000u;     // 4K aligned data offset after meta
  req.rowBytes = 12800u;     // % 256 == 0
  req.metaOffset = 0u;
  req.metaRowBytes = 256u;   // alignUp(3200/16=200, 64) == 256
  req.flags = kPianoDpuFlipFlagUbwc4 | kPianoDpuFlipFlagCursorPresent;
  req.cursorSurface = &cur2;
  req.cursorMemory = &curMem2;
  req.cursorOffset = 0;
  req.cursorRowBytes = 256;
  req.cursorWidth = 64;
  req.cursorHeight = 64;
  req.cursorSrcX = 0;
  req.cursorSrcY = 0;
  req.cursorSrcW = 64;
  req.cursorSrcH = 64;
  req.cursorDstX = 1580;
  req.cursorDstY = 100;
  CHECK(f.request(req, true) == kPianoDpuFlipShown && f.st.ubwcFlips == 1);
  CHECK((req.outFlags & kPianoDpuFlipOutCursorShown) != 0);

  const uint64_t vig0 = kMdp + kPipes[0].base;
  const uint64_t vig1 = kMdp + kPipes[1].base;
  const uint32_t expectedDataBase = smmu::slotIova(uint32_t(f.slots.shown)) + 0x24000u;
  const uint32_t expectedMetaBase = smmu::slotIova(uint32_t(f.slots.shown)) + 0u;
  CHECK(m.mmio[vig0 + kSrc0Addr] == expectedDataBase);
  CHECK(m.mmio[vig1 + kSrc0Addr] == expectedDataBase);
  CHECK(m.mmio[vig0 + kSrc2Addr] == expectedMetaBase);
  CHECK(m.mmio[vig1 + kSrc2Addr] == expectedMetaBase);
  CHECK(m.mmio[vig0 + kSrcXy] == 0u);
  CHECK(m.mmio[vig1 + kSrcXy] == 1600u);
  CHECK(m.mmio[vig0 + kYStride1] == 256u);
  CHECK((m.mmio[vig0 + kSrcFormat] >> 30) == 2u);
  CHECK(m.mmio[vig0 + kUbwcStatic] == flip::kUbwcStaticRgb4);
  CHECK(m.mmio[vig1 + kUbwcStatic] == flip::kUbwcStaticRgb4);
  CHECK(m.mmio[vig0 + kOpMode] == (0x80000000u | flip::kOpModeBwcEn));
  CHECK(m.mmio[vig1 + kOpMode] == (0x80000000u | flip::kOpModeBwcEn));
  CHECK(m.mmio[vig0 + kFetchConfig] == (0x87u | (kMdssUbwcHbbCode << 18)));
  CHECK(m.mmio[vig1 + kFetchConfig] == (0x87u | (kMdssUbwcHbbCode << 18)));
  CHECK(m.mmio[vig0 + kUnpack] == flip::kUbwcUnpackRgba);
  CHECK(m.mmio[vig1 + kUnpack] == flip::kUbwcUnpackRgba);

  // Switch back to linear -> restores kSrcXy, kSrc2Addr, kYStride1, kUbwcStatic, kOpMode, kFetchConfig, kUnpack, frameFormat=0
  req = {};
  req.size = sizeof(req);
  req.version = kPianoDpuFlipVersion;
  req.surface = &base0;
  req.memory = &baseMem0;
  req.rowBytes = kSplashStride;
  req.width = kPanelWidth;
  req.height = kPanelHeight;
  req.format = flip::kFourccBgra;
  req.planes = 1;
  CHECK(f.request(req, true) == kPianoDpuFlipShown);
  CHECK((m.mmio[vig0 + kSrcFormat] >> 30) == 0u);
  CHECK(m.mmio[vig0 + kUbwcStatic] == 0xc0000101u);
  CHECK(m.mmio[vig0 + kUnpack] == 0x03020001u);
  CHECK(m.mmio[vig0 + kOpMode] == 0x80000000u);
  CHECK(m.mmio[vig0 + kFetchConfig] == 0x87u);
  CHECK(m.mmio[vig1 + kSrc0Addr] == smmu::slotIova(uint32_t(f.slots.shown)) + (kPanelWidth / 2) * 4);

  // Flip UBWC4 again then inject kUbwcError -> watch() must auto-revert cleanly
  req.surface = &base1;
  req.memory = &baseMem1;
  req.planes = 2;
  req.offset = 0x24000u;
  req.metaOffset = 0u;
  req.metaRowBytes = 256u;
  req.flags = kPianoDpuFlipFlagUbwc4;
  CHECK(f.request(req, true) == kPianoDpuFlipShown);
  req.flags |= kPianoDpuFlipFlagCursorOnlyReuse;
  req.flags |= kPianoDpuFlipFlagCursorPresent;
  req.cursorSurface = &cur2;
  req.cursorMemory = &curMem2;
  req.cursorRowBytes = 256;
  req.cursorWidth = req.cursorHeight = 64;
  req.cursorSrcX = req.cursorSrcY = 0;
  req.cursorSrcW = req.cursorSrcH = 64;
  req.cursorDstX = 2200;
  req.cursorDstY = 120;
  CHECK(f.request(req, true) == kPianoDpuFlipShown);
  // Transient UBWC_ERR #1 and #2: clear error and stay ready without killing B1B;
  // #3 consecutive UBWC_ERR trips B1B and auto-reverts cleanly.
  m.ubwcErrClears = 0;
  m.mmio[vig0 + kUbwcError] = 0x00000002u;
  m.mmio[vig1 + kUbwcError] = 0x00ff0001u;
  f.cursorDiagnosticLines = 16;  // fault snapshot must remain independent of ordinary diagnostics quota
  f.watch();
  CHECK(f.state == flip::State::ready && f.smmuOn);
  CHECK(f.st.ubwcTransientRefusals == 1 && f.cursorFaults.stats.consecutiveUbwcErrors == 1);
  CHECK(m.mmio[vig0 + kUbwcError] == 0u && m.mmio[vig1 + kUbwcError] == 0u);
  CHECK(m.ubwcErrClears >= 2);

  m.mmio[vig0 + kUbwcError] = 0x00000002u;
  m.mmio[vig1 + kUbwcError] = 0x00ff0001u;
  f.watch();
  CHECK(f.state == flip::State::ready && f.smmuOn);
  CHECK(f.st.ubwcTransientRefusals == 2 && f.cursorFaults.stats.consecutiveUbwcErrors == 2);
  CHECK(m.mmio[vig0 + kUbwcError] == 0u && m.mmio[vig1 + kUbwcError] == 0u);

  m.mmio[vig0 + kUbwcError] = 0x00000002u;
  m.mmio[vig1 + kUbwcError] = 0x00ff0001u;
  f.watch();
  CHECK(f.state == flip::State::failed && !f.smmuOn);
  CHECK(f.slots.used() == 0 && f.cursorSlots.used() == 0);
  CHECK((f.lastFlushMask & flip::kCtlFlushSelfBit) != 0);
  CHECK(m.mmio[kMdp + kCtlBase + kCtlFetchActive] == f.path.cursorPlan.savedFetchActive);
  for (unsigned i = 0; i < 2; ++i) {
    const auto &ms = f.path.cursorPlan.mixer[i];
    CHECK(m.mmio[kMdp + kCtlBase + kCtlLayerBase + 4u * ms.lm] == f.path.cursorPlan.savedLayer[i]);
    CHECK(m.mmio[kMdp + kCtlBase + kCtlLayerExtBase + 4u * ms.lm] == f.path.cursorPlan.savedLayerExt[i]);
    CHECK(m.mmio[kMdp + kCtlBase + kCtlLayerExt2Base + 4u * ms.lm] == f.path.cursorPlan.savedLayerExt2[i]);
    CHECK(m.mmio[kMdp + kCtlBase + kCtlLayerExt4Base + 4u * ms.lm] == f.path.cursorPlan.savedLayerExt4[i]);
  }
  bool sawVig0 = false, sawVig1 = false, sawReuse = false;
  for (const auto &line : m.ubwcFaultLines) {
    sawVig0 |= line.find("VIG0 err=0x2") != std::string::npos;
    sawVig1 |= line.find("VIG1 err=0xff0001") != std::string::npos;
  }
  sawReuse = strstr(m.faultHeader, "cursor-only-fFlippedSurface=1") != nullptr;
  CHECK(sawVig0 && sawVig1 && sawReuse);
  CHECK(m.mmio[kMdss + kMdssUbwcStatic] == f.bootMdssUbwcStatic);
  CHECK(m.mmio[kMdss + kMdssUbwcCtrl2] == f.bootMdssUbwcCtrl2);
  CHECK(m.mmio[kMdss + kMdssUbwcPredMode] == f.bootMdssUbwcPredMode);

  // checkSurface overflow & dimension guard: huge r.width / r.height must be rejected before 64-bit byte math.
  {
    PianoDpuFlipRequest bad{};
    bad.size = sizeof(bad);
    bad.version = kPianoDpuFlipVersion;
    bad.format = flip::kFourccBgra;
    bad.planes = 2;
    bad.width = kPanelWidth;
    bad.height = 0x1000000000000000ull;
    bad.sourceWidth = kPanelWidth;
    bad.sourceHeight = kPanelHeight;
    bad.rowBytes = 12800u;
    bad.metaRowBytes = 256u;
    bad.offset = 0x24000u;
    bad.metaOffset = 0u;
    bad.flags = kPianoDpuFlipFlagUbwc4;
    CHECK(flip::checkSurface(bad, true).result == kPianoDpuFlipSize);

    bad.flags = 0;
    bad.planes = 1;
    CHECK(flip::checkSurface(bad, true).result == kPianoDpuFlipSize);

    bad.height = kPanelHeight;
    bad.width = 9000u;
    CHECK(flip::checkSurface(bad, true).result == kPianoDpuFlipSize);
  }
}

static void testDmaSplashSpareCursor() {
  // Verify original DMA0+DMA1 mock picks DMA2 as single spare cursor pipe for LM0+LM1 pair.
  Sm8635Model m;
  Survey s;
  s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
  surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
  const flip::FlipPath fp = flip::flipPath(s, 0);
  CHECK(fp.ok && fp.cursorPlan.capable);
  CHECK(fp.cursorPlan.pipe == 4);  // single DMA2 pipe
}

static void testDpuCursorModuleAndFaultGrading() {
  // 1. Live SM8635 DPU 10.0.1 (mdss=0xa0010000) hardware readback constants (winZ11).
  CHECK(cursor::kOpModePeOverrideVerified && cursor::kOpModePeOverrideBit == (1u << 31));
  CHECK(cursor::kOpModePlaceholder == 0x80000000u);
  CHECK(!cursor::kSwPixExtVerified);
  CHECK(cursor::kSwPixExtUnscaledZero[0] == 0u && cursor::kSwPixExtUnscaledZero[1] == 0u &&
        cursor::kSwPixExtUnscaledZero[2] == 0u);
  CHECK(!cursor::kBlendModeVerified);
  CHECK(cursor::kBlendOpOpaque == 0x00000400u);
  CHECK(cursor::kBlendOpStraightAlpha == 0x00000602u);
  CHECK(cursor::kBlendOpPremulAlpha == 0x00000600u);
  CHECK(cursor::kBlendOpPlaceholder == cursor::kBlendOpStraightAlpha);
  CHECK(cursor::kBlendOpPlaceholder == 0x00000602u);
  CHECK(cursor::kConstAlphaPlaceholder == cursor::kConstAlpha8BitFgFull);
  CHECK(cursor::kConstAlpha8BitFgFull == 0x00ff0000u);
  CHECK(cursor::kConstAlpha8BitFgFull == 0x00ff0000u);
  CHECK(cursor::kConstAlphaPlaceholder == 0x00ff0000u);
  CHECK(cursor::kQosLutVerified);
  CHECK(cursor::kDmaDangerLut == 0x0055aaffu);
  CHECK(cursor::kDmaSafeLut == 0x0000f000u);
  CHECK(cursor::kDmaCreqLut0 == 0x44556677u);
  CHECK(cursor::kDmaCreqLut1 == 0x00112233u);
  CHECK(cursor::kDmaCdpCntl == 0x0u);
  CHECK(cursor::kDmaQosCtrl == 0x1u);
  CHECK(cursor::kDmaFetchConfig == 0x87u);
  CHECK(cursor::kDmaQosLut[0] == 0x0055aaffu && cursor::kDmaQosLut[1] == 0x0000f000u &&
        cursor::kDmaQosLut[2] == 0x44556677u && cursor::kDmaQosLut[3] == 0x00112233u &&
        cursor::kDmaQosLut[4] == 0x0u);
  CHECK(cursor::kVigDangerLut == 0x0000ffffu && cursor::kVigSafeLut == 0x0000ff00u &&
        cursor::kVigCreqLut0 == 0x44556666u && cursor::kVigCreqLut1 == 0x00112233u &&
        cursor::kVigFetchConfig == 0x000c0087u);
  CHECK(cursor::kTopDangerVal == 0x0u && cursor::kTopSafeVal == 0x0u);

  // 2. Lifecycle state machine and split geometry planning.
  CHECK(cursor::nextState(false, true, false, false) == cursor::State::disabled);
  CHECK(cursor::nextState(true, false, false, false) == cursor::State::disabled);
  CHECK(cursor::nextState(true, true, false, false) == cursor::State::idle);
  CHECK(cursor::nextState(true, true, true, false) == cursor::State::active);
  CHECK(cursor::nextState(true, true, true, true) == cursor::State::failed);

  cursor::Plan cp{};
  cp.capable = true;
  cp.pipe = 2;
  cp.ctlStage = 6;
  cp.seamX = 1600;
  cp.mixer[0].lm = 0;
  cp.mixer[1].lm = 1;

  cursor::RequestTarget rt{true, 0x20000000u, 256u, 0, 0, 64, 64, 1590, 100};
  const cursor::Target seamT = cursor::plan(cp, rt, /*dirtyPixels=*/false);
  CHECK(seamT.visible() && seamT.w == 64 && seamT.h == 64 && seamT.outX == 1590 && seamT.srcX == 0 && !seamT.dirtyPixels);

  rt.dstX = 790;
  const cursor::Target leftT = cursor::plan(cp, rt, /*dirtyPixels=*/false);
  CHECK(leftT.visible() && leftT.outX == 790 && leftT.w == 64);
  rt.dstX = 3072;
  const cursor::Target rightT = cursor::plan(cp, rt, /*dirtyPixels=*/false);
  CHECK(rightT.visible() && rightT.outX == 3072 && rightT.w == 64);
  rt.dstX = int32_t(kPanelWidth) - 10;  // out of panel bounds
  CHECK(!cursor::plan(cp, rt).visible());

  const uint32_t dma0Bit = 1u << kPipes[2].flushBit;
  const uint32_t lmBothBits = (1u << kLmFlushBit[0]) | (1u << kLmFlushBit[1]);
  const cursor::Target hidden{};
  const uint32_t fmEnable = cursor::flushMask(cp, hidden, true, seamT, false, false);
  CHECK(fmEnable == (dma0Bit | lmBothBits | cursor::kCtlFlushSelfBit));
  // Pure move skips LM0/LM1 and CTL_SELF flush bits!
  const uint32_t fmMove = cursor::flushMask(cp, leftT, true, seamT, false, false);
  CHECK(fmMove == dma0Bit);
  // Same geometry without dirtyPixels needs 0 flush bits; with dirtyPixels=true emits pipe-only flush!
  CHECK(cursor::flushMask(cp, leftT, true, leftT, false, false) == 0u);
  const cursor::Target dirtyLeft = cursor::plan(cp, {true, 0x20000000u, 256u, 0, 0, 64, 64, 790, 100}, true);
  CHECK(cursor::flushMask(cp, leftT, true, dirtyLeft, false, false) == dma0Bit);
  const uint32_t fmRestore = cursor::flushMask(cp, hidden, true, hidden, false, true);
  CHECK(fmRestore == (dma0Bit | lmBothBits | cursor::kCtlFlushSelfBit));

  // 3. FaultTracker unit grading: transient single-frame errors vs fatal/consecutive escalation.
  {
    cursor::FaultTracker ft;
    ft.policy = cursor::FaultPolicy{3, 3, 3};
    CHECK(ft.record(cursor::FaultKind::none, true) == cursor::FaultAction::ignore);
    CHECK(ft.record(cursor::FaultKind::missedLatch, true) == cursor::FaultAction::rejectFrame);
    CHECK(ft.record(cursor::FaultKind::missedLatch, true) == cursor::FaultAction::rejectFrame);
    CHECK(ft.stats.missedLatchFrames == 2 && ft.stats.consecutiveMissedLatch == 2);
    ft.resetConsecutive();
    CHECK(ft.stats.consecutiveMissedLatch == 0 && ft.stats.missedLatchFrames == 2);
    CHECK(ft.record(cursor::FaultKind::missedLatch, true) == cursor::FaultAction::rejectFrame);
    CHECK(ft.record(cursor::FaultKind::underrun, true) == cursor::FaultAction::rejectFrame);
    // Alternating missedLatch -> underrun -> missedLatch hits combined cap=3.
    CHECK(ft.record(cursor::FaultKind::missedLatch, true) == cursor::FaultAction::revertAndStop);
    CHECK(ft.stats.fatalEscalations == 1);

    ft.resetAll();
    CHECK(ft.record(cursor::FaultKind::smmuFault, true) == cursor::FaultAction::revertAndStop);
    CHECK(ft.stats.smmuFaults == 1);
    ft.resetAll();
    CHECK(ft.record(cursor::FaultKind::ubwcError, true) == cursor::FaultAction::rejectFrame);
    CHECK(ft.record(cursor::FaultKind::ubwcError, false) == cursor::FaultAction::rejectFrame);
    CHECK(ft.stats.ubwcErrors == 2 && ft.stats.consecutiveUbwcErrors == 2 && ft.stats.nonFatalUbwcErrors == 2);
    ft.resetConsecutive();
    CHECK(ft.stats.consecutiveUbwcErrors == 0 && ft.stats.ubwcErrors == 2);
    CHECK(ft.record(cursor::FaultKind::ubwcError, false) == cursor::FaultAction::rejectFrame);
    CHECK(ft.record(cursor::FaultKind::ubwcError, false) == cursor::FaultAction::rejectFrame);
    CHECK(ft.record(cursor::FaultKind::ubwcError, false) == cursor::FaultAction::revertAndStop);
    CHECK(ft.stats.fatalEscalations == 1 && ft.stats.ubwcErrors == 5);
    ft.resetAll();
    ft.policy.maxConsecutiveUbwcError = 1;
    CHECK(ft.record(cursor::FaultKind::ubwcError, true) == cursor::FaultAction::revertAndStop);
    CHECK(ft.stats.ubwcErrors == 1);
    ft.resetAll();
    CHECK(ft.record(cursor::FaultKind::underrun, false) == cursor::FaultAction::revertAndStop);
    ft.resetAll();
    ft.policy = cursor::FaultPolicy{1, 1, 1};
    CHECK(ft.record(cursor::FaultKind::missedLatch, true) == cursor::FaultAction::revertAndStop);
  }

  // 4. Default piano-dpu-cursor=1 (Config default true) AND explicit piano-dpu-cursor=0 override:
  //    override does NOT touch DMA cursor pipes, returns kPianoDpuFlipCursorOff (not kPianoDpuFlipOff),
  //    and leaves State::ready + UBWC intact.
  {
    Sm8635Model m;
    m.useVigSplash();
    const uint64_t dma0 = kMdp + kPipes[2].base;
    const uint64_t dma1 = kMdp + kPipes[3].base;
    m.mmio[dma0 + kOpMode] = 0x12345678u;
    m.mmio[dma1 + kOpMode] = 0x87654321u;
    m.mmio[dma0 + kSrc0Addr] = 0xaaaabbbbu;
    m.mmio[dma1 + kSrc0Addr] = 0xccccddddu;
    Survey s;
    s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
    surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
    SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });
    flip::Flipper<Sm8635Model> f(m);
    CHECK(f.cfg.cursorEnabled);       // Z53b default: piano-dpu-cursor=1
    CHECK(f.cfg.cursorEnabledLive == 1u);
    f.cfg.cursorEnabled = false;      // explicit piano-dpu-cursor=0 emergency override
    std::vector<uint64_t> pageBuf(smmu::kSlotPages);
    f.pages = pageBuf.data();
    f.cfg.level = 4;
    f.cfg.ubwcEnabled = true;
    CHECK(f.ladder(s, sm, false));
    CHECK(f.cursorState == cursor::State::disabled);

    int base0 = 1, baseMem0 = 11, cur0 = 100, curMem0 = 110;
    PianoDpuFlipRequest req{};
    req.size = sizeof(req);
    req.version = kPianoDpuFlipVersion;
    req.surface = &base0; req.memory = &baseMem0;
    req.format = flip::kFourccBgra; req.planes = 2;
    req.width = kPanelWidth; req.height = kPanelHeight;
    req.offset = 0x24000u; req.rowBytes = 12800u;
    req.metaOffset = 0u; req.metaRowBytes = 256u;
    req.flags = kPianoDpuFlipFlagUbwc4 | kPianoDpuFlipFlagCursorPresent;
    req.cursorSurface = &cur0; req.cursorMemory = &curMem0;
    req.cursorRowBytes = 256; req.cursorWidth = req.cursorHeight = 64;
    req.cursorSrcW = req.cursorSrcH = 64; req.cursorDstX = 100; req.cursorDstY = 100;
    // Linear frame with cursor while cursorEnabled=false refuses with kPianoDpuFlipCursorOff (CPU compose fallback).
    PianoDpuFlipRequest linReq{};
    linReq.size = sizeof(linReq);
    linReq.version = kPianoDpuFlipVersion;
    linReq.surface = &base0; linReq.memory = &baseMem0;
    linReq.format = flip::kFourccBgra; linReq.planes = 1;
    linReq.width = kPanelWidth; linReq.height = kPanelHeight;
    linReq.offset = 0u; linReq.rowBytes = kPanelWidth * 4u;
    linReq.flags = kPianoDpuFlipFlagCursorPresent;
    linReq.cursorSurface = &cur0; linReq.cursorMemory = &curMem0;
    linReq.cursorRowBytes = 256; linReq.cursorWidth = linReq.cursorHeight = 64;
    linReq.cursorSrcW = linReq.cursorSrcH = 64; linReq.cursorDstX = 100; linReq.cursorDstY = 100;
    CHECK(f.request(linReq, true) == kPianoDpuFlipCursorOff);
    CHECK(f.state == flip::State::ready && f.st.refused[kPianoDpuFlipCursorOff] == 1);

    // UBWC4 frame with cursor while cursorEnabled=false hides cursor and STILL flips UBWC base (no scanout stall!).
    CHECK(f.request(req, true) == kPianoDpuFlipShown);
    CHECK((req.outFlags & kPianoDpuFlipOutCursorShown) == 0u);
    CHECK(f.state == flip::State::ready && f.st.refused[kPianoDpuFlipCursorOff] == 2);
    CHECK(f.st.refused[kPianoDpuFlipOff] == 0);
    // Subsequent UBWC4 request without cursor succeeds and DMA0/DMA1 stay completely untouched.
    req.flags = kPianoDpuFlipFlagUbwc4;
    req.cursorSurface = nullptr; req.cursorMemory = nullptr;
    CHECK(f.request(req, true) == kPianoDpuFlipShown);
    CHECK(m.mmio[dma0 + kOpMode] == 0x12345678u && m.mmio[dma1 + kOpMode] == 0x87654321u);
    CHECK(m.mmio[dma0 + kSrc0Addr] == 0xaaaabbbbu && m.mmio[dma1 + kSrc0Addr] == 0xccccddddu);
    CHECK((m.mmio[kMdp + kCtlBase + kCtlFetchActive] & 0x3u) == 0u);
  }

  // 5. Integration: live SM8635 DMA QoS LUTs programmed by default (copyQos=false);
  //    single cursor underrun / missed latch stay ready; 3 consecutive escalate and restore
  //    CTL_LAYER*/blend/QoS/SW_PIX_EXT cleanly; SMMU fault is immediate.
  {
    Sm8635Model m;
    m.useVigSplash();
    const uint64_t dma0 = kMdp + kPipes[2].base;
    const uint64_t dma1 = kMdp + kPipes[3].base;
    const uint64_t ctl0 = kMdp + kCtlBase;
    for (uint64_t pb : {dma0, dma1}) {
      m.mmio[pb + kFetchConfig] = 0x87u;
      m.mmio[pb + kQosCtrl] = 0x5u;
      for (unsigned j = 0; j < 5; ++j) m.mmio[pb + cursor::kQosOffsets[j]] = 0x3000u + j;
    }
    m.mmio[kMdp + kLmBase + lmStage(0) + kLmBlendOp] = cursor::kBlendOpOpaque;
    m.mmio[kMdp + kLmBase + lmStage(0) + kLmConstAlpha] = cursor::kConstAlpha8BitFgFull;
    m.mmio[kMdp + kLmBase + kLmStride + lmStage(0) + kLmBlendOp] = cursor::kBlendOpOpaque;
    m.mmio[kMdp + kLmBase + kLmStride + lmStage(0) + kLmConstAlpha] = cursor::kConstAlpha8BitFgFull;
    Survey s;
    s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
    surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
    SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });
    flip::Flipper<Sm8635Model> f(m);
    std::vector<uint64_t> pageBuf(smmu::kSlotPages);
    f.pages = pageBuf.data();
    f.cfg.level = 4;
    f.cfg.cursorEnabled = true;
    CHECK(!f.cfg.cursorCopyQos);
    CHECK(f.ladder(s, sm, false));
    CHECK(f.cursorState == cursor::State::idle);
    CHECK(f.path.cursorPlan.refFetchConfig == cursor::kDmaFetchConfig);
    CHECK(f.path.cursorPlan.refQosCtrl == cursor::kDmaQosCtrl);

    int base0 = 1, baseMem0 = 11, cur0 = 100, curMem0 = 110;
    auto makeReq = [&](int x) {
      PianoDpuFlipRequest req{};
      req.size = sizeof(req);
      req.version = kPianoDpuFlipVersion;
      req.surface = &base0; req.memory = &baseMem0;
      req.rowBytes = kSplashStride; req.width = kPanelWidth; req.height = kPanelHeight;
      req.format = flip::kFourccBgra; req.planes = 1;
      req.flags = kPianoDpuFlipFlagCursorPresent;
      req.cursorSurface = &cur0; req.cursorMemory = &curMem0;
      req.cursorRowBytes = 256; req.cursorWidth = req.cursorHeight = 64;
      req.cursorSrcW = req.cursorSrcH = 64; req.cursorDstX = x; req.cursorDstY = 100;
      return req;
    };

    // Single transient cursor underrun (already latched) -> completes as kPianoDpuFlipShown with
    // kPianoDpuFlipOutTransientUnderrun | kPianoDpuFlipOutCursorShown so NativeGopDisplay stays aligned
    // with live scanout (no -v console flash via bootBackAndSkip), while still counting toward the 3-hit cap.
    // Also confirms default copyQos=false programs live SM8635 DMA QoS LUTs, PE_OVERRIDE=bit 31,
    // and SW_PIX_EXT REQ_PIXELS (+8) == sl.srcSize() (LR=0, TB=0).
    m.topIntrStatus |= 1u << 26;
    auto r = makeReq(1580);
    CHECK(f.request(r, true) == kPianoDpuFlipShown);
    CHECK(r.latched == 1 && (r.outFlags & kPianoDpuFlipOutTransientUnderrun) != 0u &&
          (r.outFlags & kPianoDpuFlipOutCursorShown) != 0u);
    CHECK(f.state == flip::State::ready && f.cursorSlots.shown == 0 && f.cursorSlots.pending == -1);
    CHECK(f.cursorFaults.stats.nonFatalUnderruns == 1 && f.cursorFaults.stats.consecutiveUnderruns == 1);
    const uint32_t expectedReq = (64u << 16) | 64u;
    CHECK(m.mmio[dma0 + kOpMode] == cursor::kOpModePeOverrideBit);
    CHECK(m.mmio[dma0 + kFetchConfig] == cursor::kDmaFetchConfig);
    CHECK(m.mmio[dma0 + kQosCtrl] == cursor::kDmaQosCtrl);
    for (unsigned j = 0; j < 5; ++j)
      CHECK(m.mmio[dma0 + cursor::kQosOffsets[j]] == cursor::kDmaQosLut[j]);
    for (uint32_t ext : cursor::kPixExtOffsets) {
      CHECK(m.mmio[dma0 + ext] == 0u);
      CHECK(m.mmio[dma0 + ext + 4u] == 0u);
      CHECK(m.mmio[dma0 + ext + 8u] == expectedReq);
    }
    // Single-pipe Source-Split leaves DMA1 completely untouched.
    CHECK(m.mmio[dma1 + kOpMode] == 0u && m.mmio[dma1 + kQosCtrl] == 0x5u);

    // Healthy flip resets consecutive error count.
    r = makeReq(120);
    CHECK(f.request(r, true) == kPianoDpuFlipShown && f.cursorState == cursor::State::active);
    CHECK((r.outFlags & kPianoDpuFlipOutTransientUnderrun) == 0u);
    CHECK(f.cursorFaults.stats.consecutiveUnderruns == 0);

    // Single missed latch -> cursor-transient, stays ready, pending stays pinned.
    m.stuckFlush = true;
    r = makeReq(140);
    CHECK(f.request(r, true) == kPianoDpuFlipCursorTransient);
    CHECK(f.state == flip::State::ready && f.cursorSlots.pending == 0);
    m.stuckFlush = false;
    r = makeReq(160);
    CHECK(f.request(r, true) == kPianoDpuFlipShown && f.cursorSlots.pending == -1);

    // 3 consecutive underruns -> 2 transient shown completions, 3rd reverts to failed & restores CTL_LAYER*/blend/QoS.
    for (int i = 0; i < 2; ++i) {
      m.topIntrStatus |= 1u << 26;
      r = makeReq(180 + i * 10);
      CHECK(f.request(r, true) == kPianoDpuFlipShown && r.latched == 1 &&
            (r.outFlags & kPianoDpuFlipOutTransientUnderrun) != 0u && f.state == flip::State::ready);
    }
    m.topIntrStatus |= 1u << 28;
    r = makeReq(220);
    CHECK(f.request(r, true) == kPianoDpuFlipUnderrun && f.state == flip::State::failed &&
          f.cursorState == cursor::State::failed && f.revertComplete);
    CHECK(f.st.revertReadbackMismatches == 0 && !f.smmuOn && f.cursorSlots.used() == 0);
    CHECK(m.mmio[ctl0 + kCtlFetchActive] == f.path.cursorPlan.savedFetchActive);
    for (unsigned i = 0; i < 2; ++i) {
      const auto &ms = f.path.cursorPlan.mixer[i];
      CHECK(m.mmio[ctl0 + kCtlLayerBase + 4u * ms.lm] == f.path.cursorPlan.savedLayer[i]);
      CHECK(m.mmio[ctl0 + kCtlLayerExtBase + 4u * ms.lm] == f.path.cursorPlan.savedLayerExt[i]);
      CHECK(m.mmio[ctl0 + kCtlLayerExt2Base + 4u * ms.lm] == f.path.cursorPlan.savedLayerExt2[i]);
      CHECK(m.mmio[ctl0 + kCtlLayerExt4Base + 4u * ms.lm] == f.path.cursorPlan.savedLayerExt4[i]);
      const uint64_t lmBase = kMdp + kLmBase + kLmStride * ms.lm;
      CHECK(m.mmio[lmBase + lmStage(f.path.cursorPlan.ctlStage - 2u) + kLmBlendOp] == cursor::kBlendOpOpaque);
      CHECK(m.mmio[lmBase + lmStage(f.path.cursorPlan.ctlStage - 2u) + kLmConstAlpha] == cursor::kConstAlpha8BitFgFull);
    }
    for (uint64_t pb : {dma0, dma1}) {
      CHECK(m.mmio[pb + kQosCtrl] == 0x5u);
      for (unsigned j = 0; j < 5; ++j)
        CHECK(m.mmio[pb + cursor::kQosOffsets[j]] == 0x3000u + j);
    }
  }

  // 5b. Integration: 3 consecutive missedLatch faults trip auto-disable & restore CTL_LAYER*/blend/QoS.
  {
    Sm8635Model m;
    m.useVigSplash();
    const uint64_t dma0 = kMdp + kPipes[2].base;
    const uint64_t dma1 = kMdp + kPipes[3].base;
    const uint64_t ctl0 = kMdp + kCtlBase;
    for (uint64_t pb : {dma0, dma1}) {
      m.mmio[pb + kFetchConfig] = 0x87u;
      m.mmio[pb + kQosCtrl] = 0x7u;
      for (unsigned j = 0; j < 5; ++j) m.mmio[pb + cursor::kQosOffsets[j]] = 0x4000u + j;
    }
    m.mmio[kMdp + kLmBase + lmStage(0) + kLmBlendOp] = cursor::kBlendOpOpaque;
    m.mmio[kMdp + kLmBase + lmStage(0) + kLmConstAlpha] = cursor::kConstAlpha8BitFgFull;
    m.mmio[kMdp + kLmBase + kLmStride + lmStage(0) + kLmBlendOp] = cursor::kBlendOpOpaque;
    m.mmio[kMdp + kLmBase + kLmStride + lmStage(0) + kLmConstAlpha] = cursor::kConstAlpha8BitFgFull;
    Survey s;
    s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
    surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
    SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });
    flip::Flipper<Sm8635Model> f(m);
    std::vector<uint64_t> pageBuf(smmu::kSlotPages);
    f.pages = pageBuf.data();
    f.cfg.level = 4;
    f.cfg.cursorEnabled = true;
    CHECK(f.ladder(s, sm, false));
    int base0 = 1, baseMem0 = 11, cur0 = 100, curMem0 = 110;
    auto makeReq = [&](int x) {
      PianoDpuFlipRequest req{};
      req.size = sizeof(req);
      req.version = kPianoDpuFlipVersion;
      req.surface = &base0; req.memory = &baseMem0;
      req.rowBytes = kSplashStride; req.width = kPanelWidth; req.height = kPanelHeight;
      req.format = flip::kFourccBgra; req.planes = 1;
      req.flags = kPianoDpuFlipFlagCursorPresent;
      req.cursorSurface = &cur0; req.cursorMemory = &curMem0;
      req.cursorRowBytes = 256; req.cursorWidth = req.cursorHeight = 64;
      req.cursorSrcW = req.cursorSrcH = 64; req.cursorDstX = x; req.cursorDstY = 100;
      return req;
    };
    m.stuckFlush = true;
    for (int i = 0; i < 2; ++i) {
      auto r = makeReq(1580 + i);
      CHECK(f.request(r, true) == kPianoDpuFlipCursorTransient && f.state == flip::State::ready);
      // Pending slots and programmed shadow state stay pinned so settle() promotes ownership on late HW latch.
      CHECK(f.unlatched && !f.ubwcCursorOnlyReuse);
      CHECK(f.slots.pending >= 0 && f.cursorSlots.pending >= 0);
    }
    auto r = makeReq(1582);
    // 3rd missed latch refuses the frame with kPianoDpuFlipLatch while keeping B1b ready (non-fatal recovery).
    CHECK(f.request(r, true) == kPianoDpuFlipLatch && f.state == flip::State::ready &&
          f.unlatched && f.st.latchTimeouts == 3);
    // Once flush unsticks on revert, verify full restore of CTL_LAYER*/blend/QoS/SW_PIX_EXT.
    m.stuckFlush = false;
    f.revert("post-latch-timeout restore");
    CHECK(f.revertComplete && f.st.revertReadbackMismatches == 0 && !f.smmuOn && f.cursorSlots.used() == 0);
    CHECK(m.mmio[ctl0 + kCtlFetchActive] == f.path.cursorPlan.savedFetchActive);
    for (unsigned i = 0; i < 2; ++i) {
      const auto &ms = f.path.cursorPlan.mixer[i];
      CHECK(m.mmio[ctl0 + kCtlLayerBase + 4u * ms.lm] == f.path.cursorPlan.savedLayer[i]);
      const uint64_t lmBase = kMdp + kLmBase + kLmStride * ms.lm;
      CHECK(m.mmio[lmBase + lmStage(f.path.cursorPlan.ctlStage - 2u) + kLmBlendOp] == cursor::kBlendOpOpaque);
      CHECK(m.mmio[lmBase + lmStage(f.path.cursorPlan.ctlStage - 2u) + kLmConstAlpha] == cursor::kConstAlpha8BitFgFull);
    }
    for (uint64_t pb : {dma0, dma1}) {
      CHECK(m.mmio[pb + kQosCtrl] == 0x7u);
      for (unsigned j = 0; j < 5; ++j)
        CHECK(m.mmio[pb + cursor::kQosOffsets[j]] == 0x4000u + j);
    }
  }

  {
    // SMMU fault on a cursor frame reverts immediately on the first hit.
    Sm8635Model m;
    m.useVigSplash();
    Survey s;
    s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
    surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
    SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });
    flip::Flipper<Sm8635Model> f(m);
    std::vector<uint64_t> pageBuf(smmu::kSlotPages);
    f.pages = pageBuf.data();
    f.cfg.level = 4;
    f.cfg.cursorEnabled = true;
    CHECK(f.ladder(s, sm, false));
    m.smmu[Sm8635Model::kCbOff + smmu::kFsr] = 0x2u;
    int base0 = 1, baseMem0 = 11, cur0 = 100, curMem0 = 110;
    PianoDpuFlipRequest req{};
    req.size = sizeof(req); req.version = kPianoDpuFlipVersion;
    req.surface = &base0; req.memory = &baseMem0;
    req.rowBytes = kSplashStride; req.width = kPanelWidth; req.height = kPanelHeight;
    req.format = flip::kFourccBgra; req.planes = 1;
    req.flags = kPianoDpuFlipFlagCursorPresent;
    req.cursorSurface = &cur0; req.cursorMemory = &curMem0;
    req.cursorRowBytes = 256; req.cursorWidth = req.cursorHeight = 64;
    req.cursorSrcW = req.cursorSrcH = 64; req.cursorDstX = 100; req.cursorDstY = 100;
    CHECK(f.request(req, true) == kPianoDpuFlipFault && f.state == flip::State::failed && f.revertComplete);
  }
}

static void testRevertFullRestoreAndReadbackMismatch() {
  const uint64_t vig0 = kMdp + kPipes[0].base;
  const uint64_t vig1 = kMdp + kPipes[1].base;
  const uint64_t dma0 = kMdp + kPipes[2].base;
  const uint64_t dma1 = kMdp + kPipes[3].base;
  const uint64_t ctl0 = kMdp + kCtlBase;

  auto seedCursorBoot = [&](Sm8635Model &m) {
    m.useVigSplash();
    for (uint64_t pb : {dma0, dma1}) {
      m.mmio[pb + kFetchConfig] = 0x87u;
      m.mmio[pb + kQosCtrl] = 0x11u;
      for (unsigned j = 0; j < 5; ++j) m.mmio[pb + cursor::kQosOffsets[j]] = 0x1000u + j;
      for (uint32_t ext : cursor::kPixExtOffsets) {
        m.mmio[pb + ext] = 0u;
        m.mmio[pb + ext + 4] = 0u;
        m.mmio[pb + ext + 8] = 0u;
      }
    }
    for (unsigned j = 0; j < 5; ++j) m.mmio[vig0 + cursor::kQosOffsets[j]] = 0x2000u + j;
  };

  auto startWithActiveCursor = [&](Sm8635Model &m, flip::Flipper<Sm8635Model> &f) {
    seedCursorBoot(m);
    Survey s;
    s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
    surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
    SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });
    f.cfg.level = 4;
    f.cfg.cursorEnabled = true;
    f.cfg.ubwcEnabled = true;
    f.cfg.cursorWarmupUbwcFlips = 0;  // isolate revert readback test from warmup gate
    f.cfg.cursorCopyQos = true;
    CHECK(f.ladder(s, sm, false));
    int base0 = 1, baseMem0 = 11, cur0 = 100, curMem0 = 110;
    PianoDpuFlipRequest req{};
    req.size = sizeof(req); req.version = kPianoDpuFlipVersion;
    req.surface = &base0; req.memory = &baseMem0;
    req.format = flip::kFourccBgra; req.planes = 2;
    req.width = kPanelWidth; req.height = kPanelHeight;
    req.offset = 0x24000u; req.rowBytes = 12800u;
    req.metaOffset = 0u; req.metaRowBytes = 256u;
    req.flags = kPianoDpuFlipFlagUbwc4 | kPianoDpuFlipFlagCursorPresent;
    req.cursorSurface = &cur0; req.cursorMemory = &curMem0;
    req.cursorRowBytes = 256; req.cursorWidth = req.cursorHeight = 64;
    req.cursorSrcW = req.cursorSrcH = 64; req.cursorDstX = 1580; req.cursorDstY = 100;
    CHECK(f.request(req, true) == kPianoDpuFlipShown);
  };

  // 1. Clean full revert restores DMA0/DMA1 (including QoS & pixext), LM, CTL, VIG0/VIG1, and MDSS UBWC.
  {
    Sm8635Model m;
    flip::Flipper<Sm8635Model> f(m);
    std::vector<uint64_t> pageBuf(smmu::kSlotPages);
    f.pages = pageBuf.data();
    startWithActiveCursor(m, f);
    // Simulate unexpected dirty pixext values on DMA0 before revert.
    m.mmio[dma0 + cursor::kPixExtOffsets[0] + 8] = 0x00400014u;
    f.revert("full restore verification");
    CHECK(f.revertComplete && f.st.revertReadbackMismatches == 0 && f.st.revertMismatchEvents == 0);
    CHECK(!f.smmuOn && f.slots.used() == 0 && f.cursorSlots.used() == 0);
    for (uint64_t pb : {dma0, dma1}) {
      CHECK(m.mmio[pb + kSrc0Addr] == 0u && m.mmio[pb + kSrcSize] == 0u && m.mmio[pb + kOpMode] == 0u);
      CHECK(m.mmio[pb + kFetchConfig] == 0x87u && m.mmio[pb + kQosCtrl] == 0x11u);
      for (unsigned j = 0; j < 5; ++j) CHECK(m.mmio[pb + cursor::kQosOffsets[j]] == 0x1000u + j);
      for (uint32_t ext : cursor::kPixExtOffsets)
        CHECK(m.mmio[pb + ext] == 0u && m.mmio[pb + ext + 4] == 0u && m.mmio[pb + ext + 8] == 0u);
    }
    CHECK(m.mmio[vig0 + kUbwcStatic] == 0xc0000101u && m.mmio[vig1 + kUbwcStatic] == 0xc0000101u);
    CHECK(m.mmio[vig0 + kOpMode] == 0x80000000u && m.mmio[vig1 + kOpMode] == 0x80000000u);
    CHECK(m.mmio[vig0 + kFetchConfig] == 0x87u && m.mmio[vig1 + kFetchConfig] == 0x87u);
    CHECK(m.mmio[vig0 + kSrc2Addr] == 0u && m.mmio[vig1 + kSrc2Addr] == 0u);
  }

  // 2. Revert when cursor was already hidden still forces full DMA/VIG/LM/CTL restore & verification.
  {
    Sm8635Model m;
    flip::Flipper<Sm8635Model> f(m);
    std::vector<uint64_t> pageBuf(smmu::kSlotPages);
    f.pages = pageBuf.data();
    startWithActiveCursor(m, f);
    // Hide cursor first, then switch base back to linear, then tamper DMA1/VIG0 registers.
    int base0 = 1, baseMem0 = 11;
    PianoDpuFlipRequest req{};
    req.size = sizeof(req); req.version = kPianoDpuFlipVersion;
    req.surface = &base0; req.memory = &baseMem0;
    req.rowBytes = kSplashStride; req.width = kPanelWidth; req.height = kPanelHeight;
    req.format = flip::kFourccBgra; req.planes = 1;
    CHECK(f.request(req, true) == kPianoDpuFlipShown);
    m.mmio[dma0 + kOpMode] = 0xdeadbeefu;
    m.mmio[vig0 + kUbwcStatic] = flip::kUbwcStaticRgb4;
    f.revert("force restore after hide");
    CHECK(f.revertComplete && f.st.revertReadbackMismatches == 0);
    CHECK(m.mmio[dma0 + kOpMode] == 0u && m.mmio[vig0 + kUbwcStatic] == 0xc0000101u);
  }

  // 3. Readback mismatch injection across DMA0, pixext, LM, CTL, VIG, and MDSS keeps SMMU & slots retained.
  const std::vector<uint64_t> faultRegs = {
      dma0 + kSrc0Addr,
      dma0 + kOpMode,
      dma0 + cursor::kPixExtOffsets[0] + 8,
      kMdp + kLmBase + lmStage(0) + kLmBlendOp,
      ctl0 + kCtlLayerBase,
      vig0 + kUbwcStatic,
      kMdss + kMdssUbwcStatic,
  };
  for (uint64_t badPa : faultRegs) {
    Sm8635Model m;
    flip::Flipper<Sm8635Model> f(m);
    std::vector<uint64_t> pageBuf(smmu::kSlotPages);
    f.pages = pageBuf.data();
    startWithActiveCursor(m, f);
    m.readOverrides[badPa] = 0xbad00001u;
    f.revert("injected readback mismatch");
    CHECK(!f.revertComplete);
    CHECK(f.st.revertReadbackMismatches >= 1 && f.st.revertMismatchEvents == 1);
    CHECK(m.revertMismatchLines >= 1);
    CHECK(f.smmuOn && f.slots.used() == 1 && f.cursorSlots.used() == 1);
  }
}

struct Sm8635SlicesIo {
  Sm8635Model &m;
  bool allowModeTiming = false;
  bool injectUnderrun = false;
  std::vector<uint32_t> dcsWrites[2];
  uint32_t frameUs(uint64_t period) const {
    return uint32_t((period * 1000000ull + modes::kPixelClockHz / 2) / modes::kPixelClockHz);
  }
  uint32_t rd(uint64_t pa) {
    return m.rd(pa);
  }
  bool wr(uint64_t pa, uint32_t v) {
    if (!slices::storeAllowed(pa, v, allowModeTiming)) return false;
    // Model DSI INTR_CTRL bit 0 (CMD_DMA_DONE) as write-one-to-clear like real DSI 6G hardware.
    for (unsigned l = 0; l < 2; ++l) {
      if (pa == slices::dsiReg(l, kDsiIntrCtrl)) {
        const uint32_t old = m.mmio[pa];
        m.mmio[pa] = (v & ~panel::kIntDmaDone) | ((old & panel::kIntDmaDone) & ~(v & panel::kIntDmaDone));
        return true;
      }
    }
    m.wr(pa, v);
    if (pa == slices::intfReg(1, kIntfVsyncPeriod) && v) {
      m.framePeriodUs = frameUs(v);
      if (m.nextFrameUs > m.nowUsVal + m.framePeriodUs) m.nextFrameUs = m.nowUsVal + m.framePeriodUs;
    }
    if (injectUnderrun && pa == slices::ctlReg(0, kCtlFlush) && (v & slices::kFlushIntf)) {
      m.topIntrStatus |= flip::kUnderrunBits;
      injectUnderrun = false;
    }
    for (unsigned l = 0; l < 2; ++l) {
      if (pa == slices::dsiReg(l, slices::kDsiTpgFifo))
        dcsWrites[l].push_back(v);
      if (pa == slices::dsiReg(l, slices::kDsiTrigDma) && v == 1u)
        m.mmio[slices::dsiReg(l, kDsiIntrCtrl)] |= panel::kIntDmaDone;
    }
    return true;
  }
  void delayUs(uint32_t us) { m.delayUs(us); }
  void sleepMs(uint32_t ms) { m.sleepMs(ms); }
  uint64_t nowUs() const { return m.nowUs(); }
  uintptr_t irqOff() { return 0; }
  void irqRestore(uintptr_t) {}
  uint32_t modeUnderruns() { return rd(kMdp + kTopIntrStatus) & flip::kUnderrunBits; }
  bool clearModeUnderruns() {
    if (rd(kMdp + kTopIntrStatus) & flip::kUnderrunBits)
      return wr(kMdp + slices::kTopIntrClear, flip::kUnderrunBits);
    return true;
  }
  bool voteModeBandwidth(const Mode &) { return true; }
};

static void seedCsotO81Timings(Sm8635Model &m) {
  // Exact CSOT O81 120 Hz words from w53-dbgc.log (htotal=572, vtotal=2310, progFetch=0x0013f18d).
  for (unsigned l = 0; l < 2; ++l) {
    const uint64_t ib = kMdp + kIntfBase + kIntfStride * (l + 1);
    const uint64_t db = kDsi[l];
    m.mmio[ib + kIntfConfig] = 0x80800000u;
    m.mmio[ib + kIntfHsyncCtl] = 0x023c0010u;
    m.mmio[ib + kIntfVsyncPeriod] = 0x00142968u;
    m.mmio[ib + kIntfVsyncWidth] = 0x00000478u;
    m.mmio[ib + kIntfDispVStart] = 0x00014ab0u;
    m.mmio[ib + kIntfDispVEnd] = 0x0013ef4fu;
    m.mmio[ib + kIntfDispHctl] = 0x01ca0020u;
    m.mmio[ib + kIntfProgFetch] = 0x0013f18du;
    m.mmio[ib + kIntfLineCount] = 400u;
    m.mmio[db + kDsiCtrl] = 0x000001f7u;
    m.mmio[db + kDsiTotal] = 0x0905023bu;
    m.mmio[db + kDsiActiveH] = 0x01cb0020u;
    m.mmio[db + kDsiActiveV] = 0x08ec0094u;
    m.mmio[db + slices::kDsiTrigCtrl] = 0x00000004u;
  }
  m.framePeriodUs = 8333;
  m.nextFrameUs = m.nowUsVal + 8333;
}

static void testSm8635RefreshAnd144HzModes() {
  CHECK(modes::kPixelClockHz == 158558400ULL);
  CHECK(slices::kVActiveEnd == 2284u);
  for (const auto &mode : kModes)
    CHECK(modes::rateForTotals(mode.hz == 144u ? 477u : 572u, 2284u + mode.vfp) == mode.hz);
  CHECK(!modes::rateForTotals(477u, 4620u) && !modes::rateForTotals(572u, 2311u));
  CHECK(!modes::sameGroup(*modes::modeByHz(30u), *modes::modeByHz(120u)));
  CHECK(modes::sameGroup(kModes[0], kModes[1]));    // 120 <-> 60: VFP only, no DCS
  CHECK(!modes::sameGroup(kModes[0], kModes[2]));   // 120 <-> 144: requires O81 rate-group DCS
  const modes::RateGroup rg120 = modes::rateGroup(kModes[0], false);
  const modes::RateGroup rg144 = modes::rateGroup(kModes[2], false);
  CHECK(rg120.count == 4u && rg120.w[2].command == 0xb2u && rg120.w[2].param == 0x91u &&
        rg120.w[3].command == 0xb3u && rg120.w[3].param == 0x40u);
  CHECK(rg144.count == 4u && rg144.w[2].command == 0xb2u && rg144.w[2].param == 0x00u &&
        rg144.w[3].command == 0xb3u && rg144.w[3].param == 0x00u);

  Sm8635Model m;
  seedCsotO81Timings(m);
  Sm8635SlicesIo io{m, false, false, {}};

  const slices::LivePath lp = slices::readPath(io, true);
  CHECK(lp.ok && lp.ctl == 0 && lp.link[0].htotal == 572u && lp.link[0].vtotal == 2310u);
  CHECK(refresh::refuse(lp) == nullptr);  // programmable fetch ON is supported on SM8635!

  // 120 -> 60 Hz VFP switch updates PROG_FETCH_START = 4595 * 572 + 1 = 0x281af5
  refresh::Options ro{};
  ro.measureMs = 60;
  // Live FDT lists CTL offsets relative to MDSS. The driver uses MDP = MDSS + 0x1000.
  static_assert(slices::ctlReg(0, 0) == kMdss + 0x16000 && slices::ctlReg(3, 0) == kMdss + 0x19000);
  const auto pl = refresh::plan(lp, slices::kVtotal60, ro.db);
  CHECK(pl.frameCount == 12 && pl.afterCount == 2);
  unsigned lines = 0;
  refresh::describePlan(pl, 60, [&](const char *fmt, auto... args) {
    char line[128];
    const int len = snprintf(line, sizeof line, fmt, args...);
    CHECK(len > 0 && size_t(len) < sizeof line);
    ++lines;
    if (lines == 12) CHECK(strstr(line, "frame 11/12 0xae16110=00000006"));
    if (lines == 13) CHECK(strstr(line, "frame 12/12 0xae16018=80000000"));
    if (lines == 14) CHECK(strstr(line, "after 1/2 0xae941ec=00000000"));
    if (lines == 15) CHECK(strstr(line, "after 2/2 0xae961ec=00000000"));
    if (lines == 16) CHECK(strstr(line, "plan end 60 Hz, 14 stores (nothing written)"));
  });
  CHECK(lines == 16);
  refresh::Switch sw60 = refresh::switchTo(io, lp, slices::kVtotal60, ro);
  CHECK(sw60.ok && !sw60.reverted && sw60.refused == 0);
  CHECK(sw60.progFetch[0] == 4595u * 572u + 1u && sw60.progFetch[1] == 4595u * 572u + 1u);
  CHECK(sw60.rate.milliHz >= 58800u && sw60.rate.milliHz <= 61200u);

  // 60 -> 120 Hz back restores PROG_FETCH_START = 0x0013f18d
  const slices::LivePath lp60 = slices::readPath(io, true);
  refresh::Switch sw120 = refresh::switchTo(io, lp60, slices::kVtotal120, ro);
  CHECK(sw120.ok && sw120.progFetch[0] == 0x0013f18du);
  CHECK(sw120.rate.milliHz >= 117600u && sw120.rate.milliHz <= 122400u);

  // The VFP path must never sleep through the measurement with the flip lock
  // held. A drained underrun IRQ must still force a second guarded transaction.
  for (unsigned trial = 0; trial < 4; ++trial) {
    Sm8635Model idle;
    seedCsotO81Timings(idle);
    struct Checked : Sm8635SlicesIo {
      bool locked = false;
      uint32_t longSleeps = 0;
      bool wr(uint64_t addr, uint32_t val) {
        CHECK(locked);
        return Sm8635SlicesIo::wr(addr, val);
      }
      void sleepMs(uint32_t ms) {
        if (ms >= 30) {
          CHECK(!locked);
          ++longSleeps;
        }
        Sm8635SlicesIo::sleepMs(ms);
      }
    } guarded{{idle, false, false, {}}};
    const auto before = slices::readPath(guarded, true);
    unsigned epochReads = 0, sections = 0;
    uint64_t lockUs = 0;
    auto locked = [&](auto fn) {
      CHECK(!guarded.locked);
      ++sections;
      const auto start = guarded.nowUs();
      guarded.locked = true;
      fn();
      guarded.locked = false;
      lockUs += guarded.nowUs() - start;
    };
    auto epoch = [&]() { return trial == 2 && ++epochReads > 1 ? 1u : 0u; };
    guarded.injectUnderrun = trial == 3;
    const auto result = refresh::switchGuarded(guarded, before, slices::kVtotal60, ro,
                                               locked, [&]() { return trial != 1; }, epoch);
    CHECK(result.ok == (trial == 0));
    CHECK(result.cancelled == (trial == 1));
    CHECK(result.reverted == (trial >= 2));
    CHECK(result.revertOk == (trial >= 2));
    CHECK(sections == (trial >= 2 ? 3u : 2u));
    CHECK(guarded.longSleeps == (trial >= 2 ? 2u : trial == 1 ? 0u : 1u));
    CHECK(trial != 1 || !result.stores);
    if (trial == 0) {
      CHECK(lockUs < 20000);
      printf("O81 model 120->60: %llu us flip lock / %llu us total\n",
             (unsigned long long)lockUs, (unsigned long long)guarded.nowUs());
    }
    const auto after = slices::readPath(guarded, true);
    for (unsigned i = 0; i < 2; ++i) {
      CHECK(after.link[i].vtotal == (trial == 0 ? slices::kVtotal60 : slices::kVtotal120));
      CHECK(guarded.dcsWrites[i].empty());
    }
  }

  // 120 -> 144 Hz candidate HFP mode switch (htotal=477, vtotal=2310, progFetch=2285*477+1=0x10a19a)
  io.dcsWrites[0].clear();
  io.dcsWrites[1].clear();
  io.allowModeTiming = true;
  modes::Options mo{};
  mo.hwGatedAhb = true;
  mo.fixedHz = 144;
  bool invalidated = false;
  const modes::Result mr144 = modes::switchTo(io, 144, mo, [&]() { invalidated = true; }, []() {});
  CHECK(!mr144.why && invalidated && mr144.from == 120);
  CHECK(m.rd(slices::intfReg(1, kIntfHsyncCtl)) == ((477u << 16) | 16u));
  CHECK(m.rd(slices::intfReg(1, kIntfProgFetch)) == 2285u * 477u + 1u);
  CHECK(m.rd(slices::dsiReg(0, kDsiTotal)) == ((2309u << 16) | 476u));
  // Verify exact CSOT O81 timing@144 DCS sequence sent on BOTH links (ff 10, fb 01, b2 00, b3 00).
  for (unsigned l = 0; l < 2; ++l) {
    CHECK(io.dcsWrites[l].size() == 4u);
    if (io.dcsWrites[l].size() == 4u) {
      CHECK(io.dcsWrites[l][0] == modes::shortWrite(0xffu, 0x10u));
      CHECK(io.dcsWrites[l][1] == modes::shortWrite(0xfbu, 0x01u));
      CHECK(io.dcsWrites[l][2] == modes::shortWrite(0xb2u, 0x00u));
      CHECK(io.dcsWrites[l][3] == (modes::shortWrite(0xb3u, 0x00u) | 0x80000000u));
    }
  }

  // Verify classify recognizes 144 Hz and an injected underrun reverts cleanly back to 144 Hz
  // after sending 120 Hz DCS (b2 91, b3 40) and restoring 144 Hz DCS (b2 00, b3 00).
  const slices::LivePath lp144 = slices::readPath(io, true);
  modes::LinkLive live[2] = {modes::readTiming(io, lp144.link[0], 0), modes::readTiming(io, lp144.link[1], 1)};
  CHECK(modes::classify(live).hz == 144u);

  io.dcsWrites[0].clear();
  io.dcsWrites[1].clear();
  io.injectUnderrun = true;
  mo.fixedHz = 120;
  mo.allowUnqualified = true;
  const modes::Result mrRevert = modes::switchTo(io, 120, mo, []() {}, []() {});
  CHECK(mrRevert.reverted && !mrRevert.restoreWhy);
  for (unsigned l = 0; l < 2; ++l) {
    CHECK(io.dcsWrites[l].size() == 8u);
    if (io.dcsWrites[l].size() == 8u) {
      CHECK(io.dcsWrites[l][2] == modes::shortWrite(0xb2u, 0x91u));
      CHECK(io.dcsWrites[l][3] == (modes::shortWrite(0xb3u, 0x40u) | 0x80000000u));
      CHECK(io.dcsWrites[l][6] == modes::shortWrite(0xb2u, 0x00u));
      CHECK(io.dcsWrites[l][7] == (modes::shortWrite(0xb3u, 0x00u) | 0x80000000u));
    }
  }
  io.injectUnderrun = false;
  const slices::LivePath lpRestored = slices::readPath(io, true);
  modes::LinkLive liveRestored[2] = {modes::readTiming(io, lpRestored.link[0], 0), modes::readTiming(io, lpRestored.link[1], 1)};
  CHECK(modes::classify(liveRestored).hz == 144u);
}

static void testZ62aPicker120_90_60_120RoundTrip() {
  // Verify default picker modes {60, 120} round-trip cleanly with allowUnqualified=false
  // and allowModeTiming=false (no piano-dpu-modes boot-arg required when refreshDb != 0).
  // 90 Hz is excluded from the default picker (removed after Z62c/Z62d CSOT O81 panel blanking).
  CHECK(modes::isPickerModeHz(60u));
  CHECK(!modes::isPickerModeHz(90u));
  CHECK(modes::isPickerModeHz(120u));
  CHECK(!modes::isPickerModeHz(144u));
  CHECK(!modes::isPickerModeHz(48u));
  CHECK(!modes::isPickerModeHz(30u));

  Sm8635Model m;
  seedCsotO81Timings(m);
  Sm8635SlicesIo io{m, false, false, {}};
  io.allowModeTiming = false;  // matches default storeAllowed() with piano-dpu-modes omitted

  auto doStep = [&](unsigned toHz, unsigned expectFrom, size_t expectDcs, uint8_t b2, uint8_t b3, bool allowUnqual = false) {
    io.dcsWrites[0].clear();
    io.dcsWrites[1].clear();
    modes::Options mo{};
    mo.hwGatedAhb = true;
    mo.allowUnqualified = allowUnqual;
    mo.fixedHz = toHz;
    bool invalidated = false;
    const modes::Result r = modes::switchTo(io, toHz, mo, [&]() { invalidated = true; }, []() {});
    CHECK(!r.why && !r.reverted && r.from == expectFrom && invalidated);
    const slices::LivePath lp = slices::readPath(io, true);
    modes::LinkLive live[2] = {modes::readTiming(io, lp.link[0], 0), modes::readTiming(io, lp.link[1], 1)};
    CHECK(modes::classify(live).hz == toHz);
    for (unsigned l = 0; l < 2; ++l) {
      CHECK(io.dcsWrites[l].size() == expectDcs);
      if (expectDcs == 4u && io.dcsWrites[l].size() == 4u) {
        CHECK(io.dcsWrites[l][0] == modes::shortWrite(0xffu, 0x10u));
        CHECK(io.dcsWrites[l][1] == modes::shortWrite(0xfbu, 0x01u));
        CHECK(io.dcsWrites[l][2] == modes::shortWrite(0xb2u, b2));
        CHECK(io.dcsWrites[l][3] == (modes::shortWrite(0xb3u, b3) | 0x80000000u));
      }
    }
  };

  // Default picker round-trip: 120 -> 60 -> 120 (pure VFP, zero DCS).
  doStep(60u, 120u, 0u, 0x00u, 0x00u);
  doStep(120u, 60u, 0u, 0x00u, 0x00u);
  // Explicit allowUnqualified still exercises 90 Hz hardware model cleanly.
  doStep(90u, 120u, 4u, 0x00u, 0x80u, true);
  doStep(60u, 90u, 4u, 0x91u, 0x40u, true);
  doStep(120u, 60u, 0u, 0x00u, 0x00u);
  doStep(60u, 120u, 0u, 0x00u, 0x00u);
  doStep(90u, 60u, 4u, 0x00u, 0x80u, true);
  doStep(120u, 90u, 4u, 0x91u, 0x40u, true);

  // 144 Hz remains fail-closed / opt-in: unqualified from=144 stays rejected.
  {
    io.allowModeTiming = true;
    modes::Options mo{};
    mo.hwGatedAhb = true;
    mo.allowUnqualified = false;
    mo.fixedHz = 144u;
    const modes::Result mr144 = modes::switchTo(io, 144u, mo, []() {}, []() {});
    CHECK(!mr144.why);
    mo.fixedHz = 120u;
    const modes::Result mrFrom144 = modes::switchTo(io, 120u, mo, []() {}, []() {});
    CHECK(mrFrom144.why && strcmp(mrFrom144.why, "the inherited mode is not qualified for the boot switch") == 0);
  }
}

struct WidePorchSlicesIo : Sm8635SlicesIo {
  uint64_t dmaDelayUs = 0;
  uint64_t dmaReadyAtUs[2] = {};
  bool dmaPending[2] = {};
  unsigned sleepCountDuringDma = 0;
  bool failFirstDma = false;
  bool failFirstAck = false;
  std::vector<uint32_t> dsiTotalAtTrig = {};

  uint32_t rd(uint64_t pa) {
    for (unsigned l = 0; l < 2; ++l) {
      if (dmaPending[l] && m.nowUs() >= dmaReadyAtUs[l]) {
        dmaPending[l] = false;
        m.mmio[slices::dsiReg(l, kDsiIntrCtrl)] |= panel::kIntDmaDone;
        if (failFirstAck && l == 0) {
          m.mmio[slices::dsiReg(l, panel::kDsiAckErr)] |= 1u;
          failFirstAck = false;
        }
      }
    }
    return Sm8635SlicesIo::rd(pa);
  }
  bool wr(uint64_t pa, uint32_t v) {
    for (unsigned l = 0; l < 2; ++l) {
      if (pa == slices::dsiReg(l, slices::kDsiTrigDma) && v == 1u) {
        if (l == 0) dsiTotalAtTrig.push_back(m.rd(slices::dsiReg(0, kDsiTotal)));
        if (dmaDelayUs || failFirstDma) {
          dmaPending[l] = true;
          const uint64_t d = failFirstDma ? 60000u : dmaDelayUs;
          dmaReadyAtUs[l] = m.nowUs() + d;
          if (l == 1) failFirstDma = false;
          return true;
        }
      }
    }
    return Sm8635SlicesIo::wr(pa, v);
  }
  void sleepMs(uint32_t ms) {
    if (dmaPending[0] || dmaPending[1]) {
      ++sleepCountDuringDma;
      // Model XNU IOSleep(1) oversleeping by 4 ms under load.
      m.advanceTo(m.nowUsVal + uint64_t(ms) * 4000ull);
      return;
    }
    Sm8635SlicesIo::sleepMs(ms);
  }
};

static void testZ62cModeSwitchWidePorchAndSpin() {
  // 1. 120 -> 90 Hz: DMA takes 500 us (> old 250 us spin cutoff). Must keep tight-polling
  //    inside the 90 Hz porch without calling sleepMs(1), and succeed cleanly.
  {
    Sm8635Model m;
    seedCsotO81Timings(m);
    WidePorchSlicesIo io{{m, false, false, {}}};
    io.dmaDelayUs = 500u;
    modes::Options mo{};
    mo.hwGatedAhb = true;
    mo.allowUnqualified = true;
    mo.fixedHz = 90u;
    const modes::Result r = modes::switchTo(io, 90u, mo, []() {}, []() {});
    CHECK(!r.why && !r.reverted && r.from == 120u);
    CHECK(io.sleepCountDuringDma == 0u);
    CHECK(io.dsiTotalAtTrig.size() == 1u && (io.dsiTotalAtTrig[0] >> 16) == 3079u);
    CHECK(r.dcsDiag.valid && r.dcsDiag.elapsedUs >= 500u && r.dcsDiag.elapsedUs < r.dcsDiag.blankUs);

    // 2. 90 -> 120 Hz: must send 120 Hz DCS while STILL in 90 Hz wide porch (vtotal=3080),
    //    BEFORE shrinking timing down to 2310 (26-line VFP).
    io.dsiTotalAtTrig.clear();
    io.sleepCountDuringDma = 0u;
    mo.fixedHz = 120u;
    const modes::Result rBack = modes::switchTo(io, 120u, mo, []() {}, []() {});
    CHECK(!rBack.why && !rBack.reverted && rBack.from == 90u);
    CHECK(io.sleepCountDuringDma == 0u);
    CHECK(io.dsiTotalAtTrig.size() == 1u && (io.dsiTotalAtTrig[0] >> 16) == 3079u);
    const slices::LivePath lp = slices::readPath(io, true);
    modes::LinkLive live[2] = {modes::readTiming(io, lp.link[0], 0), modes::readTiming(io, lp.link[1], 1)};
    CHECK(modes::classify(live).hz == 120u);
  }

  // 3. SM8635 DSI 6G v2.8 next-frame completion: DMA finishes cleanly at ~blankUs + 9.2 ms
  //    (inside the following frame's VFP) with done=1/1, ack=0. Must succeed cleanly.
  {
    Sm8635Model m;
    seedCsotO81Timings(m);
    WidePorchSlicesIo io{{m, false, false, {}}};
    io.dmaDelayUs = 11500u;
    modes::Options mo{};
    mo.hwGatedAhb = true;
    mo.allowUnqualified = true;
    mo.fixedHz = 90u;
    const modes::Result r = modes::switchTo(io, 90u, mo, []() {}, []() {});
    CHECK(!r.why && !r.reverted && r.dcsDiag.valid && r.dcsDiag.done[0] && r.dcsDiag.done[1]);
    CHECK(r.dcsDiag.elapsedUs >= r.dcsDiag.blankUs);
    const slices::LivePath lp = slices::readPath(io, true);
    modes::LinkLive live[2] = {modes::readTiming(io, lp.link[0], 0), modes::readTiming(io, lp.link[1], 1)};
    CHECK(modes::classify(live).hz == 90u);
  }

  // 4. 120 -> 90 Hz failure rollback (ACK error): restore must send 120 Hz DCS while STILL
  //    in 90 Hz wide porch (vtotal=3080), THEN shrink back to 2310, populating both diags.
  {
    Sm8635Model m;
    seedCsotO81Timings(m);
    WidePorchSlicesIo io{{m, false, false, {}}};
    io.dmaDelayUs = 400u;
    io.failFirstAck = true;
    modes::Options mo{};
    mo.hwGatedAhb = true;
    mo.allowUnqualified = true;
    mo.fixedHz = 90u;
    const modes::Result r = modes::switchTo(io, 90u, mo, []() {}, []() {});
    CHECK(r.why && r.reverted && !r.restoreWhy);
    CHECK(r.dcsDiag.valid && r.restoreDcsDiag.valid);
    CHECK(io.dsiTotalAtTrig.size() == 2u);
    if (io.dsiTotalAtTrig.size() == 2u) {
      CHECK((io.dsiTotalAtTrig[0] >> 16) == 3079u);
      CHECK((io.dsiTotalAtTrig[1] >> 16) == 3079u);
    }
    const slices::LivePath lp = slices::readPath(io, true);
    modes::LinkLive live[2] = {modes::readTiming(io, lp.link[0], 0), modes::readTiming(io, lp.link[1], 1)};
    CHECK(modes::classify(live).hz == 120u);
  }

  // 5. 120 -> 90 Hz hard timeout (50 ms): controller still owns FIFO so restore skips DCS,
  //    yet stageTiming() MUST still restore INTF/DSI timing back to 120 Hz.
  {
    Sm8635Model m;
    seedCsotO81Timings(m);
    WidePorchSlicesIo io{{m, false, false, {}}};
    io.dmaDelayUs = 400u;
    io.failFirstDma = true;
    modes::Options mo{};
    mo.hwGatedAhb = true;
    mo.allowUnqualified = true;
    mo.fixedHz = 90u;
    const modes::Result r = modes::switchTo(io, 90u, mo, []() {}, []() {});
    CHECK(r.why && r.reverted && r.restoreWhy);
    const slices::LivePath lp = slices::readPath(io, true);
    modes::LinkLive live[2] = {modes::readTiming(io, lp.link[0], 0), modes::readTiming(io, lp.link[1], 1)};
    CHECK(modes::classify(live).hz == 120u);
  }

  // 4. 120 -> 60 -> 120 Hz: pure VFP (0 DCS packets) and 60 Hz rate verification spans >= 50 ms.
  {
    Sm8635Model m;
    seedCsotO81Timings(m);
    Sm8635SlicesIo io{m, false, false, {}};
    modes::Options mo{};
    mo.hwGatedAhb = true;
    mo.allowUnqualified = false;
    mo.fixedHz = 60u;
    const modes::Result r60 = modes::switchTo(io, 60u, mo, []() {}, []() {});
    CHECK(!r60.why && !r60.reverted && r60.from == 120u);
    CHECK(io.dcsWrites[0].empty() && io.dcsWrites[1].empty());
    CHECK(r60.rate.lockstep && r60.rate.frames[0] >= 3u && r60.rate.us >= 48000u);
    mo.fixedHz = 120u;
    const modes::Result r120 = modes::switchTo(io, 120u, mo, []() {}, []() {});
    CHECK(!r120.why && !r120.reverted && r120.from == 60u);
    CHECK(io.dcsWrites[0].empty() && io.dcsWrites[1].empty());
  }
}

static void testVig2xQseedScaling() {
  // 0. Live winZ22-16k SM8635 QSEED version 0x3003 is accepted while unknown versions remain rejected.
  CHECK(scale::isSupportedQseed4Version(scale::kQseed4Sm8635Version));
  CHECK(scale::isSupportedQseed4Version(scale::kQseed4Version));
  CHECK(!scale::isSupportedQseed4Version(0x3005u));
  CHECK(!scale::isSupportedQseed4Version(0u));

  // 1. SM8635 2xViG (VIG0+VIG1) with QSEED4 version 0x3003/0x3004 enables scaleReady and fractional HiDPI flips.
  Sm8635Model m;
  m.useVigSplash();
  m.framePeriodUs = 8333;
  const uint64_t vig0 = kMdp + kPipes[0].base;
  const uint64_t vig1 = kMdp + kPipes[1].base;
  m.mmio[vig0 + 0xa00] = scale::kQseed4Sm8635Version;
  m.mmio[vig1 + 0xa00] = scale::kQseed4Sm8635Version;
  Survey s;
  s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
  surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
  SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });

  flip::Flipper<Sm8635Model> f(m);
  std::vector<uint64_t> pageBuf(smmu::kSlotPages);
  f.pages = pageBuf.data();
  f.cfg.level = 4;
  CHECK(f.ladder(s, sm, false));
  CHECK(f.path.count == 2u);
  CHECK(f.scaleReady);

  // Seamless global phase progression & pixel-extension continuity (99dd20d) across 2xViG split (0..1600, 1600..3200)
  // and 4-pipe split (0..800, 800..1600, 1600..2400, 2400..3200).
  const uint32_t fractionalSizes[][2] = {{2560, 1708}, {2400, 1602}, {2134, 1424}, {1600, 1068}};
  for (const auto &sz : fractionalSizes) {
    scale::Axis leftX, rightX, fullY;
    CHECK(scale::axis(sz[0], kPanelWidth, 0, kPanelWidth / 2, leftX, scale::kHalfSupportH));
    CHECK(scale::axis(sz[0], kPanelWidth, kPanelWidth / 2, kPanelWidth / 2, rightX, scale::kHalfSupportH));
    CHECK(scale::axis(sz[1], kPanelHeight, 0, kPanelHeight, fullY, scale::kHalfSupportV));
    CHECK(leftX.step == rightX.step);
    // Exact ROI partition [0, source) with zero overlap/gap.
    CHECK(leftX.first == 0u);
    CHECK(rightX.first == leftX.first + leftX.count);
    CHECK(rightX.first + rightX.count == sz[0]);
    // SW_PIX_EXT overfetch strictly bounded inside [0, source).
    CHECK(leftX.leftFtch == 0u && leftX.rightFtch > 0u);
    CHECK(rightX.leftFtch > 0u && rightX.rightFtch == 0u);
    CHECK(rightX.leftFtch <= rightX.first);
    CHECK(leftX.rightFtch <= sz[0] - leftX.first - leftX.count);
    CHECK(leftX.req == leftX.count + leftX.leftFtch + leftX.rightFtch);
    CHECK(rightX.req == rightX.count + rightX.leftFtch + rightX.rightFtch);
    // Exact global sample-grid continuity across the seam (last pixel of left -> first pixel of right = +step).
    const int64_t leftLast = (int64_t(leftX.first) << 21) + int64_t(leftX.phase) +
                             int64_t(kPanelWidth / 2 - 1) * int64_t(leftX.step);
    const int64_t rightFirst = (int64_t(rightX.first) << 21) + int64_t(rightX.phase);
    // Both fractional phases are modulo 2^21; check congruence mod 2^21 against leftLast + step.
    CHECK(((leftLast + int64_t(leftX.step) - rightFirst) & (int64_t(scale::kUnit) - 1)) == 0);
    // 4-pipe split partition continuity.
    uint32_t covered = 0;
    uint32_t prevStep = 0;
    for (unsigned p = 0; p < 4u; ++p) {
      scale::Axis qa;
      CHECK(scale::axis(sz[0], kPanelWidth, p * (kPanelWidth / 4), kPanelWidth / 4, qa, scale::kHalfSupportH));
      CHECK(qa.first == covered);
      CHECK(qa.leftFtch <= qa.first);
      CHECK(qa.rightFtch <= sz[0] - qa.first - qa.count);
      if (p) CHECK(qa.step == prevStep);
      prevStep = qa.step;
      covered += qa.count;
    }
    CHECK(covered == sz[0]);
  }

  // Flip a 150% HiDPI surface (2134x1424 -> 3200x2136) and verify both ViG pipes enable QSEED with continuous phase, preload & pix ext.
  int surf = 7, mem = 17;
  PianoDpuFlipRequest req{};
  req.size = sizeof(req);
  req.version = kPianoDpuFlipVersion;
  req.surface = &surf;
  req.memory = &mem;
  req.rowBytes = 2176u * 4u;
  req.width = 2134u;
  req.height = 1424u;
  req.sourceWidth = 2134u;
  req.sourceHeight = 1424u;
  req.format = flip::kFourccBgra;
  req.planes = 1;
  scale::Axis expL, expR, expY;
  CHECK(scale::axis(2134u, kPanelWidth, 0, kPanelWidth / 2, expL, scale::kHalfSupportH));
  CHECK(scale::axis(2134u, kPanelWidth, kPanelWidth / 2, kPanelWidth / 2, expR, scale::kHalfSupportH));
  CHECK(scale::axis(1424u, kPanelHeight, 0, kPanelHeight, expY, scale::kHalfSupportV));
  CHECK(f.request(req, true) == kPianoDpuFlipShown);
  CHECK(m.mmio[vig0 + 0xa04] == scale::kOpModeBilinearOpaque);
  CHECK(m.mmio[vig1 + 0xa04] == scale::kOpModeBilinearOpaque);
  const uint32_t expPreloadL = (expY.preload << 24) | (expL.preload << 16) | (expY.preload << 8) | expL.preload;
  const uint32_t expPreloadR = (expY.preload << 24) | (expR.preload << 16) | (expY.preload << 8) | expR.preload;
  CHECK(m.mmio[vig0 + 0xa20] == expPreloadL);
  CHECK(m.mmio[vig1 + 0xa20] == expPreloadR);
  CHECK(m.mmio[vig0 + 0xa40] == ((expY.req << 16) | expL.req));
  CHECK(m.mmio[vig1 + 0xa40] == ((expY.req << 16) | expR.req));
  CHECK(m.mmio[vig0 + 0xa90] == expL.phase);
  CHECK(m.mmio[vig1 + 0xa90] == expR.phase);
  CHECK(m.mmio[vig0 + 0x100] == ((uint32_t(expL.rightFtch) << 24) | (uint32_t(expL.leftFtch) << 8)));
  CHECK(m.mmio[vig1 + 0x100] == ((uint32_t(expR.rightFtch) << 24) | (uint32_t(expR.leftFtch) << 8)));
  // Scaled surface must fetch from t.base on both split ViG pipes (never double-offset by boot ps.offset[0]).
  CHECK(m.mmio[vig0 + kSrc0Addr] == smmu::slotIova(0));
  CHECK(m.mmio[vig1 + kSrc0Addr] == smmu::slotIova(0));
  CHECK((m.mmio[vig1 + kSrcXy] & 0xffffu) == expR.first);

  PianoDpuFlipRequest bootReq{};
  bootReq.size = sizeof(bootReq);
  bootReq.version = kPianoDpuFlipVersion;
  CHECK(f.toBoot(bootReq) == kPianoDpuFlipShown);
  CHECK(m.mmio[vig0 + 0xa04] == 0u);
  CHECK(m.mmio[vig1 + 0xa04] == 0u);

  // 2. Regression test: UBWC4 -> linear-scaled (with non-zero sourceX/sourceY and VIG1 ps.srcXy=1600) -> toBoot.
  //    restoreLinear must NOT clobber scale::program()'s kSrcXy or kOpMode (PE override bit 31).
  {
    Sm8635Model um;
    um.useVigSplash();
    um.framePeriodUs = 8333;
    um.mmio[vig0 + 0xa00] = scale::kQseed4Version;
    um.mmio[vig1 + 0xa00] = scale::kQseed4Version;
    um.mmio[vig1 + kSrc0Addr] = uint32_t(kSplash);
    um.mmio[vig1 + kSrcXy] = kPanelWidth / 2;   // 1600 (real boot ps.srcXy on right split ViG pipe)
    Survey su;
    su.clocks = surveyClocks([&](uint64_t pa) { return um.rd(pa); }, &su.loads, true);
    surveyDpu(su, [&](uint64_t pa) { return um.rd(pa); });
    SmmuSurvey smu = surveySmmu(2, [&](uint32_t off) { return um.smmuRd(off); });

    flip::Flipper<Sm8635Model> fu(um);
    fu.pages = pageBuf.data();
    fu.cfg.level = 4;
    fu.cfg.ubwcEnabled = true;
    CHECK(fu.ladder(su, smu, false));
    CHECK(fu.path.count == 2u && fu.scaleReady);

    // Step A: Unscaled UBWC4 flip.
    int uSurf = 21, uMem = 31;
    PianoDpuFlipRequest uReq{};
    uReq.size = sizeof(uReq);
    uReq.version = kPianoDpuFlipVersion;
    uReq.surface = &uSurf;
    uReq.memory = &uMem;
    uReq.flags = kPianoDpuFlipFlagUbwc4;
    uReq.format = flip::kFourccBgra;
    uReq.planes = 2;
    uReq.width = kPanelWidth;
    uReq.height = kPanelHeight;
    uReq.rowBytes = uint32_t(flip::alignUp64(kPanelWidth * 4, 256));
    uReq.metaRowBytes = uint32_t(flip::alignUp64((kPanelWidth + 15) / 16, 64));
    uReq.metaOffset = 0;
    uReq.offset = 0x100000;
    CHECK(fu.request(uReq, true) == kPianoDpuFlipShown);
    CHECK((um.mmio[vig0 + kOpMode] & flip::kOpModeBwcEn) != 0u);
    CHECK((um.mmio[vig1 + kOpMode] & flip::kOpModeBwcEn) != 0u);

    // Step B: Transition directly UBWC4 -> linear-scaled (2134x1424 with sourceX=32, sourceY=16).
    int lSurf = 22, lMem = 32;
    PianoDpuFlipRequest lReq{};
    lReq.size = sizeof(lReq);
    lReq.version = kPianoDpuFlipVersion;
    lReq.surface = &lSurf;
    lReq.memory = &lMem;
    lReq.format = flip::kFourccBgra;
    lReq.planes = 1;
    lReq.width = 2200u;
    lReq.height = 1480u;
    lReq.sourceX = 32u;
    lReq.sourceY = 16u;
    lReq.sourceWidth = 2134u;
    lReq.sourceHeight = 1424u;
    lReq.rowBytes = 2240u * 4u;
    CHECK(fu.request(lReq, true) == kPianoDpuFlipShown);
    scale::Axis expRL;
    CHECK(scale::axis(2134u, kPanelWidth, kPanelWidth / 2, kPanelWidth / 2, expRL, scale::kHalfSupportH));
    const uint32_t expectLeftXy = (16u << 16) | 32u;
    const uint32_t expectRightXy = (16u << 16) | (32u + expRL.first);
    CHECK(um.mmio[vig0 + kSrcXy] == expectLeftXy);
    CHECK(um.mmio[vig1 + kSrcXy] == expectRightXy);
    CHECK((um.mmio[vig0 + kOpMode] & flip::kOpModeBwcEn) == 0u);
    CHECK((um.mmio[vig1 + kOpMode] & flip::kOpModeBwcEn) == 0u);
    CHECK((um.mmio[vig0 + kOpMode] & (1u << 31)) != 0u);
    CHECK((um.mmio[vig1 + kOpMode] & (1u << 31)) != 0u);
    CHECK(um.mmio[vig0 + 0xa04] == scale::kOpModeBilinearOpaque);
    CHECK(um.mmio[vig1 + 0xa04] == scale::kOpModeBilinearOpaque);
    CHECK(um.mmio[vig0 + kSrc0Addr] == smmu::slotIova(1));
    CHECK(um.mmio[vig1 + kSrc0Addr] == smmu::slotIova(1));

    // Step C: Restore back to boot framebuffer -> exact boot kSrcXy and disabled QSEED.
    PianoDpuFlipRequest bReq{};
    bReq.size = sizeof(bReq);
    bReq.version = kPianoDpuFlipVersion;
    CHECK(fu.toBoot(bReq) == kPianoDpuFlipShown);
    CHECK(um.mmio[vig0 + kSrcXy] == 0u);
    CHECK(um.mmio[vig1 + kSrcXy] == kPanelWidth / 2);
    CHECK(um.mmio[vig0 + 0xa04] == 0u);
    CHECK(um.mmio[vig1 + 0xa04] == 0u);

    // Step D: Scaled UBWC4 flip (Z59b HiDPI 1422x949@2x = 2844x1898): must succeed, keep QSEED pixel-ext + BWC_EN,
    // and preserve QSEED split-pipe kSrcXy instead of overwriting with unscaled ps.originX (1600).
    int suSurf = 23, suMem = 33;
    PianoDpuFlipRequest suReq{};
    suReq.size = sizeof(suReq);
    suReq.version = kPianoDpuFlipVersion;
    suReq.surface = &suSurf;
    suReq.memory = &suMem;
    suReq.flags = kPianoDpuFlipFlagUbwc4;
    suReq.format = flip::kFourccBgra;
    suReq.planes = 2;
    suReq.width = 2844u;
    suReq.height = 1898u;
    suReq.sourceWidth = 2844u;
    suReq.sourceHeight = 1898u;
    suReq.rowBytes = 11520u;
    suReq.metaRowBytes = uint32_t(flip::alignUp64((2844u + 15u) / 16u, 64));
    suReq.metaOffset = 0u;
    suReq.offset = 0x100000u;
    CHECK(fu.request(suReq, true) == kPianoDpuFlipShown);
    scale::Axis expUsL, expUsR;
    CHECK(scale::axis(2844u, kPanelWidth, 0, kPanelWidth / 2, expUsL, scale::kHalfSupportH));
    CHECK(scale::axis(2844u, kPanelWidth, kPanelWidth / 2, kPanelWidth / 2, expUsR, scale::kHalfSupportH));
    CHECK(um.mmio[vig0 + kSrcXy] == expUsL.first);
    CHECK(um.mmio[vig1 + kSrcXy] == expUsR.first);
    CHECK((um.mmio[vig0 + kOpMode] & ((1u << 31) | flip::kOpModeBwcEn)) == ((1u << 31) | flip::kOpModeBwcEn));
    CHECK((um.mmio[vig1 + kOpMode] & ((1u << 31) | flip::kOpModeBwcEn)) == ((1u << 31) | flip::kOpModeBwcEn));
    CHECK(um.mmio[vig0 + 0xa04] == scale::kOpModeBilinearOpaque);
    CHECK(um.mmio[vig1 + 0xa04] == scale::kOpModeBilinearOpaque);

    // Step E: Transition scaled UBWC4 -> unscaled native UBWC4: QSEED disabled, boot kOpMode | BWC_EN and originX restored.
    CHECK(fu.request(uReq, true) == kPianoDpuFlipShown);
    CHECK(um.mmio[vig0 + kSrcXy] == 0u);
    CHECK(um.mmio[vig1 + kSrcXy] == kPanelWidth / 2);
    CHECK(um.mmio[vig0 + kOpMode] == (0x80000000u | flip::kOpModeBwcEn));
    CHECK(um.mmio[vig1 + kOpMode] == (0x80000000u | flip::kOpModeBwcEn));
    CHECK(um.mmio[vig0 + 0xa04] == 0u);
    CHECK(um.mmio[vig1 + 0xa04] == 0u);
  }

  // 3. Mismatched QSEED version on ViG pipe must fail closed (scaleReady = false).
  Sm8635Model bad;
  bad.useVigSplash();
  bad.mmio[vig0 + 0xa00] = 0x100au;
  bad.mmio[vig1 + 0xa00] = 0x100au;
  Survey sb;
  sb.clocks = surveyClocks([&](uint64_t pa) { return bad.rd(pa); }, &sb.loads, true);
  surveyDpu(sb, [&](uint64_t pa) { return bad.rd(pa); });
  SmmuSurvey smb = surveySmmu(2, [&](uint32_t off) { return bad.smmuRd(off); });
  flip::Flipper<Sm8635Model> fb(bad);
  fb.pages = pageBuf.data();
  fb.cfg.level = 4;
  CHECK(fb.ladder(sb, smb, false));
  CHECK(!fb.scaleReady);
}

static void testPageGranularity4kAnd16k() {
  uint32_t seenPn = 0;
  uint64_t seenPa = 0;
  // 4 KiB equivalence with pa >> 12 (exercises the real DpuFlip.h helpers)
  CHECK(flip::aperturePageForSize(0x880001000ull, 4096, [&](uint64_t p) { seenPa = p; return true; },
                                  [&](uint32_t pn) { seenPn = pn; return true; }));
  CHECK(seenPa == 0x880001000ull && seenPn == uint32_t(0x880001000ull >> 12));
  CHECK(!flip::aperturePageForSize(0x880001800ull, 4096, [](uint64_t) { return true; }, [](uint32_t) { return true; }));
  // 16 KiB CPU page: all four 4 KiB SMMU subpages (+0/+4K/+8K/+12K) map to the same ppnum_t;
  // non-4K-aligned offsets remain rejected; SMMU 4 KiB constants stay untouched.
  static_assert(smmu::kSlotBytes / 4096 == smmu::kSlotPages);
  constexpr uint64_t kBase16k = 0x880004000ull;
  const uint32_t expectedPn16k = uint32_t(kBase16k / 16384);
  for (uint64_t sub : {0x0000ull, 0x1000ull, 0x2000ull, 0x3000ull}) {
    seenPn = 0;
    seenPa = 0;
    const uint64_t subPa = kBase16k + sub;
    CHECK(flip::aperturePageForSize(subPa, 16384, [&](uint64_t p) { seenPa = p; return true; },
                                    [&](uint32_t pn) { seenPn = pn; return true; }));
    CHECK(seenPa == subPa && seenPn == expectedPn16k);
  }
  CHECK(!flip::aperturePageForSize(kBase16k + 0x0800ull, 16384, [](uint64_t) { return true; }, [](uint32_t) { return true; }));
  CHECK(!flip::aperturePageForSize(kBase16k + 0x1800ull, 16384, [](uint64_t) { return true; }, [](uint32_t) { return true; }));
  CHECK(!flip::aperturePageForSize(kBase16k + 0x3001ull, 16384, [](uint64_t) { return true; }, [](uint32_t) { return true; }));
  // Cached pmap_valid_page lookup deduplicates within a 16 KiB CPU page while still checking
  // arm_aperture_contains_pa() on every 4 KiB subpage (including holes inside the 16 KiB page).
  uint32_t lastPn = 0;
  bool havePn = false;
  unsigned containsCalls = 0, validCalls = 0;
  for (uint64_t sub : {0x0000ull, 0x1000ull, 0x2000ull, 0x3000ull}) {
    CHECK(flip::aperturePageCachedForSize(kBase16k + sub, 16384, lastPn, havePn,
                                          [&](uint64_t) { ++containsCalls; return true; },
                                          [&](uint32_t pn) { ++validCalls; return pn == expectedPn16k; }));
  }
  CHECK(containsCalls == 4 && validCalls == 1);
  // Next 16 KiB page triggers one new pmap_valid_page call.
  CHECK(flip::aperturePageCachedForSize(kBase16k + 0x4000ull, 16384, lastPn, havePn,
                                        [&](uint64_t) { ++containsCalls; return true; },
                                        [&](uint32_t pn) { ++validCalls; return pn == expectedPn16k + 1; }));
  CHECK(containsCalls == 5 && validCalls == 2);
  // A 4 KiB aperture hole inside the same cached 16 KiB CPU page must still fail.
  CHECK(!flip::aperturePageCachedForSize(kBase16k + 0x5000ull, 16384, lastPn, havePn,
                                         [&](uint64_t p) { return p != kBase16k + 0x5000ull; },
                                         [&](uint32_t) { ++validCalls; return true; }));
  CHECK(validCalls == 2);
  // Invalid page sizes and ppnum_t overflow rejected (including +12K inside max valid 16 KiB page)
  for (uint64_t bad : {0ull, 512ull, 2048ull, 12288ull, 16385ull}) {
    CHECK(!flip::validCpuPageSize(bad));
    CHECK(!flip::aperturePageForSize(0x880000000ull, bad, [](uint64_t) { return true; }, [](uint32_t) { return true; }));
  }
  CHECK(!flip::aperturePageForSize(uint64_t(UINT32_MAX + 1ull) * 4096ull, 4096, [](uint64_t) { return true; }, [](uint32_t) { return true; }));
  CHECK(flip::aperturePageForSize(uint64_t(UINT32_MAX + 1ull) * 4096ull, 16384, [](uint64_t) { return true; },
                                  [&](uint32_t pn) { seenPn = pn; return true; }));
  CHECK(seenPn == 0x40000000u);
  CHECK(flip::aperturePageForSize(uint64_t(UINT32_MAX) * 16384ull + 0x3000ull, 16384, [](uint64_t) { return true; },
                                  [&](uint32_t pn) { seenPn = pn; return true; }));
  CHECK(seenPn == UINT32_MAX);
  CHECK(!flip::aperturePageForSize(uint64_t(UINT32_MAX + 1ull) * 16384ull, 16384, [](uint64_t) { return true; }, [](uint32_t) { return true; }));
}

static void testDpuSmmuDirtyCleanAndTlb() {
  struct CleanRec {
    size_t offset;
    size_t bytes;
  };
  struct TlbOp {
    uint32_t off;
    uint8_t width;
    uint64_t val;
  };
  struct DpuSmmuIo {
    std::vector<TlbOp> ops;
    bool forceTimeout = false;
    uint32_t rd(uint32_t off) {
      if (off == 0x80000 + smmu::kTlbStatus) return forceTimeout ? 1u : 0u;
      return 0u;
    }
    void wr(uint32_t off, uint32_t v) { ops.push_back({off, 32, v}); }
    void wr64(uint32_t off, uint64_t v) { ops.push_back({off, 64, v}); }
    void delayUs(uint32_t) {}
  };

  // Default 2-layer table: 146 pages (584 KiB), overlay L2 entries unmapped and mapOverlaySlot refused.
  {
    std::vector<uint64_t> baseBacking(smmu::kBaseTablePages * 512, 0xdeadbeefdeadbeefull);
    smmu::Tables tBase{};
    tBase.cpu = baseBacking.data();
    tBase.pa = 0x100000000ull;
    tBase.stage = smmu::Stage::s1;
    tBase.overlayEnabled = false;
    size_t baseCleanBytes = 0;
    smmu::buildTables(tBase, [&](const void *p, size_t n) {
      CHECK(p == tBase.cpu && n == smmu::kBaseTableBytes);
      baseCleanBytes += n;
    });
    CHECK(baseCleanBytes == smmu::kBaseTableBytes && tBase.tablePages == 146u);
    CHECK(smmu::lookup(tBase, uint32_t(kSplash)).ok);
    CHECK(!smmu::lookup(tBase, smmu::overlaySlotIova(0)).ok);
    uint64_t dummyPage = 0x110000000ull;
    const char *ovWhy = nullptr;
    CHECK(!smmu::mapOverlaySlot(tBase, 0, &dummyPage, 1, 0x100200000ull, [](const void *, size_t) {}, &ovWhy));
  }

  std::vector<uint64_t> backing(smmu::kMultiLayerTablePages * 512, 0xdeadbeefdeadbeefull);
  smmu::Tables t{};
  t.cpu = backing.data();
  t.pa = 0x100000000ull;
  t.stage = smmu::Stage::s1;
  t.overlayEnabled = true;
  size_t initCleanBytes = 0;
  smmu::buildTables(t, [&](const void *p, size_t n) {
    CHECK(p == t.cpu && n == smmu::kMultiLayerTableBytes);
    initCleanBytes += n;
  });
  CHECK(initCleanBytes == smmu::kMultiLayerTableBytes && t.tablePages == 210u);
  const Walk splash = smmu::lookup(t, uint32_t(kSplash));
  CHECK(splash.ok && splash.pa == kSplash);

  auto recordClean = [](uint64_t *slotBase, std::vector<CleanRec> &recs, size_t &total) {
    return [slotBase, &recs, &total](const void *p, size_t n) {
      const uintptr_t base = reinterpret_cast<uintptr_t>(slotBase);
      const uintptr_t ptr = reinterpret_cast<uintptr_t>(p);
      CHECK(ptr >= base && ((ptr - base) % smmu::kDescCacheLineBytes) == 0);
      CHECK(n > 0 && (n % smmu::kDescCacheLineBytes) == 0);
      recs.push_back({size_t(ptr - base), n});
      total += n;
    };
  };

  std::vector<CleanRec> cleans;
  size_t totalClean = 0;
  const char *why = nullptr;
  const uint64_t guardPa = 0x100200000ull;

  // 1) 64x64 cursor (4 pages + 4 guard = 8 PTEs = 64 B vs old 4096 B).
  std::vector<uint64_t> cursorPages(4);
  for (unsigned i = 0; i < 4; ++i) cursorPages[i] = 0x110000000ull + i * 4096ull;
  cleans.clear();
  totalClean = 0;
  CHECK(smmu::mapCursorSlot(t, 0, cursorPages.data(), 4, guardPa,
                            recordClean(t.cursorSlotL3(0), cleans, totalClean), &why));
  CHECK(cleans.size() == 1 && cleans[0].offset == 0 && totalClean == 64);
  CHECK(smmu::lookup(t, smmu::cursorSlotIova(0)).pa == cursorPages[0]);
  CHECK(smmu::lookup(t, smmu::cursorSlotIova(0) + 4 * 4096u).pa == guardPa);

  cleans.clear();
  totalClean = 0;
  smmu::unmapCursorSlot(t, 0, recordClean(t.cursorSlotL3(0), cleans, totalClean));
  CHECK(cleans.size() == 1 && totalClean == 64);
  CHECK(!smmu::lookup(t, smmu::cursorSlotIova(0)).ok);

  // 2) 1 MiB base surface (256 pages + 4 guard = 260 PTEs -> ceil(260/8)*64 = 2112 B vs old 131072 B).
  std::vector<uint64_t> basePages(256);
  for (unsigned i = 0; i < 256; ++i) basePages[i] = 0x111000000ull + i * 4096ull;
  cleans.clear();
  totalClean = 0;
  CHECK(smmu::mapSlot(t, 0, basePages.data(), 256, guardPa,
                      recordClean(t.slotL3(0), cleans, totalClean), &why));
  CHECK(cleans.size() == 1 && cleans[0].offset == 0 && totalClean == 2112);

  // Validation failure leaves existing PTEs untouched and cleans 0 bytes.
  uint64_t badPage = 0x111000800ull;  // unaligned
  cleans.clear();
  totalClean = 0;
  CHECK(!smmu::mapSlot(t, 0, &badPage, 1, guardPa, recordClean(t.slotL3(0), cleans, totalClean), &why));
  CHECK(totalClean == 0 && cleans.empty());
  CHECK(smmu::lookup(t, smmu::slotIova(0)).pa == basePages[0]);

  // Identical remap cleans 0 bytes.
  cleans.clear();
  totalClean = 0;
  CHECK(smmu::mapSlot(t, 0, basePages.data(), 256, guardPa,
                      recordClean(t.slotL3(0), cleans, totalClean), &why));
  CHECK(totalClean == 0 && cleans.empty());

  // Shrinking 8000 pages -> 256 pages clears tail [260..8003] and cleans ceil(8004/8)*64 = 64064 B.
  std::vector<uint64_t> bigPages(8000);
  for (unsigned i = 0; i < 8000; ++i) bigPages[i] = 0x112000000ull + i * 4096ull;
  CHECK(smmu::mapSlot(t, 0, bigPages.data(), 8000, guardPa, [](const void *, size_t) {}, &why));
  cleans.clear();
  totalClean = 0;
  CHECK(smmu::mapSlot(t, 0, basePages.data(), 256, guardPa,
                      recordClean(t.slotL3(0), cleans, totalClean), &why));
  CHECK(totalClean == 64064 && totalClean < size_t(smmu::kSlotPages) * 8);
  CHECK(smmu::lookup(t, smmu::slotIova(0)).pa == basePages[0]);
  CHECK(!smmu::lookup(t, smmu::slotIova(0) + 260u * 4096u).ok);

  // Sparse disjoint dirty PTEs (indices 0 and 16000) emit two 64 B cleans = 128 B total.
  uint64_t *l3 = t.slotL3(0);
  cleans.clear();
  totalClean = 0;
  smmu::writeAndCleanL3(l3, smmu::kSlotPages, [&](unsigned i) -> uint64_t {
    if (i == 0 || i == 16000) return smmu::pageDesc(smmu::Stage::s1, 0x113000000ull, false);
    return smmu::loadDesc(&l3[i]);
  }, recordClean(l3, cleans, totalClean));
  CHECK(cleans.size() == 2 && cleans[0].offset == 0 && cleans[0].bytes == 64 &&
        cleans[1].offset == 16000 * 8 && cleans[1].bytes == 64 && totalClean == 128);

  cleans.clear();
  totalClean = 0;
  smmu::unmapSlot(t, 0, recordClean(l3, cleans, totalClean));
  CHECK(totalClean == 2112 + 64);  // [0..263] + [16000..16007]

  // 3) Break-Before-Make replacement sequence & TLBSYNC timeout safety.
  DpuSmmuIo dio;
  const uint32_t cb = 0x80000;
  CHECK(smmu::mapSlot(t, 0, basePages.data(), 256, guardPa, [](const void *, size_t) {}, &why));
  std::vector<std::string> seq;
  smmu::TlbOptions asidOpts{smmu::Stage::s1, 7, true, false, smmu::kTlbValPageLimit};
  smmu::TlbStats stats{};
  CHECK(smmu::mapL3RangeBbm(smmu::Stage::s1, l3, smmu::kSlotPages, bigPages.data(), 16, guardPa,
                            [&](const void *, size_t n) {
                              seq.push_back(std::to_string(n) + (smmu::loadDesc(&l3[0]) == 0 ? ":clr" : ":set"));
                            },
                            dio, cb, &why, asidOpts, &stats));
  CHECK(seq.size() == 2 && seq[0] == "2112:clr" && seq[1] == "192:set");
  CHECK(stats.tlbiAsid == 1 && stats.tlbiAll == 0 && stats.tlbSyncs == 1);

  dio.ops.clear();
  dio.forceTimeout = true;
  stats = {};
  CHECK(!smmu::mapL3RangeBbm(smmu::Stage::s1, l3, smmu::kSlotPages, basePages.data(), 16, guardPa,
                             [](const void *, size_t) {}, dio, cb, &why, asidOpts, &stats));
  CHECK(smmu::loadDesc(&l3[0]) == 0);  // left safely cleared on TLBSYNC timeout
  dio.forceTimeout = false;

  // 4) TLBIASID / TLBIVAL gating defaults and fallbacks.
  auto wr64 = [&](uint32_t off, uint64_t v) { dio.wr64(off, v); };
  // Default options -> TLBIALL (never TLBIASID/TLBIVAL).
  dio.ops.clear();
  stats = {};
  CHECK(smmu::tlbSyncRange(dio, cb, smmu::slotIova(0), 64, smmu::TlbOptions{}, wr64, &stats));
  CHECK(stats.tlbiAll == 1 && stats.tlbiAsid == 0 && stats.tlbiVal == 0 && stats.tlbSyncs == 1);
  CHECK(dio.ops.size() == 2 && dio.ops[0].off == cb + smmu::kTlbiAll && dio.ops[0].val == 0xffffffffu);

  // asid == 0 falls back to TLBIALL (never writes zero!).
  dio.ops.clear();
  stats = {};
  smmu::TlbOptions zeroAsid{smmu::Stage::s1, 0, true, true, smmu::kTlbValPageLimit};
  CHECK(smmu::tlbSyncRange(dio, cb, smmu::slotIova(0), 64, zeroAsid, wr64, &stats));
  CHECK(stats.tlbiAll == 1 && stats.tlbiAsid == 0 && stats.tlbiVal == 0);

  // Stage 2 always falls back to TLBIALL.
  dio.ops.clear();
  stats = {};
  smmu::TlbOptions s2Opts{smmu::Stage::s2, 7, true, true, smmu::kTlbValPageLimit};
  CHECK(smmu::tlbSyncRange(dio, cb, smmu::slotIova(0), 64, s2Opts, wr64, &stats));
  CHECK(stats.tlbiAll == 1 && stats.tlbiAsid == 0 && stats.tlbiVal == 0);

  // Stage 1 opt-in TLBIVAL within limit -> 64 TLBIVAL writes + 1 TLBSYNC.
  dio.ops.clear();
  stats = {};
  smmu::TlbOptions valOpts{smmu::Stage::s1, 7, true, true, smmu::kTlbValPageLimit};
  CHECK(smmu::tlbSyncRange(dio, cb, smmu::slotIova(0), 64, valOpts, wr64, &stats));
  CHECK(stats.tlbiVal == 64 && stats.tlbiAsid == 0 && stats.tlbiAll == 0 && stats.tlbSyncs == 1);
  CHECK(dio.ops.size() == 65 && dio.ops[0].off == cb + smmu::kTlbiVal && dio.ops[0].width == 64);
  CHECK(dio.ops[0].val == ((uint64_t(smmu::slotIova(0)) >> 12) | (7ull << 48)));
  CHECK(dio.ops[64].off == cb + smmu::kTlbSync && dio.ops[64].val == 0xffffffffu);

  // Exceeding valPageLimit falls back to TLBIASID (when enabled), else TLBIALL.
  dio.ops.clear();
  stats = {};
  CHECK(smmu::tlbSyncRange(dio, cb, smmu::slotIova(0), smmu::kTlbValPageLimit + 1, valOpts, wr64, &stats));
  CHECK(stats.tlbiVal == 0 && stats.tlbiAsid == 1 && stats.tlbiAll == 0 && stats.tlbSyncs == 1);

  dio.ops.clear();
  stats = {};
  smmu::TlbOptions valOnly{smmu::Stage::s1, 7, false, true, smmu::kTlbValPageLimit};
  CHECK(smmu::tlbSyncRange(dio, cb, smmu::slotIova(0), smmu::kTlbValPageLimit + 1, valOnly, wr64, &stats));
  CHECK(stats.tlbiVal == 0 && stats.tlbiAsid == 0 && stats.tlbiAll == 1 && stats.tlbSyncs == 1);

  // Unaligned IOVA falls back to TLBIASID.
  dio.ops.clear();
  stats = {};
  CHECK(smmu::tlbSyncRange(dio, cb, smmu::slotIova(0) + 0x800u, 4, valOpts, wr64, &stats));
  CHECK(stats.tlbiVal == 0 && stats.tlbiAsid == 1 && stats.tlbiAll == 0 && stats.tlbSyncs == 1);

  printf("[DpuSmmu dirty clean summary] cursor 64x64: 64 B (vs 4096 B, 64.0x); base 1 MiB: 2112 B (vs 131072 B, 62.1x); same-remap: 0 B; sparse 2 PTEs: 128 B\n");
}

static void testConditionalCleanEpoch() {
  auto makeReady = [](Sm8635Model &m, std::vector<uint64_t> &pageBuf, flip::Flipper<Sm8635Model> &f, bool cleanSkip) {
    m.framePeriodUs = 8333;
    Survey s;
    s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
    surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
    SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });
    pageBuf.assign(smmu::kSlotPages, 0);
    f.pages = pageBuf.data();
    f.cfg.level = 4;
    f.cfg.clean = 1;
    f.cfg.cleanSkip = cleanSkip;
    f.cfg.cadenceS = 10;
    f.cfg.irq = true;
    CHECK(f.ladder(s, sm, false));
    CHECK(f.state == flip::State::ready);
  };
  auto flipReq = [](void *surf, void *mem) {
    PianoDpuFlipRequest req{};
    req.size = sizeof(req);
    req.version = kPianoDpuFlipVersion;
    req.surface = surf;
    req.memory = mem;
    req.offset = 0;
    req.rowBytes = kSplashStride;
    req.width = kPanelWidth;
    req.height = kPanelHeight;
    req.format = flip::kFourccBgra;
    req.planes = 1;
    return req;
  };

  {
    Sm8635Model m;
    std::vector<uint64_t> pageBuf;
    flip::Flipper<Sm8635Model> f(m);
    makeReady(m, pageBuf, f, true);

    int surf[2] = {1, 2}, mem[2] = {11, 12}, memRebind = 99;
    // Initial bind: 2 full page-attribute walks (pre-clean + TOCTOU post-clean) + 1 whole-backing clean.
    auto r = flipReq(&surf[0], &mem[0]);
    CHECK(f.request(r, true) == kPianoDpuFlipShown);
    CHECK(f.st.cleanInits == 1 && m.fullChecks == 2 && m.physCleanCalls == 1 && m.cacheModeChecks == 2);
    r = flipReq(&surf[1], &mem[1]);
    CHECK(f.request(r, true) == kPianoDpuFlipShown);
    CHECK(f.st.cleanInits == 2 && m.fullChecks == 4 && m.physCleanCalls == 2 && m.cacheModeChecks == 4);

    // Steady-state flips: 0 full page walks, 0 cleans, O(1) surfaceCacheMode + live spot-checks.
    for (int i = 0; i < 4; ++i) {
      r = flipReq(&surf[i % 2], &mem[i % 2]);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
    }
    CHECK(f.st.cleanSkips == 4 && m.fullChecks == 4 && m.spotChecks == 4 && m.physCleanCalls == 2 && m.cacheModeChecks == 8);

    // Non-WC allocation mode triggers fallback (0 page walks) and resets epoch.
    m.surfMode = 0x700;
    r = flipReq(&surf[0], &mem[0]);
    CHECK(f.request(r, true) == kPianoDpuFlipShown);
    CHECK(f.st.cleanReasons[unsigned(flip::CleanReason::mode)] == 1 && !f.cleanEpochs[f.slots.shown].initialized);
    CHECK(m.fullChecks == 4 && m.physCleanCalls == 3);

    // Restoring WC mode re-initializes with 2 full page walks.
    m.surfMode = flip::kSurfaceWriteCombined;
    r = flipReq(&surf[1], &mem[1]);
    CHECK(f.request(r, true) == kPianoDpuFlipShown && f.st.cleanSkips == 5);
    r = flipReq(&surf[0], &mem[0]);
    CHECK(f.request(r, true) == kPianoDpuFlipShown);
    CHECK(f.st.cleanInits == 3 && m.fullChecks == 6 && m.physCleanCalls == 4);

    // Unknown mode (0) triggers fallback (0 page walks) and resets epoch.
    m.surfMode = 0;
    r = flipReq(&surf[1], &mem[1]);
    CHECK(f.request(r, true) == kPianoDpuFlipShown);
    CHECK(f.st.cleanReasons[unsigned(flip::CleanReason::unknownMode)] == 1 && !f.cleanEpochs[f.slots.shown].initialized);
    CHECK(m.fullChecks == 6 && m.physCleanCalls == 5);

    m.surfMode = flip::kSurfaceWriteCombined;
    r = flipReq(&surf[1], &mem[1]);
    CHECK(f.request(r, true) == kPianoDpuFlipShown);
    CHECK(f.st.cleanInits == 4 && m.fullChecks == 8 && m.physCleanCalls == 6);

    // forceFullClean triggers forced fallback (0 walks), resets epoch, and cadence reports clean-skip=0.
    f.cfg.forceFullClean = true;
    r = flipReq(&surf[0], &mem[0]);
    CHECK(f.request(r, true) == kPianoDpuFlipShown);
    CHECK(f.st.cleanReasons[unsigned(flip::CleanReason::forced)] == 1 && !f.cleanEpochs[f.slots.shown].initialized);
    CHECK(m.fullChecks == 8 && m.physCleanCalls == 7);
    f.cadenceReport(true);
    CHECK(m.lastCadenceCleanLine.find("clean-skip=0") != std::string::npos);

    f.cfg.forceFullClean = false;
    r = flipReq(&surf[0], &mem[0]);
    CHECK(f.request(r, true) == kPianoDpuFlipShown && f.st.cleanInits == 5 && m.fullChecks == 10);
    f.cadenceReport(true);
    CHECK(m.lastCadenceCleanLine.find("clean-skip=1") != std::string::npos);

    // Rebind (new memory descriptor for same surface identity) invalidates epoch and re-verifies (2 walks).
    r = flipReq(&surf[0], &memRebind);
    CHECK(f.request(r, true) == kPianoDpuFlipShown);
    CHECK(f.st.cleanInits == 6 && m.fullChecks == 12 && m.physCleanCalls == 9);
    // Returning to surf[0] with steady-state memRebind skips page walk again.
    r = flipReq(&surf[1], &mem[1]);
    CHECK(f.request(r, true) == kPianoDpuFlipShown && f.st.cleanSkips == 6 && m.fullChecks == 12);
    r = flipReq(&surf[0], &memRebind);
    CHECK(f.request(r, true) == kPianoDpuFlipShown && f.st.cleanSkips == 7 && m.fullChecks == 12);
    // Live spot-check catches downgraded pmap attributes on steady-state flips without requiring manual invalidation.
    m.allWc = false;
    r = flipReq(&surf[1], &mem[1]);
    CHECK(f.request(r, true) == kPianoDpuFlipShown);
    CHECK(f.st.cleanReasons[unsigned(flip::CleanReason::attributes)] == 1 && !f.cleanEpochs[f.slots.shown].initialized);
    CHECK(m.fullChecks == 12 && m.physCleanCalls == 10);
    m.allWc = true;
    r = flipReq(&surf[1], &mem[1]);
    CHECK(f.request(r, true) == kPianoDpuFlipShown && f.st.cleanInits == 7 && m.fullChecks == 14);
    CHECK(f.st.flips + f.st.reshows == f.st.cleanInits + f.st.cleanSkips + f.st.cleanFull);
    CHECK(m.aliasCleanCalls == 0);
  }

  {
    // Decoupling: with cleanSkip=false, legacy alias clean runs and neither surfaceCacheMode,
    // surfaceAttributes, nor surfaceCleanPhysical is called.
    Sm8635Model m;
    std::vector<uint64_t> pageBuf;
    flip::Flipper<Sm8635Model> f(m);
    makeReady(m, pageBuf, f, false);

    int surf[2] = {1, 2}, mem[2] = {11, 12};
    for (int i = 0; i < 4; ++i) {
      auto r = flipReq(&surf[i % 2], &mem[i % 2]);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
    }
    CHECK(m.aliasCleanCalls == 4 && m.physCleanCalls == 0);
    CHECK(m.cacheModeChecks == 0 && m.fullChecks == 0);
    CHECK(f.st.cleanInits == 0 && f.st.cleanSkips == 0 && f.st.cleanFull == 0);
  }
}

static void testCursorWarmupAndReuseSafety() {
  const uint64_t vig0 = kMdp + kPipes[0].base;
  const uint64_t vig1 = kMdp + kPipes[1].base;
  const uint32_t vigFlushMask = (1u << kPipes[0].flushBit) | (1u << kPipes[1].flushBit);
  const uint32_t dma0FlushBit = 1u << kPipes[2].flushBit;
  const uint32_t dma1FlushBit = 1u << kPipes[3].flushBit;
  const uint32_t lm0FlushBit = 1u << kLmFlushBit[0];
  (void)(1u << kLmFlushBit[1]);

  // 1. Unit tests for cursor::WarmupGate and Config defaults.
  {
    CHECK(cursor::kDefaultUbwcWarmupFlips == 2u);
    cursor::WarmupGate wg{};
    CHECK(wg.required == 2u && !wg.ready());
    CHECK(!wg.allowForBase(true, true));
    CHECK(wg.allowForBase(false, true));   // UBWC disabled -> gate inactive
    CHECK(wg.allowForBase(true, false));   // linear base -> gate inactive
    wg.onCleanFlip(true, false);
    CHECK(wg.cleanUbwcStreak == 1u && !wg.ready());
    wg.onCleanFlip(true, true);            // cursor-only reuse must NOT advance warmup
    CHECK(wg.cleanUbwcStreak == 1u && !wg.ready());
    wg.onCleanFlip(true, false);
    CHECK(wg.cleanUbwcStreak == 2u && wg.ready() && wg.allowForBase(true, true));
    wg.onCleanFlip(false, false);          // non-UBWC primary flip resets warmup
    CHECK(wg.cleanUbwcStreak == 0u && !wg.ready());
    wg.required = 0u;
    CHECK(wg.ready() && wg.allowForBase(true, true));
  }

  auto makeUbwcReq = [](void *surf, void *mem, uint64_t off, bool cursor, void *cs, void *cm,
                        int dstX, int dstY, bool reuse) {
    PianoDpuFlipRequest req{};
    req.size = sizeof(req);
    req.version = kPianoDpuFlipVersion;
    req.surface = surf;
    req.memory = mem;
    req.format = flip::kFourccBgra;
    req.planes = 2;
    req.width = kPanelWidth;
    req.height = kPanelHeight;
    req.offset = off;
    req.rowBytes = 12800u;
    req.metaOffset = 0u;
    req.metaRowBytes = 256u;
    req.flags = kPianoDpuFlipFlagUbwc4;
    if (cursor) {
      req.flags |= kPianoDpuFlipFlagCursorPresent;
      req.cursorSurface = cs;
      req.cursorMemory = cm;
      req.cursorOffset = 0;
      req.cursorRowBytes = 256;
      req.cursorWidth = req.cursorHeight = 64;
      req.cursorSrcX = req.cursorSrcY = 0;
      req.cursorSrcW = req.cursorSrcH = 64;
      req.cursorDstX = dstX;
      req.cursorDstY = dstY;
    }
    if (reuse) req.flags |= kPianoDpuFlipFlagCursorOnlyReuse;
    return req;
  };

  auto makeLinearReq = [](void *surf, void *mem, bool cursor, void *cs, void *cm, int dstX, int dstY) {
    PianoDpuFlipRequest req{};
    req.size = sizeof(req);
    req.version = kPianoDpuFlipVersion;
    req.surface = surf;
    req.memory = mem;
    req.format = flip::kFourccBgra;
    req.planes = 1;
    req.width = kPanelWidth;
    req.height = kPanelHeight;
    req.offset = 0u;
    req.rowBytes = kSplashStride;
    if (cursor) {
      req.flags |= kPianoDpuFlipFlagCursorPresent;
      req.cursorSurface = cs;
      req.cursorMemory = cm;
      req.cursorOffset = 0;
      req.cursorRowBytes = 256;
      req.cursorWidth = req.cursorHeight = 64;
      req.cursorSrcX = req.cursorSrcY = 0;
      req.cursorSrcW = req.cursorSrcH = 64;
      req.cursorDstX = dstX;
      req.cursorDstY = dstY;
    }
    return req;
  };

  auto makeBootBackReq = []() {
    PianoDpuFlipRequest req{};
    req.size = sizeof(req);
    req.version = kPianoDpuFlipVersion;
    return req;
  };

  // 2. Early boot storm warmup, boot-back reset, cursor-only reuse CTL_FLUSH isolation,
  //    stale-base fallback, and unmasked UBWC fault latch on cursor-only reuse.
  {
    Sm8635Model m;
    m.useVigSplash();
    m.framePeriodUs = 8333;
    Survey s;
    s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
    surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
    SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });

    flip::Flipper<Sm8635Model> f(m);
    CHECK(f.cfg.cursorEnabled);  // Z53b default piano-dpu-cursor=1 active
    CHECK(f.cfg.cursorWarmupUbwcFlips == cursor::kDefaultUbwcWarmupFlips);
    std::vector<uint64_t> pageBuf(smmu::kSlotPages);
    f.pages = pageBuf.data();
    f.cfg.level = 4;
    f.cfg.cursorEnabled = true;
    f.cfg.ubwcEnabled = true;
    f.cfg.cursorWarmupUbwcFlips = 64u;  // exercise explicit multi-frame warmup behavior
    CHECK(f.ladder(s, sm, false));

    int base0 = 1, baseMem0 = 11, base1 = 2, baseMem1 = 12, lin0 = 3, linMem0 = 13;
    int cur0 = 100, curMem0 = 110, cur1 = 101, curMem1 = 111;

    // 10 clean UBWC primary flips with cursor requested -> deferred, DMA0/1 untouched.
    for (int i = 0; i < 10; ++i) {
      void *bs = (i & 1) ? &base1 : &base0;
      void *bm = (i & 1) ? &baseMem1 : &baseMem0;
      auto r = makeUbwcReq(bs, bm, 0x24000u, true, &cur0, &curMem0, 200 + i, 100, false);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
      CHECK((r.outFlags & kPianoDpuFlipOutCursorShown) == 0u);
      CHECK(f.cursorSlots.used() == 0);
      CHECK((m.mmio[kMdp + kCtlBase + kCtlFetchActive] & 0x3u) == 0u);
    }
    CHECK(f.cursorWarmup.cleanUbwcStreak == 10u);
    CHECK(f.st.cursorDeferredWarmup == 10u && f.st.cursorFlips == 0u);

    // Cursor-only reuse during warmup does NOT advance cleanUbwcStreak.
    {
      auto r = makeUbwcReq(&base1, &baseMem1, 0x24000u, true, &cur0, &curMem0, 300, 100, true);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
      CHECK((r.outFlags & kPianoDpuFlipOutCursorShown) == 0u);
      CHECK(f.cursorWarmup.cleanUbwcStreak == 10u);
    }

    // Boot-back resets warmup streak to 0.
    {
      auto bb = makeBootBackReq();
      CHECK(f.request(bb, true) == kPianoDpuFlipShown);
      CHECK(f.cursorWarmup.cleanUbwcStreak == 0u);
    }

    // Complete 64 consecutive clean non-reuse UBWC primary flips.
    for (uint32_t i = 0; i < 64u; ++i) {
      void *bs = (i & 1) ? &base1 : &base0;
      void *bm = (i & 1) ? &baseMem1 : &baseMem0;
      auto r = makeUbwcReq(bs, bm, 0x24000u, true, &cur0, &curMem0, 200 + int(i), 100, false);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
      CHECK((r.outFlags & kPianoDpuFlipOutCursorShown) == 0u);
    }
    CHECK(f.cursorWarmup.ready() && f.cursorWarmup.cleanUbwcStreak == 64u);

    // Next cursor-only reuse flip on already-latched UBWC base stages DMA0 WITHOUT touching VIG0/VIG1!
    m.vigWrites = 0;
    m.ubwcErrClears = 0;
    {
      auto r = makeUbwcReq(&base1, &baseMem1, 0x24000u, true, &cur0, &curMem0, 200, 100, true);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
      CHECK((r.outFlags & kPianoDpuFlipOutCursorShown) != 0u);
      CHECK(m.vigWrites == 0u && m.ubwcErrClears == 0u);
      CHECK((f.lastFlushMask & vigFlushMask) == 0u);
      CHECK((f.lastFlushMask & (dma0FlushBit | lm0FlushBit | cursor::kCtlFlushSelfBit)) ==
            (dma0FlushBit | lm0FlushBit | cursor::kCtlFlushSelfBit));
      CHECK((f.lastFlushMask & dma1FlushBit) == 0u);
    }

    // Steady cursor-only move staying on left LM0: pipe-only DMA0 flush (no LM, no VIG, no CTL_SELF).
    m.vigWrites = 0;
    m.ubwcErrClears = 0;
    {
      auto r = makeUbwcReq(&base1, &baseMem1, 0x24000u, true, &cur1, &curMem1, 240, 120, true);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
      CHECK(m.vigWrites == 0u && m.ubwcErrClears == 0u);
      CHECK(f.lastFlushMask == dma0FlushBit);
    }

    // Cursor-only move straddling x=1600 seam: single DMA0 pipe is already staged on BOTH LM0+LM1 ->
    // pipe-only DMA0 flush (ZERO split, NO DMA1, NO LM0/LM1, NO CTL_SELF, NO VIG0/VIG1!).
    m.vigWrites = 0;
    m.ubwcErrClears = 0;
    {
      auto r = makeUbwcReq(&base1, &baseMem1, 0x24000u, true, &cur1, &curMem1, 1580, 120, true);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
      CHECK(m.vigWrites == 0u && m.ubwcErrClears == 0u);
      CHECK(f.lastFlushMask == dma0FlushBit);
    }

    // If primary target does NOT match current (e.g. stale after prior miss), cursorOnlyReuse
    // must NOT skip primary programming or VIG0/VIG1 flush bits.
    m.vigWrites = 0;
    {
      f.current = flip::Target{};  // simulate unlatched primary mismatch
      auto r = makeUbwcReq(&base1, &baseMem1, 0x24000u, true, &cur1, &curMem1, 1584, 120, true);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
      CHECK(m.vigWrites > 0u);
      CHECK((f.lastFlushMask & vigFlushMask) == vigFlushMask);
    }

    // Linear flip with cursor resets warmup; subsequent UBWC flip cleanly unstages cursor pipes.
    {
      auto r = makeLinearReq(&lin0, &linMem0, true, &cur0, &curMem0, 200, 100);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
      CHECK((r.outFlags & kPianoDpuFlipOutCursorShown) != 0u);
      CHECK(f.cursorWarmup.cleanUbwcStreak == 0u);
      auto u = makeUbwcReq(&base0, &baseMem0, 0x24000u, true, &cur0, &curMem0, 200, 100, false);
      CHECK(f.request(u, true) == kPianoDpuFlipShown);
      CHECK((u.outFlags & kPianoDpuFlipOutCursorShown) == 0u);
      CHECK((m.mmio[kMdp + kCtlBase + kCtlFetchActive] & 0x3u) == 0u);
      CHECK(f.cursorWarmup.cleanUbwcStreak == 1u);
    }

    // Re-arm warmup with 63 more clean flips -> cursor activates -> inject UBWC error before
    // a cursor-only reuse flip: program() must NOT clear kUbwcError, so flipSurface() latches
    // "a UBWC decode error at a flip" and reverts cleanly.
    for (uint32_t i = 0; i < 63u; ++i) {
      void *bs = (i & 1) ? &base0 : &base1;
      void *bm = (i & 1) ? &baseMem0 : &baseMem1;
      auto r = makeUbwcReq(bs, bm, 0x24000u, false, nullptr, nullptr, 0, 0, false);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
    }
    CHECK(f.cursorWarmup.ready());
    {
      auto r = makeUbwcReq(&base1, &baseMem1, 0x24000u, true, &cur0, &curMem0, 220, 120, true);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
      CHECK((r.outFlags & kPianoDpuFlipOutCursorShown) != 0u);
    }
    // 1st and 2nd transient UBWC_ERR clear & reject with kPianoDpuFlipUbwcTransient while keeping
    // the previous safe frame and State::ready; 3rd consecutive UBWC_ERR trips B1B cleanly.
    // Pre-existing UBWC_ERR present before cursorOnlyReuse is sampled & cleared before flushTo()
    // so it is tagged prev-frame-ubwc=1 and not misattributed to the cursor-only flip.
    m.ubwcErrClears = 0;
    m.mmio[vig0 + kUbwcError] = 0x00000004u;
    m.mmio[vig1 + kUbwcError] = 0x00ff0001u;
    {
      auto r = makeUbwcReq(&base1, &baseMem1, 0x24000u, true, &cur1, &curMem1, 260, 120, true);
      CHECK(f.request(r, true) == kPianoDpuFlipUbwcTransient);
      CHECK(f.state == flip::State::ready && f.smmuOn && !f.revertComplete);
      CHECK(f.st.ubwcTransientRefusals == 1 && f.cursorFaults.stats.consecutiveUbwcErrors == 1);
      CHECK(m.mmio[vig0 + kUbwcError] == 0u && m.mmio[vig1 + kUbwcError] == 0u && m.ubwcErrClears >= 2);
      CHECK(f.currentCursor.dstX == 220 && f.currentCursor.dstY == 120);
      CHECK(strstr(m.faultHeader, "prev-frame-ubwc=1") != nullptr);
      CHECK(strstr(m.faultHeader, "cursor-only-fFlippedSurface=1") != nullptr);
    }
    m.mmio[vig0 + kUbwcError] = 0x00000004u;
    m.mmio[vig1 + kUbwcError] = 0x00ff0001u;
    {
      auto r = makeUbwcReq(&base1, &baseMem1, 0x24000u, true, &cur1, &curMem1, 280, 120, true);
      CHECK(f.request(r, true) == kPianoDpuFlipUbwcTransient);
      CHECK(f.state == flip::State::ready && f.smmuOn && !f.revertComplete);
      CHECK(f.st.ubwcTransientRefusals == 2 && f.cursorFaults.stats.consecutiveUbwcErrors == 2);
      CHECK(m.mmio[vig0 + kUbwcError] == 0u && m.mmio[vig1 + kUbwcError] == 0u);
      CHECK(f.currentCursor.dstX == 220 && f.currentCursor.dstY == 120);
    }
    m.mmio[vig0 + kUbwcError] = 0x00000004u;
    m.mmio[vig1 + kUbwcError] = 0x00ff0001u;
    {
      auto r = makeUbwcReq(&base1, &baseMem1, 0x24000u, true, &cur1, &curMem1, 300, 120, true);
      CHECK(f.request(r, true) == kPianoDpuFlipUbwc);
      CHECK(f.state == flip::State::failed && f.cursorState == cursor::State::failed && f.revertComplete);
      CHECK(!f.smmuOn && f.slots.used() == 0 && f.cursorSlots.used() == 0);
      CHECK(f.st.revertReadbackMismatches == 0);
      CHECK(strstr(m.faultHeader, "cursor-only-fFlippedSurface=1") != nullptr);
      CHECK(strstr(m.faultHeader, "prev-frame-ubwc=1") != nullptr);
    }
    // Verify flushTo(..., forceRestore=true) clears currentCursor even when a non-empty cursor is passed
    // (prevents HW/SW desync on transient rollback to a linear target).
    {
      flip::CursorTarget activeCt{};
      activeCt.active = true;
      activeCt.dstX = 220;
      activeCt.dstY = 120;
      f.currentCursor = activeCt;
      const auto rl = f.flushTo(flip::Target{}, activeCt, /*forceRestore=*/true);
      CHECK(rl.ok);
      CHECK(!f.currentCursor.active && !f.programmedCursor.active);
    }
  }

  // 3. During warmup, a deferred cursor request is NOT cursor-involved: underruns use the
  //    non-cursor path (never cursorTransientRefusals) and escalate to revert on the 3rd hit.
  {
    Sm8635Model m;
    m.useVigSplash();
    m.framePeriodUs = 8333;
    Survey s;
    s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
    surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
    SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });

    flip::Flipper<Sm8635Model> f(m);
    std::vector<uint64_t> pageBuf(smmu::kSlotPages);
    f.pages = pageBuf.data();
    f.cfg.level = 4;
    f.cfg.cursorEnabled = true;
    f.cfg.ubwcEnabled = true;
    CHECK(f.cfg.cursorWarmupUbwcFlips == 2u);
    CHECK(f.ladder(s, sm, false));

    int base0 = 1, base1 = 2, base2 = 3, baseMem0 = 11, cur0 = 100, curMem0 = 110;
    void *bases[3] = {&base0, &base1, &base2};
    for (int hit = 0; hit < 2; ++hit) {
      m.topIntrStatus |= 1u << 26;
      auto r = makeUbwcReq(bases[hit], &baseMem0, 0x24000u, true, &cur0, &curMem0, 200, 100, false);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
      CHECK(r.latched == 1 && (r.outFlags & kPianoDpuFlipOutTransientUnderrun));
      CHECK(f.state == flip::State::ready);
      CHECK(f.st.cursorTransientRefusals == 0);
      CHECK(f.st.transientUnderruns == uint64_t(hit + 1));
    }
    m.topIntrStatus |= 1u << 26;
    auto r = makeUbwcReq(bases[2], &baseMem0, 0x24000u, true, &cur0, &curMem0, 200, 100, false);
    CHECK(f.request(r, true) == kPianoDpuFlipUnderrun);
    CHECK(f.state == flip::State::failed && f.revertComplete);
    CHECK(f.st.cursorTransientRefusals == 0);
  }
}

static void testToBootInvalidatesCleanEpochs() {
  // 1. fillSpotCheckPtes deterministic coverage: small backing and rotating interior pages.
  {
    const uint64_t smallPtes[3] = {0x1000, 0x2000, 0x3000};
    uint64_t out[flip::kCleanSpotCheckPages]{};
    uint32_t cur = 0;
    CHECK(flip::fillSpotCheckPtes(smallPtes, 3, cur, out) == 3);
    CHECK(out[0] == 0x1000 && out[1] == 0x2000 && out[2] == 0x3000);

    uint64_t largePtes[8];
    for (unsigned i = 0; i < 8; ++i) largePtes[i] = 0x10000ull + i * 0x1000ull;
    cur = 0;
    bool seen[8] = {};
    for (unsigned step = 0; step < 6; ++step) {
      CHECK(flip::fillSpotCheckPtes(largePtes, 8, cur, out) == flip::kCleanSpotCheckPages);
      CHECK(out[0] == largePtes[0] && out[1] == largePtes[7]);
      for (unsigned j = 0; j < flip::kCleanSpotCheckPages; ++j)
        seen[(out[j] - 0x10000ull) / 0x1000ull] = true;
    }
    for (unsigned i = 0; i < 8; ++i) CHECK(seen[i]);
  }

  // 2. Flipper::toBoot() invalidates clean epochs on transition, on early-return boot state, and when !ready.
  Sm8635Model m;
  std::vector<uint64_t> pageBuf;
  flip::Flipper<Sm8635Model> f(m);
  Survey s;
  s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
  surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
  SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });
  pageBuf.assign(smmu::kSlotPages, 0);
  f.pages = pageBuf.data();
  f.cfg.level = 4;
  f.cfg.clean = 1;
  f.cfg.cleanSkip = true;
  f.cfg.irq = true;
  CHECK(f.ladder(s, sm, false));
  CHECK(f.state == flip::State::ready);

  int surf0 = 1, mem0 = 11;
  PianoDpuFlipRequest req{};
  req.size = sizeof(req);
  req.version = kPianoDpuFlipVersion;
  req.surface = &surf0;
  req.memory = &mem0;
  req.rowBytes = kSplashStride;
  req.width = kPanelWidth;
  req.height = kPanelHeight;
  req.format = flip::kFourccBgra;
  req.planes = 1;
  CHECK(f.request(req, true) == kPianoDpuFlipShown);
  const int shownSlot = f.slots.shown;
  CHECK(shownSlot >= 0 && f.cleanEpochs[shownSlot].initialized);

  PianoDpuFlipRequest bootReq{};
  bootReq.size = sizeof(bootReq);
  bootReq.version = kPianoDpuFlipVersion;
  CHECK(f.request(bootReq, false) == kPianoDpuFlipShown);
  CHECK(!f.cleanEpochs[shownSlot].initialized);

  // Early-return path when already at boot target must also invalidate epochs.
  f.cleanEpochs[shownSlot].initialized = true;
  f.cursorCleanEpochs[0].initialized = true;
  CHECK(f.request(bootReq, false) == kPianoDpuFlipShown);
  CHECK(!f.cleanEpochs[shownSlot].initialized);
  CHECK(!f.cursorCleanEpochs[0].initialized);

  // Non-ready path must also invalidate epochs.
  f.cleanEpochs[shownSlot].initialized = true;
  f.state = flip::State::failed;
  CHECK(f.request(bootReq, false) == kPianoDpuFlipOff);
  CHECK(!f.cleanEpochs[shownSlot].initialized);
}

static void testCabcDcsTransmitAndFailClosed() {
  // DCS 0x55 packet encoding for 0/1/2 and rejection of invalid modes.
  panel::Packet pk{};
  CHECK(panel::dcsCabcPacket(0u, &pk) && pk.count == 2u && pk.bytes == 4u && pk.words[0] == 0x80150055u && pk.words[1] == 0u);
  CHECK(panel::dcsCabcPacket(1u, &pk) && pk.count == 2u && pk.bytes == 4u && pk.words[0] == 0x80150155u && pk.words[1] == 0u);
  CHECK(panel::dcsCabcPacket(2u, &pk) && pk.count == 2u && pk.bytes == 4u && pk.words[0] == 0x80150255u && pk.words[1] == 0u);
  CHECK(!panel::dcsCabcPacket(3u, &pk) && !panel::dcsCabcPacket(255u, &pk) && !panel::dcsCabcPacket(0u, nullptr));

  // DCS 0x53 WRCTRLD packet encoding: 1/2 -> BCTRL|BL = 0x24; 0 is rejected (never clear BCTRL/BL on disable).
  CHECK(!panel::dcsCtrlDisplayPacket(0u, &pk));
  CHECK(panel::dcsCtrlDisplayPacket(1u, &pk) && pk.words[0] == 0x80152453u && pk.words[1] == 0u);
  CHECK(panel::dcsCtrlDisplayPacket(2u, &pk) && pk.words[0] == 0x80152453u && pk.words[1] == 0u);
  CHECK(!panel::dcsCtrlDisplayPacket(3u, &pk) && !panel::dcsCtrlDisplayPacket(1u, nullptr));

  // Minimal DSI FIFO model for sendCabc().
  struct CabcIo {
    Sm8635Model &m;
    std::vector<uint32_t> fifoWords[2];
    uint32_t stores = 0;
    uint32_t rd(uint64_t pa) {
      for (unsigned l = 0; l < 2; ++l) {
        if (pa == slices::dsiReg(l, kDsiIntrCtrl)) return m.rd(pa) | panel::kIntDmaDone;
      }
      return m.rd(pa);
    }
    bool wr(uint64_t pa, uint32_t v, int panelCtl = -1) {
      if (!slices::storeAllowed(pa, v, false, panelCtl)) return false;
      ++stores;
      for (unsigned l = 0; l < 2; ++l) {
        if (pa == slices::dsiReg(l, slices::kDsiTpgFifo)) fifoWords[l].push_back(v);
      }
      m.mmio[pa] = v;
      return true;
    }
    void delayUs(uint32_t us) { m.nowUsVal += us; }
    void sleepMs(uint32_t ms) { m.nowUsVal += uint64_t(ms) * 1000u; }
    uint64_t nowUs() { return m.nowUsVal; }
    uintptr_t irqOff() { return 0; }
    void irqRestore(uintptr_t) {}
  };

  Sm8635Model m;
  seedCsotO81Timings(m);
  for (unsigned l = 0; l < 2; ++l) {
    m.mmio[slices::dsiReg(l, kDsiCtrl)] = panel::kCtrlEnable | panel::kCtrlVideo;
    m.mmio[slices::dsiReg(l, slices::kDsiTpgCtrl)] = 0u;
    m.mmio[slices::dsiReg(l, slices::kDsiTrigCtrl)] = panel::kTrigDmaSw | panel::kTrigBlockDmaInFrame;
    m.mmio[slices::dsiReg(l, kDsiStatus0)] = 0u;
  }
  CabcIo io{m, {}, 0u};
  const slices::LivePath lp = slices::readPath(io, true);
  CHECK(lp.ok);
  const panel::Options opts{};

  // Fail-closed when invalid mode, asleep, engines stopped, or path not ok.
  CHECK(!panel::sendCabc(io, lp, 3u, opts, false, false, true).ok && io.stores == 0u);
  CHECK(!panel::sendCabc(io, lp, 1u, opts, true, false, true).ok && io.stores == 0u);
  CHECK(!panel::sendCabc(io, lp, 1u, opts, false, true, true).ok && io.stores == 0u);
  slices::LivePath badLp = lp;
  badLp.ok = false;
  CHECK(!panel::sendCabc(io, badLp, 1u, opts, false, false, true).ok && io.stores == 0u);

  // Active & awake: mode 1 with sendCtrl=true emits 0x53=0x24 then 0x55=0x01 on both DSI links.
  const auto r1 = panel::sendCabc(io, lp, 1u, opts, false, false, true);
  CHECK(r1.ok && r1.ctrl.ok && r1.cabc.ok);
  CHECK(io.fifoWords[0].size() == 4u && io.fifoWords[1].size() == 4u);
  CHECK(io.fifoWords[0][0] == 0x80152453u && io.fifoWords[0][2] == 0x80150155u);
  CHECK(io.fifoWords[1][0] == 0x80152453u && io.fifoWords[1][2] == 0x80150155u);

  // Mode 2 with sendCtrl=false emits only 0x55=0x02.
  io.fifoWords[0].clear();
  io.fifoWords[1].clear();
  const auto r2 = panel::sendCabc(io, lp, 2u, opts, false, false, false);
  CHECK(r2.ok && r2.cabc.ok);
  CHECK(io.fifoWords[0].size() == 2u && io.fifoWords[0][0] == 0x80150255u);

  // Mode 0 even with sendCtrl=true emits ONLY 0x55=0x00 (never writes 0x53=0x00).
  io.fifoWords[0].clear();
  io.fifoWords[1].clear();
  const auto r0 = panel::sendCabc(io, lp, 0u, opts, false, false, true);
  CHECK(r0.ok && !r0.ctrl.ok && r0.cabc.ok);
  CHECK(io.fifoWords[0].size() == 2u && io.fifoWords[0][0] == 0x80150055u);
  CHECK(io.fifoWords[1].size() == 2u && io.fifoWords[1][0] == 0x80150055u);
}

static void testRefresh30HzAndPccUbwcCoexistence() {
  // Verify 120 <-> 60 <-> 30 Hz VFP cycle (2310 <-> 4620 <-> 9240).
  CHECK(refresh::vtotalForHz(120u) == 2310u);
  CHECK(refresh::vtotalForHz(60u) == 4620u);
  CHECK(refresh::vtotalForHz(30u) == 9240u);
  CHECK(refresh::vtotalForHz(90u) == 0u);
  CHECK(refresh::hzForVtotal(2310u) == 120u);
  CHECK(refresh::hzForVtotal(4620u) == 60u);
  CHECK(refresh::hzForVtotal(9240u) == 30u);

  Sm8635Model m;
  seedCsotO81Timings(m);
  Sm8635SlicesIo io{m, false, false, {}};
  refresh::Options ro{};
  ro.measureMs = 120;
  const slices::LivePath lp120 = slices::readPath(io, true);
  CHECK(lp120.ok);
  const auto sw30 = refresh::switchTo(io, lp120, slices::kVtotal30, ro);
  CHECK(sw30.ok && !sw30.reverted && sw30.to == 9240u);
  CHECK(sw30.rate.milliHz >= 29400u && sw30.rate.milliHz <= 30600u);
  const slices::LivePath lp30 = slices::readPath(io, true);
  CHECK(refresh::hzForVtotal(lp30.link[0].vtotal) == 30u);
  const auto swBack = refresh::switchTo(io, lp30, slices::kVtotal120, ro);
  CHECK(swBack.ok && !swBack.reverted && swBack.to == 2310u);

  // Verify PCC (piano-dpu-pcc=2 gamma + Night Shift matrix) never clobbers UBWC4 SSPP registers
  // and uses disjoint CTL_FLUSH bits (kFlushDspp = 1<<29 vs pipe flush bits).
  slices::LivePath lpPcc = lp120;
  lpPcc.dspps = pcc::kPanelDspps;
  const uint64_t vig0 = kMdp + kPipes[0].base;
  m.mmio[vig0 + kUbwcStatic] = flip::kUbwcStaticRgb4;
  m.mmio[vig0 + kOpMode] = flip::kOpModeBwcEn;
  m.mmio[vig0 + kSrc2Addr] = 0x40100000u;
  m.mmio[vig0 + kYStride1] = 256u;
  m.mmio[vig0 + kUbwcError] = 0u;
  m.mmio[slices::ctlReg(0, kCtlFlush)] = 0u;

  pcc::State colorState;
  const uint64_t warmRaw[9] = {1ull << 32, 0, 0, 0, 0x00000000e0000000ull, 0, 0, 0, 0x00000000b0000000ull};
  const auto decoded = pcc::decodeS3132(warmRaw);
  CHECK(decoded.ok && colorState.setMatrix(0u, decoded.m));
  bool approx = false;
  const pcc::Matrix mat = colorState.pcc(true, &approx);
  CHECK(!approx && mat.m[0][0] == pcc::kOne && mat.m[1][1] < pcc::kOne && mat.m[2][2] < mat.m[1][1]);

  // Build valid 0xc0c-byte gamma table (piano-dpu-pcc=2) with warm scaling.
  std::vector<uint32_t> gamma(pcc::kGammaWords, 0u);
  for (unsigned k = 0; k < pcc::kGammaEntries; ++k) {
    gamma[1u + k] = k * 256u;
    gamma[1u + pcc::kGammaChannelWords + k] = (k * 256u * 9u) / 10u;
    gamma[1u + 2u * pcc::kGammaChannelWords + k] = (k * 256u * 8u) / 10u;
  }
  const auto fit = pcc::fitGamma(gamma.data(), unsigned(gamma.size()));
  CHECK(fit.ok);
  colorState.setGamma(fit.m);
  const pcc::Matrix combined = colorState.pcc(true, &approx);
  CHECK(!approx);

  // Track stores during pcc::apply: none may touch SSPP/UBWC registers.
  struct PccIo {
    Sm8635Model &m;
    uint32_t lastCtlFlush = 0;
    bool touchedUbwc = false;
    uint32_t rd(uint64_t pa) { return m.rd(pa); }
    bool wr(uint64_t pa, uint32_t v) {
      if (!slices::storeAllowed(pa, v)) return false;
      if (pa >= kMdp + kPipes[0].base && pa < kMdp + kPipes[0].base + 0x200) touchedUbwc = true;
      if (pa == slices::ctlReg(0, kCtlFlush)) {
        lastCtlFlush = v;
        m.mmio[pa] = 0u;  // latch immediately
        return true;
      }
      m.mmio[pa] = v;
      return true;
    }
    void delayUs(uint32_t us) { m.nowUsVal += us; }
    void sleepMs(uint32_t ms) { m.nowUsVal += uint64_t(ms) * 1000u; }
    uint64_t nowUs() { return m.nowUsVal; }
  } pccIo{m};

  // Pre-populate non-zero PCC constant offsets and confirm apply() explicitly clears +0x04/+0x08/+0x0c,
  // while storeAllowed() rejects non-zero writes to constant offsets.
  for (unsigned d = 0; d < kDsppCount; ++d) {
    CHECK(slices::storeAllowed(slices::pccReg(d, 0x04), 0u));
    CHECK(!slices::storeAllowed(slices::pccReg(d, 0x04), 1u));
    CHECK(slices::storeAllowed(slices::pccReg(d, 0x08), 0u));
    CHECK(!slices::storeAllowed(slices::pccReg(d, 0x08), 1u));
    CHECK(slices::storeAllowed(slices::pccReg(d, 0x0c), 0u));
    CHECK(!slices::storeAllowed(slices::pccReg(d, 0x0c), 1u));
    m.mmio[slices::pccReg(d, 0x04)] = 0x123u;
    m.mmio[slices::pccReg(d, 0x08)] = 0x456u;
    m.mmio[slices::pccReg(d, 0x0c)] = 0x789u;
  }

  const pcc::Apply ap = pcc::apply(pccIo, lpPcc, combined, true);
  CHECK(ap.ok && ap.refused == 0u && !pccIo.touchedUbwc);
  for (unsigned d = 0; d < 2u; ++d) {
    CHECK(m.mmio[slices::pccReg(d, 0x04)] == 0u);
    CHECK(m.mmio[slices::pccReg(d, 0x08)] == 0u);
    CHECK(m.mmio[slices::pccReg(d, 0x0c)] == 0u);
  }
  CHECK(pccIo.lastCtlFlush == slices::kFlushDspp);
  CHECK((pccIo.lastCtlFlush & flipFlushMask(1u << 0)) == 0u);
  CHECK(m.mmio[vig0 + kUbwcStatic] == flip::kUbwcStaticRgb4);
  CHECK(m.mmio[vig0 + kOpMode] == flip::kOpModeBwcEn);
  CHECK(m.mmio[vig0 + kSrc2Addr] == 0x40100000u);
  CHECK(m.mmio[vig0 + kYStride1] == 256u);
  CHECK(m.mmio[vig0 + kUbwcError] == 0u);

  // Stale offset guard in bypassed DSPP must fail closed.
  m.mmio[slices::pccReg(0, 0)] = 0u;
  m.mmio[slices::pccReg(0, 4)] = 0x100u;
  pcc::PanelPcc base{};
  CHECK(!pcc::capturePanelPcc(pccIo, lpPcc, base));

  // Ported f16db37 checks: multi-LM Night Shift PCC validation, atomic capture, DSPP2 dedup,
  // topology mismatch guard, and refusal when an active LM lacks a hardware DSPP.
  m.mmio[slices::pccReg(0, 4)] = 0u;
  for (unsigned d = 0; d < kDsppCount; ++d) {
    m.mmio[slices::pccReg(d, 0)] = 0u;
    m.mmio[slices::pccReg(d, 4)] = 0u;
    m.mmio[slices::pccReg(d, 8)] = 0u;
    m.mmio[slices::pccReg(d, 12)] = 0u;
    m.mmio[slices::pccReg(d, 0x10)] = 0x1111u * (d + 1u);
  }
  slices::LivePath lp3 = lp120;
  lp3.lms = 0x7u;
  lp3.dspps = 0x7u;
  CHECK(pcc::validPanelDspps(lp3));
  // LM3 has no DSPP on SM8635 (kDsppCount == 3): must refuse 0xf and partial 0x1f/0x7-vs-0x3.
  slices::LivePath lp4 = lp120;
  lp4.lms = 0xfu;
  lp4.dspps = 0xfu;
  CHECK(!pcc::validPanelDspps(lp4));
  slices::LivePath lpPartial = lp120;
  lpPartial.lms = 0x7u;
  lpPartial.dspps = 0x3u;
  CHECK(!pcc::validPanelDspps(lpPartial));

  // Atomic capture: stale offset on DSPP2 refuses capture without mutating existing sentinel baseline.
  pcc::PanelPcc sentinel{};
  sentinel.dspps = 0x3u;
  sentinel.dspp[0].enabled = true;
  sentinel.dspp[0].words.w[0][0] = 0x7777u;
  pcc::PanelPcc captured = sentinel;
  m.mmio[slices::pccReg(2, 4)] = 0x42u;
  CHECK(!pcc::capturePanelPcc(pccIo, lp3, captured) && pcc::same(captured, sentinel));
  m.mmio[slices::pccReg(2, 4)] = 0u;
  CHECK(pcc::capturePanelPcc(pccIo, lp3, captured) && captured.dspps == 0x7u);

  pcc::PanelPcc last = captured;
  pcc::NightShift ns;
  const uint64_t unity[9] = {1ull << 32, 0, 0, 0, 1ull << 32, 0, 0, 0, 1ull << 32};
  const uint64_t warm[9] = {1ull << 32, 0, 0, 0, 0x00000000c0000000ull, 0, 0, 0, 0x0000000080000000ull};
  CHECK(ns.setMatrix(unity) == pcc::NightShift::Input::accepted && ns.neutral());
  CHECK(ns.setMatrix(warm) == pcc::NightShift::Input::accepted && !ns.neutral());
  pcc::PanelPcc wanted = pcc::nightShiftPrograms(captured, ns);
  CHECK(wanted.dspps == 0x7u);
  const auto nsApply = pcc::updateNightShift(pccIo, lp3, wanted, last, false);
  CHECK(nsApply.attempted && nsApply.result.ok && nsApply.result.dspps == 0x7u);
  // Deduplication detects DSPP2-only changes.
  pcc::PanelPcc dspp2Only = wanted;
  dspp2Only.dspp[2].words.w[2][2] = 0x3000u;
  CHECK(!pcc::same(dspp2Only, last));
  // Topology mismatch (0x7 vs 0x3) writes nothing.
  slices::LivePath lp2 = lp120;
  lp2.lms = 0x3u;
  lp2.dspps = 0x3u;
  CHECK(!pcc::updateNightShift(pccIo, lp2, wanted, last, true).attempted);
  // Neutral restore preserves per-DSPP bypassed residues.
  CHECK(ns.setMatrix(unity) == pcc::NightShift::Input::accepted && ns.neutral());
  CHECK(pcc::updateNightShift(pccIo, lp3, pcc::nightShiftPrograms(captured, ns), last, false).result.ok);
  for (unsigned d = 0; d < kDsppCount; ++d) {
    CHECK(m.mmio[slices::pccReg(d, 0)] == 0u);
    CHECK(m.mmio[slices::pccReg(d, 0x10)] == 0x1111u * (d + 1u));
  }
  // Clean-skip policy parser & eligibility (policy=1 default strict WC, policy=2 pmap-WC fallback, getMapCacheAttribute).
  CHECK(flip::readCleanSkip(4u, [](const char *, uint32_t fb) { return fb; }) == 1u);
  CHECK(flip::readCleanSkip(4u, [](const char *n, uint32_t fb) { return !strcmp(n, "piano-dpu-clean-skip") ? 2u : fb; }) == 2u);
  CHECK(flip::readCleanSkip(4u, [](const char *n, uint32_t fb) { return !strcmp(n, "piano-dpu-clean-skip") ? 0u : fb; }) == 0u);
  CHECK(flip::readCleanSkip(4u, [](const char *n, uint32_t fb) { return !strcmp(n, "piano-dpu-clean-skip") ? 3u : fb; }) == 0u);
  CHECK(flip::readCleanSkip(3u, [](const char *, uint32_t fb) { return fb; }) == 0u);
  {
    const flip::CleanPages allWc{16, 0, 0};
    const flip::CleanPages mixed{15, 1, 0};
    // Explicit WC via getCacheMode() (shifted 0x400 or unshifted index 4) or getMapCacheAttribute() (0x400).
    CHECK(flip::cleanEligibility(flip::kSurfaceWriteCombined, 0u, 1u, allWc) == flip::CleanReason::eligible);
    CHECK(flip::cleanEligibility(flip::kSurfaceWriteCombinedIndex, 0u, 1u, allWc) == flip::CleanReason::eligible);
    CHECK(flip::cleanEligibility(0u, flip::kMapWriteCombine, 1u, allWc) == flip::CleanReason::eligible);
    CHECK(flip::cleanEligibility(0u, flip::kMapWriteCombine, 1u, mixed) == flip::CleanReason::attributes);
    // Policy 1 rejects zero metadata (unknownMode); policy 2 accepts zero metadata when pmap pages are all WC.
    CHECK(flip::cleanEligibility(0u, 0u, 1u, allWc) == flip::CleanReason::unknownMode);
    CHECK(flip::cleanEligibility(0u, 0u, 2u, allWc) == flip::CleanReason::eligible);
    CHECK(flip::cleanEligibility(0u, 0u, 2u, mixed) == flip::CleanReason::attributes);
    // Non-WC map attributes (e.g. inhibit 0x100 or copyback 0x300) are rejected even under policy=2.
    CHECK(flip::cleanEligibility(0u, 0x100u, 2u, allWc) == flip::CleanReason::mode);
    CHECK(flip::cleanEligibility(flip::kSurfaceWriteCombined, 0x300u, 2u, allWc) == flip::CleanReason::mode);
    // Policy 0 always forces full clean.
    CHECK(flip::cleanEligibility(flip::kSurfaceWriteCombined, flip::kMapWriteCombine, 0u, allWc) == flip::CleanReason::forced);
  }
  // End-to-end Flipper verification with getMapCacheAttribute() and cleanSkipPolicy=2 + 4-page rotating spot-check.
  {
    Sm8635Model pm;
    pm.framePeriodUs = 8333;
    Survey ps;
    ps.clocks = surveyClocks([&](uint64_t pa) { return pm.rd(pa); }, &ps.loads, true);
    surveyDpu(ps, [&](uint64_t pa) { return pm.rd(pa); });
    SmmuSurvey psm = surveySmmu(2, [&](uint32_t off) { return pm.smmuRd(off); });
    std::vector<uint64_t> pageBuf(smmu::kSlotPages, 0);
    flip::Flipper<Sm8635Model> pf(pm);
    pf.cfg.level = 4;
    pf.cfg.clean = 1;
    pf.cfg.cleanSkip = true;
    pf.cfg.cleanSkipPolicy = 2u;
    pf.cfg.detailFlips = 0;
    pf.cfg.irq = true;
    pf.pages = pageBuf.data();
    CHECK(pf.ladder(ps, psm, false) && pf.state == flip::State::ready);

    int surf[2] = {1, 2}, mem[2] = {11, 12};
    auto makeReq = [](void *s, void *mm) {
      PianoDpuFlipRequest req{};
      req.size = sizeof(req);
      req.version = kPianoDpuFlipVersion;
      req.width = kPanelWidth;
      req.height = kPanelHeight;
      req.rowBytes = kSplashStride;
      req.format = flip::kFourccBgra;
      req.planes = 1;
      req.surface = s;
      req.memory = mm;
      return req;
    };

    // Case A: getCacheMode()==0, getMapCacheAttribute()==0x400 -> eligible under policy=1 and policy=2.
    pm.surfMode = 0u;
    pm.surfMapAttr = flip::kMapWriteCombine;
    pm.allWc = true;
    auto req0 = makeReq(&surf[0], &mem[0]);
    CHECK(pf.request(req0, true) == kPianoDpuFlipShown && pf.st.cleanInits == 1u && pf.st.cleanSkips == 0u);
    CHECK(pf.request(req0, true) == kPianoDpuFlipShown && pf.st.cleanSkips == 1u && pm.spotChecks == 1u);

    // Case B: getCacheMode()==0, getMapCacheAttribute()==0 -> eligible under policy=2 (pmap WC verified).
    pm.surfMode = 0u;
    pm.surfMapAttr = 0u;
    auto req1 = makeReq(&surf[1], &mem[1]);
    CHECK(pf.request(req1, true) == kPianoDpuFlipShown && pf.st.cleanInits == 2u);
    CHECK(pf.request(req1, true) == kPianoDpuFlipShown && pf.st.cleanSkips == 2u && pm.spotChecks == 2u);
    // Live pmap downgrade detected by O(1) 4-page spot-check forces fallback clean.
    pm.allWc = false;
    const uint64_t cleansBefore = pm.physCleanCalls;
    CHECK(pf.request(req1, true) == kPianoDpuFlipShown && pm.physCleanCalls == cleansBefore + 1u);
    CHECK(pf.st.cleanReasons[unsigned(flip::CleanReason::attributes)] >= 1u);
  }

  // Z59 (P1-4, ref erhai 80c0c3d9): row-sum Q16.16 integer gamma encoding for non-diagonal 3x3 PCC matrices.
  {
    auto s3132 = [](double v) -> uint64_t {
      return uint64_t(int64_t(std::llround(v * double(1ull << 32))));
    };
    // Exact diagonal Night Shift matrix: 1.0 / 0.73 / 0.45 -> 1.0 / ~0.867 / ~0.696.
    const pcc::Matrix diagEnc = pcc::encode(pcc::diagonal(pcc::kOne, pcc::fromMilli(730), pcc::fromMilli(450)));
    CHECK(diagEnc.m[0][0] == pcc::kOne);
    CHECK(std::abs(pcc::milli(diagEnc.m[1][1]) - 867) <= 1);
    CHECK(std::abs(pcc::milli(diagEnc.m[2][2]) - 696) <= 1);
    CHECK(pcc::same(pcc::encode(pcc::identity()), pcc::identity()));

    // Near-unity Bradford matrix (|offdiag| <= kOne / 256): must NOT snap to diagonal and drop off-diagonals.
    const pcc::Matrix tinyOff{{{pcc::kOne - pcc::fromMilli(3) - pcc::fromMilli(1), pcc::fromMilli(3), pcc::fromMilli(1)},
                               {0, pcc::fromMilli(992), 0},
                               {0, -pcc::fromMilli(1), pcc::fromMilli(986)}}};
    const pcc::Matrix tinyEnc = pcc::encode(tinyOff);
    CHECK(tinyEnc.m[0][1] == pcc::fromMilli(3));
    CHECK(tinyEnc.m[0][0] + tinyEnc.m[0][1] + tinyEnc.m[0][2] == pcc::kOne);
    CHECK(std::abs((tinyEnc.m[2][0] + tinyEnc.m[2][1] + tinyEnc.m[2][2]) - pcc::encodeGain(pcc::fromMilli(985))) <= 2);

    // Grayscale (row sums = 1.0) passes through unchanged; warm grayscale keeps exact gamma-2.2 row sums.
    const pcc::Matrix gray{{{pcc::fromMilli(213), pcc::fromMilli(715), pcc::fromMilli(72)},
                            {pcc::fromMilli(213), pcc::fromMilli(715), pcc::fromMilli(72)},
                            {pcc::fromMilli(213), pcc::fromMilli(715), pcc::fromMilli(72)}}};
    CHECK(pcc::same(pcc::encode(gray), gray));
    const pcc::Matrix warmGray = pcc::multiply(pcc::diagonal(pcc::kOne, pcc::fromMilli(700), pcc::fromMilli(400)), gray);
    const pcc::Matrix warmGrayEnc = pcc::encode(warmGray);
    CHECK(std::abs((warmGrayEnc.m[0][0] + warmGrayEnc.m[0][1] + warmGrayEnc.m[0][2]) - pcc::kOne) <= 2);
    CHECK(std::abs((warmGrayEnc.m[1][0] + warmGrayEnc.m[1][1] + warmGrayEnc.m[1][2]) - pcc::encodeGain(pcc::fromMilli(700))) <= 2);
    CHECK(std::abs((warmGrayEnc.m[2][0] + warmGrayEnc.m[2][1] + warmGrayEnc.m[2][2]) - pcc::encodeGain(pcc::fromMilli(400))) <= 2);

    // Row with negative off-diagonal terms scales cleanly (no warm white-point crush or negative clamping).
    const pcc::Matrix nearOneNeg{{{pcc::kOne, 0, 0},
                                  {0, pcc::kOne, 0},
                                  {-pcc::fromMilli(5), -pcc::fromMilli(15), pcc::fromMilli(990)}}};
    const pcc::Matrix nearOneNegEnc = pcc::encode(nearOneNeg);
    CHECK(std::abs((nearOneNegEnc.m[2][0] + nearOneNegEnc.m[2][1] + nearOneNegEnc.m[2][2]) - pcc::encodeGain(pcc::fromMilli(970))) <= 2);
    CHECK(nearOneNegEnc.m[2][2] > pcc::kOne && nearOneNegEnc.m[2][2] < pcc::fromMilli(1010));

    // Zero/negative row sum and >= 1.0 row sum boundary guards.
    const pcc::Matrix zeroRow{{{0, 0, 0}, {-pcc::fromMilli(100), pcc::fromMilli(50), 0}, {pcc::kOne, pcc::kOne, 0}}};
    CHECK(pcc::same(pcc::encode(zeroRow), zeroRow));

    // State::pcc() reports approximate=true for non-diagonal when encoding is enabled, and bypasses encode when disabled.
    pcc::State st;
    CHECK(st.setMatrix(0u, nearOneNeg));
    bool approxState = false;
    const pcc::Matrix encM = st.pcc(true, &approxState);
    CHECK(approxState && encM.m[2][2] == nearOneNegEnc.m[2][2]);
    const pcc::Matrix rawM = st.pcc(false, &approxState);
    CHECK(approxState && pcc::same(rawM, nearOneNeg));

    // NightShift::corrected() encodes non-diagonal shear & scaled permutation matrices and preserves exact S3.15 words.
    pcc::NightShift direct;
    CHECK(direct.setMatrix(unity) == pcc::NightShift::Input::accepted);
    const uint64_t shear[9] = {s3132(1), s3132(.25), s3132(.03125), s3132(-.25), s3132(.71875), s3132(.1875), 0, 0, s3132(.5)};
    CHECK(direct.setMatrix(shear) == pcc::NightShift::Input::accepted);
    const pcc::Matrix shearEnc = direct.corrected();
    CHECK(shearEnc.m[0][1] == pcc::kOne / 4 && shearEnc.m[1][0] == -20616);
    CHECK(shearEnc.m[1][1] == 59270 && shearEnc.m[0][2] == pcc::kOne / 32 && shearEnc.m[1][2] == 15462);
    CHECK(shearEnc.m[2][2] == 47824);

    // NightShift warm non-diagonal matrix + S3.15 PCC word verification (matches erhai 80c0c3d9).
    pcc::NightShift warmNs;
    const uint64_t warmNonDiag[9] = {
      s3132(1.0), s3132(0.125), 0,
      s3132(-0.25), s3132(0.75), 0,
      0, 0, s3132(0.5),
    };
    CHECK(warmNs.setMatrix(unity) == pcc::NightShift::Input::accepted);
    CHECK(warmNs.setMatrix(warmNonDiag) == pcc::NightShift::Input::accepted);
    const pcc::Matrix warmEnc = warmNs.corrected();
    CHECK(warmEnc.m[1][0] == -23912 && warmEnc.m[0][1] == pcc::kOne / 8 && warmEnc.m[2][2] == 47824);
    const pcc::Words warmWords = pcc::pccWords(warmEnc, true);
    CHECK(warmWords.w[0][0] == 0x8000u && warmWords.w[0][1] == 0x1000u);
    CHECK(warmWords.w[1][0] == 0x3d14cu && warmWords.w[1][1] == 0x8c1cu && warmWords.w[2][2] == 0x5d68u);

    // Brightness dimming after non-diagonal grayscale preserves proportional warm gray.
    const uint64_t grayRaw[9] = {
      s3132(0.2126), s3132(0.7152), s3132(0.0722),
      s3132(0.2126), s3132(0.7152), s3132(0.0722),
      s3132(0.2126), s3132(0.7152), s3132(0.0722),
    };
    const pcc::Matrix grayDec = pcc::decodeS3132(grayRaw, false).m;
    CHECK(direct.setMatrix(grayRaw) == pcc::NightShift::Input::accepted);
    direct.setCorrection(pcc::kOne / 2);
    const pcc::Matrix dimmedGray = direct.corrected();
    for (unsigned o = 0; o < 3; ++o)
      for (unsigned c = 0; c < 3; ++c) {
        CHECK(dimmedGray.m[o][c] == dimmedGray.m[0][c]);
        CHECK(std::abs(dimmedGray.m[o][c] - grayDec.m[0][c] / 2) <= 1);
      }
  }
}

static void testPostWakeAndTransientUnderrunTolerance() {
  // 1. Client header contract: output flag distinct from kPianoDpuFlipOutCursorShown.
  CHECK(kPianoDpuFlipOutTransientUnderrun != 0u);
  CHECK((kPianoDpuFlipOutTransientUnderrun & kPianoDpuFlipOutCursorShown) == 0u);
  CHECK(pianoDpuFlipIsFatalForUbwc(kPianoDpuFlipUnderrun, false));
  CHECK(pianoDpuFlipIsFatalForUbwc(kPianoDpuFlipUnderrun, true));

  // 2. settleAfterColdWake() waits for 1 VBL and clears both HW & IRQ-sticky underflow bits.
  {
    Sm8635Model m;
    m.framePeriodUs = 8333;
    m.topIntrStatus |= slices::kUnderrunBits;
    m.stickyBits |= 1u << 26;
    struct SettleIo {
      Sm8635Model &m;
      uint32_t cleared = 0;
      uint32_t rd(uint64_t pa) { return m.rd(pa); }
      bool wr(uint64_t pa, uint32_t v) {
        if (!slices::storeAllowed(pa, v)) return false;
        if (pa == kMdp + slices::kTopIntrClear) cleared |= v;
        m.wr(pa, v);
        return true;
      }
      void sleepMs(uint32_t ms) { m.advanceTo(m.nowUsVal + uint64_t(ms) * 1000u); }
    } sio{m};
    const auto res = slices::settleAfterColdWake(sio, [&]() {
      const uint32_t b = m.stickyBits & slices::kUnderrunBits;
      m.stickyBits &= ~slices::kUnderrunBits;
      return b;
    }, 50u, 2u);
    CHECK(res.vblSeen && res.endFrame != res.startFrame && res.waitedMs <= 16u);
    CHECK(res.clearedHw == slices::kUnderrunBits && sio.cleared == slices::kUnderrunBits);
    CHECK(res.clearedSticky == (1u << 26));
    CHECK((m.topIntrStatus & slices::kUnderrunBits) == 0u);
    CHECK((m.stickyBits & slices::kUnderrunBits) == 0u);
  }

  // 3. settleAfterColdWake() bounded timeout fail-safe when INTF1 frame counter stalls.
  {
    struct StallIo {
      uint32_t topStatus = slices::kUnderrunBits;
      uint32_t cleared = 0;
      uint32_t slept = 0;
      uint32_t rd(uint64_t pa) {
        if (pa == kMdp + kTopIntrStatus) return topStatus;
        return 42u;  // frame counter stuck
      }
      bool wr(uint64_t pa, uint32_t v) {
        if (!slices::storeAllowed(pa, v)) return false;
        if (pa == kMdp + slices::kTopIntrClear) {
          cleared |= v;
          topStatus &= ~v;
        }
        return true;
      }
      void sleepMs(uint32_t ms) { slept += ms; }
    } stallIo;
    uint32_t sticky = 1u << 28;
    const auto res = slices::settleAfterColdWake(stallIo, [&]() {
      const uint32_t b = sticky & slices::kUnderrunBits;
      sticky &= ~slices::kUnderrunBits;
      return b;
    }, 20u, 5u);
    CHECK(!res.vblSeen && res.waitedMs == 20u && stallIo.slept == 20u);
    CHECK(res.clearedHw == slices::kUnderrunBits && stallIo.topStatus == 0u);
    CHECK(res.clearedSticky == (1u << 28) && sticky == 0u);
    // Zero pollStepMs guard: clamps to 1 ms instead of spinning forever.
    stallIo.slept = 0;
    const auto res0 = slices::settleAfterColdWake(stallIo, []() { return 0u; }, 3u, 0u);
    CHECK(!res0.vblSeen && res0.waitedMs == 3u && stallIo.slept == 3u);
  }

  // 4. Post-wake single transient underrun, 1-2 consecutive + clean-flip reset, 3-hit escalation.
  {
    Sm8635Model m;
    Survey s;
    s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
    surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
    SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });
    flip::Flipper<Sm8635Model> f(m);
    std::vector<uint64_t> pageBuf(smmu::kSlotPages);
    f.pages = pageBuf.data();
    f.cfg.level = 4;
    CHECK(f.ladder(s, sm, false));

    int surfs[8] = {1, 2, 3, 4, 5, 6, 7, 8}, m0 = 20;
    auto makeReq = [&](int idx) {
      PianoDpuFlipRequest req{};
      req.size = sizeof(req);
      req.version = kPianoDpuFlipVersion;
      req.surface = &surfs[idx];
      req.memory = &m0;
      req.offset = 0;
      req.rowBytes = kSplashStride;
      req.width = kPanelWidth;
      req.height = kPanelHeight;
      req.format = flip::kFourccBgra;
      req.planes = 1;
      return req;
    };

    // Arm post-wake grace window (cold wake completion hook).
    f.notePanelWake();
    CHECK(f.st.panelWakes == 1 && f.wakeGraceFlips == f.cfg.wakeGraceFlips);

    // Single transient underrun on first post-wake flip: clears status, keeps frame latched & slots.shown aligned, stays ready!
    m.topIntrStatus |= 1u << 26;
    m.stickyBits |= 1u << 28;
    auto r = makeReq(0);
    CHECK(f.request(r, true) == kPianoDpuFlipShown);
    CHECK(r.latched == 1 && (r.outFlags & kPianoDpuFlipOutTransientUnderrun));
    CHECK(f.state == flip::State::ready && f.smmuOn && f.failure == nullptr);
    CHECK(f.slots.shown == 0 && f.slots.pending == -1);
    CHECK(f.current.surface && f.current.base == smmu::slotIova(0));
    CHECK((m.topIntrStatus & flip::kUnderrunBits) == 0u && (m.stickyBits & flip::kUnderrunBits) == 0u);
    CHECK(f.st.transientUnderruns == 1 && f.st.flips == 1 && f.consecutiveNonCursorUnderruns == 1);
    CHECK(f.st.cursorTransientRefusals == 0);
    CHECK(f.wakeGraceFlips == f.cfg.wakeGraceFlips - 1);

    // watch() during post-wake grace window also tolerates a transient underrun (clears status, stays ready).
    m.topIntrStatus |= 1u << 26;
    f.watch();
    CHECK(f.state == flip::State::ready && (m.topIntrStatus & flip::kUnderrunBits) == 0u);
    CHECK(f.st.transientUnderruns == 2 && f.consecutiveNonCursorUnderruns == 2);

    // Clean flip resets consecutive counter to 0 and keeps service ready without transient flag.
    r = makeReq(1);
    CHECK(f.request(r, true) == kPianoDpuFlipShown);
    CHECK(r.latched == 1 && !(r.outFlags & kPianoDpuFlipOutTransientUnderrun));
    CHECK(f.consecutiveNonCursorUnderruns == 0 && f.state == flip::State::ready);

    // 2 consecutive underruns followed by a clean flip -> counter resets again, stays ready.
    for (int i = 0; i < 2; ++i) {
      m.topIntrStatus |= 1u << 26;
      r = makeReq(2 + i);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
      CHECK(r.latched == 1 && (r.outFlags & kPianoDpuFlipOutTransientUnderrun));
      CHECK(f.state == flip::State::ready && f.slots.shown == f.slots.find(&surfs[2 + i], &m0) && f.slots.pending == -1);
      CHECK(f.consecutiveNonCursorUnderruns == uint32_t(i + 1));
    }
    r = makeReq(4);
    CHECK(f.request(r, true) == kPianoDpuFlipShown);
    CHECK(r.latched == 1 && !(r.outFlags & kPianoDpuFlipOutTransientUnderrun));
    CHECK(f.consecutiveNonCursorUnderruns == 0 && f.state == flip::State::ready);

    // 3 consecutive underruns with zero clean flips -> 3rd escalates to permanent revert!
    for (int i = 0; i < 2; ++i) {
      m.topIntrStatus |= 1u << 26;
      r = makeReq(5 + i);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
      CHECK(r.latched == 1 && (r.outFlags & kPianoDpuFlipOutTransientUnderrun));
      CHECK(f.state == flip::State::ready);
    }
    m.topIntrStatus |= 1u << 28;
    r = makeReq(7);
    CHECK(f.request(r, true) == kPianoDpuFlipUnderrun);
    CHECK(f.state == flip::State::failed && !f.smmuOn && f.revertComplete);
    CHECK(f.failure && strcmp(f.failure, "an underrun at a flip") == 0);
    CHECK(f.st.transientUnderruns == 6 && f.st.cursorTransientRefusals == 0);
  }
}

static void testZ40CursorQosLayerActiveAnd7Modes() {
  // 1. copyQos=true propagates VIG0 DANGER/SAFE/CREQ/CDP LUTs, falls back on 0 for indices 0..3
  //    (never zeroes a priority LUT), allows CDP=0, and writes SW_PIX_EXT REQ_PIXELS=sl.srcSize().
  {
    Sm8635Model m;
    m.useVigSplash();
    const uint64_t vig0 = kMdp + kPipes[0].base;
    const uint64_t dma0 = kMdp + kPipes[2].base;
    const uint64_t dma1 = kMdp + kPipes[3].base;
    m.mmio[vig0 + cursor::kQosOffsets[0]] = 0x0000ffffu;  // DANGER_LUT (non-zero -> copied)
    m.mmio[vig0 + cursor::kQosOffsets[1]] = 0u;           // SAFE_LUT (zero -> fallback to kDmaSafeLut)
    m.mmio[vig0 + cursor::kQosOffsets[2]] = 0x44556666u;  // CREQ_LUT_0 (non-zero -> copied)
    m.mmio[vig0 + cursor::kQosOffsets[3]] = 0x00112233u;  // CREQ_LUT_1 (non-zero -> copied)
    m.mmio[vig0 + cursor::kQosOffsets[4]] = 0u;           // CDP_CNTL (0 allowed)
    m.mmio[vig0 + kFetchConfig] = 0x000c0087u;
    m.mmio[vig0 + kQosCtrl] = 0x00000001u;

    Survey s;
    s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
    surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
    SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });
    flip::Flipper<Sm8635Model> f(m);
    std::vector<uint64_t> pageBuf(smmu::kSlotPages);
    f.pages = pageBuf.data();
    f.cfg.level = 4;
    f.cfg.cursorEnabled = true;
    f.cfg.cursorCopyQos = true;
    CHECK(f.ladder(s, sm, false));
    CHECK(f.path.cursorPlan.refFetchConfig == 0x87u);  // HBB bits [20:18] stripped for linear DMA

    int base0 = 1, baseMem0 = 11, cur0 = 100, curMem0 = 110;
    PianoDpuFlipRequest req{};
    req.size = sizeof(req);
    req.version = kPianoDpuFlipVersion;
    req.surface = &base0; req.memory = &baseMem0;
    req.rowBytes = kSplashStride; req.width = kPanelWidth; req.height = kPanelHeight;
    req.format = flip::kFourccBgra; req.planes = 1;
    req.flags = kPianoDpuFlipFlagCursorPresent;
    req.cursorSurface = &cur0; req.cursorMemory = &curMem0;
    req.cursorRowBytes = 256; req.cursorWidth = req.cursorHeight = 64;
    req.cursorSrcW = req.cursorSrcH = 64; req.cursorDstX = 1580; req.cursorDstY = 100;
    CHECK(f.request(req, true) == kPianoDpuFlipShown);

    const uint32_t expectedReq = (64u << 16) | 64u;
    CHECK(m.mmio[dma0 + cursor::kQosOffsets[0]] == 0x0000ffffu);
    CHECK(m.mmio[dma0 + cursor::kQosOffsets[1]] == cursor::kDmaSafeLut);
    CHECK(m.mmio[dma0 + cursor::kQosOffsets[2]] == 0x44556666u);
    CHECK(m.mmio[dma0 + cursor::kQosOffsets[3]] == 0x00112233u);
    CHECK(m.mmio[dma0 + cursor::kQosOffsets[4]] == 0u);
    CHECK(m.mmio[dma0 + kFetchConfig] == 0x87u);
    CHECK(m.mmio[dma0 + kQosCtrl] == 0x1u);
    CHECK(m.mmio[dma0 + kOpMode] == cursor::kOpModePeOverrideBit);
    for (uint32_t ext : cursor::kPixExtOffsets) {
      CHECK(m.mmio[dma0 + ext] == 0u);
      CHECK(m.mmio[dma0 + ext + 4u] == 0u);
      CHECK(m.mmio[dma0 + ext + 8u] == expectedReq);
    }
    CHECK(m.mmio[dma1 + kOpMode] == 0u);  // single-pipe Source-Split leaves DMA1 untouched
  }

  // 2. SM8635 DPU 10.x kCtlLayerActive (0x130) reads 0: activeMixers() / readPath() / PCC
  //    must derive active LMs/DSPPs from CTL_LAYER*, and out-of-range ctl must return 0.
  {
    Sm8635Model m;
    seedCsotO81Timings(m);
    const uint64_t ctl0 = kMdp + kCtlBase;
    m.mmio[ctl0 + kCtlLayerActive] = 0u;
    Sm8635SlicesIo io{m, false, false, {}};
    CHECK(slices::activeMixers(io, kCtlCount) == 0u);  // bounds guard
    CHECK(slices::activeMixers(io, 0u) == 0x3u);
    const slices::LivePath lp = slices::readPath(io, true);
    CHECK(lp.ok && lp.ctl == 0 && lp.lms == 0x3u && lp.dspps == 0x3u);
    CHECK(pcc::validPanelDspps(lp));

    // Also verify border-out bit alone identifies active LMs when CTL_LAYER_ACTIVE=0.
    m.mmio[ctl0 + kCtlLayerBase] = kCtlLayerBorderOut;
    m.mmio[ctl0 + kCtlLayerBase + 4] = kCtlLayerBorderOut;
    m.mmio[ctl0 + kCtlLayerExtBase] = 0u;
    m.mmio[ctl0 + kCtlLayerExtBase + 4] = 0u;
    CHECK(slices::activeMixers(io, 0u) == 0x3u);
  }

  // 3. 7-step seamless refresh rates aligned to DpuModes.h's 3 verified DCS rate groups.
  {
    CHECK(modes::kModeCount == 7u);
    const unsigned expectedHz[7] = {120u, 60u, 144u, 90u, 50u, 48u, 30u};
    const unsigned expectedGrp[7] = {0u, 0u, 1u, 2u, 2u, 2u, 2u};
    Sm8635Model m;
    seedCsotO81Timings(m);
    Sm8635SlicesIo io{m, false, false, {}};
    const slices::LivePath lp = slices::readPath(io, true);
    CHECK(lp.ok);
    const modes::LinkLive live{
        lp.link[0].hsyncCtl, lp.link[0].period,
        io.rd(slices::intfReg(1, kIntfVsyncWidth)),
        io.rd(slices::intfReg(1, kIntfDispVStart)),
        io.rd(slices::intfReg(1, kIntfDispVEnd)),
        io.rd(slices::intfReg(1, kIntfDispHctl)),
        lp.link[0].dsiTotal,
        io.rd(slices::dsiReg(0, kDsiActiveH)),
        io.rd(slices::dsiReg(0, kDsiActiveV)),
        lp.link[0].progFetch,
    };
    const modes::Geometry g = modes::geometry(live);
    CHECK(g.ok);
    for (unsigned i = 0; i < 7u; ++i) {
      CHECK(kModes[i].hz == expectedHz[i]);
      const Mode *found = modes::modeByHz(expectedHz[i]);
      CHECK(found == &kModes[i]);
      CHECK(modes::rateGroupId(kModes[i]) == expectedGrp[i]);
      const modes::LinkWords w = modes::plan(g, kModes[i]);
      CHECK(w.hz == expectedHz[i]);
      if (expectedHz[i] != 144u) {
        CHECK(w.htotal == 572u);
        CHECK(w.pixelClockHz == 158558400ULL);
      } else {
        CHECK(w.htotal == 477u);
      }
      const modes::RateGroup rg = modes::rateGroup(kModes[i], false);
      CHECK(rg.count == 4u && rg.w[0].command == 0xffu && rg.w[0].param == 0x10u &&
            rg.w[1].command == 0xfbu && rg.w[1].param == 0x01u);
      if (expectedGrp[i] == 0u) CHECK(rg.w[2].param == 0x91u && rg.w[3].param == 0x40u);
      else if (expectedGrp[i] == 1u) CHECK(rg.w[2].param == 0x00u && rg.w[3].param == 0x00u);
      else CHECK(rg.w[2].param == 0x00u && rg.w[3].param == 0x80u);
    }
    CHECK(modes::sameGroup(*modes::modeByHz(120u), *modes::modeByHz(60u)));
    CHECK(modes::sameGroup(*modes::modeByHz(90u), *modes::modeByHz(50u)));
    CHECK(modes::sameGroup(*modes::modeByHz(90u), *modes::modeByHz(48u)));
    CHECK(modes::sameGroup(*modes::modeByHz(90u), *modes::modeByHz(30u)));
    CHECK(!modes::sameGroup(*modes::modeByHz(120u), *modes::modeByHz(90u)));
    CHECK(!modes::sameGroup(*modes::modeByHz(120u), *modes::modeByHz(144u)));
    CHECK(!modes::sameGroup(*modes::modeByHz(90u), *modes::modeByHz(144u)));
  }
}

static void testTurnipDpuSmmuCursor16HupcfAndSettleRecovery() {
  // 1. kCursorSlots == 16, kOverlaySlots == 4 (32 MiB each), kBaseTablePages == 146 (584 KiB),
  //    kMultiLayerTablePages == 210 (840 KiB), plus kSctlrHupcf in wantRegs().
  CHECK(smmu::kCursorSlots == 16u);
  CHECK(smmu::kOverlaySlots == 4u);
  CHECK(smmu::kBaseTablePages == 146u);
  CHECK(smmu::kBaseTableBytes == 146ull * 4096ull);
  CHECK(smmu::kMultiLayerTablePages == 210u);
  CHECK(smmu::kMultiLayerTableBytes == 210ull * 4096ull);
  CHECK(smmu::tablePagesFor(false) == 146u && smmu::tablePagesFor(true) == 210u);
  CHECK(smmu::kTablePages == 210u);
  CHECK(smmu::kTableBytes == 210ull * 4096ull);
  CHECK(smmu::kSctlrHupcf == (1u << 8));
  CHECK(smmu::cursorSlotIova(0) == 0x20000000u);
  CHECK(smmu::cursorSlotIova(15) == 0x21e00000u);
  CHECK(smmu::overlaySlotIova(0) == 0x24000000u);
  CHECK(smmu::overlaySlotIova(3) == 0x2a000000u);
  {
    smmu::BankPlan p1{};
    p1.stage = smmu::Stage::s1;
    p1.pasize = 2;
    smmu::BankRegs found{};
    found.sctlr = 0xe0u;
    const smmu::BankRegs w1 = smmu::wantRegs(p1, found, 0x100000000ull);
    CHECK((w1.sctlr & smmu::kSctlrHupcf) != 0u);
    CHECK((w1.sctlr & smmu::kSctlrCfcfg) == 0u);
    CHECK((w1.sctlr & (smmu::kSctlrM | smmu::kSctlrCfre | smmu::kSctlrCfie)) ==
          (smmu::kSctlrM | smmu::kSctlrCfre | smmu::kSctlrCfie));

    smmu::BankPlan p2 = p1;
    p2.stage = smmu::Stage::s2;
    const smmu::BankRegs w2 = smmu::wantRegs(p2, found, 0x100000000ull);
    CHECK((w2.sctlr & smmu::kSctlrHupcf) != 0u);
    CHECK((w2.sctlr & smmu::kSctlrCfcfg) == 0u);
  }

  // 2. Live ladder verifies default latchMs == 84, HUPCF written to bank SCTLR, and 16 distinct cursor shapes
  //    mapped simultaneously with zero SMMU evictions (no TLBIALL thrash during window resize).
  {
    Sm8635Model m;
    m.useVigSplash();
    Survey s;
    s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
    surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
    SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });
    flip::Flipper<Sm8635Model> f(m);
    CHECK(f.cfg.latchMs == 84u);
    std::vector<uint64_t> pageBuf(smmu::kSlotPages);
    f.pages = pageBuf.data();
    f.cfg.level = 4;
    f.cfg.cursorEnabled = true;
    f.cfg.ubwcEnabled = true;
    f.cfg.cursorWarmupUbwcFlips = 0;
    CHECK(f.ladder(s, sm, false));
    CHECK((m.smmuRd(Sm8635Model::kCbOff + smmu::kSctlr) & smmu::kSctlrHupcf) != 0u);

    int base0 = 1, baseMem0 = 11;
    int curSurfs[16] = {}, curMems[16] = {};
    for (int i = 0; i < 16; ++i) {
      curSurfs[i] = 200 + i;
      curMems[i] = 300 + i;
      PianoDpuFlipRequest req{};
      req.size = sizeof(req);
      req.version = kPianoDpuFlipVersion;
      req.surface = &base0;
      req.memory = &baseMem0;
      req.rowBytes = kSplashStride;
      req.width = kPanelWidth;
      req.height = kPanelHeight;
      req.format = flip::kFourccBgra;
      req.planes = 1;
      req.flags = kPianoDpuFlipFlagCursorPresent;
      req.cursorSurface = &curSurfs[i];
      req.cursorMemory = &curMems[i];
      req.cursorRowBytes = 256;
      req.cursorWidth = req.cursorHeight = 64;
      req.cursorSrcW = req.cursorSrcH = 64;
      req.cursorDstX = 100 + i * 16;
      req.cursorDstY = 100;
      CHECK(f.request(req, true) == kPianoDpuFlipShown);
      CHECK((req.outFlags & kPianoDpuFlipOutCursorShown) != 0u);
    }
    CHECK(f.cursorSlots.used() == 16u);
    CHECK(f.st.evictions == 0u);
    CHECK(smmu::lookup(f.tables, smmu::cursorSlotIova(0)).ok);
    CHECK(smmu::lookup(f.tables, smmu::cursorSlotIova(15)).ok);
    // 17th cursor glyph evicts LRU cursor slot 0 cleanly.
    {
      int cur16 = 216, curMem16 = 316;
      PianoDpuFlipRequest req{};
      req.size = sizeof(req);
      req.version = kPianoDpuFlipVersion;
      req.surface = &base0;
      req.memory = &baseMem0;
      req.rowBytes = kSplashStride;
      req.width = kPanelWidth;
      req.height = kPanelHeight;
      req.format = flip::kFourccBgra;
      req.planes = 1;
      req.flags = kPianoDpuFlipFlagCursorPresent;
      req.cursorSurface = &cur16;
      req.cursorMemory = &curMem16;
      req.cursorRowBytes = 256;
      req.cursorWidth = req.cursorHeight = 64;
      req.cursorSrcW = req.cursorSrcH = 64;
      req.cursorDstX = 400;
      req.cursorDstY = 100;
      CHECK(f.request(req, true) == kPianoDpuFlipShown);
      CHECK(f.cursorSlots.shown == 0 && f.cursorSlots.used() == 16u && f.st.evictions == 1u);
    }

    // 3. SurfacePixels UBWC 4.0 plane-0 layout accepted end-to-end by PianoDpu Flipper.
    SurfacePlane sp{0, kPanelWidth, kPanelHeight, kSplashStride, 4, 1, SurfaceCompressionAgx, 1,
                    32ull * 1024ull * 1024ull};
    const SurfacePixels px = surfacePixels(sp);
    CHECK(px.flagsBytesPerRow == 256u && px.flagsBytes == 139264ull && px.offset == 139264ull);
    int ubwcSurf = 500, ubwcMem = 501;
    PianoDpuFlipRequest ureq{};
    ureq.size = sizeof(ureq);
    ureq.version = kPianoDpuFlipVersion;
    ureq.surface = &ubwcSurf;
    ureq.memory = &ubwcMem;
    ureq.offset = px.offset;
    ureq.rowBytes = px.bytesPerRow;
    ureq.metaOffset = px.offset - px.flagsBytes;
    ureq.metaRowBytes = px.flagsBytesPerRow;
    ureq.width = kPanelWidth;
    ureq.height = kPanelHeight;
    ureq.format = flip::kFourccBgra;
    ureq.planes = 2;
    ureq.flags = kPianoDpuFlipFlagUbwc4;
    CHECK(f.request(ureq, true) == kPianoDpuFlipShown);
    CHECK(f.current.ubwc && f.st.ubwcFlips == 1u);

    // 4. Non-fatal unlatched + settle() recovery on both base flip and toBoot().
    int surfA = 600, surfB = 601, memA = 610, memB = 611;
    auto makeLinear = [&](void *surf, void *mem) {
      PianoDpuFlipRequest req{};
      req.size = sizeof(req);
      req.version = kPianoDpuFlipVersion;
      req.surface = surf;
      req.memory = mem;
      req.rowBytes = kSplashStride;
      req.width = kPanelWidth;
      req.height = kPanelHeight;
      req.format = flip::kFourccBgra;
      req.planes = 1;
      return req;
    };

    // Stall CTL_FLUSH during flip to surfA: returns kPianoDpuFlipLatch but stays ready!
    m.stuckFlush = true;
    auto reqA = makeLinear(&surfA, &memA);
    CHECK(f.request(reqA, true) == kPianoDpuFlipLatch);
    CHECK(f.state == flip::State::ready && f.smmuOn && f.unlatched);
    CHECK(f.slots.pending >= 0 && f.st.latchTimeouts == 1u && f.st.lateLatches == 0u);
    const int pendingSlotA = f.slots.pending;

    // Retrying surfA while CTL_FLUSH is STILL stuck must NOT take the reshow shortcut.
    auto reqARetry = makeLinear(&surfA, &memA);
    CHECK(f.request(reqARetry, true) == kPianoDpuFlipLatch);
    CHECK(f.state == flip::State::ready && f.unlatched && f.st.latchTimeouts == 2u);

    // Hardware finally latches surfA asynchronously (CTL_FLUSH clears): next request calls settle()!
    m.stuckFlush = false;
    m.ctl0Flush = 0;
    auto reqB = makeLinear(&surfB, &memB);
    CHECK(f.request(reqB, true) == kPianoDpuFlipShown);
    CHECK(!f.unlatched && f.st.lateLatches == 1u && f.slots.pending == -1 && f.slots.shown != pendingSlotA);

    // Stall CTL_FLUSH during toBoot(): stays ready, keeps current shown slot pinned until late latch settles!
    const int shownBeforeBoot = f.slots.shown;
    CHECK(shownBeforeBoot >= 0);
    m.stuckFlush = true;
    PianoDpuFlipRequest bootReq{};
    bootReq.size = sizeof(bootReq);
    bootReq.version = kPianoDpuFlipVersion;
    CHECK(f.request(bootReq, true) == kPianoDpuFlipLatch);
    CHECK(f.state == flip::State::ready && f.smmuOn && f.unlatched);
    CHECK(f.slots.shown == shownBeforeBoot && f.st.latchTimeouts == 3u);

    // Once boot-back latches late, settle() releases slots.shown back to -1 and next toBoot() succeeds immediately.
    m.stuckFlush = false;
    m.ctl0Flush = 0;
    CHECK(f.request(bootReq, true) == kPianoDpuFlipShown);
    CHECK(!f.unlatched && f.slots.shown == -1 && f.slots.pending == -1 && f.st.lateLatches == 2u);

    // 5. Chained timeout SMMU slot-pinning safety:
    //    (a) Flip A times out (slots.pending >= 0) -> toBoot() times out while CTL_FLUSH stays stuck:
    //        slots.pending MUST remain pinned until CTL_FLUSH clears and settle() releases both shown & pending.
    m.stuckFlush = true;
    auto reqChainedA = makeLinear(&surfA, &memA);
    CHECK(f.request(reqChainedA, true) == kPianoDpuFlipLatch);
    CHECK(f.state == flip::State::ready && f.unlatched && f.slots.pending >= 0);
    const int chainedPendingSlot = f.slots.pending;
    CHECK(f.request(bootReq, true) == kPianoDpuFlipLatch);
    CHECK(f.state == flip::State::ready && f.unlatched && f.slots.pending == chainedPendingSlot);
    m.stuckFlush = false;
    m.ctl0Flush = 0;
    CHECK(f.request(bootReq, true) == kPianoDpuFlipShown);
    CHECK(!f.unlatched && f.slots.shown == -1 && f.slots.pending == -1 && f.st.lateLatches == 3u);

    //    (b) Cursor flip times out (cursorSlots.pending >= 0) -> base-only flip (cs < 0) times out while stuck:
    //        cursorSlots.pending MUST remain pinned until CTL_FLUSH clears and settle() releases it.
    m.stuckFlush = true;
    auto reqCurTimeout = makeLinear(&surfA, &memA);
    reqCurTimeout.flags = kPianoDpuFlipFlagCursorPresent;
    reqCurTimeout.cursorSurface = &curSurfs[1];
    reqCurTimeout.cursorMemory = &curMems[1];
    reqCurTimeout.cursorRowBytes = 256;
    reqCurTimeout.cursorWidth = reqCurTimeout.cursorHeight = 64;
    reqCurTimeout.cursorSrcW = reqCurTimeout.cursorSrcH = 64;
    reqCurTimeout.cursorDstX = 120;
    reqCurTimeout.cursorDstY = 120;
    const uint32_t curTimeoutRes = f.request(reqCurTimeout, true);
    CHECK(curTimeoutRes == kPianoDpuFlipCursorTransient || curTimeoutRes == kPianoDpuFlipLatch);
    CHECK(f.state == flip::State::ready && f.unlatched && f.cursorSlots.pending >= 0);
    const int pinnedCursorSlot = f.cursorSlots.pending;
    auto reqNoCurTimeout = makeLinear(&surfB, &memB);
    CHECK(f.request(reqNoCurTimeout, true) == kPianoDpuFlipLatch);
    CHECK(f.state == flip::State::ready && f.unlatched && f.cursorSlots.pending == pinnedCursorSlot);
    m.stuckFlush = false;
    m.ctl0Flush = 0;
    auto reqCleanAfter = makeLinear(&surfB, &memB);
    CHECK(f.request(reqCleanAfter, true) == kPianoDpuFlipShown);
    CHECK(!f.unlatched && f.cursorSlots.shown == -1 && f.cursorSlots.pending == -1 && f.st.lateLatches == 4u);
  }
}

static void testZ45VsyncSliceAndTopIntrStatusRace() {
  // 1. Dynamic kVsyncSliceUs: periodUs ? periodUs + 3000 : 12000.
  CHECK(flip::vsyncSliceUs(0u) == 12000u);
  CHECK(flip::vsyncSliceUs(8333u) == 11333u);   // 120 Hz -> ~11.3 ms
  CHECK(flip::vsyncSliceUs(16667u) == 19667u);  // 60 Hz -> ~19.7 ms
  CHECK(flip::vsyncSliceUs(6949u) == 9949u);    // 144 Hz -> ~9.95 ms

  // 2. Verify Flipper::vsyncPeriodUs() derives exact frame period from live INTF1 VSYNC_PERIOD_F0.
  Sm8635Model m;
  seedCsotO81Timings(m);  // 120 Hz: 572 * 2310 = 1,321,320 clocks @ 158,558,400 Hz -> 8334 us
  Survey s;
  s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
  surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
  SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });

  flip::Flipper<Sm8635Model> f(m);
  std::vector<uint64_t> pageBuf(smmu::kSlotPages);
  f.pages = pageBuf.data();
  f.cfg.level = 4;
  CHECK(f.ladder(s, sm, false));
  CHECK(f.vsyncPeriodUs() == 8334u);
  CHECK(flip::vsyncSliceUs(f.vsyncPeriodUs()) == 11334u);

  // Switch INTF1 VSYNC_PERIOD_F0 to 60 Hz (572 * 4620 = 2,642,640 clocks -> 16667 us).
  const uint64_t intf1PeriodPa = kMdp + kIntfBase + kIntfStride + kIntfVsyncPeriod;
  m.mmio[intf1PeriodPa] = 572u * 4620u;
  CHECK(f.vsyncPeriodUs() == 16667u);
  CHECK(flip::vsyncSliceUs(f.vsyncPeriodUs()) == 19667u);

  // Zero / unreadable VSYNC_PERIOD_F0 falls back to 12000 us.
  m.mmio[intf1PeriodPa] = 0u;
  CHECK(f.vsyncPeriodUs() == 0u);
  CHECK(flip::vsyncSliceUs(f.vsyncPeriodUs()) == 12000u);

  // 3. Stale raw kVsyncIntf1 latched while CTL_FLUSH is still pending (mask/delivery race):
  //    waitLatch clears kVsyncIntf1, re-checks CTL_FLUSH, and retries without counting a false irqMiss().
  m.mmio[intf1PeriodPa] = 572u * 2310u;  // 120 Hz -> sliceUs = 11334 us
  m.framePeriodUs = 8333;
  f.vsyncOn();
  // Position nextFrameUs beyond one 11334 us slice (simulate brief jitter/stretch) with stale raw kVsyncIntf1.
  m.nextFrameUs = m.nowUsVal + 14000;
  m.topIntrStatus |= flip::kVsyncIntf1;
  m.ctl0Flush = f.path.flushMask;
  const uint32_t missesBefore = m.totalMisses;
  const flip::Latch l = f.waitLatch(m.lastVsyncSeq(), f.path.flushMask);
  f.vsyncOff();
  CHECK(l.ok);
  CHECK(l.slices == 2u && l.irqs == 1u);
  CHECK(m.totalMisses == missesBefore);  // Zero false irqMiss on raw-latched VSync race!
  CHECK(m.irqLive());
}

static void testZ47WatchUnderrunToleranceAndUbwcBounds() {
  // 1. Steady-state watch() (wakeGraceFlips == 0) tolerates 1..2 transient non-cursor underruns
  //    (matching flipSurface() maxConsecutiveNonCursorUnderrun=3), resets on a clean watch window,
  //    and escalates to revert("an underrun while a surface was shown") on the 3rd consecutive hit.
  {
    Sm8635Model m;
    m.useVigSplash();
    Survey s;
    s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
    surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
    SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });

    flip::Flipper<Sm8635Model> f(m);
    std::vector<uint64_t> pageBuf(smmu::kSlotPages);
    f.pages = pageBuf.data();
    f.cfg.level = 4;
    f.cfg.ubwcEnabled = true;
    CHECK(f.ladder(s, sm, false));
    CHECK(f.wakeGraceFlips == 0u);

    int s0 = 1, m0 = 10;
    PianoDpuFlipRequest req{};
    req.size = sizeof(req);
    req.version = kPianoDpuFlipVersion;
    req.surface = &s0;
    req.memory = &m0;
    req.format = flip::kFourccBgra;
    req.planes = 2;
    req.flags = kPianoDpuFlipFlagUbwc4;
    req.width = kPanelWidth;
    req.height = kPanelHeight;
    req.rowBytes = 12800;
    req.metaRowBytes = 256;
    req.metaOffset = 0;
    req.offset = 0x22000;
    CHECK(f.request(req, true) == kPianoDpuFlipShown);
    CHECK(f.state == flip::State::ready && f.slots.shown == 0 && f.current.ubwc);

    // Hit 1 in watch() outside wakeGraceFlips: stays ready, clears status.
    m.topIntrStatus |= 1u << 26;
    f.watch();
    CHECK(f.state == flip::State::ready && f.smmuOn);
    CHECK((m.topIntrStatus & flip::kUnderrunBits) == 0u);
    CHECK(f.consecutiveNonCursorUnderruns == 1u && f.st.transientUnderruns == 1u);

    // Clean watch() tick resets consecutiveNonCursorUnderruns to 0.
    f.watch();
    CHECK(f.state == flip::State::ready && f.consecutiveNonCursorUnderruns == 0u);

    // 2 consecutive watch() underruns stay ready; 3rd consecutive watch() underrun reverts!
    m.topIntrStatus |= 1u << 26;
    f.watch();
    CHECK(f.state == flip::State::ready && f.consecutiveNonCursorUnderruns == 1u);
    m.stickyBits |= 1u << 28;
    f.watch();
    CHECK(f.state == flip::State::ready && f.consecutiveNonCursorUnderruns == 2u);
    m.topIntrStatus |= 1u << 26;
    f.watch();
    CHECK(f.state == flip::State::failed && !f.smmuOn && f.revertComplete);
    CHECK(f.failure && strcmp(f.failure, "an underrun while a surface was shown") == 0);
    CHECK(f.st.transientUnderruns == 3u);
  }

  // 2. checkSurface() UBWC4 macrotile minimum dimension guards (width >= 64, height >= 16).
  {
    PianoDpuFlipRequest r{};
    r.size = sizeof(r);
    r.version = kPianoDpuFlipVersion;
    r.format = flip::kFourccBgra;
    r.planes = 2;
    r.flags = kPianoDpuFlipFlagUbwc4;
    r.width = 48;
    r.height = 64;
    r.sourceWidth = 48;
    r.sourceHeight = 64;
    r.rowBytes = 256;
    r.metaRowBytes = 64;
    r.metaOffset = 0;
    r.offset = 4096;
    CHECK(flip::checkSurface(r, true).result == kPianoDpuFlipSize);

    r.width = 64;
    r.height = 8;
    r.sourceWidth = 64;
    r.sourceHeight = 8;
    CHECK(flip::checkSurface(r, true).result == kPianoDpuFlipSize);

    r.width = 64;
    r.height = 16;
    r.sourceWidth = 64;
    r.sourceHeight = 16;
    CHECK(flip::checkSurface(r, true).result == kPianoDpuFlipShown);
  }
}

static void testZ49CursorSleepWakeBlendEdgeAndWatch() {
  const uint64_t dma0 = kMdp + kPipes[2].base;
  const uint64_t dma1 = kMdp + kPipes[3].base;
  const uint64_t ctl0 = kMdp + kCtlBase;
  const uint32_t vigFlushMask = (1u << kPipes[0].flushBit) | (1u << kPipes[1].flushBit);

  auto makeUbwcCursorReq = [](void *surf, void *mem, bool cursor, void *cs, void *cm,
                              int srcX, int srcY, int srcW, int srcH, int dstX, int dstY, bool reuse) {
    PianoDpuFlipRequest req{};
    req.size = sizeof(req);
    req.version = kPianoDpuFlipVersion;
    req.surface = surf;
    req.memory = mem;
    req.format = flip::kFourccBgra;
    req.planes = 2;
    req.width = kPanelWidth;
    req.height = kPanelHeight;
    req.offset = 0x24000u;
    req.rowBytes = 12800u;
    req.metaOffset = 0u;
    req.metaRowBytes = 256u;
    req.flags = kPianoDpuFlipFlagUbwc4;
    if (cursor) {
      req.flags |= kPianoDpuFlipFlagCursorPresent;
      req.cursorSurface = cs;
      req.cursorMemory = cm;
      req.cursorOffset = 0;
      req.cursorRowBytes = 256;
      req.cursorWidth = 64;
      req.cursorHeight = 64;
      req.cursorSrcX = srcX;
      req.cursorSrcY = srcY;
      req.cursorSrcW = srcW;
      req.cursorSrcH = srcH;
      req.cursorDstX = dstX;
      req.cursorDstY = dstY;
    }
    if (reuse) req.flags |= kPianoDpuFlipFlagCursorOnlyReuse;
    return req;
  };

  // 1. Premul alpha default (0x600) vs opt-in straight alpha (0x602), plus edge clipping & seam 1px split.
  {
    Sm8635Model m;
    m.useVigSplash();
    m.framePeriodUs = 8333;
    for (uint64_t pb : {dma0, dma1}) {
      m.mmio[pb + kFetchConfig] = cursor::kDmaFetchConfig;
      m.mmio[pb + kQosCtrl] = cursor::kDmaQosCtrl;
      for (unsigned j = 0; j < 5; ++j) m.mmio[pb + cursor::kQosOffsets[j]] = cursor::kDmaQosLut[j];
    }
    Survey s;
    s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
    surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
    SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });

    flip::Flipper<Sm8635Model> f(m);
    CHECK(f.cfg.cursorEnabled);           // Z53b default piano-dpu-cursor=1 promoted after Z53 live A/B pass
    CHECK(f.cfg.cursorStraightAlpha);     // z83 default straight-alpha 0x602 (matches macOS 27.3 WindowServer cursor DRAM)
    CHECK(f.cfg.cursorWarmupUbwcFlips == 2u);
    std::vector<uint64_t> pageBuf(smmu::kSlotPages);
    f.pages = pageBuf.data();
    f.cfg.level = 4;
    f.cfg.cursorEnabled = true;
    f.cfg.ubwcEnabled = true;
    CHECK(f.ladder(s, sm, false));

    int base0 = 1, baseMem0 = 11, base1 = 2, baseMem1 = 12, cur0 = 100, curMem0 = 110;
    // Complete 2-flip UBWC4 warmup cleanly (cursor arms immediately after 2 flips!).
    for (int i = 0; i < 2; ++i) {
      auto r = makeUbwcCursorReq(i ? &base1 : &base0, i ? &baseMem1 : &baseMem0, false, nullptr, nullptr,
                                 0, 0, 0, 0, 0, 0, false);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
    }
    CHECK(f.cursorWarmup.ready());

    // Top-left clipped cursor (e.g. negative panel origin -> srcX=12, srcY=8, srcW=52, srcH=56, dst=(0,0)).
    {
      auto r = makeUbwcCursorReq(&base1, &baseMem1, true, &cur0, &curMem0, 12, 8, 52, 56, 0, 0, true);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
      CHECK((r.outFlags & kPianoDpuFlipOutCursorShown) != 0u);
      CHECK(m.mmio[dma0 + kSrcXy] == ((8u << 16) | 12u));
      CHECK(m.mmio[dma0 + kSrcSize] == ((56u << 16) | 52u));
      CHECK(m.mmio[dma0 + kOutXy] == 0u);
      CHECK(m.mmio[dma0 + kOutSize] == ((56u << 16) | 52u));
      CHECK(m.mmio[dma0 + cursor::kPixExtOffsets[0] + 8u] == ((56u << 16) | 52u));
      const uint64_t lm0St = kMdp + kLmBase + lmStage(f.path.cursorPlan.ctlStage - 2u);
      CHECK(m.mmio[lm0St + kLmBlendOp] == cursor::kBlendOpStraightAlpha);
      CHECK(m.mmio[lm0St + kLmConstAlpha] == cursor::kConstAlpha8BitFgFull);
    }

    // 1 px LM0/LM1 seam straddle (dstX=1599, srcW=64): single DMA0 pipe with pair-global outX=1599,
    // ZERO x=1600 split, DMA1 untouched, pure move flushes ONLY DMA0 (no LM/CTL flush bits).
    {
      auto r = makeUbwcCursorReq(&base1, &baseMem1, true, &cur0, &curMem0, 0, 0, 64, 64, 1599, 200, true);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
      CHECK((r.outFlags & kPianoDpuFlipOutCursorShown) != 0u);
      CHECK(m.mmio[dma0 + kSrcSize] == ((64u << 16) | 64u));
      CHECK(m.mmio[dma0 + kOutXy] == ((200u << 16) | 1599u));
      CHECK(m.mmio[dma0 + cursor::kPixExtOffsets[0] + 8u] == ((64u << 16) | 64u));
      CHECK(m.mmio[dma1 + kSrcSize] == 0u && m.mmio[dma1 + kSrc0Addr] == 0u);
      CHECK((m.mmio[ctl0 + kCtlFetchActive] & 0x3u) == 0x1u);
      CHECK(f.lastFlushMask == (1u << kPipes[2].flushBit));
    }

    // Bottom-right 1x1 sliver at (3199, 2135): single DMA0 pipe with pair-global outX=3199!
    {
      auto r = makeUbwcCursorReq(&base1, &baseMem1, true, &cur0, &curMem0, 63, 63, 1, 1,
                                 int(kPanelWidth - 1u), int(kPanelHeight - 1u), true);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
      CHECK((r.outFlags & kPianoDpuFlipOutCursorShown) != 0u);
      CHECK((m.mmio[ctl0 + kCtlFetchActive] & 0x3u) == 0x1u);
      CHECK(m.mmio[dma0 + kSrcSize] == ((1u << 16) | 1u));
      CHECK(m.mmio[dma0 + kOutXy] == ((2135u << 16) | 3199u));
      CHECK(f.lastFlushMask == (1u << kPipes[2].flushBit));
    }

    // Opt-out premul-alpha A/B override (0x600) updates BOTH LM0+LM1 blend op dynamically.
    f.cfg.cursorStraightAlpha = false;
    {
      auto r = makeUbwcCursorReq(&base1, &baseMem1, true, &cur0, &curMem0, 0, 0, 64, 64, 100, 100, true);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
      const uint64_t lm0St = kMdp + kLmBase + lmStage(f.path.cursorPlan.ctlStage - 2u);
      const uint64_t lm1St = kMdp + kLmBase + kLmStride + lmStage(f.path.cursorPlan.ctlStage - 2u);
      CHECK(m.mmio[lm0St + kLmBlendOp] == cursor::kBlendOpPremulAlpha);
      CHECK(m.mmio[lm1St + kLmBlendOp] == cursor::kBlendOpPremulAlpha);
    }

    // Defensive cursor::plan() bounds: > kMaxDim and uint16 overflow rejected.
    {
      cursor::RequestTarget bad{true, 0x20000000u, 256u, 0, 0, int32_t(cursor::kMaxDim) + 1, 64, 0, 0};
      CHECK(!cursor::plan(f.path.cursorPlan, bad).visible());
      cursor::RequestTarget ovf{true, 0x20000000u, 256u, 65530, 0, 16, 16, 0, 0};
      CHECK(!cursor::plan(f.path.cursorPlan, ovf).visible());
    }

    // 2. s2idle / panelSleep() cursor park + cold wake restore without invisible cursor or stale DMA fetch.
    f.cfg.cursorStraightAlpha = true;
    {
      // Stage cursor across seam on single DMA0 pipe.
      auto r = makeUbwcCursorReq(&base1, &baseMem1, true, &cur0, &curMem0, 0, 0, 64, 64, 1580, 120, true);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
      CHECK((m.mmio[ctl0 + kCtlFetchActive] & 0x3u) == 0x1u);
      CHECK(f.cursorSlots.shown == 0 && f.currentCursor.active);

      // parkCursorForSleep() unstages DMA0 cleanly from BOTH LM0+LM1 without touching VIG0/VIG1!
      m.vigWrites = 0;
      CHECK(f.parkCursorForSleep());
      CHECK(m.vigWrites == 0u);
      CHECK((f.lastFlushMask & vigFlushMask) == 0u);
      CHECK((m.mmio[ctl0 + kCtlFetchActive] & 0x3u) == 0u);
      CHECK(!f.currentCursor.active && !f.programmedCursor.active);
      CHECK(!f.programmedCursorTarget.active);
      CHECK(f.cursorSlots.shown == -1 && f.cursorSlots.pending == -1);
      CHECK(f.cursorState == cursor::State::idle);
      CHECK(m.mmio[ctl0 + kCtlLayerBase] == f.path.cursorPlan.savedLayer[0]);
      CHECK(m.mmio[ctl0 + kCtlLayerBase + 4u] == f.path.cursorPlan.savedLayer[1]);

      // Simulate cold wake: invalidateCleanEpochs(false) + notePanelWake() must NOT drop cursorWarmup!
      f.invalidateCleanEpochs();
      f.notePanelWake();
      CHECK(f.cursorWarmup.ready());

      // First post-wake frame immediately re-stages HW cursor (zero invisible cursor gap!).
      auto w = makeUbwcCursorReq(&base0, &baseMem0, true, &cur0, &curMem0, 0, 0, 64, 64, 240, 140, false);
      CHECK(f.request(w, true) == kPianoDpuFlipShown);
      CHECK((w.outFlags & kPianoDpuFlipOutCursorShown) != 0u);
      CHECK((m.mmio[ctl0 + kCtlFetchActive] & 0x3u) == 0x1u);
      const uint64_t lm0St = kMdp + kLmBase + lmStage(f.path.cursorPlan.ctlStage - 2u);
      CHECK(m.mmio[lm0St + kLmBlendOp] == cursor::kBlendOpStraightAlpha);
      CHECK(m.mmio[lm0St + kLmConstAlpha] == cursor::kConstAlpha8BitFgFull);
    }

    // 3. Forced cursor rewrite after invalidateCleanEpochs() when cursor remained active (e.g. refresh switch
    //    or CTL_SW_RESET light sleep fallback): must rewrite QoS/LM/CTL even on same-rect reshow!
    {
      const uint64_t lm0St = kMdp + kLmBase + lmStage(f.path.cursorPlan.ctlStage - 2u);
      m.mmio[lm0St + kLmBlendOp] = 0xdeadbeefu;
      m.mmio[dma0 + cursor::kQosOffsets[0]] = 0x1234u;
      m.mmio[ctl0 + kCtlFetchActive] &= ~0x1u;
      f.invalidateCleanEpochs();  // preserves cursorWarmup, arms cursorForceRewrite!
      CHECK(f.cursorForceRewrite && f.cursorWarmup.ready());

      // Same base + same cursor coords must NOT hit reshow fast-path and MUST rewrite LM/QoS/CTL!
      auto r = makeUbwcCursorReq(&base0, &baseMem0, true, &cur0, &curMem0, 0, 0, 64, 64, 240, 140, false);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
      CHECK(r.latched == 1 && (r.outFlags & kPianoDpuFlipOutCursorShown) != 0u);
      CHECK(!f.cursorForceRewrite);
      CHECK(m.mmio[lm0St + kLmBlendOp] == cursor::kBlendOpStraightAlpha);
      CHECK(m.mmio[dma0 + cursor::kQosOffsets[0]] == cursor::kDmaDangerLut);
      CHECK((m.mmio[ctl0 + kCtlFetchActive] & 0x1u) == 0x1u);
      CHECK((f.lastFlushMask & cursor::kCtlFlushSelfBit) != 0u);
    }

    // 4. Clean watch() tick resets cursor consecutive underrun counter (matching Z47 non-cursor watch tolerance),
    //    and transient cursor underruns preserve cursorWarmup instead of hiding the cursor!
    {
      m.topIntrStatus |= 1u << 26;
      f.watch();
      CHECK(f.state == flip::State::ready && f.cursorFaults.stats.consecutiveUnderruns == 1u);
      CHECK(f.cursorWarmup.ready());

      // Clean watch tick resets consecutive cursor underruns to 0!
      f.watch();
      CHECK(f.state == flip::State::ready && f.cursorFaults.stats.consecutiveUnderruns == 0u);

      // Two isolated transient cursor underruns separated by clean watch ticks must NOT revert B1b.
      for (int i = 0; i < 3; ++i) {
        m.topIntrStatus |= 1u << 26;
        f.watch();
        CHECK(f.state == flip::State::ready && f.cursorFaults.stats.consecutiveUnderruns == 1u);
        f.watch();  // clean tick
        CHECK(f.state == flip::State::ready && f.cursorFaults.stats.consecutiveUnderruns == 0u);
      }

      // Transient cursor underrun on a flip completes as latched shown (no -v flash) and preserves warmup.
      m.topIntrStatus |= 1u << 26;
      auto r = makeUbwcCursorReq(&base1, &baseMem1, true, &cur0, &curMem0, 0, 0, 64, 64, 300, 140, false);
      CHECK(f.request(r, true) == kPianoDpuFlipShown);
      CHECK(r.latched == 1 && (r.outFlags & kPianoDpuFlipOutCursorShown) != 0u &&
            (r.outFlags & kPianoDpuFlipOutTransientUnderrun) != 0u);
      CHECK(f.cursorWarmup.ready() && f.cursorFaults.stats.consecutiveUnderruns == 1u);
    }
  }
}

static void testZ53SinglePipeSourceSplitCursorAndParallelClean() {
  // 1. Live SM8635 Source-Split snapshot: CTL0_LAYER0 == CTL0_LAYER1 == 0x0100002d (VIG0+VIG1 at stage 5,
  //    LM1_OP_MODE bit 31 = 1), single DMA0 pipe staged at stage 6 (0x0118002d) on BOTH CTL0_LAYER0 & CTL0_LAYER1.
  //    Test x=790, x=1590 (seam crossing with ZERO split!), x=3072 (right edge), dirtyPixels pure move, and 2x s2idle!
  const uint64_t dma0 = kMdp + kPipes[2].base;
  const uint64_t dma1 = kMdp + kPipes[3].base;
  const uint64_t ctl0 = kMdp + kCtlBase;
  const uint32_t dma0Flush = 1u << kPipes[2].flushBit;
  const uint32_t lmBothFlush = (1u << kLmFlushBit[0]) | (1u << kLmFlushBit[1]);

  Sm8635Model m;
  m.useVigSplash();
  // Exact live SM8635 CTL0_LAYER0 == CTL0_LAYER1 == 0x0100002d (VIG0 stage 5, VIG1 stage 5, BORDER_OUT).
  m.mmio[ctl0 + kCtlLayerBase + 0] = 0x0100002du;
  m.mmio[ctl0 + kCtlLayerBase + 4] = 0x0100002du;
  m.mmio[kMdp + kLmBase + kLmOpMode] = 0u;
  m.mmio[kMdp + kLmBase + kLmStride + kLmOpMode] = 1u << 31;  // LM1 right mixer of Source-Split pair
  // Seed non-zero junk on unused DMA0 registers to verify startPipe() zeroes them and revert() restores them.
  m.mmio[dma0 + kSrc1Addr] = 0x11111111u;
  m.mmio[dma0 + kSrc2Addr] = 0x22222222u;
  m.mmio[dma0 + kSrc3Addr] = 0x33333333u;
  m.mmio[dma0 + kYStride1] = 0x44444444u;
  m.mmio[dma0 + kConstColor] = 0x55555555u;
  m.mmio[dma0 + kMultirect] = 0x66666666u;
  m.mmio[dma0 + kUbwcStatic] = 0x77777777u;
  for (unsigned j = 0; j < 5; ++j) m.mmio[dma0 + cursor::kQosOffsets[j]] = cursor::kDmaQosLut[j];
  m.mmio[dma1 + kOpMode] = 0x99999999u;  // sentinel: DMA1 must NEVER be touched!

  Survey s;
  s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
  surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
  SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });

  flip::Flipper<Sm8635Model> f(m);
  std::vector<uint64_t> pageBuf(smmu::kSlotPages);
  f.pages = pageBuf.data();
  f.cfg.level = 4;
  f.cfg.cursorEnabled = true;
  f.cfg.ubwcEnabled = true;
  CHECK(!f.cfg.cursorCopyQos);  // default cursorCopyQos = 0 (C8)
  CHECK(f.ladder(s, sm, false));
  CHECK(f.path.cursorPlan.capable);
  CHECK(f.path.cursorPlan.pipe == 2u);      // DMA0
  CHECK(f.path.cursorPlan.ctlStage == 6u);  // stage 6 on BOTH LM0 and LM1!
  CHECK(f.path.cursorPlan.mixer[0].lm == 0u && f.path.cursorPlan.mixer[1].lm == 1u);

  int base0 = 1, baseMem0 = 11, base1 = 2, baseMem1 = 12, cur0 = 100, curMem0 = 110;
  auto makeReq = [&](void *bs, void *bm, bool cur, int dstX, int dstY, bool reuse) {
    PianoDpuFlipRequest req{};
    req.size = sizeof(req);
    req.version = kPianoDpuFlipVersion;
    req.surface = bs; req.memory = bm;
    req.format = flip::kFourccBgra; req.planes = 2;
    req.width = kPanelWidth; req.height = kPanelHeight;
    req.offset = 0x24000u; req.rowBytes = 12800u;
    req.metaOffset = 0u; req.metaRowBytes = 256u;
    req.flags = kPianoDpuFlipFlagUbwc4 | (reuse ? kPianoDpuFlipFlagCursorOnlyReuse : 0u);
    if (cur) {
      req.flags |= kPianoDpuFlipFlagCursorPresent;
      req.cursorSurface = &cur0; req.cursorMemory = &curMem0;
      req.cursorOffset = 0; req.cursorRowBytes = 256;
      req.cursorWidth = 64; req.cursorHeight = 64;
      req.cursorSrcX = 0; req.cursorSrcY = 0;
      req.cursorSrcW = 64; req.cursorSrcH = 64;
      req.cursorDstX = dstX; req.cursorDstY = dstY;
    }
    return req;
  };

  // Warmup 2 UBWC4 primary flips.
  for (int i = 0; i < 2; ++i) {
    auto r = makeReq(i ? &base1 : &base0, i ? &baseMem1 : &baseMem0, false, 0, 0, false);
    CHECK(f.request(r, true) == kPianoDpuFlipShown);
  }
  CHECK(f.cursorWarmup.ready());

  // Position 1: x=790 (initial activation -> startPipe() zero-init + stage 6 on BOTH CTL0_LAYER0 & CTL0_LAYER1).
  {
    auto r = makeReq(&base1, &baseMem1, true, 790, 400, true);
    CHECK(f.request(r, true) == kPianoDpuFlipShown && r.latched == 1);
    CHECK((r.outFlags & kPianoDpuFlipOutCursorShown) != 0u);
    CHECK(m.mmio[ctl0 + kCtlLayerBase + 0] == 0x0118002du);
    CHECK(m.mmio[ctl0 + kCtlLayerBase + 4] == 0x0118002du);
    CHECK((m.mmio[ctl0 + kCtlFetchActive] & 0x3u) == 0x1u);
    CHECK(m.mmio[dma0 + kSrc1Addr] == 0u && m.mmio[dma0 + kSrc2Addr] == 0u && m.mmio[dma0 + kSrc3Addr] == 0u);
    CHECK(m.mmio[dma0 + kYStride1] == 0u && m.mmio[dma0 + kConstColor] == 0u && m.mmio[dma0 + kMultirect] == 0u);
    CHECK(m.mmio[dma0 + kUbwcStatic] == 0u);
    CHECK(m.mmio[dma0 + kOutXy] == ((400u << 16) | 790u));
    CHECK(m.mmio[dma0 + kOutSize] == ((64u << 16) | 64u));
    CHECK(m.mmio[kMdp + kLmBase + lmStage(4) + kLmBlendOp] == cursor::kBlendOpStraightAlpha);
    CHECK(m.mmio[kMdp + kLmBase + kLmStride + lmStage(4) + kLmBlendOp] == cursor::kBlendOpStraightAlpha);
    CHECK(f.lastFlushMask == (dma0Flush | lmBothFlush | cursor::kCtlFlushSelfBit));
    CHECK(m.mmio[dma1 + kOpMode] == 0x99999999u);  // DMA1 untouched
  }

  // Position 2: x=1590 (straddling x=1600 seam! Pure move: ZERO split, global outX=1590, pipe-only flush!).
  {
    auto r = makeReq(&base1, &baseMem1, true, 1590, 400, true);
    CHECK(f.request(r, true) == kPianoDpuFlipShown && r.latched == 1);
    CHECK(m.mmio[dma0 + kOutXy] == ((400u << 16) | 1590u));
    CHECK(m.mmio[dma0 + kSrcSize] == ((64u << 16) | 64u));
    CHECK(m.mmio[dma0 + kSrcXy] == 0u);
    CHECK(f.lastFlushMask == dma0Flush);  // skips LM0/LM1 and CTL_SELF flush!
    CHECK(m.mmio[dma1 + kOpMode] == 0x99999999u);
  }

  // Position 3: x=3072 (right LM edge, pure move: global outX=3072, pipe-only flush!).
  {
    auto r = makeReq(&base1, &baseMem1, true, 3072, 900, true);
    CHECK(f.request(r, true) == kPianoDpuFlipShown && r.latched == 1);
    CHECK(m.mmio[dma0 + kOutXy] == ((900u << 16) | 3072u));
    CHECK(f.lastFlushMask == dma0Flush);
    CHECK(m.mmio[dma1 + kOpMode] == 0x99999999u);
  }

  // Position 4: in-place glyph redraw at identical (3072, 900) with cursorOnlyReuse -> dirtyPixels forces pipe-only flush!
  {
    const uint64_t flipsBefore = f.st.flips;
    auto r = makeReq(&base1, &baseMem1, true, 3072, 900, true);
    CHECK(f.request(r, true) == kPianoDpuFlipShown && r.latched == 1);
    CHECK(f.st.flips == flipsBefore + 1u);  // did NOT hit reshow no-op!
    CHECK(f.lastFlushMask == dma0Flush);
  }

  // 2x s2idle sleep/wake cycles across x=1590 and x=3072!
  const int wakeXs[2] = {1590, 3072};
  for (int cyc = 0; cyc < 2; ++cyc) {
    CHECK(f.parkCursorForSleep());
    CHECK((m.mmio[ctl0 + kCtlFetchActive] & 0x3u) == 0u);
    CHECK(m.mmio[ctl0 + kCtlLayerBase + 0] == 0x0100002du);
    CHECK(m.mmio[ctl0 + kCtlLayerBase + 4] == 0x0100002du);
    f.invalidateCleanEpochs();
    f.notePanelWake();
    CHECK(f.cursorWarmup.ready());
    auto w = makeReq(&base0, &baseMem0, true, wakeXs[cyc], 500, false);
    CHECK(f.request(w, true) == kPianoDpuFlipShown && w.latched == 1);
    CHECK((w.outFlags & kPianoDpuFlipOutCursorShown) != 0u);
    CHECK(m.mmio[ctl0 + kCtlLayerBase + 0] == 0x0118002du);
    CHECK(m.mmio[ctl0 + kCtlLayerBase + 4] == 0x0118002du);
    CHECK(m.mmio[dma0 + kOutXy] == ((500u << 16) | uint32_t(wakeXs[cyc])));
    CHECK(m.mmio[dma1 + kOpMode] == 0x99999999u);
  }

  // Full revert restores DMA0 (including zero-init regs) and both CTL0_LAYER0/1 with 0 mismatches.
  f.revert("z53 single-pipe restore check");
  CHECK(f.revertComplete && f.st.revertReadbackMismatches == 0u);
  CHECK(m.mmio[ctl0 + kCtlLayerBase + 0] == 0x0100002du);
  CHECK(m.mmio[ctl0 + kCtlLayerBase + 4] == 0x0100002du);
  CHECK(m.mmio[dma0 + kSrc1Addr] == 0x11111111u && m.mmio[dma0 + kConstColor] == 0x55555555u);
  CHECK(m.mmio[dma1 + kOpMode] == 0x99999999u);

  // 2. Parallel cold-slot physical clean band partitioning (cleanBand with 4 KiB alignment on 27.3 MiB).
  const uint64_t frameBytes = uint64_t(kPanelHeight) * kSplashStride;  // 27,340,800 B
  for (unsigned threads : {1u, 2u, 4u, 8u}) {
    uint64_t cursor = 0;
    for (unsigned i = 0; i < threads; ++i) {
      const Band b = cleanBand(frameBytes, i, threads, 4096);
      CHECK(b.begin == cursor);
      CHECK(b.end >= b.begin && b.end <= frameBytes);
      if (i + 1u < threads) CHECK((b.end & 4095u) == 0u);
      cursor = b.end;
    }
    CHECK(cursor == frameBytes);
  }
}

static void testZ54StillVfpExitsOnlyOnVsyncIrq() {
  // erhai efaf434b: 30 Hz VFP stretch (INTF_AVR_CONTROL) never cuts a long front porch short mid-frame;
  // it marks leaving=true and exits only on the next VSync IRQ (frameStarted()), with hold() waiting for it.
  Sm8635Model m;
  m.framePeriodUs = 8333;
  m.nextFrameUs = 8333;
  m.attachIrq();
  Survey sv;
  sv.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &sv.loads, true);
  surveyDpu(sv, [&](uint64_t pa) { return m.rd(pa); });
  SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });
  flip::Flipper<Sm8635Model> f(m);
  std::vector<uint64_t> pages(smmu::kSlotPages);
  f.pages = pages.data();
  f.cfg.level = 4;
  f.cfg.holdMs = 0;
  f.cfg.minuteMs = 0;
  f.cfg.reflushes = 1;
  CHECK(f.ladder(sv, sm, false));
  CHECK(f.state == flip::State::ready);

  const uint64_t avr1 = kMdp + kIntfBase + kIntfStride * 1 + kIntfAvrControl;
  const uint64_t avr2 = kMdp + kIntfBase + kIntfStride * 2 + kIntfAvrControl;

  // Default stretches=false (SM8635 AVR disabled by default): still() is a no-op and writes nothing.
  CHECK(!f.stretches && !f.stretched && !f.leaving);
  f.still(true);
  CHECK(!f.stretched && m.mmio[avr1] == 0u && m.mmio[avr2] == 0u);

  // Enable stretches and wire VSync IRQ to frameStarted().
  f.stretches = true;
  f.vblankKeepFrames = 3;
  m.onVsyncIrq = [&] {
    if (f.frameStarted()) {
      f.intrEn &= ~flip::kVsyncIntf1;
      return true;
    }
    return false;
  };

  // Start VSync activity, let 3 VSync IRQs expire -> frameStarted() turns off VSync and enters still(true).
  f.vblank.activity(3);
  f.intrEn |= flip::kVsyncIntf1;
  m.wr(kMdp + kTopIntrEn, f.intrEn);
  m.advanceTo(m.nowUsVal + 4 * 8333);
  CHECK(!f.vblank.enabled && f.stretched && !f.leaving);
  CHECK(m.mmio[avr1] == 1u && m.mmio[avr2] == 1u);

  // still(false) must NOT clear INTF_AVR_CONTROL mid-frame; it sets leaving=true only.
  f.still(false);
  CHECK(f.stretched && f.leaving && m.mmio[avr1] == 1u && m.mmio[avr2] == 1u);

  // Returning to still(true) before the next VSync cancels leaving and keeps stretched=true.
  f.still(true);
  CHECK(f.stretched && !f.leaving && m.mmio[avr1] == 1u && m.mmio[avr2] == 1u);

  // hold() enables VSync, marks leaving=true, and waits until VSync IRQ runs frameStarted() to clear stretch.
  f.hold();
  CHECK(!f.stretched && !f.leaving && f.vblank.enabled);
  CHECK(m.mmio[avr1] == 0u && m.mmio[avr2] == 0u);

  // steady=true suppresses still(true) when idle delay expires.
  f.steady = true;
  f.vsyncOff();
  m.advanceTo(m.nowUsVal + 5 * 8333);
  CHECK(!f.vblank.enabled && !f.stretched && m.mmio[avr1] == 0u && m.mmio[avr2] == 0u);
  f.steady = false;

  // Enter stretched again, then perform a real flip: flushTo() sets leaving=true and exits on VSync latch.
  f.still(true);
  CHECK(f.stretched && m.mmio[avr1] == 1u && m.mmio[avr2] == 1u);
  int surf = 0, mem = 0;
  PianoDpuFlipRequest req{};
  req.size = sizeof(req);
  req.version = kPianoDpuFlipVersion;
  req.surface = &surf;
  req.memory = &mem;
  req.format = 0x42475241u;
  req.width = kPanelWidth;
  req.height = kPanelHeight;
  req.rowBytes = kSplashStride;
  CHECK(f.request(req, true) == kPianoDpuFlipShown && req.latched == 1);
  CHECK(!f.stretched && !f.leaving && m.mmio[avr1] == 0u && m.mmio[avr2] == 0u);

  // Dead IRQ fallback: if stretched while IRQ dies during a flip, waitLatch clears stretches & stretched
  // within the default 84 ms latch timeout (2 stretched slices @ 36.334 ms < 84 ms).
  f.still(true);
  CHECK(f.stretched && m.mmio[avr1] == 1u && m.mmio[avr2] == 1u);
  m.deadIrq = true;
  m.irqDead = false;
  m.missRun = 2;  // next irqMiss() trips irqDead
  m.stuckFlush = true;
  (void)f.flushTo(flip::Target{});
  CHECK(!f.stretches && !f.stretched && m.mmio[avr1] == 0u && m.mmio[avr2] == 0u);

  // Task 1 (erhai 317c6d55 / P0-2): stretched 30 Hz frame (33.334 ms) must complete in 1 slice
  // with 0 false VSync misses even when INTF_VSYNC_PERIOD_F0 still reads 120 Hz or 0.
  for (uint32_t periodClks : {0u, 572u * 2310u}) {
    m.deadIrq = false;
    m.irqDead = false;
    m.missRun = 0;
    m.stuckFlush = false;
    m.mmio[kMdp + kIntfBase + kIntfStride + kIntfVsyncPeriod] = periodClks;
    f.stretches = true;
    f.still(true);
    CHECK(f.stretched);
    m.framePeriodUs = 33334u;
    m.nextFrameUs = m.nowUsVal + 33334u;
    const uint32_t missesBefore = m.totalMisses;
    const flip::Latch l = f.flushTo(flip::Target{});
    CHECK(l.ok && l.slices == 1u && l.irqs == 1u);
    CHECK(m.totalMisses == missesBefore && m.irqLive());
    CHECK(!f.stretched && !f.leaving && f.stretches);
  }
}

static void testPccFadeLogTransitionRule() {
  // Mirrors DpuSlices.cpp::pccApply() on/off transition logging (erhai 119e52ff):
  // hundreds of intermediate fade steps with activeState == 1 and unchanged enMask
  // must emit zero log lines, logging only on off->on and on->off transitions or failure.
  const pcc::Matrix base = pcc::identity();
  int loggedActive = -1;
  unsigned loggedEnMask = 0u;
  unsigned logCount = 0u;

  auto step = [&](const pcc::Matrix &m, bool ok, unsigned enMask, const char *why) {
    const int active = pcc::same(m, base) ? 0 : 1;
    const bool replay = why && (!strncmp(why, "re-applied", 10) ||
                                !strcmp(why, "mode switch") ||
                                !strcmp(why, "test diagonal"));
    if (!ok || replay || active != loggedActive || enMask != loggedEnMask) {
      ++logCount;
    }
    if (ok) {
      loggedActive = active;
      loggedEnMask = enMask;
    }
  };

  // Initial base identity -> logged once (off)
  step(base, true, 0x3u, "identity");
  CHECK(logCount == 1u && loggedActive == 0 && loggedEnMask == 0x3u);

  // 300-step 5 s warm fade (active == 1, enMask == 0x3) -> only step 0 logs (off -> on)!
  for (int i = 1; i <= 300; ++i) {
    const int32_t g = pcc::fromMilli(1000 - i / 3);
    const int32_t b = pcc::fromMilli(1000 - (2 * i) / 3);
    step(pcc::diagonal(pcc::kOne, g, b), true, 0x3u, "night shift");
  }
  CHECK(logCount == 2u && loggedActive == 1);

  // Return to base (on -> off) -> logs once
  step(base, true, 0x3u, "night shift");
  CHECK(logCount == 3u && loggedActive == 0);

  // Explicit wake replay -> always logs
  step(base, true, 0x3u, "re-applied at wake");
  CHECK(logCount == 4u);

  // Failure always logs without corrupting last logged active state
  step(pcc::diagonal(pcc::kOne, pcc::fromMilli(900), pcc::fromMilli(800)), false, 0x3u, "night shift");
  CHECK(logCount == 5u && loggedActive == 0);
}

static void testNightShift592DirectApplyAndUbwcCursorFallback() {
  // 1. DpuNightShift #592: persisted warm matrix as FIRST matrix at boot must NOT be absorbed as neutral baseline.
  {
    const uint64_t one = 1ull << 32;
    const uint64_t warm[9] = {one, 0, 0, 0, (one * 9) / 10, 0, 0, 0, (one * 7) / 10};
    const uint64_t unity[9] = {one, 0, 0, 0, one, 0, 0, 0, one};
    const uint64_t blank[9] = {};
    pcc::NightShift ns;
    CHECK(ns.neutral());
    // First matrix is warm (persisted Night Shift / True Tone ON at boot or mid-ramp LoginWindow):
    // must be applied directly, NOT rebased to identity!
    CHECK(ns.setMatrix(warm) == pcc::NightShift::Input::accepted);
    CHECK(!ns.neutral());
    const pcc::Matrix corr = ns.corrected();
    CHECK(corr.m[0][0] == pcc::kOne && corr.m[1][1] < pcc::kOne && corr.m[2][2] < corr.m[1][1]);
    // Blank matrix during display blanking is ignored without clearing warm state.
    CHECK(ns.setMatrix(blank) == pcc::NightShift::Input::blank && !ns.neutral());
    // Turning Night Shift + True Tone OFF sends exact identity -> restores neutral & base PCC!
    CHECK(ns.setMatrix(unity) == pcc::NightShift::Input::accepted && ns.neutral());
    pcc::PanelPcc base{};
    base.dspps = 0x3u;
    base.dspp[0].enabled = false;
    base.dspp[1].enabled = false;
    const pcc::PanelPcc restored = pcc::nightShiftPrograms(base, ns);
    CHECK(pcc::same(restored, base));
  }

  // 2. UBWC cursor-prepare failure (oversized cursor) hides cursor and still flips UBWC base.
  {
    Sm8635Model m;
    Survey s;
    s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
    surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
    SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });

    flip::Flipper<Sm8635Model> f(m);
    std::vector<uint64_t> pageBuf(smmu::kSlotPages);
    f.pages = pageBuf.data();
    f.cfg.level = 4;
    f.cfg.cursorEnabled = true;
    f.cfg.ubwcEnabled = true;
    f.cfg.cursorWarmupUbwcFlips = 0u;
    CHECK(f.ladder(s, sm, false));

    int base0 = 1, baseMem0 = 11, cur0 = 100, curMem0 = 110;
    PianoDpuFlipRequest req{};
    req.size = sizeof(req);
    req.version = kPianoDpuFlipVersion;
    req.surface = &base0; req.memory = &baseMem0;
    req.format = flip::kFourccBgra; req.planes = 2;
    req.width = kPanelWidth; req.height = kPanelHeight;
    req.offset = 0x24000u; req.rowBytes = 12800u;
    req.metaOffset = 0u; req.metaRowBytes = 256u;
    req.flags = kPianoDpuFlipFlagUbwc4 | kPianoDpuFlipFlagCursorPresent;
    req.cursorSurface = &cur0; req.cursorMemory = &curMem0;
    req.cursorWidth = cursor::kMaxDim + 1u; req.cursorHeight = 64u;
    req.cursorRowBytes = (cursor::kMaxDim + 1u) * 4u;
    req.cursorSrcW = int32_t(cursor::kMaxDim + 1u); req.cursorSrcH = 64;
    req.cursorDstX = 100; req.cursorDstY = 100;
    // Bad cursor geometry on UBWC base: hides cursor and still flips UBWC base instead of stalling scanout!
    CHECK(f.request(req, true) == kPianoDpuFlipShown);
    CHECK((req.outFlags & kPianoDpuFlipOutCursorShown) == 0u);
    CHECK(f.st.refused[kPianoDpuFlipSize] == 1u);
    CHECK(f.current.surface && f.current.ubwc && !f.currentCursor.active);

    // Same bad cursor geometry on linear base refuses so NativeGopDisplay can CPU-compose.
    PianoDpuFlipRequest lin{};
    lin.size = sizeof(lin); lin.version = kPianoDpuFlipVersion;
    lin.surface = &base0; lin.memory = &baseMem0;
    lin.format = flip::kFourccBgra; lin.planes = 1;
    lin.width = kPanelWidth; lin.height = kPanelHeight;
    lin.rowBytes = kPanelWidth * 4u;
    lin.flags = kPianoDpuFlipFlagCursorPresent;
    lin.cursorSurface = &cur0; lin.cursorMemory = &curMem0;
    lin.cursorWidth = cursor::kMaxDim + 1u; lin.cursorHeight = 64u;
    lin.cursorRowBytes = (cursor::kMaxDim + 1u) * 4u;
    lin.cursorSrcW = int32_t(cursor::kMaxDim + 1u); lin.cursorSrcH = 64;
    lin.cursorDstX = 100; lin.cursorDstY = 100;
    CHECK(f.request(lin, true) == kPianoDpuFlipSize);
  }
}

static void testZ84bThreeLayerOverlayMpoAndFailClosed() {
  // Live SM8635 Source-Split VIG0+VIG1 splash (CTL0_LAYER0 == CTL0_LAYER1 == 0x0100002d @ stage 5)
  // + DMA0 single-pipe HW cursor (@ stage 6 in 2-layer, @ stage 7 in 3-layer)
  // + DMA1 (+ DMA2) overlay MPO (@ stage 6 in 3-layer) with DMA3 & DMA4 strictly reserved for PianoDp.
  Sm8635Model m;
  m.useVigSplash();
  const uint64_t ctl0 = kMdp + kCtlBase;
  const uint64_t dma0 = kMdp + kPipes[2].base;
  const uint64_t dma1 = kMdp + kPipes[3].base;
  const uint64_t dma2 = kMdp + kPipes[4].base;
  const uint64_t dma3 = kMdp + kPipes[5].base;
  const uint64_t dma4 = kMdp + kPipes[6].base;
  m.mmio[ctl0 + kCtlLayerBase + 0] = 0x0100002du;
  m.mmio[ctl0 + kCtlLayerBase + 4] = 0x0100002du;
  m.mmio[ctl0 + kCtlFetchActive] = (1u << 16) | (1u << 17);
  // Seed saved LM0/LM1 blend stages 4 (ctl stage 6) & 5 (ctl stage 7) with live boot opaque values.
  for (unsigned lm = 0; lm < 2u; ++lm) {
    const uint64_t lmBase = kMdp + kLmBase + kLmStride * lm;
    for (unsigned st = 4u; st <= 5u; ++st) {
      m.mmio[lmBase + lmStage(st) + kLmBlendOp] = cursor::kBlendOpOpaque;
      m.mmio[lmBase + lmStage(st) + kLmConstAlpha] = cursor::kConstAlpha8BitFgFull;
    }
  }
  // Sentinel registers on DMA3/DMA4 (reserved for external DP) must never be modified.
  m.mmio[dma3 + kSrc0Addr] = 0xdead0003u;
  m.mmio[dma4 + kSrc0Addr] = 0xdead0004u;

  // Phase A (#431 P1-7): Default-OFF (piano-dpu-multilayer=0) allocates ONLY 146 SMMU table pages (584 KiB),
  // never claims DMA1/DMA2 via overlayCapable(), rejects overlays fail-closed even if toggled on post-boot,
  // and never touches DMA1/DMA2 registers during flips or revert().
  {
    Sm8635Model mOff;
    mOff.useVigSplash();
    mOff.mmio[dma1 + kSrc0Addr] = 0xfeed0001u;
    mOff.mmio[dma2 + kSrc0Addr] = 0xfeed0002u;
    mOff.mmio[dma3 + kSrc0Addr] = 0xdead0003u;
    mOff.mmio[dma4 + kSrc0Addr] = 0xdead0004u;
    mOff.dma1Writes = 0;
    mOff.dma2Writes = 0;

    Survey sOff{};
    sOff.clocks = surveyClocks([&](uint64_t pa) { return mOff.rd(pa); }, &sOff.loads, true);
    surveyDpu(sOff, [&](uint64_t pa) { return mOff.rd(pa); });
    SmmuSurvey smOff = surveySmmu(2, [&](uint32_t off) { return mOff.smmuRd(off); });

    flip::Flipper<Sm8635Model> fOff(mOff);
    std::vector<uint64_t> pageBufOff(smmu::kSlotPages);
    fOff.pages = pageBufOff.data();
    fOff.cfg.level = 4;
    fOff.cfg.ubwcEnabled = true;
    fOff.cfg.cursorEnabled = true;
    fOff.cfg.cursorWarmupUbwcFlips = 0u;
    fOff.cfg.compose.multiLayerEnabled = false;  // default OFF
    CHECK(fOff.ladder(sOff, smOff, false));
    CHECK(fOff.state == flip::State::ready);
    CHECK(mOff.allocTableBytes == smmu::kBaseTableBytes);  // exact 146 pages (584 KiB), zero bloat!
    CHECK(!fOff.tables.overlayEnabled && fOff.tables.tablePages == 146u);
    CHECK(fOff.path.cursorPlan.capable && !fOff.path.overlayPlan.capable && fOff.path.overlayPlan.pipeCount == 0u);

    int b0 = 10, bm0 = 10, o0 = 11, om0 = 11, c0 = 12, cm0 = 12;
    PianoDpuFlipRequest ovReq{};
    ovReq.size = sizeof(ovReq);
    ovReq.version = kPianoDpuFlipVersion;
    ovReq.surface = &b0; ovReq.memory = &bm0;
    ovReq.format = flip::kFourccBgra; ovReq.planes = 2;
    ovReq.width = kPanelWidth; ovReq.height = kPanelHeight;
    ovReq.rowBytes = kPanelWidth * 4u; ovReq.metaRowBytes = 256u;
    ovReq.metaOffset = 0u; ovReq.offset = 0x100000u;
    ovReq.flags = kPianoDpuFlipFlagUbwc4 | kPianoDpuFlipFlagOverlayPresent;
    ovReq.overlaySurface = &o0; ovReq.overlayMemory = &om0;
    ovReq.overlayWidth = 1280u; ovReq.overlayHeight = 720u; ovReq.overlayRowBytes = 1280u * 4u;
    ovReq.overlayFormat = flip::kFourccBgra; ovReq.overlayPlanes = 1u;
    ovReq.overlaySrcW = 1280; ovReq.overlaySrcH = 720; ovReq.overlayDstX = 200; ovReq.overlayDstY = 100;
    ovReq.overlayDstW = 1280; ovReq.overlayDstH = 720;
    CHECK(fOff.request(ovReq, true) == kPianoDpuFlipOverlayOff);
    CHECK(!pianoDpuFlipIsFatalForUbwc(ovReq.result, true));
    // Even if runtime toggle flips to true post-boot, unallocated overlay plan/SMMU stays fail-closed!
    fOff.cfg.compose.multiLayerEnabled = true;
    CHECK(fOff.request(ovReq, true) == kPianoDpuFlipOverlayOff);
    fOff.cfg.compose.multiLayerEnabled = false;

    // 2-layer UBWC4 + cursor flip and full revert must NEVER write DMA1 or DMA2!
    PianoDpuFlipRequest curReq = ovReq;
    curReq.flags = kPianoDpuFlipFlagUbwc4 | kPianoDpuFlipFlagCursorPresent;
    curReq.cursorSurface = &c0; curReq.cursorMemory = &cm0;
    curReq.cursorWidth = 64u; curReq.cursorHeight = 64u; curReq.cursorRowBytes = 256u;
    curReq.cursorSrcW = 64; curReq.cursorSrcH = 64; curReq.cursorDstX = 500; curReq.cursorDstY = 400;
    CHECK(fOff.request(curReq, true) == kPianoDpuFlipShown);
    fOff.revert("z84b P1-7 default-off revert");
    CHECK(fOff.revertComplete && fOff.st.revertReadbackMismatches == 0u);
    CHECK(mOff.dma1Writes == 0u && mOff.dma2Writes == 0u);
    CHECK(mOff.mmio[dma1 + kSrc0Addr] == 0xfeed0001u && mOff.mmio[dma2 + kSrc0Addr] == 0xfeed0002u);
  }

  // Phase B: Opt-in 3-layer mode (piano-dpu-multilayer=1 at boot) allocates 210 SMMU table pages (840 KiB)
  // and exercises full 2<->3 layer transitions, P0-1 invalidateCleanEpochs recovery, P0-2 LM_BLEND4 preservation,
  // runtime rollback (machdep.piano_dpu_multilayer=0), sleep park, and bit-exact revert.
  Survey s{};
  s.clocks = surveyClocks([&](uint64_t pa) { return m.rd(pa); }, &s.loads, true);
  surveyDpu(s, [&](uint64_t pa) { return m.rd(pa); });
  SmmuSurvey sm = surveySmmu(2, [&](uint32_t off) { return m.smmuRd(off); });

  flip::Flipper<Sm8635Model> f(m);
  std::vector<uint64_t> pageBuf(smmu::kSlotPages);
  f.pages = pageBuf.data();
  f.cfg.level = 4;
  f.cfg.ubwcEnabled = true;
  f.cfg.cursorEnabled = true;
  f.cfg.cursorWarmupUbwcFlips = 0u;
  f.cfg.compose.multiLayerEnabled = true;  // piano-dpu-multilayer=1 at boot
  f.cfg.compose.reserveExternalDpPipes = true;
  f.cfg.compose.strictVigForUbwc = true;
  CHECK(f.ladder(s, sm, false));
  CHECK(f.state == flip::State::ready);
  CHECK(m.allocTableBytes == smmu::kMultiLayerTableBytes);  // 210 pages (840 KiB)
  CHECK(f.tables.overlayEnabled && f.tables.tablePages == 210u);

  // Verify pipe inventory: VIG0+VIG1 base, DMA0 cursor, DMA1+DMA2 overlay, DMA3+DMA4 untouched.
  CHECK(f.path.cursorPlan.capable && f.path.cursorPlan.pipe == 2u && f.path.cursorPlan.ctlStage == 6u);
  CHECK(f.path.overlayPlan.capable && f.path.overlayPlan.sourceSplit);
  CHECK(f.path.overlayPlan.pipeCount == 2u);
  CHECK(f.path.overlayPlan.pipe[0] == 3u && f.path.overlayPlan.pipe[1] == 4u);  // DMA1 + DMA2
  CHECK(f.path.overlayPlan.overlayCtlStage == 6u && f.path.overlayPlan.cursorTopCtlStage == 7u);

  int base0 = 1, baseMem0 = 1, ov0 = 2, ovMem0 = 2, ov1 = 3, ovMem1 = 3, cur0 = 4, curMem0 = 4;

  auto makeUbwcBase = [&](PianoDpuFlipRequest &req) {
    req = {};
    req.size = sizeof(req);
    req.version = kPianoDpuFlipVersion;
    req.surface = &base0;
    req.memory = &baseMem0;
    req.format = flip::kFourccBgra;
    req.planes = 2;
    req.width = kPanelWidth;
    req.height = kPanelHeight;
    req.rowBytes = kPanelWidth * 4u;
    req.metaRowBytes = 256u;
    req.metaOffset = 0u;
    req.offset = 0x100000u;
    req.flags = kPianoDpuFlipFlagUbwc4;
  };
  auto attachOverlay = [&](PianoDpuFlipRequest &req, void *surf, void *mem, int32_t dx, int32_t dy, int32_t w, int32_t h,
                           uint32_t extraFlags = 0u) {
    req.flags |= kPianoDpuFlipFlagOverlayPresent | extraFlags;
    req.overlaySurface = surf;
    req.overlayMemory = mem;
    req.overlayOffset = 0u;
    req.overlayWidth = uint32_t(w);
    req.overlayHeight = uint32_t(h);
    req.overlayRowBytes = uint32_t((uint64_t(w) * 4u + 63u) & ~63ull);
    req.overlayFormat = flip::kFourccBgra;
    req.overlayPlanes = 1u;
    req.overlaySrcX = 0;
    req.overlaySrcY = 0;
    req.overlaySrcW = w;
    req.overlaySrcH = h;
    req.overlayDstX = dx;
    req.overlayDstY = dy;
    req.overlayDstW = w;
    req.overlayDstH = h;
  };
  auto attachCursor = [&](PianoDpuFlipRequest &req, int32_t dx, int32_t dy) {
    req.flags |= kPianoDpuFlipFlagCursorPresent;
    req.cursorSurface = &cur0;
    req.cursorMemory = &curMem0;
    req.cursorOffset = 0u;
    req.cursorWidth = 64u;
    req.cursorHeight = 64u;
    req.cursorRowBytes = 256u;
    req.cursorSrcX = 0;
    req.cursorSrcY = 0;
    req.cursorSrcW = 64;
    req.cursorSrcH = 64;
    req.cursorDstX = dx;
    req.cursorDstY = dy;
  };

  // 1. Runtime rollback (multiLayerEnabled toggled false via machdep.piano_dpu_multilayer=0)
  //    rejects overlay fail-closed with kPianoDpuFlipOverlayOff, keeping B1b ready and non-fatal for UBWC4.
  {
    f.cfg.compose.multiLayerEnabled = false;
    PianoDpuFlipRequest req{};
    makeUbwcBase(req);
    attachOverlay(req, &ov0, &ovMem0, 200, 100, 1280, 720);
    CHECK(f.request(req, true) == kPianoDpuFlipOverlayOff);
    CHECK(!pianoDpuFlipIsFatalForUbwc(req.result, true));
    CHECK(f.state == flip::State::ready);
    f.cfg.compose.multiLayerEnabled = true;
  }

  // 2. Establish 2-layer UBWC4 base + DMA0 HW cursor @ stage 6 (unchanged z84 behavior).
  {
    PianoDpuFlipRequest req{};
    makeUbwcBase(req);
    attachCursor(req, 500, 400);
    CHECK(f.request(req, true) == kPianoDpuFlipShown);
    CHECK((req.outFlags & kPianoDpuFlipOutCursorShown) != 0u);
    CHECK((req.outFlags & kPianoDpuFlipOutOverlayShown) == 0u);
    CHECK(m.mmio[ctl0 + kCtlLayerBase + 0] == 0x0118002du);  // VIG0@5, VIG1@5, DMA0@6
    CHECK(m.mmio[ctl0 + kCtlLayerBase + 4] == 0x0118002du);
    CHECK(f.programmedCursorStage == 6u);
  }

  // 2b (#431 P0-2): 2-layer cursor-on (DMA0 @ stage 6) -> overlay-on + cursor-off in ONE flip MUST NOT
  //     clobber LM_BLEND4 to 0x400 (savedOp); LM_BLEND4 must stay 0x600 (premul alpha) with DMA0 unstaged!
  {
    PianoDpuFlipRequest req{};
    makeUbwcBase(req);
    attachOverlay(req, &ov0, &ovMem0, 200, 100, 1200, 720);  // premul 0x600, cursor OFF
    CHECK(f.request(req, true) == kPianoDpuFlipShown);
    CHECK((req.outFlags & kPianoDpuFlipOutOverlayShown) != 0u);
    CHECK((req.outFlags & kPianoDpuFlipOutCursorShown) == 0u);
    CHECK(f.st.overlayFlips == 1u && f.st.threeLayerFlips == 0u);
    CHECK(f.programmedCursorStage == 0u);
    const uint32_t expectedOvOnly = 0x0100002du | (6u << 21);  // VIG0@5, VIG1@5, DMA0@0, DMA1@6
    CHECK(m.mmio[ctl0 + kCtlLayerBase + 0] == expectedOvOnly);
    CHECK(m.mmio[ctl0 + kCtlLayerBase + 4] == expectedOvOnly);
    CHECK(m.mmio[ctl0 + kCtlFetchActive] == ((1u << 16) | (1u << 17) | (1u << 1)));
    for (unsigned lm = 0; lm < 2u; ++lm) {
      const uint64_t lmBase = kMdp + kLmBase + kLmStride * lm;
      CHECK(m.mmio[lmBase + lmStage(4u) + kLmBlendOp] == cursor::kBlendOpPremulAlpha);  // 0x600 preserved!
      CHECK(m.mmio[lmBase + lmStage(5u) + kLmBlendOp] == cursor::kBlendOpOpaque);       // stage 7 untouched
    }
    // Restore back to 2-layer cursor-on before step 3.
    PianoDpuFlipRequest back2{};
    makeUbwcBase(back2);
    attachCursor(back2, 500, 400);
    CHECK(f.request(back2, true) == kPianoDpuFlipShown);
    CHECK(f.programmedCursorStage == 6u);
  }

  // 3. Fail-closed checks on UBWC4 overlay, scaled overlay, and <4px seam sliver.
  {
    PianoDpuFlipRequest badUbwc{};
    makeUbwcBase(badUbwc);
    attachOverlay(badUbwc, &ov0, &ovMem0, 100, 100, 1280, 720, kPianoDpuFlipFlagOverlayUbwc4);
    CHECK(f.request(badUbwc, true) == kPianoDpuFlipOverlayOff);

    PianoDpuFlipRequest badScale{};
    makeUbwcBase(badScale);
    attachOverlay(badScale, &ov0, &ovMem0, 100, 100, 1280, 720);
    badScale.overlayDstW = 1920;
    CHECK(f.request(badScale, true) == kPianoDpuFlipSize);

    PianoDpuFlipRequest badSliver{};
    makeUbwcBase(badSliver);
    attachOverlay(badSliver, &ov0, &ovMem0, 1598, 100, 1602, 720);  // leftW == 2 (<4px), dstW > 1600
    CHECK(f.request(badSliver, true) == kPianoDpuFlipOverlayOff);
    CHECK(f.state == flip::State::ready);
  }

  // 4. Transition 2-layer -> 3-layer (UBWC4 base + single-pipe Source-Split DMA1 overlay @ stage 6 + DMA0 cursor @ stage 7).
  {
    PianoDpuFlipRequest req{};
    makeUbwcBase(req);
    attachOverlay(req, &ov0, &ovMem0, 1000, 200, 1200, 720);  // crosses x=1600 with width<=1600 -> single-pipe DMA1!
    attachCursor(req, 1590, 500);
    CHECK(f.request(req, true) == kPianoDpuFlipShown);
    CHECK((req.outFlags & kPianoDpuFlipOutOverlayShown) != 0u);
    CHECK((req.outFlags & kPianoDpuFlipOutCursorShown) != 0u);
    CHECK(f.st.overlayFlips == 2u && f.st.threeLayerFlips == 1u);
    CHECK(f.overlaySlots.shown == 0);
    CHECK(f.programmedCursorStage == 7u);
    // Verify CTL_LAYER0 == CTL_LAYER1: VIG0@5, VIG1@5, DMA0@7 (bits 20:18), DMA1@6 (bits 23:21), DMA2@0.
    const uint32_t expectedL0 = 0x0100002du | (7u << 18) | (6u << 21);
    CHECK(m.mmio[ctl0 + kCtlLayerBase + 0] == expectedL0);
    CHECK(m.mmio[ctl0 + kCtlLayerBase + 4] == expectedL0);
    CHECK((m.mmio[ctl0 + kCtlLayerExt2Base + 0] & 0xfu) == 0u);  // DMA2 unstaged
    // CTL_FETCH_ACTIVE == VIG0 | VIG1 | DMA0 | DMA1
    CHECK(m.mmio[ctl0 + kCtlFetchActive] == ((1u << 16) | (1u << 17) | (1u << 0) | (1u << 1)));
    // DMA1 pair-global outXy = (200<<16)|1000, SW_PIX_EXT REQ = (720<<16)|1200, IOVA = 0x24000000.
    CHECK(m.mmio[dma1 + kSrc0Addr] == smmu::overlaySlotIova(0));
    CHECK(m.mmio[dma1 + kOutXy] == ((200u << 16) | 1000u));
    CHECK(m.mmio[dma1 + 0x108u] == ((720u << 16) | 1200u));
    // LM0/LM1 blend stage 4 (overlay @ stage 6) = premul 0x600; stage 5 (cursor @ stage 7) = straight 0x602.
    for (unsigned lm = 0; lm < 2u; ++lm) {
      const uint64_t lmBase = kMdp + kLmBase + kLmStride * lm;
      CHECK(m.mmio[lmBase + lmStage(4u) + kLmBlendOp] == cursor::kBlendOpPremulAlpha);
      CHECK(m.mmio[lmBase + lmStage(5u) + kLmBlendOp] == cursor::kBlendOpStraightAlpha);
    }
  }

  // 5. Pure cursor move in 3-layer mode (cursorOnlyReuse): flushes ONLY DMA0 (bit 11), base & overlay untouched!
  {
    PianoDpuFlipRequest req{};
    makeUbwcBase(req);
    req.flags |= kPianoDpuFlipFlagCursorOnlyReuse;
    attachOverlay(req, &ov0, &ovMem0, 1000, 200, 1200, 720);
    attachCursor(req, 1610, 520);
    const unsigned vigBefore = m.vigWrites;
    CHECK(f.request(req, true) == kPianoDpuFlipShown);
    CHECK((req.outFlags & kPianoDpuFlipOutOverlayShown) != 0u);
    CHECK((req.outFlags & kPianoDpuFlipOutCursorShown) != 0u);
    CHECK(m.vigWrites == vigBefore);
    CHECK(f.lastFlushMask == (1u << kPipes[2].flushBit));  // ONLY DMA0 flushed!
    CHECK(m.mmio[dma0 + kOutXy] == ((520u << 16) | 1610u));
  }

  // 6. Dual-pipe wide overlay (1920x1080 @ x=640, y=500 -> DMA1 left [640..1600) + DMA2 right [1600..2560)) + opaque blend!
  {
    PianoDpuFlipRequest req{};
    makeUbwcBase(req);
    attachOverlay(req, &ov1, &ovMem1, 640, 500, 1920, 1080, kPianoDpuFlipFlagOverlayOpaque);
    attachCursor(req, 1610, 520);
    CHECK(f.request(req, true) == kPianoDpuFlipShown);
    CHECK(f.overlaySlots.shown == 1);
    CHECK(m.mmio[dma1 + kSrc0Addr] == smmu::overlaySlotIova(1));
    CHECK(m.mmio[dma2 + kSrc0Addr] == smmu::overlaySlotIova(1));
    CHECK(m.mmio[dma1 + kOutSize] == ((1080u << 16) | 960u));
    CHECK(m.mmio[dma1 + kOutXy] == ((500u << 16) | 640u));
    CHECK(m.mmio[dma2 + kOutSize] == ((1080u << 16) | 960u));
    CHECK(m.mmio[dma2 + kOutXy] == ((500u << 16) | 1600u));
    CHECK(m.mmio[dma2 + kSrcXy] == 960u);
    CHECK((m.mmio[ctl0 + kCtlLayerExt2Base + 0] & 0xfu) == 6u);  // DMA2 @ stage 6 on LM0
    CHECK((m.mmio[ctl0 + kCtlLayerExt2Base + 4] & 0xfu) == 6u);  // DMA2 @ stage 6 on LM1
    CHECK(m.mmio[ctl0 + kCtlFetchActive] == ((1u << 16) | (1u << 17) | (1u << 0) | (1u << 1) | (1u << 2)));
    for (unsigned lm = 0; lm < 2u; ++lm) {
      const uint64_t lmBase = kMdp + kLmBase + kLmStride * lm;
      CHECK(m.mmio[lmBase + lmStage(4u) + kLmBlendOp] == cursor::kBlendOpOpaque);
      CHECK(m.mmio[lmBase + lmStage(5u) + kLmBlendOp] == cursor::kBlendOpStraightAlpha);
    }
  }

  // 6b (#431 P0-1a): Dual-pipe overlay (DMA1+DMA2) -> invalidateCleanEpochs() (60<->120 Hz switch / wake) ->
  //     shrink to single-pipe overlay (DMA1 only): DMA2 MUST be unstaged from CTL_LAYER_EXT2 & CTL_FETCH_ACTIVE!
  {
    f.invalidateCleanEpochs();
    CHECK(f.overlayForceRewrite && f.cursorForceRewrite);
    PianoDpuFlipRequest req{};
    makeUbwcBase(req);
    attachOverlay(req, &ov0, &ovMem0, 200, 100, 1200, 720);  // single-pipe DMA1 only
    attachCursor(req, 1610, 520);
    CHECK(f.request(req, true) == kPianoDpuFlipShown);
    CHECK(!f.overlayForceRewrite && !f.cursorForceRewrite);
    CHECK((m.mmio[ctl0 + kCtlLayerExt2Base + 0] & 0xfu) == 0u);  // DMA2 unstaged on LM0!
    CHECK((m.mmio[ctl0 + kCtlLayerExt2Base + 4] & 0xfu) == 0u);  // DMA2 unstaged on LM1!
    CHECK(m.mmio[ctl0 + kCtlFetchActive] == ((1u << 16) | (1u << 17) | (1u << 0) | (1u << 1)));
    CHECK(m.mmio[dma2 + kSrc0Addr] == f.path.overlayPlan.savedPipe[1].src0Addr);
    // Re-stage dual-pipe overlay for P0-1b test below.
    PianoDpuFlipRequest dual{};
    makeUbwcBase(dual);
    attachOverlay(dual, &ov1, &ovMem1, 640, 500, 1920, 1080, kPianoDpuFlipFlagOverlayOpaque);
    attachCursor(dual, 1610, 520);
    CHECK(f.request(dual, true) == kPianoDpuFlipShown);
    CHECK(m.mmio[ctl0 + kCtlFetchActive] == ((1u << 16) | (1u << 17) | (1u << 0) | (1u << 1) | (1u << 2)));
  }

  // 6c (#431 P0-1b): Dual-pipe overlay (DMA1+DMA2) + cursor @ stage 7 -> invalidateCleanEpochs() ->
  //     overlay HIDES while cursor stays ON: DMA1 AND DMA2 MUST be unstaged (no stage-6 collision with DMA0!)
  //     and LM_BLEND4/5 must cleanly transition to DMA0@6 (0x602) + stage 7 restored (0x400)!
  {
    f.invalidateCleanEpochs();
    CHECK(f.overlayForceRewrite && f.cursorForceRewrite);
    PianoDpuFlipRequest req{};
    makeUbwcBase(req);
    attachCursor(req, 1610, 520);  // overlay HIDDEN, cursor stays ON
    CHECK(f.request(req, true) == kPianoDpuFlipShown);
    CHECK(!f.overlayForceRewrite && !f.cursorForceRewrite);
    CHECK((req.outFlags & kPianoDpuFlipOutOverlayShown) == 0u);
    CHECK((req.outFlags & kPianoDpuFlipOutCursorShown) != 0u);
    CHECK(f.overlaySlots.shown == -1);
    CHECK(f.programmedCursorStage == 6u);
    CHECK(m.mmio[ctl0 + kCtlLayerBase + 0] == 0x0118002du);      // VIG0@5, VIG1@5, DMA0@6, DMA1@0!
    CHECK(m.mmio[ctl0 + kCtlLayerBase + 4] == 0x0118002du);
    CHECK((m.mmio[ctl0 + kCtlLayerExt2Base + 0] & 0xfu) == 0u);  // DMA2@0!
    CHECK((m.mmio[ctl0 + kCtlLayerExt2Base + 4] & 0xfu) == 0u);
    CHECK(m.mmio[ctl0 + kCtlFetchActive] == ((1u << 16) | (1u << 17) | (1u << 0)));  // NO ghost DMA1/DMA2!
    for (unsigned lm = 0; lm < 2u; ++lm) {
      const uint64_t lmBase = kMdp + kLmBase + kLmStride * lm;
      CHECK(m.mmio[lmBase + lmStage(4u) + kLmBlendOp] == cursor::kBlendOpStraightAlpha);
      CHECK(m.mmio[lmBase + lmStage(5u) + kLmBlendOp] == cursor::kBlendOpOpaque);
    }
    // Re-stage dual-pipe overlay for step 7 (normal 3-layer -> 2-layer hide without invalidateCleanEpochs).
    PianoDpuFlipRequest dual{};
    makeUbwcBase(dual);
    attachOverlay(dual, &ov1, &ovMem1, 640, 500, 1920, 1080, kPianoDpuFlipFlagOverlayOpaque);
    attachCursor(dual, 1610, 520);
    CHECK(f.request(dual, true) == kPianoDpuFlipShown);
  }

  // 7. Transition 3-layer -> 2-layer (overlay hides, cursor drops atomically back to stage 6, stage 7 restored!).
  {
    PianoDpuFlipRequest req{};
    makeUbwcBase(req);
    attachCursor(req, 1610, 520);
    CHECK(f.request(req, true) == kPianoDpuFlipShown);
    CHECK((req.outFlags & kPianoDpuFlipOutOverlayShown) == 0u);
    CHECK((req.outFlags & kPianoDpuFlipOutCursorShown) != 0u);
    CHECK(f.overlaySlots.shown == -1 && f.st.overlayHides >= 2u);
    CHECK(f.programmedCursorStage == 6u);
    CHECK(m.mmio[ctl0 + kCtlLayerBase + 0] == 0x0118002du);  // back to exact 2-layer 0x0118002d!
    CHECK(m.mmio[ctl0 + kCtlLayerBase + 4] == 0x0118002du);
    CHECK((m.mmio[ctl0 + kCtlLayerExt2Base + 0] & 0xfu) == 0u);
    CHECK(m.mmio[ctl0 + kCtlFetchActive] == ((1u << 16) | (1u << 17) | (1u << 0)));
    for (unsigned lm = 0; lm < 2u; ++lm) {
      const uint64_t lmBase = kMdp + kLmBase + kLmStride * lm;
      CHECK(m.mmio[lmBase + lmStage(4u) + kLmBlendOp] == cursor::kBlendOpStraightAlpha);
      CHECK(m.mmio[lmBase + lmStage(5u) + kLmBlendOp] == cursor::kBlendOpOpaque);
    }
  }

  // 8. Re-enter 3-layer, then park for sleep & verify both overlay and cursor unstage cleanly.
  {
    PianoDpuFlipRequest req{};
    makeUbwcBase(req);
    attachOverlay(req, &ov0, &ovMem0, 100, 100, 1200, 720);
    attachCursor(req, 300, 300);
    CHECK(f.request(req, true) == kPianoDpuFlipShown);
    CHECK(f.parkCursorForSleep());
    CHECK(f.overlaySlots.shown == -1 && f.cursorSlots.shown == -1);
    CHECK(m.mmio[ctl0 + kCtlLayerBase + 0] == 0x0100002du);
    CHECK(m.mmio[ctl0 + kCtlFetchActive] == ((1u << 16) | (1u << 17)));
  }

  // 9. Re-enter 3-layer with dual-pipe overlay, trigger full revert, and verify 0 readback mismatches + DMA3/4 untouched!
  {
    PianoDpuFlipRequest req{};
    makeUbwcBase(req);
    attachOverlay(req, &ov1, &ovMem1, 640, 500, 1920, 1080);
    attachCursor(req, 1610, 520);
    CHECK(f.request(req, true) == kPianoDpuFlipShown);
    f.revert("z84b 3-layer revert verification");
    CHECK(f.revertComplete);
    CHECK(f.st.revertReadbackMismatches == 0u);
    CHECK(f.overlaySlots.used() == 0u && f.cursorSlots.used() == 0u && f.slots.used() == 0u);
    CHECK(m.mmio[dma3 + kSrc0Addr] == 0xdead0003u);  // external DP DMA3 untouched!
    CHECK(m.mmio[dma4 + kSrc0Addr] == 0xdead0004u);  // external DP DMA4 untouched!
  }
}

int main() {
  testClockGateAndAhbVote();
  testDpu10xStagingAndSurvey();
  testSmmu0x1c00AndFlips(16667);
  testSmmu0x1c00AndFlips(8333);
  testConditionalCleanEpoch();
  testToBootInvalidatesCleanEpochs();
  testUnderrunAndDeadIrqFallback();
  testPostWakeAndTransientUnderrunTolerance();
  testHwCursorAndUbwc4();
  testCursorWarmupAndReuseSafety();
  testDmaSplashSpareCursor();
  testDpuCursorModuleAndFaultGrading();
  testRevertFullRestoreAndReadbackMismatch();
  testSm8635RefreshAnd144HzModes();
  testZ62aPicker120_90_60_120RoundTrip();
  testZ62cModeSwitchWidePorchAndSpin();
  testVig2xQseedScaling();
  testPageGranularity4kAnd16k();
  testDpuSmmuDirtyCleanAndTlb();
  testCabcDcsTransmitAndFailClosed();
  testRefresh30HzAndPccUbwcCoexistence();
  testZ40CursorQosLayerActiveAnd7Modes();
  testTurnipDpuSmmuCursor16HupcfAndSettleRecovery();
  testZ45VsyncSliceAndTopIntrStatusRace();
  testZ47WatchUnderrunToleranceAndUbwcBounds();
  testZ49CursorSleepWakeBlendEdgeAndWatch();
  testZ53SinglePipeSourceSplitCursorAndParallelClean();
  testZ54StillVfpExitsOnlyOnVsyncIrq();
  testPccFadeLogTransitionRule();
  testNightShift592DirectApplyAndUbwcCursorFallback();
  testZ84bThreeLayerOverlayMpoAndFailClosed();
  if (gFailures) {
    fprintf(stderr, "FAILED: %d check(s)\n", gFailures);
    return 1;
  }
  printf("ALL SM8635 PIANODPU HOST TESTS PASSED!\n");
  return 0;
}
