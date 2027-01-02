// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wave 3 Stage a: Fullscreen unoccluded direct scanout (8-bit BGRA linear + UBWC4).
// Default-OFF modular building block for SM8635 cliffs DPU 10.x (PianoDpu).
// Bypasses WindowServer GPU composition when a single opaque fullscreen surface covers
// the entire panel without occlusion or incompatible overlay state.
//
// Gate contract (default OFF):
//   boot-arg / MuyuConfig: piano-dpu-direct-scanout=0
//   sysctl (runtime toggle): machdep.piano_dpu_direct_scanout (0|1)
#pragma once
#include <stdint.h>
#include "DpuHw.h"

namespace pianodpu {
namespace direct_scanout {

constexpr uint32_t kFourccBgra = 0x42475241u;      // 'BGRA'
constexpr uint32_t kLinearRowAlign = 64u;          // bytes
constexpr uint32_t kUbwcDataRowAlign = 256u;       // bytes
constexpr uint32_t kUbwcMetaRowAlign = 64u;        // bytes
constexpr uint32_t kUbwcPlaneAlign = 4096u;        // bytes
constexpr uint32_t kMaxDim = 8192u;
constexpr uint64_t kDefaultSlotLimit = (64ull << 20) - 4ull * 4096ull;  // 64 MiB minus 4 guard pages

constexpr uint64_t alignUp(uint64_t v, uint64_t a) { return (v + a - 1ull) & ~(a - 1ull); }

struct Config {
  bool enabled = false;             // piano-dpu-direct-scanout (default 0 OFF)
  bool allowUbwc4 = false;          // enable 2-plane UBWC4 direct scanout candidate
  bool allowWithHwCursor = false;   // allow when HW cursor plane is separately active
  bool fastFlip = true;             // reuse pipe config when DirectLayout matches
  uint64_t slotLimitBytes = kDefaultSlotLimit;
};

struct Candidate {
  uint32_t format = 0;
  uint32_t planes = 0;
  bool ubwc4 = false;
  uint32_t width = 0, height = 0;
  uint32_t srcX = 0, srcY = 0, srcW = 0, srcH = 0;
  int32_t dstX = 0, dstY = 0;
  uint32_t dstW = 0, dstH = 0;
  uint32_t rowBytes = 0;
  uint64_t offset = 0;
  uint32_t metaRowBytes = 0;
  uint64_t metaOffset = 0;
  bool occluded = false;            // covered by another content layer/window
  bool hasAlphaBlend = false;       // non-opaque surface requiring GPU/LM alpha blend
  bool cursorActive = false;        // cursor overlay active on this frame
  bool pipeMultirect = false;       // current scanout pipe uses multirect (blocks UBWC4)
  uint64_t surfaceId = 0;
  uint32_t iova = 0;
};

// Same-layout signature: when matches() returns true, only source/meta addresses and
// CTL_FLUSH need updating (fast flip), skipping full SSPP format/stride/crop programming.
struct DirectLayout {
  bool valid = false;
  bool ubwc4 = false;
  uint32_t format = 0;
  uint32_t width = 0, height = 0;
  uint32_t srcX = 0, srcY = 0, srcW = 0, srcH = 0;
  uint32_t rowBytes = 0;
  uint32_t metaRowBytes = 0;

  bool matches(const DirectLayout &o) const
  {
    if (!valid || !o.valid) return false;
    return ubwc4 == o.ubwc4 && format == o.format &&
           width == o.width && height == o.height &&
           srcX == o.srcX && srcY == o.srcY && srcW == o.srcW && srcH == o.srcH &&
           rowBytes == o.rowBytes && (!ubwc4 || metaRowBytes == o.metaRowBytes);
  }
};

enum class RejectReason : uint8_t {
  none = 0,
  disabled,
  occluded,
  alphaBlend,
  cursorConflict,
  notFullscreen,
  scaledNotAllowed,
  formatUnsupported,
  ubwcDisabled,
  ubwcMultirect,
  planesInvalid,
  geometryInvalid,
  strideInvalid,
  alignmentInvalid,
  spanOverflow,
  planeOverlap,
};

inline const char *rejectReasonName(RejectReason r)
{
  switch (r) {
    case RejectReason::none: return "none";
    case RejectReason::disabled: return "disabled";
    case RejectReason::occluded: return "occluded";
    case RejectReason::alphaBlend: return "alpha-blend";
    case RejectReason::cursorConflict: return "cursor-conflict";
    case RejectReason::notFullscreen: return "not-fullscreen";
    case RejectReason::scaledNotAllowed: return "scaled";
    case RejectReason::formatUnsupported: return "format";
    case RejectReason::ubwcDisabled: return "ubwc-disabled";
    case RejectReason::ubwcMultirect: return "ubwc-multirect";
    case RejectReason::planesInvalid: return "planes";
    case RejectReason::geometryInvalid: return "geometry";
    case RejectReason::strideInvalid: return "stride";
    case RejectReason::alignmentInvalid: return "alignment";
    case RejectReason::spanOverflow: return "span-overflow";
    case RejectReason::planeOverlap: return "plane-overlap";
  }
  return "unknown";
}

struct Decision {
  bool bypassGpu = false;
  bool fastFlip = false;
  RejectReason reason = RejectReason::disabled;
  uint64_t dataBytes = 0;
  uint64_t metaBytes = 0;
  DirectLayout layout{};
};

inline bool spansDisjoint(uint64_t aOff, uint64_t aLen, uint64_t bOff, uint64_t bLen)
{
  return (aOff <= bOff && aLen <= bOff - aOff) || (bOff <= aOff && bLen <= aOff - bOff);
}

inline Decision evaluate(const Config &cfg, const Candidate &c, const DirectLayout *prev = nullptr,
                         uint32_t panelW = kPanelWidth, uint32_t panelH = kPanelHeight)
{
  Decision d{};
  if (!cfg.enabled) {
    d.reason = RejectReason::disabled;
    return d;
  }
  if (c.occluded) {
    d.reason = RejectReason::occluded;
    return d;
  }
  if (c.hasAlphaBlend) {
    d.reason = RejectReason::alphaBlend;
    return d;
  }
  if (c.cursorActive && !cfg.allowWithHwCursor) {
    d.reason = RejectReason::cursorConflict;
    return d;
  }
  if (c.dstX != 0 || c.dstY != 0 || c.dstW != panelW || c.dstH != panelH) {
    d.reason = RejectReason::notFullscreen;
    return d;
  }
  if (c.format != kFourccBgra) {
    d.reason = RejectReason::formatUnsupported;
    return d;
  }
  const uint32_t sw = c.srcW ? c.srcW : panelW;
  const uint32_t sh = c.srcH ? c.srcH : panelH;
  if (!c.width || !c.height || !sw || !sh ||
      c.width > kMaxDim || c.height > kMaxDim || sw > kMaxDim || sh > kMaxDim ||
      uint64_t(c.srcX) + sw > c.width || uint64_t(c.srcY) + sh > c.height) {
    d.reason = RejectReason::geometryInvalid;
    return d;
  }
  // Stage a handles unscaled 1:1 fullscreen scanout only; scaling belongs to Stage b (ViG + QSEED).
  if (sw != panelW || sh != panelH) {
    d.reason = RejectReason::scaledNotAllowed;
    return d;
  }

  if (c.ubwc4) {
    if (!cfg.allowUbwc4) {
      d.reason = RejectReason::ubwcDisabled;
      return d;
    }
    if (c.pipeMultirect) {
      d.reason = RejectReason::ubwcMultirect;
      return d;
    }
    if (c.planes != 2u) {
      d.reason = RejectReason::planesInvalid;
      return d;
    }
    if (c.width < 64u || c.height < 16u) {
      d.reason = RejectReason::geometryInvalid;
      return d;
    }
    const uint64_t minRow = alignUp(uint64_t(c.width) * 4ull, kUbwcDataRowAlign);
    const uint64_t minMetaRow = alignUp((uint64_t(c.width) + 15ull) / 16ull, kUbwcMetaRowAlign);
    if (c.rowBytes > 0xffffu || c.rowBytes < minRow || (c.rowBytes % kUbwcDataRowAlign) ||
        c.metaRowBytes > 0xffffu || c.metaRowBytes < minMetaRow || (c.metaRowBytes % kUbwcMetaRowAlign)) {
      d.reason = RejectReason::strideInvalid;
      return d;
    }
    if ((c.offset % kUbwcPlaneAlign) || (c.metaOffset % kUbwcPlaneAlign)) {
      d.reason = RejectReason::alignmentInvalid;
      return d;
    }
    const uint64_t dataBytes = alignUp(uint64_t(c.rowBytes) * alignUp(c.height, 16ull), kUbwcPlaneAlign);
    const uint64_t metaRows = alignUp((uint64_t(c.height) + 3ull) / 4ull, 16ull);
    const uint64_t metaBytes = alignUp(uint64_t(c.metaRowBytes) * metaRows, kUbwcPlaneAlign);
    if (c.offset > cfg.slotLimitBytes || c.metaOffset > cfg.slotLimitBytes ||
        dataBytes > cfg.slotLimitBytes - c.offset || metaBytes > cfg.slotLimitBytes - c.metaOffset) {
      d.reason = RejectReason::spanOverflow;
      return d;
    }
    if (!spansDisjoint(c.offset, dataBytes, c.metaOffset, metaBytes)) {
      d.reason = RejectReason::planeOverlap;
      return d;
    }
    d.dataBytes = dataBytes;
    d.metaBytes = metaBytes;
  } else {
    if (c.planes > 1u) {
      d.reason = RejectReason::planesInvalid;
      return d;
    }
    if (c.rowBytes > 0xffffu || uint64_t(c.width) > c.rowBytes / 4u || (c.rowBytes % kLinearRowAlign)) {
      d.reason = RejectReason::strideInvalid;
      return d;
    }
    if (c.offset % kLinearRowAlign) {
      d.reason = RejectReason::alignmentInvalid;
      return d;
    }
    const uint64_t lastRowEnd = uint64_t(c.height - 1u) * c.rowBytes + uint64_t(c.width) * 4ull;
    if (c.offset > cfg.slotLimitBytes || lastRowEnd > cfg.slotLimitBytes - c.offset) {
      d.reason = RejectReason::spanOverflow;
      return d;
    }
    d.dataBytes = lastRowEnd;
    d.metaBytes = 0;
  }

  d.layout = {true, c.ubwc4, c.format, c.width, c.height, c.srcX, c.srcY, sw, sh, c.rowBytes,
              c.ubwc4 ? c.metaRowBytes : 0u};
  d.bypassGpu = true;
  d.fastFlip = cfg.fastFlip && prev && prev->matches(d.layout);
  d.reason = RejectReason::none;
  return d;
}

struct Stats {
  uint64_t evaluated = 0;
  uint64_t bypassed = 0;
  uint64_t fastFlips = 0;
  uint64_t fullPrograms = 0;
  uint64_t rejected = 0;
  uint64_t rejectCounts[16] = {};
};

struct Tracker {
  DirectLayout last{};
  Stats stats{};

  void reset()
  {
    last = DirectLayout{};
    stats = Stats{};
  }
  void invalidateLayout() { last = DirectLayout{}; }

  Decision step(const Config &cfg, const Candidate &c, uint32_t panelW = kPanelWidth, uint32_t panelH = kPanelHeight)
  {
    ++stats.evaluated;
    const Decision d = evaluate(cfg, c, &last, panelW, panelH);
    if (d.bypassGpu) {
      ++stats.bypassed;
      if (d.fastFlip) ++stats.fastFlips;
      else ++stats.fullPrograms;
      last = d.layout;
    } else {
      ++stats.rejected;
      const unsigned idx = unsigned(d.reason);
      if (idx < 16u) ++stats.rejectCounts[idx];
      // Clear layout cache so the next eligible frame performs a full program.
      last = DirectLayout{};
    }
    return d;
  }
};

}  // namespace direct_scanout
}  // namespace pianodpu
