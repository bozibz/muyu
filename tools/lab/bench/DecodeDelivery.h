// SPDX-License-Identifier: BSD-2-Clause-Patent
// Metadata and timing for one independent VT decode run. No image pointers
// survive a callback. The producer submits each slot once. A synchronous
// return and an asynchronous callback can both retire the same credit.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdlib.h>

enum {
    MUYU_SUBMITTED     = 1u << 0,
    MUYU_CLAIMED       = 1u << 1,
    MUYU_RELEASED      = 1u << 2,
    MUYU_SYNC_ERROR    = 1u << 3,
    MUYU_CB_ERROR      = 1u << 4,
    MUYU_DROPPED       = 1u << 5,
    MUYU_NO_IMAGE      = 1u << 6,
    MUYU_NO_SURFACE    = 1u << 7,
    MUYU_BAD_FORMAT    = 1u << 8,
    MUYU_BAD_SIZE      = 1u << 9,
    MUYU_BAD_PLANES    = 1u << 10,
    MUYU_BAD_TIMESTAMP = 1u << 11
};

typedef struct {
    size_t width, height;
    uint32_t format;
} MuyuOutputSpec;

typedef struct {
    uint64_t submitNs, completeNs;
    _Atomic unsigned flags;
} MuyuOutputSlot;

typedef struct {
    MuyuOutputSpec expected;
    MuyuOutputSlot *slots;
    size_t count;
    _Atomic unsigned duplicates, invalidIndices, notSubmitted;
} MuyuDelivery;

typedef struct {
    size_t submitted, callbacks, uniqueCallbacks, delivered, missing, duplicates, invalidIndices, notSubmitted;
    size_t errors, drops, syncErrors, callbackErrors, nullImages, noSurface, wrongFormat, wrongSize, wrongPlanes;
    size_t badTimestamps, reordered, measured;
    bool complete;
    double seconds, fps, firstMs, lastMs;
    double frameP50, frameP95, frameMax, latencyP50, latencyP95, latencyMax;
} MuyuDeliveryStats;

static inline bool muyu_delivery_init(MuyuDelivery *d, size_t count, MuyuOutputSpec expected) {
    if (!d || !count || !expected.width || !expected.height || !expected.format) return false;
    d->slots = calloc(count, sizeof(*d->slots));
    if (!d->slots) return false;
    d->expected = expected;
    d->count = count;
    atomic_init(&d->duplicates, 0);
    atomic_init(&d->invalidIndices, 0);
    atomic_init(&d->notSubmitted, 0);
    for (size_t i = 0; i < count; ++i) atomic_init(&d->slots[i].flags, 0);
    return true;
}

static inline void muyu_delivery_submit(MuyuDelivery *d, size_t i, uint64_t now) {
    d->slots[i].submitNs = now;
    atomic_store_explicit(&d->slots[i].flags, MUYU_SUBMITTED, memory_order_release);
}

// Never signal a semaphore on an unknown or repeated index. A bad callback
// cannot release a different outstanding frame or overwrite its timestamp.
static inline MuyuOutputSlot *muyu_delivery_claim(MuyuDelivery *d, uintptr_t index) {
    if (index >= d->count) {
        atomic_fetch_add_explicit(&d->invalidIndices, 1, memory_order_relaxed);
        return NULL;
    }
    MuyuOutputSlot *slot = &d->slots[index];
    unsigned prior = atomic_fetch_or_explicit(&slot->flags, MUYU_CLAIMED, memory_order_acq_rel);
    if (!(prior & MUYU_SUBMITTED)) {
        atomic_fetch_add_explicit(&d->notSubmitted, 1, memory_order_relaxed);
        return NULL;
    }
    if (prior & MUYU_CLAIMED) {
        atomic_fetch_add_explicit(&d->duplicates, 1, memory_order_relaxed);
        return NULL;
    }
    return slot;
}

static inline bool muyu_delivery_release(MuyuOutputSlot *slot, unsigned flags) {
    unsigned prior = atomic_fetch_or_explicit(&slot->flags, flags | MUYU_RELEASED, memory_order_acq_rel);
    return !(prior & MUYU_RELEASED);
}

static inline unsigned muyu_delivery_shape(MuyuOutputSpec wanted, MuyuOutputSpec actual) {
    unsigned flags = actual.format == wanted.format ? 0u : MUYU_BAD_FORMAT;
    if (wanted.width != actual.width || wanted.height != actual.height) flags |= MUYU_BAD_SIZE;
    return flags;
}

typedef struct { uint64_t start, end; } MuyuOutputTime;

static inline int muyu_output_order(const void *a, const void *b) {
    uint64_t x = ((const MuyuOutputTime *)a)->end, y = ((const MuyuOutputTime *)b)->end;
    return (x > y) - (x < y);
}

static inline int muyu_output_double_order(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

// Call only after waiting for VT and invalidating the session. The callback
// and the synchronous return can both report a drop/error for one slot.
static inline MuyuDeliveryStats muyu_delivery_stats(const MuyuDelivery *d, size_t warmup) {
    MuyuDeliveryStats s = {0};
    s.duplicates = atomic_load_explicit(&d->duplicates, memory_order_relaxed);
    s.invalidIndices = atomic_load_explicit(&d->invalidIndices, memory_order_relaxed);
    s.notSubmitted = atomic_load_explicit(&d->notSubmitted, memory_order_relaxed);
    s.errors = s.duplicates + s.invalidIndices + s.notSubmitted;
    for (size_t i = 0; i < d->count; ++i) {
        const MuyuOutputSlot *slot = &d->slots[i];
        unsigned f = atomic_load_explicit(&slot->flags, memory_order_acquire);
        bool submitted = (f & MUYU_SUBMITTED) != 0;
        bool callback = submitted && (f & MUYU_CLAIMED);
        bool missing = submitted && !callback && !(f & (MUYU_SYNC_ERROR | MUYU_DROPPED));
        if (callback && !(f & (MUYU_SYNC_ERROR | MUYU_CB_ERROR | MUYU_DROPPED)) &&
            (!slot->submitNs || slot->completeNs <= slot->submitNs)) f |= MUYU_BAD_TIMESTAMP;
        s.submitted += submitted;
        s.uniqueCallbacks += callback;
        s.missing += missing;
        s.drops += !!(f & MUYU_DROPPED);
        s.syncErrors += !!(f & MUYU_SYNC_ERROR);
        s.callbackErrors += !!(f & MUYU_CB_ERROR);
        s.nullImages += !!(f & MUYU_NO_IMAGE);
        s.noSurface += !!(f & MUYU_NO_SURFACE);
        s.wrongFormat += !!(f & MUYU_BAD_FORMAT);
        s.wrongSize += !!(f & MUYU_BAD_SIZE);
        s.wrongPlanes += !!(f & MUYU_BAD_PLANES);
        s.badTimestamps += !!(f & MUYU_BAD_TIMESTAMP);
        if (missing || (f & (MUYU_SYNC_ERROR | MUYU_CB_ERROR | MUYU_NO_IMAGE | MUYU_NO_SURFACE |
                             MUYU_BAD_FORMAT | MUYU_BAD_SIZE | MUYU_BAD_PLANES | MUYU_BAD_TIMESTAMP))) ++s.errors;
        else if (callback && !(f & MUYU_DROPPED)) ++s.delivered;
    }
    s.callbacks = s.uniqueCallbacks + s.duplicates + s.invalidIndices + s.notSubmitted;
    if (s.errors || s.drops || s.delivered != d->count) return s;
    if (warmup >= d->count || d->count - warmup < 2) {
        ++s.errors;
        return s;
    }

    // Use presentation-independent arrival order. Never substitute a frame's
    // submit-to-callback latency for a negative inter-completion interval.
    const size_t n = d->count - warmup;
    MuyuOutputTime *times = calloc(d->count, sizeof(*times));
    double *gaps = calloc(n, sizeof(*gaps)), *lat = calloc(n, sizeof(*lat));
    if (!times || !gaps || !lat) {
        ++s.errors;
        free(times); free(gaps); free(lat);
        return s;
    }
    for (size_t i = 0; i < d->count; ++i) {
        times[i] = (MuyuOutputTime){d->slots[i].submitNs, d->slots[i].completeNs};
        if (i && times[i].end < times[i-1].end) ++s.reordered;
    }
    if (s.reordered) qsort(times, d->count, sizeof(*times), muyu_output_order);
    const uint64_t start = d->slots[0].submitNs;
    const uint64_t begin = warmup ? times[warmup-1].end : start;
    const uint64_t end = times[d->count-1].end;
    if (times[0].end <= start || end <= begin) {
        ++s.badTimestamps;
        ++s.errors;
    } else {
        for (size_t i = warmup; i < d->count; ++i) {
            uint64_t previous = i ? times[i-1].end : start;
            gaps[i-warmup] = (double)(times[i].end - previous) / 1e6;
            lat[i-warmup] = (double)(times[i].end - times[i].start) / 1e6;
        }
        qsort(gaps, n, sizeof(*gaps), muyu_output_double_order);
        qsort(lat, n, sizeof(*lat), muyu_output_double_order);
        size_t p50 = (size_t)((double)(n - 1) * 0.50 + 0.5);
        size_t p95 = (size_t)((double)(n - 1) * 0.95 + 0.5);
        s.measured = n;
        s.seconds = (double)(end - begin) / 1e9;
        s.fps = (double)n / s.seconds;
        s.firstMs = (double)(times[0].end - start) / 1e6;
        s.lastMs = (double)(end - start) / 1e6;
        s.frameP50 = gaps[p50]; s.frameP95 = gaps[p95]; s.frameMax = gaps[n-1];
        s.latencyP50 = lat[p50]; s.latencyP95 = lat[p95]; s.latencyMax = lat[n-1];
        s.complete = true;
    }
    free(times); free(gaps); free(lat);
    return s;
}
