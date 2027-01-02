// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "../include/muyu_dense3_types.h"
#include "muyu_half_dot.h"
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#if defined(__ARM_FEATURE_DOTPROD) && !defined(MUYU_DENSE3_SCALAR)
#include <arm_neon.h>
#endif

struct MuyuDense3Plan {
    int8_t logical[MuyuDense3Coefficients];
    int8_t packed[MuyuDense3Coefficients];
};

static inline MuyuDense3Plan *dense3_prepare(const MuyuDense3Layer layers[3]) {
    if (!layers) return NULL;
    MuyuDense3Plan *plan = (MuyuDense3Plan *)malloc(sizeof(*plan));
    if (!plan) return NULL;
    size_t off = 0;
    for (unsigned i = 0; i < 3; ++i) {
        unsigned n = i == 2 ? MuyuDense3Last : MuyuDense3Width;
        const MuyuDense3Layer *layer = &layers[i];
        if (!layer->matrix || !layer->bias || layer->matrix_elements != n * MuyuDense3Width ||
            layer->bias_elements != n || (((uintptr_t)layer->matrix | (uintptr_t)layer->bias) & 1))
            goto reject;
        for (unsigned j = 0; j < n; ++j) {
            if (layer->bias[j] & 0x7fff) goto reject;
            for (unsigned k = 0; k < MuyuDense3Width; ++k) {
                uint16_t half = layer->matrix[j * MuyuDense3Width + k];
                uint64_t magnitude;
                // Only exact multiples of 1/32 can be represented in this ABI.
                if (half_units(half, &magnitude) || (magnitude & 0x7ffff) || (magnitude >> 19) > 3) goto reject;
                int q = (int)(magnitude >> 19);
                if (half & 0x8000) q = -q;
                plan->logical[off + j * MuyuDense3Width + k] = (int8_t)q;
                size_t tile = (j / 32) * 8 + k / 32;
                plan->packed[off + tile * 1024 + ((k % 32) / 4 * 128 + j % 32 * 4 + k % 4)] = (int8_t)q;
            }
        }
        off += n * MuyuDense3Width;
    }
    return plan;
reject:
    free(plan);
    return NULL;
}

// Independent row-major reference. The CPU uses signed coefficients and
// signed inputs without HMX tile layout, centering or lane corrections.
static inline int dense3_row(const uint16_t *src, const int8_t *w, unsigned n, int64_t *dots) {
    uint64_t mag[MuyuDense3Width], occupied = 0;
    for (unsigned k = 0; k < MuyuDense3Width; ++k) {
        if (half_units(src[k], &mag[k])) return -EDOM;
        occupied |= mag[k];
    }
    memset(dots, 0, n * sizeof(*dots));
#if defined(__ARM_FEATURE_DOTPROD) && !defined(MUYU_DENSE3_SCALAR)
    // SDOT sees at most 256*127*3 in a complete row. Skip unoccupied
    // bit ranges, retaining the exact power of two for each signed byte.
    while (occupied) {
        unsigned shift = __builtin_ctzll(occupied);
        occupied &= ~(UINT64_C(127) << shift);
        int8_t digits[MuyuDense3Width];
        for (unsigned k = 0; k < MuyuDense3Width; ++k) {
            int d = (mag[k] >> shift) & 127;
            digits[k] = (int8_t)(src[k] & 0x8000 ? -d : d);
        }
        for (unsigned j = 0; j < n; ++j) {
            const int8_t *row = w + j * MuyuDense3Width;
            int32x4_t a = vdupq_n_s32(0), b = a, c = a, d = a;
            for (unsigned k = 0; k < MuyuDense3Width; k += 64) {
                a = vdotq_s32(a, vld1q_s8(digits + k), vld1q_s8(row + k));
                b = vdotq_s32(b, vld1q_s8(digits + k + 16), vld1q_s8(row + k + 16));
                c = vdotq_s32(c, vld1q_s8(digits + k + 32), vld1q_s8(row + k + 32));
                d = vdotq_s32(d, vld1q_s8(digits + k + 48), vld1q_s8(row + k + 48));
            }
            dots[j] += (int64_t)vaddvq_s32(vaddq_s32(vaddq_s32(a, b), vaddq_s32(c, d))) * (INT64_C(1) << shift);
        }
    }
#else
    if (occupied)
        for (unsigned j = 0; j < n; ++j)
            for (unsigned k = 0; k < MuyuDense3Width; ++k) {
                int64_t value = src[k] & 0x8000 ? -(int64_t)mag[k] : (int64_t)mag[k];
                dots[j] += value * w[j * MuyuDense3Width + k];
            }
#endif
    return 0;
}

// Each Q29 result has at most 50 significant bits. Reuse the graph
// executor's Q48 ties-to-even conversion at the layer boundaries.
static inline int dense3_reference(const MuyuDense3Plan *plan, const uint16_t *input, const uint16_t *actual,
                                   uint16_t *reference, const uint32_t *products) {
    uint64_t lanes[3][8] = {{0}};
    unsigned negative[3] = {0};
    for (unsigned row = 0; row < MuyuDense3Rows; ++row) {
        const int8_t *w = plan->logical;
        const uint16_t *src = input + row * MuyuDense3Width;
        uint16_t y[MuyuDense3Width];
        for (unsigned layer = 0; layer < 3; ++layer) {
            int64_t dots[MuyuDense3Width];
            unsigned n = layer == 2 ? MuyuDense3Last : MuyuDense3Width;
            if (dense3_row(src, w, n, dots)) return -EDOM;
            if (products) {
                for (unsigned block = 0; block < 8; ++block) {
                    uint64_t mask = 0;
                    unsigned sign = 0;
                    for (unsigned k = 0; k < 32; ++k) {
                        uint16_t h = src[32 * block + k];
                        uint64_t units;
                        if (half_units(h, &units)) return -EDOM;
                        mask |= units;
                        sign |= h > 0x8000;
                    }
                    lanes[layer][block] |= mask;
                    negative[layer] |= sign << block;
                }
            }
            w += n * MuyuDense3Width;
            for (unsigned j = 0; j < n; ++j) {
                int64_t dot = dots[j];
                uint16_t bits = round_dot((__int128)dot * 524288);
                if ((bits & 0x7c00) == 0x7c00) return -ERANGE;
                y[j] = layer != 2 && dot < 0 ? 0 : bits;
            }
            src = y;
        }
        if (actual && memcmp(actual + row * MuyuDense3Last, y, MuyuDense3Last * sizeof(*y))) return -EILSEQ;
        if (reference) memcpy(reference + row * MuyuDense3Last, y, MuyuDense3Last * sizeof(*y));
    }
    // Reconstruct all three product counts from the independently rounded
    // intermediate activations. This catches even plausible in-range errors.
    if (products)
        for (unsigned layer = 0; layer < 3; ++layer) {
            unsigned digits = 0;
            for (unsigned block = 0; block < 8; ++block) {
                uint64_t bits = lanes[layer][block];
                unsigned width = (negative[layer] & (1u << block)) ? 7 : 8;
                do {
                    ++digits;
                    if (!bits) break;
                    bits >>= __builtin_ctzll(bits) + width;
                } while (bits);
            }
            if (products[layer] != digits * (layer == 2 ? 4u : 8u)) return -EPROTO;
        }
    return 0;
}
