// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Streamlined AVC (Baseline/Main/Extended/High up to 8K) admission and Annex-B normalization.
// Firmware parses and validates stream syntax; host reads only dimensions, crop, color, DPB, and picture type.
#pragma once
#include <stdint.h>
#include <string.h>
#include "PianoVideoNal.h"

namespace pianovideo { namespace avc {

constexpr uint32_t MaxAu = nal::MaxAu, MaxParameter = nal::MaxParameter;
using Bits = nal::Bits;

inline void skipScalingList(Bits &b, unsigned size) {
  int lastScale = 8, nextScale = 8;
  for (unsigned j = 0; j < size && b.good; ++j) {
    if (nextScale != 0) {
      const int delta = b.se();
      nextScale = (lastScale + delta + 256) & 255;
    }
    lastScale = (nextScale == 0) ? lastScale : nextScale;
  }
}

inline bool ebsp(const uint8_t *p, uint32_t n) {
  if (!p || n < 2 || (p[0] & 0x80)) return false;
  unsigned zeros = 0;
  for (uint32_t i = 1; i < n; ++i) {
    if (zeros >= 2) {
      if (p[i] < 3) return false;
      if (p[i] == 3) {
        if (i + 1 == n || p[i + 1] > 3) return false;
        zeros = 0;
        continue;
      }
    }
    zeros = p[i] ? 0 : zeros + 1;
  }
  return true;
}

struct Sps {
  uint32_t id = 0, profile = 0, level = 0, constraints = 0, refs = 0, pocType = 0, frameBits = 0, pocBits = 0;
  uint32_t width = 0, height = 0, codedWidth = 0, codedHeight = 0;
  uint32_t cropLeft = 0, cropRight = 0, cropTop = 0, cropBottom = 0;
  uint32_t maxReorder = 0, maxDpb = 0, color = nal::Unspecified;
  bool seqScaling = false;
  bool samePicture(const Sps &o) const {
    return codedWidth == o.codedWidth && codedHeight == o.codedHeight &&
           cropLeft == o.cropLeft && cropRight == o.cropRight &&
           cropTop == o.cropTop && cropBottom == o.cropBottom;
  }
};

struct Pps { uint32_t id = 0, spsId = 0; bool bottomPoc = false, entropy = false; };

inline void skipHrd(Bits &b) {
  const uint32_t cpb = b.ue();
  b.skip(8u);
  for (uint32_t i = 0; b.good && i <= cpb && i <= 32u; ++i) { b.ue(); b.ue(); b.skip(1u); }
  b.skip(20u);
}

inline void parseVui(Bits &b, Sps &s) {
  if (b.read(1u) && b.read(8u) == 255u) b.skip(32u); // aspect_ratio_info
  if (b.read(1u)) b.skip(1u);                        // overscan_info
  if (b.read(1u)) s.color = nal::signal(b);          // video_signal_type
  if (b.read(1u)) { b.ue(); b.ue(); }                // chroma_loc_info
  if (b.read(1u)) b.skip(65u);                       // timing_info
  const bool nalHrd = b.read(1u) != 0;
  if (nalHrd) skipHrd(b);
  const bool vclHrd = b.read(1u) != 0;
  if (vclHrd) skipHrd(b);
  if (nalHrd || vclHrd) b.skip(1u);                  // low_delay_hrd_flag
  b.skip(1u);                                        // pic_struct_present_flag
  if (!b.read(1u)) return;                           // bitstream_restriction_flag
  b.skip(1u); b.ue(); b.ue(); b.ue(); b.ue();
  const uint32_t reorder = b.ue();
  const uint32_t held = b.ue();
  if (b.good && held <= 16u && reorder <= 16u) {
    s.maxReorder = reorder;
    s.maxDpb = held >= s.refs ? held : s.refs;
  }
}

inline bool sps(const uint8_t *p, uint32_t n, Sps &s) {
  if (!p || n < 4 || n > MaxParameter || (p[0] & 0x80u) || (p[0] & 31u) != 7u) return false;
  Bits b{p + 1, n - 1};
  s = Sps{};
  s.profile = b.read(8u); s.constraints = b.read(8u); s.level = b.read(8u); s.id = b.ue();
  if ((s.profile != 66u && s.profile != 77u && s.profile != 88u && s.profile != 100u) || s.id > 31u) return false;
  if (s.profile == 100u) {
    if (b.ue() != 1u || b.ue() != 0u || b.ue() != 0u) return false; // 4:2:0, 8-bit only
    b.skip(1u); // qpprime_y_zero_transform_bypass_flag
    s.seqScaling = b.read(1u) != 0;
    if (s.seqScaling) {
      for (unsigned i = 0; i < 8u; ++i)
        if (b.read(1u)) skipScalingList(b, i < 6u ? 16u : 64u);
    }
  }
  const uint32_t frameM4 = b.ue();
  s.pocType = b.ue();
  if (!b.good || frameM4 > 12u || s.pocType > 2u) return false;
  s.frameBits = frameM4 + 4u;
  if (s.pocType == 0u) {
    const uint32_t pocM4 = b.ue();
    if (!b.good || pocM4 > 12u) return false;
    s.pocBits = pocM4 + 4u;
  } else if (s.pocType == 1u) {
    b.skip(1u); b.se(); b.se();
    const uint32_t cnt = b.ue();
    if (cnt > 255u) return false;
    for (uint32_t i = 0; b.good && i < cnt; ++i) b.se();
  }
  s.refs = b.ue();
  if (s.refs > 16u) return false;
  b.skip(1u); // gaps_in_frame_num_value_allowed_flag
  const uint32_t mbWm1 = b.ue(), mbHm1 = b.ue();
  if (!b.read(1u)) return false; // frame_mbs_only_flag == 1 (progressive frames only)
  b.skip(1u); // direct_8x8_inference_flag
  if (!b.good || mbWm1 >= 7680u / 16u || mbHm1 >= 7680u / 16u) return false;
  s.codedWidth = (mbWm1 + 1u) * 16u;
  s.codedHeight = (mbHm1 + 1u) * 16u;
  if (s.codedWidth < 64u || s.codedHeight < 64u ||
      uint64_t(s.codedWidth) * uint64_t(s.codedHeight) > 138240ull * 256ull) return false;
  uint64_t cl = 0, cr = 0, ct = 0, cb = 0;
  if (b.read(1u)) { // frame_cropping_flag
    cl = b.ue(); cr = b.ue(); ct = b.ue(); cb = b.ue();
  }
  if (!b.good || (cl + cr) * 2ull >= s.codedWidth || (ct + cb) * 2ull >= s.codedHeight) return false;
  s.cropLeft = uint32_t(cl * 2ull); s.cropRight = uint32_t(cr * 2ull);
  s.cropTop = uint32_t(ct * 2ull); s.cropBottom = uint32_t(cb * 2ull);
  s.width = s.codedWidth - s.cropLeft - s.cropRight;
  s.height = s.codedHeight - s.cropTop - s.cropBottom;
  if (s.width < 64u || s.width > 7680u || s.height < 64u || s.height > 7680u ||
      uint64_t(s.width) * uint64_t(s.height) > 138240ull * 256ull || (s.width & 1u) || (s.height & 1u)) return false;
  s.maxReorder = s.pocType == 2u ? 0u : s.refs;
  s.maxDpb = s.refs;
  if (b.read(1u)) parseVui(b, s);
  return true;
}

struct Config {
  static constexpr unsigned kMaxParamNals = 16u;
  static constexpr uint32_t kParamBlobBytes = 4096u;
  uint8_t sps[MaxParameter] = {}, pps[MaxParameter] = {};
  uint32_t spsBytes = 0, ppsBytes = 0;
  uint8_t paramBlob[kParamBlobBytes] = {};
  uint16_t paramOff[kMaxParamNals] = {}, paramLen[kMaxParamNals] = {};
  uint8_t paramType[kMaxParamNals] = {};
  uint32_t paramBlobUsed = 0;
  uint16_t paramCount = 0;
  Sps s;
  Pps p;
  uint32_t pocType = 0;

  uint32_t hfiProfile() const { return s.profile == 100u ? 4u : s.profile == 77u ? 2u : 0u; }
  uint32_t hfiLevel() const {
    if (!s.level) return 15u; // Level 5.1 fallback when unspecified
    switch (s.level) {
      case 10: return 0; case 11: return (s.constraints & 0x10u) ? 1u : 2u; case 12: return 3; case 13: return 4;
      case 20: return 5; case 21: return 6; case 22: return 7;
      case 30: return 8; case 31: return 9; case 32: return 10;
      case 40: return 11; case 41: return 12; case 42: return 13;
      case 50: return 14; case 51: return 15; case 52: return 16;
      case 60: return 17; case 61: return 18; case 62: return 19;
      default: return 19u;
    }
  }
  bool valid() const { return spsBytes && ppsBytes; }
  bool same(const Config &v) const {
    if (!valid() || !v.valid() || spsBytes != v.spsBytes || ppsBytes != v.ppsBytes ||
        memcmp(sps, v.sps, spsBytes) || memcmp(pps, v.pps, ppsBytes)) return false;
    if (paramCount != v.paramCount || paramBlobUsed != v.paramBlobUsed) return false;
    return !paramBlobUsed || !memcmp(paramBlob, v.paramBlob, paramBlobUsed);
  }
  bool hasParam(uint8_t kind, const uint8_t *nalUnit, uint32_t len) const {
    if (kind == 7u && len == spsBytes && !memcmp(nalUnit, sps, len)) return true;
    if (kind == 8u && len == ppsBytes && !memcmp(nalUnit, pps, len)) return true;
    for (unsigned i = 0; i < paramCount; ++i) {
      if (paramType[i] == kind && paramLen[i] == len && !memcmp(nalUnit, paramBlob + paramOff[i], len))
        return true;
    }
    return false;
  }
  uint32_t parameterBytes() const {
    if (paramCount > 0u) {
      uint32_t sum = 0;
      for (unsigned i = 0; i < paramCount; ++i) sum += 4u + uint32_t(paramLen[i]);
      return sum;
    }
    return 8u + spsBytes + ppsBytes;
  }
};

// ISO/IEC 14496-15 5.3.3.1: parse every SPS (verifying shared picture dimensions) and pass all SPS/PPS as-is.
inline bool config(const uint8_t *p, uint32_t n, Config &c) {
  memset(&c, 0, sizeof c);
  c.s.color = nal::Unspecified;
  if (!p || n < 11u || p[0] != 1u || (p[4] & 3u) != 3u) return false;
  const unsigned numSps = p[5] & 0x1fu;
  if (!numSps) return false;
  uint32_t at = 6u;
  auto pushParam = [&](uint8_t kind, const uint8_t *unit, uint32_t len) -> bool {
    if (c.paramCount >= Config::kMaxParamNals || len > Config::kParamBlobBytes - c.paramBlobUsed) return false;
    const unsigned slot = c.paramCount++;
    c.paramType[slot] = kind;
    c.paramOff[slot] = uint16_t(c.paramBlobUsed);
    c.paramLen[slot] = uint16_t(len);
    memcpy(c.paramBlob + c.paramBlobUsed, unit, len);
    c.paramBlobUsed += len;
    return true;
  };
  for (unsigned i = 0; i < numSps; ++i) {
    if (n - at < 2u) return false;
    const uint32_t len = nal::be16(p + at);
    at += 2u;
    if (!len || len > MaxParameter || len > n - at) return false;
    Sps parsed;
    if (!sps(p + at, len, parsed)) return false;
    if (i == 0u) {
      c.s = parsed;
      memcpy(c.sps, p + at, len);
      c.spsBytes = len;
    } else if (!parsed.samePicture(c.s)) {
      return false;
    }
    if (!pushParam(7u, p + at, len)) return false;
    at += len;
  }
  if (n - at < 1u) return false;
  const unsigned numPps = p[at++];
  if (!numPps) return false;
  for (unsigned i = 0; i < numPps; ++i) {
    if (n - at < 2u) return false;
    const uint32_t len = nal::be16(p + at);
    at += 2u;
    if (!len || len > MaxParameter || len > n - at || (p[at] & 0x80u)) return false;
    if (i == 0u) {
      memcpy(c.pps, p + at, len);
      c.ppsBytes = len;
    }
    if (!pushParam(8u, p + at, len)) return false;
    at += len;
  }
  c.pocType = c.s.pocType;
  return c.spsBytes && c.ppsBytes;
}

struct Picture {
  uint32_t firstMb = 0, type = 0, pps = 0, frame = 0, poc = 0, id = 0;
  int32_t deltaPoc = 0;
  bool idr = false, reference = false;
  bool same(const Picture &p) const {
    return type == p.type && pps == p.pps && frame == p.frame && poc == p.poc && id == p.id &&
           deltaPoc == p.deltaPoc && idr == p.idr && reference == p.reference;
  }
};

// Streamlined AU inspection: verify framing and classify the first VCL slice (1 or 5); firmware judges slice syntax.
inline bool accessUnit(const uint8_t *p, uint32_t n, const Config &c, Picture *picture = nullptr) {
  if (!p || !c.valid() || n < 5u || n > MaxAu - c.parameterBytes()) return false;
  bool have = false, bad = false;
  Picture first;
  const bool whole = nal::each(p, n, 4u, [&](const uint8_t *unit, uint32_t) {
    if (unit[0] & 0x80u) { bad = true; return; }
    const uint32_t kind = unit[0] & 31u;
    if (!have && (kind == 1u || kind == 5u)) {
      first.idr = (kind == 5u);
      first.reference = (unit[0] & 0x60u) != 0;
      first.type = first.idr ? 2u : 0u;
      have = true;
    }
  });
  if (!whole || bad || !have) return false;
  if (picture) *picture = first;
  return true;
}

inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap, const Config &c, bool prepend) {
  if (!out || !accessUnit(p, n, c)) return 0;
  const uint32_t prefix = prepend ? c.parameterBytes() : 0u;
  if (n > cap || prefix > cap - n || prefix + n > MaxAu) return 0;
  uint32_t at = 0;
  const uint8_t start[4] = {0, 0, 0, 1};
  if (prepend) {
    if (c.paramCount > 0u) {
      for (unsigned i = 0; i < c.paramCount; ++i) {
        memcpy(out + at, start, 4);
        memcpy(out + at + 4, c.paramBlob + c.paramOff[i], c.paramLen[i]);
        at += c.paramLen[i] + 4u;
      }
    } else {
      memcpy(out, start, 4); memcpy(out + 4, c.sps, c.spsBytes);
      at = c.spsBytes + 4u;
      memcpy(out + at, start, 4); memcpy(out + at + 4, c.pps, c.ppsBytes);
      at += c.ppsBytes + 4u;
    }
  }
  const bool whole = nal::each(p, n, 4u, [&](const uint8_t *unit, uint32_t len) {
    memcpy(out + at, start, 4);
    memcpy(out + at + 4, unit, len);
    at += len + 4u;
  });
  return whole ? at : 0u;
}

inline bool normalized(const uint8_t *p, uint32_t n, const Config &c, Picture *picture = nullptr) {
  if (!p || !c.valid() || n < 5u || n > MaxAu) return false;
  bool have = false, bad = false;
  Picture first;
  const bool whole = nal::eachAnnexB(p, n, [&](const uint8_t *unit, uint32_t) {
    if (unit[0] & 0x80u) { bad = true; return; }
    const uint32_t kind = unit[0] & 31u;
    if (!have && (kind == 1u || kind == 5u)) {
      first.idr = (kind == 5u);
      first.reference = (unit[0] & 0x60u) != 0;
      first.type = first.idr ? 2u : 0u;
      have = true;
    }
  });
  if (!whole || bad || !have) return false;
  if (picture) *picture = first;
  return true;
}

} }
