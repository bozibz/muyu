/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C11 4-way auto-rotation logic for Xiaomi Pad 7 Pro (muyu) muyu-rotate.
 * Adapted from TongHuaQWQ/macOS-ForUke tools/rotationsync/uke-rotationsync.m (3cbf985).
 * Zero Objective-C / AppKit / CoreGraphics dependencies so ASan+UBSan host tests
 * directly verify orientation mapping, calibration offsets, dwell debounce,
 * cooldown rate-limiting, lockfile suppression, and CLI option parsing. */
#ifndef MUYU_ROTATE_CORE_H
#define MUYU_ROTATE_CORE_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MUYU_ROTATE_DEFAULT_POLL_MS      250u
#define MUYU_ROTATE_IDLE_MAX_POLL_MS     2000u
#define MUYU_ROTATE_SLEEP_POLL_MS        5000u
#define MUYU_ROTATE_NO_SENSOR_POLL_MS    5000u
#define MUYU_ROTATE_MIN_POLL_MS          50u
#define MUYU_ROTATE_MAX_POLL_MS          5000u

#define MUYU_ROTATE_DEFAULT_DWELL_MS     100u
#define MUYU_ROTATE_MAX_DWELL_MS         5000u

#define MUYU_ROTATE_DEFAULT_COOLDOWN_MS  600u
#define MUYU_ROTATE_MAX_COOLDOWN_MS      10000u

#define MUYU_ROTATE_DEFAULT_LOCK_FILE    "/var/run/muyu-autorotate-lock"
#define MUYU_ROTATE_PREFS_DOMAIN         "org.muyu.rotate"
#define MUYU_ROTATE_PREFS_LOCK_KEY       "Locked"
#define MUYU_ROTATE_PREFS_NOTIFY         "org.muyu.rotate.prefs"

/* Mirrors MuyuOrient from drivers/board/muyu/sensors/SensorsCore.h. */
enum {
    MUYU_ROTATE_ORIENT_NONE   = 0u,
    MUYU_ROTATE_ORIENT_TOP    = 1u, /* 0 deg (normal landscape, camera up) */
    MUYU_ROTATE_ORIENT_RIGHT  = 2u, /* 90 deg */
    MUYU_ROTATE_ORIENT_BOTTOM = 3u, /* 180 deg */
    MUYU_ROTATE_ORIENT_LEFT   = 4u, /* 270 deg */
    MUYU_ROTATE_ORIENT_FLAT   = 5u, /* face up / down -> keep current */
};

typedef enum {
    MUYU_ROTATE_MAP_MUYU = 0, /* MuyuSensors muyu-sensors-orient enum */
    MUYU_ROTATE_MAP_UKE  = 1, /* Legacy UkeOrientState / SNO_* enum */
} MuyuRotateOrientMap;

typedef struct {
    uint32_t poll_ms;
    uint32_t dwell_ms;
    uint32_t cooldown_ms;
    uint32_t offset_deg;
    MuyuRotateOrientMap orient_map;
} MuyuRotateConfig;

typedef struct {
    int      pending_deg;
    uint64_t pending_since_ms;
    uint64_t last_change_ms;
    uint8_t  has_changed;
} MuyuRotateState;

static inline int muyu_rotate_is_locked(int lockfile_present, int pref_locked)
{
    return (lockfile_present || pref_locked) ? 1 : 0;
}

static inline int muyu_rotate_valid_deg(int deg)
{
    return deg == 0 || deg == 90 || deg == 180 || deg == 270;
}

static inline uint32_t muyu_rotate_normalize_deg(double raw_deg)
{
    /* Reject NaN, +/-Inf, and out-of-range values before casting to int. */
    if (!(raw_deg >= -1e6 && raw_deg <= 1e6)) return 0u;
    int rounded = (raw_deg >= 0.0) ? (int)(raw_deg + 0.5) : (int)(raw_deg - 0.5);
    int d = rounded % 360;
    if (d < 0) d += 360;
    if (d == 90 || d == 180 || d == 270) return (uint32_t)d;
    return 0u;
}

static inline uint32_t muyu_rotate_clamp_poll_ms(uint32_t ms)
{
    if (ms < MUYU_ROTATE_MIN_POLL_MS) return MUYU_ROTATE_MIN_POLL_MS;
    if (ms > MUYU_ROTATE_MAX_POLL_MS) return MUYU_ROTATE_MAX_POLL_MS;
    return ms;
}

static inline uint32_t muyu_rotate_effective_poll_ms(uint32_t awake_poll_ms,
                                                     int display_asleep,
                                                     int has_sensor_service)
{
    const uint32_t base = muyu_rotate_clamp_poll_ms(awake_poll_ms);
    if (display_asleep) {
        return base > MUYU_ROTATE_SLEEP_POLL_MS ? base : MUYU_ROTATE_SLEEP_POLL_MS;
    }
    if (!has_sensor_service) {
        return base > MUYU_ROTATE_NO_SENSOR_POLL_MS ? base : MUYU_ROTATE_NO_SENSOR_POLL_MS;
    }
    return base;
}

/* Adaptive idle backoff for event-driven daemon ticks:
 *   - idle_ticks == 0: base active poll interval (e.g. 250 ms)
 *   - idle_ticks >= 1: exponentially backs off (base * 2^step) up to idle cap
 *     (2000 ms while awake & tracking, or 5000 ms when display asleep, sensor
 *     absent, or rotation held steady by lock / keyboard cover / external kbd).
 * IOKit interest/match events and display callbacks reset idle_ticks to 0. */
static inline uint32_t muyu_rotate_adaptive_poll_ms(uint32_t awake_poll_ms,
                                                    uint32_t idle_ticks,
                                                    int display_asleep,
                                                    int has_sensor_service,
                                                    int steady_hold)
{
    const uint32_t base = muyu_rotate_clamp_poll_ms(awake_poll_ms);
    if (display_asleep) {
        return base > MUYU_ROTATE_SLEEP_POLL_MS ? base : MUYU_ROTATE_SLEEP_POLL_MS;
    }
    if (!has_sensor_service) {
        return base > MUYU_ROTATE_NO_SENSOR_POLL_MS ? base : MUYU_ROTATE_NO_SENSOR_POLL_MS;
    }
    const uint32_t cap = steady_hold
        ? (base > MUYU_ROTATE_SLEEP_POLL_MS ? base : MUYU_ROTATE_SLEEP_POLL_MS)
        : (base > MUYU_ROTATE_IDLE_MAX_POLL_MS ? base : MUYU_ROTATE_IDLE_MAX_POLL_MS);
    if (idle_ticks == 0u) {
        return base;
    }
    uint32_t shift = idle_ticks > 5u ? 5u : idle_ticks;
    uint64_t scaled = (uint64_t)base << shift;
    if (scaled > (uint64_t)cap) {
        return cap;
    }
    return (uint32_t)scaled;
}

static inline uint32_t muyu_rotate_clamp_dwell_ms(uint32_t ms)
{
    return ms > MUYU_ROTATE_MAX_DWELL_MS ? MUYU_ROTATE_MAX_DWELL_MS : ms;
}

static inline uint32_t muyu_rotate_clamp_cooldown_ms(uint32_t ms)
{
    return ms > MUYU_ROTATE_MAX_COOLDOWN_MS ? MUYU_ROTATE_MAX_COOLDOWN_MS : ms;
}

static inline void muyu_rotate_config_init(MuyuRotateConfig *cfg)
{
    if (!cfg) return;
    cfg->poll_ms = MUYU_ROTATE_DEFAULT_POLL_MS;
    cfg->dwell_ms = MUYU_ROTATE_DEFAULT_DWELL_MS;
    cfg->cooldown_ms = MUYU_ROTATE_DEFAULT_COOLDOWN_MS;
    cfg->offset_deg = 0u;
    cfg->orient_map = MUYU_ROTATE_MAP_MUYU;
}

static inline void muyu_rotate_state_init(MuyuRotateState *st)
{
    if (!st) return;
    st->pending_deg = -1;
    st->pending_since_ms = 0ull;
    st->last_change_ms = 0ull;
    st->has_changed = 0u;
}

/* Maps a raw sensor orientation enum into {0, 90, 180, 270} degrees (plus board
 * calibration offset mod 360), or -1 when the pose should keep current rotation. */
static inline int muyu_rotate_orient_to_deg(uint32_t ori, MuyuRotateOrientMap map,
                                            uint32_t offset_deg)
{
    int base = -1;
    if (map == MUYU_ROTATE_MAP_UKE) {
        switch (ori) {
            case 3u: base = 0; break;
            case 4u: base = 180; break;
            case 1u: base = 90; break;
            case 2u: base = 270; break;
            default: return -1;
        }
    } else {
        switch (ori) {
            case MUYU_ROTATE_ORIENT_TOP:    base = 0; break;
            case MUYU_ROTATE_ORIENT_RIGHT:  base = 90; break;
            case MUYU_ROTATE_ORIENT_BOTTOM: base = 180; break;
            case MUYU_ROTATE_ORIENT_LEFT:   base = 270; break;
            default: return -1;
        }
    }
    const uint32_t norm_off = muyu_rotate_valid_deg((int)offset_deg) ? offset_deg : 0u;
    return (int)(((uint32_t)base + norm_off) % 360u);
}

/* Evaluates one poll tick. Returns 1 and writes *target_deg_out when display rotation
 * should be applied; caller invokes muyu_rotate_commit() once rotation succeeds. */
static inline int muyu_rotate_step(MuyuRotateState *st, const MuyuRotateConfig *cfg,
                                   uint32_t current_deg, uint32_t ori, int locked,
                                   uint64_t now_ms, uint32_t *target_deg_out)
{
    if (!st || !cfg || !target_deg_out) return 0;
    if (locked) {
        st->pending_deg = -1;
        return 0;
    }
    const int want = muyu_rotate_orient_to_deg(ori, cfg->orient_map, cfg->offset_deg);
    if (want < 0 || (uint32_t)want == current_deg) {
        st->pending_deg = -1;
        return 0;
    }
    if (want != st->pending_deg) {
        st->pending_deg = want;
        st->pending_since_ms = now_ms;
        if (cfg->dwell_ms > 0u) return 0;
    }
    if (now_ms < st->pending_since_ms) {
        st->pending_since_ms = now_ms;
        return 0;
    }
    if ((now_ms - st->pending_since_ms) < (uint64_t)cfg->dwell_ms) {
        return 0;
    }
    if (st->has_changed) {
        if (now_ms < st->last_change_ms) {
            st->last_change_ms = now_ms;
            return 0;
        }
        if ((now_ms - st->last_change_ms) < (uint64_t)cfg->cooldown_ms) {
            return 0;
        }
    }
    *target_deg_out = (uint32_t)want;
    return 1;
}

static inline void muyu_rotate_commit(MuyuRotateState *st, uint64_t now_ms)
{
    if (!st) return;
    st->last_change_ms = now_ms;
    st->has_changed = 1u;
    st->pending_deg = -1;
}

static inline int muyu_rotate_parse_u32(const char *s, uint32_t *out)
{
    if (!s || !*s || !out || s[0] == '-') return 0;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (!end || *end != '\0' || v > 0xfffffffful) return 0;
    *out = (uint32_t)v;
    return 1;
}

static inline int muyu_rotate_parse_deg(const char *s, uint32_t *out)
{
    uint32_t v = 0u;
    if (!muyu_rotate_parse_u32(s, &v) || !muyu_rotate_valid_deg((int)v)) return 0;
    *out = v;
    return 1;
}

static inline int muyu_rotate_parse_map(const char *s, MuyuRotateOrientMap *out)
{
    if (!s || !out) return 0;
    if (strcmp(s, "muyu") == 0) {
        *out = MUYU_ROTATE_MAP_MUYU;
        return 1;
    }
    if (strcmp(s, "uke") == 0) {
        *out = MUYU_ROTATE_MAP_UKE;
        return 1;
    }
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* MUYU_ROTATE_CORE_H */
