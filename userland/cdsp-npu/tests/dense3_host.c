// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dense3_mock.h"

static uint16_t x[MuyuDense3Inputs], y[MuyuDense3Outputs];
static uint16_t matrix[MuyuDense3Coefficients], zeros[256];
static MuyuNpuBatch *slot;
static const char *path;
static MuyuDense3Plan *plan;
#ifdef MUYU_DENSE3_COMPACT
#define PREDICT muyu_dense3_predict_compact
enum { UniformWork = 48, LastFault = 34 };
#elif defined(MUYU_DENSE3_ORDERED)
#define PREDICT muyu_dense3_predict_ordered
enum { UniformWork = 320, LastFault = 29 };
#else
#define PREDICT muyu_dense3_predict
enum { UniformWork = 160, LastFault = 29 };
#endif
static int evaluate(uint64_t *products) {
    return PREDICT(&slot, path, plan, x, MuyuDense3Inputs, y, MuyuDense3Outputs, products);
}
static void *other_thread(void *ctx) {
    (void)ctx;
    assert(evaluate(NULL) == -EPERM);
    assert(muyu_npu_end_batch(&slot) == -EPERM);
    return NULL;
}
int main(int argc, char **argv) {
    assert(argc == 2);
    path = argv[1];
    // Exactly one 1/32 diagonal per matrix. Input 32 yields 1, then
    // 1/32, then 1/1024. Negative input must disappear at the first ReLU.
    MuyuDense3Layer layers[3] = {0};
    for (unsigned i = 0; i < 3; ++i) {
        unsigned n = i == 2 ? 128 : 256;
        uint16_t *w = matrix + i * 65536;
        for (unsigned j = 0; j < n; ++j)
            w[j * 257] = 0x2800;
        layers[i] = (MuyuDense3Layer){w, zeros, n * 256, n};
    }
    for (unsigned i = 0; i < MuyuDense3Inputs; ++i)
        x[i] = (i & 1) ? 0xd000 : 0x5000;
    for (unsigned i = 0; i < 3; ++i) {
        MuyuDense3Layer original = layers[i];
        --layers[i].matrix_elements;
        assert(!muyu_dense3_prepare(layers));
        layers[i] = original;
        --layers[i].bias_elements;
        assert(!muyu_dense3_prepare(layers));
        layers[i] = original;
    }
    zeros[0] = 0x8000;
    plan = muyu_dense3_prepare(layers);
    assert(plan);
    zeros[0] = 1;
    assert(!muyu_dense3_prepare(layers));
    zeros[0] = 0;
    for (unsigned bad = 0; bad < 4; ++bad) {
        matrix[0] = (uint16_t[]){0x2801, 0x3000, 0x7c00, 0x7e00}[bad];
        assert(!muyu_dense3_prepare(layers));
    }
    matrix[0] = 0; // verify immutable, non-aliased preparation
    dense3_mock_begin();
    uint64_t calls = 0;
    assert(PREDICT(&slot, path, plan, x, MuyuDense3Inputs - 1, y, MuyuDense3Outputs, NULL) ==
           -EINVAL);
    assert(PREDICT(&slot, path, plan, x, MuyuDense3Inputs, y, MuyuDense3Outputs + 1, NULL) ==
           -EINVAL);
    x[0] = 0x7c00;
    assert(evaluate(NULL) == -EDOM && !slot);
    x[0] = 0x5000;
    dense3_mock_vtcm(MuyuDense3Vtcm - 1);
    assert(evaluate(NULL) == -ENOTSUP && !slot && !dense3_mock_invocations());
    dense3_mock_vtcm(MuyuDense3Vtcm);
    for (unsigned fault = 1; fault <= LastFault; ++fault) {
        if (fault == 13 || fault == 26) continue; // Deferred errors tested below.
        memset(y, 0xa5, sizeof(y));
        dense3_mock_fault(fault);
        calls = 777;
        int rc = evaluate(&calls);
        assert(rc < 0 && !calls && !slot);
        if (fault == 23 || fault == 24) assert(rc == -EILSEQ);
        if ((fault >= 20 && fault <= 22) || (fault >= 27 && fault <= 29) || fault == 34)
            assert(rc == -EPROTO);
        if (fault >= 30 && fault <= 32) assert(rc == -EILSEQ);
        if (fault == 33) assert(rc == -EIO);
        for (unsigned i = 0; i < MuyuDense3Outputs; ++i)
            assert(y[i] == 0xa5a5);
    }
    dense3_mock_fault(0);
    unsigned initial = dense3_mock_invocations(), maps = dense3_mock_maps();
    uint64_t rpc = muyu_npu_batch_rpcs();
    assert(!evaluate(&calls) && slot && calls == UniformWork);
    for (unsigned i = 0; i < MuyuDense3Outputs; ++i)
        assert(y[i] == ((i & 1) ? 0 : 0x1400));
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, other_thread, NULL));
    assert(!pthread_join(thread, NULL));
    memset(x, 0, sizeof(x));
    assert(!evaluate(&calls) && slot && calls == UniformWork);
    for (unsigned i = 0; i < MuyuDense3Outputs; ++i)
        assert(!y[i]);
    assert(dense3_mock_invocations() == initial + 2 && muyu_npu_batch_rpcs() == rpc + 2);
    assert(dense3_mock_maps() == maps + 3); // one image, one heap, one reusable frame map
    dense3_mock_fault(26);
    assert(muyu_npu_end_batch(&slot) == -EIO && !slot);
    dense3_mock_fault(13);
    assert(!evaluate(&calls) && muyu_npu_end_batch(&slot) == -EIO && !slot);
    dense3_mock_fault(0);
    assert(!evaluate(&calls) && !muyu_npu_end_batch(&slot) && !slot);
#ifdef MUYU_DENSE3_COMPACT
    // Change the encoding on a live mapping. A single nonzero input
    // yields 1/1024 for the diagonal chain and 64 for dense all-ones.
    for (unsigned i = 0; i < MuyuDense3Coefficients; ++i) matrix[i] = 0x2800;
    MuyuDense3Plan *diagonal = plan, *odd = muyu_dense3_prepare(layers);
    assert(odd);
    memset(x, 0, sizeof(x));
    x[0] = 0x5000;
    maps = dense3_mock_maps();
    for (unsigned i = 0; i < 4; ++i) {
        plan = i & 1 ? odd : diagonal;
        assert(!evaluate(&calls) && calls == 48 && slot);
        assert(dense3_mock_weight_bytes() == (i & 1 ? 40960u : 81920u));
        for (unsigned j = 0; j < MuyuDense3Outputs; ++j) {
            uint16_t expected = i & 1 ? (j < 128 ? 0x5400 : 0) : (!j ? 0x1400 : 0);
            assert(y[j] == expected);
        }
    }
    assert(dense3_mock_maps() == maps + 3);
    dense3_mock_fault(35);
    memset(y, 0x5a, sizeof(y));
    assert(evaluate(&calls) == -EILSEQ && !calls && !slot);
    for (unsigned j = 0; j < MuyuDense3Outputs; ++j) assert(y[j] == 0x5a5a);
    dense3_mock_fault(0);
    plan = diagonal;
    muyu_dense3_free(odd);
    puts("[PASS] both compact encodings reuse one map and a legal-code bit flip cannot publish");
#endif
    dense3_mock_end();
    muyu_dense3_free(plan);
    puts("[PASS] Dense3 production transport, resource errors, stale DMA, bit errors, rollback, reuse and "
         "owner checks");
}
