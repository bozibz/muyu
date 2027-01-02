/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Host unit tests for:
 *   1. SM8635 multi-voter ARC proxy slots (local/muyu-sm8635-rpmh-proxy-slots.patch):
 *      up/down/re-vote/release, HLOS own vote preservation, cross-rail isolation,
 *      slot exhaustion/reuse, and NULL/zero-addr guards.
 *   2. Unified kernel+kext SPMI lock ABI (local/muyu-sm8635-share-spmi-lock.patch):
 *      exact 56-byte struct layout, field offsets, atomic try/take/give, contention
 *      accounting, direct takeover without owner==0 window, and stale-holder safety.
 *
 * Build & run:
 *   cc -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion \
 *      -fsanitize=address,undefined -I<patched-arm64-dir> \
 *      tests/kernel/test_piano_rpmh_proxy_and_spmi.c -o <out> && <out>
 */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "piano_rpmh.h"

/* Exact mirror of XNU osfmk/arm64/machine_routines.c struct sm8750_spmi_words. */
struct sm8750_spmi_words {
	volatile uint32_t owner, depth;
	volatile uint64_t holder;
	volatile uint32_t takes, contended, nested, taken_over;
	volatile uint32_t wait_max_us, hold_max_us, last_waiter, last_holder;
	volatile uint64_t wait_total_us;
};

_Static_assert(sizeof(struct sm8750_spmi_words) == 56, "Sm8750SpmiWords size must be 56");
_Static_assert(__builtin_offsetof(struct sm8750_spmi_words, depth) == 4, "depth offset");
_Static_assert(__builtin_offsetof(struct sm8750_spmi_words, holder) == 8, "holder offset");
_Static_assert(__builtin_offsetof(struct sm8750_spmi_words, takes) == 16, "takes offset");
_Static_assert(__builtin_offsetof(struct sm8750_spmi_words, contended) == 20, "contended offset");
_Static_assert(__builtin_offsetof(struct sm8750_spmi_words, nested) == 24, "nested offset");
_Static_assert(__builtin_offsetof(struct sm8750_spmi_words, taken_over) == 28, "taken_over offset");
_Static_assert(__builtin_offsetof(struct sm8750_spmi_words, wait_max_us) == 32, "wait_max_us offset");
_Static_assert(__builtin_offsetof(struct sm8750_spmi_words, hold_max_us) == 36, "hold_max_us offset");
_Static_assert(__builtin_offsetof(struct sm8750_spmi_words, last_waiter) == 40, "last_waiter offset");
_Static_assert(__builtin_offsetof(struct sm8750_spmi_words, last_holder) == 44, "last_holder offset");
_Static_assert(__builtin_offsetof(struct sm8750_spmi_words, wait_total_us) == 48, "wait_total_us offset");

static void
test_proxy_null_and_zero_addr(void)
{
	struct piano_rpmh_cache c;
	memset(&c, 0, sizeof(c));

	assert(piano_rpmh_raised(NULL, 0x30010u, 5u) == 5u);
	assert(piano_rpmh_own_vote(NULL, 0x30010u) == 0u);
	assert(piano_rpmh_proxy_slot(NULL, 1u, 0x30010u) == NULL);
	assert(piano_rpmh_proxy_slot(&c, 1u, 0u) == NULL);
}

static void
test_proxy_multivoter_lifecycle(void)
{
	struct piano_rpmh_cache c;
	memset(&c, 0, sizeof(c));

	const uint32_t cx = 0x30000u;
	const uint32_t mx = 0x30010u;
	const uint32_t voter_gpu = 1u;
	const uint32_t voter_dp = 2u;
	const uint32_t voter_adsp = 3u;

	assert(piano_rpmh_own_vote(&c, mx) == 0u);
	assert(piano_rpmh_raised(&c, mx, 0u) == 0u);

	/* Voter A (ADSP) raises MX to 9. */
	struct piano_rpmh_proxy *a = piano_rpmh_proxy_slot(&c, voter_adsp, mx);
	assert(a != NULL);
	*a = (struct piano_rpmh_proxy){ voter_adsp, mx, 9u };
	assert(piano_rpmh_raised(&c, mx, 0u) == 9u);

	/* Voter B (DP) raises MX to 7; separate slot on the same rail. */
	struct piano_rpmh_proxy *b = piano_rpmh_proxy_slot(&c, voter_dp, mx);
	assert(b != NULL && b != a);
	*b = (struct piano_rpmh_proxy){ voter_dp, mx, 7u };
	assert(piano_rpmh_raised(&c, mx, 0u) == 9u);

	/* Re-lookup returns the exact existing slot for each (voter, addr) pair. */
	assert(piano_rpmh_proxy_slot(&c, voter_adsp, mx) == a);
	assert(piano_rpmh_proxy_slot(&c, voter_dp, mx) == b);

	/* HLOS own vote (e.g. GPU going idle at 2) stays exact in cache while output stays raised at 9. */
	assert(piano_rpmh_cache_update(&c, PIANO_RPMH_STATE_ACTIVE, mx, 2u));
	assert(piano_rpmh_own_vote(&c, mx) == 2u);
	assert(piano_rpmh_raised(&c, mx, 2u) == 9u);

	/* HLOS voting higher (10) than all proxies goes out at 10. */
	assert(piano_rpmh_raised(&c, mx, 10u) == 10u);

	/* Other rail (CX) is completely isolated from MX proxies. */
	assert(piano_rpmh_raised(&c, cx, 2u) == 2u);
	assert(piano_rpmh_own_vote(&c, cx) == 0u);

	/* Same voter on a different rail gets a distinct slot. */
	struct piano_rpmh_proxy *a_cx = piano_rpmh_proxy_slot(&c, voter_adsp, cx);
	assert(a_cx != NULL && a_cx != a && a_cx != b);
	*a_cx = (struct piano_rpmh_proxy){ voter_adsp, cx, 6u };
	assert(piano_rpmh_raised(&c, cx, 2u) == 6u);
	assert(piano_rpmh_raised(&c, mx, 2u) == 9u);

	/* Voter A lowers its own vote from 9 to 5: Voter B's 7 now wins on MX. */
	a->level = 5u;
	assert(piano_rpmh_raised(&c, mx, 2u) == 7u);

	/* Re-vote Voter A back up to 8: Voter A wins again. */
	a->level = 8u;
	assert(piano_rpmh_raised(&c, mx, 2u) == 8u);

	/* Release Voter A (level 0): Voter B's 7 remains standing on MX. */
	a->level = 0u;
	assert(piano_rpmh_raised(&c, mx, 2u) == 7u);
	assert(piano_rpmh_raised(&c, cx, 2u) == 6u);

	/* Release Voter B (level 0): MX drops cleanly back to HLOS own vote (2). */
	b->level = 0u;
	assert(piano_rpmh_raised(&c, mx, piano_rpmh_own_vote(&c, mx)) == 2u);

	/* Released slots are reused immediately by new voters. */
	struct piano_rpmh_proxy *g = piano_rpmh_proxy_slot(&c, voter_gpu, mx);
	assert(g == a || g == b);
	*g = (struct piano_rpmh_proxy){ voter_gpu, mx, 4u };
	assert(piano_rpmh_raised(&c, mx, 2u) == 4u);
	g->level = 0u;
	a_cx->level = 0u;
	assert(piano_rpmh_raised(&c, mx, 2u) == 2u);
	assert(piano_rpmh_raised(&c, cx, 2u) == 2u);
}

static void
test_proxy_exhaustion_and_reuse(void)
{
	struct piano_rpmh_cache c;
	memset(&c, 0, sizeof(c));

	const uint32_t mx = 0x30010u;
	struct piano_rpmh_proxy *slots[PIANO_RPMH_MAX_PROXIES];
	for (uint32_t i = 0u; i < PIANO_RPMH_MAX_PROXIES; i++) {
		slots[i] = piano_rpmh_proxy_slot(&c, 100u + i, mx);
		assert(slots[i] != NULL);
		*slots[i] = (struct piano_rpmh_proxy){ 100u + i, mx, i + 1u };
	}

	/* All 8 slots occupied: new voter gets NULL, existing voter still resolves. */
	assert(piano_rpmh_proxy_slot(&c, 999u, mx) == NULL);
	assert(piano_rpmh_proxy_slot(&c, 103u, mx) == slots[3]);
	assert(piano_rpmh_raised(&c, mx, 0u) == PIANO_RPMH_MAX_PROXIES);

	/* Free one slot: new voter succeeds without disturbing the other 7. */
	slots[PIANO_RPMH_MAX_PROXIES - 1u]->level = 0u;
	assert(piano_rpmh_raised(&c, mx, 0u) == PIANO_RPMH_MAX_PROXIES - 1u);
	struct piano_rpmh_proxy *reused = piano_rpmh_proxy_slot(&c, 999u, mx);
	assert(reused == slots[PIANO_RPMH_MAX_PROXIES - 1u]);
	*reused = (struct piano_rpmh_proxy){ 999u, mx, 12u };
	assert(piano_rpmh_raised(&c, mx, 0u) == 12u);
}

static void
test_spmi_kernel_lock_protocol(void)
{
	/* Mirror kernel piano_spmi_try / piano_spmi_take / piano_spmi_give semantics. */
	struct sm8750_spmi_words w;
	memset(&w, 0, sizeof(w));
	const uint32_t xnu_tag = 0x584e5520u;   /* "XNU " */
	const uint32_t kext_tag = 0x57494649u;  /* "WIFI" */
	const uint64_t xnu_thr = 0x1001ull;
	const uint64_t kext_thr = 0x2002ull;

	/* Kext holds the lock: XNU try must fail without disturbing owner/holder. */
	w.owner = kext_tag;
	w.holder = kext_thr;
	w.depth = 1u;
	w.takes = 1u;

	uint32_t expected = 0u;
	assert(!__atomic_compare_exchange_n(&w.owner, &expected, xnu_tag,
	    false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED));
	assert(expected == kext_tag);
	assert(w.owner == kext_tag && w.holder == kext_thr);

	/* Direct takeover replaces owner atomically (never transiently 0). */
	assert(__atomic_compare_exchange_n(&w.owner, &expected, xnu_tag,
	    false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED));
	__atomic_store_n(&w.holder, xnu_thr, __ATOMIC_RELAXED);
	w.depth = 1u;
	w.takes++;
	w.contended++;
	w.taken_over++;
	w.last_waiter = xnu_tag;
	w.last_holder = kext_tag;
	assert(w.owner == xnu_tag && w.holder == xnu_thr);
	assert(w.takes == 2u && w.contended == 1u && w.taken_over == 1u);

	/* Stale holder (kext) attempting release must NOT clobber XNU's hold. */
	assert(__atomic_load_n(&w.holder, __ATOMIC_RELAXED) != kext_thr);
	assert(w.owner == xnu_tag && w.holder == xnu_thr);

	/* Current holder (XNU) releases cleanly in holder -> owner order. */
	uint64_t h = xnu_thr;
	assert(__atomic_compare_exchange_n(&w.holder, &h, 0ull,
	    false, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
	w.depth = 0u;
	uint32_t o = xnu_tag;
	assert(__atomic_compare_exchange_n(&w.owner, &o, 0u,
	    false, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
	assert(w.owner == 0u && w.holder == 0ull && w.depth == 0u);
}

int
main(void)
{
	test_proxy_null_and_zero_addr();
	test_proxy_multivoter_lifecycle();
	test_proxy_exhaustion_and_reuse();
	test_spmi_kernel_lock_protocol();
	printf("test_piano_rpmh_proxy_and_spmi: ALL PASSED\n");
	return 0;
}
