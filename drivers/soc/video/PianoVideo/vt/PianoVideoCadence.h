// SPDX-License-Identifier: BSD-2-Clause-Patent
// 4K60 FrameClock cadence & adaptive prefetch controller for QuickTime/Safari smooth delivery.
#pragma once
#include <stdint.h>

namespace pianovideo {
namespace cadence {

constexpr uint64_t kMinIntervalUs = 8333ull;   // 120 fps ceiling
constexpr uint64_t kMaxIntervalUs = 66667ull;  // 15 fps floor
constexpr uint64_t kDefault4KUs = 16667ull;    // 60 fps target for 4K / HD60
constexpr uint64_t kDefault30Us = 33333ull;    // 30 fps default

struct FrameClock {
  uint64_t targetIntervalUs = kDefault30Us;
  uint64_t lastSubmitUs = 0;
  uint64_t lastDeliverUs = 0;
  uint64_t ewmaDecodeUs = 0;
  uint32_t delivered = 0;
  uint32_t lateFrames = 0;
  bool highRate = false;
  bool hasExplicitInterval = false;

  void init(uint32_t width, uint32_t height, uint32_t fps = 0)
  {
    *this = FrameClock{};
    const uint64_t area = uint64_t(width) * uint64_t(height);
    const bool is8K = area > 4096ull * 2176ull;
    hasExplicitInterval = (fps != 0u);
    highRate = is8K || width > 1920u || height > 1088u || fps >= 48u;
    targetIntervalUs = fps ? ((1000000ull + (fps / 2u)) / fps) : (is8K ? kDefault30Us : (highRate ? kDefault4KUs : kDefault30Us));
    if (targetIntervalUs < kMinIntervalUs) targetIntervalUs = kMinIntervalUs;
    if (targetIntervalUs > kMaxIntervalUs) targetIntervalUs = kMaxIntervalUs;
    highRate = (targetIntervalUs <= 20000ull) || (width > 1920u || height > 1088u);
  }

  void onSampleDuration(int64_t durVal, int32_t durScale)
  {
    if (durVal <= 0 || durScale <= 0) return;
    const uint64_t us = (uint64_t(durVal) * 1000000ull) / uint64_t(durScale);
    if (us < kMinIntervalUs || us > kMaxIntervalUs) return;
    targetIntervalUs = hasExplicitInterval ? ((targetIntervalUs * 3ull + us) / 4ull) : us;
    hasExplicitInterval = true;
    highRate = (targetIntervalUs <= 20000ull);
  }

  unsigned targetPrefetchDepth(bool directActive, bool is4K) const
  {
    if (!directActive) return 0u;
    if (is4K && targetIntervalUs <= 10000ull) return 6u;
    if (is4K && targetIntervalUs <= 20000ull) return 4u;
    if (is4K || targetIntervalUs <= 20000ull) return 3u;
    return 2u;
  }

  uint32_t workerWaitMs(bool activeVpu, unsigned inFlight, bool waitingGuest) const
  {
    if (!activeVpu || waitingGuest) return 10u;
    if (highRate && inFlight > 0u) return 2u;
    return 5u;
  }

  bool onDelivered(uint64_t nowUs, uint64_t decodeUs)
  {
    if (decodeUs)
      ewmaDecodeUs = ewmaDecodeUs ? ((ewmaDecodeUs * 7ull + decodeUs) / 8ull) : decodeUs;
    ++delivered;
    bool late = false;
    if (lastDeliverUs && nowUs > lastDeliverUs) {
      const uint64_t interUs = nowUs - lastDeliverUs;
      if (!hasExplicitInterval && delivered <= 4u && interUs >= kMinIntervalUs && interUs <= kMaxIntervalUs) {
        targetIntervalUs = (delivered == 2u) ? interUs : ((targetIntervalUs * 3ull + interUs) / 4ull);
        highRate = (targetIntervalUs <= 20000ull);
      } else {
        const uint64_t deadline = targetIntervalUs + (targetIntervalUs >> 1);
        if (interUs > deadline) {
          ++lateFrames;
          late = true;
        } else if (!hasExplicitInterval && interUs >= kMinIntervalUs && interUs <= kMaxIntervalUs) {
          targetIntervalUs = (targetIntervalUs * 7ull + interUs) / 8ull;
          highRate = (targetIntervalUs <= 20000ull);
        }
      }
    }
    lastDeliverUs = nowUs;
    return late;
  }
};

}  // namespace cadence
}  // namespace pianovideo
