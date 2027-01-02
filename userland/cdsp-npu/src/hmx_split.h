// SPDX-License-Identifier: BSD-2-Clause-Patent
// Finite binary16 tiles on the HMX U8 x S8 engine. The host only packs
// operands, combines completed dot products and rounds once to binary16.
#pragma once
#include "muyu_half_dot.h"
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

static inline unsigned index32(unsigned row, unsigned col) { return (row / 2) * 64 + col * 2 + row % 2; }
static inline unsigned index8(unsigned row, unsigned col) { return (row / 4) * 128 + col * 4 + row % 4; }

// Each dot fits in a signed 24-bit lane, including 32 * 255 * -128.
static int unpack_dot(const uint8_t *planes, unsigned pos) {
    int hi = planes[pos + 4096];
    if (hi >= 128)
        hi -= 256;
    return hi * 65536 + planes[pos + 2048] * 256 + planes[pos];
}

typedef int (*hmx_product)(void *, uint8_t *, int8_t *, uint8_t *);

// Mapped groups can span output tiles. Keep the exact digit shifts and
// correction for each depth slice until its result planes come back.
// Keep all three planes in one 2 MiB mapping. Method 11 must support
// the same number of products on the DSP.
enum { HmxGroupLimit = 6, HmxMappedLimit = 224 };
typedef struct {
    uint8_t left[HmxMappedLimit][2048];
    int8_t right[HmxMappedLimit][1024];
    uint8_t output[HmxMappedLimit][6144];
} HmxMappedPlanes;
typedef struct {
    unsigned rows, cols, nx, ny, xs[6], ys[6];
    bool sign_rows, centered;
    int correction[6][32];
    // Only the last pending product of a completed output has a callback.
    int (*finish)(void *, size_t, size_t);
    void *destination;
    size_t row, col;
} HmxSlice;

typedef struct {
    unsigned count;
    int (*submit)(void *, uint8_t *, int8_t *, uint8_t *, unsigned);
    HmxMappedPlanes *mapped;
    int (*pipeline)(void *, __int128 *, bool);
    HmxSlice *active;
    HmxSlice slices[HmxGroupLimit];
    uint8_t left[HmxGroupLimit][2048];
    int8_t right[HmxGroupLimit][1024];
    uint8_t output[HmxGroupLimit][6144];
} HmxGroup;

static inline void merge_slice(const HmxSlice *s, const uint8_t *planes, __int128 *sums) {
    for (unsigned u = 0; u < s->nx; ++u)
        for (unsigned v = 0; v < s->ny; ++v) {
            __int128 weight = (__int128)1 << (s->xs[u] + s->ys[v]);
            for (unsigned i = 0; i < s->rows; ++i)
                for (unsigned j = 0; j < s->cols; ++j) {
                    unsigned pos = index8(u * s->rows + i, v * s->cols + j);
                    int n = unpack_dot(planes, pos);
                    if (s->sign_rows)
                        n -= unpack_dot(planes, pos + 1024);
                    else if (s->centered)
                        n -= s->correction[v][j];
                    sums[index32(i, j)] += weight * n;
                }
        }
}

#if defined(__ARM_NEON)
// Accumulate eight lanes at a time. Packed weight digits occupy consecutive
// column groups in each four-row stripe, with a distinct shift per group.
static inline void merge_lanes(const uint8_t *p, unsigned src,
                               int64_t *partial, unsigned j, int64x2_t scale) {
    uint16x8_t low = vorrq_u16(vmovl_u8(vld1_u8(p + src)),
                               vshll_n_u8(vld1_u8(p + src + 2048), 8));
    int16x8_t high = vmovl_s8(vreinterpret_s8_u8(vld1_u8(p + src + 4096)));
    int32x4_t a = vaddq_s32(vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(low))),
                            vshll_n_s16(vget_low_s16(high), 16));
    int32x4_t b = vaddq_s32(vreinterpretq_s32_u32(vmovl_high_u16(low)), vshll_high_n_s16(high, 16));
    int64x2_t lanes[] = {vmovl_s32(vget_low_s32(a)), vmovl_high_s32(a),
                         vmovl_s32(vget_low_s32(b)), vmovl_high_s32(b)};
    for (unsigned k = 0; k < 4; ++k) {
        int64_t *dst = partial + j + 2*k;
        vst1q_s64(dst, vaddq_s64(vld1q_s64(dst), vshlq_s64(lanes[k], scale)));
    }
}

// Interleave three byte planes and a sign byte into sixteen signed dots.
static inline void merge_stripe(const uint8_t *p, int64_t *dst, int64x2_t scale) {
    uint8x16_t l = vld1q_u8(p), m = vld1q_u8(p + 2048);
    int8x16_t h = vreinterpretq_s8_u8(vld1q_u8(p + 4096));
    int8x16_t sign = vshrq_n_s8(h, 7);
    int16x8_t low[] = {vreinterpretq_s16_u8(vzip1q_u8(l, m)), vreinterpretq_s16_u8(vzip2q_u8(l, m))};
    int16x8_t high[] = {vreinterpretq_s16_s8(vzip1q_s8(h, sign)), vreinterpretq_s16_s8(vzip2q_s8(h, sign))};
    for (unsigned i = 0; i < 2; ++i) {
        int32x4_t dots[] = {vreinterpretq_s32_s16(vzip1q_s16(low[i], high[i])),
                            vreinterpretq_s32_s16(vzip2q_s16(low[i], high[i]))};
        for (unsigned j = 0; j < 2; ++j, dst += 4) {
            int64x2_t a = vshlq_s64(vmovl_s32(vget_low_s32(dots[j])), scale);
            int64x2_t b = vshlq_s64(vmovl_high_s32(dots[j]), scale);
            vst1q_s64(dst, vaddq_s64(vld1q_s64(dst), a));
            vst1q_s64(dst + 2, vaddq_s64(vld1q_s64(dst + 2), b));
        }
    }
}

// A corrected dot is smaller than 2^24. Up to 224 products with six
// digits per product and a 28-bit shift fit in signed 64 bits. A single
// digit per product permits 31 bits (32 for up to 128 products).
// Widen before combining ranges.
static void merge_range(const HmxSlice *first, const uint8_t (*output)[6144],
                        unsigned count, unsigned lo, unsigned span, __int128 *sums) {
    int64_t partial[2048] = {0}, correction[32] = {0};
    for (unsigned i = 0; i < count; ++i) {
        const HmxSlice *s = &first[i];
        for (unsigned v = 0; v < s->ny; ++v) {
            unsigned shift = s->xs[0] + s->ys[v];
            if (shift < lo || shift - lo > span) continue;
            int64x2_t scale = vdupq_n_s64(shift - lo);
            // Centering adds the same offset to every row. Combine it
            // once per column, using the same shift as the raw dots.
            if (s->centered) {
                int64_t factor = INT64_C(1) << (shift - lo);
                for (unsigned c = 0; c < s->cols; ++c)
                    correction[c] += factor * s->correction[v][c];
            }
            if (span >= 31) {
                for (unsigned j = 0; j < 2048; j += 16)
                    merge_stripe(output[i] + j, partial + j, scale);
            } else {
                unsigned rows = s->sign_rows ? 64 : s->rows;
                for (unsigned r = 0; r < rows; r += 4)
                    for (unsigned c = 0; c < s->cols; c += 2)
                        merge_lanes(output[i], index8(r, v*s->cols+c),
                                    partial, index8(r,c), scale);
            }
        }
    }
    __int128 weight = (__int128)1 << lo;
    for (unsigned i = 0; i < first->rows; ++i)
        for (unsigned j = 0; j < first->cols; ++j) {
            unsigned pos = index8(i, j);
            __int128 dot = (__int128)partial[pos] - correction[j];
            if (first->sign_rows)
                dot -= partial[pos + 1024];
            sums[index32(i, j)] += weight * dot;
        }
}

static bool merge_column_digits(const HmxSlice *first, const uint8_t (*output)[6144],
                            unsigned count, __int128 *sums) {
    if (count < 3 || count > HmxMappedLimit || first->rows * first->cols < 256)
        return false;
    unsigned lo = 80, span = count <= 128 ? 32 : 31;
    for (unsigned i = 0; i < count; ++i) {
        const HmxSlice *s = &first[i];
        if (s->rows != first->rows || s->cols != first->cols || s->nx != 1 || !s->ny ||
            s->ny > 6 || s->ny * s->cols > 32 ||
            s->sign_rows != first->sign_rows)
            return false;
        if (s->ny > 1) {
            if (s->cols & 1) return false;
            span = 28;
        }
        for (unsigned v = 0; v < s->ny; ++v) {
            unsigned shift = s->xs[0] + s->ys[v];
            if (shift < lo) lo = shift;
        }
    }
    while (lo < 80) {
        merge_range(first, output, count, lo, span, sums);
        unsigned next = 80;
        for (unsigned i = 0; i < count; ++i) {
            for (unsigned v = 0; v < first[i].ny; ++v) {
                unsigned shift = first[i].xs[0] + first[i].ys[v];
                if (shift > lo + span && shift < next)
                    next = shift;
            }
        }
        lo = next;
    }
    return true;
}
#endif

static inline HmxSlice *current_slices(HmxGroup *group) {
    return group->active ? group->active : group->slices;
}

static inline int merge_group(HmxSlice *slices, const uint8_t (*output)[6144],
                              unsigned count, __int128 *sums) {
    // Consume contiguous runs in order, reusing one exact accumulator.
    for (unsigned begin = 0; begin < count;) {
        unsigned end = begin + 1;
        while (end < count && !slices[end - 1].finish)
            ++end;
#if defined(__ARM_NEON)
        if (!merge_column_digits(slices + begin, output + begin, end - begin, sums))
#endif
        {
            for (unsigned i = begin; i < end; ++i)
                merge_slice(&slices[i], output[i], sums);
        }
        HmxSlice *last = &slices[end - 1];
        if (last->finish) {
            int rc = last->finish(last->destination, last->row, last->col);
            if (rc)
                return rc;
        }
        begin = end;
    }
    return 0;
}

static inline int flush_group(HmxGroup *group, void *context, __int128 *sums) {
    if (group && group->pipeline)
        return group->pipeline(context, sums, true);
    if (!group || !group->count)
        return 0;
    unsigned count = group->count;
    group->count = 0;
    int rc = group->submit(context, group->left[0], group->right[0], group->output[0], count);
    if (rc)
        return rc;
    return merge_group(group->slices, group->output, count, sums);
}

#if defined(__ARM_NEON)
static inline uint64_t union_lanes(uint16x8_t bits) {
    uint64x2_t halves = vreinterpretq_u64_u16(bits);
    uint64_t a = vgetq_lane_u64(halves, 0) | vgetq_lane_u64(halves, 1);
    a |= a >> 32;
    return (uint16_t)(a | (a >> 16));
}

// Compute the union of occupied bit positions in units of 2^-24.
// Three 16-bit windows cover all 40 bits of a finite binary16 magnitude.
// Mapped dense tiles have zero padding and a multiple of eight elements.
static inline int scan_digits(const _Float16 *src, unsigned count, uint64_t *used, bool *negative) {
    uint16x8_t low = {0}, mid = {0}, high = {0}, max_e = {0}, signs = {0};
    for (unsigned i = 0; i < count; i += 8) {
        uint16x8_t bits;
        memcpy(&bits, src + i, sizeof(bits));
        uint16x8_t e = vandq_u16(vshrq_n_u16(bits, 10), vdupq_n_u16(31));
        max_e = vmaxq_u16(max_e, e);
        uint16x8_t frac = vandq_u16(bits, vdupq_n_u16(1023));
        uint16x8_t mant = vorrq_u16(frac, vandq_u16(vcgtq_u16(e, vdupq_n_u16(0)), vdupq_n_u16(1024)));
        int16x8_t base = vreinterpretq_s16_u16(vqsubq_u16(e, vdupq_n_u16(1)));
        low = vorrq_u16(low, vshlq_u16(mant, base));
        mid = vorrq_u16(mid, vshlq_u16(mant, vsubq_s16(base, vdupq_n_s16(16))));
        high = vorrq_u16(high, vshlq_u16(mant, vsubq_s16(base, vdupq_n_s16(32))));
        if (negative)
            signs = vorrq_u16(signs, vandq_u16(bits, vcgtq_u16(mant, vdupq_n_u16(0))));
    }
    if (vmaxvq_u16(max_e) == 31)
        return -1;
    if (negative)
        *negative = vmaxvq_u16(signs) >= 0x8000;
    *used = union_lanes(low) | (union_lanes(mid) << 16) | (union_lanes(high) << 32);
    return 0;
}

// Replace signed magnitude digits only if a shorter balanced radix-256
// expansion covers every lane. The positive endpoint is the tighter one.
// The OR of all magnitudes bounds their maximum and gives a common divisor.
static inline bool balanced_shifts(uint64_t used, unsigned *shifts, unsigned *count) {
    if (!used || *count < 2) return false;
    unsigned base = __builtin_ctzll(used);
    uint64_t bound = used >> base;
    uint64_t limit = 127;
    for (unsigned n = 1; n < *count; ++n, limit = 256*limit + 127) {
        if (bound > limit) continue;
        for (unsigned i = 0; i < n; ++i) shifts[i] = base + 8*i;
        *count = n;
        return true;
    }
    return false;
}

// A digit only needs the low eight bits after shifting. Shift the
// significand by (exponent - digit position) in 16-bit lanes, avoiding
// wider intermediates even when the original units occupy 40 bits.
static inline void pack_digits(const _Float16 *src, unsigned rows, uint8_t *dst,
                               unsigned stride, const unsigned *shifts, unsigned count,
                               bool signed_digits, bool center, int (*correction)[32], bool balanced) {
    for (unsigned r = 0; r < rows; r += 4) {
        for (unsigned j = 0; j < 32; j += 4) {
            uint32x4_t a, b;
            memcpy(&a, src + index32(r, j), sizeof(a));
            memcpy(&b, src + index32(r + 2, j), sizeof(b));
            uint16x8_t bits[] = {vreinterpretq_u16_u32(vzip1q_u32(a, b)),
                                 vreinterpretq_u16_u32(vzip2q_u32(a, b))};
            for (unsigned h = 0; h < 2; ++h) {
                uint16x8_t e = vandq_u16(vshrq_n_u16(bits[h], 10), vdupq_n_u16(31));
                uint16x8_t frac = vandq_u16(bits[h], vdupq_n_u16(1023));
                uint16x8_t mant = vorrq_u16(frac, vandq_u16(vcgtq_u16(e, vdupq_n_u16(0)), vdupq_n_u16(1024)));
                uint16x8_t base = vqsubq_u16(e, vdupq_n_u16(1));
                uint16x8_t sign = vcltzq_s16(vreinterpretq_s16_u16(bits[h]));
                unsigned col = j + 2*h;
                int16x8_t carry = {0};
                for (unsigned d = 0; d < count; ++d) {
                    int16x8_t scale = vreinterpretq_s16_u16(vsubq_u16(base, vdupq_n_u16(shifts[d])));
                    uint16x8_t digit = vshlq_u16(mant, scale);
                    if (balanced) {
                        // The low signed byte is the retained digit. Propagate
                        // its difference from the original value to the next.
                        digit = vandq_u16(digit, vdupq_n_u16(255));
                        int16x8_t value = vaddq_s16(carry, vreinterpretq_s16_u16(
                            vsubq_u16(veorq_u16(digit, sign), sign)));
                        int16x8_t biased = vaddq_s16(value, vdupq_n_s16(128));
                        carry = vshrq_n_s16(biased, 8);
                        digit = vreinterpretq_u16_s16(center ? biased : value);
                    } else if (signed_digits) {
                        digit = vandq_u16(digit, vdupq_n_u16(127));
                        digit = vsubq_u16(veorq_u16(digit, sign), sign);
                        if (center)
                            digit = vaddq_u16(digit, vdupq_n_u16(128));
                    }
                    uint8x8_t bytes = vmovn_u16(digit);
                    vst1_u8(dst + d * stride + index8(r, col), bytes);
                    if (correction) {
                        int32x2_t sum = vpaddl_s16(vpaddl_s8(vreinterpret_s8_u8(bytes)));
                        int *c = &correction[d][col];
                        vst1_s32(c, vadd_s32(vld1_s32(c), vshl_n_s32(sum, 7)));
                    }
                }
            }
        }
    }
}
#endif

// One packed weight tile for a fixed (column, depth) pair. Its signed
// digits are independent of the activation signs. Always retain column
// sums when caching, even if the first activation block is nonnegative.
typedef struct {
    uint64_t magnitude;
    int8_t data[6][1024];
    int correction[6][32];
    bool ready;
} HmxWeightTile;

// Only mapped tiles with more than 32 rows use this representation.
// The digit layout then depends on the activation alone, even when the
// last output column block is narrower than the others.
typedef struct {
    uint64_t magnitude;
    uint8_t data[6][2048];
    bool negative, ready;
} HmxActivationTile;

// Narrow signed tiles use separate sign rows. Wide signed tiles instead
// encode each signed 7-bit magnitude digit with a zero point of 128.
// Subtract 128 times the packed weight column sum from each returned dot.
static int accumulate_slices(const _Float16 *a, const _Float16 *b, __int128 *sums,
                                hmx_product product, void *context, unsigned *calls, bool require_hmx,
                                unsigned rows, unsigned cols, HmxGroup *group, HmxWeightTile *cache,
                                HmxActivationTile *activation) {
    uint8_t temporary[6][2048], planes[6144];
    uint8_t (*left)[2048] = activation ? activation->data : temporary;
    HmxWeightTile local;
    HmxWeightTile *weight = cache ? cache : &local;
    bool hit = cache && cache->ready;
    int8_t (*right)[1024] = weight->data;
    int (*correction)[32] = weight->correction;
    uint64_t used_a = 0, used_b = 0;
    *calls = 0;
    if (!rows || rows > 64 || !cols || cols > 32)
        return -1;
    bool negative = false;
#if defined(__ARM_NEON)
    if (group && group->mapped) {
        if (activation && activation->ready) {
            used_a = activation->magnitude;
            negative = activation->negative;
        } else {
            if (scan_digits(a, 2048, &used_a, &negative)) return -1;
            if (activation) {
                activation->magnitude = used_a;
                activation->negative = negative;
            }
        }
        if (hit) used_b = weight->magnitude;
        else {
            if (scan_digits(b, 1024, &used_b, NULL)) return -1;
            weight->magnitude = used_b;
        }
    } else
#endif
    {
        for (unsigned i = 0; i < rows; ++i)
            for (unsigned j = 0; j < 32; ++j) {
                uint16_t x;
                memcpy(&x, &a[index32(i, j)], 2);
                uint64_t u;
                if (half_units(x, &u))
                    return -1;
                if (u && x >> 15)
                    negative = true;
                used_a |= u;
            }
        for (unsigned i = 0; i < 32; ++i)
            for (unsigned j = 0; j < cols; ++j) {
                uint16_t y;
                memcpy(&y, &b[index32(i, j)], 2);
                uint64_t v;
                if (half_units(y, &v))
                    return -1;
                used_b |= v;
            }
    }
    // An all-zero operand still has a valid base digit. Required HMX
    // graphs multiply that digit against the other operand and consume
    // the DSP output normally, including for a bias-only convolution.
    if (require_hmx) {
        if (!used_a)
            used_a = 1;
        if (!used_b)
            used_b = 1;
    }
    // Pack independent base digits into unused rows and columns of the
    // same HMX product. Sign rows remain separated by 32. The first live
    // digit in each group starts at row or column zero.
    const bool centered = negative && rows > 32;
    const unsigned mask = centered ? 127 : 255;
#if defined(__ARM_NEON)
    uint64_t magnitude_a = used_a, magnitude_b = used_b;
#endif
    unsigned xs[6], ys[6], nx = 0, ny = 0;
    // Up to 40 occupied bits require at most six digits per operand.
    // Start each digit at the lowest remaining occupied bit. Fixed
    // byte boundaries can split a small coefficient across two products.
    // All lanes share each shift so recombination remains exact.
    while (used_a) {
        unsigned shift = __builtin_ctzll(used_a);
        xs[nx++] = shift;
        used_a &= ~((uint64_t)mask << shift);
    }
    while (used_b) {
        unsigned shift = __builtin_ctzll(used_b);
        ys[ny++] = shift;
        used_b &= ~(UINT64_C(127) << shift);
    }
    if (!nx || !ny)
        return 0;
    const bool sign_rows = negative && !centered;
    unsigned gx = (sign_rows ? 32 : 64) / rows, gy = 32 / cols;
    if (!hit) memset(correction, 0, sizeof(weight->correction));
#if defined(__ARM_NEON)
    bool mapped = group && group->mapped;
    bool vector_left = (rows == 64 && cols == 32) || (mapped && rows > 32);
    bool vector_right = vector_left && cols > 16;
    bool by = mapped && vector_right && balanced_shifts(magnitude_b, ys, &ny);
    if (vector_left) {
        bool ax = mapped && centered && balanced_shifts(magnitude_a, xs, &nx);
        if (!activation || !activation->ready) {
            pack_digits(a, 64, (uint8_t *)left, 2048, xs, nx, centered, centered, NULL, ax);
            if (activation) activation->ready = true;
        }
    } else
#endif
    {
        memset(left, centered ? 128 : 0, ((nx+gx-1)/gx) * sizeof(left[0]));
        for (unsigned i = 0; i < rows; ++i)
            for (unsigned k = 0; k < 32; ++k) {
                uint16_t bits;
                memcpy(&bits, &a[index32(i, k)], 2);
                uint64_t u;
                if (half_units(bits, &u)) return -1;
                if (!u) continue;
                unsigned row = i + (sign_rows ? (bits >> 15) * 32 : 0);
                for (unsigned x = 0; x < nx; ++x) {
                    int digit = (int)((u >> xs[x]) & mask);
                    if (centered)
                        digit = 128 + (bits >> 15 ? -digit : digit);
                    left[x / gx][index8(row + (x % gx) * rows, k)] = (uint8_t)digit;
                }
            }
    }
    if (!hit) {
#if defined(__ARM_NEON)
        if (vector_right) {
            pack_digits(b, 32, (uint8_t *)right, 1024, ys, ny, true, false,
                        centered || cache ? correction : NULL, by);
        } else
#endif
        {
            memset(right, 0, ((ny+gy-1)/gy)*sizeof(right[0]));
            for (unsigned k = 0; k < 32; ++k)
                for (unsigned j = 0; j < cols; ++j) {
                    uint16_t bits;
                    memcpy(&bits, &b[index32(k, j)], 2);
                    uint64_t v;
                    if (half_units(bits, &v)) return -1;
                    for (unsigned y = 0; y < ny; ++y) {
                        int digit = (bits >> 15 ? -1 : 1) * (int)((v >> ys[y]) & 127);
                        right[y / gy][index8(k, (y % gy) * cols + j)] = (int8_t)digit;
                        if (centered || cache)
                            correction[y][j] += 128 * digit;
                    }
                }
        }
        if (cache) cache->ready = true;
    }
    for (unsigned x = 0; x < nx; x += gx) {
        for (unsigned y = 0; y < ny; y += gy) {
            // Let run_tiles mark an exact-boundary tile complete before
            // handing its metadata to the RPC and merge workers.
            if (group && group->pipeline && group->count == HmxMappedLimit) {
                int rc = group->pipeline(context, sums, false);
                if (rc) return rc;
            }
            ++*calls;
            HmxSlice local;
            HmxSlice *s = group ? &current_slices(group)[group->count] : &local;
            s->finish = NULL;
            s->rows = rows;
            s->cols = cols;
            s->sign_rows = sign_rows;
            s->centered = centered;
            s->nx = nx - x < gx ? nx - x : gx;
            s->ny = ny - y < gy ? ny - y : gy;
            memcpy(s->xs, xs + x, s->nx * sizeof(unsigned));
            memcpy(s->ys, ys + y, s->ny * sizeof(unsigned));
            if (centered)
                memcpy(s->correction, correction + y, s->ny * sizeof(correction[0]));
            if (group) {
                unsigned slot = group->count++;
                memcpy(group->mapped ? group->mapped->left[slot] : group->left[slot], left[x / gx], 2048);
                memcpy(group->mapped ? group->mapped->right[slot] : group->right[slot], right[y / gy], 1024);
                if (!group->pipeline && group->count == HmxGroupLimit) {
                    int rc = flush_group(group, context, sums);
                    if (rc) return rc;
                }
            } else {
                int rc = product(context, left[x / gx], right[y / gy], planes);
                if (rc) return rc;
                merge_slice(s, planes, sums);
            }
        }
    }
    return 0;
}

static inline int accumulate_half_tile(const _Float16 *a, const _Float16 *b, __int128 *sums,
                                       hmx_product product, void *context, unsigned *calls, bool require_hmx,
                                       unsigned rows, unsigned cols) {
    return accumulate_slices(a, b, sums, product, context, calls, require_hmx, rows, cols, NULL, NULL, NULL);
}

static inline int split_half_tile(const _Float16 *a, const _Float16 *b, _Float16 *out,
                                  hmx_product product, void *context, unsigned *calls) {
    __int128 sums[1024] = {0};
    int rc = accumulate_half_tile(a, b, sums, product, context, calls, false, 32, 32);
    if (rc)
        return rc;
    for (unsigned i = 0; i < 1024; ++i) {
        uint16_t bits = round_dot(sums[i]);
        memcpy(out + i, &bits, 2);
    }
    return 0;
}
