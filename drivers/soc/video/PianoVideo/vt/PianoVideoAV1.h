// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Bounded AV1 (Main 8-bit & Main10 10-bit up to 4K) admission and OBU stream normalization.
#pragma once
#include <stdint.h>
#include <string.h>

namespace pianovideo { namespace av1 {

constexpr uint32_t MaxAu = 6u << 20, MaxSeqHdr = 256;

// Raw MSB-first bit reader (AV1 OBUs have no RBSP emulation-prevention bytes).
struct Bits {
  const uint8_t *p; uint32_t n, byte = 0, bit = 0; bool good = true;
  uint32_t read(unsigned count) {
    if (count > 32) { good = false; return 0; }
    uint32_t v = 0;
    for (unsigned i = 0; i < count; ++i) {
      if (byte >= n) { good = false; return 0; }
      v = (v << 1) | ((p[byte] >> (7 - bit)) & 1u);
      if (++bit == 8) { ++byte; bit = 0; }
    }
    return v;
  }
  uint32_t uvlc() {
    unsigned lz = 0;
    while (good && !read(1)) if (++lz >= 32) { good = false; return 0; }
    if (!good) return 0;
    return lz ? ((1u << lz) - 1u + read(lz)) : 0u;
  }
};

inline bool leb128(const uint8_t *p, uint32_t n, uint32_t &at, uint32_t &val) {
  val = 0;
  for (unsigned i = 0; i < 8; ++i) {
    if (at >= n) return false;
    const uint8_t b = p[at++];
    val |= uint32_t(b & 0x7fu) << (i * 7u);
    if (!(b & 0x80u)) return true;
  }
  return false;
}

struct Obu {
  uint8_t type = 0;
  uint32_t headerBytes = 0, payloadBytes = 0, totalBytes = 0;
  const uint8_t *payload = nullptr;
};

inline bool nextObu(const uint8_t *p, uint32_t n, uint32_t &at, Obu &o) {
  if (at >= n) return false;
  const uint8_t h = p[at++];
  if (h & 0x80u) return false; // obu_forbidden_bit must be 0
  o.type = (h >> 3) & 0x0fu;
  const bool hasExt = (h & 0x04u) != 0;
  const bool hasSize = (h & 0x02u) != 0;
  if (!hasSize) return false; // section 5 / ISO BMFF requires obu_has_size_field=1
  if (hasExt) {
    if (at >= n) return false;
    ++at;
  }
  const uint32_t start = at;
  if (!leb128(p, n, at, o.payloadBytes) || o.payloadBytes > n - at) return false;
  o.headerBytes = (at - start) + 1u + unsigned(hasExt);
  o.payload = p + at;
  at += o.payloadBytes;
  o.totalBytes = o.headerBytes + o.payloadBytes;
  return true;
}

struct SeqHdr {
  uint32_t profile = 0, level = 0, tier = 0, width = 0, height = 0, bitDepth = 8;
  bool superres = false, hasColorConfig = false, mono = false, superblock128 = false, reduced = false;
};

inline bool parseSeqHdr(const uint8_t *payload, uint32_t n, SeqHdr &s) {
  Bits b{payload, n};
  s = SeqHdr{};
  s.profile = b.read(3);
  if (s.profile != 0) return false; // Profile 0 covers Main 8-bit and Main10 10-bit 4:2:0
  const bool stillPicture = b.read(1) != 0;
  const bool reduced = b.read(1) != 0;
  s.reduced = reduced;
  if (reduced) {
    if (!stillPicture) return false; // AV1 5.5.1: reduced_still_picture_header requires still_picture=1
    s.level = b.read(5);
  } else {
    const bool timing = b.read(1) != 0;
    bool decoderModel = false;
    uint32_t delayBits = 0;
    if (timing) {
      b.read(32); b.read(32); // num_units_in_display_tick, time_scale
      if (b.read(1)) b.uvlc(); // equal_picture_interval -> num_ticks_per_picture_minus_1
      decoderModel = b.read(1) != 0;
      if (decoderModel) {
        delayBits = b.read(5) + 1u; // buffer_delay_length_minus_1
        b.read(32); // num_units_in_decoding_tick
        b.read(5);  // buffer_removal_time_length_minus_1
        b.read(5);  // frame_presentation_time_length_minus_1
      }
    }
    const unsigned initDisplay = b.read(1);
    const unsigned opsMinus1 = b.read(5);
    if (!b.good || opsMinus1 > 31) return false;
    for (unsigned i = 0; i <= opsMinus1 && b.good; ++i) {
      b.read(12); // operating_point_idc
      const uint32_t lvl = b.read(5);
      const uint32_t tier = (lvl > 7u) ? b.read(1) : 0u;
      if (i == 0) { s.level = lvl; s.tier = tier; }
      if (decoderModel && b.read(1)) {
        b.read(delayBits);
        b.read(delayBits);
        b.read(1);
      }
      if (initDisplay && b.read(1)) b.read(4);
    }
  }
  const unsigned wBits = b.read(4) + 1u, hBits = b.read(4) + 1u;
  s.width = b.read(wBits) + 1u;
  s.height = b.read(hBits) + 1u;
  if (!b.good || s.width < 64 || s.width > 4096 || s.height < 64 || s.height > 4096 ||
      uint64_t(s.width) * uint64_t(s.height) > 4096ull * 2176ull || (s.width & 1) || (s.height & 1))
    return false;

  // Optional tail parse to color_config() so real bitstreams validate bitDepth/mono
  // while minimal synthetic headers ending after dimensions remain accepted.
  const bool frameIdPresent = reduced ? false : (b.read(1) != 0);
  if (frameIdPresent) {
    b.read(4); // delta_frame_id_length_minus_2
    b.read(3); // additional_frame_id_length_minus_1
  }
  s.superblock128 = b.read(1) != 0;
  b.read(1); // enable_filter_intra
  b.read(1); // enable_intra_edge_filter
  if (!reduced) {
    b.read(1); // enable_interintra_compound
    b.read(1); // enable_masked_compound
    b.read(1); // enable_warped_motion
    b.read(1); // enable_dual_filter
    const bool orderHint = b.read(1) != 0;
    if (orderHint) {
      b.read(1); // enable_jnt_comp
      b.read(1); // enable_ref_frame_mvs
    }
    const bool chooseScreen = b.read(1) != 0;
    const uint32_t forceScreen = chooseScreen ? 2u : b.read(1);
    if (forceScreen > 0u) {
      if (!b.read(1)) b.read(1); // seq_choose_integer_mv / seq_force_integer_mv
    }
    if (orderHint) b.read(3); // order_hint_bits_minus_1
  }
  s.superres = b.read(1) != 0; // enable_superres
  b.read(1); // enable_cdef
  b.read(1); // enable_restoration
  const bool highBd = b.read(1) != 0;
  const bool mono = b.read(1) != 0;
  if (b.good) {
    s.hasColorConfig = true;
    s.bitDepth = highBd ? 10u : 8u;
    s.mono = mono;
  }
  if (s.hasColorConfig && s.mono) return false;
  return true;
}

struct Picture {
  bool keyframe = false;
  bool hasSeqHdr = false;
  bool showFrame = true;
};

struct Config {
  uint8_t seqHdr[MaxSeqHdr] = {};
  uint32_t seqHdrBytes = 0;
  uint32_t width = 0, height = 0, profile = 0, level = 0, tier = 0, bitDepth = 8;
  bool reducedStill = false;
  bool valid() const { return width >= 64 && height >= 64 && profile == 0 && (bitDepth == 8 || bitDepth == 10); }
  bool same(const Config &v) const {
    return valid() && v.valid() && width == v.width && height == v.height && profile == v.profile &&
      level == v.level && tier == v.tier && bitDepth == v.bitDepth && reducedStill == v.reducedStill &&
      seqHdrBytes == v.seqHdrBytes && (!seqHdrBytes || !memcmp(seqHdr, v.seqHdr, seqHdrBytes));
  }
  uint32_t hfiProfile() const { return profile; }
  uint32_t hfiLevel() const { return (level == 31u) ? 13u : level; }
  uint32_t hfiTier() const { return tier; }
};

inline bool config(const uint8_t *p, uint32_t n, uint32_t w, uint32_t h, Config &c) {
  memset(&c, 0, sizeof c);
  if (!p || n < 4 || p[0] != 0x81u) return false; // marker=1, version=1
  c.profile = (p[1] >> 5) & 7u;
  c.level = p[1] & 0x1fu;
  c.tier = (p[2] >> 7) & 1u;
  const bool highBd = (p[2] & 0x40u) != 0, twelve = (p[2] & 0x20u) != 0, mono = (p[2] & 0x10u) != 0;
  const bool subX = (p[2] & 0x08u) != 0, subY = (p[2] & 0x04u) != 0;
  if (c.profile != 0 || twelve || mono || !subX || !subY || (c.level > 23 && c.level != 31u)) return false;
  c.bitDepth = highBd ? 10u : 8u;
  c.width = w;
  c.height = h;
  uint32_t at = 4;
  while (at < n) {
    Obu o;
    const uint32_t start = at;
    if (!nextObu(p, n, at, o)) return false;
    if (o.type == 1) {
      if (c.seqHdrBytes) return false; // reject duplicate SeqHdr
      SeqHdr sh;
      if (!parseSeqHdr(o.payload, o.payloadBytes, sh)) return false;
      if (sh.width != w || sh.height != h) return false;
      if (sh.hasColorConfig && sh.bitDepth != c.bitDepth) return false;
      if (at - start > MaxSeqHdr) return false;
      memcpy(c.seqHdr, p + start, at - start);
      c.seqHdrBytes = at - start;
      c.reducedStill = sh.reduced;
    }
  }
  return c.width >= 64 && c.width <= 4096 && c.height >= 64 && c.height <= 4096 &&
         uint64_t(c.width) * uint64_t(c.height) <= 4096ull * 2176ull && !(c.width & 1) && !(c.height & 1);
}

inline bool accessUnit(const uint8_t *p, uint32_t n, const Config &c, Picture *picture = nullptr) {
  if (!p || !c.valid() || n < 2 || n > MaxAu - c.seqHdrBytes) return false;
  uint32_t at = 0, count = 0;
  bool haveFrame = false, key = false, hasSeq = false, show = false, reduced = c.reducedStill;
  const uint8_t *firstSeq = nullptr;
  uint32_t firstSeqBytes = 0;
  while (at < n) {
    if (++count > 256) return false;
    Obu o;
    const uint32_t obuStart = at;
    if (!nextObu(p, n, at, o)) return false;
    if (o.type == 1) {
      if (hasSeq) {
        // AV1 §7.5 allows byte-identical repeated SeqHdr OBUs within a single temporal unit.
        if (at - obuStart != firstSeqBytes || memcmp(p + obuStart, firstSeq, firstSeqBytes) != 0)
          return false;
        continue;
      }
      SeqHdr sh;
      if (!parseSeqHdr(o.payload, o.payloadBytes, sh) || sh.width != c.width || sh.height != c.height) return false;
      if (sh.hasColorConfig && sh.bitDepth != c.bitDepth) return false;
      hasSeq = true;
      reduced = sh.reduced;
      firstSeq = p + obuStart;
      firstSeqBytes = at - obuStart;
    } else if (o.type == 3 || o.type == 6) {
      if (!o.payloadBytes) return false; // reject 0-byte frame OBU
      haveFrame = true;
      if (reduced) {
        key = true; // AV1 5.9.2: reduced_still_picture_header omits show_existing_frame/frame_type; always KEY_FRAME
        show = true;
      } else {
        const uint8_t b0 = o.payload[0];
        if (b0 & 0x80u) {
          show = true; // show_existing_frame == 1
        } else {
          if (!(b0 & 0x60u)) key = true; // frame_type == KEY_FRAME (0)
          if (b0 & 0x10u) show = true;   // show_frame == 1
        }
      }
    }
  }
  if (haveFrame && picture) *picture = Picture{key, hasSeq, show};
  return haveFrame;
}

inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap, const Config &c, bool prepend) {
  Picture pic;
  if (!out || !accessUnit(p, n, c, &pic)) return 0;
  const uint32_t prefix = (prepend && !pic.hasSeqHdr) ? c.seqHdrBytes : 0;
  if (n > cap || prefix > cap - n || prefix + n > MaxAu) return 0;
  uint32_t at = 0;
  if (prefix) {
    // AV1 §7.5: if a temporal unit begins with OBU_TEMPORAL_DELIMITER (type 2),
    // the TD MUST remain the first OBU; insert av1C Sequence Header AFTER TD, not before.
    uint32_t firstEnd = 0;
    Obu firstObu;
    if (nextObu(p, n, firstEnd, firstObu) && firstObu.type == 2) {
      memcpy(out, p, firstEnd);
      at = firstEnd;
      memcpy(out + at, c.seqHdr, c.seqHdrBytes);
      at += c.seqHdrBytes;
      memcpy(out + at, p + firstEnd, n - firstEnd);
      return at + (n - firstEnd);
    }
    memcpy(out, c.seqHdr, c.seqHdrBytes);
    at = c.seqHdrBytes;
  }
  memcpy(out + at, p, n);
  return at + n;
}

inline bool normalized(const uint8_t *p, uint32_t n, const Config &c, Picture *picture = nullptr) {
  return accessUnit(p, n, c, picture);
}

} }
