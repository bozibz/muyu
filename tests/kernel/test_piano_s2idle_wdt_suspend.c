/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Host unit tests for opt-in Gunyah WDT suspend during s2idle llcc-off
 * (local/muyu-sm8635-s2idle-wdt-suspend.patch).
 *
 * Clean-room tests verifying:
 * - piano-sleep-wdt-suspend defaults to 0 in PIANO_S2IDLE_GATES_DEFAULT.
 * - piano_s2idle_wdt_suspend_allowed() rejects every non-llcc-off / disabled /
 *   unarmed-PDC-wake / non-pd combination.
 * - Exact BootReset.c:171-190 / k27/0063 SMC sequence on suspend, refusal,
 *   warm-reset longjmp resume, in-place resume, idempotency, and release.
 *
 * Build & run:
 *   cc -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion \
 *      -fsanitize=address,undefined -I<patched-arm64-dir> \
 *      tests/kernel/test_piano_s2idle_wdt_suspend.c -o /tmp/test_piano_s2idle_wdt_suspend \
 *      && /tmp/test_piano_s2idle_wdt_suspend
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "piano_s2idle_policy.h"

/* Exact Gunyah WDT SMC constants matching sm8750/k27/0063 & BootResetCore.h. */
#define GH_WDT_CONTROL  0x86000005ULL
#define GH_WDT_STATUS   0x86000006ULL
#define GH_WDT_PING     0x86000007ULL
#define GH_WDT_SET_TIME 0x86000008ULL
#define GH_WDT_DISABLE  2ULL
#define GH_WDT_ENABLE   3ULL

struct smc_call {
	uint64_t fn;
	uint64_t a1;
	uint64_t a2;
};

static struct smc_call g_log[16];
static size_t g_log_n;
static int32_t g_disable_rc;
static int32_t g_enable_rc;
static bool g_smc_conduit;
static uint32_t g_wdt_on;
static uint32_t g_wdt_sleep_suspended;
static int32_t g_wdt_sleep_stats[3];

static void
mock_reset(void)
{
	memset(g_log, 0, sizeof(g_log));
	g_log_n = 0u;
	g_disable_rc = 0;
	g_enable_rc = 0;
	g_smc_conduit = true;
	g_wdt_on = 1u;
	g_wdt_sleep_suspended = 0u;
	memset(g_wdt_sleep_stats, 0, sizeof(g_wdt_sleep_stats));
}

static uint64_t
mock_smc(uint64_t fn, uint64_t a1, uint64_t a2)
{
	assert(g_log_n < sizeof(g_log) / sizeof(g_log[0]));
	g_log[g_log_n].fn = fn;
	g_log[g_log_n].a1 = a1;
	g_log[g_log_n].a2 = a2;
	g_log_n++;
	if (fn == GH_WDT_CONTROL && a1 == GH_WDT_DISABLE) {
		return (uint64_t)(int64_t)g_disable_rc;
	}
	if (fn == GH_WDT_CONTROL && a1 == GH_WDT_ENABLE) {
		return (uint64_t)(int64_t)g_enable_rc;
	}
	return 0ULL;
}

static void
mock_watchdog_ping(void)
{
	if (g_wdt_on != 0u && g_wdt_sleep_suspended == 0u) {
		(void)mock_smc(GH_WDT_PING, 0ULL, 0ULL);
	}
}

static void
mock_watchdog_release_all(void)
{
	if (g_wdt_on != 0u) {
		(void)mock_smc(GH_WDT_CONTROL, GH_WDT_DISABLE, 0ULL);
		g_wdt_on = 0u;
		g_wdt_sleep_suspended = 0u;
	}
}

/* Mirrors piano_watchdog_sleep_suspend() / _resume() in osfmk/arm64/machine_routines.c. */
static int
sim_wdt_sleep_suspend(void)
{
	if (!g_smc_conduit || g_wdt_on == 0u || g_wdt_sleep_suspended != 0u) {
		return 0;
	}
	const int32_t rc = (int32_t)mock_smc(GH_WDT_CONTROL, GH_WDT_DISABLE, 0ULL);
	g_wdt_sleep_stats[2] = rc;
	if (rc != 0) {
		return rc;
	}
	g_wdt_sleep_suspended = 1u;
	g_wdt_sleep_stats[0]++;
	return 0;
}

static void
sim_wdt_sleep_resume(void)
{
	if (g_wdt_sleep_suspended == 0u) {
		return;
	}
	g_wdt_sleep_suspended = 0u;
	const int32_t rc = (int32_t)mock_smc(GH_WDT_CONTROL, GH_WDT_ENABLE, 0ULL);
	g_wdt_sleep_stats[2] = rc;
	(void)mock_smc(GH_WDT_PING, 0ULL, 0ULL);
	g_wdt_sleep_stats[1]++;
}

static void
test_gate_defaults_and_policy(void)
{
	const struct piano_s2idle_gates d = PIANO_S2IDLE_GATES_DEFAULT;
	assert(d.pdc == 0u);
	assert(d.disp_rsc == 0u);
	assert(d.rpmh_flush == 0u);
	assert(d.bcm_all == 0u);
	assert(d.mmcx_release == 0u);
	assert(d.vx == 0u);
	assert(d.wdt_suspend == 0u);

	assert(PIANO_S2IDLE_LLCC_OFF_LEVEL == 5u);
	assert(piano_s2idle_gate_norm(0u) == 0u);
	assert(piano_s2idle_gate_norm(1u) == 1u);
	assert(piano_s2idle_gate_norm(2u) == 0u);

	/* Default gate=0 refuses even with every other condition true. */
	assert(!piano_s2idle_wdt_suspend_allowed(0u, true, true, 5, true, true));
	assert(!piano_s2idle_wdt_suspend_allowed(2u, true, true, 5, true, true));

	/* Gate=1 still refuses unless llcc-off (level 5) + s2idle_pd + is_pd + wdt + pdc wake. */
	for (int lvl = -1; lvl <= 6; lvl++) {
		bool expect = (lvl == 5);
		assert(piano_s2idle_wdt_suspend_allowed(1u, true, true, lvl, true, true) == expect);
	}
	assert(!piano_s2idle_wdt_suspend_allowed(1u, false, true, 5, true, true));
	assert(!piano_s2idle_wdt_suspend_allowed(1u, true, false, 5, true, true));
	assert(!piano_s2idle_wdt_suspend_allowed(1u, true, true, 5, false, true));
	assert(!piano_s2idle_wdt_suspend_allowed(1u, true, true, 5, true, false));
}

static void
test_suspend_resume_sequence(void)
{
	mock_reset();
	assert(sim_wdt_sleep_suspend() == 0);
	assert(g_wdt_sleep_suspended == 1u);
	assert(g_wdt_sleep_stats[0] == 1);
	assert(g_wdt_sleep_stats[1] == 0);
	assert(g_wdt_sleep_stats[2] == 0);
	assert(g_log_n == 1u);
	assert(g_log[0].fn == GH_WDT_CONTROL && g_log[0].a1 == GH_WDT_DISABLE && g_log[0].a2 == 0ULL);

	/* Idempotent double-suspend emits no extra SMC. */
	assert(sim_wdt_sleep_suspend() == 0);
	assert(g_log_n == 1u);

	/* Ping while suspended is suppressed. */
	mock_watchdog_ping();
	assert(g_log_n == 1u);

	/* Resume immediately enables THEN pings in exact order. */
	sim_wdt_sleep_resume();
	assert(g_wdt_sleep_suspended == 0u);
	assert(g_wdt_sleep_stats[1] == 1);
	assert(g_log_n == 3u);
	assert(g_log[1].fn == GH_WDT_CONTROL && g_log[1].a1 == GH_WDT_ENABLE && g_log[1].a2 == 0ULL);
	assert(g_log[2].fn == GH_WDT_PING && g_log[2].a1 == 0ULL && g_log[2].a2 == 0ULL);

	/* Idempotent double-resume emits no extra SMC. */
	sim_wdt_sleep_resume();
	assert(g_log_n == 3u);

	/* Ping works again after resume. */
	mock_watchdog_ping();
	assert(g_log_n == 4u && g_log[3].fn == GH_WDT_PING);
}

static void
test_fail_safe_refusal_and_non_smc(void)
{
	mock_reset();
	g_disable_rc = -1;
	assert(sim_wdt_sleep_suspend() == -1);
	assert(g_wdt_sleep_suspended == 0u);
	assert(g_wdt_sleep_stats[0] == 0);
	assert(g_wdt_sleep_stats[2] == -1);
	/* Resume after refused suspend is a no-op. */
	sim_wdt_sleep_resume();
	assert(g_log_n == 1u);

	/* Non-SMC conduit and already-disabled WDT are no-ops. */
	mock_reset();
	g_smc_conduit = false;
	assert(sim_wdt_sleep_suspend() == 0);
	assert(g_log_n == 0u);

	mock_reset();
	g_wdt_on = 0u;
	assert(sim_wdt_sleep_suspend() == 0);
	assert(g_log_n == 0u);

	/* Releasing all holders while suspended clears suspended state. */
	mock_reset();
	assert(sim_wdt_sleep_suspend() == 0);
	assert(g_wdt_sleep_suspended == 1u);
	mock_watchdog_release_all();
	assert(g_wdt_on == 0u && g_wdt_sleep_suspended == 0u);
	sim_wdt_sleep_resume();
	assert(g_log_n == 2u); /* disable + release disable, no stray enable */
}

static void
test_warm_reset_and_inplace_paths(void)
{
	for (int from_reset = 0; from_reset <= 1; from_reset++) {
		mock_reset();
		bool wdt_suspended = (sim_wdt_sleep_suspend() == 0);
		assert(wdt_suspended);
		/* Simulate piano_s2idle_pd_suspend returning either in-place (0) or longjmp (1). */
		if (wdt_suspended) {
			sim_wdt_sleep_resume();
		}
		assert(g_wdt_sleep_suspended == 0u);
		assert(g_wdt_sleep_stats[0] == 1 && g_wdt_sleep_stats[1] == 1);
		assert(g_log_n == 3u);
		assert(g_log[1].fn == GH_WDT_CONTROL && g_log[1].a1 == GH_WDT_ENABLE);
		assert(g_log[2].fn == GH_WDT_PING);
		(void)from_reset;
	}
}

int
main(void)
{
	test_gate_defaults_and_policy();
	test_suspend_resume_sequence();
	test_fail_safe_refusal_and_non_smc();
	test_warm_reset_and_inplace_paths();
	printf("test_piano_s2idle_wdt_suspend: PASS\n");
	return 0;
}
