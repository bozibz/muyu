// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// MuyuCameraFocus.h - Clean-room contrast autofocus sharpness metric and
// neighbor-only peak step controller (with zero/NaN/Inf/bounds guards) for
// MuyuCameraExtension (SM8635, muyu).
#pragma once

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __APPLE__
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#endif

#include "MuyuCameraABI.h"
#include "MuyuCameraIsp.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    kMuyuFocusOff    = 0,
    kMuyuFocusWait   = 1,
    kMuyuFocusCoarse = 2,
    kMuyuFocusCheck  = 3,
    kMuyuFocusFine   = 4,
    kMuyuFocusHeld   = 5,
};

enum { kMuyuFocusCoarseSteps = 9 };

// Provisional timing defaults (active only when rear actuator reports kMuyuCameraLensOn).
#define MUYU_FOCUS_LINE_NS    10417.0
#define MUYU_FOCUS_SETTLE_NS  14.3e6
#define MUYU_FOCUS_PEAK       1.15f
#define MUYU_FOCUS_ENOUGH     0.95f
#define MUYU_FOCUS_CHANGE     1.35f

typedef struct {
    float sharpness;
    float light;
    float mean;
    float clipped;
} MuyuFocusSample;

typedef struct {
    uint32_t state;
    uint32_t want;
    uint32_t infinity;
    uint32_t coarse;
    uint32_t first;
    uint32_t step;
    uint32_t count;
    uint32_t n;
    float    s[kMuyuFocusCoarseSteps];
    float    ref;
    float    light;
    float    last;
    uint32_t waited;
    uint32_t odd;
    uint32_t calm;
    uint32_t again;
    uint32_t scans;
    float    sharpness;
} MuyuFocus;

static inline uint32_t muyuFocusClampPos(int64_t pos)
{
    if (pos < 0) return 0u;
    if (pos > (int64_t)kMuyuCameraLensMax) return kMuyuCameraLensMax;
    return (uint32_t)pos;
}

static inline int muyuFocusPositiveFinite(float v)
{
    return isfinite(v) && v > 0.0f;
}

static inline int muyuFocusDiffers(float a, float b, float by)
{
    if (!muyuFocusPositiveFinite(a) || !muyuFocusPositiveFinite(b) || !muyuFocusPositiveFinite(by)) {
        return 0;
    }
    return a > b * by || b > a * by;
}

// Measure contrast-AF sharpness on the center half of a MIPI RAW10 frame using the
// noise-subtracted second difference of green over 8-pixel spans, skipping clipped stretches.
// Returns a zeroed MuyuFocusSample on invalid geometry, all-clipped, dark, or non-finite input.
static inline MuyuFocusSample muyuFocusMeasure(const uint8_t *raw, size_t rawBytes,
                                               const MuyuCameraLiveFrame *f)
{
    MuyuFocusSample zero = {0.0f, 0.0f, 0.0f, 0.0f};
    if (!raw || !f) return zero;
    if (f->width < 32u || f->height < 32u || (f->width & 3u) != 0u || (f->height & 1u) != 0u) {
        return zero;
    }
    if (f->bayer > kMuyuCameraGbrg || f->black >= 1023u) return zero;
    const uint64_t minStride = (uint64_t)(f->width / 4u) * 5u;
    if ((uint64_t)f->stride < minStride) return zero;
    if ((uint64_t)f->stride * (uint64_t)f->height > (uint64_t)rawBytes) return zero;

    enum { kMax = 1024, kSpan = 4, kRows = 5, kStretch = 32 };
    const uint32_t groups = (f->width / 8u < kMax / 2u) ? (f->width / 8u) : (kMax / 2u);
    const uint32_t cols = groups * 2u;
    if (cols < kStretch + 2u * kSpan) return zero;

    const uint32_t x0 = ((f->width / 4u - groups) / 2u) * 5u;
    const uint32_t y0 = (f->height / 4u) & ~1u;
    const uint32_t rows = f->height / 8u;
    if (rows < kRows) return zero;

    // Locate green column (0 or 1) in even rows for MuyuCameraABI.h Bayer enum:
    // phase 1 (Gr) and phase 2 (Gb) are green.
    const uint32_t ph00 = muyuIspBayerPhase(f->bayer, 0u, 0u);
    const uint32_t p = (ph00 == 1u || ph00 == 2u) ? 0u : 1u;
    const uint32_t q = 1u - p;

    const int32_t black = 2 * (int32_t)f->black;
    const int32_t clip = 2 * 1000 - black;
    int32_t ring[kRows][kMax];
    int64_t energy = 0, noise = 0, sum = 0;
    uint32_t used = 0, all = 0;

    for (uint32_t y = 0; y < rows; ++y) {
        const uint32_t ry = y0 + 4u * y;
        if (ry + 1u >= f->height) break;
        const uint8_t *a = raw + (size_t)ry * f->stride + x0;
        const uint8_t *b = a + f->stride;
        int32_t *g = ring[y % kRows];
        for (uint32_t i = 0; i < groups; ++i, a += 5, b += 5) {
            const int32_t g00 = (int32_t)(((uint32_t)a[p] << 2) | ((a[4] >> (2u * p)) & 3u));
            const int32_t g10 = (int32_t)(((uint32_t)b[q] << 2) | ((b[4] >> (2u * q)) & 3u));
            const int32_t g01 = (int32_t)(((uint32_t)a[p + 2u] << 2) | ((a[4] >> (2u * p + 4u)) & 3u));
            const int32_t g11 = (int32_t)(((uint32_t)b[q + 2u] << 2) | ((b[4] >> (2u * q + 4u)) & 3u));
            g[2u * i] = (g00 + g10) - black;
            g[2u * i + 1u] = (g01 + g11) - black;
        }
        if (y < kRows - 1u) continue;
        const int32_t *up = ring[(y + 1u) % kRows];
        const int32_t *mid = ring[(y + 3u) % kRows];
        for (uint32_t x = kSpan; x + kStretch + kSpan <= cols; x += kStretch, ++all) {
            int64_t e = 0, n = 0, s = 0;
            int32_t top = 0;
            for (uint32_t i = x; i < x + kStretch; ++i) {
                const int32_t c = mid[i];
                const int32_t l = mid[i - kSpan], r = mid[i + kSpan];
                const int32_t u = up[i], d = g[i];
                const int32_t across = l > r ? l : r;
                const int32_t along = u > d ? u : d;
                const int32_t most = across > along ? across : along;
                const int64_t h = (int64_t)(2 * c - l - r);
                const int64_t v = (int64_t)(2 * c - u - d);
                const int64_t k = (int64_t)(2 * c - mid[i - 1u] - mid[i + 1u]);
                e += h * h + v * v;
                n += k * k;
                s += c;
                if (most > top) top = most;
            }
            if (top >= clip) continue;
            energy += e;
            noise += n;
            sum += s;
            ++used;
        }
    }

    if (used == 0u || all == 0u) return zero;
    const double gain = (double)(f->gain ? f->gain : (f->gainUnit ? f->gainUnit : 1024u)) /
                        (double)(f->gainUnit ? f->gainUnit : 1024u);
    const double pixels = (double)used * (double)kStretch;
    const double mean = (double)sum / pixels;
    const double grain = (double)noise / pixels;
    double e = (double)energy / (2.0 * pixels) - grain;
    if (e < grain / 32.0) e = grain / 32.0;
    if (e < 0.0) e = 0.0;
    const double m = mean > 1.0 ? mean : 1.0;
    const double denom = gain * (double)(f->exposure ? f->exposure : 1u);

    MuyuFocusSample out;
    out.sharpness = (float)(e / (m * m));
    out.light = (denom > 0.0) ? (float)(m / denom) : 0.0f;
    out.mean = (float)(mean * 0.5);
    out.clipped = 1.0f - (float)used / (float)all;
    if (!isfinite(out.sharpness) || out.sharpness < 0.0f) out.sharpness = 0.0f;
    if (!isfinite(out.light) || out.light < 0.0f) out.light = 0.0f;
    if (!isfinite(out.mean)) out.mean = 0.0f;
    if (!isfinite(out.clipped) || out.clipped < 0.0f) out.clipped = 0.0f;
    if (out.clipped > 1.0f) out.clipped = 1.0f;
    return out;
}

static inline void muyuFocusScan(MuyuFocus *f, uint32_t state, uint32_t first, uint32_t step, uint32_t count)
{
    f->state = state;
    f->first = muyuFocusClampPos((int64_t)first);
    f->want = f->first;
    f->step = step ? step : 1u;
    f->count = (count > kMuyuFocusCoarseSteps) ? kMuyuFocusCoarseSteps : count;
    f->n = 0u;
    f->waited = 0u;
}

static inline void muyuFocusRestart(MuyuFocus *f)
{
    const uint32_t startPos = (f->infinity > f->coarse) ? (f->infinity - f->coarse) : 0u;
    muyuFocusScan(f, kMuyuFocusWait, startPos, f->coarse, kMuyuFocusCoarseSteps);
}

static inline void muyuFocusHold(MuyuFocus *f, uint32_t position, float ref)
{
    f->state = kMuyuFocusHeld;
    f->want = muyuFocusClampPos((int64_t)position);
    f->ref = (isfinite(ref) && ref > 0.0f) ? ref : 0.0f;
    f->light = 0.0f;
    f->last = 0.0f;
    f->odd = 0u;
    f->calm = 0u;
    ++f->scans;
}

// Neighbor-only parabolic peak fit in log-sharpness around `best`, strictly clamped to
// [best - 1, best + 1] and [0, kMuyuCameraLensMax]. Safely falls back to `best` on
// boundary points, < 3 samples, zero, negative, or NaN/Inf sharpness values.
static inline uint32_t muyuFocusPeak(const MuyuFocus *f, uint32_t best)
{
    if (!f || f->n == 0u) return f ? muyuFocusClampPos((int64_t)f->want) : 0u;
    if (best >= f->n) best = f->n - 1u;
    const int64_t fallback = (int64_t)f->first + (int64_t)best * (int64_t)f->step;
    if (f->n < 3u || best == 0u || best + 1u >= f->n) {
        return muyuFocusClampPos(fallback);
    }

    const float sL = f->s[best - 1u];
    const float sC = f->s[best];
    const float sR = f->s[best + 1u];
    if (!muyuFocusPositiveFinite(sL) || !muyuFocusPositiveFinite(sC) || !muyuFocusPositiveFinite(sR)) {
        return muyuFocusClampPos(fallback);
    }

    const float a = logf(sL);
    const float b = logf(sC);
    const float c = logf(sR);
    const float bend = a - 2.0f * b + c;
    float at = 0.0f;
    if (isfinite(bend) && bend < -1e-6f) {
        at = 0.5f * (a - c) / bend;
        if (!isfinite(at)) at = 0.0f;
    }
    if (at < -1.0f) at = -1.0f;
    if (at > 1.0f)  at = 1.0f;

    const double pos = (double)f->first + ((double)best + (double)at) * (double)f->step;
    if (!isfinite(pos)) return muyuFocusClampPos(fallback);
    return muyuFocusClampPos((int64_t)llround(pos));
}

// Advance the contrast-AF step controller by one frame exposed with the lens at rest at `f->want`.
// Zero / NaN / Inf / negative sharpness values are safely ignored without corrupting state.
static inline void muyuFocusNext(MuyuFocus *f, const MuyuFocusSample *m)
{
    if (!f || !m) return;
    if (!isfinite(m->sharpness) || m->sharpness < 0.0f ||
        !isfinite(m->mean) || !isfinite(m->light) || !isfinite(m->clipped)) {
        f->sharpness = 0.0f;
        return;
    }
    f->sharpness = m->sharpness;
    if (m->mean < 16.0f) return;

    uint32_t best = 0u, least = 0u;
    switch (f->state) {
    case kMuyuFocusWait:
        if (m->clipped > 0.5f && ++f->waited < 15u) return;
        f->state = kMuyuFocusCoarse;
        /* fall through */
    case kMuyuFocusCoarse:
    case kMuyuFocusFine:
        if (f->n < kMuyuFocusCoarseSteps) {
            f->s[f->n++] = m->sharpness;
        }
        if (f->n == 0u) return;
        for (uint32_t i = 1u; i < f->n; ++i) {
            if (f->s[i] > f->s[best]) best = i;
            if (f->s[i] < f->s[least]) least = i;
        }
        if (f->n < f->count &&
            (f->n < 3u || f->s[f->n - 1u] * MUYU_FOCUS_PEAK >= f->s[best])) {
            f->want = muyuFocusClampPos((int64_t)f->first + (int64_t)f->n * (int64_t)f->step);
        } else if (f->state == kMuyuFocusFine) {
            const uint32_t centerIdx = (f->n > 1u) ? 1u : 0u;
            if (f->s[centerIdx] >= MUYU_FOCUS_ENOUGH * f->s[best] || f->again >= 2u) {
                muyuFocusHold(f, muyuFocusPeak(f, best), f->s[best]);
            } else {
                ++f->again;
                muyuFocusRestart(f);
            }
        } else if (f->s[best] > 0.0f && f->s[least] * MUYU_FOCUS_PEAK < f->s[best]) {
            f->state = kMuyuFocusCheck;
            f->want = muyuFocusPeak(f, best);
            f->ref = f->s[best];
        } else {
            muyuFocusHold(f, f->infinity, 0.0f);
        }
        return;

    case kMuyuFocusCheck: {
        if (muyuFocusPositiveFinite(f->ref) &&
            m->sharpness < MUYU_FOCUS_ENOUGH * f->ref &&
            !muyuFocusDiffers(m->sharpness, f->ref, MUYU_FOCUS_CHANGE)) {
            const uint32_t halfStep = (f->coarse >= 2u) ? (f->coarse / 2u) : 1u;
            const uint32_t fineFirst = (f->want > halfStep) ? (f->want - halfStep) : 0u;
            muyuFocusScan(f, kMuyuFocusFine, fineFirst, halfStep, 3u);
        } else {
            muyuFocusHold(f, f->want, (f->again < 2u) ? f->ref : 0.0f);
        }
        return;
    }

    case kMuyuFocusHeld: {
        if (f->ref <= 0.0f && m->sharpness > 0.0f) f->ref = m->sharpness;
        if (f->light <= 0.0f && m->light > 0.0f) f->light = m->light;
        const int moving = muyuFocusDiffers(m->sharpness, f->last, 1.1f);
        const int other = muyuFocusDiffers(m->sharpness, f->ref, MUYU_FOCUS_CHANGE) ||
                          muyuFocusDiffers(m->light, f->light, MUYU_FOCUS_CHANGE);
        f->last = m->sharpness;
        f->odd = (other && !moving) ? (f->odd + 1u) : 0u;
        if (!other && ++f->calm >= 30u) f->again = 0u;
        if (f->odd < 8u) return;
        ++f->again;
        muyuFocusRestart(f);
        return;
    }

    default:
        return;
    }
}

// Check whether `frame` was exposed with the lens settled at `f->want`.
static inline int muyuFocusDue(MuyuFocus *f, const MuyuCameraLiveFrame *frame,
                               const MuyuCameraLiveLensState *lens, double nsPerTick)
{
    if (!f || !frame || !lens || !isfinite(nsPerTick) || nsPerTick <= 0.0) return 0;
    if (lens->state != kMuyuCameraLensOn) return 0;
    if (f->state == kMuyuFocusOff) {
        const uint32_t nearPos = (uint32_t)lens->stored[0] | ((uint32_t)lens->stored[1] << 8);
        const uint32_t farPos  = (uint32_t)lens->stored[2] | ((uint32_t)lens->stored[3] << 8);
        const uint32_t coarse  = (nearPos > farPos) ? ((nearPos - farPos) / 5u) : 0u;
        if (coarse < 10u || farPos < 2u * coarse || nearPos + 3u * coarse > kMuyuCameraLensMax) {
            return 0;
        }
        f->infinity = farPos;
        f->coarse = coarse;
        muyuFocusRestart(f);
    }
    const double open = (double)frame->sofTicks * nsPerTick +
                        ((double)(frame->height / 4u) - (double)frame->exposure) * MUYU_FOCUS_LINE_NS;
    return lens->position == f->want &&
           open >= (double)lens->movedTicks * nsPerTick + MUYU_FOCUS_SETTLE_NS;
}

#ifdef __APPLE__
static inline void muyuFocusLive(MuyuFocus *f, io_connect_t connection,
                                 const uint8_t *raw, size_t rawBytes,
                                 const MuyuCameraLiveFrame *frame)
{
    if (!f || !raw || !frame || frame->sensor != kMuyuCameraRear) return;
    MuyuCameraLiveLensArgs ask = {kMuyuCameraLiveVersion, kMuyuCameraLensKeep};
    MuyuCameraLiveLensState lens;
    memset(&lens, 0, sizeof(lens));
    size_t size = sizeof(lens);
    mach_timebase_info_data_t base = {0, 0};
    if (mach_timebase_info(&base) != KERN_SUCCESS || base.denom == 0u ||
        IOConnectCallStructMethod(connection, kMuyuCameraLiveLens, &ask, sizeof(ask), &lens, &size) != KERN_SUCCESS ||
        size != sizeof(lens)) {
        return;
    }
    if (muyuFocusDue(f, frame, &lens, (double)base.numer / (double)base.denom)) {
        const MuyuFocusSample m = muyuFocusMeasure(raw, rawBytes, frame);
        muyuFocusNext(f, &m);
    }
    if (lens.state != kMuyuCameraLensOn || f->want == lens.position || f->want > kMuyuCameraLensMax) {
        return;
    }
    ask.position = f->want;
    size = sizeof(lens);
    (void)IOConnectCallStructMethod(connection, kMuyuCameraLiveLens, &ask, sizeof(ask), &lens, &size);
}
#endif

#ifdef __cplusplus
}
#endif
