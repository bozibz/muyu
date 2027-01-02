/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 xiaomipad7pro-macos contributors. */
/*
 * Pure C11 auto-rotation policy state machine for Xiaomi Pad 7 Pro (muyu) muyu-rotate.
 * Adapted from erhai Sm8750Rotate/AutoRotate.{h,c} (BSD-2-Clause-Patent).
 * Zero Objective-C / AppKit / CoreGraphics dependencies so ASan+UBSan host tests
 * directly verify:
 *   - Keyboard cover & external physical keyboard attach -> snap & hold 0 deg
 *     (landscape) with detach bounce debounce (contacts making/breaking while
 *     attaching/detaching do not spuriously rotate; after detach_hold_ms the
 *     sensor must settle afresh).
 *   - Manual rotation override memory (external rotation e.g. System Settings or
 *     MuyuControl sets manual_edge_deg and pauses auto-rotate until the tablet is
 *     physically turned to a different edge).
 *   - CGDisplayRotation read-back confirmation & exponential retry backoff
 *     (unconfirmed or refused rotations back off 2 s .. 60 s; turning to a new
 *     edge clears backoff immediately).
 *   - Event-driven deadline & adaptive idle poll scheduling (replaces fixed
 *     250 ms polling with immediate wakeup on events and 250 ms -> 2000/5000 ms
 *     exponential idle backoff).
 */
#ifndef MUYU_ROTATE_POLICY_H
#define MUYU_ROTATE_POLICY_H

#include <stdint.h>
#include "MuyuRotateCore.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    MUYU_COVER_UNKNOWN  = -1,
    MUYU_COVER_DETACHED = 0,
    MUYU_COVER_ATTACHED = 1,
};

enum {
    MUYU_COVER_LOCK_IGNORE    = 0, /* cover / external keyboard state is ignored */
    MUYU_COVER_LOCK_AT_ATTACH = 1, /* snap to 0 deg on attach; manual rotation while attached stays */
    MUYU_COVER_LOCK_HOLD      = 2, /* snap and hold 0 deg while attached (default) */
};

#define MUYU_POLICY_DEFAULT_DETACH_HOLD_MS  1500u
#define MUYU_POLICY_DEFAULT_VERIFY_MS       2000u
#define MUYU_POLICY_DEFAULT_VERIFY_POLL_MS  250u
#define MUYU_POLICY_DEFAULT_RETRY_FIRST_MS  2000u
#define MUYU_POLICY_DEFAULT_RETRY_MAX_MS    60000u

typedef struct {
    MuyuRotateConfig core;
    uint32_t detach_hold_ms;        /* 1500: bounce debounce after cover/kbd detach */
    uint32_t verify_ms;             /* 2000: read-back confirmation deadline */
    uint32_t retry_first_ms;        /* 2000: initial retry backoff */
    uint32_t retry_max_ms;          /* 60000: max retry backoff */
    int cover_lock;                 /* MUYU_COVER_LOCK_* for pogo keyboard cover */
    int external_kbd_lock;          /* MUYU_COVER_LOCK_* for external USB/BT keyboard */
    int unknown_cover_attached;     /* 0: absent MuyuKeyboard counts as detached */
} MuyuRotatePolicyConfig;

typedef struct {
    MuyuRotatePolicyConfig cfg;
    MuyuRotateState rot;
    int cover;                      /* MUYU_COVER_* */
    int external_kbd;               /* 0 = none, 1 = external physical keyboard connected */
    uint64_t hold_until_ms;         /* bounce debounce end after detach (0 = none) */
    int force_zero;                 /* attached/connected: wants 0 deg */
    uint32_t orient;                /* last reported raw orientation enum */
    int edge_deg;                   /* mapped deg for orient (0/90/180/270 or -1) */
    int locked;                     /* user rotation lock (lockfile or pref) */
    int shown;                      /* confirmed CGDisplayRotation (-1 before first read) */
    int asked;                      /* requested deg awaiting read-back (-1 = none) */
    uint64_t asked_ms;
    int manual;                     /* 1 = external rotation holds until different edge */
    int manual_edge_deg;            /* mapped edge deg when manual rotation happened (-1 if flat/none) */
    uint32_t idle_ticks;            /* consecutive settled ticks for adaptive idle backoff */
    uint32_t failures;
    uint32_t backoff_ms;
    uint64_t retry_at_ms;
    uint32_t applies;
    uint32_t confirmed;
    uint32_t refused;
    uint32_t unconfirmed;
    uint32_t manual_changes;
} MuyuRotatePolicy;

typedef struct {
    int apply;                      /* -1, or degrees to apply via MonitorPanel now */
    int want;                       /* -1, or degrees policy wants (even if deferred) */
    const char *why;
} MuyuRotateDecision;

static inline void muyu_policy_defaults(MuyuRotatePolicyConfig *c)
{
    if (!c) return;
    muyu_rotate_config_init(&c->core);
    c->detach_hold_ms = MUYU_POLICY_DEFAULT_DETACH_HOLD_MS;
    c->verify_ms = MUYU_POLICY_DEFAULT_VERIFY_MS;
    c->retry_first_ms = MUYU_POLICY_DEFAULT_RETRY_FIRST_MS;
    c->retry_max_ms = MUYU_POLICY_DEFAULT_RETRY_MAX_MS;
    c->cover_lock = MUYU_COVER_LOCK_HOLD;
    c->external_kbd_lock = MUYU_COVER_LOCK_HOLD;
    c->unknown_cover_attached = 0;
}

static inline int muyu_policy_is_cover_attached(const MuyuRotatePolicy *p, int cover)
{
    return (cover == MUYU_COVER_ATTACHED ||
            (cover == MUYU_COVER_UNKNOWN && p->cfg.unknown_cover_attached)) ? 1 : 0;
}

static inline int muyu_policy_effective_lock_mode(const MuyuRotatePolicy *p, int cover, int ext_kbd)
{
    int mode = MUYU_COVER_LOCK_IGNORE;
    if (!p) return mode;
    if (p->cfg.cover_lock != MUYU_COVER_LOCK_IGNORE && muyu_policy_is_cover_attached(p, cover)) {
        if (p->cfg.cover_lock > mode) mode = p->cfg.cover_lock;
    }
    if (p->cfg.external_kbd_lock != MUYU_COVER_LOCK_IGNORE && ext_kbd != 0) {
        if (p->cfg.external_kbd_lock > mode) mode = p->cfg.external_kbd_lock;
    }
    return mode;
}

static inline void muyu_policy_note_activity(MuyuRotatePolicy *p)
{
    if (p) p->idle_ticks = 0u;
}

static inline void muyu_policy_note_idle_tick(MuyuRotatePolicy *p)
{
    if (p && p->idle_ticks < 1000u) ++p->idle_ticks;
}

static inline void muyu_policy_init(MuyuRotatePolicy *p, const MuyuRotatePolicyConfig *c)
{
    MuyuRotatePolicyConfig def;
    if (!p) return;
    if (c) {
        p->cfg = *c;
    } else {
        muyu_policy_defaults(&def);
        p->cfg = def;
    }
    muyu_rotate_state_init(&p->rot);
    p->cover = MUYU_COVER_UNKNOWN;
    p->external_kbd = 0;
    p->hold_until_ms = 0u;
    p->force_zero = (muyu_policy_effective_lock_mode(p, MUYU_COVER_UNKNOWN, 0) != MUYU_COVER_LOCK_IGNORE) ? 1 : 0;
    p->orient = MUYU_ROTATE_ORIENT_NONE;
    p->edge_deg = -1;
    p->locked = 0;
    p->shown = -1;
    p->asked = -1;
    p->asked_ms = 0u;
    p->manual = 0;
    p->manual_edge_deg = -1;
    p->idle_ticks = 0u;
    p->failures = 0u;
    p->backoff_ms = 0u;
    p->retry_at_ms = 0u;
    p->applies = 0u;
    p->confirmed = 0u;
    p->refused = 0u;
    p->unconfirmed = 0u;
    p->manual_changes = 0u;
}

/* 1 = attached/connected (0 deg wanted), 2 = detached bounce hold active, 0 = not in the way. */
static inline int muyu_policy_cover_now(const MuyuRotatePolicy *p, uint64_t now_ms)
{
    if (!p) return 0;
    if (muyu_policy_effective_lock_mode(p, p->cover, p->external_kbd) != MUYU_COVER_LOCK_IGNORE) {
        return 1;
    }
    if (p->hold_until_ms && now_ms < p->hold_until_ms) return 2;
    return 0;
}

static inline void muyu_policy_record_failure(MuyuRotatePolicy *p, uint64_t now_ms)
{
    ++p->failures;
    if (!p->backoff_ms) {
        p->backoff_ms = p->cfg.retry_first_ms;
    } else if (p->backoff_ms > p->cfg.retry_max_ms / 2u) {
        p->backoff_ms = p->cfg.retry_max_ms;
    } else {
        p->backoff_ms *= 2u;
    }
    p->retry_at_ms = now_ms + (uint64_t)p->backoff_ms;
}

static inline void muyu_policy_apply_kbd_transition(MuyuRotatePolicy *p, int was_mode, int is_mode, uint64_t now_ms)
{
    const int was = (was_mode != MUYU_COVER_LOCK_IGNORE) ? 1 : 0;
    const int is = (is_mode != MUYU_COVER_LOCK_IGNORE) ? 1 : 0;
    if (is && !was) {
        p->force_zero = 1;
        p->hold_until_ms = 0u;
        p->failures = 0u;
        p->backoff_ms = 0u;
        p->retry_at_ms = 0u;
    } else if (was && !is) {
        p->force_zero = 0;
        p->hold_until_ms = now_ms + (uint64_t)p->cfg.detach_hold_ms;
    } else if (is && is_mode == MUYU_COVER_LOCK_HOLD) {
        p->force_zero = 1;
    }
    p->rot.pending_deg = -1; /* settle afresh after any cover/kbd transition */
    p->idle_ticks = 0u;
}

static inline void muyu_policy_cover(MuyuRotatePolicy *p, int cover, uint64_t now_ms)
{
    if (!p) return;
    if (cover != MUYU_COVER_ATTACHED && cover != MUYU_COVER_DETACHED) {
        cover = MUYU_COVER_UNKNOWN;
    }
    if (cover == p->cover) return;
    const int was_mode = muyu_policy_effective_lock_mode(p, p->cover, p->external_kbd);
    p->cover = cover;
    const int is_mode = muyu_policy_effective_lock_mode(p, p->cover, p->external_kbd);
    muyu_policy_apply_kbd_transition(p, was_mode, is_mode, now_ms);
}

static inline void muyu_policy_external_keyboard(MuyuRotatePolicy *p, int connected, uint64_t now_ms)
{
    if (!p) return;
    const int norm = connected ? 1 : 0;
    if (norm == p->external_kbd) return;
    const int was_mode = muyu_policy_effective_lock_mode(p, p->cover, p->external_kbd);
    p->external_kbd = norm;
    const int is_mode = muyu_policy_effective_lock_mode(p, p->cover, p->external_kbd);
    muyu_policy_apply_kbd_transition(p, was_mode, is_mode, now_ms);
}

static inline void muyu_policy_orient(MuyuRotatePolicy *p, uint32_t ori, uint64_t now_ms)
{
    (void)now_ms;
    if (!p) return;
    const int deg = muyu_rotate_orient_to_deg(ori, p->cfg.core.orient_map, p->cfg.core.offset_deg);
    if (ori != p->orient) {
        p->idle_ticks = 0u;
    }
    if (deg >= 0 && deg != p->edge_deg) {
        /* Physically turned to a new edge: clear retry backoff immediately. */
        p->failures = 0u;
        p->backoff_ms = 0u;
        p->retry_at_ms = 0u;
    }
    p->orient = ori;
    p->edge_deg = deg;
    if (p->manual && deg >= 0 && deg != p->manual_edge_deg) {
        /* Physically turned to a different edge: resume auto-rotation. */
        p->manual = 0;
    }
}

static inline void muyu_policy_lock(MuyuRotatePolicy *p, int locked)
{
    if (!p) return;
    const int norm = (locked != 0) ? 1 : 0;
    if (norm != p->locked) {
        p->locked = norm;
        p->idle_ticks = 0u;
    }
}

/* Report actual CGDisplayRotation read-back from WindowServer. */
static inline void muyu_policy_observed(MuyuRotatePolicy *p, int degrees, uint64_t now_ms)
{
    if (!p || !muyu_rotate_valid_deg(degrees)) return;
    const int mode = muyu_policy_effective_lock_mode(p, p->cover, p->external_kbd);
    if (p->asked >= 0) {
        if (degrees != p->asked) return; /* still old rotation or mid-transition */
        p->asked = -1;
        p->shown = degrees;
        p->failures = 0u;
        p->backoff_ms = 0u;
        p->retry_at_ms = 0u;
        p->manual = 0;
        p->idle_ticks = 0u;
        ++p->confirmed;
        muyu_rotate_commit(&p->rot, now_ms);
        if (degrees == 0 && mode == MUYU_COVER_LOCK_AT_ATTACH) {
            p->force_zero = 0;
        }
        return;
    }
    if (degrees == p->shown) return;
    if (p->shown >= 0) {
        /* External rotation (System Settings / MuyuControl manual rotate): remember edge. */
        p->manual = 1;
        p->manual_edge_deg = p->edge_deg;
        p->idle_ticks = 0u;
        ++p->manual_changes;
        p->rot.last_change_ms = now_ms;
        p->rot.has_changed = 1u;
        p->rot.pending_deg = -1;
        if (mode == MUYU_COVER_LOCK_AT_ATTACH) {
            p->force_zero = 0;
        }
    }
    p->shown = degrees;
}

/* Report result of MonitorPanel setOrientation: call (confirmation comes later via observed). */
static inline void muyu_policy_applied(MuyuRotatePolicy *p, int degrees, int ok, uint64_t now_ms)
{
    if (!p) return;
    p->idle_ticks = 0u;
    if (ok && muyu_rotate_valid_deg(degrees)) {
        p->asked = degrees;
        p->asked_ms = now_ms;
        ++p->applies;
        p->rot.last_change_ms = now_ms;
        p->rot.has_changed = 1u;
        p->rot.pending_deg = -1;
        return;
    }
    ++p->refused;
    muyu_policy_record_failure(p, now_ms);
}

static inline MuyuRotateDecision muyu_policy_step(MuyuRotatePolicy *p, uint64_t now_ms, int can_apply)
{
    MuyuRotateDecision d = {-1, -1, "nothing to do"};
    if (!p) return d;

    if (p->asked >= 0) {
        if (now_ms >= p->asked_ms && (now_ms - p->asked_ms) >= (uint64_t)p->cfg.verify_ms) {
            p->asked = -1;
            ++p->unconfirmed;
            muyu_policy_record_failure(p, now_ms);
            d.why = "rotation not confirmed by CGDisplayRotation: backing off";
            return d;
        }
        d.why = "waiting for CGDisplayRotation confirmation";
        return d;
    }
    if (p->shown < 0) {
        d.why = "current display rotation unknown";
        return d;
    }

    const int cover = muyu_policy_cover_now(p, now_ms);
    if (cover == 1) {
        const int mode = muyu_policy_effective_lock_mode(p, p->cover, p->external_kbd);
        p->rot.pending_deg = -1;
        d.why = p->external_kbd ? "external keyboard landscape lock" : "keyboard cover attached";
        if (!p->force_zero || p->shown == 0) {
            if (p->shown == 0 && mode == MUYU_COVER_LOCK_AT_ATTACH) {
                p->force_zero = 0;
            }
            return d;
        }
        d.want = 0;
        if (p->rot.has_changed && now_ms >= p->rot.last_change_ms &&
            (now_ms - p->rot.last_change_ms) < (uint64_t)p->cfg.core.cooldown_ms) {
            d.why = p->external_kbd
                ? "external keyboard attached: waiting cooldown for 0 deg"
                : "keyboard cover attached: waiting cooldown for 0 deg";
            return d;
        }
    } else if (cover == 2) {
        p->rot.pending_deg = -1;
        d.why = "keyboard cover detach debounce hold";
        return d;
    } else {
        uint32_t target = 0u;
        if (!muyu_rotate_step(&p->rot, &p->cfg.core, (uint32_t)p->shown,
                              p->orient, (p->locked || p->manual) ? 1 : 0, now_ms, &target)) {
            d.why = p->locked ? "rotation locked"
                  : p->manual ? "manual rotation override active until tablet turns"
                  : (p->edge_deg < 0) ? "flat or no sensor edge"
                  : "nothing to do";
            return d;
        }
        d.want = (int)target;
        d.why = "tablet turned";
    }

    if (!can_apply || now_ms < p->retry_at_ms) {
        d.why = !can_apply ? "wanted, deferred (asleep or dry-run)"
                           : "wanted, backing off after failure";
        return d;
    }
    d.apply = d.want;
    return d;
}

static inline uint64_t muyu_policy_deadline(const MuyuRotatePolicy *p, uint64_t now_ms)
{
    uint64_t best = 0u;
    if (!p) return 0u;

    if (p->asked >= 0) {
        const uint64_t verify = p->asked_ms + (uint64_t)p->cfg.verify_ms;
        const uint64_t poll = now_ms + (uint64_t)MUYU_POLICY_DEFAULT_VERIFY_POLL_MS;
        best = (poll < verify) ? poll : verify;
        return best < now_ms ? now_ms : best;
    }
    if (p->shown < 0) return 0u;

    const int cover = muyu_policy_cover_now(p, now_ms);
    uint64_t at = 0u;
    if (cover == 1) {
        if (p->force_zero && p->shown != 0) {
            at = p->rot.has_changed ? (p->rot.last_change_ms + (uint64_t)p->cfg.core.cooldown_ms) : now_ms;
        }
    } else if (cover == 2) {
        at = p->hold_until_ms;
    } else if (!p->locked && !p->manual && p->edge_deg >= 0 && p->edge_deg != p->shown) {
        const uint64_t dwell = (p->rot.pending_deg == p->edge_deg)
            ? (p->rot.pending_since_ms + (uint64_t)p->cfg.core.dwell_ms)
            : now_ms;
        const uint64_t cool = p->rot.has_changed
            ? (p->rot.last_change_ms + (uint64_t)p->cfg.core.cooldown_ms)
            : 0u;
        at = (dwell > cool) ? dwell : cool;
    }
    if (at) {
        best = (at > p->retry_at_ms) ? at : p->retry_at_ms;
    }
    return (best && best < now_ms) ? now_ms : best;
}

/* Compute next timer delay in ms combining exact policy deadlines with adaptive idle backoff. */
static inline uint32_t muyu_policy_next_poll_ms(const MuyuRotatePolicy *p, uint64_t now_ms,
                                                int display_asleep, int has_sensor_service)
{
    if (!p) return MUYU_ROTATE_SLEEP_POLL_MS;
    if (display_asleep) {
        return muyu_rotate_adaptive_poll_ms(p->cfg.core.poll_ms, p->idle_ticks, 1, has_sensor_service, 1);
    }
    const uint64_t dl = muyu_policy_deadline(p, now_ms);
    if (dl > 0u) {
        const uint64_t wait = (dl > now_ms) ? (dl - now_ms) : MUYU_ROTATE_MIN_POLL_MS;
        if (wait < MUYU_ROTATE_MIN_POLL_MS) return MUYU_ROTATE_MIN_POLL_MS;
        if (wait > MUYU_ROTATE_SLEEP_POLL_MS) return MUYU_ROTATE_SLEEP_POLL_MS;
        return (uint32_t)wait;
    }
    const int cover = muyu_policy_cover_now(p, now_ms);
    const int steady_hold = (p->locked || p->manual || (cover == 1 && (!p->force_zero || p->shown == 0))) ? 1 : 0;
    return muyu_rotate_adaptive_poll_ms(p->cfg.core.poll_ms, p->idle_ticks, 0, has_sensor_service, steady_hold);
}

static inline const char *muyu_cover_name(int cover)
{
    switch (cover) {
    case MUYU_COVER_ATTACHED: return "attached";
    case MUYU_COVER_DETACHED: return "detached";
    default: return "unknown";
    }
}

#ifdef __cplusplus
}
#endif

#endif /* MUYU_ROTATE_POLICY_H */
