// SPDX-License-Identifier: BSD-2-Clause-Patent
// Video decode control policy, VP9 status gating, and clean software-decode fallback arbitration.
#pragma once
#include <stdint.h>
#include "VideoGeometry.h"

namespace pianovideo {
namespace controls {

enum class Vp9Mode : uint8_t {
  DisabledFallbackSw = 0, // Cleanly return kUnsupported so VideoToolbox falls back to SW VP9
  EnabledBringup = 1,     // Default 1 (piano-video-vp9=0 disables and falls back to SW VP9)
};

enum class Verdict : uint8_t {
  Admit = 0,
  DisabledByControl,
  Vp9FallbackSw,
  UnsupportedCodec,
  UnsupportedResolution,
  UnsupportedBitDepth,
  ProtectedContent,
  Exceeds12GbBudget,
  OverMultiSessionBudget,
};

inline const char *verdictName(Verdict v)
{
  switch (v) {
  case Verdict::Admit: return "admit";
  case Verdict::DisabledByControl: return "disabled-by-control";
  case Verdict::Vp9FallbackSw: return "vp9-fallback-sw";
  case Verdict::UnsupportedCodec: return "unsupported-codec";
  case Verdict::UnsupportedResolution: return "unsupported-resolution";
  case Verdict::UnsupportedBitDepth: return "unsupported-bitdepth";
  case Verdict::ProtectedContent: return "protected-content";
  case Verdict::Exceeds12GbBudget: return "exceeds-12gb-budget";
  case Verdict::OverMultiSessionBudget: return "over-multisession-budget";
  }
  return "unknown";
}

struct DecodeControls {
  bool allowAvc = true;
  bool allowHevc = true;
  bool allowHevc10Bit = true;
  bool allowAv1 = true;
  bool allowAv110Bit = true;
  bool allowEncode = true;
  Vp9Mode vp9Mode = Vp9Mode::DisabledFallbackSw;
  bool allowDirectOutput = true;
  bool enableTiming = true;
  bool enableCadence = true;
  uint32_t maxDim = 4096u;
  uint64_t maxArea = geometry::kMaxCodedArea;
  uint32_t maxWiredBytes = geometry::kMuyuSessionHardCapBytes; // 512 MiB hard limit for <=4K on 12 GB muyu
  uint32_t maxDim8K = geometry::kMaxCodedWidth8K;
  uint64_t maxArea8K = geometry::kMaxCodedArea8K;
  uint32_t maxWiredBytes8K = geometry::kMuyu8KSessionHardCapBytes; // 1280 MiB hard limit for 8K AVC/HEVC
  uint32_t cancelTimeoutMs = 250u;
};

// Never let a planning-only 8K buffer layout advertise 8K hardware support.
constexpr DecodeControls muyuNativeControls() {
  DecodeControls ctl{};
  ctl.maxDim8K = ctl.maxDim;
  ctl.maxArea8K = ctl.maxArea;
  return ctl;
}

struct AdmissionQuery {
  session::Codec codec = session::Codec::Avc;
  uint32_t width = 320u;
  uint32_t height = 240u;
  unsigned bitDepth = 8u;
  unsigned requestedN = 8u;
  bool isProtected = false;
  bool directOutput = true;
};

struct AdmissionResult {
  Verdict verdict = Verdict::UnsupportedCodec;
  int vtStatus = -12910; // kUnsupported
  geometry::Plan geom;
};

inline AdmissionResult evaluate(const DecodeControls &ctl, const AdmissionQuery &q)
{
  AdmissionResult r;
  if (q.isProtected) {
    r.verdict = Verdict::ProtectedContent;
    r.vtStatus = -12910;
    return r;
  }
  if (q.codec == session::Codec::Vp9) {
    if (ctl.vp9Mode == Vp9Mode::DisabledFallbackSw) {
      r.verdict = Verdict::Vp9FallbackSw;
      r.vtStatus = -12910;
      return r;
    }
  } else if (q.codec == session::Codec::Avc) {
    if (!ctl.allowAvc) {
      r.verdict = Verdict::DisabledByControl;
      r.vtStatus = -12910;
      return r;
    }
  } else if (q.codec == session::Codec::Hevc) {
    if (!ctl.allowHevc) {
      r.verdict = Verdict::DisabledByControl;
      r.vtStatus = -12910;
      return r;
    }
  } else if (q.codec == session::Codec::Av1) {
    if (!ctl.allowAv1) {
      r.verdict = Verdict::DisabledByControl;
      r.vtStatus = -12910;
      return r;
    }
  } else {
    r.verdict = Verdict::UnsupportedCodec;
    r.vtStatus = -12910;
    return r;
  }

  const unsigned bd = q.bitDepth ? q.bitDepth : 8u;
  if (bd != 8u && bd != 10u) {
    r.verdict = Verdict::UnsupportedBitDepth;
    r.vtStatus = -12910;
    return r;
  }
  if (q.codec == session::Codec::Hevc && bd == 10u && !ctl.allowHevc10Bit) {
    r.verdict = Verdict::UnsupportedBitDepth;
    r.vtStatus = -12910;
    return r;
  }
  if (q.codec == session::Codec::Av1 && bd == 10u && !ctl.allowAv110Bit) {
    r.verdict = Verdict::UnsupportedBitDepth;
    r.vtStatus = -12910;
    return r;
  }
  if (q.codec == session::Codec::Avc && bd != 8u) {
    r.verdict = Verdict::UnsupportedBitDepth;
    r.vtStatus = -12910;
    return r;
  }
  const bool allow8KCodec = session::codecSupports8K(q.codec);
  const uint32_t effMaxDim = allow8KCodec
      ? (ctl.maxDim < 4096u ? ctl.maxDim : ctl.maxDim8K)
      : ctl.maxDim;
  const uint64_t effMaxArea = allow8KCodec
      ? (ctl.maxArea < geometry::kMaxCodedArea ? ctl.maxArea : ctl.maxArea8K)
      : ctl.maxArea;
  if (q.width < 64u || q.height < 64u || q.width > effMaxDim || q.height > effMaxDim ||
      uint64_t(q.width) * uint64_t(q.height) > effMaxArea || (q.width & 1u) || (q.height & 1u)) {
    r.verdict = Verdict::UnsupportedResolution;
    r.vtStatus = -12910;
    return r;
  }

  const uint32_t cw = geometry::codedWidth(q.codec, q.width);
  const uint32_t ch = geometry::codedHeight(q.codec, q.height);
  const bool is8K = uint64_t(cw) * uint64_t(ch) > geometry::kMaxCodedArea;
  const bool is4K = uint64_t(cw) * uint64_t(ch) > 1920ull * 1088ull;
  const bool useDirect = ctl.allowDirectOutput && q.directOutput;
  const uint32_t defaultCap = is8K
      ? (useDirect ? geometry::kMuyu8KDirectSessionCapBytes : geometry::kMuyu8KSessionHardCapBytes)
      : (useDirect ? geometry::kMuyuDirectSessionCapBytes : geometry::kMuyuSessionHardCapBytes);
  const uint32_t ctlMaxWired = is8K ? ctl.maxWiredBytes8K : ctl.maxWiredBytes;
  const uint32_t cap = (ctlMaxWired && ctlMaxWired < defaultCap) ? ctlMaxWired : defaultCap;

  geometry::Spec sp;
  sp.codec = q.codec;
  sp.width = q.width;
  sp.height = q.height;
  sp.bitDepth = bd;
  sp.requestedN = q.requestedN ? q.requestedN : (is8K ? 8u : (is4K ? (bd == 10u ? 12u : 16u) : 16u));
  sp.directOutput = useDirect;
  sp.budgetBytes = cap;
  r.geom = geometry::compute(sp);
  if (!r.geom.valid) {
    r.verdict = Verdict::Exceeds12GbBudget;
    r.vtStatus = -12910;
    return r;
  }

  r.verdict = Verdict::Admit;
  r.vtStatus = 0;
  return r;
}

}  // namespace controls
}  // namespace pianovideo
