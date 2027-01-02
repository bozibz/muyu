// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/UniXNU/ShengUfs, CompletionWait.h (BSD-2-Clause-Patent);
// adaptive deep-queue spin cutoff migrated from caihong v110.
//
// What a command's completion wait does between two polls (hostAsyncWaitDirect / hostWaitPolled).
// The port supplies the elapsed time of the wait, whether the completion interrupt serves the host,
// whether this thread may block, whether preemption is pending on this CPU, and live busy slots.
//
// Modes (boot-arg / MuyuConfig "native-ufs-wait"):
//   Spin (1, default)  poll without blocking for the adaptive spin budget (native-ufs-spin-us,
//                      default 80 us, capped at 500 us), then sleep until the completion interrupt.
//                      Each pause is one WFE, which ARM's generic timer event stream ends within
//                      about a microsecond. Ends early into Sleep when preemption is pending or
//                      busySlots >= kUfsAdaptiveSpinBusySlots (6).
//   Paced (0)          pause with IODelay(2) for the spin budget, then sleep.
//   Sleep (2)          sleep until the completion interrupt from the first pause on.
// Without the interrupt, with interrupts masked, or with preemption disabled, the wait cannot
// sleep and pauses with IODelay(2), which spins safely in those contexts (e.g. early boot / panic).
#ifndef NATIVE_UFS_COMPLETION_WAIT_H
#define NATIVE_UFS_COMPLETION_WAIT_H

#include <stdint.h>

enum class UfsWaitStep { Pause, Spin, Sleep };

static constexpr uint32_t kUfsWaitPaced = 0U;
static constexpr uint32_t kUfsWaitSpin  = 1U;
static constexpr uint32_t kUfsWaitSleep = 2U;

static constexpr uint32_t kUfsDefaultSpinUs = 80U;
static constexpr uint32_t kUfsMaxSpinUs     = 500U;

static inline uint32_t ufsClampSpinUs (uint32_t spinUs)
{
  return spinUs > kUfsMaxSpinUs ? kUfsMaxSpinUs : spinUs;
}

static inline uint32_t ufsWaitModeNorm (uint32_t mode)
{
  return mode <= kUfsWaitSleep ? mode : kUfsWaitSpin;
}

static inline UfsWaitStep ufsWaitStep (uint32_t mode, bool interruptMode, bool canBlock,
                                       bool preemptPending, uint64_t elapsed, uint64_t spinTicks)
{
  if (!interruptMode || !canBlock) return UfsWaitStep::Pause;
  if (mode == kUfsWaitSleep || elapsed >= spinTicks) return UfsWaitStep::Sleep;
  if (mode == kUfsWaitPaced) return UfsWaitStep::Pause;
  return preemptPending ? UfsWaitStep::Sleep : UfsWaitStep::Spin;
}

// Adaptive spin cutoff (caihong v110): under deep queue depth (>= 6 concurrent busy UFS slots),
// drop spin budget to 0 so waiting threads block immediately on the completion IRQ instead of
// burning CPU cycles and starving other cores, while keeping QD=1..5 polling fast.
static constexpr uint32_t kUfsAdaptiveSpinBusySlots = 6U;
static inline uint64_t ufsAdaptiveSpinTicks (uint64_t baseSpinTicks, uint32_t busySlots)
{
  return busySlots >= kUfsAdaptiveSpinBusySlots ? 0ULL : baseSpinTicks;
}

// Completion time histogram ranges: <50, <100, <200, <400 us, longer.
static constexpr unsigned kUfsWaitRanges = 5U;
static inline unsigned ufsWaitRange (uint64_t us)
{
  return us < 50 ? 0U : us < 100 ? 1U : us < 200 ? 2U : us < 400 ? 3U : 4U;
}

#endif  // NATIVE_UFS_COMPLETION_WAIT_H
