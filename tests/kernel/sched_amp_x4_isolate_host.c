/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Host unit tests for osfmk/kern/sched_amp_x4_isolate.h
 * (kernel/patches/xnu-12377.121.6/local/muyu-sm8635-x4-prime-isolation.patch).
 *
 * Driven automatically by tests/kernel/test_sched_amp_x4_isolate.py
 * (via python3 -B tools/host-tests.py --sanitize --run kernel), or standalone:
 *   cc -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion \
 *      -Wsign-conversion -fsanitize=address,undefined -I<patched-kern-dir> \
 *      tests/kernel/sched_amp_x4_isolate_host.c -o /tmp/test_sched_amp_x4_isolate \
 *      && /tmp/test_sched_amp_x4_isolate
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "sched_amp_x4_isolate.h"

static const uint64_t SM8635_X4_MASK = (1ULL << 7);
static const uint64_t SM8635_P_MASK = 0x78ULL;  /* CPU 3..6 */
static const uint64_t SM8635_PX_MASK = 0xf8ULL; /* CPU 3..7 */

static void
test_saturation_detection(void)
{
	/* Lone FG 1T helper: unsaturated (busy <= 2 && runq == 0) && !other_fg_active. */
	assert(sched_amp_x4_is_lone_fg_1t(0ULL, 0, false));
	assert(sched_amp_x4_is_lone_fg_1t(1ULL << 3, 0, false));
	assert(sched_amp_x4_is_lone_fg_1t(1ULL << 7, 0, false));
	/* 1 FG on P-core + 1 kernel/WindowServer/BG on another P-core (busy=2, other_fg=false). */
	assert(sched_amp_x4_is_lone_fg_1t((1ULL << 3) | (1ULL << 4), 0, false));
	assert(sched_amp_x4_is_lone_fg_1t((1ULL << 3) | (1ULL << 7), 0, false));
	/* >= 2 FG user threads (other_fg=true) -> NOT lone FG 1T. */
	assert(!sched_amp_x4_is_lone_fg_1t((1ULL << 3) | (1ULL << 4), 0, true));
	assert(!sched_amp_x4_is_lone_fg_1t((1ULL << 3) | (1ULL << 7), 0, true));
	assert(!sched_amp_x4_is_lone_fg_1t(1ULL << 3, 0, true));
	/* Saturated (busy >= 3 or runq > 0) or negative runq -> NOT lone FG 1T. */
	assert(!sched_amp_x4_is_lone_fg_1t((1ULL << 3) | (1ULL << 4) | (1ULL << 5), 0, false));
	assert(!sched_amp_x4_is_lone_fg_1t(SM8635_P_MASK, 0, false));
	assert(!sched_amp_x4_is_lone_fg_1t(1ULL << 3, 1, false));
	assert(!sched_amp_x4_is_lone_fg_1t((1ULL << 3) | (1ULL << 4), 1, false));
	assert(!sched_amp_x4_is_lone_fg_1t(1ULL << 3, -1, false));

	/* Unsaturated: 0..2 busy P/X cores and empty runq (1T-2T foreground burst). */
	assert(!sched_amp_x4_pset_is_saturated(0ULL, 0));
	assert(!sched_amp_x4_pset_is_saturated(1ULL << 7, 0));
	assert(!sched_amp_x4_pset_is_saturated(1ULL << 3, 0));
	assert(!sched_amp_x4_pset_is_saturated((1ULL << 3) | (1ULL << 7), 0));
	assert(!sched_amp_x4_pset_is_saturated((1ULL << 3) | (1ULL << 4), 0));

	/* Saturated: 3+ busy P/X cores even with empty runq (3T-5T active). */
	assert(sched_amp_x4_pset_is_saturated((1ULL << 3) | (1ULL << 4) | (1ULL << 5), 0));
	assert(sched_amp_x4_pset_is_saturated(SM8635_P_MASK, 0));
	assert(sched_amp_x4_pset_is_saturated(SM8635_PX_MASK, 0));

	/* Saturated: any queued runq work even if busy <= 2. */
	assert(sched_amp_x4_pset_is_saturated(0ULL, 1));
	assert(sched_amp_x4_pset_is_saturated(1ULL << 7, 1));
	assert(sched_amp_x4_pset_is_saturated((1ULL << 3) | (1ULL << 7), 2));

	/* Negative runq_count fails safe to busy-mask check without UB. */
	assert(!sched_amp_x4_pset_is_saturated((1ULL << 3) | (1ULL << 7), -1));
	assert(sched_amp_x4_pset_is_saturated(SM8635_P_MASK, -1));

	/* Excess runq helper for sched_amp_choose_thread(): */
	/* 2T simultaneous wakeup from idle: 2 DISPATCHING, 2 queued -> excess 0 (unsaturated). */
	assert(sched_amp_x4_excess_runq_count(2, (1ULL << 3) | (1ULL << 7)) == 0);
	assert(!sched_amp_x4_pset_is_saturated((1ULL << 3) | (1ULL << 7),
	    sched_amp_x4_excess_runq_count(2, (1ULL << 3) | (1ULL << 7))));

	/* 3T load: 1 RUNNING + 1 DISPATCHING + 2 queued -> excess 1 (saturated). */
	assert(sched_amp_x4_excess_runq_count(2, (1ULL << 7)) == 1);
	assert(sched_amp_x4_pset_is_saturated((1ULL << 3) | (1ULL << 7),
	    sched_amp_x4_excess_runq_count(2, (1ULL << 7))));

	/* 4T/8T load: 4 busy + 1 DISPATCHING + 3 queued -> excess 2 (saturated). */
	assert(sched_amp_x4_excess_runq_count(3, (1ULL << 7)) == 2);
	assert(sched_amp_x4_pset_is_saturated(SM8635_PX_MASK,
	    sched_amp_x4_excess_runq_count(3, (1ULL << 7))));
}

static void
test_classification(void)
{
	/* Kernel threads always AVOID X4. */
	assert(sched_amp_x4_classify(true, 100ULL, SCHED_AMP_X4_TG_UI_APP,
	    SCHED_AMP_X4_PRI_USER_INITIATED, SCHED_AMP_X4_QOS_USER_INITIATED, true) ==
	    SCHED_AMP_X4_AVOID);

	/* Foreground UI_APP / GAME_MODE at normal+ prio -> PREFER; low prio -> AVOID. */
	assert(sched_amp_x4_classify(false, 42ULL, SCHED_AMP_X4_TG_UI_APP,
	    SCHED_AMP_X4_PRI_DEFAULT, 0u, false) == SCHED_AMP_X4_PREFER);
	assert(sched_amp_x4_classify(false, 42ULL, SCHED_AMP_X4_TG_GAME_MODE,
	    SCHED_AMP_X4_PRI_DEFAULT, 0u, false) == SCHED_AMP_X4_PREFER);
	assert(sched_amp_x4_classify(false, 42ULL, SCHED_AMP_X4_TG_UI_APP,
	    SCHED_AMP_X4_PRI_DEFAULT - 1, 0u, false) == SCHED_AMP_X4_AVOID);

	/* WindowServer CRITICAL. */
	assert(sched_amp_x4_classify(false, 7ULL, SCHED_AMP_X4_TG_CRITICAL,
	    SCHED_AMP_X4_PRI_USER_INITIATED, SCHED_AMP_X4_QOS_USER_INITIATED, false) ==
	    SCHED_AMP_X4_CRITICAL);

	/* Background / service thread groups -> AVOID. */
	assert(sched_amp_x4_classify(false, SCHED_AMP_X4_TGID_BACKGROUND, 0u, 37, 5u, true) ==
	    SCHED_AMP_X4_AVOID);
	assert(sched_amp_x4_classify(false, SCHED_AMP_X4_TGID_VM, 0u, 37, 5u, true) ==
	    SCHED_AMP_X4_AVOID);
	assert(sched_amp_x4_classify(false, SCHED_AMP_X4_TGID_IO_STORAGE, 0u, 37, 5u, true) ==
	    SCHED_AMP_X4_AVOID);
	assert(sched_amp_x4_classify(false, SCHED_AMP_X4_TGID_PERF_CONTROLLER, 0u, 37, 5u, true) ==
	    SCHED_AMP_X4_AVOID);
	assert(sched_amp_x4_classify(false, SCHED_AMP_X4_TGID_CELLULAR, 0u, 37, 5u, true) ==
	    SCHED_AMP_X4_AVOID);
	assert(sched_amp_x4_classify(false, 50ULL, SCHED_AMP_X4_TG_EFFICIENT, 37, 5u, true) ==
	    SCHED_AMP_X4_AVOID);
	assert(sched_amp_x4_classify(false, 50ULL, SCHED_AMP_X4_TG_BEST_EFFORT, 37, 5u, true) ==
	    SCHED_AMP_X4_AVOID);

	/* SYSTEM TG avoids unless lone high-QoS 1T user. */
	assert(sched_amp_x4_classify(false, SCHED_AMP_X4_TGID_SYSTEM, 0u, 31, 0u, false) ==
	    SCHED_AMP_X4_AVOID);
	assert(sched_amp_x4_classify(false, SCHED_AMP_X4_TGID_SYSTEM, 0u, 37, 5u, true) ==
	    SCHED_AMP_X4_PREFER);

	/* User coalition: high-QoS or lone 1T -> PREFER; multi-thread default -> NEUTRAL. */
	assert(sched_amp_x4_classify(false, 99ULL, 0u, 31, 0u, true) == SCHED_AMP_X4_PREFER);
	assert(sched_amp_x4_classify(false, 99ULL, 0u, 31, 0u, false) == SCHED_AMP_X4_NEUTRAL);
	assert(sched_amp_x4_classify(false, 99ULL, 0u, 37, 5u, false) == SCHED_AMP_X4_PREFER);

	/* FG user detector. */
	assert(sched_amp_x4_tg_is_fg_user(42ULL, SCHED_AMP_X4_TG_UI_APP));
	assert(sched_amp_x4_tg_is_fg_user(42ULL, SCHED_AMP_X4_TG_GAME_MODE));
	assert(sched_amp_x4_tg_is_fg_user(99ULL, 0u));
	assert(!sched_amp_x4_tg_is_fg_user(99ULL, SCHED_AMP_X4_TG_CRITICAL));
	assert(!sched_amp_x4_tg_is_fg_user(99ULL, SCHED_AMP_X4_TG_EFFICIENT));
	assert(!sched_amp_x4_tg_is_fg_user(SCHED_AMP_X4_TGID_SYSTEM, 0u));
}

static void
test_1t_fg_pins_x4(void)
{
	/* 1T FG thread waking from idle (busy=0, runq=0 -> unsaturated). */
	const bool sat_idle = sched_amp_x4_pset_is_saturated(0ULL, 0);
	assert(!sat_idle);

	/* P-core hint redirects to idle X4. */
	for (int cpu = 3; cpu <= 6; cpu++) {
		assert(!sched_amp_x4_hint_ok(cpu, SM8635_PX_MASK, SM8635_X4_MASK,
		    SCHED_AMP_X4_PREFER, false, sat_idle));
	}
	assert(sched_amp_x4_pick_idle_cpu(SM8635_PX_MASK, SM8635_X4_MASK, 3,
	    SCHED_AMP_X4_PREFER, false) == 7);

	/* X4 hint is kept once pinned. */
	assert(sched_amp_x4_hint_ok(7, SM8635_PX_MASK, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, false, sat_idle));

	/* 1T FG running on P-core while X4 is idle (busy=1, runq=0 -> lone FG 1T): vacate to X4. */
	const uint64_t busy_1t_p = (1ULL << 3);
	const uint64_t busy_1t_x4 = (1ULL << 7);
	const bool sat_1t = sched_amp_x4_pset_is_saturated(busy_1t_p, 0);
	assert(!sat_1t);
	assert(sched_amp_x4_is_lone_fg_1t(busy_1t_p, 0, false));
	assert(sched_amp_x4_should_avoid_running(3, SM8635_PX_MASK & ~busy_1t_p,
	    SM8635_X4_MASK, SCHED_AMP_X4_PREFER, false, busy_1t_p, 0));

	/*
	 * Cold-run 1T scenario (Z76-C): 1 FG PREFER thread on P-core + 1 WindowServer /
	 * kernel / background daemon on another P-core (busy=2, runq=0, other_fg=false)
	 * while X4 is idle -> lone FG thread MUST immediately migrate to idle 3.0 GHz X4!
	 */
	assert(!sched_amp_x4_tg_is_fg_user(7ULL, SCHED_AMP_X4_TG_CRITICAL));
	assert(!sched_amp_x4_tg_is_fg_user(SCHED_AMP_X4_TGID_SYSTEM, 0u));
	assert(!sched_amp_x4_tg_is_fg_user(SCHED_AMP_X4_TGID_BACKGROUND, 0u));
	for (int fg_cpu = 3; fg_cpu <= 6; fg_cpu++) {
		const int bg_cpu = (fg_cpu == 6) ? 3 : (fg_cpu + 1);
		const uint64_t busy_fg_plus_bg = (1ULL << fg_cpu) | (1ULL << bg_cpu);
		const uint64_t idle_with_x4 = SM8635_PX_MASK & ~busy_fg_plus_bg;
		assert(!sched_amp_x4_pset_is_saturated(busy_fg_plus_bg, 0));
		assert(sched_amp_x4_is_lone_fg_1t(busy_fg_plus_bg, 0, false));
		/* Lone FG PREFER on P-core migrates onto idle X4. */
		assert(sched_amp_x4_should_avoid_running(fg_cpu, idle_with_x4,
		    SM8635_X4_MASK, SCHED_AMP_X4_PREFER, false, busy_fg_plus_bg, 0));
		/* Co-running WindowServer (CRITICAL) or kernel/BG (AVOID) stays on P-core. */
		assert(!sched_amp_x4_should_avoid_running(bg_cpu, idle_with_x4,
		    SM8635_X4_MASK, SCHED_AMP_X4_CRITICAL, true, busy_fg_plus_bg, 0));
		assert(!sched_amp_x4_should_avoid_running(bg_cpu, idle_with_x4,
		    SM8635_X4_MASK, SCHED_AMP_X4_AVOID, true, busy_fg_plus_bg, 0));
	}

	/*
	 * Two-step handoff without oscillation:
	 * Step 1: WindowServer/kernel on X4 (CPU 7) + 1 FG PREFER on CPU 3 -> WS/kernel vacates X4.
	 * Step 2: WS/kernel lands on CPU 4, X4 is now idle (busy = CPU 3|4, other_fg = false) ->
	 *         lone FG PREFER on CPU 3 immediately migrates to idle X4 (CPU 7).
	 * Step 3: FG PREFER on X4 (CPU 7) + WS/kernel on CPU 4 -> steady state, both return false.
	 */
	const uint64_t step1_busy = (1ULL << 3) | (1ULL << 7);
	const uint64_t step1_idle = SM8635_PX_MASK & ~step1_busy;
	assert(sched_amp_x4_should_avoid_running(7, step1_idle, SM8635_X4_MASK,
	    SCHED_AMP_X4_CRITICAL, true, step1_busy, 0));
	assert(sched_amp_x4_should_avoid_running(7, step1_idle, SM8635_X4_MASK,
	    SCHED_AMP_X4_AVOID, true, step1_busy, 0));

	const uint64_t step2_busy = (1ULL << 3) | (1ULL << 4);
	const uint64_t step2_idle = SM8635_PX_MASK & ~step2_busy;
	assert(sched_amp_x4_should_avoid_running(3, step2_idle, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, false, step2_busy, 0));

	const uint64_t step3_busy = (1ULL << 4) | (1ULL << 7);
	const uint64_t step3_idle = SM8635_PX_MASK & ~step3_busy;
	assert(!sched_amp_x4_should_avoid_running(7, step3_idle, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, false, step3_busy, 0));
	assert(!sched_amp_x4_should_avoid_running(4, step3_idle, SM8635_X4_MASK,
	    SCHED_AMP_X4_CRITICAL, true, step3_busy, 0));
	assert(!sched_amp_x4_should_avoid_running(4, step3_idle, SM8635_X4_MASK,
	    SCHED_AMP_X4_AVOID, true, step3_busy, 0));

	/* Once running on X4, never bounces back to P-core. */
	assert(!sched_amp_x4_should_avoid_running(7, SM8635_P_MASK,
	    SM8635_X4_MASK, SCHED_AMP_X4_PREFER, false, busy_1t_x4, 0));

	/* Kernel/BG thread (AVOID) steered off X4 onto P-core; vacates X4 when P-core idle. */
	assert(!sched_amp_x4_hint_ok(7, SM8635_PX_MASK, SM8635_X4_MASK,
	    SCHED_AMP_X4_AVOID, true, sat_1t));
	assert(sched_amp_x4_hint_ok(4, SM8635_PX_MASK, SM8635_X4_MASK,
	    SCHED_AMP_X4_AVOID, true, sat_1t));
	int avoid_cpu = sched_amp_x4_pick_idle_cpu(SM8635_PX_MASK, SM8635_X4_MASK, 3,
	    SCHED_AMP_X4_AVOID, true);
	assert(avoid_cpu >= 3 && avoid_cpu <= 6);
	assert(sched_amp_x4_should_avoid_running(7, SM8635_P_MASK,
	    SM8635_X4_MASK, SCHED_AMP_X4_AVOID, true, busy_1t_x4, 0));
	assert(sched_amp_x4_should_strip_prime_active(SCHED_AMP_X4_AVOID, true, sat_1t));

	/* WindowServer (CRITICAL) prefers idle X4 when free (with P-core fallback when
	 * X4 is busy) and yields X4 to P-cores when competing FG user work is active. */
	const uint64_t busy_2t_ws_fg = (1ULL << 3) | (1ULL << 7);
	assert(!sched_amp_x4_hint_ok(7, SM8635_PX_MASK, SM8635_X4_MASK,
	    SCHED_AMP_X4_CRITICAL, true, sat_1t));
	assert(sched_amp_x4_hint_ok(4, SM8635_PX_MASK, SM8635_X4_MASK,
	    SCHED_AMP_X4_CRITICAL, true, sat_1t));
	assert(sched_amp_x4_should_avoid_running(7, SM8635_P_MASK & ~(1ULL << 3),
	    SM8635_X4_MASK, SCHED_AMP_X4_CRITICAL, true, busy_2t_ws_fg, 0));
	assert(sched_amp_x4_should_strip_prime_active(SCHED_AMP_X4_CRITICAL, true, sat_1t));
	int ws_idle_cpu_fg = sched_amp_x4_pick_idle_cpu(SM8635_PX_MASK, SM8635_X4_MASK, 3,
	    SCHED_AMP_X4_CRITICAL, true);
	assert(ws_idle_cpu_fg >= 3 && ws_idle_cpu_fg <= 6);

	/* No competing FG user thread: CRITICAL prefers idle X4, redirecting P-core hints
	 * onto idle X4 when unsaturated, and falls back to P-cores when X4 is busy. */
	assert(sched_amp_x4_hint_ok(7, SM8635_PX_MASK, SM8635_X4_MASK,
	    SCHED_AMP_X4_CRITICAL, false, sat_idle));
	assert(!sched_amp_x4_hint_ok(4, SM8635_PX_MASK, SM8635_X4_MASK,
	    SCHED_AMP_X4_CRITICAL, false, sat_idle));
	assert(sched_amp_x4_hint_ok(4, SM8635_P_MASK, SM8635_X4_MASK,
	    SCHED_AMP_X4_CRITICAL, false, sat_idle));
	assert(sched_amp_x4_hint_ok(4, SM8635_PX_MASK, SM8635_X4_MASK,
	    SCHED_AMP_X4_CRITICAL, false, true));
	assert(sched_amp_x4_pick_idle_cpu(SM8635_PX_MASK, SM8635_X4_MASK, 3,
	    SCHED_AMP_X4_CRITICAL, false) == 7);
	int ws_p_fallback = sched_amp_x4_pick_idle_cpu(SM8635_P_MASK, SM8635_X4_MASK, 3,
	    SCHED_AMP_X4_CRITICAL, false);
	assert(ws_p_fallback >= 3 && ws_p_fallback <= 6);
	assert(!sched_amp_x4_should_avoid_running(7, SM8635_P_MASK,
	    SM8635_X4_MASK, SCHED_AMP_X4_CRITICAL, false, busy_1t_x4, 0));
	assert(!sched_amp_x4_should_strip_prime_active(SCHED_AMP_X4_CRITICAL, false, sat_1t));

	/* When all P-cores are busy and only X4 is idle, AVOID/CRITICAL still fall back to X4. */
	assert(sched_amp_x4_hint_ok(7, SM8635_X4_MASK, SM8635_X4_MASK,
	    SCHED_AMP_X4_AVOID, true, sat_1t));
	assert(sched_amp_x4_hint_ok(7, SM8635_X4_MASK, SM8635_X4_MASK,
	    SCHED_AMP_X4_CRITICAL, false, sat_idle));
	assert(sched_amp_x4_hint_ok(7, SM8635_X4_MASK, SM8635_X4_MASK,
	    SCHED_AMP_X4_CRITICAL, true, sat_1t));
	assert(sched_amp_x4_pick_idle_cpu(SM8635_X4_MASK, SM8635_X4_MASK, 3,
	    SCHED_AMP_X4_CRITICAL, true) == 7);
	assert(sched_amp_x4_pick_idle_cpu(SM8635_X4_MASK, SM8635_X4_MASK, 3,
	    SCHED_AMP_X4_CRITICAL, false) == 7);
}

static void
test_neutral_keeps_idle_x4(void)
{
	/*
	 * SCHED_AMP_X4_NEUTRAL (default-priority user threads, Web Workers, CLI
	 * benchmarks) must NEVER be actively evicted off idle X4:
	 * - hint_ok() always returns true (preserves warm X4 hints as well as P hints)
	 * - pick_idle_cpu() returns -1 (lets normal fallback use idle X4)
	 * - should_avoid_running() returns false on all cores
	 * - should_strip_prime_active() returns false
	 */
	for (int sat = 0; sat <= 1; sat++) {
		for (int fg = 0; fg <= 1; fg++) {
			for (int cpu = 3; cpu <= 7; cpu++) {
				assert(sched_amp_x4_hint_ok(cpu, SM8635_PX_MASK, SM8635_X4_MASK,
				    SCHED_AMP_X4_NEUTRAL, fg != 0, sat != 0));
				assert(sched_amp_x4_hint_ok(cpu, SM8635_X4_MASK, SM8635_X4_MASK,
				    SCHED_AMP_X4_NEUTRAL, fg != 0, sat != 0));
			}
			assert(sched_amp_x4_pick_idle_cpu(SM8635_PX_MASK, SM8635_X4_MASK, 3,
			    SCHED_AMP_X4_NEUTRAL, fg != 0) == -1);
			assert(sched_amp_x4_pick_idle_cpu(SM8635_X4_MASK, SM8635_X4_MASK, 6,
			    SCHED_AMP_X4_NEUTRAL, fg != 0) == -1);
			assert(!sched_amp_x4_should_strip_prime_active(SCHED_AMP_X4_NEUTRAL,
			    fg != 0, sat != 0));
		}
	}
	assert(!sched_amp_x4_should_avoid_running(7, SM8635_P_MASK, SM8635_X4_MASK,
	    SCHED_AMP_X4_NEUTRAL, true, 1ULL << 7, 0));
	assert(!sched_amp_x4_should_avoid_running(3, SM8635_X4_MASK, SM8635_X4_MASK,
	    SCHED_AMP_X4_NEUTRAL, false, 1ULL << 3, 0));
}

static void
test_rt_prefers_pcores_over_x4(void)
{
	/* 1. All P+X cores available & idle -> pick idle P-core (CPU 3..6), NOT X4 (CPU 7). */
	int cpu = sched_amp_x4_pick_rt_cpu(SM8635_PX_MASK, SM8635_PX_MASK, SM8635_X4_MASK);
	assert(cpu == 3);

	/* 2. CPU 3 busy (non-RT), CPU 4..7 idle -> pick idle P-core (CPU 4), NOT busy P or X4. */
	cpu = sched_amp_x4_pick_rt_cpu(SM8635_PX_MASK, SM8635_PX_MASK & ~(1ULL << 3), SM8635_X4_MASK);
	assert(cpu == 4);

	/* 3. All 4 P-cores busy (non-RT), X4 idle -> still pick P-core (CPU 3) to keep X4 clear. */
	cpu = sched_amp_x4_pick_rt_cpu(SM8635_PX_MASK, SM8635_X4_MASK, SM8635_X4_MASK);
	assert(cpu == 3);

	/* 4. All 5 P+X cores busy (1T FG on X4, 4 non-RT on P) -> preempt P-core (CPU 3), NOT X4! */
	cpu = sched_amp_x4_pick_rt_cpu(SM8635_PX_MASK, 0ULL, SM8635_X4_MASK);
	assert(cpu == 3);

	/* 5. CPU 3..5 running RT, CPU 6 busy (non-RT), CPU 7 busy (1T FG) -> preempt CPU 6, NOT X4! */
	cpu = sched_amp_x4_pick_rt_cpu((1ULL << 6) | (1ULL << 7), 0ULL, SM8635_X4_MASK);
	assert(cpu == 6);

	/* 6. Only X4 available (all 4 P-cores busy with RT) -> fall back to X4 (idle or active). */
	assert(sched_amp_x4_pick_rt_cpu(SM8635_X4_MASK, SM8635_X4_MASK, SM8635_X4_MASK) == 7);
	assert(sched_amp_x4_pick_rt_cpu(SM8635_X4_MASK, 0ULL, SM8635_X4_MASK) == 7);

	/* 7. Dual-prime fallback: prefers idle prime over busy prime when no P-core is available. */
	const uint64_t dual_prime = (1ULL << 6) | (1ULL << 7);
	assert(sched_amp_x4_pick_rt_cpu(dual_prime, 1ULL << 7, dual_prime) == 7);
	assert(sched_amp_x4_pick_rt_cpu(dual_prime, 0ULL, dual_prime) == 6);

	/* 8. Empty cpu_map or zero prime_mask falls back (-1). */
	assert(sched_amp_x4_pick_rt_cpu(0ULL, SM8635_PX_MASK, SM8635_X4_MASK) == -1);
	assert(sched_amp_x4_pick_rt_cpu(SM8635_PX_MASK, SM8635_PX_MASK, 0ULL) == -1);

	/* 9. RT fast-track guard: rejects X4 hint whenever any non-RT P-core is available. */
	assert(!sched_amp_x4_rt_fasttrack_ok(7, SM8635_PX_MASK, SM8635_X4_MASK));
	assert(!sched_amp_x4_rt_fasttrack_ok(7, (1ULL << 6) | (1ULL << 7), SM8635_X4_MASK));

	/* 10. RT fast-track guard: allows X4 fallback when no P-core is available, and always allows P hints. */
	assert(sched_amp_x4_rt_fasttrack_ok(7, SM8635_X4_MASK, SM8635_X4_MASK));
	for (int p = 3; p <= 6; p++) {
		assert(sched_amp_x4_rt_fasttrack_ok(p, SM8635_PX_MASK, SM8635_X4_MASK));
	}
	assert(sched_amp_x4_rt_fasttrack_ok(7, SM8635_PX_MASK, 0ULL));
	assert(sched_amp_x4_rt_fasttrack_ok(-1, SM8635_PX_MASK, SM8635_X4_MASK));
	assert(sched_amp_x4_rt_fasttrack_ok(64, SM8635_PX_MASK, SM8635_X4_MASK));
}

static void
test_2t_no_ast_bounce_still_uses_x4(void)
{
	/*
	 * 2T foreground workload or 4T-8T barrier/GC/sync dip where active P+X briefly
	 * falls to 2 foreground user threads on P-cores (CPU 3, CPU 4) with runq=0
	 * while X4 is idle:
	 * - pset_is_saturated is false (busy == 2 < 3), so waking threads still pick idle X4.
	 * - other_fg_active is TRUE (each thread sees the other FG user thread on pcore_set),
	 *   so is_lone_fg_1t is FALSE and PREFER threads already running on CPU 3..6 suffer
	 *   ZERO AST_PREEMPT bounces (preserving warm P-core L1/L2 caches!).
	 * - By contrast, if CPU 4 is a non-FG thread (WindowServer/kernel/background),
	 *   other_fg_active is FALSE so the lone FG PREFER on CPU 3 migrates onto idle X4.
	 */
	const uint64_t busy_2t_p = (1ULL << 3) | (1ULL << 4);
	const uint64_t idle_2t_p = SM8635_PX_MASK & ~busy_2t_p; /* CPU 5, 6, 7 idle */
	const bool sat_2t = sched_amp_x4_pset_is_saturated(busy_2t_p, 0);
	assert(!sat_2t);
	assert(!sched_amp_x4_is_lone_fg_1t(busy_2t_p, 0, true));

	/* 2 FG PREFER threads on P-cores + idle X4: ZERO AST_PREEMPT bounce! */
	assert(!sched_amp_x4_should_avoid_running(3, idle_2t_p, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, true, busy_2t_p, 0));
	assert(!sched_amp_x4_should_avoid_running(4, idle_2t_p, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, true, busy_2t_p, 0));

	/* 1 FG PREFER + 1 non-FG (WindowServer/kernel/BG) + idle X4: migrates to X4! */
	assert(sched_amp_x4_should_avoid_running(3, idle_2t_p, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, false, busy_2t_p, 0));

	/* 1 FG PREFER + 2 non-FG (busy == 3, saturated) + idle X4: ZERO bounce! */
	const uint64_t busy_3_p = (1ULL << 3) | (1ULL << 4) | (1ULL << 5);
	const uint64_t idle_3_p = SM8635_PX_MASK & ~busy_3_p; /* CPU 6, 7 idle */
	assert(!sched_amp_x4_should_avoid_running(3, idle_3_p, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, false, busy_3_p, 0));

	/* 1 FG PREFER + runq > 0 (even with busy <= 2 and other_fg=false) + idle X4: ZERO bounce! */
	assert(!sched_amp_x4_should_avoid_running(3, idle_2t_p, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, false, 1ULL << 3, 1));
	assert(!sched_amp_x4_should_avoid_running(3, idle_2t_p, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, false, busy_2t_p, 1));

	/* Waking FG thread with P-core hint while X4 is idle still redirects to X4. */
	assert(!sched_amp_x4_hint_ok(5, idle_2t_p, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, true, sat_2t));
	assert(sched_amp_x4_pick_idle_cpu(idle_2t_p, SM8635_X4_MASK, 5,
	    SCHED_AMP_X4_PREFER, true) == 7);

	/* Once thread 1 is on X4 (CPU 7) and thread 2 is on P-core (CPU 3), zero bounce. */
	const uint64_t busy_2t_x4 = (1ULL << 3) | (1ULL << 7);
	const uint64_t idle_2t_x4 = SM8635_PX_MASK & ~busy_2t_x4; /* CPU 4, 5, 6 idle */
	assert(!sched_amp_x4_should_avoid_running(3, idle_2t_x4, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, true, busy_2t_x4, 0));
	assert(!sched_amp_x4_should_avoid_running(7, idle_2t_x4, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, true, busy_2t_x4, 0));
	assert(sched_amp_x4_hint_ok(4, idle_2t_x4, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, true, false));

	/* 2T simultaneous wakeup from idle (2 DISPATCHING, 2 queued): P-core skips PREFER for X4. */
	int excess = sched_amp_x4_excess_runq_count(2, (1ULL << 3) | (1ULL << 7));
	bool sat_dispatch = sched_amp_x4_pset_is_saturated((1ULL << 3) | (1ULL << 7), excess);
	assert(!sat_dispatch);
	assert(sched_amp_x4_pcore_should_skip_prefer(true, sat_dispatch));
}

static void
test_4t_8t_saturation_no_bounce_no_ecore_starvation(void)
{
	/*
	 * Scenario A (4T saturation with transient X4 micro-gap):
	 * CPU 3, 4, 5 running Safari Web Workers (PREFER), CPU 6 and CPU 7 briefly idle.
	 */
	const uint64_t busy_3p = (1ULL << 3) | (1ULL << 4) | (1ULL << 5);
	const uint64_t idle_with_x4 = (1ULL << 6) | (1ULL << 7);
	const bool sat_4t = sched_amp_x4_pset_is_saturated(busy_3p, 0);
	assert(sat_4t);

	/* ZERO AST_PREEMPT bounces across CPU 3..7 for ALL classes! */
	const sched_amp_x4_class_t all_classes[4] = {
		SCHED_AMP_X4_NEUTRAL,
		SCHED_AMP_X4_AVOID,
		SCHED_AMP_X4_CRITICAL,
		SCHED_AMP_X4_PREFER,
	};
	for (int cpu = 3; cpu <= 7; cpu++) {
		for (size_t c = 0; c < 4; c++) {
			assert(!sched_amp_x4_should_avoid_running(cpu, idle_with_x4,
			    SM8635_X4_MASK, all_classes[c], true, busy_3p, 0));
			assert(!sched_amp_x4_should_avoid_running(cpu, idle_with_x4,
			    SM8635_X4_MASK, all_classes[c], false, busy_3p, 0));
		}
	}

	/* Warm P-core hint for PREFER is preserved even when X4 is idle! */
	assert(sched_amp_x4_hint_ok(6, idle_with_x4, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, true, sat_4t));
	assert(sched_amp_x4_hint_ok(7, idle_with_x4, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, true, sat_4t));

	/*
	 * Scenario B (8T saturation with X4 micro-gap and queued workers):
	 * CPU 3..6 running Web Workers (PREFER), CPU 7 briefly idle during GC/IPC,
	 * 3 more workers queued on pset_runq waiting to spill/steal onto E-cores CPU 0..2.
	 */
	const uint64_t busy_4p = SM8635_P_MASK;
	const uint64_t idle_x4_only = SM8635_X4_MASK;
	const bool sat_8t_gap = sched_amp_x4_pset_is_saturated(busy_4p, 3);
	assert(sat_8t_gap);

	/*
	 * Verify ZERO P-core AST_PREEMPT bounces: previously ALL 4 P-cores (CPU 3..6)
	 * returned true here, creating simultaneous PROCESSOR_IDLE bubbles on P-cores
	 * that aborted XNU should_spill_to_ecores() / sched_amp_steal_thread().
	 */
	int ast_bounces = 0;
	for (int cpu = 3; cpu <= 6; cpu++) {
		if (sched_amp_x4_should_avoid_running(cpu, idle_x4_only, SM8635_X4_MASK,
		    SCHED_AMP_X4_PREFER, true, busy_4p, 3)) {
			ast_bounces++;
		}
	}
	assert(ast_bounces == 0);

	/* Once X4 takes the next worker, all 5 P/X cores stay busy (idle == 0 -> E-core spill unblocked). */
	const uint64_t busy_all_5 = SM8635_PX_MASK;
	const uint64_t idle_none = 0ULL;
	const bool sat_8t_full = sched_amp_x4_pset_is_saturated(busy_all_5, 3);
	assert(sat_8t_full);
	assert((SM8635_PX_MASK & idle_none) == 0ULL);

	/* P-cores MUST NOT skip PREFER threads on runq dequeue when saturated. */
	assert(!sched_amp_x4_pcore_should_skip_prefer(true, sat_8t_gap));
	assert(!sched_amp_x4_pcore_should_skip_prefer(true, sat_8t_full));
	assert(!sched_amp_x4_pcore_should_skip_prefer(false, sat_8t_full));

	/* choose_processor() active_map MUST NOT strip X4 when saturated. */
	for (size_t c = 0; c < 4; c++) {
		assert(!sched_amp_x4_should_strip_prime_active(all_classes[c], true, sat_8t_full));
		assert(!sched_amp_x4_should_strip_prime_active(all_classes[c], false, sat_8t_full));
	}

	/* Even with only 2 cores busy + runq_count > 0, saturation still engages. */
	const uint64_t busy_2p = (1ULL << 3) | (1ULL << 4);
	const bool sat_queued = sched_amp_x4_pset_is_saturated(busy_2p, 1);
	assert(sat_queued);
	assert(!sched_amp_x4_should_avoid_running(3, (1ULL << 7), SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, true, busy_2p, 1));
	assert(sched_amp_x4_hint_ok(5, (1ULL << 5) | (1ULL << 7), SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, true, sat_queued));
	assert(!sched_amp_x4_pcore_should_skip_prefer(true, sat_queued));
	assert(!sched_amp_x4_should_strip_prime_active(SCHED_AMP_X4_AVOID, true, sat_queued));
}

static void
test_edge_cases_and_bounds(void)
{
	/* Out-of-range cpuid and zero prime_mask never trigger UB shifts. */
	assert(!sched_amp_x4_is_prime_cpu(-1, SM8635_X4_MASK));
	assert(!sched_amp_x4_is_prime_cpu(64, SM8635_X4_MASK));
	assert(sched_amp_x4_is_prime_cpu(63, 1ULL << 63));

	assert(sched_amp_x4_hint_ok(-1, SM8635_PX_MASK, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, false, false));
	assert(sched_amp_x4_hint_ok(64, SM8635_PX_MASK, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, false, false));
	assert(sched_amp_x4_hint_ok(3, SM8635_PX_MASK, 0ULL,
	    SCHED_AMP_X4_PREFER, false, false));

	assert(!sched_amp_x4_should_avoid_running(-1, SM8635_PX_MASK, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, false, 1ULL << 3, 0));
	assert(!sched_amp_x4_should_avoid_running(64, SM8635_PX_MASK, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, false, 1ULL << 3, 0));
	assert(!sched_amp_x4_should_avoid_running(3, SM8635_PX_MASK, 0ULL,
	    SCHED_AMP_X4_PREFER, false, 1ULL << 3, 0));
	assert(!sched_amp_x4_should_avoid_running(3, SM8635_PX_MASK, SM8635_X4_MASK,
	    SCHED_AMP_X4_PREFER, false, 1ULL << 3, -1));

	assert(sched_amp_x4_pick_idle_cpu(0ULL, SM8635_X4_MASK, 3,
	    SCHED_AMP_X4_PREFER, false) == -1);
	assert(sched_amp_x4_pick_idle_cpu(SM8635_PX_MASK, 0ULL, 3,
	    SCHED_AMP_X4_PREFER, false) == -1);

	/* lsb_next_or_first wraparound safety across boundaries. */
	assert(sched_amp_x4_lsb_next_or_first(0ULL, 0) == -1);
	assert(sched_amp_x4_lsb_next_or_first(SM8635_P_MASK, -1) == 3);
	assert(sched_amp_x4_lsb_next_or_first(SM8635_P_MASK, 3) == 4);
	assert(sched_amp_x4_lsb_next_or_first(SM8635_P_MASK, 6) == 3);
	assert(sched_amp_x4_lsb_next_or_first(1ULL << 63, 62) == 63);
	assert(sched_amp_x4_lsb_next_or_first(1ULL << 63, 63) == 63);
}

int
main(void)
{
	test_saturation_detection();
	test_classification();
	test_1t_fg_pins_x4();
	test_neutral_keeps_idle_x4();
	test_rt_prefers_pcores_over_x4();
	test_2t_no_ast_bounce_still_uses_x4();
	test_4t_8t_saturation_no_bounce_no_ecore_starvation();
	test_edge_cases_and_bounds();
	puts("sched_amp_x4_isolate_host: PASS");
	return 0;
}
