// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Shared H.264/HEVC NAL unit reader, bitstream reader, and VUI color helper.
// The codec firmware parses and validates stream syntax; the host reads only what a session
// needs before the first picture (dimensions, crop, bit depth, color, DPB depth, picture type)
// and rejects only formats the hardware core cannot decode.
#pragma once
#include <stdint.h>
#include <string.h>

namespace pianovideo { namespace nal {

constexpr uint32_t MaxAu = 12u << 20;
constexpr uint32_t MaxParameter = 1024u;
constexpr uint32_t Unspecified = 0x14000003u; // no signal description, limited range (HFI_PROP_SIGNAL_COLOR_INFO)

inline uint32_t be16(const uint8_t *p) { return (uint32_t(p[0]) << 8) | p[1]; }
inline uint32_t be32(const uint8_t *p) { return (be16(p) << 16) | be16(p + 2); }
inline uint32_t readLen(const uint8_t *p, uint8_t lengthSize) {
  return lengthSize == 2u ? be16(p) : be32(p);
}

// RBSP bit reader over EBSP payload (behind the NAL header), skipping emulation prevention 0x03 bytes.
struct Bits {
  const uint8_t *p;
  uint32_t n, byte = 0, bit = 0, zeros = 0;
  bool good = true;

  uint32_t read(unsigned count) {
    if (count > 32u) { good = false; return 0; }
    uint32_t v = 0;
    for (unsigned i = 0; good && i < count; ++i) {
      if (!bit && byte < n && zeros >= 2u && p[byte] == 3u) { ++byte; zeros = 0; }
      if (byte >= n) { good = false; break; }
      v = (v << 1) | ((p[byte] >> (7u - bit)) & 1u);
      if (++bit == 8u) { zeros = p[byte] ? 0u : zeros + 1u; ++byte; bit = 0; }
    }
    return good ? v : 0u;
  }
  void skip(unsigned count) {
    for (; good && count > 32u; count -= 32u) read(32u);
    read(count);
  }
  uint32_t ue() {
    unsigned k = 0;
    while (good && !read(1u)) if (++k > 31u) { good = false; return 0; }
    return good ? ((1u << k) - 1u + read(k)) : 0u;
  }
  int32_t se() {
    const uint32_t v = ue();
    return (v & 1u) ? int32_t(v / 2u) + 1 : -int32_t(v / 2u);
  }
  bool moreRbspData() const {
    if (!good || byte >= n) return false;
    const uint8_t rest = uint8_t(p[byte] << bit);
    if (byte + 1u < n) return true;
    return rest != 0x80u;
  }
  bool end() {
    if (!good || read(1u) != 1u) return false;
    while (bit) if (read(1u)) return false;
    return good && byte == n;
  }
};

// video_signal_type of H.264/HEVC VUI encoded as HFI_PROP_SIGNAL_COLOR_INFO (0x03000155).
inline uint32_t signal(Bits &b) {
  const uint32_t format = b.read(3u);
  const uint32_t full = b.read(1u);
  const uint32_t described = b.read(1u);
  const uint32_t colour = described ? b.read(24u) : 3u;
  if (!b.good) return Unspecified;
  return colour | (described << 24) | (full << 25) | (format << 26) | (1u << 29);
}

// Walk length-prefixed NAL units in [p, p + n). Returns false on malformed length framing.
template <class Unit>
inline bool each(const uint8_t *p, uint32_t n, uint8_t lengthSize, Unit unit) {
  const uint8_t ls = (lengthSize == 2u) ? 2u : 4u;
  if (!p || !n || n > MaxAu) return false;
  for (uint32_t at = 0; at != n;) {
    if (n - at < ls) return false;
    const uint32_t bytes = readLen(p + at, ls);
    at += ls;
    if (bytes > n - at) return false;
    if (bytes) unit(p + at, bytes);
    at += bytes;
  }
  return true;
}

// Walk Annex-B 4-byte start-code delimited NAL units in [p, p + n).
template <class Unit>
inline bool eachAnnexB(const uint8_t *p, uint32_t n, Unit unit) {
  if (!p || n < 5u || n > MaxAu) return false;
  for (uint32_t at = 0; at != n;) {
    if (n - at < 5u || p[at] || p[at + 1] || p[at + 2] || p[at + 3] != 1u) return false;
    const uint32_t begin = at + 4u;
    uint32_t end = begin;
    while (end + 4u <= n && (p[end] || p[end + 1] || p[end + 2] || p[end + 3] != 1u)) ++end;
    if (end + 4u > n) end = n;
    const uint32_t bytes = end - begin;
    if (!bytes) return false;
    unit(p + begin, bytes);
    at = end;
  }
  return true;
}

} }
