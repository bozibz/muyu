// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "muyu_npu_graph.h"
#include "muyu_compute.h"
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <time.h>

static uint16_t bits(_Float16 f) {
    uint16_t v;
    memcpy(&v, &f, 2);
    return v;
}

static float value(uint16_t bits) {
    _Float16 v;
    memcpy(&v, &bits, 2);
    return v;
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static MuyuNpuGraphOp gemm(uint16_t a, uint16_t b, uint16_t bias, uint16_t c, unsigned m, unsigned n,
                           unsigned k) {
    return (MuyuNpuGraphOp){.opcode = MUYU_NPU_GOP_GEMM_F16,
                            .flags = MUYU_NPU_OP_FLAG_REQUIRE_HMX | MUYU_NPU_OP_FLAG_HAS_BIAS,
                            .n_inputs = 3,
                            .in = {a, b, bias, MUYU_NPU_GRAPH_UNUSED_TID},
                            .out = c,
                            .params = {m, n, k}};
}

int main(void) {
    const char *module = "./libmuyu_vector.so";
    enum { M = 19, K = 35, H = 41, N = 13 };
    uint16_t input[M * K], w1[H * K], b1[H], hidden[M * H], w2[H * N], b2[N], output[M * N];
    MuyuNpuBinding buffers[] = {{input, sizeof(input)},   {w1, sizeof(w1)}, {b1, sizeof(b1)},
                                {hidden, sizeof(hidden)}, {w2, sizeof(w2)}, {b2, sizeof(b2)},
                                {output, sizeof(output)}};
    MuyuNpuGraphTensor t[7] = {0};
    unsigned dims[][2] = {{M, K}, {H, K}, {1, H}, {M, H}, {H, N}, {1, N}, {M, N}};
    for (unsigned i = 0; i < 7; ++i) {
        t[i].dtype = MUYU_NPU_DTYPE_FP16;
        t[i].ext_idx = i;
        t[i].byte_size = buffers[i].bytes;
        t[i].dims[0] = dims[i][0];
        t[i].dims[1] = dims[i][1];
    }
    MuyuNpuGraphHdr header = {
        .magic = MUYU_NPU_GRAPH_MAGIC, .version = MUYU_NPU_GRAPH_VERSION, .n_tensors = 7, .n_ops = 2};
    MuyuNpuGraphOp ops[] = {gemm(0, 1, 2, 3, M, H, K), gemm(3, 4, 5, 6, M, N, H)};
    ops[0].flags |= MUYU_NPU_OP_FLAG_TRANSB;
    ops[0].act = MUYU_NPU_ACT_RELU;
    for (unsigned i = 0; i < M * K; ++i)
        input[i] = bits(((int)(i * 79 % 31) - 15) / 16.f);
    for (unsigned i = 0; i < H * K; ++i)
        w1[i] = bits(((int)(i * 11 % 17) - 8) / 8.f);
    for (unsigned i = 0; i < H; ++i)
        b1[i] = bits(((int)(i % 11) - 5) / 8.f);
    for (unsigned i = 0; i < H * N; ++i)
        w2[i] = bits(((int)(i * 7 % 23) - 11) / 16.f);
    for (unsigned i = 0; i < N; ++i)
        b2[i] = bits(((int)i - 7) / 8.f);
    memset(hidden, 0xa5, sizeof(hidden));
    memset(output, 0xa5, sizeof(output));
    MuyuNpuExecution stats;
    int rc = muyu_npu_execute_graph(module, &header, t, 7, ops, 2, buffers, 7, &stats);
    printf("network rc=%d ops=%u sessions=%u calls=%llu\n", rc, stats.completed_ops, stats.sessions,
           (unsigned long long)stats.hmx_calls);
    if (rc || stats.completed_ops != 2 || stats.sessions != 1 || !stats.hmx_calls)
        return 1;
    unsigned correct = 0;
    uint16_t ref[M * H];
    for (unsigned i = 0; i < M; ++i) {
        for (unsigned j = 0; j < H; ++j) {
            float sum = value(b1[j]);
            for (unsigned k = 0; k < K; ++k)
                sum += value(input[i * K + k]) * value(w1[j * K + k]);
            ref[i * H + j] = bits(sum > 0 ? sum : 0);
            correct += ref[i * H + j] == hidden[i * H + j];
        }
        for (unsigned j = 0; j < N; ++j) {
            float sum = value(b2[j]);
            for (unsigned k = 0; k < H; ++k)
                sum += value(ref[i * H + k]) * value(w2[k * N + j]);
            correct += output[i * N + j] == bits(sum);
        }
    }
    printf("two-layer FP16 transpose + bias + ReLU match=%u/%u\n", correct, M * (H + N));
    if (correct != M * (H + N))
        return 1;

    // Overflow the first layer and require the second to reject nonfinite
    // inputs. Even the successfully completed hidden layer must stay private.
    for (unsigned i = 0; i < M * K; ++i)
        input[i] = bits(65504);
    for (unsigned i = 0; i < H * K; ++i)
        w1[i] = bits(65504);
    memset(hidden, 0xa5, sizeof(hidden));
    memset(output, 0x5a, sizeof(output));
    rc = muyu_npu_execute_graph(module, &header, t, 7, ops, 2, buffers, 7, &stats);
    if (rc != -EDOM || stats.completed_ops != 1 || stats.sessions != 1 || !stats.hmx_calls)
        return 1;
    for (unsigned i = 0; i < M * H; ++i)
        if (hidden[i] != 0xa5a5)
            return 1;
    for (unsigned i = 0; i < M * N; ++i)
        if (output[i] != 0x5a5a)
            return 1;
    printf("overflow in hidden layer rejected, all caller buffers unchanged\n");

    enum { D = 64, R = 6 };
    int8_t a[D * D], b[D * D];
    int32_t results[R][D * D], single[D * D];
    MuyuNpuBinding bind[R + 2] = {{a, sizeof(a)}, {b, sizeof(b)}};
    MuyuNpuGraphTensor desc[R + 2] = {0};
    MuyuNpuGraphOp batch[R];
    for (unsigned i = 0; i < D * D; ++i) {
        a[i] = (int)(i * 13 % 253) - 126;
        b[i] = (int)(i * 23 % 251) - 125;
    }
    for (unsigned i = 0; i < R + 2; ++i) {
        if (i >= 2) {
            bind[i] = (MuyuNpuBinding){results[i - 2], sizeof(single)};
            batch[i - 2] =
                (MuyuNpuGraphOp){.opcode = MUYU_NPU_GOP_GEMM_W8A8,
                                 .n_inputs = 2,
                                 .in = {0, 1, MUYU_NPU_GRAPH_UNUSED_TID, MUYU_NPU_GRAPH_UNUSED_TID},
                                 .out = i,
                                 .params = {D, D, D}};
        }
        desc[i] = (MuyuNpuGraphTensor){.ext_idx = i,
                                       .dims = {D, D},
                                       .byte_size = bind[i].bytes,
                                       .dtype = i < 2 ? MUYU_NPU_DTYPE_INT8 : MUYU_NPU_DTYPE_INT32};
    }
    header.n_tensors = R + 2;
    header.n_ops = R;
    uint64_t begin = now_ns();
    for (unsigned i = 0; i < R; ++i)
        if (muyu_hmx_gemm_i8(module, D, D, D, a, D * D, b, D * D, single, D * D, NULL))
            return 1;
    uint64_t separate = now_ns() - begin;
    begin = now_ns();
    rc = muyu_npu_execute_graph(module, &header, desc, R + 2, batch, R, bind, R + 2, &stats);
    uint64_t grouped = now_ns() - begin;
    printf("INT8 %u products separate=%.3f ms grouped=%.3f ms rc=%d sessions=%u calls=%llu\n", R,
           separate / 1e6, grouped / 1e6, rc, stats.sessions, (unsigned long long)stats.hmx_calls);
    if (rc || stats.completed_ops != R || stats.sessions != 1 || stats.hmx_calls != 4 * R)
        return 1;
    for (unsigned i = 0; i < R; ++i)
        if (memcmp(single, results[i], sizeof(single)))
            return 1;
    // Resume within a dot, then consume its result as the bias of a
    // second signed product. The last partial tile has just one element.
    enum { Depth = 512 * 32 + 1 };
    int8_t lhs[Depth], rhs[Depth];
    memset(lhs, -2, sizeof(lhs));
    memset(rhs, 3, sizeof(rhs));
    int32_t partial = 42, final = 42;
    MuyuNpuBinding chain[] = {
        {lhs, sizeof(lhs)}, {rhs, sizeof(rhs)}, {&partial, sizeof(partial)}, {&final, sizeof(final)}};
    MuyuNpuGraphTensor td[] = {
        {.ext_idx = 0, .dims = {1, Depth}, .dtype = MUYU_NPU_DTYPE_INT8, .byte_size = Depth},
        {.ext_idx = 1, .dims = {1, Depth}, .dtype = MUYU_NPU_DTYPE_INT8, .byte_size = Depth},
        {.ext_idx = 2, .dims = {1, 1}, .dtype = MUYU_NPU_DTYPE_INT32, .byte_size = 4},
        {.ext_idx = 3, .dims = {1, 1}, .dtype = MUYU_NPU_DTYPE_INT32, .byte_size = 4}};
    MuyuNpuGraphOp steps[2] = {batch[0], batch[1]};
    for (unsigned i = 0; i < 2; ++i) {
        steps[i].flags = MUYU_NPU_OP_FLAG_TRANSB;
        steps[i].params[0] = steps[i].params[1] = 1;
        steps[i].params[2] = Depth;
    }
    steps[1].flags |= MUYU_NPU_OP_FLAG_HAS_BIAS;
    steps[1].in[2] = 2;
    steps[1].n_inputs = 3;
    header.n_tensors = 4;
    header.n_ops = 2;
    rc = muyu_npu_execute_graph(module, &header, td, 4, steps, 2, chain, 4, &stats);
    printf("INT8 resumed graph rc=%d sessions=%u calls=%llu values=%d,%d\n", rc, stats.sessions,
           (unsigned long long)stats.hmx_calls, partial, final);
    if (rc || stats.completed_ops != 2 || stats.sessions != 3 || stats.hmx_calls != 1026 ||
        partial != -6 * Depth || final != -12 * Depth)
        return 1;
    return 0;
}
