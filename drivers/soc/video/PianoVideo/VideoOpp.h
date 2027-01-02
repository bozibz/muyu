// SPDX-License-Identifier: BSD-2-Clause-Patent
// Dynamic 6-step SM8635 cliffs VIDEO_CC OPP selection & pressure/idle governor ({192, 240, 338, 366, 444, 533} MHz).
#pragma once
#include <stdint.h>
#include "VideoHw.h"

namespace pianovideo {
namespace opp {

constexpr unsigned kCount = 6u;
constexpr uint64_t kUpscaleCooldownUs = 50000ull;   // 50 ms min interval between pressure upscales
constexpr uint64_t kDownscaleCooldownUs = 500000ull; // 500 ms hysteresis before stepping down
constexpr uint64_t kIdleDropUs = 1000000ull;         // 1 s idle before dropping to OPP 0 (192 MHz)
constexpr uint64_t kHighLatencyUs = 14000ull;        // >14 ms frame decode latency triggers pressure upscale
constexpr uint64_t kLowLatencyUs = 8000ull;          // <8 ms allows gradual step-down toward base

constexpr unsigned clampOpp(unsigned idx, unsigned minOpp = 0u, unsigned maxOpp = kCount - 1u)
{
  const unsigned lo = minOpp < kCount ? minOpp : (kCount - 1u);
  const unsigned hi = maxOpp < kCount ? maxOpp : (kCount - 1u);
  const unsigned top = hi < lo ? lo : hi;
  return idx < lo ? lo : (idx > top ? top : idx);
}

// Select base cliffs OPP from coded geometry, frame rate, bit depth, and encode/decode mode.
constexpr unsigned selectBase(uint32_t width, uint32_t height, uint32_t fps = 30u, unsigned bitDepth = 8u, bool encode = false)
{
  const uint64_t w = width ? width : 320u;
  const uint64_t h = height ? height : 240u;
  const uint64_t f = fps ? fps : 30u;
  const uint64_t pxPerSec = w * h * f;
  unsigned idx = 0u;
  if (pxPerSec <= 28000000ull) idx = 0u;       // <= 720p30 -> 192 MHz
  else if (pxPerSec <= 63000000ull) idx = 1u;  // <= 1080p30 -> 240 MHz
  else if (pxPerSec <= 126000000ull) idx = 2u; // <= 1080p60 -> 338 MHz
  else if (pxPerSec <= 225000000ull) idx = 3u; // <= 1440p60 -> 366 MHz
  else if (pxPerSec <= 255000000ull) idx = 4u; // <= 4K30 8-bit -> 444 MHz
  else idx = 5u;                               // 4K60 -> 533 MHz

  // 10-bit 4K or encode paths need one higher OPP step (up to 533 MHz TURBO).
  if (bitDepth >= 10u && (w > 1920u || h > 1088u) && idx < 5u) ++idx;
  if (encode) {
    // 4K encode (both HEVC and H.264, landscape or portrait) always targets OPP 5 (533 MHz TURBO).
    if (w * h >= 3840ull * 2160ull) idx = 5u;
    else if (idx < 2u) idx = 2u;
  }
  return idx;
}

struct Governor {
  unsigned current = 0u;
  unsigned base = 0u;
  unsigned minIdx = 0u;
  unsigned maxIdx = kCount - 1u;
  uint64_t lastScaleUs = 0;
  uint64_t lastActiveUs = 0;
  uint32_t upscales = 0;
  uint32_t downscales = 0;
  uint32_t idleDrops = 0;

  void init(unsigned initialOpp, unsigned minOpp = 0u, unsigned maxOpp = kCount - 1u, uint64_t nowUs = 0)
  {
    minIdx = minOpp < kCount ? minOpp : (kCount - 1u);
    maxIdx = maxOpp < kCount ? maxOpp : (kCount - 1u);
    if (maxIdx < minIdx) maxIdx = minIdx;
    base = clampOpp(initialOpp, minIdx, maxIdx);
    current = base;
    lastScaleUs = nowUs;
    lastActiveUs = nowUs;
    upscales = downscales = idleDrops = 0;
  }

  unsigned evaluate(uint64_t nowUs, unsigned inFlight, uint64_t recentFrameUs, bool idle)
  {
    if (!idle) {
      lastActiveUs = nowUs;
      if ((inFlight >= 4u || recentFrameUs > kHighLatencyUs) && current < maxIdx) {
        if (!lastScaleUs || nowUs >= lastScaleUs + kUpscaleCooldownUs) {
          ++current;
          ++upscales;
          lastScaleUs = nowUs;
        }
        return current;
      }
      if (inFlight <= 1u && recentFrameUs > 0 && recentFrameUs < kLowLatencyUs && current > base) {
        if (nowUs >= lastScaleUs + kDownscaleCooldownUs) {
          --current;
          ++downscales;
          lastScaleUs = nowUs;
        }
      }
      return current;
    }

    if (current > minIdx && nowUs >= lastActiveUs + kIdleDropUs) {
      current = minIdx;
      ++idleDrops;
      lastScaleUs = nowUs;
    }
    return current;
  }
};

}  // namespace opp
}  // namespace pianovideo
