// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exact sparse checks for the fixed 120-frame, 8-bit 4:2:0 motion fixtures.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
    MUYU_IVF_W = 3840, MUYU_IVF_H = 2160, MUYU_IVF_FPS = 30, MUYU_IVF_FRAMES = 120,
    MUYU_IVF_COLS = 20, MUYU_IVF_ROWS = 12, MUYU_IVF_SITES = MUYU_IVF_COLS * MUYU_IVF_ROWS,
    MUYU_IVF_BYTES = 6 * MUYU_IVF_SITES, MUYU_IVF_HEADER = 56,
    MUYU_IVF_REFERENCE = MUYU_IVF_HEADER + MUYU_IVF_FRAMES * MUYU_IVF_BYTES
};

typedef struct {
    bool seen, ptsOK, readable, swapped;
    int16_t phase;
    uint16_t badY, badCb, badCr;
} MuyuIVFObservation;

typedef struct {
    bool passed;
    size_t compared, matched, missing, readErrors, ptsErrors;
    size_t lumaMatched, cbMatched, crMatched, wrongPhase, previousPhase, swapped, boundaries;
    size_t badY, badCb, badCr;
    int64_t firstBad;
    int firstActualPhase;
} MuyuIVFStats;

static inline bool muyu_ivf_header(const uint8_t *data, size_t length, const char codec[4],
                                   const uint8_t sourceDigest[32]) {
    const unsigned expected[] = {MUYU_IVF_W, MUYU_IVF_H, MUYU_IVF_FRAMES, MUYU_IVF_FPS, MUYU_IVF_COLS, MUYU_IVF_ROWS};
    if (!data || !codec || !sourceDigest || length != MUYU_IVF_REFERENCE ||
        memcmp(data, "MUYUIVF1", 8) || memcmp(data+8, codec, 4) || memcmp(data+24, sourceDigest, 32)) return false;
    for (size_t i = 0; i < 6; ++i) {
        if ((unsigned)data[12+2*i] + 256u*data[13+2*i] != expected[i]) return false;
    }
    return true;
}

// The plane bounds are the accessible bytes from each base address, not the
// nominal visible width times height. Padding must never become a sample.
static inline bool muyu_ivf_plane(size_t stride, size_t span, size_t rows) {
    return rows >= 2 && span >= MUYU_IVF_W && stride >= MUYU_IVF_W && stride <= (span - MUYU_IVF_W) / (rows-1);
}

static inline MuyuIVFObservation muyu_ivf_compare(const uint8_t *reference, size_t length, size_t index,
        bool ptsOK, const uint8_t *y, size_t ys, size_t yBytes, const uint8_t *uv, size_t uvs, size_t uvBytes) {
    MuyuIVFObservation result = {.seen=true, .ptsOK=ptsOK, .phase=-1};
    if (!reference || length != MUYU_IVF_REFERENCE || !y || !uv ||
        !muyu_ivf_plane(ys, yBytes, MUYU_IVF_H) || !muyu_ivf_plane(uvs, uvBytes, MUYU_IVF_H/2)) return result;
    const uint8_t *all = reference + MUYU_IVF_HEADER;
    const size_t phase = index % MUYU_IVF_FRAMES;
    const uint8_t *wanted = all + phase*MUYU_IVF_BYTES;
    uint8_t values[MUYU_IVF_BYTES];
    bool reversed = true;
    result.readable = true;
    for (size_t row = 0; row < MUYU_IVF_ROWS; ++row) {
        const size_t cy = (2*row+1)*MUYU_IVF_H/(4*MUYU_IVF_ROWS);
        for (size_t col = 0; col < MUYU_IVF_COLS; ++col) {
            const size_t cx = (2*col+1)*MUYU_IVF_W/(4*MUYU_IVF_COLS);
            const size_t site = 6 * (row*MUYU_IVF_COLS + col);
            const uint8_t *l = y + (2*cy)*ys + 2*cx;
            const uint8_t *c = uv + cy*uvs + 2*cx;
            uint8_t *v = values + site;
            v[0] = l[0]; v[1] = l[1]; v[2] = l[ys]; v[3] = l[ys+1]; v[4] = c[0]; v[5] = c[1];
            for (size_t k = 0; k < 4; ++k) result.badY += v[k] != wanted[site+k];
            result.badCb += c[0] != wanted[site+4];
            result.badCr += c[1] != wanted[site+5];
            if (c[0] != wanted[site+5] || c[1] != wanted[site+4]) reversed = false;
        }
    }
    result.swapped = reversed && (result.badCb || result.badCr);
    if (!result.badY && !result.badCb && !result.badCr) result.phase = (int16_t)phase;
    else {
        // Diagnostic only. Matching another phase never rescues this index.
        for (int k = 0; k < MUYU_IVF_FRAMES; ++k) {
            if (!memcmp(values, all + k*MUYU_IVF_BYTES, MUYU_IVF_BYTES)) {
                result.phase = (int16_t)k;
                break;
            }
        }
    }
    return result;
}

static inline MuyuIVFStats muyu_ivf_stats(const MuyuIVFObservation *frames, size_t count) {
    MuyuIVFStats s = {.firstBad=-1, .firstActualPhase=-1};
    if (!frames || !count) return s;
    bool previous = false;
    for (size_t i = 0; i < count; ++i) {
        const MuyuIVFObservation *f = &frames[i];
        const int phase = (int)(i % MUYU_IVF_FRAMES);
        const bool match = f->seen && f->readable && f->ptsOK && f->phase == phase &&
                           !f->badY && !f->badCb && !f->badCr;
        if (match) ++s.matched;
        else if (s.firstBad < 0) {
            s.firstBad = (int64_t)i;
            s.firstActualPhase = f->seen && f->readable ? f->phase : -1;
        }
        if (i && !phase && previous && match) ++s.boundaries;
        previous = match;
        if (!f->seen) { ++s.missing; continue; }
        if (!f->ptsOK) ++s.ptsErrors;
        if (!f->readable) { ++s.readErrors; continue; }
        ++s.compared;
        s.badY += f->badY; s.badCb += f->badCb; s.badCr += f->badCr;
        s.lumaMatched += !f->badY; s.cbMatched += !f->badCb; s.crMatched += !f->badCr;
        s.swapped += f->swapped;
        s.wrongPhase += f->phase >= 0 && f->phase != phase;
        s.previousPhase += f->phase == (phase+MUYU_IVF_FRAMES-1)%MUYU_IVF_FRAMES;
    }
    s.passed = count >= 2*MUYU_IVF_FRAMES && count%MUYU_IVF_FRAMES == 0 &&
               s.matched == count && s.boundaries == count/MUYU_IVF_FRAMES - 1;
    return s;
}
