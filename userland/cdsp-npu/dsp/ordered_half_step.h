// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#if defined(__hexagon__)
#include <hexagon_types.h>
#include <hexagon_protos.h>
enum { CompactLanes = 32 };
#else
enum { CompactLanes = 4 };
#endif
typedef int StepI __attribute__((vector_size(CompactLanes * 4), may_alias));
typedef uint32_t StepU __attribute__((vector_size(CompactLanes * 4), may_alias));
static inline StepI vmax32(StepI x, StepI y) { return (x & (x >= y)) | (y & (x < y)); }
static inline StepI negmask(StepI x, StepI neg) { return (x ^ neg) - neg; }
static inline StepI clzlanes(StepI x) {
#ifdef __hexagon__
    return (StepI)Q6_Vuw_vcl0_Vuw((HVX_Vector)x);
#else
    StepI r;
    for (int i = 0; i < CompactLanes; i++)
        r[i] = x[i] ? __builtin_clz((unsigned)x[i]) : 32;
    return r;
#endif
}

// 32 lanes on v73. The host tests use the same integer operations and
// four lanes per vector. Each half accumulator is kept as a signed
// significand and a shift in units of 2^-29. Its smallest shift is 5.
// A zero has exponent 5. Only the zero sign is immaterial before the
// layer's final +0 bias. Never postpone or reorder any rounding.
static inline __attribute__((always_inline)) void ordered_half_step(StepI *ma, StepI *ex, StepI q, int one,
                                                                    int three, int ep, StepI *peak) {
    StepI z = {0};
    StepI absq = negmask(q, q >> 31);
    StepI m = (absq == 3) & three;
    m |= (absq == 2) & (one * 2);
    m |= (absq == 1) & one;
    StepI p = negmask(m, q >> 31);
    StepI am = *ma;
    StepI ae = *ex;
    StepI e = vmax32(ae, ep & (q != 0));
    // Clamp alignment distances above 16. At such a distance the
    // dominant significand is normal (>= 1024). Even after clamping,
    // the smaller contribution is <= 6141/65536 < 1/4 of a unit. It
    // cannot cross the nearest distinct rounding boundary, but keeps
    // the correct direction on an exact tie. A zero weight must not
    // change the alignment. The sum magnitude is below 2^29.
    StepI sa = vmax32(z, 16 + ae - e), sp = vmax32(z, 16 + (ep & (q != 0)) - e);
    StepI s = (StepI)(((StepU)am << (StepU)sa) + ((StepU)p << (StepU)sp));
    StepI v = negmask(s, s >> 31);
    // The largest of the normal and subnormal shifts determines
    // the half spacing. Setting bit 11 ensures d >= 1 even for zero.
    // When cancellation is possible at least 11 low bits were retained.
    StepI d = vmax32(21 - clzlanes(v | 2048), 21 - e);
    StepI mid = (z + 1) << (d - 1);
    // Add half an ulp, then undo the increment on an even midpoint.
    // A vector equality produces an all-ones mask (-1 for a match).
    StepI t = ((v + mid) >> d) + ((v & ((mid << 2) - 1)) == mid);
    StepI carry = t >> 11;
    StepI re = ((e + d - 21 + carry) & (t != 0)) + 5;
    StepI rm = negmask(t - (carry << 10), s >> 31);
    *peak = vmax32(*peak, re);
    *ma = rm;
    *ex = re;
}
