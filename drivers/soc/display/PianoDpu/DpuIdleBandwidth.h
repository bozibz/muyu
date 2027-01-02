// SPDX-License-Identifier: BSD-2-Clause-Patent
// Only the slices worker owns this transaction. VFP idle doubles the gap
// between scans. An active line is fetched just as quickly at either rate.
#pragma once
#include <stdint.h>

namespace pianodpu {
namespace idlerefresh {

enum class VoteResult : uint8_t { Unchanged, Partial, Applied };

struct Bandwidth {
  bool restorePending = false;
  bool disabled = false;
  uint32_t failures = 0;

  // A failure can leave either service at its previous vote. Keep the
  // obligation until both have acknowledged a full-rate request.
  template <class Vote>
  bool restore(Vote vote)
  {
    if (!restorePending) return true;
    if (vote(120u) != VoteResult::Applied) {
      ++failures;
      disabled = true;
      return false;
    }
    restorePending = false;
    return true;
  }

  template <class Vote>
  void afterVerifiedDrop(unsigned hz, Vote vote)
  {
    if (hz != 60u || disabled || restorePending) return;
    const auto result = vote(60u);
    restorePending = result != VoteResult::Unchanged;
    if (result != VoteResult::Applied) {
      disabled = true;
      ++failures;
      (void)restore(vote);
    }
  }
};

constexpr uint64_t scanPeak(uint64_t activeBytesPerSec) {
  return (activeBytesPerSec * 3u + 1u) / 2u;
}

}  // namespace idlerefresh
}  // namespace pianodpu
