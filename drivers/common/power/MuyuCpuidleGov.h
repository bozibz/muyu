/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * MuyuCpuidleGov.h - Freestanding C11 predictive cpuidle governor helper and
 * l3-off gate diagnostics for SM8635 (muyu).
 *
 * Clean-room design note:
 *   参考机制：TEO/menu 空闲预测思路，未复制代码。
 *   Only the public conceptual ideas are used: comparing measured idle
 *   residency against the planned timer tick, tracking recent hit vs.
 *   early non-timer wakeup (intercept) bins, and capping idle state depth
 *   when recent wakes were short. Zero GPL/Linux/Android code is copied.
 *
 * Kernel-ready constraints:
 *   - Pure C11, freestanding (<stdbool.h>, <stddef.h>, <stdint.h> only)
 *   - Zero dynamic allocation (fixed-size static-friendly structs)
 *   - Zero floating point (pure integer arithmetic + shift decay)
 *   - Default-OFF gate: piano-cpuidle-gov=0 (legacy fixed threshold)
 */
#ifndef MUYU_CPUIDLE_GOV_H
#define MUYU_CPUIDLE_GOV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* SM8635 (muyu) idle state levels matching piano_pm_policy.h (verified against stock DTB). */
#define MUYU_CPUIDLE_GOV_LEVELS          6u
#define MUYU_CPUIDLE_STATE_WFI           0u
#define MUYU_CPUIDLE_STATE_PC            1u
#define MUYU_CPUIDLE_STATE_RAIL_PC       2u
#define MUYU_CPUIDLE_STATE_L3_OFF        3u
#define MUYU_CPUIDLE_STATE_CX_RET        4u
#define MUYU_CPUIDLE_STATE_LLCC_OFF      5u
#define MUYU_CPUIDLE_GOV_DEFAULT_MAX_LEVEL MUYU_CPUIDLE_STATE_L3_OFF

/* Topology: cores 0..2 = E (dom0), 3..6 = P (dom1), 7 = X (dom2). */
#define MUYU_CPUIDLE_GOV_MAX_CPUS        8u
#define MUYU_CPUIDLE_GOV_DOMAINS         3u
#define MUYU_CPUIDLE_GOV_DOMAIN_E        0u
#define MUYU_CPUIDLE_GOV_DOMAIN_P        1u
#define MUYU_CPUIDLE_GOV_DOMAIN_X        2u
#define MUYU_CPUIDLE_GOV_E_CLUSTER_MASK  0x07u
#define MUYU_CPUIDLE_GOV_P_CLUSTER_MASK  0x78u
#define MUYU_CPUIDLE_GOV_X_CLUSTER_MASK  0x80u
#define MUYU_CPUIDLE_GOV_ALL_MASK        0xffu

/* Default boot-arg policy: piano-cpuidle-gov=0 (legacy fixed threshold). */
#define MUYU_CPUIDLE_GOV_MODE_LEGACY     0u
#define MUYU_CPUIDLE_GOV_MODE_PREDICTIVE 1u
#define MUYU_CPUIDLE_GOV_DEFAULT_MODE    MUYU_CPUIDLE_GOV_MODE_LEGACY

/* Per-CPU history ring and intercept histogram parameters (zero-alloc). */
#define MUYU_CPUIDLE_GOV_RING_SIZE       8u   /* Must be a power of 2. */
#define MUYU_CPUIDLE_GOV_BIN_COUNT       MUYU_CPUIDLE_GOV_LEVELS
#define MUYU_CPUIDLE_GOV_DECAY_PERIOD    64u
#define MUYU_CPUIDLE_GOV_DECAY_SHIFT     1u

/* Guard against timestamp wraparound or inverted deltas (half of uint64_t). */
#define MUYU_CPUIDLE_GOV_MAX_SPAN_US     (UINT64_MAX >> 1)

/* External blocker bitflags for domain states (l3-off, cx-ret, llcc-off). */
#define MUYU_CPUIDLE_BLK_NONE            0u
#define MUYU_CPUIDLE_BLK_LLCC            (1u << 0) /* SCID 12 not 0x1fff / bonus != 0 */
#define MUYU_CPUIDLE_BLK_RPMH            (1u << 1) /* RPMh sleep vote / TCS busy */

/* State descriptor matching SM8635 values from muyu-sm8635-pm-audit-fixes.patch. */
struct muyu_cpuidle_gov_state {
	const char *name;
	uint32_t    param;
	uint32_t    entry_us;
	uint32_t    exit_us;
	uint32_t    residency_us;
};

static inline const struct muyu_cpuidle_gov_state *
muyu_cpuidle_gov_states_e(void)
{
	static const struct muyu_cpuidle_gov_state k_states_e[MUYU_CPUIDLE_GOV_LEVELS] = {
		{ "wfi",      0x00000000u, 0u,    0u,    0u },
		{ "pc",       0x40000003u, 250u,  900u,  3200u },
		{ "rail-pc",  0x40000004u, 550u,  1200u, 6700u },
		{ "l3-off",   0x41000044u, 750u,  2350u, 9144u },
		{ "cx-ret",   0x41001344u, 1561u, 2801u, 8550u },
		{ "llcc-off", 0x4100b344u, 2800u, 4400u, 10150u },
	};
	return k_states_e;
}

static inline const struct muyu_cpuidle_gov_state *
muyu_cpuidle_gov_states_p(void)
{
	static const struct muyu_cpuidle_gov_state k_states_p[MUYU_CPUIDLE_GOV_LEVELS] = {
		{ "wfi",      0x00000000u, 0u,    0u,    0u },
		{ "pc",       0x40000003u, 400u,  1100u, 4011u },
		{ "rail-pc",  0x40000004u, 550u,  1250u, 7951u },
		{ "l3-off",   0x41000044u, 750u,  2350u, 9144u },
		{ "cx-ret",   0x41001344u, 1561u, 2801u, 8550u },
		{ "llcc-off", 0x4100b344u, 2800u, 4400u, 10150u },
	};
	return k_states_p;
}

/* CPU7 (Cortex-X4 Prime) stock DTB latencies: gold-plus-c3 / gold-plus-cluster3-c4. */
static inline const struct muyu_cpuidle_gov_state *
muyu_cpuidle_gov_states_prime(void)
{
	static const struct muyu_cpuidle_gov_state k_states_prime[MUYU_CPUIDLE_GOV_LEVELS] = {
		{ "wfi",      0x00000000u, 0u,    0u,    0u },
		{ "pc",       0x40000003u, 450u,  1200u, 6230u },
		{ "rail-pc",  0x40000004u, 500u,  1350u, 7480u },
		{ "l3-off",   0x41000044u, 750u,  2350u, 9144u },
		{ "cx-ret",   0x41001344u, 1561u, 2801u, 8550u },
		{ "llcc-off", 0x4100b344u, 2800u, 4400u, 10150u },
	};
	return k_states_prime;
}

static inline const struct muyu_cpuidle_gov_state *
muyu_cpuidle_gov_state_table(uint32_t cpu)
{
	if (cpu < 3u) {
		return muyu_cpuidle_gov_states_e();
	}
	if (cpu < 7u) {
		return muyu_cpuidle_gov_states_p();
	}
	return muyu_cpuidle_gov_states_prime();
}

static inline uint32_t
muyu_cpuidle_gov_domain_for_cpu(uint32_t cpu)
{
	if (cpu < 3u) {
		return MUYU_CPUIDLE_GOV_DOMAIN_E;
	}
	if (cpu < 7u) {
		return MUYU_CPUIDLE_GOV_DOMAIN_P;
	}
	return MUYU_CPUIDLE_GOV_DOMAIN_X;
}

/* Per-CPU and per-domain gate diagnostics. */
struct muyu_cpuidle_gov_stats {
	uint64_t selected[MUYU_CPUIDLE_GOV_LEVELS];
	uint64_t blocked_by_timer;
	uint64_t blocked_by_peer_busy;
	uint64_t blocked_by_latency;
	uint64_t blocked_by_llcc;
	uint64_t blocked_by_rpmh;
	uint64_t blocked_by_predicted_short;
	uint64_t blocked_by_disabled;
	uint64_t intercepts;
	uint64_t hits;
	uint64_t clamped_zero_delta;
};

struct muyu_cpuidle_gov_sample {
	uint64_t duration_us;
	uint8_t  was_intercept;
};

struct muyu_cpuidle_gov_cpu {
	struct muyu_cpuidle_gov_sample ring[MUYU_CPUIDLE_GOV_RING_SIZE];
	uint32_t ring_head;
	uint32_t ring_count;
	uint32_t intercept_bins[MUYU_CPUIDLE_GOV_BIN_COUNT];
	uint32_t hit_bins[MUYU_CPUIDLE_GOV_BIN_COUNT];
	uint32_t total_obs;
	uint32_t decay_ops;
	struct muyu_cpuidle_gov_stats stats;
};

struct muyu_cpuidle_gov {
	uint32_t mode; /* MUYU_CPUIDLE_GOV_MODE_LEGACY (0) or PREDICTIVE (1) */
	struct muyu_cpuidle_gov_cpu   cpus[MUYU_CPUIDLE_GOV_MAX_CPUS];
	struct muyu_cpuidle_gov_stats domains[MUYU_CPUIDLE_GOV_DOMAINS];
};

/* Inputs for a single idle-state selection decision. */
struct muyu_cpuidle_gov_input {
	uint32_t cpu;
	uint32_t max_level;        /* Deepest allowed level (0..5; daily default 3). */
	uint64_t timer_us;         /* Distance to this CPU's next timer tick (us). */
	uint64_t all_timer_us;     /* Earliest timer across all CPUs (us), used for domain states. */
	uint32_t idle_mask;        /* Bitmask of idle CPUs including `cpu`. */
	uint32_t all_mask;         /* Bitmask of all CPUs required for domain states (0 => 0xff). */
	uint32_t latency_limit_us; /* Tightest exit-latency hold (UINT32_MAX = none). */
	uint32_t blocker_flags;    /* Bitmask of MUYU_CPUIDLE_BLK_*. */
	uint8_t  disabled[MUYU_CPUIDLE_GOV_LEVELS]; /* Non-zero if PSCI disabled level. */
};

/* Output of a single selection decision. */
struct muyu_cpuidle_gov_decision {
	uint32_t level;            /* Selected state index (0..5). */
	uint32_t hard_level;       /* Deepest state allowed by non-predictive gates. */
	uint32_t power_state;      /* PSCI extended power_state parameter. */
	bool     predicted_capped; /* True if predictive governor capped below hard_level. */
};

/* Zero-initialize a governor instance (default-OFF: mode = 0). */
static inline void
muyu_cpuidle_gov_init(struct muyu_cpuidle_gov *gov)
{
	if (gov == NULL) {
		return;
	}
	uint8_t *p = (uint8_t *)gov;
	for (size_t i = 0; i < sizeof(*gov); i++) {
		p[i] = 0u;
	}
	gov->mode = MUYU_CPUIDLE_GOV_DEFAULT_MODE;
}

/* Set governor mode (piano-cpuidle-gov=0/1). Invalid values fail safe to 0. */
static inline void
muyu_cpuidle_gov_set_mode(struct muyu_cpuidle_gov *gov, uint32_t mode)
{
	if (gov == NULL) {
		return;
	}
	gov->mode = (mode == MUYU_CPUIDLE_GOV_MODE_PREDICTIVE)
	    ? MUYU_CPUIDLE_GOV_MODE_PREDICTIVE
	    : MUYU_CPUIDLE_GOV_MODE_LEGACY;
}

/* Safe unsigned timestamp delta (returns 0 and sets *invalid on wrap/invert/zero). */
static inline uint64_t
muyu_cpuidle_gov_safe_delta_us(uint64_t start_us, uint64_t end_us, bool *invalid)
{
	if (end_us <= start_us) {
		if (invalid != NULL) {
			*invalid = true;
		}
		return 0u;
	}
	uint64_t delta = end_us - start_us;
	if (delta > MUYU_CPUIDLE_GOV_MAX_SPAN_US) {
		if (invalid != NULL) {
			*invalid = true;
		}
		return 0u;
	}
	if (invalid != NULL) {
		*invalid = false;
	}
	return delta;
}

/* Classify an idle duration (us) into state residency bin 0..5.
 * Note: SM8635 stock DTB gives cx-ret min-residency 8550 us < l3-off 9144 us;
 * require l3-off's residency gate before classifying into cx-ret/llcc-off. */
static inline uint32_t
muyu_cpuidle_gov_bin_for_us(const struct muyu_cpuidle_gov_state *table, uint64_t duration_us)
{
	if (duration_us < table[MUYU_CPUIDLE_STATE_PC].residency_us) {
		return MUYU_CPUIDLE_STATE_WFI;
	}
	if (duration_us < table[MUYU_CPUIDLE_STATE_RAIL_PC].residency_us) {
		return MUYU_CPUIDLE_STATE_PC;
	}
	if (duration_us < table[MUYU_CPUIDLE_STATE_L3_OFF].residency_us) {
		return MUYU_CPUIDLE_STATE_RAIL_PC;
	}
	if (duration_us >= table[MUYU_CPUIDLE_STATE_LLCC_OFF].residency_us) {
		return MUYU_CPUIDLE_STATE_LLCC_OFF;
	}
	if (duration_us >= table[MUYU_CPUIDLE_STATE_CX_RET].residency_us) {
		return MUYU_CPUIDLE_STATE_CX_RET;
	}
	return MUYU_CPUIDLE_STATE_L3_OFF;
}

/* Record one completed idle residency sample for `cpu`. */
static inline void
muyu_cpuidle_gov_record(
    struct muyu_cpuidle_gov *gov,
    uint32_t cpu,
    uint64_t planned_us,
    uint64_t measured_us,
    bool timer_woke)
{
	if (gov == NULL || cpu >= MUYU_CPUIDLE_GOV_MAX_CPUS) {
		return;
	}
	struct muyu_cpuidle_gov_cpu *c = &gov->cpus[cpu];
	struct muyu_cpuidle_gov_stats *ds = &gov->domains[muyu_cpuidle_gov_domain_for_cpu(cpu)];
	const struct muyu_cpuidle_gov_state *table = muyu_cpuidle_gov_state_table(cpu);

	if (measured_us > MUYU_CPUIDLE_GOV_MAX_SPAN_US) {
		measured_us = MUYU_CPUIDLE_GOV_MAX_SPAN_US;
		c->stats.clamped_zero_delta++;
		ds->clamped_zero_delta++;
	}

	uint32_t meas_bin = muyu_cpuidle_gov_bin_for_us(table, measured_us);
	uint32_t plan_bin = muyu_cpuidle_gov_bin_for_us(table, planned_us);
	bool is_intercept = (!timer_woke && meas_bin < plan_bin);

	c->ring[c->ring_head].duration_us = measured_us;
	c->ring[c->ring_head].was_intercept = is_intercept ? 1u : 0u;
	c->ring_head = (c->ring_head + 1u) & (MUYU_CPUIDLE_GOV_RING_SIZE - 1u);
	if (c->ring_count < MUYU_CPUIDLE_GOV_RING_SIZE) {
		c->ring_count++;
	}

	if (is_intercept) {
		c->intercept_bins[meas_bin]++;
		c->stats.intercepts++;
		ds->intercepts++;
	} else {
		c->hit_bins[meas_bin]++;
		c->stats.hits++;
		ds->hits++;
	}

	c->total_obs++;
	if (c->total_obs >= MUYU_CPUIDLE_GOV_DECAY_PERIOD) {
		for (uint32_t b = 0u; b < MUYU_CPUIDLE_GOV_BIN_COUNT; b++) {
			c->intercept_bins[b] >>= MUYU_CPUIDLE_GOV_DECAY_SHIFT;
			c->hit_bins[b] >>= MUYU_CPUIDLE_GOV_DECAY_SHIFT;
		}
		c->total_obs = 0u;
		c->decay_ops++;
	}
}

/* Timestamp-based wrapper: safely ignores zero/inverted/wrapped deltas. */
static inline bool
muyu_cpuidle_gov_record_ts(
    struct muyu_cpuidle_gov *gov,
    uint32_t cpu,
    uint64_t start_us,
    uint64_t end_us,
    uint64_t planned_us,
    bool timer_woke)
{
	if (gov == NULL || cpu >= MUYU_CPUIDLE_GOV_MAX_CPUS) {
		return false;
	}
	bool invalid = false;
	uint64_t delta = muyu_cpuidle_gov_safe_delta_us(start_us, end_us, &invalid);
	if (invalid) {
		struct muyu_cpuidle_gov_cpu *c = &gov->cpus[cpu];
		struct muyu_cpuidle_gov_stats *ds = &gov->domains[muyu_cpuidle_gov_domain_for_cpu(cpu)];
		c->stats.clamped_zero_delta++;
		ds->clamped_zero_delta++;
		return false;
	}
	muyu_cpuidle_gov_record(gov, cpu, planned_us, delta, timer_woke);
	return true;
}

/* Clean-room TEO/menu-inspired state cap based on recent intercepts + ring. */
static inline uint32_t
muyu_cpuidle_gov_predict_level(
    const struct muyu_cpuidle_gov_cpu *c,
    const struct muyu_cpuidle_gov_state *table,
    uint32_t hard_level)
{
	if (hard_level == 0u || c->ring_count == 0u) {
		return hard_level;
	}

	uint32_t cand = hard_level;
	while (cand > 0u) {
		uint32_t target_res = table[cand].residency_us;

		/* Recent ring check: count short non-timer intercepts in recent history. */
		uint32_t short_intercepts = 0u;
		for (uint32_t i = 0u; i < c->ring_count; i++) {
			if (c->ring[i].was_intercept != 0u && c->ring[i].duration_us < target_res) {
				short_intercepts++;
			}
		}

		/*
		 * If strictly more than half of the recent idle ring consisted of
		 * early non-timer wakes shorter than this state's residency, avoid it.
		 */
		if (short_intercepts * 2u > c->ring_count) {
			cand--;
			continue;
		}

		/*
		 * Cumulative intercept histogram check (with unanimous-quiet recovery):
		 * If early non-timer intercepts below `cand` outnumber idle periods
		 * that reached `cand` or deeper, cap below `cand` — unless the entire
		 * ring is full and free of short intercepts (storm has clearly ended).
		 */
		bool ring_clean = (c->ring_count == MUYU_CPUIDLE_GOV_RING_SIZE && short_intercepts == 0u);
		if (!ring_clean) {
			uint64_t early_intercepts = 0u;
			uint64_t deep_reached = 0u;
			for (uint32_t b = 0u; b < cand; b++) {
				early_intercepts += c->intercept_bins[b];
			}
			for (uint32_t b = cand; b < MUYU_CPUIDLE_GOV_BIN_COUNT; b++) {
				deep_reached += c->hit_bins[b];
				deep_reached += c->intercept_bins[b];
			}
			if (early_intercepts > deep_reached) {
				cand--;
				continue;
			}
		}
		break;
	}
	return cand;
}

/* Select the deepest justified idle state and update per-CPU + per-domain counters. */
static inline struct muyu_cpuidle_gov_decision
muyu_cpuidle_gov_select(
    struct muyu_cpuidle_gov *gov,
    const struct muyu_cpuidle_gov_input *in)
{
	struct muyu_cpuidle_gov_decision out = { 0u, 0u, 0u, false };
	if (gov == NULL || in == NULL || in->cpu >= MUYU_CPUIDLE_GOV_MAX_CPUS) {
		return out;
	}

	struct muyu_cpuidle_gov_cpu *c = &gov->cpus[in->cpu];
	struct muyu_cpuidle_gov_stats *ds = &gov->domains[muyu_cpuidle_gov_domain_for_cpu(in->cpu)];
	const struct muyu_cpuidle_gov_state *table = muyu_cpuidle_gov_state_table(in->cpu);

	uint32_t max_level = in->max_level;
	if (max_level >= MUYU_CPUIDLE_GOV_LEVELS) {
		/* Fail safe to l3-off (3); cx-ret/llcc-off require explicit 4 or 5. */
		max_level = MUYU_CPUIDLE_GOV_DEFAULT_MAX_LEVEL;
	}
	uint32_t all_mask = (in->all_mask != 0u) ? in->all_mask : MUYU_CPUIDLE_GOV_ALL_MASK;

	/* Hard architectural gates (identical in legacy mode 0 and predictive mode 1). */
	uint32_t hard_level = MUYU_CPUIDLE_STATE_WFI;
	for (uint32_t l = 1u; l <= max_level; l++) {
		if (in->disabled[l] != 0u) {
			c->stats.blocked_by_disabled++;
			ds->blocked_by_disabled++;
			break;
		}
		if (table[l].exit_us > in->latency_limit_us) {
			c->stats.blocked_by_latency++;
			ds->blocked_by_latency++;
			break;
		}
		if (in->timer_us < table[l].residency_us) {
			c->stats.blocked_by_timer++;
			ds->blocked_by_timer++;
			break;
		}
		if (l >= MUYU_CPUIDLE_STATE_L3_OFF) {
			if ((in->idle_mask & all_mask) != all_mask) {
				c->stats.blocked_by_peer_busy++;
				ds->blocked_by_peer_busy++;
				break;
			}
			if (in->all_timer_us < table[l].residency_us) {
				c->stats.blocked_by_timer++;
				ds->blocked_by_timer++;
				break;
			}
			if ((in->blocker_flags & MUYU_CPUIDLE_BLK_LLCC) != 0u) {
				c->stats.blocked_by_llcc++;
				ds->blocked_by_llcc++;
				break;
			}
			if ((in->blocker_flags & MUYU_CPUIDLE_BLK_RPMH) != 0u) {
				c->stats.blocked_by_rpmh++;
				ds->blocked_by_rpmh++;
				break;
			}
		}
		hard_level = l;
	}

	uint32_t chosen = hard_level;
	if (gov->mode == MUYU_CPUIDLE_GOV_MODE_PREDICTIVE && hard_level > MUYU_CPUIDLE_STATE_WFI) {
		uint32_t predicted = muyu_cpuidle_gov_predict_level(c, table, hard_level);
		if (predicted < hard_level) {
			chosen = predicted;
			out.predicted_capped = true;
			c->stats.blocked_by_predicted_short++;
			ds->blocked_by_predicted_short++;
		}
	}

	c->stats.selected[chosen]++;
	ds->selected[chosen]++;

	out.level = chosen;
	out.hard_level = hard_level;
	out.power_state = table[chosen].param;
	return out;
}

/* Timestamp-based selection wrapper (handles wraparound/zero-delta safely). */
static inline struct muyu_cpuidle_gov_decision
muyu_cpuidle_gov_select_ts(
    struct muyu_cpuidle_gov *gov,
    const struct muyu_cpuidle_gov_input *base_in,
    uint64_t now_us,
    uint64_t cpu_until_us,
    uint64_t all_until_us)
{
	struct muyu_cpuidle_gov_decision zero_out = { 0u, 0u, 0u, false };
	if (gov == NULL || base_in == NULL || base_in->cpu >= MUYU_CPUIDLE_GOV_MAX_CPUS) {
		return zero_out;
	}
	bool cpu_bad = false;
	bool all_bad = false;
	uint64_t timer_us = muyu_cpuidle_gov_safe_delta_us(now_us, cpu_until_us, &cpu_bad);
	uint64_t all_timer_us = muyu_cpuidle_gov_safe_delta_us(now_us, all_until_us, &all_bad);
	if (cpu_bad) {
		gov->cpus[base_in->cpu].stats.clamped_zero_delta++;
		gov->domains[muyu_cpuidle_gov_domain_for_cpu(base_in->cpu)].clamped_zero_delta++;
		timer_us = 0u;
	}
	if (all_bad) {
		all_timer_us = 0u;
	}

	struct muyu_cpuidle_gov_input in = *base_in;
	in.timer_us = timer_us;
	in.all_timer_us = all_timer_us;
	return muyu_cpuidle_gov_select(gov, &in);
}

#ifdef __cplusplus
}
#endif

#endif /* MUYU_CPUIDLE_GOV_H */
