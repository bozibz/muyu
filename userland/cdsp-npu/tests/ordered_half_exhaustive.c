// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compares every finite binary16 input and partial sum
// for all signed coefficient codes, with a separate hardware half FMA.
#include <arm_neon.h>
#include <dispatch/dispatch.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <stdatomic.h>
#include <stdlib.h>
#include "../dsp/ordered_half_step.h"
#include <string.h>
_Static_assert(CompactLanes == 4, "run this harness with four CPU lanes");
enum { Parts = 64 };
static uint64_t counts[Parts], overflows[Parts];
static _Atomic unsigned bad;
static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }
static void job(size_t part, size_t parts, unsigned stride) {
    static const uint16_t coeff[7] = {0xae00, 0xac00, 0xa800, 0, 0x2800, 0x2c00, 0x2e00};
    uint64_t fp;
    __asm__ volatile("mrs %0,fpcr" : "=r"(fp));
    if (fp & ((1u << 26) | (3u << 22) | (1u << 19) | (0x9fu << 8) | 3u)) abort();
    uint64_t ct = 0, over = 0;
    for (unsigned ordinal = (unsigned)part * stride; ordinal < 63488; ordinal += stride * parts) {
        unsigned x = ordinal + (ordinal >= 31744 ? 1024 : 0);
        unsigned e = (x >> 10) & 31;
        int m = (x & 1023) + (e ? 1024 : 0);
        if (x >> 15) m = -m;
        float16x4_t h = vreinterpret_f16_u16(vdup_n_u16(x));
        for (int b = -3; b <= 3; b++) {
            StepI q = {b, b, b, b};
            float16x4_t c = vreinterpret_f16_u16(vdup_n_u16(coeff[b + 3]));
            for (unsigned j = 0; j < 63488; j += 4) {
                int a = (int)(j + (j >= 31744 ? 1024 : 0));
                StepI input = {a, a + 1, a + 2, a + 3}, peak = {0};
                StepI exponent = (input >> 10) & 31;
                StepI mantissa = negmask((input & 1023) | ((exponent != 0) & 1024), -(input >> 15));
                exponent = vmax32(exponent, (StepI){0} + 1) + 4;
                if (m) ordered_half_step(&mantissa, &exponent, q, m, 3 * m, e ? e - 1 : 0, &peak);
                StepI r = negmask(mantissa, mantissa >> 31) + ((exponent - 5) << 10);
                r |= (mantissa >> 31) & 0x8000;
                uint16x4_t expected =
                    vreinterpret_u16_f16(vfma_f16(vreinterpret_f16_u16(vmovn_u32((uint32x4_t)input)), h, c));
                StepI ref = (StepI)vmovl_u16(expected);
                StepI inf = ((ref & 32767) == 0x7c00);
                StepI overflow = (peak > 34);
                // The final +0 bias collapses opposite zero signs. Earlier signs of
                // zero do not affect nonzero partial sums. Always check overflow.
                StepI mask = (overflow ^ inf) | (~inf & ((r & (r != 0x8000)) != (ref & (ref != 0x8000))));
                if (__builtin_expect(vmaxvq_u32((uint32x4_t)mask) != 0, 0)) {
                    for (int i = 0; i < 4; i++)
                        if (mask[i]) {
                            if (atomic_fetch_add(&bad, 1) < 10)
                                fprintf(stderr, "x=%04x a=%04x q=%d computed=%04x peak=%x expected=%04x\n", x,
                                        input[i], b, r[i], peak[i], ref[i]);
                            return;
                        }
                }
                ct += 4;
                over += vaddvq_u32((uint32x4_t)(-inf));
            }
        }
    }
    counts[part] = ct;
    overflows[part] = over;
}
int main(int argc, char **argv) {
    if (argc > 2 || (argc == 2 && strcmp(argv[1], "--quick"))) return 64;
    unsigned stride = argc == 2 ? 151 : 1;
    uint64_t start = now();
    size_t n = Parts;
    dispatch_apply(n, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^(size_t k) {
        job(k, n, stride);
    });
    uint64_t ct = 0, over = 0;
    for (size_t i = 0; i < n; i++) {
        ct += counts[i];
        over += overflows[i];
    }
    uint64_t planned = ((63488 + stride - 1) / stride) * UINT64_C(63488) * 7;
    printf("stride=%u checked=%llu planned=%llu overflow=%llu errors=%u seconds=%.4f\n", stride, ct, planned,
           over, atomic_load(&bad), (now() - start) / 1e9);
    return ct != planned || atomic_load(&bad);
}
