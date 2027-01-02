// SPDX-License-Identifier: BSD-2-Clause-Patent
// Power key policy hook (portable, no kernel headers):
//   - No Sm8750Policy (hold == false): pass-through (Power down/up reported directly to macOS).
//   - Acting Sm8750Policy present (hold == true): press is held up to kLongPressMs (600 ms);
//     >= 600 ms reports long-press Power down/up to macOS; < 600 ms asks Sm8750Policy on release
//     (unless combined with another button such as Volume Up/Down), falling back to a macOS Power pulse if refused.
#ifndef MUYU_INPUT_POWER_KEY_H
#define MUYU_INPUT_POWER_KEY_H
#include <stdint.h>
#include "HidReports.h"

namespace pianoinput {

constexpr uint32_t kLongPressMs = 600u;

enum class PowerStep : uint8_t { none, ask };

class PowerKey {
 public:
  PowerStep update(bool down, bool hold, uint64_t ms, uint32_t *heldMs, bool combo = false)
  {
    switch (state_) {
    case State::up:
      if (!down) return PowerStep::none;
      if (hold) {
        state_ = State::held;
        since_ = ms;
        comboSeen_ = combo;
      } else {
        state_ = State::passThrough;
        reported_ = true;
      }
      return PowerStep::none;
    case State::held:
      if (combo) comboSeen_ = true;
      if (down) {
        if (ms >= since_ && ms - since_ >= kLongPressMs) {
          state_ = State::longPress;
          reported_ = true;
          comboSeen_ = false;
          ++longPresses_;
        }
        return PowerStep::none;
      }
      state_ = State::up;
      if (comboSeen_) {
        comboSeen_ = false;
        ++comboSuppressed_;
        return PowerStep::none;
      }
      *heldMs = uint32_t(ms >= since_ ? (ms - since_ > 0xffffffffull ? 0xffffffffull : ms - since_) : 0u);
      ++shortPresses_;
      return PowerStep::ask;
    case State::longPress:
    case State::passThrough:
      if (!down) {
        state_ = State::up;
        reported_ = false;
        comboSeen_ = false;
      }
      return PowerStep::none;
    }
    return PowerStep::none;
  }

  uint8_t report(uint8_t down, uint8_t mask) const
  {
    return uint8_t((down & mask & ~kKeyPower) | (reported_ && (mask & kKeyPower) ? kKeyPower : 0u));
  }

  bool starts(bool down) const { return down && state_ == State::up; }
  bool reported() const { return reported_; }
  bool holding() const { return state_ == State::held; }
  void reset()
  {
    state_ = State::up;
    reported_ = false;
    comboSeen_ = false;
  }
  uint32_t shortPresses() const { return shortPresses_; }
  uint32_t longPresses() const { return longPresses_; }
  uint32_t comboSuppressed() const { return comboSuppressed_; }

 private:
  enum class State : uint8_t { up, passThrough, held, longPress };
  State state_ = State::up;
  uint64_t since_ = 0;
  bool reported_ = false;
  bool comboSeen_ = false;
  uint32_t shortPresses_ = 0, longPresses_ = 0, comboSuppressed_ = 0;
};

}  // namespace pianoinput
#endif
