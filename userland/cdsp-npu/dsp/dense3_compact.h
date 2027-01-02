// SPDX-License-Identifier: BSD-2-Clause-Patent
// 64 independent rows. The HMX right operand produces the magnitudes
// m and 3*m from each activation significand. The 32 destinations cover
// 16 K positions, each with a pair of columns. HVX reuses those exact
// results across output channels, applying the actual signs, zeros and
// factors of two from the matrix. No products cross a rounding boundary.
#include "ordered_half_step.h"

static int dense3(u8 *mem, const u16 *input, const u8 *weights, u32 *counts, unsigned bytes) {
    const int odd = bytes == MuyuDense3Coefficients / 4;
    // Each two-bit code maps to 2*code-3. In the four-bit format
    // reject nibbles outside [0,6] before the first multiply.
    if (!odd) {
        if (bytes != MuyuDense3Coefficients / 2) return -21;
        for (unsigned i = 0; i < bytes; i++) {
            unsigned d = weights[i];
            if ((d | (d + 0x11)) & 0x88) return -21;
        }
    }
    for (unsigned i = 0; i < MuyuDense3Inputs; ++i)
        if ((input[i] & 0x7c00) == 0x7c00) return -22;
    // Private VTCM offsets (bytes)
    //     0..10239   HMX input, output and scale
    // 12288..14335   sixteen expanded weight vectors
    // 16384..81919   shift and signed significand, one word per lane
    // 81920..98303   HMX products and input exponents
    // 98304..131071  next FP16 input, written only after all K blocks
    // The final layer uses only 32 KiB of accumulator storage. Its
    // 16 KiB result occupies 65536..81919 for the caller to copy.
    s8 *right = (s8 *)(mem + 2048);
    for (unsigned i = 0; i < 1024; i++)
        right[i] = 0;
    for (unsigned k = 0; k < 32; k += 2) {
        right[pos8(k, k)] = 1;
        right[pos8(k + 1, k)] = 16;
        right[pos8(k, k + 1)] = 3;
        right[pos8(k + 1, k + 1)] = 48;
    }
    StepI *acc = (StepI *)(mem + 16384);
    StepI peak = {0};
    for (unsigned layer = 0; layer < 3; layer++) {
        unsigned n = layer == 2 ? 128 : 256;
        counts[layer] = 0;
        for (unsigned base = 0; base < 256; base += 16) {
            for (unsigned i = 0; i < 64; i++)
                for (unsigned k = 0; k < 16; k++) {
                    unsigned v = input[i * 256 + base + k];
                    u32 m = (v & 1023) | ((v & 0x7c00) ? 1024 : 0);
                    mem[pos8(i, 2 * k)] = m & 15;
                    mem[pos8(i, 2 * k + 1)] = m >> 4;
                }
            if (product(mem)) return -23;
            counts[layer]++;
            typedef struct {
                int one, three, ep, spare;
            } StepProduct;
            StepProduct *parts = (StepProduct *)(mem + 81920);
            for (unsigned i = 0; i < 64; i++)
                for (unsigned j = 0; j < 16; j++) {
                    u16 x = input[i * 256 + base + j];
                    int e = (x >> 10) & 31, sign = x >> 15 ? -1 : 1;
                    unsigned p = pos8(i, 2 * j);
                    int one = mem[8192 + p] + 256 * mem[4096 + p];
                    int three = mem[8192 + p + 4] + 256 * mem[4096 + p + 4];
                    if (one > 2047 || three > 6141) return -25;
                    parts[i * 16 + j] = (StepProduct){one * sign, three * sign, e ? e - 1 : 0, 0};
                }

            // Expand each group once, in VTCM, outside the 64-row loop.
            for (unsigned col = 0; col < n; col += 32) {
                const StepU *q = (const StepU *)(weights + ((col * 256 + base * 32) >> (odd ? 2 : 1)));
                StepI *factors = (StepI *)(mem + 12288);
                for (unsigned j = 0; j < 16; j += (odd ? 16 : 8))
                    for (unsigned g = 0; g < 32 / CompactLanes; ++g) {
                        StepU raw = q[(j >> 3) * (32 / CompactLanes) + g];
                        for (unsigned slot = 0; slot < (odd ? 16 : 8); slot++) {
                            factors[(j + slot) * (32 / CompactLanes) + g] =
                                (StepI)((raw & (odd ? 3u : 15u)) << odd) - 3;
                            raw >>= (odd ? 2 : 4);
                        }
                    }
                for (unsigned i = 0; i < 64; i++) {
                    for (unsigned group = 0; group < 32 / CompactLanes; group++) {
                        StepI *dest = acc + (i * n + col) / CompactLanes + group;
                        StepI a = base ? *dest : (StepI){0} + 5;
                        StepI ma = a >> 16, ex = a & 65535;
                        for (unsigned j = 0; j < 16; j++) {
                            StepProduct h = parts[i * 16 + j];
                            // Exact zero adds nothing. The final +0 bias
                            // canonicalizes both signs of zero.
                            if (!h.one && !h.three) continue;
                            StepI factor = factors[j * (32 / CompactLanes) + group];
                            ordered_half_step(&ma, &ex, factor, h.one, h.three, h.ep, &peak);
                        }
                        *dest = (StepI)((StepU)ma << 16) | ex;
                    }
                }
            }
        }
        for (unsigned j = 0; j < CompactLanes; j++)
            if (peak[j] > 34) return -24;
        u16 *out = (u16 *)(mem + (layer == 2 ? 65536 : 98304));
        for (unsigned i = 0; i < n * 64; i++) {
            int m = ((int *)acc)[i] >> 16;
            int e = ((int *)acc)[i] & 65535;
            u16 code = ((e - 5) << 10) + (m < 0 ? -m : m);
            out[i] = m < 0 ? (layer == 2 ? (0x8000 | code) : 0) : code;
        }
        input = out;
        weights += (n * 256) >> (odd ? 2 : 1);
    }
    return 0;
}
