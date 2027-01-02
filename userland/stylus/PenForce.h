// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pressure-only bridge for already verified O81 HID-over-GATT peripherals.
#ifndef MUYU_STYLUS_PEN_FORCE_H
#define MUYU_STYLUS_PEN_FORCE_H

#include "PenSession.h"

#define MUYU_PEN_GATT_REPORT             "2A4D"
#define MUYU_PEN_GATT_REPORT_REF         "2908"
#define MUYU_PEN_FORCE_ID                5u
#define MUYU_PEN_FORCE_BYTES             14u
#define MUYU_PEN_FORCE_MESSAGE_BYTES     24u
#define MUYU_PEN_FORCE_MAX_REFS          16u

/* The ROM associates the two profiles with VID 0x0022 and distinct PIDs.
 * This filter is additional to UUID, seven-byte PnP and full Report Map
 * equality. Accept only the observed subset of HID short items, not a
 * nominal 14-byte Input of arbitrary shape or multiple report 5 groups. */
static inline bool muyu_pen_force_profile(int type, const uint8_t *pnp, size_t pnplen,
                                          const uint8_t *map, size_t len)
{
    if (!pnp || pnplen != MUYU_PEN_PNP_BYTES || !map ||
        (type != MUYU_PEN_SCAN_M80P && type != MUYU_PEN_SCAN_P81C)) return false;
    const bool pro = type == MUYU_PEN_SCAN_P81C;
    if ((pnp[0] != 1 && pnp[0] != 2) || pnp[1] != 0x22 || pnp[2] ||
        pnp[3] != (pro ? 0x81 : 0x80) || pnp[4] != (pro ? 0x50 : 0x4d) ||
        len != (pro ? 137u : 115u)) return false;

    unsigned depth = 0, collection = 0, report = 0, size = 0, count = 0, inputs = 0;
    unsigned ids = 0, input_ids = 0, force_collection = 0;
    for (size_t pos = 0; pos < len;) {
        const unsigned item = map[pos++];
        const unsigned n = (item & 3u) == 3u ? 4u : item & 3u;
        if (item == 0xfe || n > len - pos) return false;
        uint32_t v = 0;
        for (unsigned i = 0; i < n; ++i) v |= (uint32_t)map[pos++] << (8u * i);
        switch (item & 0xfcu) {
        case 0xa0: // Collection
            if (n != 1 || (!depth && v != 1)) return false;
            if (!depth++) ++collection;
            break;
        case 0xc0:
            if (n || !depth) return false;
            --depth;
            break;
        case 0x84: // Report ID
            if (!depth || n != 1 || v == 0 || v > 6 || (ids & (1u << v))) return false;
            ids |= 1u << v;
            report = v;
            if (v == MUYU_PEN_FORCE_ID) force_collection = collection;
            break;
        case 0x74:
            if (n != 1 || !v) return false;
            size = v;
            break;
        case 0x94:
            if (n != 1 || !v) return false;
            count = v;
            break;
        case 0x80: // Input
            if (!depth || !report || !size || !count || n != 1) return false;
            input_ids |= 1u << report;
            if (report == MUYU_PEN_FORCE_ID) {
                if (collection != force_collection || depth != 1 || inputs >= 2 || v != 6 ||
                    size != (inputs ? 8u : 16u) || count != (inputs ? 6u : 4u)) return false;
                ++inputs;
            }
            break;
        default:
            // Only ordinary local usages and global logical/physical flags.
            // Long items, push/pop, additional main items and reserved types
            // would need a different parser and are absent in both profiles.
            if (!(item & 0x0c) || (item & 0x0c) == 0x0c || !n ||
                ((item & 0x0c) == 4 && item >= 0xa4)) return false;
        }
    }
    const unsigned expected = (1u << 1) | (1u << 2) | (1u << 5) | (pro ? (1u << 6) : 0u);
    return !depth && inputs == 2 && ids == expected && input_ids == ids && collection == (pro ? 4u : 3u);
}

/* Apply before writing MuyuPenInUse. Only an explicit false policy
 * selects the diagnostic-only behavior. Unknown policy or a mismatched
 * wire profile must retire a previous activation and verify readback. */
static inline bool muyu_pen_force_guard(int policy, bool verified, int *type, bool *active,
                                        const uint8_t *pnp, size_t pnplen,
                                        const uint8_t *map, size_t len)
{
    if (!*active || policy == 0) return true;
    if (policy == 1 && verified && muyu_pen_force_profile(*type, pnp, pnplen, map, len)) return true;
    *active = false;
    *type = MUYU_PEN_SCAN_OFF;
    return false;
}

typedef enum {
    MUYU_FORCE_IDLE,
    MUYU_FORCE_RESOLVING,
    MUYU_FORCE_SUBSCRIBING,
    MUYU_FORCE_READY
} MuyuPenForcePhase;

typedef struct {
    uint64_t generation;
    uint64_t session;
    uint64_t last_ns;
    int type;
    MuyuPenForcePhase phase;
    unsigned count, resolved, target;
    uint16_t references[MUYU_PEN_FORCE_MAX_REFS];
} MuyuPenForce;

/* A subscription generation ends before CoreBluetooth finishes its last
 * descriptor operation or unsubscribe. Keep a separate lifetime for that
 * outstanding request. A timeout can only cancel its verified connection.
 * Even a delayed success cannot authorize reuse after cancellation. */
typedef struct {
    uint64_t generation;
    unsigned restarts;
    bool waiting;
    bool cancelling;
    bool exhausted;
} MuyuPenForceDrain;

static inline bool muyu_pen_link_allowed(const MuyuPenForceDrain *d, bool asleep)
{
    return !asleep && !d->cancelling && !d->exhausted;
}

static inline uint64_t muyu_pen_drain_arm(MuyuPenForceDrain *d)
{
    if (d->waiting || d->cancelling || d->exhausted) return 0;
    d->waiting = true;
    return ++d->generation;
}

static inline bool muyu_pen_drain_clear(MuyuPenForceDrain *d, bool disconnected)
{
    if (!disconnected && (!d->waiting || d->cancelling)) return false;
    ++d->generation;
    d->waiting = false;
    d->cancelling = false;
    return true;
}

static inline bool muyu_pen_drain_timeout(MuyuPenForceDrain *d, uint64_t serial, bool same_verified_peer)
{
    if (!same_verified_peer || !d->waiting || d->cancelling || d->generation != serial) return false;
    d->cancelling = true;
    if (d->restarts >= 3u) d->exhausted = true;
    else ++d->restarts;
    return true;
}

/* Invalidate *before* sending an unsubscribe. A pending enable can still
 * complete, so the transport drains its callbacks even after revocation. */
static inline bool muyu_pen_force_clear(MuyuPenForce *s)
{
    const bool cancel = s->phase == MUYU_FORCE_SUBSCRIBING || s->phase == MUYU_FORCE_READY;
    const uint64_t next = s->generation + 1u;
    memset(s, 0, sizeof(*s));
    s->generation = next;
    return cancel;
}

static inline bool muyu_pen_force_begin(MuyuPenForce *s, bool active, bool wire, uint64_t token,
                                        int type, size_t count)
{
    if (s->phase != MUYU_FORCE_IDLE || !active || !wire || !token || token > INT64_MAX ||
        (type != MUYU_PEN_SCAN_M80P && type != MUYU_PEN_SCAN_P81C) ||
        !count || count > MUYU_PEN_FORCE_MAX_REFS) return false;
    ++s->generation;
    s->session = token;
    s->type = type;
    s->count = (unsigned)count;
    s->target = s->count;
    s->phase = MUYU_FORCE_RESOLVING;
    return true;
}

/* Visit all Report characteristics in order. A second [5, Input], even
 * if not notifiable, or an unreadable reference leaves ownership unknown. */
static inline bool muyu_pen_force_reference(MuyuPenForce *s, uint64_t generation, unsigned index,
                                            const uint8_t *ref, size_t len, bool notify)
{
    if (generation != s->generation || s->phase != MUYU_FORCE_RESOLVING ||
        index >= s->count || index != s->resolved || !ref || len != 2 ||
        ref[1] != 1 || (ref[0] != 1 && ref[0] != 2 && ref[0] != MUYU_PEN_FORCE_ID &&
                        !(ref[0] == 6 && s->type == MUYU_PEN_SCAN_P81C))) return false;
    const uint16_t key = (uint16_t)((unsigned)ref[0] | ((unsigned)ref[1] << 8u));
    for (unsigned i = 0; i < index; ++i)
        if (s->references[i] == key) return false;
    if (ref[0] == MUYU_PEN_FORCE_ID) {
        if (!notify) return false;
        s->target = index;
    }
    s->references[index] = key;
    if (++s->resolved == s->count) {
        if (s->target >= s->count) return false;
        s->phase = MUYU_FORCE_SUBSCRIBING;
    }
    return true;
}

static inline bool muyu_pen_force_confirm(MuyuPenForce *s, uint64_t generation,
                                          uint64_t live_session, bool notifying)
{
    if (generation != s->generation || s->phase != MUYU_FORCE_SUBSCRIBING ||
        !notifying || !live_session || s->session != live_session) return false;
    s->phase = MUYU_FORCE_READY;
    return true;
}

static inline uint64_t muyu_pen_force_ns(uint64_t ticks, uint32_t numer, uint32_t denom)
{
    if (!numer || !denom) return 0;
    const __uint128_t ns = (__uint128_t)ticks * numer / denom;
    return ns <= UINT64_MAX ? (uint64_t)ns : 0;
}

static inline unsigned muyu_pen_force_delay_ms(unsigned *attempts)
{
    if (*attempts >= 3) return 0;
    const unsigned delay = 250u << *attempts;
    ++*attempts;
    return delay;
}

typedef bool (*MuyuPenForceWrite)(void *ctx, const uint8_t *bytes, size_t length);

typedef enum {
    MUYU_FORCE_IGNORED, MUYU_FORCE_BAD_INPUT, MUYU_FORCE_STALE, MUYU_FORCE_WRITE_FAILED, MUYU_FORCE_SENT
} MuyuPenForceResult;

/* The 2A4D value excludes the report ID, which is carried by 2908.
 * Android adds the leading ID for its HID transport. Never guess the
 * framing from byte zero: a legitimate pressure can itself start with 5.
 * The only retained sample metadata is the timestamp, never a retry queue. */
static inline MuyuPenForceResult muyu_pen_force_send(MuyuPenForce *s, uint64_t generation,
                                                      int type, uint64_t live_session, uint64_t ns,
                                                      const uint8_t *data, size_t len,
                                                      MuyuPenForceWrite write, void *ctx)
{
    if (generation != s->generation || s->phase != MUYU_FORCE_READY) return MUYU_FORCE_IGNORED;
    if (!live_session || live_session != s->session || type != s->type) return MUYU_FORCE_STALE;
    if (!data || len != MUYU_PEN_FORCE_BYTES || !ns || ns <= s->last_ns) return MUYU_FORCE_BAD_INPUT;
    const unsigned pressure = (unsigned)data[0] | ((unsigned)data[1] << 8u);
    if (pressure > (type == MUYU_PEN_SCAN_M80P ? 8191u : 16383u)) return MUYU_FORCE_BAD_INPUT;
    uint8_t message[MUYU_PEN_FORCE_MESSAGE_BYTES] = {
        'M', 'P', 'F', 1, (uint8_t)type, MUYU_PEN_FORCE_ID, data[0], data[1]
    };
    for (unsigned i = 0; i < 8; ++i) {
        message[8 + i] = (uint8_t)(live_session >> (8u * i));
        message[16 + i] = (uint8_t)(ns >> (8u * i));
    }
    s->last_ns = ns;
    return write && write(ctx, message, sizeof message) ? MUYU_FORCE_SENT : MUYU_FORCE_WRITE_FAILED;
}

#endif /* MUYU_STYLUS_PEN_FORCE_H */
