// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Express |x| in units of 2^-24. Reject infinity and NaN before any RPC.
static inline int half_units(uint16_t bits, uint64_t *units) {
    unsigned e = (bits >> 10) & 31;
    if (e == 31)
        return -1;
    uint64_t frac = bits & 1023;
    *units = e ? (1024 + frac) << (e - 1) : frac;
    return 0;
}

// Exact sum in units of 2^-48. Each factor uses at most 40 bits, so
// a uint32_t depth fits in 112 magnitude bits. Round ties to even, including
// subnormal, smallest-normal and overflow boundaries.
static inline uint16_t round_dot(__int128 sum) {
    unsigned sign = sum < 0 ? 0x8000 : 0;
    unsigned __int128 mag = sum < 0 ? -sum : sum;
    // Keep eleven significant bits. Avoid a loop over the exponent
    // for every output element. clz is only defined on nonzero values.
    // At 2^16 in Q48 even the smallest 65-bit magnitude overflows.
    // Round below that boundary with a single machine word.
    if (mag >> 64)
        return sign | 0x7c00;
    uint64_t value = (uint64_t)mag;
    unsigned bits = value ? 64u - __builtin_clzll(value) : 0u;
    unsigned shift = bits > 35 ? bits - 11 : 24;
    unsigned mant = value >> shift;
    uint64_t half = UINT64_C(1) << (shift - 1);
    uint64_t rem = (uint64_t)mag & (2 * half - 1);
    mant += rem > half || (rem == half && (mant & 1));
    return sign | (((shift - 24) << 10) + mant);
}
