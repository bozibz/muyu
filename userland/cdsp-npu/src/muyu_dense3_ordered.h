// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// Independent, host-side verifier for method 13. The matrix is logical
// row-major, without DSP tiles or the two-digit coefficient layout.
#include "muyu_dense3_reference.h"
#if defined(__aarch64__) && defined(__ARM_FEATURE_FP16_VECTOR_ARITHMETIC) && !defined(MUYU_DENSE3_SCALAR)
#include <arm_neon.h>
#define MUYU_DENSE3_HALF_VECTORS 1
#endif

static inline int dense3_ordered_scalar(const uint16_t *src, const int8_t *weights, unsigned width,
                                        uint16_t *dst) {
    for (unsigned row = 0; row < 64; ++row) {
        int64_t x[256];
        for (unsigned k = 0; k < 256; ++k) {
            uint64_t mag;
            if (half_units(src[k], &mag)) return -EDOM;
            x[k] = src[k] & 0x8000 ? -(int64_t)mag : (int64_t)mag;
        }
        for (unsigned j = 0; j < width; ++j) {
            uint16_t acc = 0;
            const int8_t *w = weights + j * 256;
            for (unsigned k = 0; k < 256; ++k) {
                uint64_t mag;
                if (half_units(acc, &mag)) return -ERANGE;
                int64_t a = acc & 0x8000 ? -(int64_t)mag : (int64_t)mag;
                int64_t prod = x[k] * w[k];
                // The only exact negative zero is -0 plus a -0 product.
                if (!prod && acc == 0x8000 && ((src[k] >> 15) != (w[k] < 0))) continue;
                acc = round_dot((__int128)(a * 32 + prod) * 524288);
            }
            dst[j] = acc;
        }
        src += 256;
        dst += width;
    }
    return 0;
}

#ifdef MUYU_DENSE3_HALF_VECTORS
static inline int dense3_half_fma_usable(void) {
    uint64_t fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    // Do not change a caller's FP environment. Fall back for traps, FZ16,
    // non-nearest modes, alternate half format or alternate handling.
    return !(fpcr & ((UINT64_C(1) << 26) | (3u << 22) | (1u << 19) | (0x9fu << 8) | 3u));
}

static inline void dense3_ordered_neon(const uint16_t *src, const int8_t *weights, unsigned width,
                                       uint16_t *dst, uint16_t *tile) {
    static const uint16_t coeffs[] = {0xae00, 0xac00, 0xa800, 0, 0x2800, 0x2c00, 0x2e00};
    for (unsigned start = 0; start < width; start += 32) {
        for (unsigned j = 0; j < 32; ++j)
            for (unsigned k = 0; k < 256; ++k)
                tile[32 * k + j] = coeffs[weights[(start + j) * 256 + k] + 3];
        for (unsigned i = 0; i < 64; ++i) {
            float16x8_t a = vdupq_n_f16(0), b = a, c = a, d = a;
            for (unsigned k = 0; k < 256; ++k) {
                float16x8_t h = vreinterpretq_f16_u16(vdupq_n_u16(src[i * 256 + k]));
                const uint16_t *w = tile + 32 * k;
                a = vfmaq_f16(a, h, vreinterpretq_f16_u16(vld1q_u16(w)));
                b = vfmaq_f16(b, h, vreinterpretq_f16_u16(vld1q_u16(w + 8)));
                c = vfmaq_f16(c, h, vreinterpretq_f16_u16(vld1q_u16(w + 16)));
                d = vfmaq_f16(d, h, vreinterpretq_f16_u16(vld1q_u16(w + 24)));
            }
            uint16_t *out = dst + i * width + start;
            vst1q_u16(out, vreinterpretq_u16_f16(a));
            vst1q_u16(out + 8, vreinterpretq_u16_f16(b));
            vst1q_u16(out + 16, vreinterpretq_u16_f16(c));
            vst1q_u16(out + 24, vreinterpretq_u16_f16(d));
        }
    }
}
#endif

// Derive the expected tile count from the reference tensor. A plane
// of zeros and +/- one power of two in [2^-19,2^11] admits exact groups.
static inline int dense3_ordered_count(const uint16_t *src, unsigned width, unsigned *count) {
    unsigned common = 0;
    int group = 1;
    for (unsigned i = 0; i < MuyuDense3Inputs; ++i) {
        unsigned x = src[i] & 0x7fff;
        if (x >= 0x7c00) return -EDOM;
        if (!x) continue;
        if (!common) common = x;
        if (common != x) group = 0;
    }
    if (common) {
        if (common >= 0x400)
            group &= !(common & 1023) && common <= 0x6800;
        else
            group &= common >= 32 && !(common & (common - 1));
    }
    *count = (width / 32) * (group ? 16 : 256);
    return 0;
}

static inline int dense3_ordered_reference(const MuyuDense3Plan *plan, const uint16_t *input,
                                           const uint16_t *actual, uint16_t *reference,
                                           const uint32_t *products) {
    // Two disjoint activation buffers and one transposed coefficient stripe.
    uint16_t *scratch = malloc((2 * MuyuDense3Inputs + 32 * 256) * sizeof(uint16_t));
    if (!scratch) return -ENOMEM;
    int rc = 0;
    const int8_t *weights = plan->logical;
    const uint16_t *src = input;
    for (unsigned layer = 0; layer < 3; ++layer) {
        unsigned width = layer == 2 ? 128 : 256, expected = 0;
        uint16_t *dst = scratch + (layer & 1) * MuyuDense3Inputs;
        rc = dense3_ordered_count(src, width, &expected);
        if (rc) break;
        if (products && products[layer] != expected) {
            rc = -EPROTO;
            break;
        }
#ifdef MUYU_DENSE3_HALF_VECTORS
        if (dense3_half_fma_usable())
            dense3_ordered_neon(src, weights, width, dst, scratch + 2 * MuyuDense3Inputs);
        else
#endif
            rc = dense3_ordered_scalar(src, weights, width, dst);
        if (rc) break;
        for (unsigned i = 0; i < width * 64; ++i) {
            if ((dst[i] & 0x7c00) == 0x7c00) {
                rc = -ERANGE;
                break;
            }
            // Apply the explicitly zero bias before ReLU, including
            // the IEEE +0 result of adding opposite signed zeros.
            if (dst[i] == 0x8000 || (layer != 2 && (dst[i] & 0x8000))) dst[i] = 0;
        }
        if (rc) break;
        src = dst;
        weights += width * 256;
    }
    const size_t bytes = MuyuDense3Outputs * sizeof(*src);
    if (!rc && actual && memcmp(actual, src, bytes)) rc = -EILSEQ;
    if (!rc && reference) memcpy(reference, src, bytes);
    free(scratch);
    return rc;
}
