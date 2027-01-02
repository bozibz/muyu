/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Host unit tests for drivers/common/power/MuyuCpuidleGov.h.
 * Build & run:
 *   cc -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion \
 *      -fsanitize=address,undefined -I. \
 *      tests/kernel/test_muyu_cpuidle_gov.c -o /tmp/test_muyu_cpuidle_gov \
 *      && /tmp/test_muyu_cpuidle_gov
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "drivers/common/power/MuyuCpuidleGov.h"

static struct muyu_cpuidle_gov_input
make_quiet_input(uint32_t cpu)
{
	struct muyu_cpuidle_gov_input in = { 0 };
	in.cpu = cpu;
	in.max_level = MUYU_CPUIDLE_STATE_L3_OFF;
	in.timer_us = 20000u;
	in.all_timer_us = 20000u;
	in.idle_mask = MUYU_CPUIDLE_GOV_ALL_MASK;
	in.all_mask = MUYU_CPUIDLE_GOV_ALL_MASK;
	in.latency_limit_us = UINT32_MAX;
	in.blocker_flags = MUYU_CPUIDLE_BLK_NONE;
	return in;
}

static void
test_default_legacy_mode(void)
{
	struct muyu_cpuidle_gov gov;
	muyu_cpuidle_gov_init(&gov);
	assert(gov.mode == MUYU_CPUIDLE_GOV_MODE_LEGACY);

	/* Seed an IRQ storm on CPU0 (short non-timer wakes). */
	for (int i = 0; i < 8; i++) {
		muyu_cpuidle_gov_record(&gov, 0u, 20000u, 800u, false);
	}

	/* In default-OFF legacy mode (0), predictive history must NOT cap l3-off. */
	struct muyu_cpuidle_gov_input in = make_quiet_input(0u);
	struct muyu_cpuidle_gov_decision d = muyu_cpuidle_gov_select(&gov, &in);
	assert(d.level == MUYU_CPUIDLE_STATE_L3_OFF);
	assert(d.hard_level == MUYU_CPUIDLE_STATE_L3_OFF);
	assert(d.power_state == 0x41000044u);
	assert(!d.predicted_capped);
	assert(gov.cpus[0].stats.blocked_by_predicted_short == 0u);
	assert(gov.cpus[0].stats.selected[MUYU_CPUIDLE_STATE_L3_OFF] == 1u);
	assert(gov.domains[MUYU_CPUIDLE_GOV_DOMAIN_E].selected[MUYU_CPUIDLE_STATE_L3_OFF] == 1u);

	/* Invalid mode fails safe to legacy 0. */
	muyu_cpuidle_gov_set_mode(&gov, 99u);
	assert(gov.mode == MUYU_CPUIDLE_GOV_MODE_LEGACY);
}

static void
test_short_periodic_irq_storm(void)
{
	struct muyu_cpuidle_gov gov;
	muyu_cpuidle_gov_init(&gov);
	muyu_cpuidle_gov_set_mode(&gov, MUYU_CPUIDLE_GOV_MODE_PREDICTIVE);

	/* E-core 0: 800 us non-timer IRQ storm -> must stay in wfi. */
	for (int i = 0; i < 8; i++) {
		muyu_cpuidle_gov_record(&gov, 0u, 20000u, 800u, false);
	}
	struct muyu_cpuidle_gov_input in0 = make_quiet_input(0u);
	struct muyu_cpuidle_gov_decision d0 = muyu_cpuidle_gov_select(&gov, &in0);
	assert(d0.hard_level == MUYU_CPUIDLE_STATE_L3_OFF);
	assert(d0.level == MUYU_CPUIDLE_STATE_WFI);
	assert(d0.power_state == 0u);
	assert(d0.predicted_capped);
	assert(gov.cpus[0].stats.blocked_by_predicted_short == 1u);
	assert(gov.domains[MUYU_CPUIDLE_GOV_DOMAIN_E].blocked_by_predicted_short == 1u);

	/* E-core 1: 4000 us non-timer IRQ storm -> above pc (3200), below rail-pc (6700) -> stays in pc. */
	for (int i = 0; i < 8; i++) {
		muyu_cpuidle_gov_record(&gov, 1u, 20000u, 4000u, false);
	}
	struct muyu_cpuidle_gov_input in1 = make_quiet_input(1u);
	struct muyu_cpuidle_gov_decision d1 = muyu_cpuidle_gov_select(&gov, &in1);
	assert(d1.level == MUYU_CPUIDLE_STATE_PC);
	assert(d1.power_state == 0x40000003u);
	assert(d1.predicted_capped);
	assert(gov.cpus[1].stats.selected[MUYU_CPUIDLE_STATE_PC] == 1u);

	/* P-core 3: 4500 us non-timer IRQ storm -> above P pc (4011), below P rail-pc (7951) -> stays in pc. */
	for (int i = 0; i < 8; i++) {
		muyu_cpuidle_gov_record(&gov, 3u, 25000u, 4500u, false);
	}
	struct muyu_cpuidle_gov_input in3 = make_quiet_input(3u);
	struct muyu_cpuidle_gov_decision d3 = muyu_cpuidle_gov_select(&gov, &in3);
	assert(d3.level == MUYU_CPUIDLE_STATE_PC);
	assert(d3.predicted_capped);
	assert(gov.domains[MUYU_CPUIDLE_GOV_DOMAIN_P].blocked_by_predicted_short == 1u);
}

static void
test_long_quiet_gap_and_recovery(void)
{
	struct muyu_cpuidle_gov gov;
	muyu_cpuidle_gov_init(&gov);
	muyu_cpuidle_gov_set_mode(&gov, MUYU_CPUIDLE_GOV_MODE_PREDICTIVE);

	/* Cold start with a long quiet gap enters l3-off immediately. */
	struct muyu_cpuidle_gov_input in = make_quiet_input(7u);
	struct muyu_cpuidle_gov_decision d = muyu_cpuidle_gov_select(&gov, &in);
	assert(d.level == MUYU_CPUIDLE_STATE_L3_OFF);
	assert(gov.domains[MUYU_CPUIDLE_GOV_DOMAIN_X].selected[MUYU_CPUIDLE_STATE_L3_OFF] == 1u);

	/* Short timer-driven sleeps (timer_woke=true) must NOT look like IRQ storms. */
	for (int i = 0; i < 8; i++) {
		muyu_cpuidle_gov_record(&gov, 7u, 1000u, 1000u, true);
	}
	d = muyu_cpuidle_gov_select(&gov, &in);
	assert(d.level == MUYU_CPUIDLE_STATE_L3_OFF);
	assert(!d.predicted_capped);

	/* Timer distance between rail-pc (7951) and l3-off (9144) enters rail-pc. */
	in.timer_us = 8500u;
	in.all_timer_us = 8500u;
	d = muyu_cpuidle_gov_select(&gov, &in);
	assert(d.level == MUYU_CPUIDLE_STATE_RAIL_PC);
	assert(d.power_state == 0x40000004u);
	assert(gov.cpus[7].stats.blocked_by_timer == 1u);

	/* Inject storm (20 short intercepts), then recover with 8 quiet full wakes. */
	for (int i = 0; i < 20; i++) {
		muyu_cpuidle_gov_record(&gov, 0u, 20000u, 500u, false);
	}
	struct muyu_cpuidle_gov_input in0 = make_quiet_input(0u);
	assert(muyu_cpuidle_gov_select(&gov, &in0).level == MUYU_CPUIDLE_STATE_WFI);

	for (int i = 0; i < 8; i++) {
		muyu_cpuidle_gov_record(&gov, 0u, 20000u, 19500u, true);
	}
	d = muyu_cpuidle_gov_select(&gov, &in0);
	assert(d.level == MUYU_CPUIDLE_STATE_L3_OFF);
	assert(!d.predicted_capped);

	/* Periodic decay halves histograms after MUYU_CPUIDLE_GOV_DECAY_PERIOD observations. */
	for (uint32_t i = 0u; i < MUYU_CPUIDLE_GOV_DECAY_PERIOD; i++) {
		muyu_cpuidle_gov_record(&gov, 2u, 20000u, 15000u, true);
	}
	assert(gov.cpus[2].decay_ops == 1u);
}

static void
test_peer_busy_blocks_l3_off(void)
{
	struct muyu_cpuidle_gov gov;
	muyu_cpuidle_gov_init(&gov);
	muyu_cpuidle_gov_set_mode(&gov, MUYU_CPUIDLE_GOV_MODE_PREDICTIVE);

	/* CPU0 busy -> idle_mask = 0xfe blocks l3-off, allows rail-pc. */
	struct muyu_cpuidle_gov_input in = make_quiet_input(3u);
	in.idle_mask = 0xfeu;
	struct muyu_cpuidle_gov_decision d = muyu_cpuidle_gov_select(&gov, &in);
	assert(d.level == MUYU_CPUIDLE_STATE_RAIL_PC);
	assert(d.power_state == 0x40000004u);
	assert(gov.cpus[3].stats.blocked_by_peer_busy == 1u);
	assert(gov.domains[MUYU_CPUIDLE_GOV_DOMAIN_P].blocked_by_peer_busy == 1u);

	/* All idle but peer timer is only 4000 us -> blocked_by_timer. */
	in.idle_mask = MUYU_CPUIDLE_GOV_ALL_MASK;
	in.all_timer_us = 4000u;
	d = muyu_cpuidle_gov_select(&gov, &in);
	assert(d.level == MUYU_CPUIDLE_STATE_RAIL_PC);
	assert(gov.cpus[3].stats.blocked_by_timer == 1u);
}

static void
test_latency_hold_blocks_l3_off(void)
{
	struct muyu_cpuidle_gov gov;
	muyu_cpuidle_gov_init(&gov);
	muyu_cpuidle_gov_set_mode(&gov, MUYU_CPUIDLE_GOV_MODE_PREDICTIVE);

	/* E-core exit latencies: pc=900, rail-pc=1200, l3-off=2350. */
	struct muyu_cpuidle_gov_input in = make_quiet_input(0u);
	in.latency_limit_us = 2000u;
	struct muyu_cpuidle_gov_decision d = muyu_cpuidle_gov_select(&gov, &in);
	assert(d.level == MUYU_CPUIDLE_STATE_RAIL_PC);
	assert(gov.cpus[0].stats.blocked_by_latency == 1u);

	in.latency_limit_us = 1000u;
	d = muyu_cpuidle_gov_select(&gov, &in);
	assert(d.level == MUYU_CPUIDLE_STATE_PC);
	assert(gov.cpus[0].stats.blocked_by_latency == 2u);

	in.latency_limit_us = 500u;
	d = muyu_cpuidle_gov_select(&gov, &in);
	assert(d.level == MUYU_CPUIDLE_STATE_WFI);
	assert(gov.cpus[0].stats.blocked_by_latency == 3u);
}

static void
test_llcc_rpmh_and_disabled_blockers(void)
{
	struct muyu_cpuidle_gov gov;
	muyu_cpuidle_gov_init(&gov);
	muyu_cpuidle_gov_set_mode(&gov, MUYU_CPUIDLE_GOV_MODE_PREDICTIVE);

	struct muyu_cpuidle_gov_input in = make_quiet_input(4u);
	in.blocker_flags = MUYU_CPUIDLE_BLK_LLCC;
	struct muyu_cpuidle_gov_decision d = muyu_cpuidle_gov_select(&gov, &in);
	assert(d.level == MUYU_CPUIDLE_STATE_RAIL_PC);
	assert(gov.cpus[4].stats.blocked_by_llcc == 1u);

	in.blocker_flags = MUYU_CPUIDLE_BLK_RPMH;
	d = muyu_cpuidle_gov_select(&gov, &in);
	assert(d.level == MUYU_CPUIDLE_STATE_RAIL_PC);
	assert(gov.cpus[4].stats.blocked_by_rpmh == 1u);

	in.blocker_flags = MUYU_CPUIDLE_BLK_NONE;
	in.disabled[MUYU_CPUIDLE_STATE_L3_OFF] = 1u;
	d = muyu_cpuidle_gov_select(&gov, &in);
	assert(d.level == MUYU_CPUIDLE_STATE_RAIL_PC);
	assert(gov.cpus[4].stats.blocked_by_disabled == 1u);

	/* Exact boundary: 9143 us blocks l3-off, 9144 us enters l3-off. */
	in.disabled[MUYU_CPUIDLE_STATE_L3_OFF] = 0u;
	in.timer_us = 9143u;
	in.all_timer_us = 9143u;
	assert(muyu_cpuidle_gov_select(&gov, &in).level == MUYU_CPUIDLE_STATE_RAIL_PC);
	in.timer_us = 9144u;
	in.all_timer_us = 9144u;
	assert(muyu_cpuidle_gov_select(&gov, &in).level == MUYU_CPUIDLE_STATE_L3_OFF);
}

static void
test_wraparound_and_zero_delta_safety(void)
{
	struct muyu_cpuidle_gov gov;
	muyu_cpuidle_gov_init(&gov);
	muyu_cpuidle_gov_set_mode(&gov, MUYU_CPUIDLE_GOV_MODE_PREDICTIVE);

	/* Zero delta -> clamped safely, selects wfi. */
	struct muyu_cpuidle_gov_input base = make_quiet_input(0u);
	struct muyu_cpuidle_gov_decision d = muyu_cpuidle_gov_select_ts(&gov, &base, 5000u, 5000u, 5000u);
	assert(d.level == MUYU_CPUIDLE_STATE_WFI);
	assert(gov.cpus[0].stats.clamped_zero_delta == 1u);

	/* Inverted deadline (until < now) -> no underflow, selects wfi. */
	d = muyu_cpuidle_gov_select_ts(&gov, &base, 5000u, 4999u, 20000u);
	assert(d.level == MUYU_CPUIDLE_STATE_WFI);
	assert(gov.cpus[0].stats.clamped_zero_delta == 2u);

	/* Huge wraparound span (> MAX_SPAN_US) -> rejected safely, selects wfi. */
	d = muyu_cpuidle_gov_select_ts(&gov, &base, 0u, UINT64_MAX, UINT64_MAX);
	assert(d.level == MUYU_CPUIDLE_STATE_WFI);
	assert(gov.cpus[0].stats.clamped_zero_delta == 3u);

	/* Inverted/zero record_ts does not pollute ring or intercept counters. */
	assert(!muyu_cpuidle_gov_record_ts(&gov, 0u, 1000u, 1000u, 20000u, false));
	assert(!muyu_cpuidle_gov_record_ts(&gov, 0u, 2000u, 1000u, 20000u, false));
	assert(!muyu_cpuidle_gov_record_ts(&gov, 0u, 10u, UINT64_MAX, 20000u, false));
	assert(gov.cpus[0].ring_count == 0u);
	assert(gov.cpus[0].stats.intercepts == 0u);
	assert(gov.cpus[0].stats.clamped_zero_delta == 6u);

	/* Out-of-range CPU index is safely ignored. */
	assert(!muyu_cpuidle_gov_record_ts(&gov, 8u, 0u, 5000u, 20000u, true));
	base.cpu = 8u;
	assert(muyu_cpuidle_gov_select(&gov, &base).level == MUYU_CPUIDLE_STATE_WFI);
}

static void
test_prime_table_and_deep_sleep_states(void)
{
	assert(MUYU_CPUIDLE_GOV_LEVELS == 6u);
	assert(MUYU_CPUIDLE_GOV_DEFAULT_MAX_LEVEL == MUYU_CPUIDLE_STATE_L3_OFF);

	const struct muyu_cpuidle_gov_state *e = muyu_cpuidle_gov_states_e();
	const struct muyu_cpuidle_gov_state *p = muyu_cpuidle_gov_states_p();
	const struct muyu_cpuidle_gov_state *prime = muyu_cpuidle_gov_states_prime();
	assert(muyu_cpuidle_gov_state_table(0u) == e);
	assert(muyu_cpuidle_gov_state_table(3u) == p);
	assert(muyu_cpuidle_gov_state_table(6u) == p);
	assert(muyu_cpuidle_gov_state_table(7u) == prime);

	/* Verify exact SM8635 stock DTB values for CPU7 Prime and cx-ret / llcc-off. */
	assert(prime[MUYU_CPUIDLE_STATE_PC].param == 0x40000003u);
	assert(prime[MUYU_CPUIDLE_STATE_PC].entry_us == 450u);
	assert(prime[MUYU_CPUIDLE_STATE_PC].exit_us == 1200u);
	assert(prime[MUYU_CPUIDLE_STATE_PC].residency_us == 6230u);
	assert(prime[MUYU_CPUIDLE_STATE_RAIL_PC].param == 0x40000004u);
	assert(prime[MUYU_CPUIDLE_STATE_RAIL_PC].entry_us == 500u);
	assert(prime[MUYU_CPUIDLE_STATE_RAIL_PC].exit_us == 1350u);
	assert(prime[MUYU_CPUIDLE_STATE_RAIL_PC].residency_us == 7480u);
	assert(prime[MUYU_CPUIDLE_STATE_CX_RET].param == 0x41001344u);
	assert(prime[MUYU_CPUIDLE_STATE_CX_RET].entry_us == 1561u);
	assert(prime[MUYU_CPUIDLE_STATE_CX_RET].exit_us == 2801u);
	assert(prime[MUYU_CPUIDLE_STATE_CX_RET].residency_us == 8550u);
	assert(prime[MUYU_CPUIDLE_STATE_LLCC_OFF].param == 0x4100b344u);
	assert(prime[MUYU_CPUIDLE_STATE_LLCC_OFF].entry_us == 2800u);
	assert(prime[MUYU_CPUIDLE_STATE_LLCC_OFF].exit_us == 4400u);
	assert(prime[MUYU_CPUIDLE_STATE_LLCC_OFF].residency_us == 10150u);

	struct muyu_cpuidle_gov gov;
	muyu_cpuidle_gov_init(&gov);

	/* CPU7 respects Prime pc (6230) and rail-pc (7480) residency thresholds. */
	struct muyu_cpuidle_gov_input in = make_quiet_input(7u);
	in.max_level = MUYU_CPUIDLE_STATE_LLCC_OFF;
	in.timer_us = 6000u;
	in.all_timer_us = 6000u;
	assert(muyu_cpuidle_gov_select(&gov, &in).level == MUYU_CPUIDLE_STATE_WFI);
	in.timer_us = 7000u;
	in.all_timer_us = 7000u;
	assert(muyu_cpuidle_gov_select(&gov, &in).level == MUYU_CPUIDLE_STATE_PC);
	in.timer_us = 8500u;
	in.all_timer_us = 8500u;
	assert(muyu_cpuidle_gov_select(&gov, &in).level == MUYU_CPUIDLE_STATE_RAIL_PC);

	/* Non-monotonic cx-ret (8550 < l3-off 9144): 9000 us still stops at rail-pc. */
	in.timer_us = 9000u;
	in.all_timer_us = 9000u;
	assert(muyu_cpuidle_gov_select(&gov, &in).level == MUYU_CPUIDLE_STATE_RAIL_PC);

	/* >= 9144 us enters cx-ret when max_level=4 or llcc-off when timer >= 10150 us. */
	in.timer_us = 9500u;
	in.all_timer_us = 9500u;
	struct muyu_cpuidle_gov_decision d = muyu_cpuidle_gov_select(&gov, &in);
	assert(d.level == MUYU_CPUIDLE_STATE_CX_RET && d.power_state == 0x41001344u);

	in.timer_us = 10150u;
	in.all_timer_us = 10150u;
	d = muyu_cpuidle_gov_select(&gov, &in);
	assert(d.level == MUYU_CPUIDLE_STATE_LLCC_OFF && d.power_state == 0x4100b344u);

	/* Latency cap 3000 us allows cx-ret (2801 us) but blocks llcc-off (4400 us). */
	in.latency_limit_us = 3000u;
	assert(muyu_cpuidle_gov_select(&gov, &in).level == MUYU_CPUIDLE_STATE_CX_RET);

	/* Latency cap 2500 us allows l3-off (2350 us) but blocks cx-ret (2801 us). */
	in.latency_limit_us = 2500u;
	assert(muyu_cpuidle_gov_select(&gov, &in).level == MUYU_CPUIDLE_STATE_L3_OFF);

	/* LLCC / RPMh blockers block levels 3, 4, and 5 uniformly. */
	in.latency_limit_us = UINT32_MAX;
	in.blocker_flags = MUYU_CPUIDLE_BLK_LLCC;
	assert(muyu_cpuidle_gov_select(&gov, &in).level == MUYU_CPUIDLE_STATE_RAIL_PC);

	/* Daily default max_level=3 stays capped at l3-off even on long idle gaps. */
	in.blocker_flags = MUYU_CPUIDLE_BLK_NONE;
	in.max_level = MUYU_CPUIDLE_GOV_DEFAULT_MAX_LEVEL;
	assert(muyu_cpuidle_gov_select(&gov, &in).level == MUYU_CPUIDLE_STATE_L3_OFF);

	/* Out-of-range max_level fails safe to l3-off (3), never escalating to cx-ret/llcc-off. */
	in.max_level = MUYU_CPUIDLE_GOV_LEVELS;
	assert(muyu_cpuidle_gov_select(&gov, &in).level == MUYU_CPUIDLE_STATE_L3_OFF);
	in.max_level = 99u;
	assert(muyu_cpuidle_gov_select(&gov, &in).level == MUYU_CPUIDLE_STATE_L3_OFF);
	in.max_level = UINT32_MAX;
	assert(muyu_cpuidle_gov_select(&gov, &in).level == MUYU_CPUIDLE_STATE_L3_OFF);
}

int
main(void)
{
	test_default_legacy_mode();
	test_short_periodic_irq_storm();
	test_long_quiet_gap_and_recovery();
	test_peer_busy_blocks_l3_off();
	test_latency_hold_blocks_l3_off();
	test_llcc_rpmh_and_disabled_blockers();
	test_wraparound_and_zero_delta_safety();
	test_prime_table_and_deep_sleep_states();
	printf("test_muyu_cpuidle_gov: all 8 tests passed\n");
	return 0;
}
