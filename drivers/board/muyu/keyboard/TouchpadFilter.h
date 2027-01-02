// SPDX-License-Identifier: BSD-2-Clause-Patent
// O81 edge-contact policy shared by the absolute and fallback pointer paths.
// Input is one complete report in raw panel axes, before Y inversion.
#pragma once

#include "Wn8030Protocol.h"

namespace muyukb {

class TouchpadFilter {
 public:
  // These select displacement limits only. They are not gesture events.
  enum class Motion : uint8_t { None, OneSwipe, TwoSwipe, TwoPinch, ThreeSwipe };

  void reset() { *this = TouchpadFilter{}; }
  bool expired(uint32_t nowMs) const {
    return used_ && nowMs - lastMs_ > kMtPointerGapMs;
  }
  Motion candidate() const { return motion_; }
  unsigned pending() const { return count(State::Pending); }
  unsigned shielded() const { return count(State::Shielded); }

  // A valid empty result is a complete scan and must reach the selected
  // output tracker to lift absent contacts. On false, release that tracker
  // and discard the whole group. A count of 4..8 or an orphan continuation
  // is not evidence for any additional physical contacts on this cover.
  bool process(TouchpadReport &packet, uint32_t nowMs) {
    if (!valid(packet)) {
      reset();
      packet = {};
      return false;
    }
    if (expired(nowMs)) reset();

    unsigned tips = 0;
    for (unsigned i = 0; i < packet.count; ++i) tips += packet.fingers[i].tip;
    Slot next[3]{};
    unsigned n = 0;
    for (unsigned i = 0; i < packet.count; ++i) {
      const auto &f = packet.fingers[i];
      if (!f.tip) continue;  // reported lifts and omitted IDs both end the old contact
      const unsigned old = find(f.id);
      // Do not turn a second palm into a lone unconfident contact by
      // removing a nearby edge point. Preserve the downstream lone policy.
      if (!f.valid && tips > 1 && (old == used_ || slots_[old].state != State::Visible)) continue;

      Slot &s = next[n++];
      if (old == used_) {
        s.first = f;
        s.frames = 1;
        s.state = edge(f) ? State::Pending : State::Visible;
      } else {
        s = slots_[old];
        if (s.state == State::Pending) {
          if (++s.frames >= kShieldFrameCountLimit) s.state = State::Shielded;
          else if (!edge(f)) s.state = State::Visible;
        }
      }
      if (packet.buttons) s.state = State::Visible;
      s.current = f;
    }

    // Decide the whole group against one snapshot, independent of report
    // order. Already visible contacts do not have to move to free an edge.
    motion_ = selectMotion(next, n);
    const uint32_t threshold = limit(motion_);
    bool admit = threshold != 0;
    for (unsigned i = 0; i < n; ++i) {
      const auto &s = next[i];
      if (s.state == State::Pending && distance(s.first, s.current) <= threshold) admit = false;
    }
    if (admit) {
      for (unsigned i = 0; i < n; ++i)
        if (next[i].state == State::Pending) next[i].state = State::Visible;
    }

    // Keep a previously visible primary ID ahead of newly admitted contacts.
    // Emit the current sample once, never a delayed landing at an old point.
    for (unsigned i = 1; i < n; ++i) {
      const auto value = next[i];
      unsigned j = i;
      while (j && rank(value) < rank(next[j-1])) {
        next[j] = next[j-1];
        --j;
      }
      next[j] = value;
    }
    TouchpadReport out{};
    out.buttons = packet.buttons;
    for (unsigned i = 0; i < 3; ++i) {
      slots_[i] = next[i];
      if (i < n && next[i].state == State::Visible) out.fingers[out.count++] = next[i].current;
    }
    used_ = n;
    lastMs_ = nowMs;
    packet = out;
    return true;
  }

 private:
  enum class State : uint8_t { Visible, Pending, Shielded };
  struct Slot {
    TouchpadFinger first{}, current{};
    unsigned frames = 0;
    State state = State::Visible;
  };
  Slot slots_[3]{};
  unsigned used_ = 0;
  uint32_t lastMs_ = 0;
  Motion motion_ = Motion::None;

  unsigned count(State state) const {
    unsigned n = 0;
    for (unsigned i = 0; i < used_; ++i) n += slots_[i].state == state;
    return n;
  }

  unsigned find(uint8_t id) const {
    for (unsigned i = 0; i < used_; ++i)
      if (slots_[i].current.id == id) return i;
    return used_;
  }

  unsigned rank(const Slot &s) const {
    const unsigned old = find(s.current.id);
    if (old < used_ && slots_[old].state == State::Visible) return old;
    return 3u + s.current.id;
  }

  static bool valid(const TouchpadReport &p) {
    if (p.count > 3 || (p.buttons & ~3u)) return false;
    for (unsigned i = 0; i < 3; ++i) {
      const auto &f = p.fingers[i];
      if (i >= p.count) {
        if (f.tip) return false;
        continue;
      }
      if (f.tip && (f.x > kTouchpadMaxX || f.y > kTouchpadMaxY)) return false;
      for (unsigned j = 0; j < i; ++j)
        if (f.id == p.fingers[j].id) return false;
    }
    return true;
  }

  static bool edge(const TouchpadFinger &f) {
    // Coordinates have already been bounded against the panel maxima.
    static_assert(kEdgeLeftMin == 0 && kEdgeRightMax == kTouchpadMaxX &&
                  kEdgeTopMin == 0 && kEdgeBottomMax == kTouchpadMaxY);
    return f.x <= kEdgeLeftMax || f.x >= kEdgeRightMin ||
           f.y <= kEdgeTopMax || f.y >= kEdgeBottomMin;
  }

  static uint32_t distance(const TouchpadFinger &a, const TouchpadFinger &b) {
    static_assert(uint64_t(kTouchpadMaxX) * kTouchpadMaxX +
                  uint64_t(kTouchpadMaxY) * kTouchpadMaxY <= INT32_MAX);
    const int32_t dx = int32_t(a.x) - int32_t(b.x);
    const int32_t dy = int32_t(a.y) - int32_t(b.y);
    return uint32_t(dx * dx + dy * dy);
  }

  static Motion selectMotion(const Slot *slots, unsigned n) {
    const TouchpadFinger *active[3]{};
    unsigned fingers = 0;
    for (unsigned i = 0; i < n; ++i)
      if (slots[i].state != State::Shielded) active[fingers++] = &slots[i].current;
    if (fingers == 3) return Motion::ThreeSwipe;
    if (fingers == 2) return distance(*active[0], *active[1]) < kTwoFingerGestureDis ?
                          Motion::TwoSwipe : Motion::TwoPinch;
    return fingers ? Motion::OneSwipe : Motion::None;
  }

  static uint32_t limit(Motion motion) {
    switch (motion) {
      case Motion::OneSwipe: return kOneSwipeDisLimit;
      case Motion::TwoSwipe: return kTwoSwipeDisLimit;
      case Motion::TwoPinch: return kTwoPinchDisLimit;
      case Motion::ThreeSwipe: return kThreeSwipeDisLimit;
      case Motion::None: return 0;
    }
    return 0;
  }
};

} // namespace muyukb
