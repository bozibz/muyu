/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * MuyuBusArbiter.h - Freestanding C11/C++17 unified ICC/BCM bandwidth arbiter
 * for SM8635 (Xiaomi Pad 7 Pro / muyu).
 *
 * Architecture goals (Phase 3 B1):
 *   - Replaces uncoordinated per-driver DDR/LLCC votes (GPU HFI GX_BW_PERF_VOTE
 *     in GpuPowerProbe.cpp vs. RPMh MC0/SH0/SH1 writes in MuyuThermal.cpp) with
 *     a single fixed-table arbiter aggregating votes from display, GPU, CPU,
 *     video, UFS, and USB.
 *   - Computes exact, overflow-safe display scanout bandwidth in KB/s:
 *       ceil((w * h * bpp * hz) / (10 * ubwc_ratio_x100))
 *     (mathematically identical to (w * h * bpp * hz) / (1000 * ubwc_ratio_x100 / 100)
 *     without intermediate truncation for non-integer ratios such as 2.5x).
 *   - Snaps aggregated DDR and LLCC demand onto the live SM8635 frequency
 *     tables measured on Android:
 *       DDR  (MHz): 547, 768, 1555, 1708, 2092, 2736, 3187, 3686, 4224
 *       LLCC (MHz): 300, 466.5, 600, 806, 933, 1066
 *     Bus capacity model: 4 x 16-bit LPDDR5X = 8 B/transfer x 2 DDR = 16 B/clk
 *     (1 MHz -> 16,000 KB/s; tenths of MHz -> 1,600 KB/s).
 *   - Zero-client floor is strictly DDR 547 MHz / LLCC 300 MHz.
 *   - Formats compact single-line telemetry for muyu-powertop:
 *       ddr_mhz=...,llcc_mhz=...,disp_kbps=...,gpu_kbps=...,total_kbps=...
 *
 * Kernel-ready constraints:
 *   - Pure freestanding C11 / C++17 (<stdbool.h>, <stddef.h>, <stdint.h> only)
 *   - Zero dynamic allocation (fixed client table, static BSS friendly)
 *   - Zero floating point (pure integer arithmetic + tenths-of-MHz for 466.5)
 *   - Spinlock-protected vote/release/evaluate mutations
 */
#ifndef MUYU_BUS_ARBITER_H
#define MUYU_BUS_ARBITER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Fixed client identifiers (zero dynamic allocation). */
enum muyu_bus_client {
	MUYU_BUS_CLIENT_DISPLAY = 0,
	MUYU_BUS_CLIENT_GPU     = 1,
	MUYU_BUS_CLIENT_CPU     = 2,
	MUYU_BUS_CLIENT_VIDEO   = 3,
	MUYU_BUS_CLIENT_UFS     = 4,
	MUYU_BUS_CLIENT_USB     = 5,
	MUYU_BUS_CLIENT_COUNT   = 6
};

/* Error codes (negative values indicate errors). */
#define MUYU_BUS_OK                0
#define MUYU_BUS_ERR_NULL         (-1)
#define MUYU_BUS_ERR_INVALID      (-2)
#define MUYU_BUS_ERR_TOO_SMALL    (-3)

/* Real SM8635 live OPP table dimensions (measured from Android devfreq). */
#define MUYU_BUS_DDR_LEVEL_COUNT   9u
#define MUYU_BUS_LLCC_LEVEL_COUNT  6u

/* SM8635 bus scaling: 4 x 16-bit LPDDR5X = 16 bytes/clock (16,000 KB/s per MHz). */
#define MUYU_BUS_BYTES_PER_CLOCK   16u
#define MUYU_BUS_KBPS_PER_MHZ      16000ull
#define MUYU_BUS_KBPS_PER_MHZ_X10  1600ull

/* SM8635 hardware floors (zero-client baseline). */
#define MUYU_BUS_DDR_FLOOR_MHZ     547u
#define MUYU_BUS_LLCC_FLOOR_X10    3000u  /* 300.0 MHz */

/* Recommended minimum telemetry buffer size (fits worst-case 64-bit decimal fields). */
#define MUYU_BUS_TELEMETRY_MAX     160u

/* SM8635 live DDR frequency table (MHz), strictly ascending. */
static inline const uint32_t *
muyu_bus_ddr_table_mhz(void)
{
	static const uint32_t k_ddr_mhz[MUYU_BUS_DDR_LEVEL_COUNT] = {
		547u, 768u, 1555u, 1708u, 2092u, 2736u, 3187u, 3686u, 4224u
	};
	return k_ddr_mhz;
}

/* SM8635 live LLCC frequency table (tenths of MHz, zero float), strictly ascending. */
static inline const uint32_t *
muyu_bus_llcc_table_mhz_x10(void)
{
	static const uint32_t k_llcc_mhz_x10[MUYU_BUS_LLCC_LEVEL_COUNT] = {
		3000u, 4665u, 6000u, 8060u, 9330u, 10660u
	};
	return k_llcc_mhz_x10;
}

/* Per-client ICC/BCM bandwidth vote. */
struct muyu_bus_vote {
	uint64_t avg_bw_kbps;
	uint64_t peak_bw_kbps;
	bool     llcc_needed;
	bool     active;
};

/* Aggregated arbitration decision and telemetry snapshot. */
struct muyu_bus_decision {
	uint32_t ddr_mhz;
	uint32_t ddr_idx;
	uint32_t llcc_mhz_x10;
	uint32_t llcc_idx;
	uint32_t active_mask;
	uint32_t llcc_mask;
	uint64_t total_avg_kbps;
	uint64_t max_peak_kbps;
	uint64_t total_kbps;       /* max(total_avg_kbps, max_peak_kbps) */
	uint64_t llcc_avg_kbps;
	uint64_t llcc_max_peak_kbps;
	uint64_t llcc_kbps;        /* max(llcc_avg_kbps, llcc_max_peak_kbps) */
	uint64_t disp_kbps;
	uint64_t gpu_kbps;
	uint64_t disp_avg_kbps;
	uint64_t disp_peak_kbps;
};

/* Fixed-size MuyuBus arbiter state (safe for static BSS zero-init). */
struct muyu_bus_arbiter {
	uint32_t                 lock;
	uint32_t                 _pad;
	struct muyu_bus_vote     clients[MUYU_BUS_CLIENT_COUNT];
	struct muyu_bus_decision last_decision;
};

#define MUYU_BUS_VOTE_INIT { 0u, 0u, false, false }
#define MUYU_BUS_DECISION_INIT \
	{ 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u }
#define MUYU_BUS_ARBITER_INIT \
	{ 0u, 0u, \
	  { MUYU_BUS_VOTE_INIT, MUYU_BUS_VOTE_INIT, MUYU_BUS_VOTE_INIT, \
	    MUYU_BUS_VOTE_INIT, MUYU_BUS_VOTE_INIT, MUYU_BUS_VOTE_INIT }, \
	  MUYU_BUS_DECISION_INIT }

/* Internal lightweight spinlock (matching MuyuTimerRegistry.h). */
static inline void
muyu_bus__lock(struct muyu_bus_arbiter *arb)
{
	while (__atomic_exchange_n(&arb->lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
		while (__atomic_load_n(&arb->lock, __ATOMIC_RELAXED) != 0u) {
#if defined(__aarch64__) || defined(__arm64__)
			__asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
			__asm__ volatile("pause" ::: "memory");
#endif
		}
	}
}

static inline void
muyu_bus__unlock(struct muyu_bus_arbiter *arb)
{
	__atomic_store_n(&arb->lock, 0u, __ATOMIC_RELEASE);
}

/* Saturating unsigned 64-bit addition. */
static inline uint64_t
muyu_bus__sat_add_u64(uint64_t a, uint64_t b)
{
	return (a > UINT64_MAX - b) ? UINT64_MAX : (a + b);
}

/* Portable ISO C11 unsigned 64x64 -> 128-bit multiplication (no __uint128_t). */
static inline void
muyu_bus__mul_u64(uint64_t a, uint64_t b, uint64_t *hi_out, uint64_t *lo_out)
{
	const uint64_t a0 = a & 0xffffffffull;
	const uint64_t a1 = a >> 32;
	const uint64_t b0 = b & 0xffffffffull;
	const uint64_t b1 = b >> 32;

	const uint64_t p00 = a0 * b0;
	const uint64_t p01 = a0 * b1;
	const uint64_t p10 = a1 * b0;
	const uint64_t p11 = a1 * b1;

	const uint64_t mid = (p00 >> 32) + (p01 & 0xffffffffull) + (p10 & 0xffffffffull);
	*lo_out = (p00 & 0xffffffffull) | (mid << 32);
	*hi_out = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
}

/* Portable ISO C11 saturating ceil((hi:lo) / denom) returning uint64_t.
 * Requires denom > 0. Never overflows or triggers undefined behavior.
 */
static inline uint64_t
muyu_bus__div_ceil_u128_by_u64_sat(uint64_t hi, uint64_t lo, uint64_t denom)
{
	if (denom == 0u) {
		return 0u;
	}
	/* Fast path: numerator fits in uint64_t. */
	if (hi == 0u) {
		const uint64_t q = lo / denom;
		const uint64_t r = lo % denom;
		return (r != 0u && q < UINT64_MAX) ? (q + 1u) : q;
	}
	/* If hi >= denom, quotient >= 2^64 and saturates to UINT64_MAX. */
	if (hi >= denom) {
		return UINT64_MAX;
	}

	/* Long division of (hi:lo) by denom where hi < denom (exact 64-bit quotient). */
	uint64_t rem = hi;
	uint64_t q = 0u;
	for (unsigned i = 0u; i < 64u; ++i) {
		const uint64_t rem_msb = rem >> 63;
		const uint64_t lo_msb = (lo >> 63) & 1u;
		rem = (rem << 1) | lo_msb;
		lo <<= 1;
		q <<= 1;
		if (rem_msb != 0u || rem >= denom) {
			rem -= denom;
			q |= 1u;
		}
	}
	if (rem != 0u && q < UINT64_MAX) {
		q += 1u;
	}
	return q;
}

/* Exact, overflow-safe display scanout bandwidth in KB/s (rounded UP so the
 * bus is never under-voted for a fractional KB/s):
 *
 *   bw_kbps = ceil((width * height * bpp * refresh_hz) / (10 * ubwc_ratio_x100))
 *
 * Equivalent to (w * h * bpp * hz) / (1000 * ubwc_ratio_x100 / 100), keeping
 * exact scaling for non-integer ratios such as 2.5x (ubwc_ratio_x100 = 250).
 *
 * Returns 0 if any input dimension, bpp, refresh_hz, or ubwc_ratio_x100 is 0.
 * Saturates to UINT64_MAX if the quotient exceeds 64 bits.
 */
static inline uint64_t
muyu_bus_calc_display_bw_kbps(uint32_t width, uint32_t height, uint32_t bpp,
                              uint32_t refresh_hz, uint32_t ubwc_ratio_x100)
{
	if (width == 0u || height == 0u || bpp == 0u || refresh_hz == 0u ||
	    ubwc_ratio_x100 == 0u) {
		return 0u;
	}
	const uint64_t pixels = (uint64_t)width * (uint64_t)height;
	const uint64_t bytes_per_sec_factor = (uint64_t)bpp * (uint64_t)refresh_hz;
	uint64_t num_hi = 0u;
	uint64_t num_lo = 0u;
	muyu_bus__mul_u64(pixels, bytes_per_sec_factor, &num_hi, &num_lo);
	const uint64_t denom = 10ull * (uint64_t)ubwc_ratio_x100;
	return muyu_bus__div_ceil_u128_by_u64_sat(num_hi, num_lo, denom);
}

/* Nominal DDR bandwidth capacity (KB/s) for a given DDR clock frequency (MHz). */
static inline uint64_t
muyu_bus_ddr_capacity_kbps(uint32_t ddr_mhz)
{
	return (uint64_t)ddr_mhz * MUYU_BUS_KBPS_PER_MHZ;
}

/* Nominal LLCC bandwidth capacity (KB/s) for a given LLCC clock (tenths of MHz). */
static inline uint64_t
muyu_bus_llcc_capacity_kbps(uint32_t llcc_mhz_x10)
{
	return (uint64_t)llcc_mhz_x10 * MUYU_BUS_KBPS_PER_MHZ_X10;
}

/* Snap DDR bandwidth demand (KB/s) to the lowest SM8635 DDR OPP that covers it.
 * Zero demand returns floor index 0 (547 MHz). Demand above max returns index 8 (4224 MHz).
 */
static inline uint32_t
muyu_bus_snap_ddr_idx(uint64_t bw_kbps)
{
	const uint32_t *table = muyu_bus_ddr_table_mhz();
	for (uint32_t i = 0u; i < MUYU_BUS_DDR_LEVEL_COUNT; ++i) {
		if (bw_kbps <= muyu_bus_ddr_capacity_kbps(table[i])) {
			return i;
		}
	}
	return MUYU_BUS_DDR_LEVEL_COUNT - 1u;
}

static inline uint32_t
muyu_bus_snap_ddr_mhz(uint64_t bw_kbps)
{
	return muyu_bus_ddr_table_mhz()[muyu_bus_snap_ddr_idx(bw_kbps)];
}

/* Snap LLCC bandwidth demand (KB/s) to the lowest SM8635 LLCC OPP that covers it.
 * Zero demand returns floor index 0 (300.0 MHz). Demand above max returns index 5 (1066.0 MHz).
 */
static inline uint32_t
muyu_bus_snap_llcc_idx(uint64_t bw_kbps)
{
	const uint32_t *table = muyu_bus_llcc_table_mhz_x10();
	for (uint32_t i = 0u; i < MUYU_BUS_LLCC_LEVEL_COUNT; ++i) {
		if (bw_kbps <= muyu_bus_llcc_capacity_kbps(table[i])) {
			return i;
		}
	}
	return MUYU_BUS_LLCC_LEVEL_COUNT - 1u;
}

static inline uint32_t
muyu_bus_snap_llcc_mhz_x10(uint64_t bw_kbps)
{
	return muyu_bus_llcc_table_mhz_x10()[muyu_bus_snap_llcc_idx(bw_kbps)];
}

/* Effective demand of a single client vote: max(avg_bw_kbps, peak_bw_kbps). */
static inline uint64_t
muyu_bus__vote_effective_kbps(const struct muyu_bus_vote *v)
{
	if (!v->active) {
		return 0u;
	}
	return (v->peak_bw_kbps > v->avg_bw_kbps) ? v->peak_bw_kbps : v->avg_bw_kbps;
}

/* Pure lockless evaluation helper over a client array (used by arbiter API). */
static inline void
muyu_bus__evaluate_unlocked(const struct muyu_bus_vote clients[MUYU_BUS_CLIENT_COUNT],
                            struct muyu_bus_decision *out)
{
	uint32_t active_mask = 0u;
	uint32_t llcc_mask = 0u;
	uint64_t total_avg = 0u;
	uint64_t max_peak = 0u;
	uint64_t llcc_avg = 0u;
	uint64_t llcc_max_peak = 0u;

	for (uint32_t i = 0u; i < (uint32_t)MUYU_BUS_CLIENT_COUNT; ++i) {
		const struct muyu_bus_vote *v = &clients[i];
		if (!v->active) {
			continue;
		}
		active_mask |= (1u << i);
		total_avg = muyu_bus__sat_add_u64(total_avg, v->avg_bw_kbps);
		if (v->peak_bw_kbps > max_peak) {
			max_peak = v->peak_bw_kbps;
		}
		if (v->llcc_needed) {
			llcc_mask |= (1u << i);
			llcc_avg = muyu_bus__sat_add_u64(llcc_avg, v->avg_bw_kbps);
			if (v->peak_bw_kbps > llcc_max_peak) {
				llcc_max_peak = v->peak_bw_kbps;
			}
		}
	}

	const uint64_t total_kbps = (max_peak > total_avg) ? max_peak : total_avg;
	const uint64_t llcc_kbps = (llcc_max_peak > llcc_avg) ? llcc_max_peak : llcc_avg;
	const uint32_t ddr_idx = (active_mask != 0u) ? muyu_bus_snap_ddr_idx(total_kbps) : 0u;
	const uint32_t llcc_idx = (llcc_mask != 0u) ? muyu_bus_snap_llcc_idx(llcc_kbps) : 0u;

	out->ddr_idx = ddr_idx;
	out->ddr_mhz = muyu_bus_ddr_table_mhz()[ddr_idx];
	out->llcc_idx = llcc_idx;
	out->llcc_mhz_x10 = muyu_bus_llcc_table_mhz_x10()[llcc_idx];
	out->active_mask = active_mask;
	out->llcc_mask = llcc_mask;
	out->total_avg_kbps = total_avg;
	out->max_peak_kbps = max_peak;
	out->total_kbps = total_kbps;
	out->llcc_avg_kbps = llcc_avg;
	out->llcc_max_peak_kbps = llcc_max_peak;
	out->llcc_kbps = llcc_kbps;
	out->disp_kbps = muyu_bus__vote_effective_kbps(&clients[MUYU_BUS_CLIENT_DISPLAY]);
	out->gpu_kbps = muyu_bus__vote_effective_kbps(&clients[MUYU_BUS_CLIENT_GPU]);
	out->disp_avg_kbps = clients[MUYU_BUS_CLIENT_DISPLAY].active
		? clients[MUYU_BUS_CLIENT_DISPLAY].avg_bw_kbps : 0u;
	out->disp_peak_kbps = clients[MUYU_BUS_CLIENT_DISPLAY].active
		? clients[MUYU_BUS_CLIENT_DISPLAY].peak_bw_kbps : 0u;
}

/* Initialize / reset arbiter to zero active clients (547 MHz DDR / 300 MHz LLCC). */
static inline int
muyu_bus_init(struct muyu_bus_arbiter *arb)
{
	if (arb == NULL) {
		return MUYU_BUS_ERR_NULL;
	}
	arb->lock = 0u;
	arb->_pad = 0u;
	for (uint32_t i = 0u; i < (uint32_t)MUYU_BUS_CLIENT_COUNT; ++i) {
		arb->clients[i].avg_bw_kbps = 0u;
		arb->clients[i].peak_bw_kbps = 0u;
		arb->clients[i].llcc_needed = false;
		arb->clients[i].active = false;
	}
	muyu_bus__evaluate_unlocked(arb->clients, &arb->last_decision);
	return MUYU_BUS_OK;
}

/* Submit or update a client vote and recompute DDR/LLCC floors. */
static inline int
muyu_bus_vote(struct muyu_bus_arbiter *arb, enum muyu_bus_client client,
              const struct muyu_bus_vote *vote, struct muyu_bus_decision *out)
{
	if (arb == NULL || vote == NULL) {
		return MUYU_BUS_ERR_NULL;
	}
	if ((uint32_t)client >= (uint32_t)MUYU_BUS_CLIENT_COUNT) {
		return MUYU_BUS_ERR_INVALID;
	}
	muyu_bus__lock(arb);
	if (vote->active) {
		arb->clients[client].avg_bw_kbps = vote->avg_bw_kbps;
		arb->clients[client].peak_bw_kbps = vote->peak_bw_kbps;
		arb->clients[client].llcc_needed = vote->llcc_needed;
		arb->clients[client].active = true;
	} else {
		arb->clients[client].avg_bw_kbps = 0u;
		arb->clients[client].peak_bw_kbps = 0u;
		arb->clients[client].llcc_needed = false;
		arb->clients[client].active = false;
	}
	muyu_bus__evaluate_unlocked(arb->clients, &arb->last_decision);
	if (out != NULL) {
		*out = arb->last_decision;
	}
	muyu_bus__unlock(arb);
	return MUYU_BUS_OK;
}

/* Release a client's vote and recompute DDR/LLCC floors immediately. */
static inline int
muyu_bus_release(struct muyu_bus_arbiter *arb, enum muyu_bus_client client,
                 struct muyu_bus_decision *out)
{
	const struct muyu_bus_vote empty = { 0u, 0u, false, false };
	return muyu_bus_vote(arb, client, &empty, out);
}

/* Convenience helper: compute display scanout bandwidth and submit display vote. */
static inline int
muyu_bus_vote_display_scanout(struct muyu_bus_arbiter *arb,
                              uint32_t width, uint32_t height, uint32_t bpp,
                              uint32_t refresh_hz, uint32_t ubwc_ratio_x100,
                              bool llcc_needed, bool active,
                              struct muyu_bus_decision *out)
{
	if (!active) {
		return muyu_bus_release(arb, MUYU_BUS_CLIENT_DISPLAY, out);
	}
	const uint64_t bw = muyu_bus_calc_display_bw_kbps(width, height, bpp,
	                                                  refresh_hz, ubwc_ratio_x100);
	const struct muyu_bus_vote v = { bw, bw, llcc_needed, true };
	return muyu_bus_vote(arb, MUYU_BUS_CLIENT_DISPLAY, &v, out);
}

/* Snapshot current arbitration decision without modifying client votes. */
static inline int
muyu_bus_evaluate(struct muyu_bus_arbiter *arb, struct muyu_bus_decision *out)
{
	if (arb == NULL || out == NULL) {
		return MUYU_BUS_ERR_NULL;
	}
	muyu_bus__lock(arb);
	muyu_bus__evaluate_unlocked(arb->clients, &arb->last_decision);
	*out = arb->last_decision;
	muyu_bus__unlock(arb);
	return MUYU_BUS_OK;
}

/* Freestanding append helpers (zero <stdio.h> / <string.h> dependency). */
static inline bool
muyu_bus__append_str(char *buf, size_t cap, size_t *pos, const char *s)
{
	while (*s != '\0') {
		if (*pos + 1u >= cap) {
			return false;
		}
		buf[(*pos)++] = *s++;
	}
	return true;
}

static inline bool
muyu_bus__append_u64(char *buf, size_t cap, size_t *pos, uint64_t val)
{
	char tmp[20];
	unsigned n = 0u;
	if (val == 0u) {
		tmp[n++] = '0';
	} else {
		while (val != 0u) {
			tmp[n++] = (char)('0' + (val % 10u));
			val /= 10u;
		}
	}
	while (n > 0u) {
		if (*pos + 1u >= cap) {
			return false;
		}
		buf[(*pos)++] = tmp[--n];
	}
	return true;
}

static inline bool
muyu_bus__append_mhz_x10(char *buf, size_t cap, size_t *pos, uint32_t mhz_x10)
{
	const uint32_t whole = mhz_x10 / 10u;
	const uint32_t frac = mhz_x10 % 10u;
	if (!muyu_bus__append_u64(buf, cap, pos, (uint64_t)whole)) {
		return false;
	}
	if (frac != 0u) {
		if (*pos + 2u >= cap) {
			return false;
		}
		buf[(*pos)++] = '.';
		buf[(*pos)++] = (char)('0' + frac);
	}
	return true;
}

/* 0 ms ramp-up (immediate) / 64 ms ramp-down DRV-2 voting hysteresis defaults. */
#define MUYU_BUS_HYST_UP_MS        0u
#define MUYU_BUS_HYST_DOWN_MS      64u

struct muyu_bus_hysteresis {
	uint32_t cur_ddr_idx;
	uint32_t cur_llcc_idx;
	uint64_t up_since_ms;
	uint64_t down_since_ms;
	bool     up_pending;
	bool     down_pending;
	bool     armed;
};

#define MUYU_BUS_HYST_INIT { 0u, 0u, 0u, 0u, false, false, false }

static inline void
muyu_bus_hyst_init(struct muyu_bus_hysteresis *h)
{
	if (h == NULL) {
		return;
	}
	h->cur_ddr_idx = 0u;
	h->cur_llcc_idx = 0u;
	h->up_since_ms = 0u;
	h->down_since_ms = 0u;
	h->up_pending = false;
	h->down_pending = false;
	h->armed = false;
}

/* Map an SM8635 DDR frequency (MHz) onto MuyuThermal's 3-tier DRV-2 policy:
 *   0 = Idle (547 / 768 MHz)
 *   1 = Mid  (1555 / 1708 / 2092 MHz)
 *   2 = High (2736 / 3187 / 3686 / 4224 MHz)
 */
static inline uint32_t
muyu_bus_tier_for_ddr_mhz(uint32_t ddr_mhz)
{
	if (ddr_mhz <= 768u) {
		return 0u;
	}
	if (ddr_mhz <= 2092u) {
		return 1u;
	}
	return 2u;
}

/* Apply MUYU_BUS_HYST_UP_MS (0 ms = immediate) up / 64 ms down hysteresis to an arbiter decision.
 * Returns true when cur_ddr_idx or cur_llcc_idx changed (including initial arm).
 */
static inline bool
muyu_bus_hyst_update(struct muyu_bus_hysteresis *h,
                     const struct muyu_bus_decision *dec,
                     uint64_t now_ms)
{
	if (h == NULL || dec == NULL) {
		return false;
	}
	const uint32_t tgt_ddr = dec->ddr_idx < MUYU_BUS_DDR_LEVEL_COUNT
		? dec->ddr_idx : (MUYU_BUS_DDR_LEVEL_COUNT - 1u);
	const uint32_t tgt_llcc = dec->llcc_idx < MUYU_BUS_LLCC_LEVEL_COUNT
		? dec->llcc_idx : (MUYU_BUS_LLCC_LEVEL_COUNT - 1u);
	if (!h->armed) {
		h->cur_ddr_idx = tgt_ddr;
		h->cur_llcc_idx = tgt_llcc;
		h->up_pending = false;
		h->down_pending = false;
		h->armed = true;
		return true;
	}
	const bool want_up = (tgt_ddr > h->cur_ddr_idx) || (tgt_llcc > h->cur_llcc_idx);
	const bool want_down = (tgt_ddr < h->cur_ddr_idx) || (tgt_llcc < h->cur_llcc_idx);
	bool changed = false;
	if (want_up) {
		h->down_pending = false;
		if (MUYU_BUS_HYST_UP_MS == 0u) {
			if (tgt_ddr > h->cur_ddr_idx) {
				h->cur_ddr_idx = tgt_ddr;
				changed = true;
			}
			if (tgt_llcc > h->cur_llcc_idx) {
				h->cur_llcc_idx = tgt_llcc;
				changed = true;
			}
			h->up_pending = false;
		} else if (!h->up_pending) {
			h->up_pending = true;
			h->up_since_ms = now_ms;
		} else if (now_ms >= h->up_since_ms &&
		           (now_ms - h->up_since_ms) >= MUYU_BUS_HYST_UP_MS) {
			if (tgt_ddr > h->cur_ddr_idx) {
				h->cur_ddr_idx = tgt_ddr;
				changed = true;
			}
			if (tgt_llcc > h->cur_llcc_idx) {
				h->cur_llcc_idx = tgt_llcc;
				changed = true;
			}
			h->up_pending = false;
		}
	} else {
		h->up_pending = false;
	}
	if (!want_up && want_down) {
		if (!h->down_pending) {
			h->down_pending = true;
			h->down_since_ms = now_ms;
		} else if (now_ms >= h->down_since_ms &&
		           (now_ms - h->down_since_ms) >= MUYU_BUS_HYST_DOWN_MS) {
			if (tgt_ddr < h->cur_ddr_idx) {
				h->cur_ddr_idx = tgt_ddr;
				changed = true;
			}
			if (tgt_llcc < h->cur_llcc_idx) {
				h->cur_llcc_idx = tgt_llcc;
				changed = true;
			}
			h->down_pending = false;
		}
	} else {
		h->down_pending = false;
	}
	return changed;
}

/* RPMh BCM command word encoding constants (dynamic unit from live cmd-db). */
#define MUYU_BUS_BCM_COMMIT_BIT    0x40000000u
#define MUYU_BUS_BCM_VALID_BIT     0x20000000u
#define MUYU_BUS_BCM_VOTE_MAX      0x3fffu
#define MUYU_BUS_BCM_X_SHIFT       14u
#define MUYU_BUS_BCM_RELEASE_WORD  MUYU_BUS_BCM_COMMIT_BIT

/* Compute 14-bit saturated BCM x (avg) and y (peak) vote fields from KB/s and
 * a live cmd-db BCM unit (bytes/sec). Returns false if unit_bps == 0 or NULL.
 */
static inline bool
muyu_bus_calc_bcm_xy_kbps(uint64_t avg_kbps, uint64_t peak_kbps,
                          uint32_t unit_bps,
                          uint16_t *x_out, uint16_t *y_out)
{
	if (unit_bps == 0u || x_out == NULL || y_out == NULL) {
		return false;
	}
	uint64_t hi = 0u, lo = 0u;
	muyu_bus__mul_u64(avg_kbps, 1000ull, &hi, &lo);
	const uint64_t x = muyu_bus__div_ceil_u128_by_u64_sat(hi, lo, (uint64_t)unit_bps);
	muyu_bus__mul_u64(peak_kbps, 1000ull, &hi, &lo);
	const uint64_t y = muyu_bus__div_ceil_u128_by_u64_sat(hi, lo, (uint64_t)unit_bps);
	*x_out = (x > MUYU_BUS_BCM_VOTE_MAX) ? (uint16_t)MUYU_BUS_BCM_VOTE_MAX : (uint16_t)x;
	*y_out = (y > MUYU_BUS_BCM_VOTE_MAX) ? (uint16_t)MUYU_BUS_BCM_VOTE_MAX : (uint16_t)y;
	return true;
}

/* Encode an RPMh BCM command word from KB/s and live cmd-db unit_bps.
 * Zero avg+peak encodes COMMIT-only release (0x40000000 when commit=true);
 * non-zero encodes COMMIT | VALID | (x << 14) | y. Returns 0 if unit_bps == 0.
 */
static inline uint32_t
muyu_bus_encode_bcm_word_kbps(uint64_t avg_kbps, uint64_t peak_kbps,
                              uint32_t unit_bps, bool commit)
{
	if (unit_bps == 0u) {
		return 0u;
	}
	if (avg_kbps == 0u && peak_kbps == 0u) {
		return commit ? MUYU_BUS_BCM_COMMIT_BIT : 0u;
	}
	uint16_t x = 0u, y = 0u;
	if (!muyu_bus_calc_bcm_xy_kbps(avg_kbps, peak_kbps, unit_bps, &x, &y)) {
		return 0u;
	}
	return (commit ? MUYU_BUS_BCM_COMMIT_BIT : 0u) |
	       MUYU_BUS_BCM_VALID_BIT |
	       ((uint32_t)x << MUYU_BUS_BCM_X_SHIFT) |
	       (uint32_t)y;
}

/* Format compact powertop telemetry line:
 *   ddr_mhz=...,llcc_mhz=...,disp_kbps=...,gpu_kbps=...,total_kbps=...
 *
 * Returns bytes written (excluding NUL) on success, MUYU_BUS_ERR_NULL if
 * dec/buf is NULL, or MUYU_BUS_ERR_TOO_SMALL if buf_size is insufficient
 * (always NUL-terminating buf when buf_size > 0).
 */
static inline int
muyu_bus_format_telemetry(const struct muyu_bus_decision *dec,
                          char *buf, size_t buf_size)
{
	if (dec == NULL || buf == NULL) {
		return MUYU_BUS_ERR_NULL;
	}
	if (buf_size == 0u) {
		return MUYU_BUS_ERR_TOO_SMALL;
	}
	size_t pos = 0u;
	const bool ok =
		muyu_bus__append_str(buf, buf_size, &pos, "ddr_mhz=") &&
		muyu_bus__append_u64(buf, buf_size, &pos, (uint64_t)dec->ddr_mhz) &&
		muyu_bus__append_str(buf, buf_size, &pos, ",llcc_mhz=") &&
		muyu_bus__append_mhz_x10(buf, buf_size, &pos, dec->llcc_mhz_x10) &&
		muyu_bus__append_str(buf, buf_size, &pos, ",disp_kbps=") &&
		muyu_bus__append_u64(buf, buf_size, &pos, dec->disp_kbps) &&
		muyu_bus__append_str(buf, buf_size, &pos, ",gpu_kbps=") &&
		muyu_bus__append_u64(buf, buf_size, &pos, dec->gpu_kbps) &&
		muyu_bus__append_str(buf, buf_size, &pos, ",total_kbps=") &&
		muyu_bus__append_u64(buf, buf_size, &pos, dec->total_kbps);
	buf[pos] = '\0';
	return ok ? (int)pos : MUYU_BUS_ERR_TOO_SMALL;
}

#ifdef __cplusplus
}
#endif

#endif /* MUYU_BUS_ARBITER_H */
