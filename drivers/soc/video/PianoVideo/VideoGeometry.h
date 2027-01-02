// SPDX-License-Identifier: BSD-2-Clause-Patent
// Iris 3.0 (SM8635 cliffs) 4K geometry calculation and 12 GB muyu wired-memory session budget planner.
#pragma once
#include <stdint.h>
#include "VideoBuffers.h"

namespace pianovideo {
namespace geometry {

// Device-verified muyu RAM geometry (porting.toml [memory], muyu-memory.json):
// Total 12 GiB DRAM, 11.303 GiB usable HLOS with 3 non-granted high-RAM holes.
constexpr uint32_t kMuyuTotalRamMiB = 12288u;
constexpr uint32_t kMuyuHlosUsableMiB = 11574u;
constexpr uint32_t kMuyuSessionHardCapBytes = 512u * 1024u * 1024u;
constexpr uint32_t kMuyuDirectSessionCapBytes = 448u * 1024u * 1024u;
constexpr uint32_t kMuyu8KDirectSessionCapBytes = 1088u * 1024u * 1024u;
constexpr uint32_t kMuyu8KSessionHardCapBytes = 1280u * 1024u * 1024u;
constexpr unsigned kMaxConcurrentDecoders = 6u;
constexpr uint64_t kMultiSessionPixelBudget = 13500000ull; // 1x4K + 2x1080p (~12.44 Mpx) or up to 6 lightweight 8-bit tiles (<=12 Mpx); rejects dual 4K (~16.59 Mpx)
constexpr uint32_t kMultiSessionWiredBudgetBytes = 896u * 1024u * 1024u;
constexpr uint32_t kMaxCodedWidth = 4096u;
constexpr uint32_t kMaxCodedHeight = 4096u;
constexpr uint64_t kMaxCodedArea = 4096ull * 2176ull;
constexpr uint32_t kMaxCodedWidth8K = 7680u;
constexpr uint32_t kMaxCodedHeight8K = 7680u;
constexpr uint64_t kMaxCodedArea8K = 138240ull * 256ull;
// SM8635 native decoder boundary. Keep the larger layouts available to
// offline tests only. Both 8 and 10 bit 7680x4320 streams elicited HFI
// INSUFFICIENT_RESOURCES at START on the Pad 7 Pro, before FIRST_IPSC.
constexpr bool nativeFrameFits(uint32_t width, uint32_t height) {
  return width && height && width <= kMaxCodedWidth && height <= kMaxCodedHeight &&
         uint64_t(width) * height <= kMaxCodedArea;
}
constexpr uint32_t kMinCodedDim = 16u;
constexpr uint32_t kMinDpbCount4K = 4u;
// On SM8635, a 3840x2160 VP9 profile 0 FIRST_IPSC requests 11 buffers,
// independent of the initial 9-buffer bitstream-port hint. Keep the
// reservation intact even under pressure. Ref: erhai VideoBuffers.h VP9 floor.
constexpr uint32_t kVp9DpbFloor4K = 11u;
constexpr uint32_t kFallbackRawMax = 6u;
constexpr uint32_t kFallbackRawMax8K = 2u;

struct Spec {
  session::Codec codec = session::Codec::Avc;
  uint32_t width = 320;
  uint32_t height = 240;
  unsigned bitDepth = 8;
  unsigned requestedN = 8;
  bool directOutput = true;
  uint32_t budgetBytes = 0; // 0 = auto select muyu 12 GB budget
};

struct Plan {
  session::Codec codec = session::Codec::Avc;
  uint32_t codedW = 0;
  uint32_t codedH = 0;
  unsigned bitDepth = 8;
  bool tenBit = false;
  bool directOutput = true;

  uint32_t inputCap = 0;
  uint32_t persistCap = 0;
  uint32_t scratch0[5] = {};
  uint32_t scratch1[5] = {};
  uint32_t dpbCap = 0;
  uint32_t rawCap = 0;

  unsigned requestedN = 0;
  unsigned dpbCount = 0;
  unsigned arenaRawCount = 0;
  unsigned directRawSlots = 0;
  unsigned fallbackRawCount = 0;
  bool trimmedN = false;

  uint32_t fixedBytes = 0;
  uint32_t scratch0Bytes = 0;
  uint32_t scratch1Bytes = 0;
  uint32_t dpbBytes = 0;
  uint32_t rawBytes = 0;
  uint32_t peakWiredBytes = 0;
  uint32_t steadyWiredBytes = 0;
  uint32_t arenaSliceBytes = 0;
  uint32_t budgetBytes = 0;

  bool valid = false;
  const char *rejectReason = nullptr;
  bool is8K() const { return uint64_t(codedW) * uint64_t(codedH) > kMaxCodedArea; }
};

constexpr uint32_t alignedBytes16K(uint32_t bytes)
{
  return uint32_t(session::bufferSpan(bytes));
}

constexpr uint32_t codedWidth(session::Codec c, uint32_t w)
{
  return (c == session::Codec::Av1) ? session::alignUp(w, 64u) : session::alignUp(w, 16u);
}

constexpr uint32_t codedHeight(session::Codec c, uint32_t h)
{
  return (c == session::Codec::Av1) ? session::alignUp(h, 64u) : session::alignUp(h, 16u);
}

constexpr uint32_t inputBytesFor(session::Codec c, uint32_t w, uint32_t h, bool tenBit)
{
  const uint64_t area = uint64_t(w) * uint64_t(h);
  if (area > kMaxCodedArea) return 12u << 20;
  if (area > 1920ull * 1088ull) return (c == session::Codec::Vp9) ? session::kInputBytesVp9 : (tenBit ? (8u << 20) : session::kInputBytes);
  return (w <= 640u && h <= 384u) ? (4u << 20) : session::kInputBytes;
}
constexpr uint32_t inputBytesFor(uint32_t w, uint32_t h, bool tenBit)
{
  return inputBytesFor(session::Codec::Avc, w, h, tenBit);
}

inline uint32_t calcScratchSum(session::Codec c, uint32_t w, uint32_t h, unsigned n, uint32_t out[5], bool forCapacity = true)
{
  uint64_t total = 0;
  for (unsigned i = 0; i < 5; ++i) {
    out[i] = session::scratchBytesFor(c, i, w, h, n, forCapacity);
    total += alignedBytes16K(out[i]);
  }
  return total > 0xffffffffull ? 0xffffffffu : uint32_t(total);
}

inline Plan compute(const Spec &spec)
{
  Plan p;
  p.codec = spec.codec;
  p.bitDepth = spec.bitDepth ? spec.bitDepth : 8u;
  p.tenBit = (p.bitDepth == 10u);
  p.directOutput = spec.directOutput;
  p.requestedN = spec.requestedN;

  const uint32_t maxDim = session::maxDimFor(spec.codec);
  const uint64_t maxArea = session::maxAreaFor(spec.codec);
  if (spec.width < kMinCodedDim || spec.height < kMinCodedDim || spec.width > maxDim || spec.height > maxDim) {
    p.rejectReason = "resolution out of SM8635 Iris 3.0 bounds";
    return p;
  }
  if (p.bitDepth != 8u && p.bitDepth != 10u) {
    p.rejectReason = "unsupported bit depth";
    return p;
  }
  if (!spec.requestedN || spec.requestedN > session::kMaxN) {
    p.rejectReason = "invalid DPB count";
    return p;
  }

  p.codedW = codedWidth(spec.codec, spec.width);
  p.codedH = codedHeight(spec.codec, spec.height);
  if (p.codedW > maxDim || p.codedH > maxDim || uint64_t(p.codedW) * uint64_t(p.codedH) > maxArea) {
    p.rejectReason = "coded macroblock area exceeds hardware cap";
    return p;
  }

  const bool is8K = uint64_t(p.codedW) * uint64_t(p.codedH) > kMaxCodedArea;
  const uint32_t hardCap = is8K ? kMuyu8KSessionHardCapBytes : kMuyuSessionHardCapBytes;
  const uint32_t directCap = is8K ? kMuyu8KDirectSessionCapBytes : kMuyuDirectSessionCapBytes;
  p.budgetBytes = spec.budgetBytes ? spec.budgetBytes : (spec.directOutput ? directCap : hardCap);

  p.inputCap = inputBytesFor(spec.codec, p.codedW, p.codedH, p.tenBit);
  p.persistCap = session::persistBytes(spec.codec, p.codedW, p.codedH);
  p.dpbCap = p.tenBit ? session::dpbTp10UbwcBytes(p.codedW, p.codedH, true) : session::dpbUbwcBytes(p.codedW, p.codedH);
  p.rawCap = p.tenBit ? session::p010Bytes(p.codedW, p.codedH) : session::nv12Bytes(p.codedW, p.codedH);

  const unsigned inCount = session::streamInputsFor(spec.codec, p.codedW, p.codedH, p.tenBit);
  const uint64_t fixed64 = uint64_t(alignedBytes16K(p.inputCap)) * uint64_t(inCount) + uint64_t(alignedBytes16K(p.persistCap));
  const unsigned s0N = (spec.codec == session::Codec::Av1)
      ? (spec.requestedN < 11u ? spec.requestedN : 11u)
      : (spec.requestedN < 4u ? spec.requestedN : 4u);
  const uint32_t s0 = calcScratchSum(spec.codec, p.codedW, p.codedH, s0N, p.scratch0, true);
  if (fixed64 > p.budgetBytes || fixed64 + s0 > p.budgetBytes) {
    p.rejectReason = "fixed+scratch0 exceeds 12GB muyu wired budget";
    return p;
  }
  p.fixedBytes = uint32_t(fixed64);
  p.scratch0Bytes = s0;

  const bool is4K = uint64_t(p.codedW) * uint64_t(p.codedH) > 1920ull * 1088ull;
  const unsigned minN = is4K && spec.codec == session::Codec::Vp9
      ? kVp9DpbFloor4K : (is4K ? kMinDpbCount4K : 2u);
  unsigned chosenN = spec.requestedN;
  if (chosenN < minN) chosenN = minN;

  const uint64_t dpbAligned = alignedBytes16K(p.dpbCap);
  const uint64_t rawAligned = alignedBytes16K(p.rawCap);

  while (chosenN >= minN) {
    const uint32_t s1 = calcScratchSum(spec.codec, p.codedW, p.codedH, chosenN, p.scratch1);
    const uint64_t dpbTotal = dpbAligned * uint64_t(chosenN);
    const unsigned rawN = spec.directOutput ? 0u : chosenN;
    const uint64_t rawTotal = rawAligned * uint64_t(rawN);
    const uint64_t peak = fixed64 + uint64_t(s0) + uint64_t(s1) + dpbTotal + rawTotal;
    const bool fallbackHeadroom = (!spec.directOutput || spec.budgetBytes != 0u ||
                                   (peak + 2ull * rawAligned <= uint64_t(hardCap)));
    if (peak <= p.budgetBytes && fallbackHeadroom) {
      const uint32_t fbCap = is8K ? kFallbackRawMax8K : kFallbackRawMax;
      p.dpbCount = chosenN;
      p.arenaRawCount = rawN;
      p.directRawSlots = spec.directOutput ? 16u : 0u;
      p.fallbackRawCount = spec.directOutput ? (chosenN < fbCap ? chosenN : fbCap) : 0u;
      p.trimmedN = (chosenN < spec.requestedN);
      p.scratch1Bytes = s1;
      p.dpbBytes = uint32_t(dpbTotal);
      p.rawBytes = uint32_t(rawTotal);
      p.peakWiredBytes = uint32_t(peak);
      p.steadyWiredBytes = uint32_t(peak - uint64_t(s0));
      const uint64_t fbReserve = spec.directOutput ? uint64_t(p.fallbackRawCount) * rawAligned : 0ull;
      const uint64_t sliceAligned = session::alignUp(uint32_t((peak + fbReserve) > hardCap ? hardCap : (peak + fbReserve)), 2u * 1024u * 1024u);
      p.arenaSliceBytes = is8K ? kMuyu8KSessionHardCapBytes : uint32_t(sliceAligned > hardCap ? hardCap : sliceAligned);
      p.valid = true;
      return p;
    }
    --chosenN;
  }

  p.rejectReason = "4K session exceeds 12GB muyu wired-memory cap";
  return p;
}

}  // namespace geometry
}  // namespace pianovideo
