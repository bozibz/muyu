// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace muyuadsp {

// OS4.0.4.0 qcom_stats.ko and cliffs aop.mbn. The AOP initializes
// 19 rows at +0xb8 and fills 23 vote words at +0xb8+0x138. Android's
// 28-element user buffer extends beyond the words this firmware writes.
struct CliffsDdrStats {
  static constexpr uint64_t kBase = 0xc3f0000u;
  static constexpr uint32_t kWindow = 0x400u, kOffset = 0xb8u;
  static constexpr uint32_t kModes = 19, kVotes = 23, kVoteIndex = 2 + 4 * kModes;
  static constexpr uint32_t kWords = kVoteIndex + kVotes;
  static_assert(kVoteIndex * 4 == 0x138u && kOffset + kWords * 4 <= kWindow, "DDR table bounds");
  uint32_t words[kWords] = {};
  uint64_t ticks = 0;
  int syncRc = -1, voteRc = -1;
  bool valid = false;

  // Never alter live votes. These two stock messages request telemetry.
  // QMP consumption alone does not guarantee a fresh firmware sample.
  template <class Send, class Read, class Clock>
  void capture(Send send, Read read, Clock now)
  {
    *this = CliffsDdrStats{};
    if (read(kOffset) != 0xa1157a75u || read(kOffset + 4) != kModes) return;
    syncRc = send("{class: ddr, action: freqsync}", 64u);
    if (syncRc) return;
    voteRc = send("{class: ddr, res: drvs_ddr_votes}", 64u);
    if (voteRc) return;
    for (unsigned pass = 0; pass < 3; ++pass) {
      for (unsigned i = 0; i < kWords; ++i) words[i] = read(kOffset + 4u * i);
      unsigned i = 0;
      while (i < kWords && words[i] == read(kOffset + 4u * i)) ++i;
      if (i != kWords) continue;
      ticks = now();
      valid = words[0] == 0xa1157a75u && words[1] == kModes;
      return;
    }
  }
};

}  // namespace muyuadsp
