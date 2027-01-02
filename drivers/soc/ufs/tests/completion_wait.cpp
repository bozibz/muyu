// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for CompletionWait.h (adapted from ShengUfs/CompletionWait.h + caihong v110):
//   - UfsWaitStep transitions for Spin (1), Paced (0), Sleep (2), non-IRQ, non-blocking, preemption pending
//   - Adaptive spin cutoff at kUfsAdaptiveSpinBusySlots (6)
//   - Spin budget clamp (kUfsMaxSpinUs = 500) and mode normalization
//   - Histogram range buckets (ufsWaitRange)
//   - Simulated bounded wait loop verifying both early completion and timeout termination
#include <cassert>
#include <cstdint>
#include <cstdio>
#include "../CompletionWait.h"

int main ()
{
  // Mode normalization and spin budget clamp.
  assert (ufsWaitModeNorm (0) == kUfsWaitPaced);
  assert (ufsWaitModeNorm (1) == kUfsWaitSpin);
  assert (ufsWaitModeNorm (2) == kUfsWaitSleep);
  assert (ufsWaitModeNorm (3) == kUfsWaitSpin);
  assert (ufsWaitModeNorm (0xffffffffU) == kUfsWaitSpin);
  assert (ufsClampSpinUs (0) == 0);
  assert (ufsClampSpinUs (80) == 80);
  assert (ufsClampSpinUs (kUfsMaxSpinUs) == kUfsMaxSpinUs);
  assert (ufsClampSpinUs (kUfsMaxSpinUs + 1) == kUfsMaxSpinUs);
  assert (ufsClampSpinUs (0xffffffffU) == kUfsMaxSpinUs);

  // Without interrupt mode or without blocking permission, wait MUST always Pause (never Sleep or WFE-hang).
  for (uint32_t mode = 0; mode <= 2; ++mode) {
    assert (ufsWaitStep (mode, false, true, false, 0, 100) == UfsWaitStep::Pause);
    assert (ufsWaitStep (mode, false, true, true, 200, 100) == UfsWaitStep::Pause);
    assert (ufsWaitStep (mode, true, false, false, 0, 100) == UfsWaitStep::Pause);
    assert (ufsWaitStep (mode, true, false, true, 200, 100) == UfsWaitStep::Pause);
    assert (ufsWaitStep (mode, false, false, false, 0, 100) == UfsWaitStep::Pause);
  }

  // Sleep mode sleeps immediately on the first poll when interrupt-capable & blockable.
  assert (ufsWaitStep (kUfsWaitSleep, true, true, false, 0, 100) == UfsWaitStep::Sleep);
  assert (ufsWaitStep (kUfsWaitSleep, true, true, true, 0, 100) == UfsWaitStep::Sleep);

  // Spin mode (default): WFE while elapsed < spinTicks and no preemption pending; Sleep on deadline or preemption.
  assert (ufsWaitStep (kUfsWaitSpin, true, true, false, 0, 80) == UfsWaitStep::Spin);
  assert (ufsWaitStep (kUfsWaitSpin, true, true, false, 79, 80) == UfsWaitStep::Spin);
  assert (ufsWaitStep (kUfsWaitSpin, true, true, false, 80, 80) == UfsWaitStep::Sleep);
  assert (ufsWaitStep (kUfsWaitSpin, true, true, false, 200, 80) == UfsWaitStep::Sleep);
  assert (ufsWaitStep (kUfsWaitSpin, true, true, true, 0, 80) == UfsWaitStep::Sleep);
  assert (ufsWaitStep (kUfsWaitSpin, true, true, true, 40, 80) == UfsWaitStep::Sleep);
  assert (ufsWaitStep (kUfsWaitSpin, true, true, false, 0, 0) == UfsWaitStep::Sleep);

  // Paced mode: Pause while elapsed < spinTicks, then Sleep (even if preemption pending -> Pause until budget ends).
  assert (ufsWaitStep (kUfsWaitPaced, true, true, false, 0, 80) == UfsWaitStep::Pause);
  assert (ufsWaitStep (kUfsWaitPaced, true, true, false, 79, 80) == UfsWaitStep::Pause);
  assert (ufsWaitStep (kUfsWaitPaced, true, true, false, 80, 80) == UfsWaitStep::Sleep);
  assert (ufsWaitStep (kUfsWaitPaced, true, true, true, 10, 80) == UfsWaitStep::Pause);

  // Adaptive spin cutoff at busySlots >= 6 (caihong v110).
  assert (kUfsAdaptiveSpinBusySlots == 6U);
  for (uint32_t qd = 0; qd < 6U; ++qd) {
    assert (ufsAdaptiveSpinTicks (80, qd) == 80);
    assert (ufsWaitStep (kUfsWaitSpin, true, true, false, 10, ufsAdaptiveSpinTicks (80, qd)) == UfsWaitStep::Spin);
  }
  for (uint32_t qd = 6U; qd <= 32U; ++qd) {
    assert (ufsAdaptiveSpinTicks (80, qd) == 0ULL);
    assert (ufsWaitStep (kUfsWaitSpin, true, true, false, 0, ufsAdaptiveSpinTicks (80, qd)) == UfsWaitStep::Sleep);
  }

  // Wait histogram buckets.
  static_assert (kUfsWaitRanges == 5U, "histogram has 5 buckets");
  assert (ufsWaitRange (0) == 0U);
  assert (ufsWaitRange (49) == 0U);
  assert (ufsWaitRange (50) == 1U);
  assert (ufsWaitRange (99) == 1U);
  assert (ufsWaitRange (100) == 2U);
  assert (ufsWaitRange (199) == 2U);
  assert (ufsWaitRange (200) == 3U);
  assert (ufsWaitRange (399) == 3U);
  assert (ufsWaitRange (400) == 4U);
  assert (ufsWaitRange (1000000) == 4U);

  // Simulated bounded completion wait: QD=1 spins briefly via WFE then sleeps; QD=8 sleeps immediately.
  auto simulate = [] (uint32_t mode, uint32_t busySlots, uint64_t completeAtUs, uint64_t timeoutUs) {
    uint64_t now = 0, spins = 0, sleeps = 0, pauses = 0;
    bool completed = false;
    while (now < timeoutUs) {
      if (now >= completeAtUs) { completed = true; break; }
      const uint64_t eff = ufsAdaptiveSpinTicks (kUfsDefaultSpinUs, busySlots);
      const UfsWaitStep s = ufsWaitStep (mode, true, true, false, now, eff);
      if (s == UfsWaitStep::Spin) { ++spins; now += 1; }
      else if (s == UfsWaitStep::Pause) { ++pauses; now += 2; }
      else { ++sleeps; now += 35; }
    }
    struct Result { bool completed; uint64_t spins; uint64_t sleeps; uint64_t pauses; };
    return Result { completed, spins, sleeps, pauses };
  };

  // Fast QD=1 completion (30 us): finishes purely with WFE spins, zero thread_block sleeps.
  const auto rFast = simulate (kUfsWaitSpin, 1, 30, 1000);
  assert (rFast.completed && rFast.spins == 30 && rFast.sleeps == 0 && rFast.pauses == 0);
  // Slow QD=1 completion (200 us): spins 80 us then transitions cleanly to IRQ sleep.
  const auto rSlow = simulate (kUfsWaitSpin, 1, 200, 1000);
  assert (rSlow.completed && rSlow.spins == 80 && rSlow.sleeps > 0 && rSlow.pauses == 0);
  // Deep queue (QD=8): drops straight to IRQ sleep with zero spins.
  const auto rDeep = simulate (kUfsWaitSpin, 8, 200, 1000);
  assert (rDeep.completed && rDeep.spins == 0 && rDeep.sleeps > 0 && rDeep.pauses == 0);
  // Hung device: exits deterministically at timeoutUs.
  const auto rHang = simulate (kUfsWaitSpin, 1, 5000, 500);
  assert (!rHang.completed && rHang.spins == 80 && rHang.sleeps > 0);

  std::printf ("PASS: completion_wait\n");
  return 0;
}
