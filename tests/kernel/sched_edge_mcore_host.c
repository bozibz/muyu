/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Host unit tests for osfmk/kern/sched_edge_mcore_policy.h
 * Driven automatically by tests/kernel/test_sched_edge_mcore.py.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "kern/sched_edge_x4.h"

static void
test_x4_isolation(void)
{
	for (uint32_t bucket = 0; bucket < SCHED_EDGE_MCORE_BUCKET_MAX; ++bucket) {
		for (uint32_t target = 0; target < 3; ++target) {
			assert(sched_edge_x4_target(target, bucket, false) == target);
			uint32_t expected = bucket == SCHED_EDGE_MCORE_BUCKET_FIXPRI &&
			    target == SCHED_EDGE_MCORE_PSET_P ? SCHED_EDGE_MCORE_PSET_M : target;
			assert(sched_edge_x4_target(target, bucket, true) == expected);
		}
	}
}

static void
test_user_app_buckets(void)
{
	/* Normal user app (tg_id=42, flags=0): FIXPRI/FG/IN -> P (Super X4), DF -> M (4x A720), UT/BG -> E. */
	assert(sched_edge_mcore_bucket_pset_type(42ULL, 0u, false, SCHED_EDGE_MCORE_BUCKET_FIXPRI) == SCHED_EDGE_MCORE_PSET_P);
	assert(sched_edge_mcore_bucket_pset_type(42ULL, 0u, false, SCHED_EDGE_MCORE_BUCKET_FG) == SCHED_EDGE_MCORE_PSET_P);
	assert(sched_edge_mcore_bucket_pset_type(42ULL, 0u, false, SCHED_EDGE_MCORE_BUCKET_IN) == SCHED_EDGE_MCORE_PSET_P);
	assert(sched_edge_mcore_bucket_pset_type(42ULL, 0u, false, SCHED_EDGE_MCORE_BUCKET_DF) == SCHED_EDGE_MCORE_PSET_M);
	assert(sched_edge_mcore_bucket_pset_type(42ULL, 0u, false, SCHED_EDGE_MCORE_BUCKET_UT) == SCHED_EDGE_MCORE_PSET_E);
	assert(sched_edge_mcore_bucket_pset_type(42ULL, 0u, false, SCHED_EDGE_MCORE_BUCKET_BG) == SCHED_EDGE_MCORE_PSET_E);
}

static void
test_critical_compositor_buckets(void)
{
	/* WindowServer CRITICAL TG: FIXPRI/FG/IN/DF -> P (8-wide 3.014 GHz X4 Super, spills P->M w=16), UT/BG -> E. */
	const uint32_t crit = SCHED_EDGE_MCORE_TG_CRITICAL;
	assert(sched_edge_mcore_bucket_pset_type(10ULL, crit, false, SCHED_EDGE_MCORE_BUCKET_FIXPRI) == SCHED_EDGE_MCORE_PSET_P);
	assert(sched_edge_mcore_bucket_pset_type(10ULL, crit, false, SCHED_EDGE_MCORE_BUCKET_FG) == SCHED_EDGE_MCORE_PSET_P);
	assert(sched_edge_mcore_bucket_pset_type(10ULL, crit, false, SCHED_EDGE_MCORE_BUCKET_IN) == SCHED_EDGE_MCORE_PSET_P);
	assert(sched_edge_mcore_bucket_pset_type(10ULL, crit, false, SCHED_EDGE_MCORE_BUCKET_DF) == SCHED_EDGE_MCORE_PSET_P);
	assert(sched_edge_mcore_bucket_pset_type(10ULL, crit, false, SCHED_EDGE_MCORE_BUCKET_UT) == SCHED_EDGE_MCORE_PSET_E);
	assert(sched_edge_mcore_bucket_pset_type(10ULL, crit, false, SCHED_EDGE_MCORE_BUCKET_BG) == SCHED_EDGE_MCORE_PSET_E);

	/* Isolated connectivity or EFFICIENT/BEST_EFFORT overrides stay off P (except FIXPRI->M) even if CRITICAL is set. */
	assert(sched_edge_mcore_bucket_pset_type(11ULL, crit, true, SCHED_EDGE_MCORE_BUCKET_FIXPRI) == SCHED_EDGE_MCORE_PSET_M);
	assert(sched_edge_mcore_bucket_pset_type(11ULL, crit, true, SCHED_EDGE_MCORE_BUCKET_FG) == SCHED_EDGE_MCORE_PSET_E);
	assert(sched_edge_mcore_bucket_pset_type(12ULL, crit | SCHED_EDGE_MCORE_TG_EFFICIENT, false, SCHED_EDGE_MCORE_BUCKET_FG) == SCHED_EDGE_MCORE_PSET_E);
}

static void
test_system_and_isolated_buckets(void)
{
	/* System / background / VM / IO_STORAGE TGs: urgent FIXPRI/FG/IN -> M, DF/UT/BG -> E. */
	const uint64_t sys_ids[] = {
		SCHED_EDGE_MCORE_TGID_SYSTEM,
		SCHED_EDGE_MCORE_TGID_BACKGROUND,
		SCHED_EDGE_MCORE_TGID_VM,
		SCHED_EDGE_MCORE_TGID_IO_STORAGE,
		SCHED_EDGE_MCORE_TGID_PERF_CONTROLLER,
		SCHED_EDGE_MCORE_TGID_CELLULAR,
	};
	for (size_t i = 0; i < sizeof(sys_ids) / sizeof(sys_ids[0]); i++) {
		assert(sched_edge_mcore_bucket_pset_type(sys_ids[i], 0u, false, SCHED_EDGE_MCORE_BUCKET_FIXPRI) == SCHED_EDGE_MCORE_PSET_M);
		assert(sched_edge_mcore_bucket_pset_type(sys_ids[i], 0u, false, SCHED_EDGE_MCORE_BUCKET_FG) == SCHED_EDGE_MCORE_PSET_M);
		assert(sched_edge_mcore_bucket_pset_type(sys_ids[i], 0u, false, SCHED_EDGE_MCORE_BUCKET_IN) == SCHED_EDGE_MCORE_PSET_M);
		assert(sched_edge_mcore_bucket_pset_type(sys_ids[i], 0u, false, SCHED_EDGE_MCORE_BUCKET_DF) == SCHED_EDGE_MCORE_PSET_E);
		assert(sched_edge_mcore_bucket_pset_type(sys_ids[i], 0u, false, SCHED_EDGE_MCORE_BUCKET_UT) == SCHED_EDGE_MCORE_PSET_E);
		assert(sched_edge_mcore_bucket_pset_type(sys_ids[i], 0u, false, SCHED_EDGE_MCORE_BUCKET_BG) == SCHED_EDGE_MCORE_PSET_E);
	}

	/* Isolated connectivity daemons & EFFICIENT/BEST_EFFORT TGs: only FIXPRI -> M, rest -> E. */
	assert(sched_edge_mcore_bucket_pset_type(55ULL, 0u, true, SCHED_EDGE_MCORE_BUCKET_FIXPRI) == SCHED_EDGE_MCORE_PSET_M);
	assert(sched_edge_mcore_bucket_pset_type(55ULL, 0u, true, SCHED_EDGE_MCORE_BUCKET_FG) == SCHED_EDGE_MCORE_PSET_E);
	assert(sched_edge_mcore_bucket_pset_type(55ULL, 0u, true, SCHED_EDGE_MCORE_BUCKET_DF) == SCHED_EDGE_MCORE_PSET_E);
	assert(sched_edge_mcore_bucket_pset_type(56ULL, SCHED_EDGE_MCORE_TG_EFFICIENT, false, SCHED_EDGE_MCORE_BUCKET_FIXPRI) == SCHED_EDGE_MCORE_PSET_M);
	assert(sched_edge_mcore_bucket_pset_type(56ULL, SCHED_EDGE_MCORE_TG_EFFICIENT, false, SCHED_EDGE_MCORE_BUCKET_FG) == SCHED_EDGE_MCORE_PSET_E);
	assert(sched_edge_mcore_bucket_pset_type(57ULL, SCHED_EDGE_MCORE_TG_BEST_EFFORT, false, SCHED_EDGE_MCORE_BUCKET_IN) == SCHED_EDGE_MCORE_PSET_E);
}

static void
test_edge_matrix_and_transitivity(void)
{
	uint32_t w_pm = 0, w_mp = 0, w_me = 0, w_pe = 0, w_em = 0, w_ep = 0, w_up = 0;
	bool mig = false, steal = false;

	/* FIXPRI..DF: P->M (16) spills X4 (WindowServer CRITICAL / FG) onto 4x A720 first; M->P (24) < M->E (48) allows saturated M (DF / urgent system) to burst onto idle X4. */
	for (uint32_t b = SCHED_EDGE_MCORE_BUCKET_FIXPRI; b <= SCHED_EDGE_MCORE_BUCKET_DF; b++) {
		sched_edge_mcore_edge_params_for_bucket(SCHED_EDGE_MCORE_PSET_P, SCHED_EDGE_MCORE_PSET_M, b, &w_pm, &mig, &steal);
		assert(mig && steal && w_pm == SCHED_EDGE_MCORE_WEIGHT_P_TO_M);
		assert(w_pm > 2u); /* Leaves room for CONFIG_SCHED_PERF_ISLANDS -= dst_pset->pset_id */

		sched_edge_mcore_edge_params_for_bucket(SCHED_EDGE_MCORE_PSET_M, SCHED_EDGE_MCORE_PSET_P, b, &w_mp, &mig, &steal);
		assert(mig && steal && w_mp == SCHED_EDGE_MCORE_WEIGHT_M_TO_P);

		sched_edge_mcore_edge_params_for_bucket(SCHED_EDGE_MCORE_PSET_M, SCHED_EDGE_MCORE_PSET_E, b, &w_me, &mig, &steal);
		assert(mig && steal && w_me == SCHED_EDGE_MCORE_WEIGHT_M_TO_E);

		sched_edge_mcore_edge_params_for_bucket(SCHED_EDGE_MCORE_PSET_P, SCHED_EDGE_MCORE_PSET_E, b, &w_pe, &mig, &steal);
		assert(mig && steal && w_pe == SCHED_EDGE_MCORE_WEIGHT_P_TO_E);

		sched_edge_mcore_edge_params_for_bucket(SCHED_EDGE_MCORE_PSET_E, SCHED_EDGE_MCORE_PSET_M, b, &w_em, &mig, &steal);
		assert(mig && steal && w_em == SCHED_EDGE_MCORE_WEIGHT_E_TO_M);

		sched_edge_mcore_edge_params_for_bucket(SCHED_EDGE_MCORE_PSET_E, SCHED_EDGE_MCORE_PSET_P, b, &w_ep, &mig, &steal);
		assert(mig && steal && w_ep == SCHED_EDGE_MCORE_WEIGHT_E_TO_P);

		/* Ordering invariants: P spills to M before E; M spills to P before E; E spills to M before P. */
		assert(w_pm < w_pe);
		assert(w_mp < w_me);
		assert(w_em < w_ep);
		assert(w_me < w_pe);
	}

	/* UT/BG: edges into Super (E->P, M->P) must remain disallowed to keep background storms off X4. */
	const uint32_t up_pairs[2][2] = {
		{SCHED_EDGE_MCORE_PSET_E, SCHED_EDGE_MCORE_PSET_P},
		{SCHED_EDGE_MCORE_PSET_M, SCHED_EDGE_MCORE_PSET_P},
	};
	for (uint32_t b = SCHED_EDGE_MCORE_BUCKET_UT; b < SCHED_EDGE_MCORE_BUCKET_MAX; b++) {
		for (size_t i = 0; i < 2; i++) {
			sched_edge_mcore_edge_params_for_bucket(up_pairs[i][0], up_pairs[i][1], b, &w_up, &mig, &steal);
			assert(!mig && !steal && w_up == 0u);
		}
	}
	/* Legacy bucket-less wrapper defaults to UT strictness. */
	for (size_t i = 0; i < 2; i++) {
		sched_edge_mcore_edge_params(up_pairs[i][0], up_pairs[i][1], &w_up, &mig, &steal);
		assert(!mig && !steal && w_up == 0u);
	}

	/* Verify full per-bucket transitivity AND non-decreasing QoS strictness (matches sched_edge_config_verify). */
	const uint32_t types[3] = {SCHED_EDGE_MCORE_PSET_E, SCHED_EDGE_MCORE_PSET_M, SCHED_EDGE_MCORE_PSET_P};
	for (uint32_t b = 0; b < SCHED_EDGE_MCORE_BUCKET_MAX; b++) {
		for (size_t a = 0; a < 3; a++) {
			for (size_t c = 0; c < 3; c++) {
				if (b > 0) {
					uint32_t wb = 0, wh = 0;
					bool mb = false, sb = false, mh = false, sh = false;
					sched_edge_mcore_edge_params_for_bucket(types[a], types[c], b, &wb, &mb, &sb);
					sched_edge_mcore_edge_params_for_bucket(types[a], types[c], b - 1u, &wh, &mh, &sh);
					assert(!(mb && !mh));
					assert(!(sb && !sh));
				}
				if (a == c) {
					continue; /* 2-cycles (e.g. E<->M) skip self-edge check per XNU next_id != dst_id */
				}
				for (size_t mid = 0; mid < 3; mid++) {
					uint32_t w1 = 0, w2 = 0, w3 = 0;
					bool m1 = false, s1 = false, m2 = false, s2 = false, m3 = false, s3 = false;
					sched_edge_mcore_edge_params_for_bucket(types[a], types[mid], b, &w1, &m1, &s1);
					sched_edge_mcore_edge_params_for_bucket(types[mid], types[c], b, &w2, &m2, &s2);
					sched_edge_mcore_edge_params_for_bucket(types[a], types[c], b, &w3, &m3, &s3);
					if (m1 && m2) {
						assert(m3 && s3);
					}
				}
			}
		}
	}
}

static void
test_bounded_interactivity_delta(void)
{
	const uint64_t base = 50000ULL;
	const uint64_t q = 10000ULL;

	/* Zero or negative load adds no quantum penalty. */
	assert(sched_clutch_bounded_interactivity_delta(base, q, 0, 8) == base);
	assert(sched_clutch_bounded_interactivity_delta(base, q, -3, 8) == base);

	/* Below 2 * cpu_count (16 on 8-core SM8635): scales linearly. */
	assert(sched_clutch_bounded_interactivity_delta(base, q, 1, 8) == base + 1ULL * q);
	assert(sched_clutch_bounded_interactivity_delta(base, q, 15, 8) == base + 15ULL * q);
	assert(sched_clutch_bounded_interactivity_delta(base, q, 16, 8) == base + 16ULL * q);

	/* Above 2 * cpu_count: capped at 2 * cpu_count = 16. */
	assert(sched_clutch_bounded_interactivity_delta(base, q, 17, 8) == base + 16ULL * q);
	assert(sched_clutch_bounded_interactivity_delta(base, q, 500, 8) == base + 16ULL * q);

	/* Degenerate cpu_count <= 0 falls back to max_load = 2. */
	assert(sched_clutch_bounded_interactivity_delta(base, q, 1, 0) == base + 1ULL * q);
	assert(sched_clutch_bounded_interactivity_delta(base, q, 10, 0) == base + 2ULL * q);
	assert(sched_clutch_bounded_interactivity_delta(base, q, 10, -1) == base + 2ULL * q);
}

int
main(void)
{
	test_x4_isolation();
	test_user_app_buckets();
	test_critical_compositor_buckets();
	test_system_and_isolated_buckets();
	test_edge_matrix_and_transitivity();
	test_bounded_interactivity_delta();
	puts("sched_edge_mcore_host: ALL PASSED");
	return 0;
}
