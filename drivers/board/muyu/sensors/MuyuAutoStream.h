/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 xiaomipad7pro-macos contributors. */
/*
 * Pure C11, zero-allocation, integer-only (-mgeneral-regs-only safe) per-sensor
 * QMI stream lifecycle state machine for MuyuSensors (SM8635 ADSP QSH service 400).
 * Adapted from erhai Sm8750Rotate/AutoStream.{h,c} (BSD-2-Clause-Patent):
 *   - Single outstanding QMI request per sensor stream ("latest wish wins":
 *     nested off/on while an enable is in flight sends nothing extra; enable is
 *     never followed by disable before its answer/timeout, and vice versa).
 *   - MUYU_STREAM_EV_FIRST marks the first sample of every new session (including
 *     wake replay or an indication arriving before the enable QMI response);
 *     events while off, disabling, unwanted, or dirty are dropped.
 *   - 3 s first-event watchdog with bounded disable->enable re-arms per wanted
 *     period (default 2 re-arms, then stays quietly on).
 *   - 2 s QMI request response timeout and QSH Error 130 dirty-state handling:
 *     exponential backoff (1 s .. 32 s) and a mandatory DISABLE before the next
 *     fresh ENABLE; late responses after timeout are ignored.
 *   - Synchronous sleep drain helper (muyu_stream_is_idle / muyu_stream_force_off)
 *     so setPowerState(kOff) waits cleanly for QMI DISABLE before pausing ADSP.
 */
#ifndef MUYU_AUTO_STREAM_H
#define MUYU_AUTO_STREAM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    MUYU_STREAM_OFF       = 0,
    MUYU_STREAM_ENABLING  = 1,
    MUYU_STREAM_ON        = 2,
    MUYU_STREAM_DISABLING = 3,
};

enum {
    MUYU_STREAM_ACT_NONE    = 0,
    MUYU_STREAM_ACT_ENABLE  = 1,
    MUYU_STREAM_ACT_DISABLE = 2,
};

enum {
    MUYU_STREAM_EV_DROP  = 0,
    MUYU_STREAM_EV_USE   = 1,
    MUYU_STREAM_EV_FIRST = 2,
};

#define MUYU_STREAM_DEFAULT_RESPONSE_MS     2000u
#define MUYU_STREAM_DEFAULT_FIRST_EVENT_MS  3000u
#define MUYU_STREAM_DEFAULT_REARMS          2u
#define MUYU_STREAM_DEFAULT_RETRY_FIRST_MS  1000u
#define MUYU_STREAM_DEFAULT_RETRY_MAX_MS    32000u
#define MUYU_STREAM_SLEEP_WAIT_MS           800u

typedef struct {
    uint32_t response_ms;     /* 2000 */
    uint32_t first_event_ms;  /* 3000 */
    uint32_t rearms;          /* 2 */
    uint32_t retry_first_ms;  /* 1000 */
    uint32_t retry_max_ms;    /* 32000 */
} MuyuStreamConfig;

typedef struct {
    MuyuStreamConfig cfg;
    int state;                /* MUYU_STREAM_* */
    int want;                 /* 0 or 1 */
    int outstanding;          /* MUYU_STREAM_ACT_* currently in flight */
    uint16_t outstanding_txn; /* QMI transaction ID of outstanding request */
    int rearm;                /* watchdog requested disable->enable re-arm */
    int dirty;                /* timeout or QSH Error 130: hub state unknown */
    int got_event;            /* current session has received its first sample */
    int waiting;              /* first-event watchdog armed (ON, no sample yet) */
    uint32_t rearms_left;
    uint32_t fails;
    uint32_t backoff_ms;
    uint64_t sent_ms;
    uint64_t on_ms;
    uint64_t retry_at;
    uint32_t sessions;
    uint32_t events;
    uint32_t dropped;
    uint32_t rearmed;
    uint32_t timeouts;
    uint32_t errors;
    uint32_t silent;
    uint32_t forced_off;
    uint32_t disable_acks;    /* only a matched, successful DISABLE response */
} MuyuAutoStream;

static inline void muyu_stream_defaults(MuyuStreamConfig *c)
{
    if (!c) return;
    c->response_ms = MUYU_STREAM_DEFAULT_RESPONSE_MS;
    c->first_event_ms = MUYU_STREAM_DEFAULT_FIRST_EVENT_MS;
    c->rearms = MUYU_STREAM_DEFAULT_REARMS;
    c->retry_first_ms = MUYU_STREAM_DEFAULT_RETRY_FIRST_MS;
    c->retry_max_ms = MUYU_STREAM_DEFAULT_RETRY_MAX_MS;
}

static inline void muyu_stream_init(MuyuAutoStream *s, const MuyuStreamConfig *c)
{
    MuyuStreamConfig def;
    if (!s) return;
    if (c) {
        s->cfg = *c;
    } else {
        muyu_stream_defaults(&def);
        s->cfg = def;
    }
    s->state = MUYU_STREAM_OFF;
    s->want = 0;
    s->outstanding = MUYU_STREAM_ACT_NONE;
    s->outstanding_txn = 0u;
    s->rearm = 0;
    s->dirty = 0;
    s->got_event = 0;
    s->waiting = 0;
    s->rearms_left = s->cfg.rearms;
    s->fails = 0u;
    s->backoff_ms = 0u;
    s->sent_ms = 0u;
    s->on_ms = 0u;
    s->retry_at = 0u;
    s->sessions = 0u;
    s->events = 0u;
    s->dropped = 0u;
    s->rearmed = 0u;
    s->timeouts = 0u;
    s->errors = 0u;
    s->silent = 0u;
    s->forced_off = 0u;
    s->disable_acks = 0u;
}

static inline void muyu_stream_record_failure(MuyuAutoStream *s, uint64_t now_ms)
{
    ++s->errors;
    ++s->fails;
    if (!s->backoff_ms) {
        s->backoff_ms = s->cfg.retry_first_ms;
    } else if (s->backoff_ms > s->cfg.retry_max_ms / 2u) {
        s->backoff_ms = s->cfg.retry_max_ms;
    } else {
        s->backoff_ms *= 2u;
    }
    s->retry_at = now_ms + (uint64_t)s->backoff_ms;
}

static inline void muyu_stream_record_success(MuyuAutoStream *s)
{
    s->fails = 0u;
    s->backoff_ms = 0u;
    s->retry_at = 0u;
}

/* Update desired stream state ("latest wish wins"). Repeating a value is harmless. */
static inline void muyu_stream_want(MuyuAutoStream *s, int want, uint64_t now_ms)
{
    (void)now_ms;
    if (!s) return;
    want = (want != 0) ? 1 : 0;
    if (want && !s->want) {
        /* Fresh open clears earlier backoff and restores watchdog re-arm budget. */
        s->rearms_left = s->cfg.rearms;
        s->fails = 0u;
        s->backoff_ms = 0u;
        s->retry_at = 0u;
    }
    s->want = want;
    if (!want && s->outstanding != MUYU_STREAM_ACT_DISABLE) {
        s->rearm = 0;
    }
}

static inline int muyu_stream_wanted_action(const MuyuAutoStream *s)
{
    if (!s) return MUYU_STREAM_ACT_NONE;
    if (s->outstanding != MUYU_STREAM_ACT_NONE) return MUYU_STREAM_ACT_NONE;
    if (s->dirty) return MUYU_STREAM_ACT_DISABLE;
    if (s->state == MUYU_STREAM_OFF) return s->want ? MUYU_STREAM_ACT_ENABLE : MUYU_STREAM_ACT_NONE;
    if (s->state == MUYU_STREAM_ON) return (!s->want || s->rearm) ? MUYU_STREAM_ACT_DISABLE : MUYU_STREAM_ACT_NONE;
    return MUYU_STREAM_ACT_NONE;
}

static inline int muyu_stream_action(const MuyuAutoStream *s, uint64_t now_ms)
{
    if (!s) return MUYU_STREAM_ACT_NONE;
    if (now_ms < s->retry_at) return MUYU_STREAM_ACT_NONE;
    return muyu_stream_wanted_action(s);
}

static inline void muyu_stream_sent(MuyuAutoStream *s, int action, uint16_t txn, uint64_t now_ms)
{
    if (!s) return;
    if (action == MUYU_STREAM_ACT_ENABLE) {
        s->state = MUYU_STREAM_ENABLING;
        s->got_event = 0;
        s->waiting = 0;
        ++s->sessions;
    } else if (action == MUYU_STREAM_ACT_DISABLE) {
        s->state = MUYU_STREAM_DISABLING;
        s->waiting = 0;
    } else {
        return;
    }
    s->outstanding = action;
    s->outstanding_txn = txn;
    s->sent_ms = now_ms;
}

static inline void muyu_stream_response(MuyuAutoStream *s, int ok, uint64_t now_ms)
{
    if (!s) return;
    const int was = s->outstanding;
    if (was == MUYU_STREAM_ACT_NONE) return; /* Late response after timeout: ignored. */
    s->outstanding = MUYU_STREAM_ACT_NONE;
    s->outstanding_txn = 0u;
    if (was == MUYU_STREAM_ACT_ENABLE) {
        if (ok) {
            s->state = MUYU_STREAM_ON;
            s->on_ms = now_ms;
            s->waiting = (!s->got_event && !s->dirty) ? 1 : 0;
            if (!s->dirty) muyu_stream_record_success(s);
        } else {
            s->state = MUYU_STREAM_OFF;
            muyu_stream_record_failure(s, now_ms);
        }
        return;
    }
    /* Local OFF also covers refusal. Only a successful response confirms
     * the hub accepted this DISABLE, so keep a separate receipt count. */
    s->state = MUYU_STREAM_OFF;
    s->dirty = 0;
    s->rearm = 0;
    if (ok) {
        ++s->disable_acks;
        muyu_stream_record_success(s);
    } else {
        muyu_stream_record_failure(s, now_ms);
    }
}

/* Match response by QMI transaction ID. Returns 1 if matched, 0 if late/foreign. */
static inline int muyu_stream_response_txn(MuyuAutoStream *s, uint16_t txn, int ok, uint64_t now_ms)
{
    if (!s || s->outstanding == MUYU_STREAM_ACT_NONE || s->outstanding_txn != txn) {
        return 0;
    }
    muyu_stream_response(s, ok, now_ms);
    return 1;
}

static inline int muyu_stream_event(MuyuAutoStream *s, uint64_t now_ms)
{
    (void)now_ms;
    if (!s) return MUYU_STREAM_EV_DROP;
    ++s->events;
    if (!s->want || s->dirty ||
        (s->state != MUYU_STREAM_ENABLING && s->state != MUYU_STREAM_ON)) {
        ++s->dropped;
        return MUYU_STREAM_EV_DROP;
    }
    s->waiting = 0;
    if (s->state == MUYU_STREAM_ON) s->rearm = 0;
    if (!s->got_event) {
        s->got_event = 1;
        return MUYU_STREAM_EV_FIRST;
    }
    return MUYU_STREAM_EV_USE;
}

/* QSH Error 130 event from hub: marks state dirty, drops events, starts backoff.
 * An in-flight ENABLE remains outstanding until its answer arrives (and a success
 * answer then will not clear the backoff started here); afterwards DISABLE runs first. */
static inline void muyu_stream_error(MuyuAutoStream *s, uint64_t now_ms)
{
    if (!s) return;
    s->dirty = 1;
    s->rearm = 0;
    s->waiting = 0;
    if (s->outstanding == MUYU_STREAM_ACT_NONE) {
        s->state = MUYU_STREAM_OFF;
    }
    muyu_stream_record_failure(s, now_ms);
}

static inline void muyu_stream_tick(MuyuAutoStream *s, uint64_t now_ms)
{
    if (!s) return;
    if (s->outstanding != MUYU_STREAM_ACT_NONE) {
        if (now_ms >= s->sent_ms && (now_ms - s->sent_ms) >= (uint64_t)s->cfg.response_ms) {
            ++s->timeouts;
            s->outstanding = MUYU_STREAM_ACT_NONE;
            s->outstanding_txn = 0u;
            s->state = MUYU_STREAM_OFF;
            s->dirty = 1;
            s->rearm = 0;
            s->waiting = 0;
            muyu_stream_record_failure(s, now_ms);
        }
        return;
    }
    if (s->state == MUYU_STREAM_ON && s->waiting &&
        now_ms >= s->on_ms && (now_ms - s->on_ms) >= (uint64_t)s->cfg.first_event_ms) {
        s->waiting = 0;
        if (s->want && s->rearms_left) {
            --s->rearms_left;
            s->rearm = 1;
            ++s->rearmed;
        } else {
            ++s->silent;
        }
    }
}

/* Absolute ms when tick/action next has work, or 0 when settled (zero idle wakeups). */
static inline uint64_t muyu_stream_deadline(const MuyuAutoStream *s, uint64_t now_ms)
{
    uint64_t best = 0u;
    if (!s) return 0u;
    if (s->outstanding != MUYU_STREAM_ACT_NONE) {
        const uint64_t t = s->sent_ms + (uint64_t)s->cfg.response_ms;
        return t < now_ms ? now_ms : t;
    }
    if (s->state == MUYU_STREAM_ON && s->waiting) {
        best = s->on_ms + (uint64_t)s->cfg.first_event_ms;
    }
    if (muyu_stream_wanted_action(s) != MUYU_STREAM_ACT_NONE) {
        const uint64_t at = (s->retry_at > now_ms) ? s->retry_at : now_ms;
        if (!best || at < best) best = at;
    }
    return (best && best < now_ms) ? now_ms : best;
}

/* Local quiescence only. A refusal or force-off can also reach this state. */
static inline int muyu_stream_is_idle(const MuyuAutoStream *s)
{
    if (!s) return 1;
    return (s->outstanding == MUYU_STREAM_ACT_NONE && !s->dirty && s->state == MUYU_STREAM_OFF) ? 1 : 0;
}

/* Force stream state OFF when synchronous sleep drain reaches kSleepWaitMs without QMI reply. */
static inline void muyu_stream_force_off(MuyuAutoStream *s)
{
    if (!s) return;
    if (!muyu_stream_is_idle(s)) {
        ++s->forced_off;
    }
    s->outstanding = MUYU_STREAM_ACT_NONE;
    s->outstanding_txn = 0u;
    s->dirty = 0;
    s->rearm = 0;
    s->waiting = 0;
    s->state = MUYU_STREAM_OFF;
}

static inline const char *muyu_stream_state_name(int state)
{
    switch (state) {
    case MUYU_STREAM_OFF: return "off";
    case MUYU_STREAM_ENABLING: return "enabling";
    case MUYU_STREAM_ON: return "on";
    case MUYU_STREAM_DISABLING: return "disabling";
    default: return "?";
    }
}

static inline const char *muyu_stream_action_name(int action)
{
    switch (action) {
    case MUYU_STREAM_ACT_ENABLE: return "enable";
    case MUYU_STREAM_ACT_DISABLE: return "disable";
    default: return "none";
    }
}

#ifdef __cplusplus
}
#endif

#endif /* MUYU_AUTO_STREAM_H */
