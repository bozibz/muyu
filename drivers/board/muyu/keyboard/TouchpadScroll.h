// SPDX-License-Identifier: BSD-2-Clause-Patent
// Project fallback for a relative mouse sink with no hardware wheel report.
// Feed only complete, filtered 0x19 scans in raw touchpad coordinates.
#pragma once

#include "Wn8030Protocol.h"

namespace muyukb {

class TouchpadScroll {
 public:
  void reset() { *this = TouchpadScroll{}; }

  // True consumes pointer movement (including a zero wheel). The caller
  // resets its single-finger baseline and still forwards any button-up.
  // Never consume a physical press or drag. Reset on sink/link changes.
  bool update(const TouchpadReport &report, uint32_t nowMs, int16_t &wheel) {
    wheel = 0;
    if (report.buttons || report.count < 2) {
      reset();
      return false;
    }
    if (nowMs - lastMs_ > kMtPointerGapMs) reset();
    lastMs_ = nowMs;
    if (blocked_) return true;
    if (report.count != 2 || report.fingers[2].tip) return block();
    const auto &a = report.fingers[0];
    const auto &b = report.fingers[1];
    if (!eligible(a) || !eligible(b) || a.id == b.id) return block();

    // Stable ID order keeps a slot permutation from reversing the span.
    const Pair p = a.id < b.id ? Pair{a, b} : Pair{b, a};
    const int32_t spanX = int32_t(p.a.x) - p.b.x;
    const int32_t spanY = int32_t(p.a.y) - p.b.y;
    const uint32_t span = square(spanX, spanY);
    if (!span || span >= kTwoFingerGestureDis) return block();
    if (!tracking_ || p.a.id != origin_.a.id || p.b.id != origin_.b.id) return start(p);

    const int32_t stepA = int32_t(p.a.y) - previous_.a.y;
    const int32_t stepB = int32_t(p.b.y) - previous_.b.y;
    previous_ = p;
    const int32_t ax = int32_t(p.a.x) - origin_.a.x;
    const int32_t bx = int32_t(p.b.x) - origin_.b.x;
    const int32_t ay = int32_t(p.a.y) - origin_.a.y;
    const int32_t by = int32_t(p.b.y) - origin_.b.y;
    // A changing span, opposite motion, a palm or a third contact
    // disqualifies this group. Do not rearm mid-pinch or mid-swipe.
    if (ax * bx < 0 || stepA * stepB < 0 || square(ax - bx, ay - by) > kTwoPinchDisLimit)
      return block();
    if (direction_ && (stepA * direction_ < 0 || stepB * direction_ < 0)) return start(p);
    if (!ay || !by) return true;
    if (ay * by < 0) return block();
    direction_ = ay < 0 ? -1 : 1;
    const int32_t travel = magnitude(ay) < magnitude(by) ? magnitude(ay) : magnitude(by);
    if (uint32_t(travel * travel) <= kTwoSwipeDisLimit) return true;
    if (magnitude(ax) >= travel || magnitude(bx) >= travel ||
        square(ax - bx, ay - by) * 4u > uint32_t(travel * travel)) return block();

    // Local conversion policy, not a controller constant. Keep sub-notch
    // motion in the cumulative displacement of the slower finger. The host
    // owns natural scrolling. Raw increasing Y produces a negative wheel.
    const int32_t steps = direction_ * (travel / kCountsPerStep);
    wheel = int16_t(previousSteps_ - steps);
    previousSteps_ = steps;
    return true;
  }

 private:
  static constexpr int32_t kCountsPerStep = 51;
  static_assert((kCountsPerStep - 1) * (kCountsPerStep - 1) <= kTwoSwipeDisLimit &&
                kCountsPerStep * kCountsPerStep > kTwoSwipeDisLimit);
  static_assert(16ull * (uint64_t(kTouchpadMaxX) * kTouchpadMaxX +
                         uint64_t(kTouchpadMaxY) * kTouchpadMaxY) <= INT32_MAX);
  struct Pair {
    TouchpadFinger a{}, b{};
  };
  Pair origin_{}, previous_{};
  uint32_t lastMs_ = 0;
  int32_t direction_ = 0;
  int32_t previousSteps_ = 0;
  bool tracking_ = false, blocked_ = false;

  static bool eligible(const TouchpadFinger &f) {
    return f.tip && f.inRange && f.valid && f.x <= kTouchpadMaxX && f.y <= kTouchpadMaxY;
  }

  static int32_t magnitude(int32_t x) { return x < 0 ? -x : x; }
  static uint32_t square(int32_t x, int32_t y) { return uint32_t(x * x + y * y); }

  bool block() {
    blocked_ = true;
    return true;
  }

  bool start(const Pair &p) {
    tracking_ = true;
    origin_ = previous_ = p;
    direction_ = previousSteps_ = 0;
    return true;
  }
};

} // namespace muyukb
