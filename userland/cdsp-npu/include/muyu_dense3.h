// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "muyu_dense3_types.h"
#include "muyu_npu_graph.h"

#ifdef __cplusplus
extern "C" {
#endif

// Three consecutive pointwise projections with ReLU after layers 0 and 1.
// Returns NULL for unsupported coefficients, shapes or nonzero biases.
// The immutable plan owns independent reference and transport layouts.
MuyuDense3Plan *muyu_dense3_prepare(const MuyuDense3Layer layers[3]);
void muyu_dense3_free(MuyuDense3Plan *plan);

// The module is a trusted application-supplied libmuyu_dense3.so. Lengths
// count FP16 elements. Every output must match an independent computation.
// No output on error. Only -ENOTSUP permits retry on the ordinary path.
// Like execute_mapped_batch, the slot belongs to one worker thread.
int muyu_dense3_predict(MuyuNpuBatch **slot, const char *module, const MuyuDense3Plan *plan,
                        const uint16_t *input, size_t inputs, uint16_t *output, size_t outputs,
                        uint64_t *products);

// Separate optional ABI for callers that require a rounded FP16 FMA
// after each ascending input column. Never retry with layer rounding.
int muyu_dense3_predict_ordered(MuyuNpuBatch **slot, const char *module, const MuyuDense3Plan *plan,
                                const uint16_t *input, size_t inputs, uint16_t *output, size_t outputs,
                                uint64_t *products);

// Same ordered semantics. HMX produces a reusable product table and
// HVX accumulates the ordered lanes. Products counts HMX tiles only.
int muyu_dense3_predict_compact(MuyuNpuBatch **slot, const char *module, const MuyuDense3Plan *plan,
                                const uint16_t *input, size_t inputs, uint16_t *output, size_t outputs,
                                uint64_t *products);
#ifdef __cplusplus
}
#endif
