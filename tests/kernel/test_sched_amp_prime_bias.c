/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Host unit tests for sched_amp idle Prime-core bias helper logic
 * (local/muyu-sm8635-sched-amp-prime-bias.patch, series #208).
 *
 * Build & run:
 *   cc -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion \
 *      -fsanitize=address,undefined -I<patched-kern-dir> \
 *      tests/kernel/test_sched_amp_prime_bias.c -o /tmp/test_sched_amp_prime_bias \
 *      && /tmp/test_sched_amp_prime_bias
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "sched_amp_prime_bias.h"

static void
test_auto_mask_detection(void)
{
	/* SM8635 (muyu): cpu0..2=0 (E), cpu3..6=1 (P), cpu7=2 (Prime X4). */
	const uint32_t sm8635[8] = { 0u, 0u, 0u, 1u, 1u, 1u, 1u, 2u };
	assert(sched_amp_prime_auto_mask(sm8635, 8u) == (1ULL << 7));

	/* Dual-prime topology selects both prime CPUs. */
	const uint32_t dual_prime[8] = { 0u, 0u, 1u, 1u, 1u, 1u, 2u, 2u };
	assert(sched_amp_prime_auto_mask(dual_prime, 8u) == ((1ULL << 6) | (1ULL << 7)));

	/* Homogeneous topology fails safe to 0 (no bias). */
	const uint32_t homo[4] = { 0u, 0u, 0u, 0u };
	assert(sched_amp_prime_auto_mask(homo, 4u) == 0ULL);
	const uint32_t homo_nonzero[4] = { 1u, 1u, 1u, 1u };
	assert(sched_amp_prime_auto_mask(homo_nonzero, 4u) == 0ULL);

	/* Empty / NULL fails safe to 0. */
	assert(sched_amp_prime_auto_mask(NULL, 8u) == 0ULL);
	assert(sched_amp_prime_auto_mask(sm8635, 0u) == 0ULL);

	/* Override mask takes precedence over auto mask. */
	assert(sched_amp_prime_effective_mask(0ULL, 0x80ULL) == 0x80ULL);
	assert(sched_amp_prime_effective_mask(0x40ULL, 0x80ULL) == 0x40ULL);
	assert(sched_amp_prime_effective_mask(0ULL, 0ULL) == 0ULL);

	/* More than 64 CPUs is safely clamped. */
	uint32_t many[72];
	for (uint32_t i = 0u; i < 72u; i++) {
		many[i] = (i == 63u) ? 2u : 0u;
	}
	assert(sched_amp_prime_auto_mask(many, 72u) == (1ULL << 63));
}

static void
test_pick_idle_cpu(void)
{
	const uint64_t prime = 1ULL << 7;
	const uint64_t all_p = 0xf8ULL; /* cpu3..7 */
	const uint64_t no_prime = 0x78ULL; /* cpu3..6 */

	/* Default bias=0: never biases any thread. */
	assert(sched_amp_prime_pick_idle_cpu(all_p, prime, 0u, true, true) == -1);
	assert(sched_amp_prime_pick_idle_cpu(all_p, prime, 0u, true, false) == -1);
	assert(sched_amp_prime_pick_idle_cpu(all_p, prime, 0u, false, true) == -1);

	/* bias=1: non-RT non-critical threads are unaffected. */
	assert(sched_amp_prime_pick_idle_cpu(all_p, prime, 1u, false, false) == -1);

	/* bias=1: RT and critical TG prefer idle cpu7. */
	assert(sched_amp_prime_pick_idle_cpu(all_p, prime, 1u, true, false) == 7);
	assert(sched_amp_prime_pick_idle_cpu(all_p, prime, 1u, false, true) == 7);
	assert(sched_amp_prime_pick_idle_cpu(all_p, prime, 1u, true, true) == 7);

	/* bias=1: when cpu7 is busy, fall back (-1) to stock sched_amp picker. */
	assert(sched_amp_prime_pick_idle_cpu(no_prime, prime, 1u, true, false) == -1);
	assert(sched_amp_prime_pick_idle_cpu(no_prime, prime, 1u, false, true) == -1);

	/* bias=1 with empty prime mask: never biases. */
	assert(sched_amp_prime_pick_idle_cpu(all_p, 0ULL, 1u, true, true) == -1);

	/* Override mask selects lowest idle bit inside override mask. */
	assert(sched_amp_prime_pick_idle_cpu(0x78ULL, (1ULL << 5) | (1ULL << 6), 1u, false, true) == 5);
}

static void
test_hint_ok(void)
{
	const uint64_t prime = 1ULL << 7;
	const uint64_t all_p = 0xf8ULL;
	const uint64_t no_prime = 0x78ULL;

	/* bias=0: always keeps hint. */
	assert(sched_amp_prime_hint_ok(3, all_p, prime, 0u, true, true));

	/* bias=1: non-RT non-critical always keeps hint. */
	assert(sched_amp_prime_hint_ok(3, all_p, prime, 1u, false, false));

	/* bias=1: RT/critical with non-prime hint redirects when prime is idle. */
	assert(!sched_amp_prime_hint_ok(3, all_p, prime, 1u, true, false));
	assert(!sched_amp_prime_hint_ok(4, all_p, prime, 1u, false, true));

	/* bias=1: prime hint is kept; non-prime hint is kept when prime is busy. */
	assert(sched_amp_prime_hint_ok(7, all_p, prime, 1u, true, false));
	assert(sched_amp_prime_hint_ok(3, no_prime, prime, 1u, true, true));

	/* Out-of-range hint_cpuid does not trigger UB shifts. */
	assert(!sched_amp_prime_hint_ok(-1, all_p, prime, 1u, true, false));
	assert(!sched_amp_prime_hint_ok(64, all_p, prime, 1u, false, true));
	assert(sched_amp_prime_hint_ok(64, no_prime, prime, 1u, false, true));
}

int
main(void)
{
	test_auto_mask_detection();
	test_pick_idle_cpu();
	test_hint_ok();
	puts("test_sched_amp_prime_bias: PASS");
	return 0;
}
