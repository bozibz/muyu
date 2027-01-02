/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * MuyuTimerRegistry.h - Freestanding C11/C++ unified periodic timer registry
 * and >= 10% leeway enforcement helper for SM8635 (muyu).
 *
 * Architecture goals (Phase 2 A3):
 *   - Every unavoidable periodic timer carries >= 10% leeway (e.g.
 *     kIOTimeOptionsWithLeeway / thread_call_enter_delayed_with_leeway).
 *   - Every periodic timer registers in a fixed-size, zero-malloc registry
 *     exported via sysctl (e.g. machdep.muyu_timers) for muyu-powertop.
 *   - Event-driven timers (period_us == 0 or event_driven == true) can also
 *     be tracked for observability and wake-count auditing.
 *
 * Kernel-ready constraints:
 *   - Pure freestanding C11 / C++ compatible (<stdbool.h>, <stddef.h>, <stdint.h>)
 *   - Zero dynamic allocation (fixed table, static BSS friendly)
 *   - Zero floating point (overflow-safe integer arithmetic)
 *   - Lock-free atomic fire_count increments (safe from timer/IRQ callbacks)
 *   - Spinlock-protected register/unregister/lookup table mutations
 */
#ifndef MUYU_TIMER_REGISTRY_H
#define MUYU_TIMER_REGISTRY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Fixed table sizing (zero dynamic allocation). */
#define MUYU_TIMER_REGISTRY_MAX_ENTRIES  64u
#define MUYU_TIMER_NAME_MAX              40u
#define MUYU_TIMER_OWNER_MAX             32u

/* Minimum leeway ratio: leeway_us >= ceil(period_us / 10) (>= 10%). */
#define MUYU_TIMER_LEEWAY_DIVISOR        10u
#define MUYU_TIMER_MIN_LEEWAY_PCT        10u

/* Error codes (non-negative return values are slot handles or byte counts). */
#define MUYU_TIMER_OK                     0
#define MUYU_TIMER_ERR_NULL              (-1)
#define MUYU_TIMER_ERR_INVALID           (-2)
#define MUYU_TIMER_ERR_DUPLICATE         (-3)
#define MUYU_TIMER_ERR_FULL              (-4)
#define MUYU_TIMER_ERR_NOT_FOUND         (-5)
#define MUYU_TIMER_ERR_TOO_SMALL         (-6)

/* Registry entry snapshot / slot definition. */
struct muyu_timer_entry {
	char     name[MUYU_TIMER_NAME_MAX];
	char     owner_kext[MUYU_TIMER_OWNER_MAX];
	uint64_t period_us;
	uint64_t leeway_us;
	uint64_t fire_count;
	bool     event_driven;
	bool     active;
	bool     occupied;
};

/* Unified fixed-size timer registry (safe for static BSS zero-init). */
struct muyu_timer_registry {
	uint32_t                lock;
	uint32_t                count;
	struct muyu_timer_entry slots[MUYU_TIMER_REGISTRY_MAX_ENTRIES];
};

#define MUYU_TIMER_REGISTRY_INIT { 0u, 0u, { { { 0 }, { 0 }, 0u, 0u, 0u, false, false, false } } }

/* Internal lightweight spinlock (table mutations only; fire_count is lock-free). */
static inline void
muyu_timer__lock(struct muyu_timer_registry *reg)
{
	while (__atomic_exchange_n(&reg->lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
		while (__atomic_load_n(&reg->lock, __ATOMIC_RELAXED) != 0u) {
#if defined(__aarch64__) || defined(__arm64__)
			__asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
			__asm__ volatile("pause" ::: "memory");
#endif
		}
	}
}

static inline void
muyu_timer__unlock(struct muyu_timer_registry *reg)
{
	__atomic_store_n(&reg->lock, 0u, __ATOMIC_RELEASE);
}

/* Overflow-safe integer ceiling division: ceil(period_us / 10). */
static inline uint64_t
muyu_timer_min_leeway_us(uint64_t period_us)
{
	if (period_us == 0u) {
		return 0u;
	}
	return (period_us / MUYU_TIMER_LEEWAY_DIVISOR) +
	       ((period_us % MUYU_TIMER_LEEWAY_DIVISOR) != 0u ? 1u : 0u);
}

/* Clamp requested leeway to at least ceil(period_us / 10) for periodic timers. */
static inline uint64_t
muyu_timer_clamp_leeway_us(uint64_t period_us, uint64_t requested_leeway_us)
{
	if (period_us == 0u) {
		return requested_leeway_us;
	}
	const uint64_t min_leeway = muyu_timer_min_leeway_us(period_us);
	return (requested_leeway_us < min_leeway) ? min_leeway : requested_leeway_us;
}

/* Overflow-safe integer leeway percentage: floor((leeway_us * 100) / period_us). */
static inline uint64_t
muyu_timer_leeway_pct(uint64_t period_us, uint64_t leeway_us)
{
	if (period_us == 0u) {
		return 0u;
	}
	const uint64_t q = leeway_us / period_us;
	const uint64_t r = leeway_us % period_us;
	if (q > UINT64_MAX / 100u) {
		return UINT64_MAX;
	}
	const uint64_t base = q * 100u;
	uint64_t frac = 0u;
	if (r <= UINT64_MAX / 100u) {
		frac = (r * 100u) / period_us;
	} else {
		const uint64_t denom = period_us / 100u;
		frac = (denom > 0u) ? (r / denom) : 0u;
		if (frac > 99u) {
			frac = 99u;
		}
	}
	if (frac > UINT64_MAX - base) {
		return UINT64_MAX;
	}
	return base + frac;
}

/* Freestanding string helpers (avoid <string.h> / <stdio.h> dependencies). */
static inline bool
muyu_timer__token_valid(const char *s, size_t max_buf)
{
	if (s == NULL || max_buf < 2u || s[0] == '\0') {
		return false;
	}
	size_t len = 0u;
	while (s[len] != '\0') {
		const unsigned char c = (unsigned char)s[len];
		/* Reject control chars, whitespace, and key=value delimiters. */
		if (c <= 0x20u || c == 0x7fu || c == ',' || c == '=' || c == ';') {
			return false;
		}
		++len;
		if (len >= max_buf) {
			return false;
		}
	}
	return true;
}

static inline bool
muyu_timer__str_eq(const char *a, const char *b, size_t max_buf)
{
	for (size_t i = 0u; i < max_buf; ++i) {
		if (a[i] != b[i]) {
			return false;
		}
		if (a[i] == '\0') {
			return true;
		}
	}
	return false;
}

static inline void
muyu_timer__str_copy(char *dst, const char *src, size_t max_buf)
{
	size_t i = 0u;
	while (i + 1u < max_buf && src[i] != '\0') {
		dst[i] = src[i];
		++i;
	}
	dst[i] = '\0';
}

static inline void
muyu_timer__zero_entry(struct muyu_timer_entry *e)
{
	e->name[0] = '\0';
	e->owner_kext[0] = '\0';
	__atomic_store_n(&e->period_us, 0u, __ATOMIC_RELAXED);
	__atomic_store_n(&e->leeway_us, 0u, __ATOMIC_RELAXED);
	__atomic_store_n(&e->fire_count, 0u, __ATOMIC_RELAXED);
	__atomic_store_n(&e->event_driven, false, __ATOMIC_RELAXED);
	__atomic_store_n(&e->active, false, __ATOMIC_RELAXED);
	__atomic_store_n(&e->occupied, false, __ATOMIC_RELEASE);
}

static inline void
muyu_timer_registry_init(struct muyu_timer_registry *reg)
{
	if (reg == NULL) {
		return;
	}
	__atomic_store_n(&reg->lock, 0u, __ATOMIC_RELAXED);
	__atomic_store_n(&reg->count, 0u, __ATOMIC_RELAXED);
	for (size_t i = 0u; i < MUYU_TIMER_REGISTRY_MAX_ENTRIES; ++i) {
		muyu_timer__zero_entry(&reg->slots[i]);
	}
}

/*
 * Register a timer entry.
 *
 * Returns non-negative slot handle [0, MUYU_TIMER_REGISTRY_MAX_ENTRIES) on
 * success, or a negative MUYU_TIMER_ERR_* code on failure.
 * For periodic timers (period_us > 0), requested_leeway_us is clamped up to
 * at least ceil(period_us / 10).
 */
static inline int32_t
muyu_timer_register(struct muyu_timer_registry *reg,
                    const char                 *name,
                    const char                 *owner_kext,
                    uint64_t                    period_us,
                    uint64_t                    requested_leeway_us,
                    bool                        event_driven,
                    bool                        active)
{
	if (reg == NULL) {
		return MUYU_TIMER_ERR_NULL;
	}
	if (!muyu_timer__token_valid(name, MUYU_TIMER_NAME_MAX) ||
	    !muyu_timer__token_valid(owner_kext, MUYU_TIMER_OWNER_MAX)) {
		return MUYU_TIMER_ERR_INVALID;
	}

	const uint64_t clamped_leeway = muyu_timer_clamp_leeway_us(period_us, requested_leeway_us);

	muyu_timer__lock(reg);
	int32_t free_idx = -1;
	for (size_t i = 0u; i < MUYU_TIMER_REGISTRY_MAX_ENTRIES; ++i) {
		struct muyu_timer_entry *e = &reg->slots[i];
		if (__atomic_load_n(&e->occupied, __ATOMIC_RELAXED)) {
			if (muyu_timer__str_eq(e->name, name, MUYU_TIMER_NAME_MAX)) {
				muyu_timer__unlock(reg);
				return MUYU_TIMER_ERR_DUPLICATE;
			}
		} else if (free_idx < 0) {
			free_idx = (int32_t)i;
		}
	}

	if (free_idx < 0) {
		muyu_timer__unlock(reg);
		return MUYU_TIMER_ERR_FULL;
	}

	struct muyu_timer_entry *slot = &reg->slots[free_idx];
	muyu_timer__str_copy(slot->name, name, MUYU_TIMER_NAME_MAX);
	muyu_timer__str_copy(slot->owner_kext, owner_kext, MUYU_TIMER_OWNER_MAX);
	__atomic_store_n(&slot->period_us, period_us, __ATOMIC_RELAXED);
	__atomic_store_n(&slot->leeway_us, clamped_leeway, __ATOMIC_RELAXED);
	__atomic_store_n(&slot->fire_count, 0u, __ATOMIC_RELAXED);
	__atomic_store_n(&slot->event_driven, event_driven, __ATOMIC_RELAXED);
	__atomic_store_n(&slot->active, active, __ATOMIC_RELAXED);
	__atomic_store_n(&slot->occupied, true, __ATOMIC_RELEASE);
	__atomic_store_n(&reg->count, reg->count + 1u, __ATOMIC_RELEASE);
	muyu_timer__unlock(reg);

	return free_idx;
}

static inline int32_t
muyu_timer_find(struct muyu_timer_registry *reg, const char *name)
{
	if (reg == NULL) {
		return MUYU_TIMER_ERR_NULL;
	}
	if (!muyu_timer__token_valid(name, MUYU_TIMER_NAME_MAX)) {
		return MUYU_TIMER_ERR_INVALID;
	}
	muyu_timer__lock(reg);
	for (size_t i = 0u; i < MUYU_TIMER_REGISTRY_MAX_ENTRIES; ++i) {
		const struct muyu_timer_entry *e = &reg->slots[i];
		if (__atomic_load_n(&e->occupied, __ATOMIC_RELAXED) &&
		    muyu_timer__str_eq(e->name, name, MUYU_TIMER_NAME_MAX)) {
			muyu_timer__unlock(reg);
			return (int32_t)i;
		}
	}
	muyu_timer__unlock(reg);
	return MUYU_TIMER_ERR_NOT_FOUND;
}

static inline int32_t
muyu_timer_unregister(struct muyu_timer_registry *reg, int32_t handle)
{
	if (reg == NULL) {
		return MUYU_TIMER_ERR_NULL;
	}
	if (handle < 0 || (size_t)handle >= MUYU_TIMER_REGISTRY_MAX_ENTRIES) {
		return MUYU_TIMER_ERR_INVALID;
	}
	muyu_timer__lock(reg);
	struct muyu_timer_entry *slot = &reg->slots[handle];
	if (!__atomic_load_n(&slot->occupied, __ATOMIC_RELAXED)) {
		muyu_timer__unlock(reg);
		return MUYU_TIMER_ERR_NOT_FOUND;
	}
	muyu_timer__zero_entry(slot);
	if (reg->count > 0u) {
		__atomic_store_n(&reg->count, reg->count - 1u, __ATOMIC_RELEASE);
	}
	muyu_timer__unlock(reg);
	return MUYU_TIMER_OK;
}

static inline int32_t
muyu_timer_unregister_by_name(struct muyu_timer_registry *reg, const char *name)
{
	if (reg == NULL) {
		return MUYU_TIMER_ERR_NULL;
	}
	if (!muyu_timer__token_valid(name, MUYU_TIMER_NAME_MAX)) {
		return MUYU_TIMER_ERR_INVALID;
	}
	muyu_timer__lock(reg);
	for (size_t i = 0u; i < MUYU_TIMER_REGISTRY_MAX_ENTRIES; ++i) {
		struct muyu_timer_entry *slot = &reg->slots[i];
		if (__atomic_load_n(&slot->occupied, __ATOMIC_RELAXED) &&
		    muyu_timer__str_eq(slot->name, name, MUYU_TIMER_NAME_MAX)) {
			muyu_timer__zero_entry(slot);
			if (reg->count > 0u) {
				__atomic_store_n(&reg->count, reg->count - 1u, __ATOMIC_RELEASE);
			}
			muyu_timer__unlock(reg);
			return MUYU_TIMER_OK;
		}
	}
	muyu_timer__unlock(reg);
	return MUYU_TIMER_ERR_NOT_FOUND;
}

/* Lock-free atomic increment of fire_count (safe in timer / IRQ callbacks). */
static inline int32_t
muyu_timer_record_fire_delta(struct muyu_timer_registry *reg, int32_t handle, uint64_t delta)
{
	if (reg == NULL) {
		return MUYU_TIMER_ERR_NULL;
	}
	if (handle < 0 || (size_t)handle >= MUYU_TIMER_REGISTRY_MAX_ENTRIES) {
		return MUYU_TIMER_ERR_INVALID;
	}
	struct muyu_timer_entry *slot = &reg->slots[handle];
	if (!__atomic_load_n(&slot->occupied, __ATOMIC_ACQUIRE)) {
		return MUYU_TIMER_ERR_NOT_FOUND;
	}
	(void)__atomic_fetch_add(&slot->fire_count, delta, __ATOMIC_RELAXED);
	return MUYU_TIMER_OK;
}

static inline int32_t
muyu_timer_record_fire(struct muyu_timer_registry *reg, int32_t handle)
{
	return muyu_timer_record_fire_delta(reg, handle, 1u);
}

/* Update period/leeway (re-clamping leeway >= ceil(period_us / 10)). */
static inline int32_t
muyu_timer_update_period(struct muyu_timer_registry *reg,
                         int32_t                     handle,
                         uint64_t                    period_us,
                         uint64_t                    requested_leeway_us)
{
	if (reg == NULL) {
		return MUYU_TIMER_ERR_NULL;
	}
	if (handle < 0 || (size_t)handle >= MUYU_TIMER_REGISTRY_MAX_ENTRIES) {
		return MUYU_TIMER_ERR_INVALID;
	}
	const uint64_t clamped = muyu_timer_clamp_leeway_us(period_us, requested_leeway_us);
	muyu_timer__lock(reg);
	struct muyu_timer_entry *slot = &reg->slots[handle];
	if (!__atomic_load_n(&slot->occupied, __ATOMIC_RELAXED)) {
		muyu_timer__unlock(reg);
		return MUYU_TIMER_ERR_NOT_FOUND;
	}
	__atomic_store_n(&slot->period_us, period_us, __ATOMIC_RELAXED);
	__atomic_store_n(&slot->leeway_us, clamped, __ATOMIC_RELEASE);
	muyu_timer__unlock(reg);
	return MUYU_TIMER_OK;
}

static inline int32_t
muyu_timer_set_active(struct muyu_timer_registry *reg, int32_t handle, bool active)
{
	if (reg == NULL) {
		return MUYU_TIMER_ERR_NULL;
	}
	if (handle < 0 || (size_t)handle >= MUYU_TIMER_REGISTRY_MAX_ENTRIES) {
		return MUYU_TIMER_ERR_INVALID;
	}
	muyu_timer__lock(reg);
	struct muyu_timer_entry *slot = &reg->slots[handle];
	if (!__atomic_load_n(&slot->occupied, __ATOMIC_RELAXED)) {
		muyu_timer__unlock(reg);
		return MUYU_TIMER_ERR_NOT_FOUND;
	}
	__atomic_store_n(&slot->active, active, __ATOMIC_RELEASE);
	muyu_timer__unlock(reg);
	return MUYU_TIMER_OK;
}

/* Copy a consistent snapshot of a single slot. */
static inline int32_t
muyu_timer_get(struct muyu_timer_registry *reg,
               int32_t                     handle,
               struct muyu_timer_entry    *out)
{
	if (reg == NULL || out == NULL) {
		return MUYU_TIMER_ERR_NULL;
	}
	if (handle < 0 || (size_t)handle >= MUYU_TIMER_REGISTRY_MAX_ENTRIES) {
		return MUYU_TIMER_ERR_INVALID;
	}
	muyu_timer__lock(reg);
	const struct muyu_timer_entry *slot = &reg->slots[handle];
	if (!__atomic_load_n(&slot->occupied, __ATOMIC_RELAXED)) {
		muyu_timer__unlock(reg);
		return MUYU_TIMER_ERR_NOT_FOUND;
	}
	muyu_timer__str_copy(out->name, slot->name, MUYU_TIMER_NAME_MAX);
	muyu_timer__str_copy(out->owner_kext, slot->owner_kext, MUYU_TIMER_OWNER_MAX);
	out->period_us = __atomic_load_n(&slot->period_us, __ATOMIC_RELAXED);
	out->leeway_us = __atomic_load_n(&slot->leeway_us, __ATOMIC_RELAXED);
	out->fire_count = __atomic_load_n(&slot->fire_count, __ATOMIC_RELAXED);
	out->event_driven = __atomic_load_n(&slot->event_driven, __ATOMIC_RELAXED);
	out->active = __atomic_load_n(&slot->active, __ATOMIC_RELAXED);
	out->occupied = true;
	muyu_timer__unlock(reg);
	return MUYU_TIMER_OK;
}

static inline uint32_t
muyu_timer_count(const struct muyu_timer_registry *reg)
{
	if (reg == NULL) {
		return 0u;
	}
	return __atomic_load_n(&reg->count, __ATOMIC_ACQUIRE);
}

static inline uint64_t
muyu_timer_total_fires(const struct muyu_timer_registry *reg)
{
	if (reg == NULL) {
		return 0u;
	}
	uint64_t total = 0u;
	for (size_t i = 0u; i < MUYU_TIMER_REGISTRY_MAX_ENTRIES; ++i) {
		const struct muyu_timer_entry *slot = &reg->slots[i];
		if (__atomic_load_n(&slot->occupied, __ATOMIC_ACQUIRE)) {
			total += __atomic_load_n(&slot->fire_count, __ATOMIC_RELAXED);
		}
	}
	return total;
}

/* Bounded freestanding formatter primitives. */
struct muyu_timer__buf {
	char  *data;
	size_t cap;
	size_t len;
	bool   truncated;
};

static inline void
muyu_timer__buf_init(struct muyu_timer__buf *b, char *data, size_t cap)
{
	b->data = data;
	b->cap = cap;
	b->len = 0u;
	b->truncated = false;
	if (data != NULL && cap > 0u) {
		data[0] = '\0';
	}
}

static inline void
muyu_timer__buf_char(struct muyu_timer__buf *b, char c)
{
	if (b->cap == 0u || b->len + 1u >= b->cap) {
		b->truncated = true;
		return;
	}
	b->data[b->len++] = c;
	b->data[b->len] = '\0';
}

static inline void
muyu_timer__buf_str(struct muyu_timer__buf *b, const char *s)
{
	if (s == NULL) {
		return;
	}
	for (size_t i = 0u; s[i] != '\0'; ++i) {
		muyu_timer__buf_char(b, s[i]);
		if (b->truncated) {
			return;
		}
	}
}

static inline void
muyu_timer__buf_u64(struct muyu_timer__buf *b, uint64_t v)
{
	char tmp[21];
	size_t n = 0u;
	if (v == 0u) {
		tmp[n++] = '0';
	} else {
		while (v > 0u) {
			tmp[n++] = (char)('0' + (v % 10u));
			v /= 10u;
		}
	}
	while (n > 0u) {
		muyu_timer__buf_char(b, tmp[--n]);
		if (b->truncated) {
			return;
		}
	}
}

/*
 * Format one timer entry in compact powertop format:
 *   name=<name>,period_us=<p>,leeway_us=<l>,fires=<f>,pct=<pct>,owner=<o>,ev=<0|1>,act=<0|1>
 *
 * Returns written byte count (excluding NUL) on success.
 * Returns MUYU_TIMER_ERR_TOO_SMALL if buf is too small (always NUL-terminated
 * when buf != NULL && cap > 0).
 */
static inline int32_t
muyu_timer_format_entry(const struct muyu_timer_entry *entry,
                        char                          *buf,
                        size_t                         cap,
                        size_t                        *out_len)
{
	if (entry == NULL || buf == NULL) {
		return MUYU_TIMER_ERR_NULL;
	}
	if (cap == 0u) {
		if (out_len != NULL) {
			*out_len = 0u;
		}
		return MUYU_TIMER_ERR_TOO_SMALL;
	}

	struct muyu_timer__buf b;
	muyu_timer__buf_init(&b, buf, cap);

	const uint64_t pct = muyu_timer_leeway_pct(entry->period_us, entry->leeway_us);
	muyu_timer__buf_str(&b, "name=");
	muyu_timer__buf_str(&b, entry->name);
	muyu_timer__buf_str(&b, ",period_us=");
	muyu_timer__buf_u64(&b, entry->period_us);
	muyu_timer__buf_str(&b, ",leeway_us=");
	muyu_timer__buf_u64(&b, entry->leeway_us);
	muyu_timer__buf_str(&b, ",fires=");
	muyu_timer__buf_u64(&b, entry->fire_count);
	muyu_timer__buf_str(&b, ",pct=");
	muyu_timer__buf_u64(&b, pct);
	muyu_timer__buf_str(&b, ",owner=");
	muyu_timer__buf_str(&b, entry->owner_kext);
	muyu_timer__buf_str(&b, ",ev=");
	muyu_timer__buf_char(&b, entry->event_driven ? '1' : '0');
	muyu_timer__buf_str(&b, ",act=");
	muyu_timer__buf_char(&b, entry->active ? '1' : '0');

	if (out_len != NULL) {
		*out_len = b.len;
	}
	if (b.truncated) {
		return MUYU_TIMER_ERR_TOO_SMALL;
	}
	return (b.len <= (size_t)INT32_MAX) ? (int32_t)b.len : MUYU_TIMER_ERR_TOO_SMALL;
}

/*
 * Format all occupied registry entries as newline-separated records suitable
 * for a read-only sysctl string (e.g. machdep.muyu_timers).
 *
 * Returns MUYU_TIMER_OK (or number of formatted entries >= 0? Returns entry
 * count >= 0) on success, MUYU_TIMER_ERR_TOO_SMALL on truncation, or negative
 * error code. *out_len receives the byte length written (excluding NUL).
 */
static inline int32_t
muyu_timer_format_all(struct muyu_timer_registry *reg,
                      char                       *buf,
                      size_t                      cap,
                      size_t                     *out_len)
{
	if (reg == NULL || buf == NULL) {
		return MUYU_TIMER_ERR_NULL;
	}
	if (cap == 0u) {
		if (out_len != NULL) {
			*out_len = 0u;
		}
		return MUYU_TIMER_ERR_TOO_SMALL;
	}

	struct muyu_timer__buf b;
	muyu_timer__buf_init(&b, buf, cap);

	int32_t emitted = 0;
	muyu_timer__lock(reg);
	for (size_t i = 0u; i < MUYU_TIMER_REGISTRY_MAX_ENTRIES; ++i) {
		const struct muyu_timer_entry *slot = &reg->slots[i];
		if (!__atomic_load_n(&slot->occupied, __ATOMIC_RELAXED)) {
			continue;
		}
		if (emitted > 0) {
			muyu_timer__buf_char(&b, '\n');
			if (b.truncated) {
				break;
			}
		}
		struct muyu_timer_entry snap;
		muyu_timer__str_copy(snap.name, slot->name, MUYU_TIMER_NAME_MAX);
		muyu_timer__str_copy(snap.owner_kext, slot->owner_kext, MUYU_TIMER_OWNER_MAX);
		snap.period_us = __atomic_load_n(&slot->period_us, __ATOMIC_RELAXED);
		snap.leeway_us = __atomic_load_n(&slot->leeway_us, __ATOMIC_RELAXED);
		snap.fire_count = __atomic_load_n(&slot->fire_count, __ATOMIC_RELAXED);
		snap.event_driven = __atomic_load_n(&slot->event_driven, __ATOMIC_RELAXED);
		snap.active = __atomic_load_n(&slot->active, __ATOMIC_RELAXED);
		snap.occupied = true;

		size_t line_len = 0u;
		const size_t avail = b.cap - b.len;
		const int32_t rc = muyu_timer_format_entry(&snap, b.data + b.len, avail, &line_len);
		b.len += line_len;
		if (rc == MUYU_TIMER_ERR_TOO_SMALL) {
			b.truncated = true;
			break;
		}
		++emitted;
	}
	muyu_timer__unlock(reg);

	if (out_len != NULL) {
		*out_len = b.len;
	}
	return b.truncated ? MUYU_TIMER_ERR_TOO_SMALL : emitted;
}

#ifdef __cplusplus
}
#endif

#endif /* MUYU_TIMER_REGISTRY_H */
