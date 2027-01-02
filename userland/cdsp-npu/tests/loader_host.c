// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#define muyu_cdsp_invoke mock_power_invoke
#include "../src/muyu_compute.c"
#undef muyu_cdsp_invoke

typedef uint32_t u32;
#include "../dsp/matrix_power.h"

#include "model_tile.h"
static int power_calls, power_fail, rpc_fail;
static HmxMappedPlanes mapped_mock, mapped_second, mapped_third;
static unsigned largest_request;

int HAP_power_set(void *client, void *args) {
    u32 *request = args;
    assert(client == &power_client && request[0] == 13 && !request[1] && request[2] == (u32)!powered);
    ++power_calls;
    return power_fail;
}

int mock_power_invoke(muyu_cdsp_session_t *session, uint32_t handle, uint32_t sc,
                      const muyu_cdsp_arg_t *args, uint32_t timeout, muyu_cdsp_invoke_result_t *res) {
    assert(!session && handle == 123);
    if (sc == MUYU_RPC_SCALARS_MAKE(11, 2, 1)) {
        unsigned count = args[0].len / 2048;
        assert(count && count <= HmxMappedLimit && timeout == 3000);
        assert(args[0].len == count*2048 && args[1].len == count*1024 && args[2].len == count*6144);
        assert(args[0].buf_id >= 45 && args[0].buf_id <= 47);
        HmxMappedPlanes *bank = args[0].buf_id == 45 ? &mapped_mock : args[0].buf_id == 46 ? &mapped_second : &mapped_third;
        for (unsigned i = 0; i < 3; ++i)
            assert(args[i].buf_id == args[0].buf_id && !args[i].ptr);
        assert(args[0].offset == 0 && args[1].offset == sizeof(mapped_mock.left) &&
               args[2].offset == sizeof(mapped_mock.left) + sizeof(mapped_mock.right));
        if (rpc_fail) return -EIO;
        if (count > largest_request) largest_request = count;
        res->dsp_ret = matrix_power(1);
        for (unsigned i = 0; i < count; ++i)
            model_tile(NULL, bank->left[i], bank->right[i], bank->output[i]);
    } else if (sc == MUYU_RPC_SCALARS_MAKE(10, 2, 1)) {
        unsigned count = args[0].len/2048;
        assert(count >= 2 && count <= HmxGroupLimit && timeout == 3000);
        assert(args[0].len == count*2048 && args[1].len == count*1024 && args[2].len == count*6144);
        if (rpc_fail) return -EIO;
        res->dsp_ret = matrix_power(1);
        for (unsigned i=0; i<count; ++i)
            model_tile(NULL, (uint8_t *)args[0].ptr+i*2048, (int8_t *)args[1].ptr+i*1024,
                       (uint8_t *)args[2].ptr+i*6144);
    } else if (sc == MUYU_RPC_SCALARS_MAKE(8, 2, 1)) {
        assert(args && timeout == 3000 && args[0].len == 2048 && args[1].len == 1024 && args[2].len == 6144);
        res->dsp_ret = matrix_power(1);
        model_tile(NULL, args[0].ptr, args[1].ptr, args[2].ptr);
    } else {
        assert(sc == MUYU_RPC_SCALARS_MAKE(9, 0, 0) && !args && timeout == 1500);
        if (rpc_fail) return -EIO;
        res->dsp_ret = matrix_power(0);
    }
    return 0;
}

static void test_power(void) {
    MuyuNpuBatch b = {.ctx.handle = 123};
    uint8_t left[2048] = {}, result[6144];
    int8_t right[1024] = {};
    assert(!release_power(&b) && !power_calls);
    power_fail = 1;
    assert(batch_dot(&b, left, right, result) && !powered && b.power_requested);
    assert(!release_power(&b) && power_calls == 1);
    power_fail = 0;
    for (unsigned i = 0; i < 512; ++i)
        assert(!batch_dot(&b, left, right, result));
    assert(powered && power_calls == 2 && b.power_requested);
    rpc_fail = 1;
    assert(release_power(&b) == -EIO && b.power_requested && powered);
    rpc_fail = 0;
    power_fail = 1;
    assert(release_power(&b) == -EIO && b.power_requested && powered);
    power_fail = 0;
    assert(!release_power(&b) && !b.power_requested && !powered);
    assert(!release_power(&b) && power_calls == 4);
    puts("[PASS] batch HMX power lifetime, vote failure, transport failure and release retry");
}

static void start_mock_pipeline(MuyuNpuBatch *batch) {
    muyu_cdsp_buf_t banks[] = {{.buf_id=45, .cpu_ptr=&mapped_mock},
                               {.buf_id=46, .cpu_ptr=&mapped_second},
                               {.buf_id=47, .cpu_ptr=&mapped_third}};
    assert(!start_pipeline(batch, banks));
}

static void test_grouped_products(bool pipeline) {
    // Submit a full bank before injecting a failure in the second column block.
    enum { M=67, N=37, K=2113 };
    uint16_t a[M*K], b[N*K], reference[M*N], output[M*N];
    for (unsigned i=0; i<M*K; ++i)
        a[i] = i%11 == 0 ? 0x8401 : i%7 ? 0x3c00 : 0xb801;
    for (unsigned i=0; i<N*K; ++i)
        b[i] = i%13 == 0 ? 0x3001 : i%3 ? 0xbc00 : 0x3800;
    Gemm init = {.a=a, .b=b, .m=M, .n=N, .k=K, .trans_b=true};
    Gemm single = init;
    single.out = reference;
    assert(!run_tiles(&single, model_tile, NULL, 4096) && single.row == M);
    MuyuNpuBatch batch = {.ctx.handle=123, .group.submit=batch_products};
    if (pipeline) {
        assert(invoke_mapped(&batch, 45, HmxMappedLimit + 1) == -EINVAL);
        assert(invoke_mapped(&batch, 0, 1) == -EINVAL);
        start_mock_pipeline(&batch);
    }
    for (unsigned budget=1; budget<=128; budget*=2) {
        Gemm g = init;
        g.group = &batch.group;
        g.out = output;
        memset(output, 0xaa, sizeof(output));
        uint64_t before = muyu_npu_batch_rpcs();
        while (g.row < M) {
            assert(!run_tiles(&g, batch_dot, &batch, budget));
            assert(!batch.group.count && (!pipeline || batch.pipe->submitted == batch.pipe->merged));
        }
        assert(!memcmp(reference,output,sizeof(output)) && g.calls == single.calls);
        assert(muyu_npu_batch_rpcs() - before < g.calls);
    }
    if (pipeline) {
        // Fail the packer after earlier banks have already been submitted.
        Gemm failed = init;
        failed.out = output;
        failed.group = &batch.group;
        uint16_t saved = b[32*K];
        b[32*K] = 0x7c00;
        unsigned start = batch.pipe->submitted;
        assert(run_tiles(&failed, batch_dot, &batch, 4096));
        assert(batch.pipe->submitted > start && batch.pipe->submitted == batch.pipe->merged);
        b[32*K] = saved;

        // The merge callback fails while the producer can be ahead of it.
        uint16_t bias[N] = {0x7c00};
        failed = init;
        failed.out = output;
        failed.group = &batch.group;
        failed.bias = bias;
        assert(run_tiles(&failed, batch_dot, &batch, 4096) == -EDOM);
        assert(batch.pipe->submitted == batch.pipe->merged);
        stop_pipeline(&batch);
        start_mock_pipeline(&batch);
    }
    Gemm g = init;
    g.out = output;
    g.group = &batch.group;
    memset(output, 0xaa, sizeof(output));
    rpc_fail = 1;
    assert(run_tiles(&g, batch_dot, &batch, 512) && !batch.group.count);
    rpc_fail = 0;
    for (unsigned i=0; i<M*N; ++i) assert(output[i] == 0xaaaa);
    stop_pipeline(&batch);
    assert(!release_power(&batch));
    if (pipeline) assert(largest_request == HmxMappedLimit);
    printf("[PASS] %s RPC groups, digit corrections, tails, lease resume and failure\n",
           pipeline ? "pipelined" : "inline");
}

#if defined(__ARM_NEON)
static void test_merge_ranges(void) {
    static const unsigned shifts[] = {0, 32, 33, 65, 66, 78};
    static HmxSlice slices[HmxMappedLimit];
    static __int128 reference[2048], result[2048];
    uint8_t (*output)[6144] = mapped_mock.output;
    for (unsigned mode = 0; mode < 3; ++mode) {
        for (unsigned j = 0; j < 2048; ++j)
            reference[j] = result[j] = (__int128)j << 82;
        for (unsigned i = 0; i < HmxMappedLimit; ++i) {
            HmxSlice *s = &slices[i];
            unsigned shift = shifts[i % 6];
            s->rows = mode == 0 ? 64 : mode == 1 ? 53 : 31;
            s->cols = 32 - mode;
            s->sign_rows = mode == 2;
            s->centered = mode == 1 && i % 2;
            s->nx = s->ny = 1;
            s->xs[0] = shift / 2;
            s->ys[0] = shift - shift / 2;
            for (unsigned j = 0; j < 32; ++j)
                s->correction[0][j] = ((int)j - 16) * 32768;
            for (unsigned j = 0; j < 6144; ++j)
                output[i][j] = (uint8_t)(i * 19 + j * 73 + j / 257);
            merge_slice(s, output[i], reference);
        }
        assert(merge_column_digits(slices, output, HmxMappedLimit, result));
        assert(!memcmp(result, reference, sizeof(reference)));
    }
    // Largest radix shift, negative correction and a full bank of products.
    // The offset alone can exceed int32. Neighboring columns use opposite signs.
    memset(reference, 0, sizeof(reference));
    memset(result, 0, sizeof(result));
    for (unsigned i = 0; i < HmxMappedLimit; ++i) {
        HmxSlice *s = &slices[i];
        s->rows = 64;
        s->cols = 32;
        s->sign_rows = false;
        s->centered = true;
        // Reusing a 32-bit span for the entire bank would overflow int64.
        memset(output[i], 0, 4096);
        memset(output[i] + 4096, 0x80, 2048);
        s->xs[0] = i ? 32 : 0;
        s->ys[0] = 0;
        for (unsigned j = 0; j < 32; ++j)
            s->correction[0][j] = j % 2 ? -128 * 128 * 32 : 128 * 127 * 32;
        merge_slice(s, output[i], reference);
    }
    assert(merge_column_digits(slices, output, HmxMappedLimit, result));
    assert(!memcmp(result, reference, sizeof(reference)));
    slices[1].sign_rows = true;
    assert(!merge_column_digits(slices, output, HmxMappedLimit, result));
    assert(!memcmp(result, reference, sizeof(reference)));
    for (unsigned cols = 4; cols <= 16; cols += 2) {
        for (unsigned mode = 0; mode < 3; ++mode) {
            unsigned rows = mode == 0 ? 64 : mode == 1 ? 53 : 31;
            if (rows * cols < 256) continue;
            memset(result, 0, sizeof(result));
            memset(reference, 0, sizeof(reference));
            for (unsigned i = 0; i < HmxMappedLimit; ++i) {
                HmxSlice *s = &slices[i];
                s->rows = rows;
                s->cols = cols;
                s->ny = i % 3 ? (cols == 4 ? 6 : 32 / cols) : 1;
                s->sign_rows = mode == 2;
                s->centered = mode == 1 && i % 2;
                s->xs[0] = (i * 13) % 40;
                for (unsigned v = 0; v < s->ny; ++v) {
                    s->ys[v] = (v * 7 + i) % 40;
                    for (unsigned j = 0; j < cols; ++j)
                        s->correction[v][j] = ((int)j - 8 + (int)v) * 32768;
                }
                merge_slice(s, output[i], reference);
            }
            assert(merge_column_digits(slices, output, HmxMappedLimit, result));
            assert(!memcmp(result, reference, sizeof(result)));
        }
    }
    for (unsigned i = 0; i < HmxMappedLimit; ++i) slices[i].cols = 15;
    assert(!merge_column_digits(slices, output, HmxMappedLimit, result));
    assert(!memcmp(result, reference, sizeof(result)));
    puts("[PASS] packed column digits, mixed shifts, sign rows and odd-width fallback");
    puts("[PASS] NEON shift ranges, tails, centered and signed rows match exact scalar sums");
}

static void test_scan_digits(void) {
    for (unsigned bits = 0; bits <= UINT16_MAX; ++bits) {
        uint16_t lanes[8] = {0x8000};
        lanes[bits % 8] = (uint16_t)bits;
        _Float16 src[8];
        memcpy(src, lanes, sizeof(src));
        uint64_t expected = 0, actual = 0;
        bool negative = false;
        int rc = half_units((uint16_t)bits, &expected);
        assert(scan_digits(src, 8, &actual, &negative) == rc);
        assert(finite_array(lanes, 8) == !rc);
        if (!rc) {
            assert(actual == expected);
            assert(negative == (expected != 0 && (bits >> 15)));
        }
    }
    puts("[PASS] NEON occupied bits, negative zero and nonfinite rejection for all binary16 encodings");
}

static void test_half_gather(void) {
    uint16_t x[67*37], y[39*37];
    for (unsigned i = 0; i < 67*37; ++i) x[i] = i * 73;
    for (unsigned i = 0; i < 39*37; ++i) y[i] = i * 311;
    Gemm g = {.a=x, .b=y, .trans_b=true, .row=3, .col=7, .depth=5, .k=37};
    for (unsigned t = 0; t < 5; ++t) {
        unsigned rows = t == 1 ? 42 : t == 2 ? 63 : 64;
        unsigned cols = t == 1 ? 20 : t == 3 ? 31 : 32;
        unsigned depth = t == 4 ? 29 : 32;
        _Float16 a[2048] = {0}, b[1024] = {0};
        gather_half_tile(&g, rows, cols, depth, a, b);
        for (unsigned i = 0; i < 64; ++i)
            for (unsigned k = 0; k < 32; ++k) {
                uint16_t value;
                memcpy(&value, a + index32(i,k), 2);
                assert(value == (i < rows && k < depth ? x[(i+3)*37+k+5] : 0));
                if (i < 32) {
                    memcpy(&value, b + index32(k,i), 2);
                    assert(value == (i < cols && k < depth ? y[(i+7)*37+k+5] : 0));
                }
            }
    }
    puts("[PASS] paired-row tile gathering, unaligned strides, offsets and tails");
}

static void test_activation_reuse(void) {
    enum { M=163, N=73, K=37 };
    uint16_t a[M*K], b[N*K], actual[M*N], expected[M*N];
    MuyuNpuBatch batch = {.ctx.handle=123};
    start_mock_pipeline(&batch);
    for (unsigned i=0; i<M*K; ++i)
        a[i] = i < 64*K ? 0x3400 : i%3 ? 0xbc01 : 0x3800;
    // An empty first column must not mark uninitialized digits ready.
    for (unsigned i=0; i<N*K; ++i)
        b[i] = i < 32*K ? 0 : i%5 ? 0x3001 : 0xb400;
    Gemm ref = {.a=a,.b=b,.m=M,.n=N,.k=K,.trans_b=true,.out=expected};
    Gemm g = ref;
    assert(!run_tiles(&ref,model_tile,NULL,4096) && ref.row==M);
    g.group=&batch.group;
    g.out=actual;
    assert(!run_tiles(&g,batch_dot,&batch,4096) && g.row==M);
    assert(!memcmp(expected,actual,sizeof(actual)));
    // Force suspension after packing the first K block. A later slice
    // must read the changed activation again in the next column block.
    b[0]=0x3800;
    g=(Gemm){.a=a,.b=b,.m=M,.n=N,.k=K,.trans_b=true,.out=actual,.group=&batch.group};
    HmxActivationTile inputs[2]={0};
    assert(!run_dense_tiles(&g,batch_dot,&batch,1,NULL,inputs,2) && g.depth==32);
    assert(inputs[0].ready && !inputs[1].ready);
    a[0]=0x7c00;
    assert(run_tiles(&g,batch_dot,&batch,4096));
    assert(batch.pipe->submitted==batch.pipe->merged);
    stop_pipeline(&batch);
    assert(!release_power(&batch));
    puts("[PASS] activation reuse, empty columns, signed tails and slice invalidation");
}

static void test_weight_reuse(void) {
    enum { M=169, K=71, N=40 };
    uint16_t a[M*K], b[N*K], expected[M*N], actual[M*N];
    // Start with unsigned activations, then require corrections for the
    // very same weights. The final 41 rows and eight columns are partial.
    for (unsigned i=0; i<M*K; ++i)
        a[i] = i < 64*K ? 0x3000 : i%5 ? 0xbc01 : 0x4c00;
    MuyuNpuBatch batch = {.ctx.handle=123};
    start_mock_pipeline(&batch);
    for (unsigned pass=0; pass<2; ++pass) {
        for (unsigned i=0; i<N*K; ++i)
            b[i] = (i+pass)%3 ? 0x3001 : 0xb400;
        Gemm ref = {.a=a, .b=b, .m=M, .n=N, .k=K, .trans_b=true, .out=expected};
        Gemm g = ref;
        assert(!run_tiles(&ref, model_tile, NULL, 4096) && ref.row==M);
        g.out = actual;
        g.group = &batch.group;
        assert(!run_tiles(&g, batch_dot, &batch, 4096) && g.row==M);
        assert(!memcmp(actual,expected,sizeof(actual)));
        // The same storage is repopulated between slices. A stale cache
        // must not conceal an invalid weight after resumption.
        g = (Gemm){.a=a, .b=b, .m=M, .n=N, .k=K, .trans_b=true, .out=actual, .group=&batch.group};
        HmxWeightTile first[6] = {0};
        assert(!run_dense_tiles(&g,batch_dot,&batch,1,first,NULL,3) && g.depth==32);
        assert(first[0].ready);
        b[0] = 0x7c00;
        assert(run_tiles(&g,batch_dot,&batch,4096));
        assert(batch.pipe->submitted==batch.pipe->merged);
    }
    stop_pipeline(&batch);
    assert(!release_power(&batch));
    puts("[PASS] mapped weight reuse, unsigned to centered rows, tail columns and slice invalidation");
}

static void test_balanced_digits(void) {
    unsigned xs[6], count;
    uint64_t limit = 127;
    for (unsigned n = 1; n <= 5; ++n, limit = 256*limit + 127) {
        count = n + 1;
        assert(balanced_shifts(limit, xs, &count) && count == n);
        count = n + 1;
        assert(!balanced_shifts(limit + 2, xs, &count) && count == n+1);
    }
    _Float16 src[1024];
    uint8_t packed[6][1024];
    for (unsigned base = 0; base < 65536; base += 1024) {
        if ((base & 0x7c00) == 0x7c00) continue;
        for (unsigned i = 0; i < 1024; ++i) {
            uint16_t bits = base + i;
            memcpy(src + i, &bits, 2);
        }
        for (unsigned center = 0; center <= 1; ++center) {
            unsigned shifts[] = {0,8,16,24,32,40};
            int correction[6][32] = {0};
            pack_digits(src, 32, (uint8_t *)&packed, 1024, shifts, 6,
                        true, center, center ? NULL : correction, true);
            for (unsigned j = 0; j < 32; ++j) {
                int sums[6] = {0};
                for (unsigned i = 0; i < 32; ++i) {
                    uint16_t bits = base + index32(i,j);
                    uint64_t units;
                    assert(!half_units(bits, &units));
                    int64_t value = 0;
                    for (unsigned d = 0; d < 6; ++d) {
                        int byte = packed[d][index8(i,j)];
                        int digit = center ? byte - 128 : (int8_t)byte;
                        value += (INT64_C(1) << shifts[d]) * digit;
                        sums[d] += 128 * digit;
                    }
                    assert(value == (bits >> 15 ? -(int64_t)units : (int64_t)units));
                }
                if (!center)
                    for (unsigned d = 0; d < 6; ++d) assert(sums[d] == correction[d][j]);
            }
        }
    }
    // Magnitude bits 14, 21 and 28 require three seven-bit digits.
    // Two balanced bytes retain the entire range in both operands.
    uint16_t values[] = {0xbc01, 0x3000, 0x4c00, 0xcc00, 0x3cff, 0xbfff};
    uint16_t a[64*32], b[32*32], reference[64*32], actual[64*32];
    for (unsigned i = 0; i < 64*32; ++i) a[i] = values[i % 6];
    for (unsigned i = 0; i < 32*32; ++i) b[i] = values[(i*5) % 6];
    Gemm single = {.a=a, .b=b, .m=64, .n=32, .k=32, .trans_b=true, .out=reference};
    Gemm mapped = single;
    assert(!run_tiles(&single, model_tile, NULL, 128) && single.calls == 9);
    MuyuNpuBatch batch = {.ctx.handle=123};
    start_mock_pipeline(&batch);
    mapped.group = &batch.group;
    mapped.out = actual;
    assert(!run_tiles(&mapped, batch_dot, &batch, 128) && mapped.calls == 4);
    assert(!memcmp(reference, actual, sizeof(reference)));
    stop_pipeline(&batch);
    assert(!release_power(&batch));
    puts("[PASS] balanced radix-256 endpoints and all finite signed binary16 values");
}

static void test_neon_digit_packing(void) {
    _Float16 src[1024];
    uint8_t packed[6][1024];
    for (unsigned base = 0; base < 65536; base += 1024) {
        if ((base & 0x7c00) == 0x7c00)
            continue;
        for (unsigned i = 0; i < 1024; ++i) {
            uint16_t bits = base + i;
            memcpy(src + i, &bits, 2);
        }
        for (unsigned mode = 0; mode < 3; ++mode) {
            for (unsigned start = 0; start < 40; start += 6) {
                unsigned shifts[6];
                int correction[6][32] = {0};
                for (unsigned d = 0; d < 6; ++d)
                    shifts[d] = start + d;
                pack_digits(src, 32, (uint8_t *)&packed, 1024, shifts, 6,
                            mode != 0, mode == 2, mode == 1 ? correction : NULL, false);
                for (unsigned d = 0; d < 6; ++d)
                    for (unsigned j = 0; j < 32; ++j) {
                        int sum = 0;
                        for (unsigned i = 0; i < 32; ++i) {
                            uint16_t bits = base + index32(i, j);
                            uint64_t units;
                            assert(!half_units(bits, &units));
                            int n = (units >> shifts[d]) & (mode ? 127 : 255);
                            if (mode && bits >> 15) n = -n;
                            if (mode == 2) n += 128;
                            assert(packed[d][index8(i,j)] == (uint8_t)n);
                            sum += n;
                        }
                        if (mode == 1) assert(correction[d][j] == sum * 128);
                    }
            }
        }
    }
    puts("[PASS] NEON digit planes and column corrections for every finite binary16 encoding");
}
#endif

static void test_mapped_boundaries(void) {
    MuyuNpuExecution stats = {.sessions = 9};
    assert(muyu_npu_execute_mapped_batch(NULL, "module", NULL, NULL, 0, NULL, 0,
                                         NULL, 0, &stats) == -EINVAL && !stats.sessions);
    enum { M = 65, N = 97 };
    uint16_t a[M], b[N], bias[N], out[M*N];
    for (unsigned i = 0; i < M; ++i)
        a[i] = i == 64 ? 0x4000 : 0x3c00;
    for (unsigned j = 0; j < N; ++j) {
        b[j] = 0x3c00;
        bias[j] = 0x3c00;
    }
    MuyuNpuBatch batch = {.ctx.handle = 123};
    start_mock_pipeline(&batch);
    for (unsigned empty = 0; empty < 2; ++empty) {
        if (empty)
            memset(b + 64, 0, 32 * sizeof(*b));
        Gemm g = {.a=a, .b=b, .bias=bias, .out=out, .m=M, .n=N, .k=1, .group=&batch.group};
        memset(out, 0xaa, sizeof(out));
        uint64_t before = muyu_npu_batch_rpcs();
        assert(!run_tiles(&g, batch_dot, &batch, 512) && g.row == M && !batch.group.count);
        if (!empty)
            assert(muyu_npu_batch_rpcs() == before + 1);
        for (unsigned i = 0; i < M; ++i)
            for (unsigned j = 0; j < N; ++j)
                assert(out[i*N+j] == (!b[j] ? 0x3c00 : i == 64 ? 0x4200 : 0x4000));
    }
    stop_pipeline(&batch);
    assert(!release_power(&batch));
    puts("[PASS] mapped RPC spans row and column boundaries, bias-only tiles and tails");
}

static int fail_dot(void *context, uint8_t *a, int8_t *b, uint8_t *c) {
    (void)context;
    (void)a;
    (void)b;
    (void)c;
    return -123;
}

static void test_split(void) {
    for (unsigned bits = 0; bits < 65536; ++bits) {
        uint64_t units;
        int rc = half_units(bits, &units);
        if ((bits & 0x7c00) == 0x7c00) {
            assert(rc);
            continue;
        }
        assert(!rc);
        __int128 dot = (__int128)units << 24;
        assert(round_dot(bits & 0x8000 ? -dot : dot) == (bits == 0x8000 ? 0 : bits));
    }
    // Test both sides of every positive binary16 midpoint and its
    // negative reflection, including subnormals and exponent carries.
    for (unsigned bits = 0; bits < 0x7bff; ++bits) {
        uint64_t low, high;
        assert(!half_units(bits, &low) && !half_units(bits + 1, &high));
        __int128 mid = (__int128)(low + high) << 23;
        for (int delta = -1; delta <= 1; ++delta) {
            uint16_t ref = bits + (delta > 0 || (delta == 0 && (bits & 1)));
            assert(round_dot(mid + delta) == ref);
            assert(round_dot(-mid - delta) == (ref | 0x8000));
        }
    }
    for (int delta = -1; delta <= 1; ++delta) {
        __int128 edge = ((__int128)1 << 64) + delta;
        assert(round_dot(edge) == 0x7c00 && round_dot(-edge) == 0xfc00);
    }
    assert(round_dot(1 << 23) == 0);
    assert(round_dot(-(1 << 23)) == 0x8000);
    assert(round_dot(3 << 23) == 2);
    assert(round_dot(((__int128)65520 << 48) - 1) == 0x7bff);
    assert(round_dot((__int128)65520 << 48) == 0x7c00);
    assert(round_dot(-((__int128)1 << 84)) == 0xfc00);
    _Float16 a[1024] = {1}, b[1024] = {1}, c[1024] = {42};
    unsigned calls = 0;
    assert(split_half_tile(a, b, c, fail_dot, NULL, &calls) == -123 && calls == 1 && c[0] == 42);
    uint16_t nan = 0x7e00;
    memcpy(&b[1023], &nan, 2);
    assert(split_half_tile(a, b, c, fail_dot, NULL, &calls) == -1 && calls == 0 && c[0] == 42);
    memset(b, 0, sizeof(b));
    assert(!split_half_tile(a, b, c, fail_dot, NULL, &calls) && !calls && !memcmp(c, b, sizeof(c)));
    puts("[PASS] binary16 encodings, ties, overflow, zero planes and RPC errors");
}

static void test_gemm_contract(void) {
    uint16_t a[33] = {0x3c00}, b[33] = {0x3c00}, c = 0x55aa;
    uint64_t calls = 42;
    const char *path = "/dev/null";
    muyu_compute_caps_t caps, empty = {0};
    memset(&caps, 0xff, sizeof(caps));
    assert(muyu_compute_probe(path, NULL) == -EINVAL);
    assert(muyu_compute_probe(NULL, &caps) == -EINVAL && !memcmp(&caps, &empty, sizeof(caps)));
    memset(&caps, 0xff, sizeof(caps));
    assert(muyu_compute_probe(path, &caps) == -EIO && !memcmp(&caps, &empty, sizeof(caps)));
    assert(muyu_hmx_gemm_f16_split(path, 1, 1, 33, a, 32, b, 33, &c, 1, &calls) == -EINVAL);
    assert(muyu_hmx_gemm_f16_split(path, 1, 1, 33, a, 33, b, 32, &c, 1, &calls) == -EINVAL);
    assert(muyu_hmx_gemm_f16_split(path, 1, 1, 33, a, 33, b, 33, &c, 0, &calls) == -EINVAL);
    assert(muyu_hmx_gemm_f16_split(path, 0, 1, 33, a, 33, b, 33, &c, 1, &calls) == -EINVAL);
    assert(muyu_hmx_gemm_f16_split(path, UINT32_MAX, UINT32_MAX, 1, a, 33, b, 33, &c, 1, NULL) ==
           -EOVERFLOW);
    b[32] = 0x7c00;
    assert(muyu_hmx_gemm_f16_split(path, 1, 1, 33, a, 33, b, 33, &c, 1, &calls) == -EDOM);
    b[32] = 0;
    assert(muyu_hmx_gemm_f16_split(path, 1, 1, 33, a, 33, b, 33, &c, 1, &calls) == -EIO);
    assert(c == 0x55aa && !calls);
    Gemm g = {.a = a, .b = b, .out = &c, .m = 1, .n = 1, .k = 33};
    assert(run_tiles(&g, fail_dot, NULL, 1) == -123 && g.calls == 1 && c == 0x55aa);
    a[0] = 0;
    assert(!run_tiles(&g, fail_dot, NULL, 1) && g.depth == 32 && c == 0x55aa);
    assert(!run_tiles(&g, fail_dot, NULL, 1) && g.row == 1 && c == 0);
    puts("[PASS] GEMM dimensions, capacities, nonfinite input, RPC failure and tile resume");
}

static void test_digit_packing(void) {
    const unsigned shapes[][2] = {{1, 1}, {1, 10}, {2, 16}, {5, 5}, {6, 7}, {10, 12},
                                  {11, 16}, {16, 17}, {17, 16}, {31, 1}, {32, 32},
                                  {33, 1}, {33, 17}, {47, 7}, {63, 16}, {64, 32}};
    const uint16_t values[] = {0x8001, 0x7bff, 0x8777, 0x38ff, 0xc355, 0x0010, 0x8810};
    const unsigned count = sizeof(shapes) / sizeof(shapes[0]);
    // Exercise both the nonnegative and centered encodings of wide tiles.
    for (unsigned pass = 0; pass < 2 * count; ++pass) {
        unsigned t = pass % count;
        unsigned rows = shapes[t][0], cols = shapes[t][1];
        if (pass >= count && rows <= 32) continue;
        _Float16 a[2048] = {0}, b[1024] = {0};
        __int128 sums[2048] = {0}, expected[2048] = {0};
        for (unsigned k = 0; k < 32; ++k) {
            for (unsigned i = 0; i < rows; ++i) {
                uint16_t x = values[(i + 3 * k) % 7];
                if (pass < count && rows > 32)
                    x &= 0x7fff;
                memcpy(a + index32(i, k), &x, 2);
            }
            for (unsigned j = 0; j < cols; ++j)
                memcpy(b + index32(k, j), values + (j + 2 * k) % 7, 2);
            for (unsigned i = 0; i < rows; ++i)
                for (unsigned j = 0; j < cols; ++j) {
                    uint16_t x = values[(i + 3 * k) % 7], y = values[(j + 2 * k) % 7];
                    if (pass < count && rows > 32)
                        x &= 0x7fff;
                    uint64_t u, v;
                    assert(!half_units(x, &u) && !half_units(y, &v));
                    __int128 prod = (__int128)u * v;
                    expected[index32(i, j)] += (x ^ y) & 0x8000 ? -prod : prod;
                }
        }
        unsigned calls = 0;
        assert(!accumulate_half_tile(a, b, sums, model_tile, NULL, &calls, false, rows, cols));
        assert(!memcmp(sums, expected, sizeof(sums)));
        // The unpacked full tile provides a second implementation of
        // the layout and should never need fewer products.
        __int128 plain[2048] = {0};
        unsigned uncompressed;
        assert(!accumulate_half_tile(a, b, plain, model_tile, NULL, &uncompressed, false, rows > 32 ? 64 : 32, 32));
        assert(!memcmp(plain, sums, sizeof(plain)));
        assert(calls > 0 && calls <= uncompressed);
        if (rows == 1 && cols == 1)
            assert(calls == 1 && uncompressed > 1);
        if (rows > 16 && cols > 16)
            assert(calls == uncompressed);
        assert(accumulate_half_tile(a, b, sums, fail_dot, NULL, &calls, false, rows, cols) == -123);
        assert(calls == 1 && !memcmp(sums, expected, sizeof(sums)));
    }
    puts("[PASS] packed HMX digit groups and tails against exact integer products");
}

static void test_unsigned_rows(void) {
    enum { M = 97, N = 33, K = 35 };
    uint16_t a[M*K], b[N*K], out[M*N];
    for (unsigned i = 0; i < M*K; ++i)
        a[i] = i % 5 ? 0x3c00 : 0x8000;
    for (unsigned i = 0; i < N*K; ++i)
        b[i] = i % 2 ? 0xb800 : 0x3c00;
    for (unsigned sign = 0; sign < 2; ++sign) {
        if (sign) a[63*K + 34] = 0xbc00; // Negative only in the last K slice.
        Gemm g = {.a=a, .b=b, .out=out, .m=M, .n=N, .k=K, .trans_b=true};
        while (g.row < M) {
            assert(!run_tiles(&g, model_tile, NULL, 1));
        }
        assert(g.calls == 8);
        for (unsigned i = 0; i < M; ++i)
            for (unsigned j = 0; j < N; ++j) {
                int twice = 0;
                for (unsigned k = 0; k < K; ++k) {
                    int v = a[i*K+k] == 0x8000 ? 0 : a[i*K+k] == 0xbc00 ? -1 : 1;
                    twice += v * (b[j*K+k] == 0xb800 ? -1 : 2);
                }
                _Float16 expected = twice * 0.5f;
                assert(!memcmp(&out[i*N+j], &expected, 2));
            }
    }
    _Float16 x[2048] = {}, y[1024] = {};
    __int128 sums[2048] = {};
    unsigned calls;
    for (unsigned i = 0; i < 64; ++i)
        x[index32(i,0)] = 1.5;
    for (unsigned j = 0; j < 32; ++j)
        y[index32(0,j)] = -1.5;
    assert(!accumulate_half_tile(x,y,sums,model_tile,NULL,&calls,false,64,32));
    assert(calls == 1);
    for (unsigned i = 0; i < 2048; ++i)
        assert(sums[i] == -(INT64_C(9) << 46));
    x[index32(63,0)] = -1;
    memset(sums, 0, sizeof(sums));
    assert(!accumulate_half_tile(x,y,sums,model_tile,NULL,&calls,false,64,32) && calls == 1);
    for (unsigned i=0; i<64; ++i)
        for (unsigned j=0; j<32; ++j)
            assert(sums[index32(i,j)] == (i == 63 ? 6 : -9) * (INT64_C(1) << 46));
    // Fill all 40 bit positions, forcing the sixth digit in both operands.
    // Opposite weights cancel exactly, including the zero-point correction.
    memset(sums, 0, sizeof(sums));
    memset(x, 0, sizeof(x));
    memset(y, 0, sizeof(y));
    const uint16_t full[] = {0x87ff, 0x33ff, 0x5fff, 0x7bff};
    for (unsigned k = 0; k < 4; ++k) {
        uint16_t opposite = full[k] ^ 0x8000;
        for (unsigned i = 0; i < 64; ++i) {
            memcpy(x + index32(i,2*k), &full[k], 2);
            memcpy(x + index32(i,2*k+1), &full[k], 2);
        }
        for (unsigned j = 0; j < 32; ++j) {
            memcpy(y + index32(2*k,j), &full[k], 2);
            memcpy(y + index32(2*k+1,j), &opposite, 2);
        }
    }
    x[index32(63,9)] = -1;
    y[index32(9,31)] = 1;
    assert(!accumulate_half_tile(x,y,sums,model_tile,NULL,&calls,false,64,32) && calls == 36);
    for (unsigned i=0; i<2048; ++i)
        assert(sums[i] == (i == index32(63,31) ? -(INT64_C(1) << 48) : 0));
    puts("[PASS] 64-row HMX, signed tails, six-digit cancellation and K resume");
}

static void test_sparse_vectors(void) {
    enum { K = 133, N = 101 };
    uint16_t a[K], b[N * K], bias[N], dense[N], sparse[N];
    const uint16_t values[] = {0x3c00, 0xb400, 0x8001, 0x37ff, 0xc040, 0x0021};
    for (unsigned k = 0; k < K; ++k)
        a[k] = values[k % 6];
    for (unsigned pass = 0; pass < 5; ++pass) {
        for (unsigned j = 0; j < N; ++j) {
            bias[j] = values[(j + 3) % 6];
            for (unsigned k = 0; k < K; ++k)
                b[j * K + k] = k % 2 ? 0 : 0x8000;
            unsigned count = pass == 0 ? 1 : pass == 1 ? 0 : pass == 2 ? j % 7 :
                             pass == 3 ? (j % 32 == 0 ? 32 : 2) : 2;
            for (unsigned i = 0; i < count; ++i)
                b[j * K + (j * 17 + i) % K] = values[(i + (pass == 2 ? j : 0)) % 6];
        }
        // Reject a prospective shared row only after several equal columns.
        if (pass == 4)
            b[29 * K + (29 * 17 + 1) % K] = 0x3c00;
        Gemm g = {.m = 1, .k = K, .n = N, .a = a, .b = b, .out = sparse,
                  .bias = pass == 4 ? NULL : bias, .relu = pass % 2, .trans_b = true};
        Gemm reference = g;
        reference.out = dense;
        assert(sparse_vector(&g));
        g.sparse = true;
        while (!reference.row)
            assert(!run_tiles(&reference, model_tile, NULL, 512));
        memset(sparse, 0x55, sizeof(sparse));
        assert(run_tiles(&g, fail_dot, NULL, 1) == -123 && !g.col && sparse[0] == 0x5555);
        while (!g.row) {
            size_t before = g.col;
            assert(!run_tiles(&g, model_tile, NULL, 1) && g.work && g.col > before);
        }
        assert(g.col == N && !memcmp(sparse, dense, sizeof(sparse)));
        if (!pass)
            assert(g.calls < reference.calls);
        g.trans_b = false;
        assert(!sparse_vector(&g));
        g.trans_b = true;
        g.m = 2;
        assert(!sparse_vector(&g));
    }
    Gemm g = {.m = 1, .k = K, .n = N, .a = a, .b = b, .trans_b = true};
    for (unsigned k = 0; k < 33; ++k)
        b[k] = 0x3c00;
    assert(!sparse_vector(&g));
    for (unsigned j = 0; j < N; ++j)
        for (unsigned k = 0; k < K; ++k)
            b[j * K + k] = k < 5 ? 0x3c00 : 0;
    assert(!sparse_vector(&g));
    // Exactly four active inputs per output still fit the sparse path.
    for (unsigned j = 0; j < N; ++j)
        b[j * K + 4] = 0;
    assert(sparse_vector(&g));
    b[4] = 0x3c00;
    assert(!sparse_vector(&g));
    memset(b, 0, sizeof(b));
    g.k = 128;
    g.n = 32;
    assert(sparse_vector(&g));
    g.k = 127;
    assert(!sparse_vector(&g));
    g.k = 128;
    g.n = 31;
    assert(!sparse_vector(&g));
    puts("[PASS] sparse vectors, repeated and varying coefficients, signed zero, tails, resume and fallback");
}

static void test_repeated_empty_panels(void) {
    enum { M=131, N=35, K=33 };
    uint16_t a[M*K]={0}, b[N*K], bias[N], out[M*N];
    for (unsigned i=0; i<N*K; ++i) b[i]=0x3c00;
    for (unsigned j=0; j<N; ++j) bias[j]=j&1 ? 0x3800 : 0xbc00;
    MuyuNpuBinding buf[]={{a,sizeof(a)}, {b,sizeof(b)}, {bias,sizeof(bias)}, {out,sizeof(out)}};
    MuyuNpuGraphHdr hdr={.magic=MUYU_NPU_GRAPH_MAGIC, .version=MUYU_NPU_GRAPH_VERSION,
                         .n_tensors=4, .n_ops=1};
    MuyuNpuGraphTensor tensors[]={{.byte_size=sizeof(a), .dims={M,K}},
                                  {.byte_size=sizeof(b), .dims={N,K}, .ext_idx=1},
                                  {.byte_size=sizeof(bias), .dims={1,N}, .ext_idx=2},
                                  {.byte_size=sizeof(out), .dims={M,N}, .ext_idx=3}};
    MuyuNpuGraphOp op={.opcode=MUYU_NPU_GOP_GEMM_F16, .act=MUYU_NPU_ACT_RELU,
                        .flags=MUYU_NPU_OP_FLAG_REQUIRE_HMX | MUYU_NPU_OP_FLAG_TRANSB | MUYU_NPU_OP_FLAG_HAS_BIAS,
                        .n_inputs=3, .in={0,1,2,0xffff}, .out=3, .params={M,N,K}};
    MuyuHexagonCapabilities caps={.board_configured=1, .hmx_supported=1};
    for (unsigned mode=0; mode<4; ++mode) {
        // All-zero, distinct signed zero in the last panel, live last
        // element, and a second-bank failure after a successful drain.
        a[M*K-1]=mode==1 ? 0x8000 : mode==2 ? 0x3c00 : 0;
        memset(out,0x55,sizeof(out));
        MuyuNpuBatch batch={.ctx.handle=123};
        start_mock_pipeline(&batch);
        GraphRun g={.hdr=&hdr, .tensors=tensors, .ops=&op, .group=&batch.group};
        assert(!prepare_graph(&g,buf,4,&caps));
        assert(!graph_steps(&g,batch_dot,&batch,1) && !g.stats.completed_ops);
        assert(g.tile.half.m==((mode==0 || mode==3) ? 64 : M));
        rpc_fail=mode==3;
        int rc=graph_steps(&g,batch_dot,&batch,256);
        rpc_fail=0;
        assert((mode==3 ? rc!=0 : rc==0) && g.stats.completed_ops==(mode!=3));
        if (mode==0) assert(g.stats.hmx_calls==4);
        if (mode==1) assert(g.stats.hmx_calls==12);
        for (unsigned i=0;i<M*N;++i) assert(out[i]==0x5555);
        finish_graph(&g,!rc);
        stop_pipeline(&batch);
        assert(!release_power(&batch));
        for (unsigned i=0;i<M;++i)
            for (unsigned j=0;j<N;++j) {
                uint16_t ref = !(j&1) ? 0 : mode==2 && i==M-1 ? 0x3e00 : 0x3800;
                assert(out[i*N+j]==(mode==3 ? 0x5555 : ref));
            }
    }
    puts("[PASS] repeated empty HMX panels, signed zero, live tail, mapped drain and rollback");
}

static void test_required_zero(void) {
    uint16_t zeros[33] = {0}, ones[33], bias = 0x3800, result = 0x55aa;
    for (unsigned i = 0; i < 33; ++i)
        ones[i] = 0x3c00;
    for (int kind = 0; kind < 3; ++kind) {
        Gemm g = {.a = kind == 1 ? ones : zeros, .b = kind == 0 ? ones : zeros,
                  .m = 1, .n = 1, .k = 33, .out = &result, .bias = &bias, .keep_zero_tiles = true};
        assert(!has_product_block(&g));
        result = 0x55aa;
        assert(run_tiles(&g, fail_dot, NULL, 1) == -123 && result == 0x55aa && !g.depth);
        assert(!run_tiles(&g, model_tile, NULL, 1) && g.depth == 32 && result == 0x55aa);
        assert(!run_tiles(&g, model_tile, NULL, 1) && g.row == 1 && result == bias && g.calls == 3);
    }
    uint16_t a[33] = {0x8000}, b[66] = {0x3c00};
    a[32] = 0x3c00;
    Gemm sparse = {.a = a, .b = b, .m = 1, .k = 33, .n = 2};
    assert(!has_product_block(&sparse));
    b[64] = 0x3c00;
    assert(has_product_block(&sparse));
    sparse.trans_b = true;
    assert(!has_product_block(&sparse));
    b[65] = 0x3c00;
    assert(has_product_block(&sparse));
    puts("[PASS] required HMX zero activation, weight, bias, failure and resume");
}

static void test_signed(void) {
    enum { M = 65, K = 33, N = 35 };
    int8_t a[M * K], b[K * N];
    int32_t c[M * N] = {42};
    for (unsigned i = 0; i < M * K; ++i)
        a[i] = (int)(i * 71 % 256) - 128;
    for (unsigned i = 0; i < K * N; ++i)
        b[i] = (int)(i * 131 % 256) - 128;
    uint64_t calls = 42;
    assert(muyu_hmx_gemm_i8("/dev/null", M, N, K, a, M * K - 1, b, K * N, c, M * N, &calls) == -EINVAL);
    assert(muyu_hmx_gemm_i8("/dev/null", M, N, K, a, M * K, b, K * N, c, M * N, &calls) == -EIO);
    assert(!calls && c[0] == 42);
    SignedGemm g = {.a = a, .b = b, .out = c, .m = M, .n = N, .k = K};
    assert(signed_tiles(&g, fail_dot, NULL, 1) == -123 && g.calls == 1 && c[0] == 42);
    while (g.row < M)
        assert(!signed_tiles(&g, model_tile, NULL, 1));
    assert(g.calls == 9);
    for (unsigned i = 0; i < M; ++i)
        for (unsigned j = 0; j < N; ++j) {
            int sum = 0;
            for (unsigned k = 0; k < K; ++k)
                sum += a[i * K + k] * b[k * N + j];
            assert(c[i * N + j] == sum);
        }
    a[0] = b[0] = -128;
    SignedGemm over = {.a = a, .b = b, .out = c, .m = 1, .n = 1, .k = 1, .sums = {INT32_MAX}};
    c[0] = 42;
    assert(signed_tiles(&over, model_tile, NULL, 1) == -ERANGE && c[0] == 42);
    puts("[PASS] signed GEMM correction, tails, resume, RPC errors and INT32 overflow");
}

static void test_graph(void) {
    // 1x2 times a transposed 3x2 matrix, bias and ReLU, then a 3x1 reduction.
    uint16_t data[] = {0x3c00, 0x4000, 0x4000, 0,      0,      0x4000, 0xbc00, 0xbc00, 0x3c00,
                       0xbc00, 0,      0x55aa, 0x55aa, 0x55aa, 0x3c00, 0x4000, 0x3c00, 0x55aa};
    MuyuNpuBinding buf = {data, sizeof(data)};
    MuyuNpuGraphHdr h = {
        .magic = MUYU_NPU_GRAPH_MAGIC, .version = MUYU_NPU_GRAPH_VERSION, .n_tensors = 6, .n_ops = 2};
    MuyuNpuGraphTensor t[6] = {0};
    unsigned dims[][2] = {{1, 2}, {3, 2}, {1, 3}, {1, 3}, {3, 1}, {1, 1}};
    unsigned off = 0;
    for (unsigned i = 0; i < 6; ++i) {
        t[i].dims[0] = dims[i][0];
        t[i].dims[1] = dims[i][1];
        t[i].byte_offset = off;
        t[i].byte_size = 2 * dims[i][0] * dims[i][1];
        off += t[i].byte_size;
    }
    MuyuNpuGraphOp ops[2] = {{.opcode = MUYU_NPU_GOP_GEMM_F16,
                              .flags = MUYU_NPU_OP_FLAG_HAS_BIAS | MUYU_NPU_OP_FLAG_TRANSB,
                              .act = MUYU_NPU_ACT_RELU,
                              .n_inputs = 3,
                              .in = {0, 1, 2, 0xffff},
                              .out = 3,
                              .params = {1, 3, 2}},
                             {.opcode = MUYU_NPU_GOP_GEMM_F16,
                              .n_inputs = 2,
                              .in = {3, 4, 0xffff, 0xffff},
                              .out = 5,
                              .params = {1, 1, 3}}};
    MuyuHexagonCapabilities caps = {.board_configured = 1, .hmx_supported = 1};
    GraphRun g = {.hdr = &h, .tensors = t, .ops = ops};
    assert(!prepare_graph(&g, &buf, 1, &caps));
    assert(!graph_steps(&g, model_tile, NULL, 1) && g.stats.completed_ops == 1);
    assert(!g.remaining);
    assert(data[11] == 0x55aa && data[17] == 0x55aa);
    assert(graph_steps(&g, fail_dot, NULL, 1) == -123);
    finish_graph(&g, false);
    assert(data[11] == 0x55aa && data[17] == 0x55aa);
    g = (GraphRun){.hdr = &h, .tensors = t, .ops = ops};
    assert(!prepare_graph(&g, &buf, 1, &caps));
    assert(!graph_steps(&g, model_tile, NULL, 1) && g.stats.completed_ops == 1);
    assert(!graph_steps(&g, model_tile, NULL, 1) && g.stats.completed_ops == 2);
    finish_graph(&g, true);
    assert(data[11] == 0x4200 && data[12] == 0x4200 && data[13] == 0 && data[17] == 0x4880);
    g = (GraphRun){.hdr = &h, .tensors = t, .ops = ops};
    --buf.bytes;
    assert(prepare_graph(&g, &buf, 1, &caps) == -EINVAL);
    ++buf.bytes;
    t[1].byte_offset = 0;
    assert(prepare_graph(&g, &buf, 1, &caps) == -EINVAL);
    t[1].byte_offset = 4;
    ops[0].in[2] = 3;
    assert(prepare_graph(&g, &buf, 1, &caps) == -EINVAL);
    ops[0].in[2] = 2;
    ops[1].params[2] = 2;
    assert(prepare_graph(&g, &buf, 1, &caps) == -EINVAL);
    ops[1].params[2] = 3;
    ops[1].flags = MUYU_NPU_OP_FLAG_FORCE_HVX;
    assert(prepare_graph(&g, &buf, 1, &caps) == -ENOTSUP);
    assert(muyu_npu_execute_graph("x", &h, t, 5, ops, 2, &buf, 1, NULL) == -EINVAL);
    puts("[PASS] graph dependencies, transpose, bias, ReLU, resume, rollback and binding limits");
}

static void test_residual(void) {
    uint16_t data[] = {0x3c00, 0xc000, 0x0001, 0x3800, 0xbc00, 0x0001, 0x5555, 0x5555, 0x5555};
    MuyuNpuBinding buf = {data, sizeof(data)};
    MuyuNpuGraphHdr hdr = {.magic = MUYU_NPU_GRAPH_MAGIC, .version = MUYU_NPU_GRAPH_VERSION,
                           .n_tensors = 3, .n_ops = 1};
    MuyuNpuGraphTensor tensors[3] = {};
    for (unsigned i = 0; i < 3; ++i)
        tensors[i] = (MuyuNpuGraphTensor){.byte_offset = 6 * i, .byte_size = 6, .dims = {1, 3}};
    MuyuNpuGraphOp op = {.opcode = MUYU_NPU_GOP_BINARY_EW, .n_inputs = 2, .in = {0, 1, 0xffff, 0xffff},
                         .out = 2, .params = {MUYU_EW_ADD}};
    MuyuHexagonCapabilities caps = {.board_configured = 1, .hmx_supported = 1};
    GraphRun g = {.hdr = &hdr, .tensors = tensors, .ops = &op};
    assert(!prepare_graph(&g, &buf, 1, &caps));
    assert(!graph_steps(&g, fail_dot, NULL, 1) && g.stats.completed_ops == 1 && !g.stats.hmx_calls);
    assert(data[6] == 0x5555);
    finish_graph(&g, true);
    assert(data[6] == 0x3e00 && data[7] == 0xc200 && data[8] == 2);
    assert(!add_step(data, data + 3, data + 6, 3, true) && !data[7]);
    data[2] = 0x7e00;
    assert(add_step(data, data + 3, data + 6, 3, false) == -EDOM);
    tensors[1].dims[1] = 1;
    assert(!add_valid(&op, tensors));
    tensors[1].dims[1] = 3;
    op.params[0] = 0;
    assert(!add_valid(&op, tensors));
    puts("[PASS] residual addition, subnormals, ReLU, shape and staging checks");
}

static void test_gelu(void) {
    // Independent binary16 references for -3, -1, 0, 1, 3 and max finite.
    const uint16_t expected[][6] = {
        {0x9c26, 0xb114, 0, 0x3abb, 0x41fe, 0x7bff},
        {0x9b73, 0xb115, 0, 0x3abb, 0x41fe, 0x7bff},
        {0xa4a0, 0xb0ef, 0, 0x3ac4, 0x41f7, 0x7bff},
    };
    uint16_t data[12] = {0xc200, 0xbc00, 0, 0x3c00, 0x4200, 0x7bff};
    MuyuNpuBinding buf = {data, sizeof(data)};
    MuyuNpuGraphHdr hdr = {.magic = MUYU_NPU_GRAPH_MAGIC, .version = MUYU_NPU_GRAPH_VERSION,
                           .n_tensors = 2, .n_ops = 1};
    MuyuNpuGraphTensor tensors[] = {{.byte_size = 12, .dims = {2, 3}},
                                    {.byte_offset = 12, .byte_size = 12, .dims = {2, 3}}};
    MuyuNpuGraphOp op = {.opcode = MUYU_NPU_GOP_UNARY_ACT, .act = MUYU_NPU_ACT_GELU, .n_inputs = 1,
                         .in = {0, 0xffff, 0xffff, 0xffff}, .out = 1};
    MuyuHexagonCapabilities caps = {.board_configured = 1, .hmx_supported = 1};
    assert(!gelu_valid(&op, tensors));
    for (unsigned mode = 1; mode <= 3; ++mode) {
        op.params[0] = mode;
        GraphRun g = {.hdr = &hdr, .tensors = tensors, .ops = &op};
        memset(data+6, 0, 12);
        assert(!prepare_graph(&g, &buf, 1, &caps));
        assert(!graph_steps(&g, fail_dot, NULL, 1) && g.stats.completed_ops == 1 && !g.stats.hmx_calls);
        assert(!data[6]);
        finish_graph(&g, true);
        assert(!memcmp(expected[mode-1], data+6, 12));
    }
    data[5] = 0x7c00;
    assert(gelu_step(op.params[0], data, data+6, 6) == -EDOM && data[11] == 0x7bff);
    op.params[0] = 4;
    assert(!gelu_valid(&op, tensors));
    op.params[0] = 1;
    op.params[1] = 1;
    assert(!gelu_valid(&op, tensors));
    op.params[1] = 0;
    op.flags = MUYU_NPU_OP_FLAG_REQUIRE_HMX;
    assert(!gelu_valid(&op, tensors));
    op.flags = 0;
    tensors[0].dims[0] = 1;
    assert(!gelu_valid(&op, tensors));
    puts("[PASS] GELU exact, tanh, sigmoid, staged publication and invalid inputs");
}

static void test_softmax(void) {
    uint16_t data[12] = {0x7bff, 0xfbff, 0x7bff, 0xfbff, 0xfbff, 0xfbff};
    MuyuNpuBinding buf = {data, sizeof(data)};
    MuyuNpuGraphHdr hdr = {.magic = MUYU_NPU_GRAPH_MAGIC, .version = MUYU_NPU_GRAPH_VERSION,
                           .n_tensors = 2, .n_ops = 1};
    MuyuNpuGraphTensor tensors[] = {{.byte_size = 12, .dims = {2, 3}},
                                    {.byte_offset = 12, .byte_size = 12, .dims = {2, 3}}};
    MuyuNpuGraphOp op = {.opcode = MUYU_NPU_GOP_SOFTMAX, .n_inputs = 1,
                         .in = {0, 0xffff, 0xffff, 0xffff}, .out = 1, .params = {2, 3}};
    MuyuHexagonCapabilities caps = {.board_configured = 1, .hmx_supported = 1};
    GraphRun g = {.hdr = &hdr, .tensors = tensors, .ops = &op};
    assert(!prepare_graph(&g, &buf, 1, &caps));
    assert(!graph_steps(&g, fail_dot, NULL, 1) && g.stats.completed_ops == 1 && !g.stats.hmx_calls);
    assert(!data[6]);
    finish_graph(&g, true);
    assert(data[6] == 0x3800 && !data[7] && data[8] == 0x3800);
    assert(data[9] == 0x3555 && data[10] == 0x3555 && data[11] == 0x3555);
    data[5] = 0x7c00;
    assert(softmax_step(&op, data, data + 6) == -EDOM && data[11] == 0x3555);
    op.flags = MUYU_NPU_OP_FLAG_REQUIRE_HMX;
    assert(!softmax_valid(&op, tensors));
    op.flags = 0;
    op.params[2] = 1;
    assert(!softmax_valid(&op, tensors));
    op.params[2] = 0;
    op.params[1] = 2;
    assert(!softmax_valid(&op, tensors));
    puts("[PASS] row-wise Softmax, extreme values, staging, unsupported flags and shapes");
}

static void test_spatial(void) {
    uint16_t data[36] = {0};
    for (unsigned i = 0; i < 18; ++i)
        data[i] = 0x3c00 + i;
    MuyuNpuBinding buf = {data, sizeof(data)};
    MuyuNpuGraphHdr hdr = {.magic = MUYU_NPU_GRAPH_MAGIC, .version = MUYU_NPU_GRAPH_VERSION,
                           .n_tensors = 2, .n_ops = 1};
    MuyuNpuGraphTensor tensors[] = {{.byte_size = 36, .dims = {9, 2}},
                                    {.byte_offset = 36, .byte_size = 36, .dims = {1, 18}}};
    MuyuNpuGraphOp op = {.opcode = MUYU_NPU_GOP_IM2COL, .n_inputs = 1, .in = {0, 0xffff, 0xffff, 0xffff},
                         .out = 1, .params = {3, 3, 2}};
    MuyuHexagonCapabilities caps = {.board_configured = 1, .hmx_supported = 1};
    GraphRun g = {.hdr = &hdr, .tensors = tensors, .ops = &op};
    assert(!prepare_graph(&g, &buf, 1, &caps));
    assert(!graph_steps(&g, fail_dot, NULL, 1) && g.stats.completed_ops == 1 && !g.stats.hmx_calls);
    assert(!data[18]);
    finish_graph(&g, true);
    for (unsigned i = 0; i < 9; ++i)
        assert(data[18 + i] == data[2 * i] && data[27 + i] == data[2 * i + 1]);
    for (unsigned mode=0; mode<2; ++mode) {
        MuyuNpuGraphOp flat = op;
        flat.opcode = mode ? MUYU_NPU_GOP_TRANSPOSE : MUYU_NPU_GOP_RESHAPE_CPY;
        flat.params[0] = 1;
        flat.params[1] = 9;
        uint16_t values[18];
        assert(spatial_op(&flat) && spatial_valid(&flat,tensors));
        assert(!spatial_step(&flat,data,values));
        for (unsigned i=0; i<18; ++i)
            assert(values[i] == data[mode ? 2*(i%9)+i/9 : i]);
        flat.params[3] = 1;
        assert(!spatial_valid(&flat,tensors));
        flat.params[3] = 0;
        flat.params[2] = 3;
        assert(!spatial_valid(&flat,tensors));
        flat.params[2] = 2;
        tensors[1].dims[0] = 2;
        tensors[1].dims[1] = 9;
        assert(!spatial_valid(&flat,tensors));
        tensors[1].dims[0] = 1;
        tensors[1].dims[1] = 18;
    }
    op.params[0] = UINT32_MAX;
    assert(!spatial_valid(&op, tensors));
    op.params[0] = 3;
    op.flags = MUYU_NPU_OP_FLAG_REQUIRE_HMX;
    assert(!spatial_valid(&op, tensors));
    op.flags = 0;
    op.params[3] = MUYU_PATCH_MATCH_SIZE | MUYU_PATCH_STRIDE2;
    uint16_t corners[72];
    assert(!spatial_valid(&op, tensors)); // output still describes a single patch
    assert(!spatial_step(&op, data, corners));
    assert(!corners[0] && corners[4] == data[0] && corners[8] == data[8]);
    assert(corners[54] == data[8] && corners[58] == data[16] && !corners[62]);
    op.params[0] = op.params[1] = 2;
    assert(!spatial_step(&op, data, corners));
    assert(corners[0] == data[0] && corners[4] == data[6] && !corners[2] && !corners[6]);
    // VALID 6x10 -> 2x4. Last row and column never enter the HMX matrix.
    uint16_t image[6*10*2], patches[2*4*2*9];
    for (unsigned i = 0; i < 6*10*2; ++i) image[i] = (uint16_t)(0x3000+i);
    op.params[0] = 6;
    op.params[1] = 10;
    op.params[3] = MUYU_PATCH_STRIDE2;
    assert(!spatial_step(&op, image, patches));
    for (unsigned r = 0; r < 8; ++r)
        for (unsigned c = 0; c < 2; ++c)
            for (unsigned j = 0; j < 9; ++j) {
                unsigned y = 2*(r/4) + j/3, x = 2*(r%4) + j%3;
                assert(patches[18*r + 9*c + j] == image[2*(10*y+x) + c]);
            }
    op.params[0] = op.params[1] = 2;
    // Odd width includes the last column, even height omits the last row.
    op.params[0] = 6;
    op.params[1] = 9;
    op.params[3] = MUYU_PATCH_POINT_STRIDE2;
    MuyuNpuGraphTensor point[] = {{.byte_size = 216, .dims = {54, 2}},
                                  {.byte_offset = 216, .byte_size = 60, .dims = {15, 2}}};
    assert(spatial_valid(&op, point));
    uint16_t selected[30];
    assert(!spatial_step(&op, image, selected));
    for (unsigned i = 0; i < 15; ++i)
        for (unsigned c = 0; c < 2; ++c)
            assert(selected[2*i+c] == image[2*(18*(i/5) + 2*(i%5)) + c]);
    op.params[3] |= MUYU_PATCH_MATCH_SIZE;
    assert(!spatial_valid(&op, point));
    op.params[3] = MUYU_PATCH_POINT_STRIDE2;
    point[1].dims[0] = 12;
    assert(!spatial_valid(&op, point));
    image[0] = 0x7c00;
    assert(spatial_step(&op, image, selected) == -EDOM);
    op.params[0] = op.params[1] = 2;
    op.params[3] = 4;
    assert(!spatial_valid(&op, tensors));
    op.opcode = MUYU_NPU_GOP_POOL;
    op.params[0] = op.params[1] = 2;
    op.params[3] = MUYU_POOL_MAX;
    tensors[0].dims[0] = 4;
    tensors[0].byte_size = 16;
    tensors[1].dims[1] = 2;
    tensors[1].byte_size = 4;
    uint16_t input[] = {0xc400, 0x0001, 0xc200, 0x0001, 0xc000, 0x0002, 0xbc00, 0x0002};
    memcpy(data, input, sizeof(input));
    assert(spatial_valid(&op, tensors));
    assert(!spatial_step(&op, data, data + 18));
    assert(data[18] == 0xbc00 && data[19] == 2);
    op.params[3] = MUYU_POOL_AVG;
    assert(!spatial_step(&op, data, data + 18));
    assert(data[18] == 0xc100 && data[19] == 2); // -2.5 and a subnormal tie to even
    data[0] = 0x7c00;
    assert(spatial_step(&op, data, data + 18) == -EDOM);
    op.params[3] = 3;
    assert(!spatial_valid(&op, tensors));
    op.params[3] = MUYU_POOL_AVG;
    op.params[1] = 3;
    assert(!spatial_valid(&op, tensors));
    op.params[3] = MUYU_POOL_GLOBAL_AVG;
    assert(!spatial_valid(&op, tensors));
    tensors[0].dims[0] = 6;
    tensors[0].byte_size = 24;
    assert(spatial_valid(&op, tensors));
    assert(spatial_step(&op, data, data + 18) == -EDOM);
    uint16_t samples[] = {0xbc00, 1, 0xbc00, 2, 0, 1, 0, 2, 0, 1, 0, 2};
    assert(!spatial_step(&op, samples, data + 18));
    assert(data[18] == 0xb555 && data[19] == 2); // -1/3 and a tie rounding up
    samples[11] = 1;
    assert(!spatial_step(&op, samples, data + 18) && data[19] == 1);
    op.params[3] = MUYU_POOL_GLOBAL_MAX;
    assert(spatial_valid(&op, tensors));
    uint16_t peaks[] = {0xc400, 1, 0xbc00, 2, 0xc000, 1, 0xc000, 3, 0xc400, 1, 0xc000, 4};
    assert(!spatial_step(&op, peaks, data + 18));
    assert(data[18] == 0xbc00 && data[19] == 4);
    peaks[11] = 0x7e00;
    assert(spatial_step(&op, peaks, data + 18) == -EDOM);
    op.params[3] = 6;
    assert(!spatial_valid(&op, tensors));
    puts("[PASS] spatial patch order, staged publication, max/average pool, bounds and nonfinite input");
}

static void test_batch(void) {
    MuyuNpuBatch b = {.start = {10, 900}, .remaining = 1, .frames = BatchFrameLimit - 1};
    assert(!batch_expired(&b, (struct timespec){12, 899}));
    assert(batch_expired(&b, (struct timespec){12, 900}));
    b.remaining = 0;
    assert(batch_expired(&b, b.start));
    b.remaining = 1;
    ++b.frames;
    assert(batch_expired(&b, b.start));
    MuyuNpuBatch *slot = NULL;
    assert(!muyu_npu_end_batch(&slot));
    MuyuNpuGraphHdr hdr = {.n_ops = 1};
    GraphRun g = {.hdr = &hdr};
    assert(!pthread_mutex_lock(&exclusive));
    assert(batch_graph(&slot, "/dev/null", &g, false) == -EBUSY && !slot);
    assert(!pthread_mutex_unlock(&exclusive));
    assert(batch_graph(&slot, "/dev/null", &g, false) == -EIO && !slot);
    assert(!pthread_mutex_trylock(&exclusive));
    assert(!pthread_mutex_unlock(&exclusive));
    puts("[PASS] batch expiry, contention and failed open release");
}

int main(void) {
    test_power();
    test_grouped_products(false);
    test_grouped_products(true);
    test_mapped_boundaries();
#if defined(__ARM_NEON)
    test_scan_digits();
    test_half_gather();
    test_activation_reuse();
    test_weight_reuse();
    test_balanced_digits();
    test_neon_digit_packing();
    test_merge_ranges();
#endif
    test_batch();
    test_residual();
    test_gelu();
    test_softmax();
    test_spatial();
    test_graph();
    test_digit_packing();
    test_unsigned_rows();
    test_sparse_vectors();
    test_required_zero();
    test_repeated_empty_panels();
    test_signed();
    test_gemm_contract();
    test_split();
    Loader l = {0};
    unsigned char in[128] = {0}, out[56000] = {0};
    uint32_t n = 0;
    muyu_cdsp_request_t req = {.handle = 56, .sc = 0x02010100, .size = 44};
    l.heap.buf_id = 2;
    l.heap.size = 8192;
    l.heap.dsp_va = 0x100012345ULL;
    put32(in, 32);
    put32(in + 16, 0x1000);
    put32(in + 32, 8192);
    put32(in + 40, 16);
    for (unsigned i = 0; i < 44; i++) {
        req.size = i;
        assert(respond(&l, req, in, out, &n) != 0 && !l.leased);
    }
    req.size = 44;
    assert(respond(&l, req, in, out, &n) == 0 && n == 24 && l.leased);
    assert(!memcmp(out + 16, &l.heap.dsp_va, 8));
    assert(respond(&l, req, in, out, &n) != 0);
    req.sc = 0x03010000;
    req.size = 24;
    put32(in, 16);
    memcpy(in + 8, &l.heap.dsp_va, 8);
    memcpy(in + 16, &l.heap.size, 8);
    assert(respond(&l, req, in, out, &n) == 0 && !l.leased);
    req.handle = 0;
    req.sc = 0x20200;
    req.size = 41;
    memset(in, 0, sizeof(in));
    put32(in, 8);
    put32(in + 16, 9);
    memcpy(in + 24, "apps_std", 9);
    put32(in + 33, 8);
    put32(in + 37, 255);
    assert(respond(&l, req, in, out, &n) == 0 && get32(out + 8) == 55);
    put32(in + 37, UINT32_MAX);
    assert(respond(&l, req, in, out, &n) != 0);
    put32(in, UINT32_MAX);
    assert(respond(&l, req, in, out, &n) != 0);
    // Never let a listener for one module serve another module's image.
    const char *names[] = {MODULE, MUYU_DENSE3_MODULE, MUYU_DENSE3_STEP_MODULE, MUYU_DENSE3_COMPACT_MODULE};
    for (unsigned flavor = 0; flavor < 4; ++flavor) {
        const char *name = names[flavor];
        uint32_t bytes = (uint32_t)strlen(name) + 1;
        req.handle = 55;
        req.sc = MUYU_RPC_SCALARS_MAKE(19, 3, 1);
        req.size = 16 + bytes;
        memset(in, 0, sizeof(in));
        put32(in + 4, bytes);
        memcpy(in + 8, name, bytes);
        put32(in + 12 + bytes, 4);
        for (unsigned other = 0; other < 4; ++other) {
            l.kind = (ModuleKind)other;
            int rc = respond(&l, req, in, out, &n);
            if (other == flavor) assert(!rc && get32(out + 8) == 42);
            else assert(rc);
        }
    }
    puts("[PASS] listener framing, heap lifetime and malformed lengths");
}
