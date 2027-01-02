// SPDX-License-Identifier: BSD-2-Clause-Patent
// Method 12 runs the complete chain in VTCM. 64 rows of 256
// channels, three dense projections 256/256/128, hidden ReLU, no bias.
// Each signed coefficient is one of [-3,3] in units of 1/32. Prepacked
// N-block, K-block, K/4, column, K%4. One final FP16 rounding per layer.
typedef unsigned char u8;
typedef signed char s8;
typedef unsigned short u16;
typedef signed long long i64;
static inline u32 pos8(u32 i, u32 j) { return (i >> 2) * 128 + 4 * j + (i & 3); }

static inline u64 units(u16 x) {
    unsigned e = x >> 10 & 31;
    return e ? (1024ull + (x & 1023)) << (e - 1) : (x & 1023);
}

// Signed Q29 accumulator. Magnitude bound < 2^40 * 3 * 256 < 2^50.
static inline u16 round_q29(i64 v) {
    u64 mag = v < 0 ? (u64)(-v) : (u64)v;
    unsigned bits = mag ? 64 - __builtin_clzll(mag) : 0;
    unsigned shift = bits > 16 ? bits - 11 : 5;
    u32 coeff = mag >> shift;
    u64 half = 1ull << (shift - 1), tail = mag & (2 * half - 1);
    coeff += tail > half || (tail == half && (coeff & 1));
    u32 result = ((shift - 5) << 10) + coeff;
    return (v < 0 ? 0x8000 : 0) | (result >= 0x7c00 ? 0x7c00 : result);
}

// Defined by either the production-instruction test module or a host tile.
// The two low planes suffice because 32*255*3 < 32768.
static int product(u8 *mem);

#if defined(MUYU_DENSE3_COMPACT) && defined(MUYU_DENSE3_ORDERED)
#error "select only one dense reduction per module"
#elif defined(MUYU_DENSE3_COMPACT)
#include "dense3_compact.h"
#elif defined(MUYU_DENSE3_ORDERED)
#include "dense3_step.h"
#else
static int dense3(u8 *mem, const u16 *input, const s8 *weights, u32 *counts) {
    for (unsigned i = 0; i < MuyuDense3Coefficients; ++i)
        if (weights[i] < -3 || weights[i] > 3) return -21;
    for (unsigned i = 0; i < MuyuDense3Inputs; ++i)
        if ((input[i] & 0x7c00) == 0x7c00) return -22;
    // VTCM offsets in bytes. 0..10239 holds HMX input, output and
    // scaling tiles. 16384..49151 holds a 64-column Q29 stripe. Two
    // 32 KiB half tensors at 65536 and 98304 alternate between layers.
    i64 *sums = (i64 *)(mem + 16384);
    s8 *right = (s8 *)(mem + 2048);
    for (unsigned layer = 0; layer < 3; ++layer) {
        unsigned n = layer == 2 ? 128 : 256;
        u16 *out = (u16 *)(mem + 65536 + 32768 * (layer & 1));
        counts[layer] = 0;
        for (unsigned stripe = 0; stripe < n; stripe += 64) {
            for (unsigned i = 0; i < 4096; ++i)
                sums[i] = 0;
            for (unsigned base = 0; base < 256; base += 32) {
                u64 used = 0;
                u32 negative = 0;
                for (unsigned i = 0; i < 64; ++i)
                    for (unsigned k = 0; k < 32; ++k) {
                        u16 v = input[i * 256 + base + k];
                        used |= units(v);
                        if (v > 0x8000) negative = 1;
                    }
                unsigned center = negative ? 128 : 0;
                unsigned mask = negative ? 127 : 255;
                // Retain a real zero product for each empty reduction block.
                if (!used) used = 1;
                while (used) {
                    unsigned shift = __builtin_ctzll(used);
                    used &= ~((u64)mask << shift);
                    for (unsigned i = 0; i < 64; ++i)
                        for (unsigned k = 0; k < 32; ++k) {
                            u16 v = input[i * 256 + base + k];
                            int d = (int)((units(v) >> shift) & mask);
                            mem[pos8(i, k)] = (u8)(center + (v & 0x8000 ? -d : d));
                        }
                    for (unsigned col = 0; col < 64; col += 32) {
                        unsigned off = (stripe + col) * 256 + base * 32;
                        for (unsigned i = 0; i < 1024; ++i)
                            right[i] = weights[off + i];
                        if (product(mem)) return -23;
                        ++counts[layer];
                        for (unsigned j = 0; j < 32; ++j) {
                            int corr = 0;
                            if (center)
                                for (unsigned k = 0; k < 32; ++k)
                                    corr += right[pos8(k, j)] * 128;
                            for (unsigned i = 0; i < 64; ++i) {
                                unsigned p = pos8(i, j);
                                int word = mem[8192 + p] + 256 * mem[4096 + p];
                                int dot = word - (word >= 32768 ? 65536 : 0) - corr;
                                sums[i * 64 + col + j] += (i64)dot * ((i64)1 << shift);
                            }
                        }
                    }
                }
            }
            for (unsigned i = 0; i < 64; ++i)
                for (unsigned j = 0; j < 64; ++j) {
                    i64 value = sums[i * 64 + j];
                    u16 v = round_q29(value);
                    if ((v & 0x7c00) == 0x7c00) return -24;
                    out[i * n + stripe + j] = layer != 2 && value < 0 ? 0 : v;
                }
        }
        input = out;
        weights += n * 256;
    }
    return 0;
}
#endif
