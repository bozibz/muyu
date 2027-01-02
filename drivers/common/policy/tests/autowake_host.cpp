// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit test for Sm8750Policy's kIOPMSettingAutoWakeCalendarKey epoch conversion.
// Tests the exact wakeSecond() block extracted from Sm8750Policy.cpp by run-host-tests.sh.
#include <cassert>
#include <cstdint>
#include <cstdio>

#include "autowake_epoch.inc"

static void testEpochConversion()
{
  // Unix epoch base (note: 0 is also sentinel for clear/invalid in piano_sleep_alarm).
  assert(wakeSecond(1970u, 1u, 1u, 0u, 0u, 0u) == 0u);
  assert(wakeSecond(1970u, 1u, 1u, 0u, 0u, 1u) == 1u);

  // Known UTC timestamps (cross-checked with `date -u`).
  assert(wakeSecond(2000u, 2u, 29u, 12u, 0u, 0u) == 951825600u);   // 400-year leap day
  assert(wakeSecond(2026u, 12u, 24u, 18u, 51u, 56u) == 1798138316u);
  assert(wakeSecond(2028u, 2u, 29u, 23u, 59u, 59u) == 1835481599u); // 4-year leap day
  assert(wakeSecond(2028u, 3u, 1u, 0u, 0u, 0u) == 1835481600u);

  // Century non-leap year (2100).
  assert(wakeSecond(2100u, 2u, 29u, 0u, 0u, 0u) == 0u);
  assert(wakeSecond(2100u, 3u, 1u, 0u, 0u, 0u) - wakeSecond(2100u, 2u, 28u, 23u, 59u, 59u) == 1u);

  // 32-bit unsigned epoch boundary (no wraparound past UINT32_MAX).
  assert(wakeSecond(2106u, 2u, 7u, 6u, 28u, 15u) == UINT32_MAX);
  assert(wakeSecond(2106u, 2u, 7u, 6u, 28u, 16u) == 0u);
}

static void testClearAndInvalid()
{
  // Clear / cancel sentinel (year == 0).
  assert(wakeSecond(0u, 0u, 0u, 0u, 0u, 0u) == 0u);
  assert(wakeSecond(0u, 12u, 25u, 8u, 0u, 0u) == 0u);

  // Pre-epoch rejected.
  assert(wakeSecond(1969u, 12u, 31u, 23u, 59u, 59u) == 0u);

  // Invalid month/day/time fields rejected.
  assert(wakeSecond(2026u, 0u, 1u, 0u, 0u, 0u) == 0u);
  assert(wakeSecond(2026u, 13u, 1u, 0u, 0u, 0u) == 0u);
  assert(wakeSecond(2026u, 1u, 0u, 0u, 0u, 0u) == 0u);
  assert(wakeSecond(2026u, 1u, 32u, 0u, 0u, 0u) == 0u);
  assert(wakeSecond(2026u, 4u, 31u, 0u, 0u, 0u) == 0u);
  assert(wakeSecond(2026u, 2u, 29u, 0u, 0u, 0u) == 0u);
  assert(wakeSecond(2026u, 12u, 27u, 24u, 0u, 0u) == 0u);
  assert(wakeSecond(2026u, 12u, 27u, 0u, 60u, 0u) == 0u);
  assert(wakeSecond(2026u, 12u, 27u, 0u, 0u, 60u) == 0u);
}

int main()
{
  testEpochConversion();
  testClearAndInvalid();
  std::printf("autowake_host: all passed\n");
  return 0;
}
