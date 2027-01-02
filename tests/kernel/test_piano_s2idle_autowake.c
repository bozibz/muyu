/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Host unit tests for SM8635 s2idle scheduled wake (pmset schedule wake /
 * kIOPMSettingAutoWakeCalendarKey -> piano_sleep_alarm -> PMK8550 RTC alarm).
 * Covers local/muyu-sm8635-s2idle-autowake.patch.
 *
 * SM8635 RTC alarm wake behavior remains 待对照 muyu 实时 FDT/厂商模块核实.
 *
 * Build & run (against post-series patched osfmk/arm64 headers):
 *   cc -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion \
 *      -fsanitize=address,undefined -I<patched-arm64-dir> \
 *      tests/kernel/test_piano_s2idle_autowake.c -o /tmp/test_piano_s2idle_autowake \
 *      && /tmp/test_piano_s2idle_autowake
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "piano_pm_policy.h"
#include "piano_s2idle_policy.h"

static void
test_future_and_max_cap(void)
{
	const uint64_t now = 1798138316ULL; /* 2026-12-24 18:51:56 UTC */

	/* No piano-sleep-max: wake exactly at scheduled delta. */
	assert(piano_pm_timer(0u, (uint32_t)(now + 60u), now) == 60u);
	assert(piano_pm_timer(0u, (uint32_t)(now + 1u), now) == 1u);

	/* Scheduled sooner than piano-sleep-max: scheduled wins. */
	assert(piano_pm_timer(90u, (uint32_t)(now + 60u), now) == 60u);

	/* Scheduled later than piano-sleep-max: max wins. */
	assert(piano_pm_timer(30u, (uint32_t)(now + 60u), now) == 30u);

	/* Equal delta: returns max_s cleanly. */
	assert(piano_pm_timer(60u, (uint32_t)(now + 60u), now) == 60u);
}

static void
test_past_clear_and_cancel(void)
{
	const uint64_t now = 1798138316ULL;

	/* Cleared / cancelled alarm (0): fall back to max_s (or 0 = never). */
	assert(piano_pm_timer(0u, 0u, now) == 0u);
	assert(piano_pm_timer(45u, 0u, now) == 45u);

	/* Exact-now alarm: treated as already rung / ignored. */
	assert(piano_pm_timer(0u, (uint32_t)now, now) == 0u);
	assert(piano_pm_timer(45u, (uint32_t)now, now) == 45u);

	/* Past alarm: ignored, never wraps around to ~UINT32_MAX. */
	assert(piano_pm_timer(0u, (uint32_t)(now - 1u), now) == 0u);
	assert(piano_pm_timer(0u, (uint32_t)(now - 3600u), now) == 0u);
	assert(piano_pm_timer(30u, (uint32_t)(now - 3600u), now) == 30u);
}

static void
test_epoch_boundaries(void)
{
	/* Post-2038 UTC seconds and UINT32_MAX. */
	const uint64_t y2040 = 2208988800ULL;
	assert(piano_pm_timer(0u, (uint32_t)(y2040 + 120u), y2040) == 120u);
	assert(piano_pm_timer(0u, UINT32_MAX, UINT32_MAX - 500u) == 500u);
	assert(piano_pm_timer(0u, UINT32_MAX, UINT32_MAX) == 0u);
	assert(piano_pm_timer(0u, UINT32_MAX, (uint64_t)UINT32_MAX + 10ULL) == 0u);

	/* Very long future alarm is clamped safely for the signed 32-bit RTC delta check. */
	const uint32_t timer_s = piano_pm_timer(0u, UINT32_MAX, 1000ULL);
	assert(timer_s == UINT32_MAX - 1000u);
	const uint32_t rtc_now = 0x10000000u;
	const uint32_t final_s = piano_s2idle_rtc_final(rtc_now, timer_s);
	assert((int32_t)(final_s - rtc_now) == (int32_t)PIANO_S2IDLE_RTC_MAX_DELTA_S);
}

static void
test_rtc_feed_and_lifecycle(void)
{
	/* Simulate pmset schedule wake (+25 s) with WDT feed every 10 s and max_s = 0. */
	uint32_t alarm_utc = 1798138341u;
	uint64_t now_utc = 1798138316ULL;
	uint32_t timer_s = piano_pm_timer(0u, alarm_utc, now_utc);
	assert(timer_s == 25u);

	const uint32_t rtc_start = 50000u;
	const uint32_t final_s = piano_s2idle_rtc_final(rtc_start, timer_s);
	assert(final_s == rtc_start + 25u);

	/* First alarm is a 10 s WDT feed. */
	uint32_t target = piano_s2idle_rtc_target(rtc_start, final_s, true, PIANO_S2IDLE_RTC_FEED_S);
	assert(target == rtc_start + 10u);
	assert(piano_s2idle_rtc_is_feed(target, final_s, true));

	/* Second alarm is a 10 s WDT feed at +20 s. */
	target = piano_s2idle_rtc_target(target, final_s, true, PIANO_S2IDLE_RTC_FEED_S);
	assert(target == rtc_start + 20u);
	assert(piano_s2idle_rtc_is_feed(target, final_s, true));

	/* Third alarm is the final scheduled wake at +25 s. */
	target = piano_s2idle_rtc_target(target, final_s, true, PIANO_S2IDLE_RTC_FEED_S);
	assert(target == final_s);
	assert(!piano_s2idle_rtc_is_feed(target, final_s, true));

	/* Early power-key wake at +8 s: next suspend keeps the remaining 17 s. */
	assert(piano_pm_timer(0u, alarm_utc, now_utc + 8u) == 17u);

	/* Wake after scheduled time passed (+30 s): next suspend ignores stale alarm. */
	assert(piano_pm_timer(0u, alarm_utc, now_utc + 30u) == 0u);

	/* Explicit cancel (piano_sleep_alarm(0)): clears immediately even if time is in future. */
	alarm_utc = 0u;
	assert(piano_pm_timer(0u, alarm_utc, now_utc) == 0u);
	assert(piano_s2idle_rtc_final(rtc_start, 0u) == 0u);

	/* Without WDT feeding, alarm targets final_s directly. */
	assert(piano_s2idle_rtc_target(rtc_start, final_s, false, PIANO_S2IDLE_RTC_FEED_S) == final_s);
}

int
main(void)
{
	test_future_and_max_cap();
	test_past_clear_and_cancel();
	test_epoch_boundaries();
	test_rtc_feed_and_lifecycle();
	printf("test_piano_s2idle_autowake: all passed\n");
	return 0;
}
