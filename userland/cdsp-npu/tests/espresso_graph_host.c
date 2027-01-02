// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-only adapter for espresso_test.m. Reuse production graph execution
// but replace the DSP transport with the scalar tile reference.
#define muyu_npu_execute_batch device_execute_batch
#define muyu_npu_execute_mapped_batch device_execute_mapped_batch
#include "../src/muyu_compute.c"
#undef muyu_npu_execute_mapped_batch
#undef muyu_npu_execute_batch
#include "model_tile.h"

unsigned host_inline_sessions, host_mapped_graphs, host_mapped_rpcs;

// Synchronous host bank. Count only nonempty submissions and exercise the
// same packing, merging and per-operator drain logic as the device worker.
static int complete_bank(void *context, __int128 *sums, bool drain) {
    (void)drain;
    HmxGroup *group = context;
    unsigned count = group->count;
    if (!count) return 0;
    ++host_mapped_rpcs;
    group->count = 0;
    for (unsigned i=0; i<count; ++i)
        model_tile(NULL, group->mapped->left[i], group->mapped->right[i], group->mapped->output[i]);
    return merge_group(group->active, group->mapped->output, count, sums);
}

static int execute(HmxGroup *group, const MuyuNpuGraphHdr *hdr,
                   const MuyuNpuGraphTensor *tensors, size_t tensor_count,
                   const MuyuNpuGraphOp *ops, size_t op_count, const MuyuNpuBinding *buffers,
                   size_t buffer_count, MuyuNpuExecution *execution) {
    if (hdr->n_tensors != tensor_count || hdr->n_ops != op_count || buffer_count > UINT32_MAX)
        return -EINVAL;
    MuyuHexagonCapabilities caps = {.board_configured = 1, .hmx_supported = 1};
    GraphRun g = {.hdr = hdr, .ops = ops, .tensors = tensors, .group = group};
    int rc = prepare_graph(&g, buffers, (uint32_t)buffer_count, &caps);
    // Large image convolutions span more than one execution budget.
    while (!rc && g.stats.completed_ops < hdr->n_ops)
        rc = graph_steps(&g, model_tile, group, MappedSlice);
    *execution = g.stats;
    finish_graph(&g, !rc && g.stats.completed_ops == hdr->n_ops);
    return rc;
}

int muyu_npu_execute_batch(MuyuNpuBatch **slot, const char *module, const MuyuNpuGraphHdr *hdr,
                           const MuyuNpuGraphTensor *tensors, size_t tensor_count,
                           const MuyuNpuGraphOp *ops, size_t op_count, const MuyuNpuBinding *buffers,
                           size_t buffer_count, MuyuNpuExecution *execution) {
    (void)module;
    if (slot) ++host_inline_sessions;
    return execute(NULL, hdr, tensors, tensor_count, ops, op_count, buffers, buffer_count, execution);
}

int muyu_npu_execute_mapped_batch(MuyuNpuBatch **slot, const char *module, const MuyuNpuGraphHdr *hdr,
                                  const MuyuNpuGraphTensor *tensors, size_t tensor_count,
                                  const MuyuNpuGraphOp *ops, size_t op_count, const MuyuNpuBinding *buffers,
                                  size_t buffer_count, MuyuNpuExecution *execution) {
    (void)module;
    if (!slot) return -EINVAL;
    ++host_mapped_graphs;
    HmxGroup group = {.pipeline = complete_bank};
    group.mapped = calloc(1, sizeof(*group.mapped));
    group.active = calloc(HmxMappedLimit, sizeof(*group.active));
    int rc = (!group.mapped || !group.active) ? -ENOMEM :
        execute(&group, hdr, tensors, tensor_count, ops, op_count, buffers, buffer_count, execution);
    free(group.active);
    free(group.mapped);
    return rc;
}
