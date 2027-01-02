// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wave 3 Stage c: Multi-layer HW composition & SSPP/LM arbitration invariants (Idea #7).
// Default-OFF modular building block for SM8635 cliffs DPU 10.x (PianoDpu).
//
// SM8635 DPU 10.x topology (DpuHw.h, verified against live-fdt.dts + msm_drm.ko):
//   - 2 ViG + 5 DMA = 7 SSPP pipes (VIG0..1, DMA0..4)
//   - 4 LMs (dual-LM 1600+1600 = 3200x2136 active panel), 11 blend stages/LM (CTL stage 2..12)
//   - Staging lives in CTL_LAYER(lm) / CTL_LAYER_EXT..EXT4(lm), NOT LM FG_SRC_SEL
//
// Historical cursor DMA / UBWC4 root-cause invariants enforced here (see docs/known-issues.md):
//   1. Cross-LM underrun=0x14000000 (intf1=1 intf2=1) with DMA0/DMA1 op=0 & pixext=0/0/0:
//      rejects DMA cursor/overlay staging unless verified SM8635 QoS/PixExt/OpMode/Blend gates pass.
//   2. UBWC error 0x00ff0001 and residual VIG0/VIG1 state (static=0xc0000101, src2=0,
//      op=0x80000000, fetch=0x87 vs active UBWC4 static=0x40000000, op=0x80000001, fetch=0xc0087):
//      mandatory scrubPipeToLinear() + isPipeStateCleanLinear() invariant on UBWC->linear/revert.
//   3. Single atomic CTL_FLUSH covering every modified pipe + LM + CTL self bit (1u << 17).
//   4. CTL_FETCH_ACTIVE equals exact union of staged pipes (no ghost fetches).
//
// Gate contract (default OFF):
//   boot-arg / MuyuConfig: piano-dpu-multilayer=0
//   sysctl (runtime toggle): machdep.piano_dpu_multilayer
#pragma once
#include <stdint.h>
#include "DpuCursor.h"
#include "DpuHw.h"
#include "DpuSurvey.h"

namespace pianodpu {
namespace compose {

constexpr unsigned kMaxLayers = 4u;
constexpr unsigned kMaxMixers = 2u;  // dual-LM bonded CSOT O81 panel (LM0 + LM1)
constexpr unsigned kMaxAssign = 12u;
constexpr uint32_t kMaxSsppLineWidth = 5120u;
constexpr uint32_t kMinCtlStage = 2u;
constexpr uint32_t kMaxCtlStage = kMinCtlStage + kLmStages - 1u;  // 12 (11 blend stages: 2..12)
constexpr uint32_t kOpModeBwcEn = 1u << 0;
constexpr uint32_t kFetchConfigReset = 0x87u;
constexpr uint32_t kUbwcErrorClear = 1u << 31;

enum class LayerKind : uint8_t { primary = 0, overlay = 1, video = 2, cursor = 3 };
enum MrMode : uint8_t { kSolo = 0, kParallel = 1, kTimeMx = 2 };

constexpr uint32_t kMinOverlaySplitSliver = 4u;  // reject <4px split slivers across x=1600 to avoid narrow-fetch stalls
constexpr uint32_t kMaxOverlayPipes = 2u;        // DMA1 (left/solo) + DMA2 (right); DMA3+DMA4 reserved for PianoDp

// SM8635 external DisplayPort (PianoDpBoard.h) owns CTL_1 + LM_2/3 + DMA3/DMA4.
inline bool isExternalDpReservedPipe(unsigned pipeIdx)
{
  if (pipeIdx >= kPipeCount) return false;
  return !kPipes[pipeIdx].vig && (kPipes[pipeIdx].id == 3u || kPipes[pipeIdx].id == 4u);
}

struct Config {
  bool multiLayerEnabled = false;        // piano-dpu-multilayer (default 0 OFF)
  bool smartDmaEnabled = false;          // optional SmartDMA multi-rect folding (default 0 OFF)
  bool allowUnverifiedDmaCursor = false; // must stay false until DpuCursor.h gates verified
  bool allowCrossLmCursor = false;       // extra safety gate for x=1600 straddling cursor
  bool reserveExternalDpPipes = false;   // when true, never allocate DMA3/DMA4 (reserved for PianoDp)
  bool strictVigForUbwc = false;         // when true, UBWC 4.0 strictly requires ViG0/ViG1 (never DMA)
};

struct Rect {
  uint32_t sx = 0, sy = 0, sw = 0, sh = 0;
  uint32_t dx = 0, dy = 0, dw = 0, dh = 0;
  constexpr bool scaled() const { return sw != dw || sh != dh; }
};

struct LayerInput {
  bool active = false;
  LayerKind kind = LayerKind::primary;
  bool ubwc4 = false;
  bool yuv = false;
  bool mrEligible = false;  // linear, unscaled, non-YUV, non-UBWC single-plane RGB
  Rect geom{};
};

struct Assign {
  uint8_t pipe = 0;        // kPipes index [0..kPipeCount-1]
  uint8_t rect = 0;        // 0 or 1 (multirect)
  uint8_t layer = 0;       // index into LayerInput[]
  uint8_t lm = 0;          // mixer slice [0..mixers-1]
  uint8_t ctlStage = 0;    // [2..12]
  uint8_t mrMode = kSolo;
  uint16_t sx = 0, sy = 0, sw = 0, sh = 0;
  uint16_t outX0 = 0, outX1 = 0, outY0 = 0, outY1 = 0;
  bool ubwc4 = false;
  bool yuv = false;
  LayerKind kind = LayerKind::primary;
};

struct Plan {
  Assign items[kMaxAssign] = {};
  uint8_t count = 0;
  uint8_t mixers = 0;
  uint32_t pipeMask = 0;       // bit (pipeIdx)
  uint32_t fetchActive = 0;    // CTL_FETCH_ACTIVE bitmask
  uint32_t lmMask = 0;         // bit (lmIdx)
  uint32_t mrPipeMask = 0;     // bit (pipeIdx)
  uint8_t mrMode[kPipeCount] = {};
  bool usesDmaCursor = false;
  bool cursorStraddlesLm = false;
  bool usesMultiRect = false;
};

// Arbitration violation bitmask reported by validateArbitration().
enum Violation : uint32_t {
  kVioNone                    = 0u,
  kVioDuplicatePipeRect       = 1u << 0,
  kVioFetchActiveMismatch     = 1u << 1,
  kVioStageOutOfRange         = 1u << 2,
  kVioStageOrder              = 1u << 3,
  kVioCursorNotTopmost        = 1u << 4,
  kVioSplitMissingSlice       = 1u << 5,
  kVioSplitFlushIncomplete    = 1u << 6,
  kVioUnverifiedDmaCursorRegs = 1u << 7,
  kVioResidualUbwcState       = 1u << 8,
  kVioMultiRectIneligible     = 1u << 9,
  kVioPipeOverflow            = 1u << 10,
};

inline bool dmaCursorRegsVerified()
{
  return cursor::kOpModePeOverrideVerified && cursor::kSwPixExtVerified &&
         cursor::kBlendModeVerified && cursor::kQosLutVerified;
}

inline bool canShareMr(const Assign &a, const Assign &b, MrMode &outMode)
{
  if (a.lm != b.lm || a.ubwc4 || b.ubwc4 || a.yuv || b.yuv) return false;
  if (a.sw != (a.outX1 - a.outX0) || a.sh != (a.outY1 - a.outY0)) return false;
  if (b.sw != (b.outX1 - b.outX0) || b.sh != (b.outY1 - b.outY0)) return false;
  // TIME_MX: vertically disjoint with >= 2-line guard band.
  if (uint32_t(a.outY1) + 2u <= b.outY0 || uint32_t(b.outY1) + 2u <= a.outY0) {
    outMode = kTimeMx;
    return true;
  }
  // PARALLEL: horizontally disjoint within SSPP max line width.
  const uint32_t wa = a.outX1 - a.outX0, wb = b.outX1 - b.outX0;
  if ((a.outX1 <= b.outX0 || b.outX1 <= a.outX0) && wa + wb <= kMaxSsppLineWidth) {
    outMode = kParallel;
    return true;
  }
  return false;
}

// Allocate SM8635 DPU 10.x SSPP pipes across dual-LM (or single-LM) panel topology.
// Under default-OFF multiLayerEnabled=false, only a single content layer (no overlay/cursor) is accepted.
inline bool allocate(const Config &cfg, uint32_t panelW, uint32_t panelH, unsigned mixers,
                     const LayerInput (&layers)[kMaxLayers], Plan &out, Violation *reason = nullptr)
{
  out = {};
  if (reason) *reason = kVioNone;
  if (!panelW || !panelH || mixers < 1u || mixers > kMaxMixers || (panelW % mixers) != 0u) {
    if (reason) *reason = kVioPipeOverflow;
    return false;
  }
  const uint32_t sliceW = panelW / mixers;
  if (sliceW > kMaxSsppLineWidth) {
    if (reason) *reason = kVioPipeOverflow;
    return false;
  }

  unsigned activeCount = 0;
  unsigned contentCount = 0;
  bool hasCursor = false;
  for (unsigned l = 0; l < kMaxLayers; ++l) {
    if (!layers[l].active) continue;
    const Rect &g = layers[l].geom;
    if (!g.sw || !g.sh || !g.dw || !g.dh ||
        g.dx >= panelW || g.dw > panelW - g.dx ||
        g.dy >= panelH || g.dh > panelH - g.dy) {
      if (reason) *reason = kVioSplitMissingSlice;
      return false;
    }
    ++activeCount;
    if (layers[l].kind == LayerKind::cursor) hasCursor = true;
    else ++contentCount;
  }
  if (!activeCount) return true;
  if (!cfg.multiLayerEnabled && (contentCount > 1u || hasCursor)) {
    if (reason) *reason = kVioPipeOverflow;
    return false;
  }
  if (hasCursor && !dmaCursorRegsVerified() && !cfg.allowUnverifiedDmaCursor) {
    if (reason) *reason = kVioUnverifiedDmaCursorRegs;
    return false;
  }

  // Order layers bottom-to-top: primary/video underlay, overlays, cursor strictly topmost.
  unsigned order[kMaxLayers] = {};
  unsigned nOrd = 0;
  for (unsigned pass = 0; pass < 3u; ++pass) {
    for (unsigned l = 0; l < kMaxLayers; ++l) {
      if (!layers[l].active) continue;
      const LayerKind k = layers[l].kind;
      const bool match = (pass == 0u && (k == LayerKind::primary || k == LayerKind::video)) ||
                         (pass == 1u && k == LayerKind::overlay) ||
                         (pass == 2u && k == LayerKind::cursor);
      if (match) order[nOrd++] = l;
    }
  }

  struct Req {
    uint8_t layer, lm, ctlStage;
    bool needVig, mrOk;
    uint16_t sx, sy, sw, sh;
    uint16_t ox0, ox1, oy0, oy1;
    bool ubwc4, yuv;
    LayerKind kind;
    int8_t pipe;
    uint8_t rect;
  };
  Req reqs[kMaxAssign] = {};
  unsigned nReq = 0;
  for (unsigned oi = 0; oi < nOrd; ++oi) {
    const unsigned l = order[oi];
    const LayerInput &in = layers[l];
    const Rect &g = in.geom;
    const unsigned stage = kMinCtlStage + oi;
    if (stage > kMaxCtlStage) {
      if (reason) *reason = kVioStageOutOfRange;
      return false;
    }
    const bool needVig = in.yuv || g.scaled() || (cfg.strictVigForUbwc && in.ubwc4);
    const bool mrOk = cfg.smartDmaEnabled && in.mrEligible && !needVig && !in.ubwc4 && in.kind != LayerKind::cursor;
    const unsigned s0 = g.dx / sliceW;
    const unsigned s1 = (g.dx + g.dw - 1u) / sliceW;
    if (in.kind == LayerKind::cursor && s0 != s1 && !cfg.allowCrossLmCursor) {
      if (reason) *reason = kVioUnverifiedDmaCursorRegs;
      return false;
    }
    if (in.kind == LayerKind::cursor && s0 != s1) out.cursorStraddlesLm = true;
    for (unsigned s = s0; s <= s1; ++s) {
      if (nReq >= kMaxAssign) {
        if (reason) *reason = kVioPipeOverflow;
        return false;
      }
      const uint32_t lx0 = s * sliceW, lx1 = lx0 + sliceW;
      const uint32_t ox0 = g.dx > lx0 ? g.dx : lx0;
      const uint32_t ox1 = (g.dx + g.dw) < lx1 ? (g.dx + g.dw) : lx1;
      const uint32_t dstSpan = ox1 - ox0;
      // For unscaled layers, map exact slice offset; for scaled layers, slice source proportionally.
      const uint32_t sliceSx = g.scaled() ? g.sx + uint32_t((uint64_t(ox0 - g.dx) * g.sw) / g.dw)
                                          : g.sx + (ox0 - g.dx);
      const uint32_t sliceSw = g.scaled() ? (g.sx + uint32_t((uint64_t(ox1 - g.dx) * g.sw) / g.dw) - sliceSx)
                                          : dstSpan;
      reqs[nReq++] = {uint8_t(l), uint8_t(s), uint8_t(stage), needVig, mrOk,
                      uint16_t(sliceSx), uint16_t(g.sy), uint16_t(sliceSw), uint16_t(g.sh),
                      uint16_t(ox0 - lx0), uint16_t(ox1 - lx0), uint16_t(g.dy), uint16_t(g.dy + g.dh),
                      in.ubwc4, in.yuv, in.kind, -1, 0u};
    }
  }

  uint32_t usedPipes = 0;
  if (cfg.reserveExternalDpPipes) {
    for (unsigned p = 0; p < kPipeCount; ++p)
      if (isExternalDpReservedPipe(p)) usedPipes |= (1u << p);
  }
  // Pass 1: ViG-only requirements (YUV, scaled, or strict UBWC4 layers).
  for (unsigned r = 0; r < nReq; ++r) {
    if (!reqs[r].needVig) continue;
    int pick = -1;
    // Prefer ViG[lm] first.
    for (unsigned p = 0; p < kPipeCount; ++p)
      if (kPipes[p].vig && kPipes[p].id == reqs[r].lm && !(usedPipes & (1u << p))) { pick = int(p); break; }
    if (pick < 0) {
      for (unsigned p = 0; p < kPipeCount; ++p)
        if (kPipes[p].vig && !(usedPipes & (1u << p))) { pick = int(p); break; }
    }
    if (pick < 0) {
      if (reason) *reason = kVioPipeOverflow;
      return false;
    }
    reqs[r].pipe = int8_t(pick);
    usedPipes |= (1u << pick);
  }

  // Pass 2: assign cursor strictly to spare non-ViG DMA pipes (matches DpuCursor.h invariant).
  for (unsigned r = 0; r < nReq; ++r) {
    if (reqs[r].pipe >= 0 || reqs[r].kind != LayerKind::cursor) continue;
    int pick = -1;
    for (unsigned p = 0; p < kPipeCount; ++p)
      if (!kPipes[p].vig && !(usedPipes & (1u << p))) { pick = int(p); break; }
    if (pick < 0) {
      if (reason) *reason = kVioPipeOverflow;
      return false;
    }
    reqs[r].pipe = int8_t(pick);
    usedPipes |= (1u << pick);
    out.usesDmaCursor = true;
  }

  // Pass 3: remaining unscaled RGB content layers (prefer local ViG[lm], then DMA).
  for (unsigned r = 0; r < nReq; ++r) {
    if (reqs[r].pipe >= 0) continue;
    int pick = -1;
    for (unsigned p = 0; p < kPipeCount; ++p)
      if (kPipes[p].vig && kPipes[p].id == reqs[r].lm && !(usedPipes & (1u << p))) { pick = int(p); break; }
    if (pick < 0) {
      for (unsigned p = 0; p < kPipeCount; ++p)
        if (!kPipes[p].vig && !(usedPipes & (1u << p))) { pick = int(p); break; }
    }
    if (pick < 0) {
      for (unsigned p = 0; p < kPipeCount; ++p)
        if (!(usedPipes & (1u << p))) { pick = int(p); break; }
    }
    if (pick >= 0) {
      reqs[r].pipe = int8_t(pick);
      usedPipes |= (1u << pick);
    }
  }

  // Pass 4: optional SmartDMA multi-rect folding into REC1 of eligible DMA/ViG pipes.
  for (unsigned r = 0; r < nReq; ++r) {
    if (reqs[r].pipe >= 0) continue;
    if (!reqs[r].mrOk) {
      if (reason) *reason = cfg.smartDmaEnabled ? kVioMultiRectIneligible : kVioPipeOverflow;
      return false;
    }
    Assign cand{};
    cand.lm = reqs[r].lm; cand.sw = reqs[r].sw; cand.sh = reqs[r].sh;
    cand.outX0 = reqs[r].ox0; cand.outX1 = reqs[r].ox1;
    cand.outY0 = reqs[r].oy0; cand.outY1 = reqs[r].oy1;
    cand.ubwc4 = reqs[r].ubwc4; cand.yuv = reqs[r].yuv;
    bool placed = false;
    for (unsigned h = 0; h < nReq && !placed; ++h) {
      if (reqs[h].pipe < 0 || reqs[h].rect != 0u || !reqs[h].mrOk) continue;
      const unsigned p = unsigned(reqs[h].pipe);
      if (out.mrPipeMask & (1u << p)) continue;
      Assign host{};
      host.lm = reqs[h].lm; host.sw = reqs[h].sw; host.sh = reqs[h].sh;
      host.outX0 = reqs[h].ox0; host.outX1 = reqs[h].ox1;
      host.outY0 = reqs[h].oy0; host.outY1 = reqs[h].oy1;
      host.ubwc4 = reqs[h].ubwc4; host.yuv = reqs[h].yuv;
      MrMode mode = kSolo;
      if (canShareMr(host, cand, mode)) {
        reqs[r].pipe = int8_t(p);
        reqs[r].rect = 1u;
        out.mrPipeMask |= (1u << p);
        out.mrMode[p] = mode;
        out.usesMultiRect = true;
        placed = true;
      }
    }
    if (!placed) {
      if (reason) *reason = kVioPipeOverflow;
      return false;
    }
  }

  out.mixers = uint8_t(mixers);
  out.count = uint8_t(nReq);
  out.pipeMask = usedPipes;
  for (unsigned r = 0; r < nReq; ++r) {
    const unsigned p = unsigned(reqs[r].pipe);
    out.fetchActive |= 1u << kPipes[p].activeBit;
    out.lmMask |= 1u << reqs[r].lm;
    out.items[r] = {uint8_t(p), reqs[r].rect, reqs[r].layer, reqs[r].lm, reqs[r].ctlStage,
                    (out.mrPipeMask & (1u << p)) ? out.mrMode[p] : uint8_t(kSolo),
                    reqs[r].sx, reqs[r].sy, reqs[r].sw, reqs[r].sh,
                    reqs[r].ox0, reqs[r].ox1, reqs[r].oy0, reqs[r].oy1,
                    reqs[r].ubwc4, reqs[r].yuv, reqs[r].kind};
  }
  return true;
}

// Encode a pipe's rect-0/rect-1 stage into DPU 10.x CTL_LAYER* registers (inverse of DpuSurvey.h ctlPipeStage()).
inline void encodeCtlPipeStage(CtlRegs &c, unsigned lm, unsigned pipeIdx, unsigned rect, unsigned stage)
{
  if (lm >= kLmCount || pipeIdx >= kPipeCount || rect > 1u || stage > 15u) return;
  const Pipe &p = kPipes[pipeIdx];
  const uint32_t s = stage & 0xfu;
  if (p.vig) {
    if (rect == 0u) {
      if (p.id == 0u) {
        c.layer[lm] = (c.layer[lm] & ~(7u << 0)) | (s & 7u);
        c.layerExt[lm] = (c.layerExt[lm] & ~0x1u) | ((s >> 3) & 1u);
      } else if (p.id == 1u) {
        c.layer[lm] = (c.layer[lm] & ~(7u << 3)) | ((s & 7u) << 3);
        c.layerExt[lm] = (c.layerExt[lm] & ~0x4u) | (((s >> 3) & 1u) << 2);
      }
    } else if (p.id <= 3u) {
      const unsigned sh = 4u * p.id;
      c.layerExt3[lm] = (c.layerExt3[lm] & ~(0xfu << sh)) | (s << sh);
    }
  } else {
    if (rect == 0u) {
      if (p.id == 0u) {
        c.layer[lm] = (c.layer[lm] & ~(7u << 18)) | ((s & 7u) << 18);
        c.layerExt[lm] = (c.layerExt[lm] & ~0x10000u) | (((s >> 3) & 1u) << 16);
      } else if (p.id == 1u) {
        c.layer[lm] = (c.layer[lm] & ~(7u << 21)) | ((s & 7u) << 21);
        c.layerExt[lm] = (c.layerExt[lm] & ~0x40000u) | (((s >> 3) & 1u) << 18);
      } else if (p.id == 2u) {
        c.layerExt2[lm] = (c.layerExt2[lm] & ~0xfu) | s;
      } else if (p.id == 3u) {
        c.layerExt2[lm] = (c.layerExt2[lm] & ~0xf0u) | (s << 4);
      } else if (p.id == 4u) {
        c.layerExt4[lm] = (c.layerExt4[lm] & ~0xfu) | s;
      }
    } else {
      if (p.id == 0u) c.layerExt2[lm] = (c.layerExt2[lm] & ~0xf00u) | (s << 8);
      else if (p.id == 1u) c.layerExt2[lm] = (c.layerExt2[lm] & ~0xf000u) | (s << 12);
      else if (p.id == 2u) c.layerExt2[lm] = (c.layerExt2[lm] & ~0xf0000u) | (s << 16);
      else if (p.id == 3u) c.layerExt2[lm] = (c.layerExt2[lm] & ~0xf00000u) | (s << 20);
      else if (p.id == 4u) c.layerExt4[lm] = (c.layerExt4[lm] & ~0xf00u) | (s << 8);
    }
  }
}

inline uint32_t computeFlushMask(const Plan &plan)
{
  uint32_t mask = 0u;
  if (!plan.count) return mask;
  for (unsigned i = 0; i < plan.count; ++i) {
    mask |= 1u << kPipes[plan.items[i].pipe].flushBit;
    mask |= 1u << kLmFlushBit[plan.items[i].lm];
  }
  mask |= cursor::kCtlFlushSelfBit;
  return mask;
}

inline CtlRegs buildCtlStaging(const Plan &plan)
{
  CtlRegs c{};
  for (unsigned i = 0; i < plan.count; ++i) {
    const Assign &a = plan.items[i];
    encodeCtlPipeStage(c, a.lm, a.pipe, a.rect, a.ctlStage);
  }
  c.fetchActive = plan.fetchActive;
  return c;
}

// Check all SSPP/LM arbitration invariants on a staged plan + CTL registers + flush mask.
inline uint32_t validateArbitration(const Plan &plan, const CtlRegs &ctl, uint32_t flushMask,
                                    bool dmaCursorVerified = dmaCursorRegsVerified())
{
  uint32_t vio = kVioNone;
  bool seen[kPipeCount][2] = {};
  uint32_t expectedFetch = 0;
  uint32_t maxNonCursorStage[kMaxMixers] = {};
  uint32_t minCursorStage[kMaxMixers] = {0xffu, 0xffu};
  uint32_t layerLmMask[kMaxLayers] = {};
  uint32_t expectedFlush = plan.count ? cursor::kCtlFlushSelfBit : 0u;

  for (unsigned i = 0; i < plan.count; ++i) {
    const Assign &a = plan.items[i];
    if (a.pipe >= kPipeCount || a.rect > 1u || a.lm >= kMaxMixers) {
      vio |= kVioPipeOverflow;
      continue;
    }
    if (seen[a.pipe][a.rect]) vio |= kVioDuplicatePipeRect;
    seen[a.pipe][a.rect] = true;
    if (a.ctlStage < kMinCtlStage || a.ctlStage > kMaxCtlStage) vio |= kVioStageOutOfRange;
    if (ctlPipeStage(ctl, a.lm, a.pipe, a.rect) != a.ctlStage) vio |= kVioFetchActiveMismatch;
    if (a.rect == 1u && (a.ubwc4 || a.yuv)) vio |= kVioMultiRectIneligible;
    if (a.kind == LayerKind::cursor && !kPipes[a.pipe].vig && !dmaCursorVerified)
      vio |= kVioUnverifiedDmaCursorRegs;

    if (a.kind == LayerKind::cursor) {
      if (a.ctlStage < minCursorStage[a.lm]) minCursorStage[a.lm] = a.ctlStage;
    } else {
      if (a.ctlStage > maxNonCursorStage[a.lm]) maxNonCursorStage[a.lm] = a.ctlStage;
    }
    if (a.layer < kMaxLayers) layerLmMask[a.layer] |= (1u << a.lm);
    expectedFetch |= 1u << kPipes[a.pipe].activeBit;
    expectedFlush |= 1u << kPipes[a.pipe].flushBit;
    expectedFlush |= 1u << kLmFlushBit[a.lm];
  }

  for (unsigned lm = 0; lm < kMaxMixers; ++lm) {
    if (minCursorStage[lm] != 0xffu && minCursorStage[lm] <= maxNonCursorStage[lm])
      vio |= kVioCursorNotTopmost;
  }
  if (ctl.fetchActive != expectedFetch || plan.fetchActive != expectedFetch)
    vio |= kVioFetchActiveMismatch;
  if ((flushMask & expectedFlush) != expectedFlush)
    vio |= kVioSplitFlushIncomplete;
  return vio;
}

// Residual UBWC4 scrub contract (addresses VIG0/VIG1 static=0xc0000101 vs 0x40000000 mismatch).
struct CleanPipeBaseline {
  uint32_t fetchConfig = kFetchConfigReset;
  uint32_t ubwcStatic = 0u;
  uint32_t src2Addr = 0u;
  uint32_t ystride1 = 0u;
  uint32_t srcXy = 0u;
  uint32_t unpack = cursor::kUnpackBgra;
  uint32_t opMode = 0u;  // bit 0 (BWC_EN) cleared
};

template <class Hw>
inline void scrubPipeToLinear(Hw &hw, uint64_t pipeBase, const CleanPipeBaseline &base = {})
{
  hw.wr(pipeBase + kUbwcStatic, base.ubwcStatic);
  hw.wr(pipeBase + kSrc2Addr, base.src2Addr);
  hw.wr(pipeBase + kYStride1, base.ystride1);
  hw.wr(pipeBase + kSrcXy, base.srcXy);
  hw.wr(pipeBase + kFetchConfig, base.fetchConfig);
  hw.wr(pipeBase + kUnpack, base.unpack);
  hw.wr(pipeBase + kOpMode, base.opMode & ~kOpModeBwcEn);
  hw.wr(pipeBase + kUbwcError, kUbwcErrorClear);
}

// Returns true iff no UBWC4-active or mismatched residual bits remain on the pipe.
inline bool isPipeStateCleanLinear(uint32_t ubwcStatic, uint32_t src2Addr, uint32_t opMode, uint32_t fetchConfig)
{
  if (opMode & kOpModeBwcEn) return false;
  if (src2Addr != 0u) return false;
  // Active UBWC4 frames set HBB bits [20:18] in FETCH_CONFIG and 0x40000000 in UBWC_STATIC.
  if (ubwcStatic == 0x40000000u) return false;
  if (((fetchConfig >> 18) & 0x7u) != 0u) return false;
  return true;
}

// ---------------------------------------------------------------------------------------------------- 3-layer overlay MPO
// Hardware overlay / MPO pipe plan for SM8635 DPU 10.0.1 dual-LM Source-Split panels:
//   - Layer 0 (Primary): VIG0 + VIG1 (supports UBWC 4.0 + linear + QSEED4) at boot CTL stage (e.g. stage 5)
//   - Layer 1 (Overlay): DMA1 (solo / left slice) + optional DMA2 (right slice) at overlayCtlStage (e.g. stage 6, LM blend 4)
//   - Layer 2 (Cursor):  DMA0 (single-pipe Source-Split) at cursorTopCtlStage (e.g. stage 7, LM blend 5) when overlay active,
//                        or cursorPlan.ctlStage (stage 6) when overlay is inactive
//   - External DP:       DMA3 + DMA4 strictly excluded (reserved for PianoDp CTL_1 / LM_2 / LM_3)
struct OverlayPlan {
  bool capable = false;
  bool sourceSplit = false;          // LM1_OP_MODE bit 31 (SPLIT_LEFT_RIGHT)
  unsigned pipeCount = 0;            // 1 or 2 spare internal DMA pipes (DMA1 [+ DMA2])
  unsigned pipe[kMaxOverlayPipes] = {};
  unsigned overlayCtlStage = 6;      // CTL stage for overlay (LM blend stage = overlayCtlStage - 2)
  unsigned cursorTopCtlStage = 7;    // CTL stage for DMA0 cursor while overlay is active (strictly > overlayCtlStage)
  int32_t seamX = int32_t(kPanelWidth / 2u);
  int32_t panelWidth = int32_t(kPanelWidth);
  int32_t panelHeight = int32_t(kPanelHeight);
  cursor::MixerSlot overlayMixer[2]{};    // LM0/LM1 saved blend regs at overlayCtlStage - 2
  cursor::MixerSlot cursorTopMixer[2]{};  // LM0/LM1 saved blend regs at cursorTopCtlStage - 2
  cursor::SavedPipe savedPipe[kMaxOverlayPipes]{};
  uint32_t refFetchConfig = cursor::kDmaFetchConfig;
  uint32_t refQosCtrl = cursor::kDmaQosCtrl;
};

struct OverlayRequestTarget {
  bool active = false;
  bool ubwc4 = false;                // fail-closed rejected on SM8635 DMA-only overlay pipes
  uint32_t base = 0, stride = 0;
  uint32_t blendOp = cursor::kBlendOpPremulAlpha;
  int32_t srcX = 0, srcY = 0, srcW = 0, srcH = 0;
  int32_t dstX = 0, dstY = 0, dstW = 0, dstH = 0;
  bool operator==(const OverlayRequestTarget &o) const
  {
    if (!active && !o.active) return true;
    return active == o.active && ubwc4 == o.ubwc4 && base == o.base && stride == o.stride &&
           blendOp == o.blendOp && srcX == o.srcX && srcY == o.srcY && srcW == o.srcW && srcH == o.srcH &&
           dstX == o.dstX && dstY == o.dstY && dstW == o.dstW && dstH == o.dstH;
  }
};

struct OverlaySlice {
  bool active = false;
  unsigned pipeSlot = 0;             // index into OverlayPlan::pipe[] (0 or 1)
  uint8_t lmMask = 0;                // bit 0 = LM0, bit 1 = LM1
  uint32_t addr = 0, stride = 0;
  uint16_t srcX = 0, srcY = 0, outX = 0, outY = 0, w = 0, h = 0;
  bool operator==(const OverlaySlice &o) const
  {
    if (!active && !o.active) return true;
    return active == o.active && pipeSlot == o.pipeSlot && lmMask == o.lmMask &&
           addr == o.addr && stride == o.stride && srcX == o.srcX && srcY == o.srcY &&
           outX == o.outX && outY == o.outY && w == o.w && h == o.h;
  }
  uint32_t srcSize() const { return (uint32_t(h) << 16) | w; }
  uint32_t srcXy() const { return (uint32_t(srcY) << 16) | srcX; }
  uint32_t outSize() const { return (uint32_t(h) << 16) | w; }
  uint32_t outXy() const { return (uint32_t(outY) << 16) | outX; }
};

struct OverlayTarget {
  bool active = false;
  uint8_t sliceCount = 0;
  uint32_t blendOp = cursor::kBlendOpPremulAlpha;
  OverlaySlice slice[kMaxOverlayPipes]{};
  bool visible() const { return active && sliceCount > 0u; }
  bool sameGeometry(const OverlayTarget &o) const
  {
    if (!active && !o.active) return true;
    if (active != o.active || sliceCount != o.sliceCount) return false;
    for (unsigned i = 0; i < sliceCount; ++i)
      if (!(slice[i] == o.slice[i])) return false;
    return true;
  }
  bool operator==(const OverlayTarget &o) const { return sameGeometry(o) && blendOp == o.blendOp; }
};

// Discover spare non-VIG DMA pipes for SM8635 3-layer overlay MPO (excluding splash, cursor, and external DP DMA3/DMA4).
inline bool overlayCapable(const Survey &s, int ctlIdx, unsigned lmMask, uint32_t splashPipes,
                           const cursor::Plan &cursorPlan, OverlayPlan &out,
                           bool reserveExternalDpPipes = true)
{
  out = OverlayPlan{};
  if (ctlIdx < 0 || unsigned(ctlIdx) >= kCtlCount) return false;
  const CtlRegs &ctl = s.ctls[ctlIdx];
  unsigned lms[kLmCount] = {}, lmCount = 0;
  for (unsigned l = 0; l < kLmCount; ++l)
    if ((lmMask >> l) & 1u) lms[lmCount++] = l;
  if (lmCount != 2u || ctl.layerActive != 0u) return false;

  unsigned lmLeft = lms[0], lmRight = lms[1];
  if ((s.lms[lmLeft].opMode >> 31) != 0 && (s.lms[lmRight].opMode >> 31) == 0) {
    lmLeft = lms[1];
    lmRight = lms[0];
  }
  const LmView lv = viewLm(s.lms[lmLeft]), rv = viewLm(s.lms[lmRight]);
  if (!lv.out.w || !rv.out.w || lv.out.w + rv.out.w != kPanelWidth ||
      lv.out.h != kPanelHeight || rv.out.h != kPanelHeight)
    return false;

  const unsigned pairLm[2] = {lmLeft, lmRight};
  unsigned maxSt = 0;
  for (unsigned idx = 0; idx < 2u; ++idx) {
    const unsigned lm = pairLm[idx];
    for (unsigned pi = 0; pi < kPipeCount; ++pi)
      for (unsigned rec = 0; rec < 2u; ++rec) {
        const unsigned st = ctlPipeStage(ctl, lm, pi, rec);
        if (st > maxSt) maxSt = st;
      }
  }
  const unsigned ovStage = cursorPlan.capable ? cursorPlan.ctlStage : (maxSt >= 2u ? maxSt + 1u : 2u);
  const unsigned curTopStage = ovStage + 1u;
  if (ovStage < kMinCtlStage || curTopStage > kMaxCtlStage) return false;

  unsigned foundCount = 0;
  unsigned foundPipes[kMaxOverlayPipes] = {};
  for (unsigned i = 0; i < kPipeCount && foundCount < kMaxOverlayPipes; ++i) {
    if (kPipes[i].vig || ((splashPipes >> i) & 1u) || viewPipe(s.pipes[i]).configured) continue;
    if (cursorPlan.capable && i == cursorPlan.pipe) continue;
    if (reserveExternalDpPipes && isExternalDpReservedPipe(i)) continue;
    bool staged = false;
    for (unsigned l = 0; l < kLmCount; ++l)
      if (ctlPipeStage(ctl, l, i, 0) || ctlPipeStage(ctl, l, i, 1)) staged = true;
    if (!staged) foundPipes[foundCount++] = i;
  }
  if (!foundCount) return false;

  out.sourceSplit = (s.lms[lmRight].opMode >> 31) != 0;
  out.pipeCount = foundCount;
  for (unsigned i = 0; i < foundCount; ++i) out.pipe[i] = foundPipes[i];
  out.overlayCtlStage = ovStage;
  out.cursorTopCtlStage = curTopStage;
  out.seamX = int32_t(lv.out.w);
  out.panelWidth = int32_t(kPanelWidth);
  out.panelHeight = int32_t(kPanelHeight);
  out.refFetchConfig = cursorPlan.refFetchConfig ? cursorPlan.refFetchConfig : cursor::kDmaFetchConfig;
  out.refQosCtrl = cursorPlan.refQosCtrl ? cursorPlan.refQosCtrl : cursor::kDmaQosCtrl;
  for (unsigned idx = 0; idx < 2u; ++idx) {
    const unsigned lm = pairLm[idx];
    out.overlayMixer[idx].lm = lm;
    out.overlayMixer[idx].savedOp = s.lms[lm].op[ovStage - 2u];
    out.overlayMixer[idx].savedAlpha = s.lms[lm].alpha[ovStage - 2u];
    out.cursorTopMixer[idx].lm = lm;
    out.cursorTopMixer[idx].savedOp = s.lms[lm].op[curTopStage - 2u];
    out.cursorTopMixer[idx].savedAlpha = s.lms[lm].alpha[curTopStage - 2u];
  }
  out.capable = true;
  return true;
}

// Fail-closed geometry & pipe planner for SM8635 DMA overlay MPO.
// Rejects UBWC4 (strictly ViG-only on SM8635), scaling (DMA has no QSEED4), out-of-bounds, and <4px split slivers.
inline OverlayTarget planOverlay(const OverlayPlan &p, const OverlayRequestTarget &req)
{
  OverlayTarget out{};
  if (!p.capable || !p.pipeCount || !req.active || req.ubwc4 || !req.base || !req.stride) return out;
  if (req.srcW <= 0 || req.srcH <= 0 || req.dstW <= 0 || req.dstH <= 0 ||
      req.srcW != req.dstW || req.srcH != req.dstH)
    return out;
  if (req.srcX < 0 || req.srcY < 0 || req.dstX < 0 || req.dstY < 0 ||
      uint64_t(req.srcX) + uint64_t(req.srcW) > UINT16_MAX ||
      uint64_t(req.srcY) + uint64_t(req.srcH) > UINT16_MAX ||
      uint64_t(req.dstX) + uint64_t(req.dstW) > uint64_t(p.panelWidth) ||
      uint64_t(req.dstY) + uint64_t(req.dstH) > uint64_t(p.panelHeight))
    return out;

  const bool crossesSeam = req.dstX < p.seamX && (req.dstX + req.dstW) > p.seamX;
  const bool needDualPipe = crossesSeam && (!p.sourceSplit || req.dstW > p.seamX);
  out.blendOp = req.blendOp;
  if (!needDualPipe) {
    if (req.dstW > p.seamX && !crossesSeam) return out;
    OverlaySlice &s = out.slice[0];
    s.active = true;
    s.pipeSlot = 0;
    if (p.sourceSplit) {
      s.lmMask = 0x3u;
      s.outX = uint16_t(req.dstX);
    } else if (req.dstX >= p.seamX) {
      s.lmMask = 0x2u;
      s.outX = uint16_t(req.dstX - p.seamX);
    } else {
      s.lmMask = 0x1u;
      s.outX = uint16_t(req.dstX);
    }
    s.outY = uint16_t(req.dstY);
    s.addr = req.base;
    s.stride = req.stride;
    s.srcX = uint16_t(req.srcX);
    s.srcY = uint16_t(req.srcY);
    s.w = uint16_t(req.srcW);
    s.h = uint16_t(req.srcH);
    out.sliceCount = 1u;
    out.active = true;
    return out;
  }

  if (p.pipeCount < 2u) return out;
  const uint32_t leftW = uint32_t(p.seamX - req.dstX);
  const uint32_t rightW = uint32_t((req.dstX + req.dstW) - p.seamX);
  if (leftW < kMinOverlaySplitSliver || rightW < kMinOverlaySplitSliver ||
      leftW > uint32_t(p.seamX) || rightW > uint32_t(p.panelWidth - p.seamX))
    return out;

  OverlaySlice &sl = out.slice[0];
  sl.active = true;
  sl.pipeSlot = 0;
  sl.lmMask = p.sourceSplit ? 0x3u : 0x1u;
  sl.addr = req.base;
  sl.stride = req.stride;
  sl.srcX = uint16_t(req.srcX);
  sl.srcY = uint16_t(req.srcY);
  sl.outX = uint16_t(req.dstX);
  sl.outY = uint16_t(req.dstY);
  sl.w = uint16_t(leftW);
  sl.h = uint16_t(req.srcH);

  OverlaySlice &sr = out.slice[1];
  sr.active = true;
  sr.pipeSlot = 1;
  sr.lmMask = p.sourceSplit ? 0x3u : 0x2u;
  sr.addr = req.base;
  sr.stride = req.stride;
  sr.srcX = uint16_t(uint32_t(req.srcX) + leftW);
  sr.srcY = uint16_t(req.srcY);
  sr.outX = p.sourceSplit ? uint16_t(p.seamX) : 0u;
  sr.outY = uint16_t(req.dstY);
  sr.w = uint16_t(rightW);
  sr.h = uint16_t(req.srcH);

  out.sliceCount = 2u;
  out.active = true;
  return out;
}

inline uint32_t overlayStageFlushMask(const OverlayPlan &p)
{
  if (!p.capable || !p.pipeCount) return 0u;
  uint32_t mask = (1u << kLmFlushBit[p.overlayMixer[0].lm]) |
                  (1u << kLmFlushBit[p.overlayMixer[1].lm]) |
                  cursor::kCtlFlushSelfBit;
  for (unsigned i = 0; i < p.pipeCount; ++i)
    mask |= 1u << kPipes[p.pipe[i]].flushBit;
  return mask;
}

template <class Hw>
inline void startOverlayPipe(Hw &hw, uint64_t pb, const OverlayPlan &p)
{
  hw.wr(pb + kSrc1Addr, 0u);
  hw.wr(pb + kSrc2Addr, 0u);
  hw.wr(pb + kSrc3Addr, 0u);
  hw.wr(pb + kYStride1, 0u);
  hw.wr(pb + kUbwcStatic, 0u);
  hw.wr(pb + kMultirect, 0u);
  hw.wr(pb + kConstColor, 0u);
  hw.wr(pb + kUbwcError, kUbwcErrorClear);
  static_assert(cursor::kQosLutVerified, "DMA QoS LUT must be verified against SM8635 DPU 10.0.1");
  for (unsigned j = 0; j < 5u; ++j) hw.wr(pb + cursor::kQosOffsets[j], cursor::kDmaQosLut[j]);
  hw.wr(pb + kFetchConfig, p.refFetchConfig);
  hw.wr(pb + kQosCtrl, p.refQosCtrl);
  hw.wr(pb + kSrcFormat, cursor::kFormatBgra);
  hw.wr(pb + kUnpack, cursor::kUnpackBgra);
  hw.wr(pb + kOpMode, cursor::kOpModePeOverrideBit);
  for (unsigned c = 0; c < 3u; ++c) {
    hw.wr(pb + cursor::kPixExtOffsets[c], cursor::kSwPixExtUnscaledZero[c]);
    hw.wr(pb + cursor::kPixExtOffsets[c] + 4u, cursor::kSwPixExtUnscaledZero[c]);
  }
}

// Program or restore the SM8635 overlay DMA pipe(s) and LM blend stage.
// Caller owns writing CTL_FLUSH once after both overlay and cursor staging finish.
// When `!prevValid || rewriteCtl` (e.g. after invalidateCleanEpochs() on a 60<->120 Hz switch
// or panel wake), always rewrite active pipe(s)/CTL/LM and unstage any unused/inactive overlay
// pipe(s) (`DMA1`/`DMA2`) so ghost DMA fetches and stage-6 CTL collisions cannot occur.
template <class Hw>
inline void programOverlay(Hw &hw, uint64_t ctlBase, const OverlayPlan &p,
                           uint32_t (&ctlLayer)[2], uint32_t (&ctlLayerExt)[2],
                           uint32_t (&ctlLayerExt2)[2], uint32_t (&ctlLayerExt4)[2],
                           uint32_t &ctlFetchActive, OverlayTarget &prev, bool prevValid,
                           const OverlayTarget &next, bool rewriteCtl, bool forceRestore,
                           uint32_t &flushMaskOut)
{
  if (!p.capable || !p.pipeCount) return;
  const uint32_t ovStOff = lmStage(p.overlayCtlStage - 2u);
  const uint32_t topStOff = lmStage(p.cursorTopCtlStage - 2u);
  const bool wasActive = prevValid && prev.visible();
  const bool forceUnclean = !prevValid || rewriteCtl;

  if (forceRestore) {
    for (unsigned slot = 0; slot < p.pipeCount; ++slot) {
      const Pipe &pipe = kPipes[p.pipe[slot]];
      cursor::restorePipeRegs(hw, kMdp + pipe.base, p.savedPipe[slot], /*restoreQos=*/true, /*restorePixExt=*/true);
      ctlFetchActive &= ~(1u << pipe.activeBit);
      for (unsigned idx = 0; idx < 2u; ++idx) {
        cursor::setCtlDmaStage(ctlLayer[idx], ctlLayerExt[idx], ctlLayerExt2[idx], ctlLayerExt4[idx], pipe.id, 0u);
      }
    }
    for (unsigned idx = 0; idx < 2u; ++idx) {
      const auto &om = p.overlayMixer[idx];
      const auto &tm = p.cursorTopMixer[idx];
      const uint64_t lmBase = kMdp + kLmBase + kLmStride * om.lm;
      hw.wr(lmBase + ovStOff + kLmConstAlpha, om.savedAlpha);
      hw.wr(lmBase + ovStOff + kLmBlendOp, om.savedOp);
      hw.wr(lmBase + topStOff + kLmConstAlpha, tm.savedAlpha);
      hw.wr(lmBase + topStOff + kLmBlendOp, tm.savedOp);
      hw.wr(ctlBase + kCtlLayerBase + 4u * om.lm, ctlLayer[idx]);
      hw.wr(ctlBase + kCtlLayerExtBase + 4u * om.lm, ctlLayerExt[idx]);
      hw.wr(ctlBase + kCtlLayerExt2Base + 4u * om.lm, ctlLayerExt2[idx]);
      hw.wr(ctlBase + kCtlLayerExt4Base + 4u * om.lm, ctlLayerExt4[idx]);
    }
    hw.wr(ctlBase + kCtlFetchActive, ctlFetchActive);
    flushMaskOut |= overlayStageFlushMask(p);
    prev = OverlayTarget{};
    return;
  }

  if (next.visible()) {
    bool prevUsed[kMaxOverlayPipes] = {};
    bool nextUsed[kMaxOverlayPipes] = {};
    uint8_t prevLm[kMaxOverlayPipes] = {};
    uint8_t nextLm[kMaxOverlayPipes] = {};
    const OverlaySlice *prevBySlot[kMaxOverlayPipes] = {};
    const OverlaySlice *nextBySlot[kMaxOverlayPipes] = {};
    if (wasActive) {
      for (unsigned i = 0; i < prev.sliceCount; ++i) {
        const unsigned sl = prev.slice[i].pipeSlot;
        if (sl < p.pipeCount) {
          prevUsed[sl] = true;
          prevLm[sl] = prev.slice[i].lmMask;
          prevBySlot[sl] = &prev.slice[i];
        }
      }
    }
    for (unsigned i = 0; i < next.sliceCount; ++i) {
      const unsigned sl = next.slice[i].pipeSlot;
      if (sl < p.pipeCount) {
        nextUsed[sl] = true;
        nextLm[sl] = next.slice[i].lmMask;
        nextBySlot[sl] = &next.slice[i];
      }
    }
    bool stageChanged = !wasActive || forceUnclean;
    for (unsigned slot = 0; slot < p.pipeCount; ++slot) {
      if (prevUsed[slot] != nextUsed[slot] || prevLm[slot] != nextLm[slot]) stageChanged = true;
    }

    for (unsigned slot = 0; slot < p.pipeCount; ++slot) {
      const Pipe &pipe = kPipes[p.pipe[slot]];
      const uint64_t pb = kMdp + pipe.base;
      if (nextUsed[slot]) {
        const OverlaySlice &ns = *nextBySlot[slot];
        const OverlaySlice *ps = prevBySlot[slot];
        const bool start = !prevUsed[slot] || forceUnclean;
        if (start) startOverlayPipe(hw, pb, p);
        if (start || !ps || ps->addr != ns.addr) hw.wr(pb + kSrc0Addr, ns.addr);
        if (start || !ps || ps->stride != ns.stride) hw.wr(pb + kYStride0, ns.stride & 0xffffu);
        if (start || !ps || ps->srcSize() != ns.srcSize()) {
          const uint32_t reqSize = ns.srcSize();
          hw.wr(pb + kSrcSize, reqSize);
          for (unsigned c = 0; c < 3u; ++c) hw.wr(pb + cursor::kPixExtOffsets[c] + 8u, reqSize);
        }
        if (start || !ps || ps->srcXy() != ns.srcXy()) hw.wr(pb + kSrcXy, ns.srcXy());
        if (start || !ps || ps->outSize() != ns.outSize()) hw.wr(pb + kOutSize, ns.outSize());
        if (start || !ps || ps->outXy() != ns.outXy()) hw.wr(pb + kOutXy, ns.outXy());
        if (start || !ps || !(*ps == ns)) flushMaskOut |= 1u << pipe.flushBit;
        if (stageChanged) {
          for (unsigned idx = 0; idx < 2u; ++idx) {
            const unsigned st = ((ns.lmMask >> idx) & 1u) ? p.overlayCtlStage : 0u;
            cursor::setCtlDmaStage(ctlLayer[idx], ctlLayerExt[idx], ctlLayerExt2[idx], ctlLayerExt4[idx], pipe.id, st);
          }
          ctlFetchActive |= 1u << pipe.activeBit;
        }
      } else if (prevUsed[slot] || forceUnclean) {
        cursor::restorePipeRegs(hw, pb, p.savedPipe[slot], /*restoreQos=*/true, /*restorePixExt=*/true);
        for (unsigned idx = 0; idx < 2u; ++idx) {
          cursor::setCtlDmaStage(ctlLayer[idx], ctlLayerExt[idx], ctlLayerExt2[idx], ctlLayerExt4[idx], pipe.id, 0u);
        }
        ctlFetchActive &= ~(1u << pipe.activeBit);
        flushMaskOut |= 1u << pipe.flushBit;
      }
    }

    if (stageChanged || prev.blendOp != next.blendOp) {
      for (unsigned idx = 0; idx < 2u; ++idx) {
        const auto &om = p.overlayMixer[idx];
        const uint64_t lmBase = kMdp + kLmBase + kLmStride * om.lm;
        hw.wr(lmBase + ovStOff + kLmConstAlpha, cursor::kConstAlphaPlaceholder);
        hw.wr(lmBase + ovStOff + kLmBlendOp, next.blendOp);
        flushMaskOut |= 1u << kLmFlushBit[om.lm];
      }
    }
    if (stageChanged) {
      for (unsigned idx = 0; idx < 2u; ++idx) {
        const unsigned lm = p.overlayMixer[idx].lm;
        hw.wr(ctlBase + kCtlLayerBase + 4u * lm, ctlLayer[idx]);
        hw.wr(ctlBase + kCtlLayerExtBase + 4u * lm, ctlLayerExt[idx]);
        hw.wr(ctlBase + kCtlLayerExt2Base + 4u * lm, ctlLayerExt2[idx]);
        hw.wr(ctlBase + kCtlLayerExt4Base + 4u * lm, ctlLayerExt4[idx]);
      }
      hw.wr(ctlBase + kCtlFetchActive, ctlFetchActive);
      flushMaskOut |= cursor::kCtlFlushSelfBit;
    }
    prev = next;
    return;
  }

  if (wasActive || forceUnclean) {
    for (unsigned slot = 0; slot < p.pipeCount; ++slot) {
      const Pipe &pipe = kPipes[p.pipe[slot]];
      bool used = forceUnclean;
      if (!used) {
        for (unsigned i = 0; i < prev.sliceCount; ++i)
          if (prev.slice[i].pipeSlot == slot) used = true;
      }
      if (used) {
        cursor::restorePipeRegs(hw, kMdp + pipe.base, p.savedPipe[slot], /*restoreQos=*/true, /*restorePixExt=*/true);
        flushMaskOut |= 1u << pipe.flushBit;
      }
      for (unsigned idx = 0; idx < 2u; ++idx) {
        cursor::setCtlDmaStage(ctlLayer[idx], ctlLayerExt[idx], ctlLayerExt2[idx], ctlLayerExt4[idx], pipe.id, 0u);
      }
      ctlFetchActive &= ~(1u << pipe.activeBit);
    }
    for (unsigned idx = 0; idx < 2u; ++idx) {
      const auto &om = p.overlayMixer[idx];
      const uint64_t lmBase = kMdp + kLmBase + kLmStride * om.lm;
      hw.wr(lmBase + ovStOff + kLmConstAlpha, om.savedAlpha);
      hw.wr(lmBase + ovStOff + kLmBlendOp, om.savedOp);
      hw.wr(ctlBase + kCtlLayerBase + 4u * om.lm, ctlLayer[idx]);
      hw.wr(ctlBase + kCtlLayerExtBase + 4u * om.lm, ctlLayerExt[idx]);
      hw.wr(ctlBase + kCtlLayerExt2Base + 4u * om.lm, ctlLayerExt2[idx]);
      hw.wr(ctlBase + kCtlLayerExt4Base + 4u * om.lm, ctlLayerExt4[idx]);
      flushMaskOut |= 1u << kLmFlushBit[om.lm];
    }
    hw.wr(ctlBase + kCtlFetchActive, ctlFetchActive);
    flushMaskOut |= cursor::kCtlFlushSelfBit;
    prev = OverlayTarget{};
  }
}

template <class Hw, class Report>
inline unsigned verifyOverlayRegs(Hw &hw, const OverlayPlan &p, Report &&report)
{
  if (!p.capable) return 0u;
  unsigned mismatches = 0u;
  for (unsigned slot = 0; slot < p.pipeCount; ++slot) {
    const Pipe &pipe = kPipes[p.pipe[slot]];
    mismatches += cursor::verifyPipeRegs(hw, kMdp + pipe.base, pipe.name, p.savedPipe[slot],
                                         /*checkQos=*/true, /*checkPixExt=*/true, report);
  }
  const uint32_t ovStOff = lmStage(p.overlayCtlStage - 2u);
  const uint32_t topStOff = lmStage(p.cursorTopCtlStage - 2u);
  for (unsigned idx = 0; idx < 2u; ++idx) {
    const auto &om = p.overlayMixer[idx];
    const auto &tm = p.cursorTopMixer[idx];
    const uint64_t lmBase = kMdp + kLmBase + kLmStride * om.lm;
    auto chk = [&](const char *field, uint32_t off, uint32_t expected) {
      const uint32_t actual = hw.rd(lmBase + off);
      if (actual != expected) {
        ++mismatches;
        report("LM_OVERLAY", field, off, expected, actual);
      }
    };
    chk("ov_blend_op", ovStOff + kLmBlendOp, om.savedOp);
    chk("ov_const_alpha", ovStOff + kLmConstAlpha, om.savedAlpha);
    chk("cur_top_blend_op", topStOff + kLmBlendOp, tm.savedOp);
    chk("cur_top_const_alpha", topStOff + kLmConstAlpha, tm.savedAlpha);
  }
  return mismatches;
}

}  // namespace compose
}  // namespace pianodpu
