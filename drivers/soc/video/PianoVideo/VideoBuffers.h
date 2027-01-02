// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Iris 3.0 (SM8635 cliffs) multi-codec and dynamic-resolution HFI buffer sizing & arena layout.
#pragma once
#include <stdint.h>
#include "VideoHw.h"

namespace pianovideo
{
namespace session
{
enum class Codec : uint32_t { Avc = 1, Hevc = 3, Vp9 = 5, Av1 = 7 };

constexpr bool codecSupports8K(Codec c) { return c == Codec::Avc || c == Codec::Hevc; }
constexpr uint32_t maxDimFor(Codec c) { return codecSupports8K(c) ? 7680u : 4096u; }
constexpr uint64_t maxAreaFor(Codec c) { return codecSupports8K(c) ? (138240ull * 256ull) : (4096ull * 2176ull); }

constexpr uint32_t kArenaBase = kIovaBase + 0x400000u, kArenaBytes = 64 * 1024 * 1024, kMaxArenaBytes = 1280u * 1024u * 1024u;
constexpr unsigned kArenaPages = kArenaBytes / kVideoIommuGranule, kMaxArenaPages = kMaxArenaBytes / kVideoIommuGranule, kMaxN = 64, kSlots = 143;
// Keep 4 input bitstream buffers for <=4K AVC/HEVC/AV1 so hierarchical B-pyramid
// GOPs cannot deadlock VPU30 waiting on a 3rd AU (Z67e 56360008). 4K 10-bit HEVC
// uses 3 inputs to keep full N=12 within the 448 MiB direct cap; VP9 (no B-frames,
// 14 MiB inputCap) and 8K (12 MiB inputCap, tight 1088 MiB budget) stay at 2.
constexpr unsigned streamInputsFor(Codec c, uint32_t w, uint32_t h, bool isTenBit = false)
{
  const uint64_t area = uint64_t(w) * uint64_t(h);
  if (c == Codec::Vp9 || area > 4096ull * 2176ull) return 2u;
  if (c == Codec::Hevc && isTenBit && area > 1920ull * 1088ull) return 3u;
  return 4u;
}
constexpr uint32_t kInputBytes = 7077888, kInputBytesVp9 = 14155776u, kRawBytes = 147456, kDpbBytes = 155648, kUvOffset = 98304;
enum BufferType : uint32_t { Bitstream = 1, Raw = 2, Partial = 5, Dpb = 6, Bin = 7, Line = 8, Comv = 10, NonComv = 11, Persist = 12 };
constexpr uint32_t scratchType[5] = {Bin, Comv, NonComv, Line, Partial};

constexpr uint32_t alignUp(uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); }
// Each buffer ends with one unmapped XNU page, including in the lazy RAW allocation.
constexpr uint64_t bufferSpan(uint32_t capacity)
{
  return capacity ? ((uint64_t(capacity) + 16383u) & ~16383ull) + 16384u : 0u;
}
constexpr uint32_t nv12Stride(uint32_t w) { return alignUp(w, 128); }
constexpr uint32_t nv12Scanlines(uint32_t h) { return alignUp(h, 32); }
constexpr uint32_t nv12UvScanlines(uint32_t h) { return alignUp((h + 1u) / 2u, 16); }
constexpr uint32_t nv12UvOffset(uint32_t w, uint32_t h) { return nv12Stride(w) * nv12Scanlines(h); }
constexpr uint32_t nv12Bytes(uint32_t w, uint32_t h)
{
  return alignUp(nv12UvOffset(w, h) + nv12Stride(w) * nv12UvScanlines(h), 4096);
}
constexpr uint32_t dpbUbwcBytes(uint32_t w, uint32_t h)
{
  const uint32_t yPlane = alignUp(nv12Stride(w) * nv12Scanlines(h), 4096);
  const uint32_t yMeta = alignUp(alignUp((w + 31u) / 32u, 64) * alignUp((h + 7u) / 8u, 16), 4096);
  const uint32_t uvPlane = alignUp(nv12Stride(w) * alignUp((h + 1u) / 2u, 32u), 4096u);
  const uint32_t uvMeta = alignUp(alignUp(((w + 1u) / 2u + 15u) / 16u, 64) * alignUp(((h + 1u) / 2u + 7u) / 8u, 16), 4096);
  return yPlane + yMeta + uvPlane + uvMeta;
}
constexpr uint32_t p010Stride(uint32_t w) { return alignUp(w * 2u, 256u); }
constexpr uint32_t p010Scanlines(uint32_t h) { return alignUp(h, 32u); }
constexpr uint32_t p010UvScanlines(uint32_t h) { return alignUp((h + 1u) / 2u, 16u); }
constexpr uint32_t p010UvOffset(uint32_t w, uint32_t h) { return p010Stride(w) * p010Scanlines(h); }
constexpr uint32_t p010Bytes(uint32_t w, uint32_t h)
{
  return alignUp(p010UvOffset(w, h) + p010Stride(w) * p010UvScanlines(h), 4096u);
}
constexpr uint32_t irisTp10Width(uint32_t w) { return ((w + 191u) / 192u) * 192u; }
constexpr uint32_t irisTp10WidestWidth(uint32_t w) { return irisTp10Width(w); }
constexpr uint32_t dpbTp10UbwcBytes(uint32_t w, uint32_t h, bool forCapacity = false)
{
  const uint32_t tp10W = forCapacity ? irisTp10WidestWidth(w) : irisTp10Width(w);
  const uint32_t yStride = alignUp(tp10W * 4u / 3u, 256u);
  const uint32_t yPlane = alignUp(yStride * alignUp(h, 16u), 4096u);
  const uint32_t yMeta = alignUp(alignUp((w + 47u) / 48u, 64u) * alignUp((h + 3u) / 4u, 16u), 4096u);
  const uint32_t uvPlane = alignUp(yStride * alignUp((h + 1u) / 2u, 16u), 4096u);
  const uint32_t uvMeta = alignUp(alignUp(((w + 1u) / 2u + 23u) / 24u, 64u) * alignUp(((h + 1u) / 2u + 3u) / 4u, 16u), 4096u);
  return yPlane + yMeta + uvPlane + uvMeta;
}
constexpr uint32_t persistBytes(Codec c, uint32_t = 320, uint32_t = 240)
{
  if (c == Codec::Vp9) return 9268992u;
  if (c == Codec::Av1) return 1865728u;
  return 498176u;
}
constexpr uint32_t comvBytesFor(Codec c, uint32_t w, uint32_t h, unsigned n)
{
  if (c == Codec::Vp9) return 0;
  if (c == Codec::Hevc) {
    const uint32_t w9 = ((w << 4) + 0xf0u) & ~0xffu;
    const uint32_t per = alignUp(w9 * ((h + 15u) / 16u), 512);
    return per * n + 512u;
  }
  if (c == Codec::Av1) {
    const uint32_t sb128 = ((w + 127u) / 128u) * ((h + 127u) / 128u) * 2816u;
    const uint32_t sb64 = ((w + 63u) / 64u) * ((h + 63u) / 64u) * 512u;
    const uint32_t per = alignUp(sb128 > sb64 ? sb128 : sb64, 256u);
    return per * n * 2u;
  }
  const uint32_t mbW = (w + 15u) / 16u, mbH = (h + 15u) / 16u;
  const uint32_t a = alignUp(mbW * ((mbH + 1u) / 2u) * 256u, 512);
  const uint32_t b = alignUp((alignUp(mbW * 4u, 16) * ((mbH + 1u) & ~1u) + 126u) & ~127u, 512);
  return (a + b + 512u) * n + 512u;
}
constexpr uint32_t nonComvBytesFor(Codec c, uint32_t w, uint32_t h)
{
  if (c == Codec::Av1 || c == Codec::Vp9) return 0;
  if (c == Codec::Hevc) {
    const uint32_t w4 = ((w + 63u) >> 4) & ~3u;
    const uint32_t h4 = ((h + 63u) >> 4) & ~3u;
    const uint32_t mb = w4 * h4;
    const uint32_t t1 = alignUp(mb * 4u, 256);
    const uint32_t t2 = (mb * 32u < 1201u) ? (mb * 32u) : 1201u;
    const uint32_t a = ((t2 << 9) + 0x600u) & 0xff800u;
    const uint32_t b = (alignUp(t2 << 7, 256) & 0x3ff00u) + 0x1ecffu;
    return (t1 + a + b) & ~0xffu;
  }
  const uint32_t mbH2 = ((h + 31u) >> 4) & ~1u;
  const uint32_t rows = mbH2 * 48u < 1800u ? mbH2 * 48u : 1800u;
  return (rows * 640u + 0x100ffu) & 0x3ffc00u;
}
constexpr uint32_t binBytesFor(uint32_t w, uint32_t h)
{
  const uint64_t cw = alignUp(w, 16u), ch = alignUp(h, 16u);
  if (cw * ch > 4096ull * 2176ull)
    return alignUp(uint32_t(cw * ch * 3ull + (4u << 20)), 4096u);
  const uint32_t dyn = alignUp(uint32_t(cw * ch * 6ull), 4096u);
  return dyn > 5652480u ? dyn : 5652480u;
}
constexpr uint32_t lineAvcBytes(uint32_t w, uint32_t h)
{
  const uint32_t w10 = (w + 15u) >> 4;
  const uint32_t w12 = (w + 15u) & ~15u;
  const uint32_t w1 = ((h << 6) + 0x3c0u) & ~0x3ffu;
  const uint32_t w2 = ((h << 1) + 0x7eu) & ~0x7fu;
  const uint32_t w3 = (w + 63u) >> 6;
  const uint32_t w13 = (h + 15u) & ~15u;
  const uint32_t w14 = alignUp(w10 << 6, 256);
  const uint32_t w15 = alignUp((w13 << 2) & ~0x3fu, 256);
  const uint32_t w17 = alignUp(w12, 256);
  const uint32_t w16 = alignUp(w10 * 384u, 256);
  const uint32_t w10a = alignUp(w10 << 7, 256);
  const uint32_t w11 = w12 * 1920u + w1 + w17 + w14;
  const uint32_t w13a = w15 + alignUp(w13, 256);
  const uint32_t w12a = alignUp(w2 * w3, 256);
  const uint32_t w10b = alignUp(w11 + w16 + w10a + w12a + w13a * 2u, 256);
  const uint32_t w8a = alignUp((w << 3) + 0xf8u, 256) + 7936u;
  const uint32_t w9a = (h + 7u) & ~7u;
  const uint32_t w8 = w8a > (w9a << 5) ? w8a : (w9a << 5);
  return (w9a << 6) + (w8 << 1) + w10b;
}
constexpr uint32_t lineHevcBytes(uint32_t w, uint32_t h)
{
  const uint32_t w10 = (w + 63u) >> 6;
  const uint32_t w13 = (w + 63u) & ~63u;
  const uint32_t w11 = w13 * 1280u;
  const uint32_t w12 = (h + 63u) >> 6;
  const uint32_t a14 = ((h << 1) + 0x3eu) & ~15u;
  const uint32_t b14 = ((h + 63u) << 1) & ~15u;
  const uint32_t c14 = ((h + 15u) << 1) & ~15u;
  const uint32_t w14a = a14 > b14 ? a14 : b14;
  const uint32_t w14 = w14a > c14 ? w14a : c14;
  const uint32_t w17 = alignUp(((w << 3) + 0x78u) & ~0x7fu, 256);
  const uint32_t w8 = alignUp(((w + 15u) >> 4) * 384u, 256);
  const uint32_t w16a = alignUp((w << 3) + 0xf8u, 256) + 7936u;
  const uint32_t w9a = (h + 7u) & ~7u;
  const uint32_t w16 = w16a > (w9a << 5) ? w16a : (w9a << 5);
  const uint32_t w13b = ((h + 63u) << 1) & ~0x7fu;
  const uint32_t w0 = alignUp(w10 << 7, 256);
  const uint32_t w2 = alignUp(w13b, 256);
  const uint32_t w13c = alignUp(w13b * w10, 256);
  const uint32_t w15 = (h + 15u) >> 4;
  const uint32_t w9 = w11 + (w9a << 6) + (w10 << 8) + (w15 << 11);
  const uint32_t w8sum = w9 + w17 + w8 + w0 + (w16 << 1) + w13c;
  const uint32_t w9b = w2 + (w12 << 8) + alignUp(w14, 256);
  return alignUp(w8sum + w9b * 2u + 10495u, 256);
}
constexpr uint32_t lineBytesFor(Codec c, uint32_t w, uint32_t h)
{
  if (c == Codec::Hevc) {
    const uint32_t v = lineHevcBytes(w, h);
    return v > 685824u ? v : 685824u;
  }
  if (c == Codec::Av1 || c == Codec::Vp9) {
    const uint32_t dyn = alignUp(w * 2304u + h * 1024u, 4096);
    return dyn > 685824u ? dyn : 685824u;
  }
  const uint32_t v = lineAvcBytes(w, h);
  return v > 685824u ? v : 685824u;
}
constexpr uint32_t partialBytesFor(Codec c, uint32_t w, uint32_t h, bool forCapacity = false)
{
  if (c == Codec::Vp9) return 0u;
  if (c != Codec::Av1) return 196608u;
  const uint32_t nv12 = dpbUbwcBytes(w, h);
  const uint32_t tp10 = dpbTp10UbwcBytes(w, h, forCapacity);
  const uint32_t dyn = alignUp(nv12 > tp10 ? nv12 : tp10, 256u);
  return dyn > 196608u ? dyn : 196608u;
}
constexpr uint32_t decoderStage(uint32_t w, uint32_t h)
{
  const uint32_t mbs = ((w + 15u) / 16u) * ((h + 15u) / 16u);
  return (mbs < 80u * 45u && w < 1280u && h < 1280u) ? 1u : 2u;
}
constexpr uint32_t comvBytes(unsigned n) { return 43008 * n + 512; }
constexpr uint32_t scratchBytes(unsigned i, unsigned n)
{
  return i == 0 ? 5652480 : i == 1 ? comvBytes(n) : i == 2 ? 557056 : i == 3 ? 685824 : i == 4 ? 196608 : 0;
}
constexpr uint32_t scratchBytesFor(Codec c, unsigned i, uint32_t w, uint32_t h, unsigned n, bool forCapacity = false)
{
  return i == 0 ? binBytesFor(w, h)
       : i == 1 ? comvBytesFor(c, w, h, n)
       : i == 2 ? nonComvBytesFor(c, w, h)
       : i == 3 ? lineBytesFor(c, w, h)
       : i == 4 ? partialBytesFor(c, w, h, forCapacity)
                : 0;
}
struct Buffer {
  uint32_t type = 0, index = 0, off = 0, capacity = 0, size = 0, port = 0, baseIova = kArenaBase;
  bool queued = false, pendingRelease = false, readonly = false, released = false;
  uint32_t iova() const { return baseIova + off; }
};
struct Layout {
  Buffer buf[kSlots] = {};
  unsigned used = 0;
  uint32_t bytes = 0;
  Codec codec = Codec::Avc;
  uint32_t baseIova = kArenaBase, apertureBytes = kMaxArenaBytes;
  uint32_t maxWidth = 320, maxHeight = 240, arenaBytes = kArenaBytes, persistCap = 498176, dpbCap = kDpbBytes, rawCap = kRawBytes;
  uint32_t mainBytes = kArenaBytes, s0Start = 0, s0End = 0;
  uint32_t fallbackStart = 0; // arena offset of the separate RAW allocation, zero for inline RAW
  unsigned maxN = kMaxN, rawCount = kMaxN, arenaPages = kArenaPages, tablePages = 36;
  bool tenBit = false;
  bool rawOmitted = false;
  bool mixedOrder = false;
  bool add(uint32_t type, unsigned index, uint32_t capacity, uint32_t port)
  {
    const uint64_t off = (uint64_t(bytes) + 16383) & ~16383ull;
    const uint64_t end = off + bufferSpan(capacity);
    if (!capacity || used == kSlots || end > apertureBytes ||
        uint64_t(baseIova) + end > uint64_t(kArenaBase) + kMaxArenaBytes)
      return false;
    Buffer &b = buf[used++];
    b.type = type;
    b.index = index;
    b.off = uint32_t(off);
    b.capacity = capacity;
    b.size = capacity;
    b.port = port;
    b.baseIova = baseIova;
    bytes = uint32_t(end);
    return true;
  }
  bool setBase(uint32_t base, uint32_t aperture = kMaxArenaBytes)
  {
    if ((base & 0x1fffffu) != 0 || base < kArenaBase || (aperture & 0x1fffffu) != 0 || aperture < arenaBytes ||
        uint64_t(base) + uint64_t(aperture) > uint64_t(kArenaBase) + uint64_t(kMaxArenaBytes))
      return false;
    baseIova = base;
    apertureBytes = aperture;
    for (unsigned i = 0; i < used; ++i) buf[i].baseIova = base;
    return true;
  }
  bool init()
  {
    used = bytes = 0;
    codec = Codec::Avc;
    baseIova = kArenaBase;
    apertureBytes = kMaxArenaBytes;
    tenBit = false;
    maxWidth = 320;
    maxHeight = 240;
    maxN = kMaxN;
    rawCount = kMaxN;
    rawOmitted = false;
    mixedOrder = false;
    s0Start = s0End = fallbackStart = 0;
    persistCap = 498176;
    dpbCap = kDpbBytes;
    rawCap = kRawBytes;
    arenaBytes = kArenaBytes;
    mainBytes = kArenaBytes;
    arenaPages = kArenaPages;
    tablePages = 36;
    if (!add(Bitstream, 0, kInputBytes, 1) || !add(Bitstream, 1, kInputBytes, 1) || !add(Persist, 0, 498176, 0))
      return false;
    for (unsigned set = 0; set < 2; ++set)
      for (unsigned i = 0; i < 5; ++i)
        if (!add(scratchType[i], set, scratchBytes(i, kMaxN), 1))
          return false;
    for (unsigned i = 0; i < kMaxN; ++i)
      if (!add(Dpb, i, kDpbBytes, 2) || !add(Raw, i, kRawBytes, 2))
        return false;
    return used == 141 && bytes <= arenaBytes;
  }
  bool init(Codec c, uint32_t w, uint32_t h, unsigned nCap, uint32_t persistMin = 0, uint32_t nonComvMin = 0,
            bool isTenBit = false, bool omitRaw = false, bool useMixedOrder = false)
  {
    const uint32_t cw = alignUp(w, 16u), ch = alignUp(h, 16u);
    if (!w || !h || w > maxDimFor(c) || h > maxDimFor(c) || uint64_t(cw) * uint64_t(ch) > maxAreaFor(c) || !nCap ||
        nCap > kMaxN)
      return false;
    used = bytes = 0;
    codec = c;
    baseIova = kArenaBase;
    apertureBytes = kMaxArenaBytes;
    tenBit = isTenBit;
    rawOmitted = omitRaw;
    mixedOrder = useMixedOrder;
    s0Start = s0End = fallbackStart = 0;
    maxWidth = alignUp(w, 16);
    maxHeight = alignUp(h, 16);
    maxN = nCap;
    rawCount = omitRaw ? 0u : maxN;
    const uint64_t area = uint64_t(maxWidth) * uint64_t(maxHeight);
    const uint32_t inputCap = (area > 4096ull * 2176ull)
        ? (12u << 20)
        : (area > 1920ull * 1088ull)
            ? (c == Codec::Vp9 ? kInputBytesVp9 : (tenBit ? (8u << 20) : kInputBytes))
            : ((maxWidth <= 640u && maxHeight <= 384u) ? (4u << 20) : kInputBytes);
    const uint32_t pBase = persistBytes(c, maxWidth, maxHeight);
    persistCap = pBase > persistMin ? pBase : persistMin;
    dpbCap = tenBit ? dpbTp10UbwcBytes(maxWidth, maxHeight, true) : dpbUbwcBytes(maxWidth, maxHeight);
    rawCap = tenBit ? p010Bytes(maxWidth, maxHeight) : nv12Bytes(maxWidth, maxHeight);
    const unsigned inCount = streamInputsFor(c, maxWidth, maxHeight, isTenBit);
    for (unsigned i = 0; i < inCount; ++i)
      if (!add(Bitstream, i, inputCap, 1)) return false;
    if (!add(Persist, 0, persistCap, 0))
      return false;
    auto addScratchSet = [&](unsigned set) -> bool {
      for (unsigned i = 0; i < 5; ++i) {
        const unsigned scN = (set == 0 && maxN > 4u && !nonComvMin)
            ? (c == Codec::Av1 ? (maxN < 11u ? maxN : 11u) : 4u)
            : maxN;
        uint32_t sc = scratchBytesFor(c, i, maxWidth, maxHeight, scN, true);
        if (nonComvMin) {
          const Codec alts[3] = {Codec::Avc, Codec::Hevc, Codec::Av1};
          for (unsigned a = 0; a < 3; ++a) {
            const uint32_t v = scratchBytesFor(alts[a], i, maxWidth, maxHeight, scN, true);
            if (v > sc) sc = v;
          }
          if (i == 2 && nonComvMin > sc) sc = nonComvMin;
        }
        if (sc && !add(scratchType[i], set, sc, 1))
          return false;
      }
      return true;
    };
    if (!mixedOrder && !addScratchSet(0)) return false;
    if (!addScratchSet(1)) return false;
    for (unsigned i = 0; i < maxN; ++i)
      if (!add(Dpb, i, dpbCap, 2)) return false;
    for (unsigned i = 0; i < rawCount; ++i)
      if (!add(Raw, i, rawCap, 2))
        return false;
    // In a mixed arena only [0, s0Start) belongs to the main descriptor.
    // Keep preallocated RAW there, independent of the reclaimable scratch tail.
    if (mixedOrder) {
      mainBytes = s0Start = bytes;
      if (!addScratchSet(0)) return false;
      s0End = bytes;
    }
    arenaBytes = alignUp(bytes, 2u * 1024u * 1024u);
    if (!mixedOrder) mainBytes = arenaBytes;
    if (arenaBytes > apertureBytes) return false;
    arenaPages = arenaBytes / kVideoIommuGranule;
    const unsigned l3Count = arenaBytes / (2u * 1024u * 1024u);
    tablePages = 4u + l3Count + (l3Count > 510u ? 1u : 0u);
    return true;
  }
  uint32_t fallbackRawBytes(unsigned count) const
  {
    if (!rawOmitted || rawCount || !count || count > maxN || count > kSlots - used || !rawCap)
      return 0;
    const uint64_t span = count * bufferSpan(rawCap);
    if (bytes + span > apertureBytes || uint64_t(baseIova) + bytes + span > uint64_t(kArenaBase) + kMaxArenaBytes)
      return 0;
    return uint32_t(span);
  }
  bool appendFallbackRaw(unsigned count)
  {
    // Check the entire batch before the first add. The aperture is 2 MiB aligned.
    if (!fallbackRawBytes(count)) return false;
    fallbackStart = bytes;
    for (unsigned i = 0; i < count; ++i)
      if (!add(Raw, i, rawCap, 2)) return false;
    rawCount = count;
    const uint32_t needArena = alignUp(bytes, 2u * 1024u * 1024u);
    if (needArena > arenaBytes) {
      arenaBytes = needArena;
      arenaPages = arenaBytes / kVideoIommuGranule;
      const unsigned l3Count = arenaBytes / (2u * 1024u * 1024u);
      tablePages = 4u + l3Count + (l3Count > 510u ? 1u : 0u);
    }
    rawOmitted = false;
    return true;
  }
  Buffer *find(uint32_t type, uint32_t index)
  {
    for (unsigned i = 0; i < used; ++i)
      if (buf[i].type == type && buf[i].index == index)
        return &buf[i];
    return nullptr;
  }
  bool mapped(unsigned page) const
  {
    const uint32_t off = page * kVideoIommuGranule;
    for (unsigned i = 0; i < used; ++i)
      if (off >= buf[i].off && off - buf[i].off < ((buf[i].capacity + kVideoIommuGranuleMask) & ~kVideoIommuGranuleMask))
        return true;
    return false;
  }
};
// CPU hash reads active pixels only. Both kernel SHA256 and the independent host implementation use this traversal.
template <class Update>
void activeRows(const volatile uint8_t *base, uint32_t codedW, uint32_t codedH, uint32_t cropL, uint32_t cropT,
                uint32_t dispW, uint32_t dispH, Update update)
{
  const uint32_t stride = nv12Stride(codedW), uvOff = nv12UvOffset(codedW, codedH);
  uint8_t chunk[256];
  if (dispW > 7680u || !dispW || !dispH) return;
  auto feed = [&](uint32_t baseOff, uint32_t rows) {
    for (unsigned y = 0; y < rows; ++y) {
      const uint32_t at = baseOff + y * stride;
      for (unsigned x = 0; x < dispW; x += sizeof chunk) {
        const unsigned n = (dispW - x) < sizeof chunk ? (dispW - x) : sizeof chunk;
        for (unsigned i = 0; i < n; ++i)
          chunk[i] = base[at + x + i];
        update(chunk, n);
      }
    }
  };
  feed(cropT * stride + cropL, dispH);
  feed(uvOff + (cropT / 2u) * stride + cropL, dispH / 2u);
}
template <class Update> void activeRows(const volatile uint8_t *base, Update update)
{
  activeRows(base, 320, 240, 0, 0, 320, 240, update);
}
inline void hexDigest(const uint8_t digest[32], char text[65])
{
  const char hex[] = "0123456789abcdef";
  for (unsigned i = 0; i < 32; ++i) {
    text[2 * i] = hex[digest[i] >> 4];
    text[2 * i + 1] = hex[digest[i] & 15];
  }
  text[64] = 0;
}
inline bool sameText(const char *a, const char *b)
{
  for (unsigned i = 0; i < 65; ++i)
    if (a[i] != b[i])
      return false;
  return true;
}
} // namespace session
} // namespace pianovideo
