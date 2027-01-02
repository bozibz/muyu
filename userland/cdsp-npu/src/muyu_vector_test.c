// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "muyu_compute_internal.h"
#include "hmx_split.h"
#include <stdio.h>

static int check_hmx_int(muyu_cdsp_session_t *session, uint32_t handle, unsigned seed) {
    uint8_t a[2048], c[6144] = {0};
    int8_t b[1024];
    for (unsigned i = 0; i < 64; i++)
        for (unsigned j = 0; j < 32; j++) {
            a[index8(i, j)] = (i * 17 + j * seed + i * j) % 251;
            if (i < 32)
                b[index8(i, j)] = (int)((i * seed + j * 11 + i * j) % 23) - 11;
        }
    if (seed == 4) {
        memset(a, 255, sizeof(a));
        for (unsigned i = 0; i < 32; ++i)
            for (unsigned j = 0; j < 32; ++j)
                b[index8(i, j)] = j % 2 ? 127 : -128;
    }
    MatrixContext ctx = {session, handle};
    if (hmx_dot(&ctx, a, b, c))
        return 1;
    unsigned match = 0;
    for (unsigned i = 0; i < 64; i++)
        for (unsigned j = 0; j < 32; j++) {
            int dot = 0;
            for (unsigned k = 0; k < 32; k++)
                dot += a[index8(i, k)] * b[index8(k, j)];
            match += unpack_dot(c, index8(i, j)) == dot;
        }
    printf("HMX U8xS8 full dot seed=%u match=%u/2048\n", seed, match);
    return match != 2048;
}

static int check_matrix(muyu_cdsp_session_t *session, uint32_t handle, unsigned split) {
    _Float16 a[1024], b[1024], c[1024] = {0};
    for (unsigned i = 0; i < 32; i++)
        for (unsigned j = 0; j < 32; j++) {
            a[index32(i, j)] = (int)((i * 7 + j * 3 + i * j) % 7) - 3;
            b[index32(i, j)] = (int)((j * 5 + i * 7 + i * j) % 9) - 4;
        }
    if (split == 2) {
        for (unsigned i = 0; i < 1024; ++i) {
            a[i] = ((int)((i * 31 + 13) % 1021) - 510) / 128.0f;
            b[i] = ((int)((i * 71 + 19) % 1013) - 506) / 256.0f;
        }
    }
    if (split == 3) {
        // One product per output keeps the float oracle exact at both extremes.
        memset(a, 0, sizeof(a));
        for (unsigned i = 0; i < 32; i++) {
            uint16_t x = i == 31 ? 1 : (i << 10) | 1023 | ((i & 1) << 15);
            memcpy(&a[index32(i, i)], &x, 2);
            for (unsigned j = 0; j < 32; j++) {
                uint16_t y = j == 31 ? 0x3c00 : (j << 10) | 1023 | ((j & 1) << 15);
                memcpy(&b[index32(i, j)], &y, 2);
            }
        }
    }
    unsigned calls = 0;
    int rc;
    muyu_cdsp_invoke_result_t res = {0};
    if (split) {
        MatrixContext ctx = {session, handle};
        rc = split_half_tile(a, b, c, hmx_dot, &ctx, &calls);
        if (!calls || (split == 3 && calls != 30))
            return 1;
    } else {
        muyu_cdsp_arg_t args[3] = {
            {.ptr = a, .len = sizeof(a)}, {.ptr = b, .len = sizeof(b)}, {.ptr = c, .len = sizeof(c)}};
        rc = muyu_cdsp_invoke(session, handle, MUYU_RPC_SCALARS_MAKE(3, 2, 1), args, 3000, &res);
        calls = 1;
    }
    unsigned match = 0, nonzero = 0;
    for (unsigned i = 0; i < 32; i++)
        for (unsigned j = 0; j < 32; j++) {
            nonzero += c[index32(i, j)] != 0;
            float expect = 0;
            for (unsigned k = 0; k < 32; k++)
                expect += (float)a[index32(i, k)] * (float)b[index32(k, j)];
            _Float16 rounded = (_Float16)expect;
            if (!memcmp(&c[index32(i, j)], &rounded, sizeof(rounded)))
                match++;
        }
    printf("HMX FP16 %s calls=%u rc=%d status=%d dsp=%d match=%u/1024 nonzero=%u first=%g\n",
           split ? "via U8xS8" : "native", calls, rc, res.status, res.dsp_ret, match, nonzero,
           (double)c[0]);
    return rc || res.status || res.dsp_ret || match != 1024;
}

static int check_hvx_matrix(muyu_cdsp_session_t *session, uint32_t handle, unsigned seed) {
    uint32_t a[1024], b[1024], c[1024] = {0};
    for (unsigned i = 0; i < 1024; i++) {
        seed = seed * 1664525u + 1013904223u;
        a[i] = (seed >> 24) - 128u;
        seed = seed * 1664525u + 1013904223u;
        b[i] = (seed >> 24) - 128u;
    }
    muyu_cdsp_arg_t args[3] = {
        {.ptr = a, .len = sizeof(a)}, {.ptr = b, .len = sizeof(b)}, {.ptr = c, .len = sizeof(c)}};
    muyu_cdsp_invoke_result_t res = {0};
    int rc = muyu_cdsp_invoke(session, handle, MUYU_RPC_SCALARS_MAKE(4, 2, 1), args, 3000, &res);
    unsigned match = 0;
    for (unsigned i = 0; i < 32; i++)
        for (unsigned j = 0; j < 32; j++) {
            uint32_t expect = 0;
            for (unsigned k = 0; k < 32; k++)
                expect += a[i * 32 + k] * b[k * 32 + j];
            if (c[i * 32 + j] == expect)
                match++;
        }
    printf("HVX i32 32x32 rc=%d status=%d dsp=%d match=%u/1024 first=%08x\n", rc, res.status,
           res.dsp_ret, match, c[0]);
    return rc || res.status || res.dsp_ret || match != 1024;
}

static int check_hvx_half(MatrixContext *ctx, unsigned sample) {
    _Float16 a[1024], b[2048], c[2048] = {0};
    for (unsigned i = 0; i < 1024; ++i)
        a[i] = sample == 1 ? 1 : ((int)((i * 31 + 7) % 109) - 54) / 16.0f;
    for (unsigned i = 0; i < 2048; ++i)
        b[i] = sample == 1 ? 1 : ((int)((i * 43 + 11) % 103) - 51) / 32.0f;
    muyu_cdsp_arg_t args[3] = {
        {.ptr = a, .len = sizeof(a)}, {.ptr = b, .len = sizeof(b)}, {.ptr = c, .len = sizeof(c)}};
    muyu_cdsp_invoke_result_t res = {0};
    int rc =
        muyu_cdsp_invoke(ctx->session, ctx->handle, MUYU_RPC_SCALARS_MAKE(7, 2, 1), args, 3000, &res);
    unsigned exact = 0, ties = 0;
    float max_error = 0;
    for (unsigned i = 0; i < 32; ++i)
        for (unsigned j = 0; j < 64; ++j) {
            float sum = 0;
            for (unsigned k = 0; k < 32; ++k)
                sum += (float)a[i * 32 + k] * (float)b[k * 64 + j];
            float got = c[i * 64 + j];
            float rounded = (_Float16)sum;
            float error = __builtin_fabsf(got - sum);
            if (error > max_error)
                max_error = error;
            if (got == rounded)
                ++exact;
            else if (error == __builtin_fabsf(rounded - sum))
                ++ties;
        }
    printf(
        "HVX FP16/QF32 sample=%u rc=%d status=%d dsp=%d exact=%u/2048 alternate_ties=%u max_error=%g\n",
        sample, rc, res.status, res.dsp_ret, exact, ties, (double)max_error);
    return rc || res.status || res.dsp_ret || exact + ties != 2048;
}

static int run_checks(MatrixContext *ctx, void *opaque) {
    const char *mode = opaque;
    muyu_cdsp_session_t *session = ctx->session;
    uint32_t h = ctx->handle;
    muyu_cdsp_invoke_result_t res = {0};
    int rc;
    uint32_t x[32], y[32], z[32] = {0};
    for (unsigned i = 0; i < 32; i++) {
        x[i] = 13 * i + 7;
        y[i] = 99 + i * i;
    }
    muyu_cdsp_arg_t args[3] = {{.ptr = x, .len = 128}, {.ptr = y, .len = 128}, {.ptr = z, .len = 128}};
    rc = muyu_cdsp_invoke(session, h, MUYU_RPC_SCALARS_MAKE(2, 2, 1), args, 3000, &res);
    unsigned match = 0;
    for (unsigned i = 0; i < 32; i++)
        match += z[i] == x[i] + y[i];
    printf("HVX rc=%d status=%d dsp=%x match=%u/32\n", rc, res.status, res.dsp_ret, match);
    if (match != 32 || res.status || res.dsp_ret)
        rc = 1;
    for (unsigned seed = 1; seed <= 3 && !rc; seed++)
        rc = check_hvx_matrix(session, h, seed);
    if (!rc && mode && !strcmp(mode, "--hvx-fp16")) {
        for (unsigned sample = 1; sample <= 2; ++sample)
            rc |= check_hvx_half(ctx, sample);
    } else if (!rc && mode) {
        for (unsigned seed = 1; seed <= 4 && !rc; seed++)
            rc = check_hmx_int(session, h, seed);
        if (!strcmp(mode, "--hmx-split"))
            for (unsigned sample = 1; sample <= 3 && !rc; ++sample)
                rc = check_matrix(session, h, sample);
        if (!strcmp(mode, "--hmx"))
            rc |= check_matrix(session, h, 0);
    }
    return rc;
}

int main(int argc, char **argv) {
    if (argc > 2 || (argc == 2 && strcmp(argv[1], "--hmx") && strcmp(argv[1], "--hmx-int") &&
                     strcmp(argv[1], "--hmx-split") && strcmp(argv[1], "--hvx-fp16")))
        return 2;
    return muyu_with_module(MODULE, run_checks, argc == 2 ? argv[1] : NULL, 1);
}
