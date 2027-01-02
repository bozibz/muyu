// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Streamlined HEVC (Main / Main 10 / Main Still Picture, 8/10-bit up to 8K) admission and Annex-B normalization.
// Skips non-base spatial video enhancement layers (H.265 8.1.1) and supports HandleCraAsBlaFlag (H.265 8.1.3).
#pragma once
#include <stdint.h>
#include <string.h>
#include "PianoVideoNal.h"

namespace pianovideo { namespace hevc {

constexpr uint32_t MaxAu = nal::MaxAu, MaxParameter = nal::MaxParameter;
constexpr uint32_t Vps = 32u, SpsType = 33u, Pps = 34u, Cra = 21u, BlaWithLeading = 16u;

inline uint32_t type(const uint8_t *unit) { return (unit[0] >> 1) & 0x3fu; }
// Base layer only (nuh_layer_id == 0, forbidden_zero_bit == 0): drops enhancement layers such as spatial video's second eye.
inline bool base(const uint8_t *unit, uint32_t n) {
  return n >= 2u && !(unit[0] & 0x80u) && !(unit[0] & 1u) && !(unit[1] >> 3);
}

struct Sps {
  uint32_t id = 0, profile = 0, tier = 0, level = 0, bitDepth = 8;
  uint32_t width = 0, height = 0, codedWidth = 0, codedHeight = 0;
  uint32_t cropLeft = 0, cropRight = 0, cropTop = 0, cropBottom = 0;
  uint32_t maxDpb = 0, maxReorder = 0, color = nal::Unspecified;
  bool samePicture(const Sps &o) const {
    return codedWidth == o.codedWidth && codedHeight == o.codedHeight &&
           cropLeft == o.cropLeft && cropRight == o.cropRight &&
           cropTop == o.cropTop && cropBottom == o.cropBottom;
  }
};

// Best-effort VUI colour parser: skips coding tools, scaling lists, PCM, and short/long-term RPS.
inline void parseColour(nal::Bits &b, uint32_t pocBits, Sps &s) {
  for (unsigned i = 0; i < 6u; ++i) b.ue(); // block & transform sizes
  if (b.read(1u) && b.read(1u)) {
    for (unsigned size = 0; size < 4u; ++size) {
      for (unsigned matrix = 0; matrix < 6u; matrix += (size == 3u ? 3u : 1u)) {
        if (!b.read(1u)) { b.ue(); continue; }
        if (size > 1u) b.se();
        for (unsigned i = 0; b.good && i < (size ? 64u : 16u); ++i) b.se();
      }
    }
  }
  b.skip(2u); // amp, sao
  if (b.read(1u)) { b.skip(8u); b.ue(); b.ue(); b.skip(1u); } // PCM
  const uint32_t sets = b.ue();
  uint32_t pictures = 0;
  for (uint32_t i = 0; b.good && i < sets && i < 64u; ++i) {
    uint32_t kept = 0;
    if (i && b.read(1u)) {
      b.skip(1u); b.ue();
      for (uint32_t j = 0; b.good && j <= pictures; ++j)
        if (b.read(1u) || b.read(1u)) ++kept;
    } else {
      const uint32_t before = b.ue(), after = b.ue();
      if (before > 16u || after > 16u) return;
      kept = before + after;
      for (uint32_t j = 0; b.good && j < kept; ++j) { b.ue(); b.skip(1u); }
    }
    pictures = kept;
  }
  if (b.read(1u)) {
    const uint32_t count = b.ue();
    for (uint32_t i = 0; b.good && i < count && i < 32u; ++i) b.skip(pocBits + 1u);
  }
  b.skip(2u); // temporal_mvp, strong_intra_smoothing
  if (!b.read(1u)) return; // vui_parameters_present_flag
  if (b.read(1u) && b.read(8u) == 255u) b.skip(32u); // aspect_ratio
  if (b.read(1u)) b.skip(1u); // overscan
  if (b.read(1u)) s.color = nal::signal(b);
}

inline bool parseSps(const uint8_t *p, uint32_t n, Sps &s) {
  if (!p || n < 6u || n > MaxParameter || !base(p, n) || type(p) != SpsType) return false;
  nal::Bits b{p + 2, n - 2};
  s = Sps{};
  b.skip(4u); // sps_video_parameter_set_id
  const unsigned maxSub = b.read(3u);
  b.skip(1u); // sps_temporal_id_nesting_flag
  if (!b.good || maxSub > 7u) return false;

  // profile_tier_level(1, maxSub)
  const uint32_t pSpace = b.read(2u);
  s.tier = b.read(1u);
  s.profile = b.read(5u);
  const uint32_t compat = b.read(32u);
  b.skip(48u); // general_constraint_indicator_flags
  s.level = b.read(8u);
  if (pSpace != 0u) return false;
  for (uint32_t prof = 1u; prof <= 3u && (!s.profile || s.profile > 3u); ++prof)
    if ((compat >> (31u - prof)) & 1u) s.profile = prof;
  if (!s.profile || s.profile > 3u) return false; // Main (1), Main 10 (2), Main Still Picture (3)

  const uint32_t subPresent = maxSub ? b.read(16u) : 0u;
  for (unsigned i = 0; i < maxSub; ++i) {
    if ((subPresent >> (15u - 2u * i)) & 1u) b.skip(88u);
    if ((subPresent >> (14u - 2u * i)) & 1u) b.skip(8u);
  }

  s.id = b.ue();
  if (s.id > 15u || b.ue() != 1u) return false; // chroma_format_idc == 1 (4:2:0)
  s.codedWidth = b.ue();
  s.codedHeight = b.ue();
  if (s.codedWidth < 64u || s.codedWidth > 7680u || s.codedHeight < 64u || s.codedHeight > 7680u ||
      uint64_t(s.codedWidth) * uint64_t(s.codedHeight) > 138240ull * 256ull) return false;
  if ((s.codedWidth & 1u) || (s.codedHeight & 1u)) return false;
  uint64_t cl = 0, cr = 0, ct = 0, cb = 0;
  if (b.read(1u)) { // conformance_window_flag
    cl = b.ue(); cr = b.ue(); ct = b.ue(); cb = b.ue();
  }
  if (!b.good || (cl + cr) * 2ull >= s.codedWidth || (ct + cb) * 2ull >= s.codedHeight) return false;
  s.cropLeft = uint32_t(cl * 2ull);
  s.cropRight = uint32_t(cr * 2ull);
  s.cropTop = uint32_t(ct * 2ull);
  s.cropBottom = uint32_t(cb * 2ull);
  s.width = s.codedWidth - s.cropLeft - s.cropRight;
  s.height = s.codedHeight - s.cropTop - s.cropBottom;
  if (s.width < 64u || s.width > 7680u || s.height < 64u || s.height > 7680u ||
      uint64_t(s.width) * uint64_t(s.height) > 138240ull * 256ull || (s.width & 1u) || (s.height & 1u)) return false;
  const uint32_t bitLm8 = b.ue(), bitCm8 = b.ue();
  if (!b.good || (bitLm8 != 0u && bitLm8 != 2u) || bitCm8 != bitLm8) return false;
  s.bitDepth = bitLm8 + 8u;
  if (b.moreRbspData()) {
    const uint32_t pocM4 = b.ue();
    const uint32_t pocBits = (b.good && pocM4 <= 12u) ? (pocM4 + 4u) : 0u;
    if (pocBits && b.moreRbspData()) {
      const bool subOrd = b.read(1u) != 0;
      uint32_t maxDpbM1 = 0, maxReorder = 0;
      for (unsigned i = subOrd ? 0u : maxSub; i <= maxSub && b.good; ++i) {
        maxDpbM1 = b.ue();
        maxReorder = b.ue();
        (void)b.ue();
      }
      if (b.good && maxDpbM1 <= 15u && maxReorder <= maxDpbM1) {
        s.maxDpb = maxDpbM1 + 1u;
        s.maxReorder = maxReorder;
      }
      if (b.good && b.moreRbspData()) parseColour(b, pocBits, s);
    }
  }
  return true;
}

struct Picture {
  uint8_t nalType = 0;
  bool irap = false;
  bool idr = false;
  bool cra = false;
  bool bla = false;
  bool rasl = false;
  bool radl = false;
  bool trail = false;
  bool firstSlice = false;
  bool hasVps = false;
  bool hasSps = false;
  bool hasPps = false;
  bool hasAllParams() const { return hasSps && hasPps; }
};

struct Config {
  static constexpr unsigned kMaxParamNals = 16u;
  static constexpr uint32_t kParamBlobBytes = 4096u;
  uint8_t vps[MaxParameter] = {}, sps[MaxParameter] = {}, pps[MaxParameter] = {};
  uint32_t vpsBytes = 0, spsBytes = 0, ppsBytes = 0;
  uint8_t paramBlob[kParamBlobBytes] = {};
  uint16_t paramOff[kMaxParamNals] = {}, paramLen[kMaxParamNals] = {};
  uint8_t paramType[kMaxParamNals] = {};
  uint32_t paramBlobUsed = 0;
  uint16_t paramCount = 0, vpsCount = 0, spsCount = 0, ppsCount = 0;
  uint8_t lengthSize = 4;
  Sps s;

  // Qualcomm HFI HEVC profile enum (Linux V4L2_MPEG_VIDEO_HEVC_PROFILE_*): 0=Main, 1=MainStillPic, 2=Main10.
  uint32_t hfiProfile() const {
    return (s.profile == 2u || s.bitDepth == 10u) ? 2u : (s.profile == 3u ? 1u : 0u);
  }
  uint32_t hfiTier() const { return s.tier ? 1u : 0u; }
  uint32_t hfiLevel() const {
    switch (s.level) {
      case 30: return 0; case 60: return 1; case 63: return 2;
      case 90: return 3; case 93: return 4;
      case 120: return 5; case 123: return 6;
      case 150: return 7; case 153: return 8; case 156: return 9;
      case 180: return 10; case 183: return 11; case 186: return 12;
      default: return 8u; // Level 5.1 fallback when unspecified
    }
  }
  bool valid() const { return spsBytes && ppsBytes; }
  bool same(const Config &v) const {
    if (!valid() || !v.valid() || vpsBytes != v.vpsBytes || spsBytes != v.spsBytes || ppsBytes != v.ppsBytes)
      return false;
    if ((vpsBytes && memcmp(vps, v.vps, vpsBytes)) || memcmp(sps, v.sps, spsBytes) || memcmp(pps, v.pps, ppsBytes))
      return false;
    if (paramCount != v.paramCount || paramBlobUsed != v.paramBlobUsed) return false;
    return !paramBlobUsed || !memcmp(paramBlob, v.paramBlob, paramBlobUsed);
  }
  uint32_t parameterBytes() const {
    if (paramCount > 0u) {
      uint32_t sum = 0;
      for (unsigned i = 0; i < paramCount; ++i) sum += 4u + uint32_t(paramLen[i]);
      return sum;
    }
    return (vpsBytes ? 4u + vpsBytes : 0u) + 4u + spsBytes + 4u + ppsBytes;
  }
};

// ISO/IEC 14496-15 8.3.3.1: parse base-layer VPS/SPS/PPS and trust SPS for profile/depth/dimensions.
inline bool config(const uint8_t *p, uint32_t n, Config &c) {
  memset(&c, 0, sizeof c);
  c.lengthSize = 4u;
  c.s.color = nal::Unspecified;
  if (!p || n < 23u || p[0] != 1u) return false;
  c.lengthSize = uint8_t((p[21] & 3u) + 1u);
  if (c.lengthSize != 2u && c.lengthSize != 4u) return false;
  const unsigned arrays = p[22];
  auto collectKind = [&](unsigned wantKind) -> bool {
    uint32_t at = 23u;
    for (unsigned a = 0; a < arrays; ++a) {
      if (n - at < 3u) return false;
      const unsigned nalType = p[at] & 0x3fu;
      const unsigned count = nal::be16(p + at + 1);
      at += 3u;
      for (unsigned i = 0; i < count; ++i) {
        if (n - at < 2u) return false;
        const uint32_t len = nal::be16(p + at);
        at += 2u;
        if (!len || len > n - at) return false;
        if (nalType == wantKind && base(p + at, len)) {
          if (len > MaxParameter) return false;
          if (wantKind == SpsType) {
            Sps parsed;
            if (!parseSps(p + at, len, parsed)) return false;
            if (c.spsCount == 0u) {
              c.s = parsed;
              memcpy(c.sps, p + at, len);
              c.spsBytes = len;
            } else if (!parsed.samePicture(c.s) || parsed.bitDepth != c.s.bitDepth) {
              return false;
            }
            ++c.spsCount;
          } else if (wantKind == Vps) {
            ++c.vpsCount;
            if (!c.vpsBytes) { memcpy(c.vps, p + at, len); c.vpsBytes = len; }
          } else if (wantKind == Pps) {
            ++c.ppsCount;
            if (!c.ppsBytes) { memcpy(c.pps, p + at, len); c.ppsBytes = len; }
          }
          if (c.paramCount >= Config::kMaxParamNals || len > Config::kParamBlobBytes - c.paramBlobUsed) return false;
          const unsigned slot = c.paramCount++;
          c.paramType[slot] = uint8_t(wantKind);
          c.paramOff[slot] = uint16_t(c.paramBlobUsed);
          c.paramLen[slot] = uint16_t(len);
          memcpy(c.paramBlob + c.paramBlobUsed, p + at, len);
          c.paramBlobUsed += len;
        }
        at += len;
      }
    }
    return true;
  };
  // Collect in VPS -> SPS -> PPS order so prepended Annex-B parameter sets always lead with VPS.
  if (!collectKind(Vps) || !collectKind(SpsType) || !collectKind(Pps)) return false;
  return c.spsBytes && c.ppsBytes;
}

inline void classifyNal(unsigned kind, Picture &pic) {
  if (kind <= 31u) {
    if (!pic.nalType) pic.nalType = uint8_t(kind);
    if (kind <= 5u) pic.trail = true;
    else if (kind == 6u || kind == 7u) pic.radl = true;
    else if (kind == 8u || kind == 9u) pic.rasl = true;
    else if (kind >= 16u && kind <= 18u) { pic.irap = true; pic.bla = true; }
    else if (kind == 19u || kind == 20u) { pic.irap = true; pic.idr = true; }
    else if (kind == 21u) { pic.irap = true; pic.cra = true; }
  } else if (kind == Vps) {
    pic.hasVps = true;
  } else if (kind == SpsType) {
    pic.hasSps = true;
  } else if (kind == Pps) {
    pic.hasPps = true;
  }
}

inline uint32_t readNalLen(const uint8_t *p, uint8_t lengthSize) {
  return nal::readLen(p, lengthSize);
}

inline bool accessUnit(const uint8_t *p, uint32_t n, const Config &c, Picture *picture = nullptr) {
  const uint8_t ls = (c.lengthSize == 2u) ? 2u : 4u;
  if (!p || !c.valid() || n < ls + 2u || n > MaxAu - c.parameterBytes()) return false;
  bool haveSlice = false, bad = false;
  Picture pic;
  const bool whole = nal::each(p, n, ls, [&](const uint8_t *unit, uint32_t len) {
    if (len < 2u || (unit[0] & 0x80u)) { bad = true; return; }
    if (!base(unit, len)) return; // drop enhancement-layer NALs (H.265 8.1.1)
    const unsigned kind = type(unit);
    if (kind <= 9u || (kind >= 16u && kind <= 21u)) {
      if (len < 3u) { bad = true; return; }
      if (!haveSlice) pic.firstSlice = (unit[2] & 0x80u) != 0;
      haveSlice = true;
      classifyNal(kind, pic);
    } else if (kind <= 63u) {
      classifyNal(kind, pic);
    }
  });
  if (!whole || bad || !haveSlice) return false;
  if (picture) *picture = pic;
  return true;
}

// HandleCraAsBlaFlag (H.265 8.1.3): rewrite CRA (21) NAL header byte 0 to BLA_W_LP (16) in Annex-B output.
inline void craAsBla(const uint8_t *p, uint32_t n, uint8_t *out, uint8_t lengthSize = 4u) {
  const uint8_t ls = (lengthSize == 2u) ? 2u : 4u;
  uint32_t at = 0;
  (void)nal::each(p, n, ls, [&](const uint8_t *unit, uint32_t len) {
    if (!base(unit, len)) return;
    if (type(unit) == Cra) out[at + 4] = uint8_t((unit[0] & 0x81u) | (BlaWithLeading << 1));
    at += 4u + len;
  });
}

inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap,
                          const Config &c, bool prepend, bool restart = false) {
  Picture pic;
  if (!out || !accessUnit(p, n, c, &pic)) return 0;
  const uint8_t ls = (c.lengthSize == 2u) ? 2u : 4u;
  const bool needPrepend = prepend && !pic.hasAllParams();
  const uint32_t prefix = needPrepend ? c.parameterBytes() : 0u;
  uint32_t at = 0;
  const uint8_t start[4] = {0, 0, 0, 1};
  auto emit = [&](const uint8_t *src, uint32_t len, bool rewriteCra) -> bool {
    if (4u + len > cap - at || at + 4u + len > MaxAu) return false;
    memcpy(out + at, start, 4);
    memcpy(out + at + 4, src, len);
    if (rewriteCra && type(src) == Cra)
      out[at + 4] = uint8_t((src[0] & 0x81u) | (BlaWithLeading << 1));
    at += 4u + len;
    return true;
  };
  if (needPrepend) {
    if (c.paramCount > 0u) {
      for (unsigned i = 0; i < c.paramCount; ++i)
        if (!emit(c.paramBlob + c.paramOff[i], c.paramLen[i], false)) return 0;
    } else {
      if (c.vpsBytes && !emit(c.vps, c.vpsBytes, false)) return 0;
      if (!emit(c.sps, c.spsBytes, false)) return 0;
      if (!emit(c.pps, c.ppsBytes, false)) return 0;
    }
  }
  (void)prefix;
  bool ok = true;
  const bool whole = nal::each(p, n, ls, [&](const uint8_t *unit, uint32_t len) {
    if (!ok || !base(unit, len)) return;
    if (!emit(unit, len, restart)) ok = false;
  });
  return (whole && ok) ? at : 0u;
}

inline bool normalized(const uint8_t *p, uint32_t n, const Config &c, Picture *picture = nullptr) {
  if (!p || !c.valid() || n < 6u || n > MaxAu) return false;
  bool haveSlice = false, bad = false;
  Picture pic;
  const bool whole = nal::eachAnnexB(p, n, [&](const uint8_t *unit, uint32_t len) {
    if (len < 2u || (unit[0] & 0x80u)) { bad = true; return; }
    if (!base(unit, len)) return;
    const unsigned kind = type(unit);
    if (kind <= 9u || (kind >= 16u && kind <= 21u)) {
      if (len < 3u) { bad = true; return; }
      if (!haveSlice) pic.firstSlice = (unit[2] & 0x80u) != 0;
      haveSlice = true;
      classifyNal(kind, pic);
    } else if (kind <= 63u) {
      classifyNal(kind, pic);
    }
  });
  if (!whole || bad || !haveSlice) return false;
  if (picture) *picture = pic;
  return true;
}

} }
