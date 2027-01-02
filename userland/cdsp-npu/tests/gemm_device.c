// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone consumer of the public dylib. Run alongside the trusted DSP ELF.
#include "muyu_compute.h"
#include <stdio.h>
#include <string.h>

static uint16_t bits(_Float16 value) {
    uint16_t result;
    memcpy(&result, &value, 2);
    return result;
}

static int signed_test(void) {
    enum { M = 67, K = 37, N = 33 };
    int8_t a[M * K], b[K * N];
    int32_t c[M * N];
    for (unsigned i = 0; i < M * K; ++i)
        a[i] = i < K ? -128 : (int)(i * 31 % 256) - 128;
    for (unsigned i = 0; i < K * N; ++i)
        b[i] = i % N == 0 ? -128 : i % N == 1 ? 127 : (int)(i * 67 % 256) - 128;
    uint64_t calls = 0;
    int rc = muyu_hmx_gemm_i8("./libmuyu_vector.so", M, N, K, a, M * K, b, K * N, c, M * N, &calls);
    if (rc || calls != 8)
        return 1;
    unsigned matches = 0;
    for (unsigned i = 0; i < M; ++i)
        for (unsigned j = 0; j < N; ++j) {
            int sum = 0;
            for (unsigned k = 0; k < K; ++k)
                sum += a[i * K + k] * b[k * N + j];
            matches += c[i * N + j] == sum;
        }
    printf("signed INT8 %dx%d by %dx%d calls=%llu match=%u/%d extrema=%d,%d\n", M, K, K, N,
           (unsigned long long)calls, matches, M * N, c[0], c[1]);
    return matches != M * N;
}

static int unsigned_rows(void) {
    enum { M = 97, N = 33, K = 35 };
    uint16_t a[M*K], b[K*N], out[M*N];
    for (unsigned i = 0; i < M*K; ++i)
        a[i] = i % 5 ? bits(1.5) : 0x8000;
    for (unsigned i = 0; i < K*N; ++i)
        b[i] = bits(i % 2 ? -1.5 : 1.5);
    for (unsigned mixed = 0; mixed < 2; ++mixed) {
        if (mixed)
            a[63*K+34] = bits(-1.5);
        uint64_t calls = 0;
        int rc = muyu_hmx_gemm_f16_split("./libmuyu_vector.so", M, N, K, a, M*K, b, K*N, out, M*N, &calls);
        if (rc || calls != 8)
            return 1;
        unsigned matched = 0;
        for (unsigned i = 0; i < M; ++i)
            for (unsigned j = 0; j < N; ++j) {
                int sum = 0;
                for (unsigned k = 0; k < K; ++k) {
                    uint16_t v = a[i*K+k];
                    int sign = v == 0x8000 ? 0 : v >> 15 ? -1 : 1;
                    sum += (k*N+j) % 2 ? -sign : sign;
                }
                matched += out[i*N+j] == bits(sum * 2.25f);
            }
        printf("FP16 64-row packing mixed=%u calls=%llu match=%u/%d\n",
               mixed, (unsigned long long)calls, matched, M*N);
        if (matched != M*N)
            return 1;
    }
    return 0;
}

int main(void) {
    if (unsigned_rows()) return 1;
    if (signed_test())
        return 1;
    enum { M = 35, N = 39, K = 65 };
    uint16_t a[M * K], b[K * N], c[M * N];
    for (unsigned i = 0; i < M * K; ++i)
        a[i] = bits(((int)((i * 31 + 7) % 109) - 54) / 16.0f);
    for (unsigned i = 0; i < K * N; ++i)
        b[i] = bits(((int)((i * 43 + 11) % 103) - 51) / 32.0f);
    uint64_t calls = 0;
    int rc =
        muyu_hmx_gemm_f16_split("./libmuyu_vector.so", M, N, K, a, M * K, b, K * N, c, M * N, &calls);
    if (rc || !calls) {
        fprintf(stderr, "gemm rc=%d calls=%llu\n", rc, (unsigned long long)calls);
        return 1;
    }
    unsigned matches = 0;
    for (unsigned i = 0; i < M; ++i)
        for (unsigned j = 0; j < N; ++j) {
            float ref = 0;
            for (unsigned k = 0; k < K; ++k) {
                _Float16 x, y;
                memcpy(&x, a + i * K + k, 2);
                memcpy(&y, b + k * N + j, 2);
                ref += (float)x * (float)y;
            }
            matches += bits(ref) == c[i * N + j];
        }
    printf("FP16 via HMX U8xS8 %dx%d by %dx%d calls=%llu match=%u/%d\n", M, K, K, N,
           (unsigned long long)calls, matches, M * N);
    if (matches != M * N)
        return 1;

    // The first tile would overflow in half precision. Later tiles cancel
    // that product and add one minimum subnormal.
    memset(a, 0, sizeof(a));
    memset(b, 0, sizeof(b));
    a[0] = a[32] = b[0] = bits(65504);
    b[32] = bits(-65504);
    a[64] = 1;
    b[64] = bits(1);
    rc = muyu_hmx_gemm_f16_split("./libmuyu_vector.so", 1, 1, K, a, K, b, K, c, 1, &calls);
    printf("cross-tile cancellation rc=%d calls=%llu result=%04x\n", rc, (unsigned long long)calls,
           c[0]);
    if (rc || calls != 3 || c[0] != 1)
        return 1;

    // Force a session boundary in the middle of K. Disjoint nonzero
    // entries exercise every digit plane, and the paired terms cancel
    // across the boundary. A premature half conversion loses the residual.
    enum { DEPTH = 513 * 32 };
    static uint16_t deep_a[DEPTH], deep_b[DEPTH];
    for (unsigned t = 0; t < DEPTH; t += 32) {
        for (unsigned i = 0; i < 5; ++i)
            deep_a[t + i] = (uint16_t)((1 + 7 * i) << 10) | 1023;
        for (unsigned i = 0; i < 6; ++i)
            deep_b[t + 8 + i] = (uint16_t)((1 + 5 * i) << 10) | 1023;
    }
    deep_a[16] = deep_b[16] = deep_a[DEPTH - 1] = bits(65504);
    deep_b[DEPTH - 1] = bits(-65504);
    deep_a[17] = 1;
    deep_b[17] = bits(1);
    rc = muyu_hmx_gemm_f16_split("./libmuyu_vector.so", 1, 1, DEPTH, deep_a, DEPTH, deep_b, DEPTH, c, 1, &calls);
    printf("multi-session cancellation rc=%d calls=%llu result=%04x\n", rc, (unsigned long long)calls,
           c[0]);
    return rc || calls != 513 || c[0] != 1;
}
