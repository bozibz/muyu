/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * muyu_npu_graph.h: Clean-room Hexagon NPU graph IR and runtime capability
 * descriptor for Xiaomi Pad 7 Pro ("muyu", SM8635).
 *
 * ZERO HARDWARE GUESSING:
 * SM8635 Hexagon ISA version, VTCM size, HMX support, and
 * fastrpc_shell_unsigned_3 availability default to 0 (unverified) and MUST be
 * queried at runtime from MuyuCdspStatus / DSP sysinfo:
 *   待对照 muyu 实时 FDT/厂商模块核实
 * Graph validation fails closed whenever a graph requests VTCM, HMX, or a
 * minimum Hexagon ISA version that is unconfigured or unavailable.
 */
#ifndef MUYU_NPU_GRAPH_H
#define MUYU_NPU_GRAPH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "MuyuCdspAbi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MUYU_NPU_GRAPH_MAGIC       0x4D594752u /* "MYGR" */
#define MUYU_NPU_GRAPH_VERSION     1u
#define MUYU_NPU_GRAPH_MAX_TENSORS 1024u
#define MUYU_NPU_GRAPH_MAX_OPS     1024u
#define MUYU_NPU_GRAPH_UNUSED_TID  0xFFFFu

/* Tensor backing location */
typedef enum {
    MUYU_NPU_TLOC_EXT_BUF    = 0u, /* external mapped buffer ext_idx + byte_offset */
    MUYU_NPU_TLOC_VTCM_ARENA = 1u, /* VTCM tensor arena + byte_offset */
} MuyuNpuTensorLoc;

/* Tensor element / layout dtype */
typedef enum {
    MUYU_NPU_DTYPE_FP16            = 0u,
    MUYU_NPU_DTYPE_FP32            = 1u,
    MUYU_NPU_DTYPE_INT8            = 2u,
    MUYU_NPU_DTYPE_UINT8           = 3u,
    MUYU_NPU_DTYPE_HMX_F16_PREPACK = 4u,
    MUYU_NPU_DTYPE_INT32           = 5u,
    MUYU_NPU_DTYPE_HMX_TILE_NC     = 6u,
} MuyuNpuDtype;

/* Fused activation codes */
typedef enum {
    MUYU_NPU_ACT_NONE      = 0u,
    MUYU_NPU_ACT_RELU      = 1u,
    MUYU_NPU_ACT_RELU6     = 2u,
    MUYU_NPU_ACT_SILU      = 3u,
    MUYU_NPU_ACT_GELU      = 4u,
    MUYU_NPU_ACT_SIGMOID   = 5u,
    MUYU_NPU_ACT_HARDSWISH = 6u,
    MUYU_NPU_ACT_TANH      = 7u,
    MUYU_NPU_ACT_NEG       = 8u,
    MUYU_NPU_ACT_ABS       = 9u,
    MUYU_NPU_ACT_SQRT      = 10u,
    MUYU_NPU_ACT_RSQRT     = 11u,
    MUYU_NPU_ACT_EXP       = 12u,
} MuyuNpuActCode;

/* Graph opcodes */
typedef enum {
    MUYU_NPU_GOP_INVALID      = 0u,
    MUYU_NPU_GOP_GEMM_F16     = 1u,
    MUYU_NPU_GOP_GEMM_W8A8    = 2u,
    MUYU_NPU_GOP_CONV2D_F16   = 3u,
    MUYU_NPU_GOP_DWCONV3_F16  = 4u,
    MUYU_NPU_GOP_BINARY_EW    = 5u,
    MUYU_NPU_GOP_UNARY_ACT    = 6u,
    MUYU_NPU_GOP_NORM         = 7u,
    MUYU_NPU_GOP_SOFTMAX      = 8u, /* FP16 row-wise, params = {rows, channels} */
    MUYU_NPU_GOP_POOL         = 9u,
    MUYU_NPU_GOP_RESIZE       = 10u,
    MUYU_NPU_GOP_CONCAT       = 11u,
    MUYU_NPU_GOP_RESHAPE_CPY  = 12u, /* FP16 HWC -> flat HWC, params = {h,w,c} */
    MUYU_NPU_GOP_TRANSPOSE    = 13u, /* FP16 HWC -> flat CHW, params = {h,w,c} */
    MUYU_NPU_GOP_MATMUL_BATCH = 14u,
    MUYU_NPU_GOP_SLICE        = 15u,
    MUYU_NPU_GOP_TILE         = 16u,
    MUYU_NPU_GOP_REDUCE       = 17u,
    MUYU_NPU_GOP_GATHER       = 18u,
    MUYU_NPU_GOP_CMP_SELECT   = 19u,
    MUYU_NPU_GOP_PAD          = 20u,
    MUYU_NPU_GOP_IM2COL       = 21u,
    MUYU_NPU_GOP_MAX          = 21u,
} MuyuNpuOpCode;

/* Spatial staging operations use [height * width, channels] FP16 matrices.
 * params[0..2] = height, width, channels. IM2COL emits 3x3 patches (params[3] flags: MATCH_SIZE
 * for SAME upper zero padding, STRIDE2 for decimation, default valid stride 1)
 * in channel, y, x order. POINT_STRIDE2 instead selects one HWC pixel
 * at each even row and column for a 1x1 projection. POOL uses 2x2 windows with stride 2 and params[3]
 * specifies the reduction. GLOBAL_AVG or GLOBAL_MAX reduces all rows to one channel vector.
 * These operations do not increment HMX counters. */
/* UNARY_ACT with act=GELU uses matching rank-two FP16 tensors.
 * params[0] selects the formula. Other parameters must be zero. */
enum {
    MUYU_GELU_EXACT = 1,
    MUYU_GELU_TANH = 2,
    MUYU_GELU_SIGMOID = 3,
};

/* BINARY_EW accepts two identical FP16 shapes and params[0] = ADD.
 * No broadcasting. Other parameters and flags must be zero. */
enum { MUYU_EW_ADD = 1 };
enum { MUYU_PATCH_MATCH_SIZE = 1, MUYU_PATCH_STRIDE2 = 2, MUYU_PATCH_POINT_STRIDE2 = 6 };
enum { MUYU_POOL_AVG = 1, MUYU_POOL_MAX = 2, MUYU_POOL_GLOBAL_AVG = 4, MUYU_POOL_GLOBAL_MAX = 5 };

/* Per-op flags */
#define MUYU_NPU_OP_FLAG_TRANSB      (1u << 0)
#define MUYU_NPU_OP_FLAG_B_PREPACKED (1u << 1)
#define MUYU_NPU_OP_FLAG_HAS_BIAS    (1u << 2)
#define MUYU_NPU_OP_FLAG_FORCE_HVX   (1u << 3)
#define MUYU_NPU_OP_FLAG_REQUIRE_HMX (1u << 4)
#define MUYU_NPU_OP_FLAG_NHWC        (1u << 5)

/* Graph header flags */
#define MUYU_NPU_GRAPH_FLAG_PROFILE  (1u << 0)

/*
 * Runtime Hexagon/CDSP capability descriptor.
 * All hardware fields default to 0 (unverified) on SM8635 ("muyu") until
 * queried from MuyuCdspStatus / DSP runtime probe:
 *   待对照 muyu 实时 FDT/厂商模块核实
 */
typedef struct {
    uint32_t hexagon_isa_version;        /* 待对照 muyu 实时 FDT/厂商模块核实 */
    uint32_t reserved0;
    uint64_t vtcm_size_bytes;            /* 待对照 muyu 实时 FDT/厂商模块核实 */
    uint8_t  hmx_supported;              /* 待对照 muyu 实时 FDT/厂商模块核实 */
    uint8_t  hvx_128b_supported;         /* 待对照 muyu 实时 FDT/厂商模块核实 */
    uint8_t  unsigned_pd_shell_verified; /* fastrpc_shell_unsigned_3: 待对照 muyu 实时 FDT/厂商模块核实 */
    uint8_t  board_configured;           /* populated from MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED */
    uint8_t  dma_coherent;               /* populated from MUYU_CDSP_STATUS_FLAG_DMA_COHERENT */
    uint8_t  reserved1[3];
} MuyuHexagonCapabilities;

/* Graph wire header (32 bytes) */
typedef struct {
    uint32_t magic;           /* MUYU_NPU_GRAPH_MAGIC */
    uint32_t version;         /* MUYU_NPU_GRAPH_VERSION */
    uint32_t n_tensors;
    uint32_t n_ops;
    uint32_t arena_bytes;     /* VTCM arena bytes required (0 = no VTCM needed) */
    uint32_t flags;
    uint32_t min_isa_version; /* 0 = any verified ISA; >0 = minimum Hexagon ISA rev */
    uint32_t reserved;
} MuyuNpuGraphHdr;

/* Graph tensor descriptor (32 bytes) */
typedef struct {
    uint16_t loc;         /* MuyuNpuTensorLoc */
    uint16_t dtype;       /* MuyuNpuDtype */
    uint32_t ext_idx;     /* external buffer index when loc == MUYU_NPU_TLOC_EXT_BUF */
    uint32_t byte_offset; /* byte offset in external buffer or VTCM arena */
    uint32_t byte_size;   /* byte size of tensor storage */
    uint32_t dims[4];     /* logical dimensions, e.g. [N, C, H, W] */
} MuyuNpuGraphTensor;

/* Graph op descriptor (68 bytes) */
typedef struct {
    uint16_t opcode;      /* MuyuNpuOpCode */
    uint16_t flags;       /* MUYU_NPU_OP_FLAG_* */
    uint16_t act;         /* MuyuNpuActCode */
    uint16_t n_inputs;    /* 1..4 */
    uint16_t in[4];       /* input tensor IDs (MUYU_NPU_GRAPH_UNUSED_TID if unused) */
    uint16_t out;         /* output tensor ID */
    uint16_t reserved;
    uint32_t params[12];  /* op-specific parameters */
} MuyuNpuGraphOp;

MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuHexagonCapabilities) == 24u, "MuyuHexagonCapabilities size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuNpuGraphHdr) == 32u, "MuyuNpuGraphHdr size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuNpuGraphTensor) == 32u, "MuyuNpuGraphTensor size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuNpuGraphOp) == 68u, "MuyuNpuGraphOp size mismatch");

/* Validation result codes */
typedef enum {
    MUYU_NPU_GRAPH_OK                     = 0,
    MUYU_NPU_GRAPH_ERR_INVAL              = -1,
    MUYU_NPU_GRAPH_ERR_BAD_MAGIC          = -2,
    MUYU_NPU_GRAPH_ERR_BAD_VERSION        = -3,
    MUYU_NPU_GRAPH_ERR_LIMIT              = -4,
    MUYU_NPU_GRAPH_ERR_UNCONFIGURED_BOARD = -5,
    MUYU_NPU_GRAPH_ERR_VTCM_UNCONFIGURED  = -6,
    MUYU_NPU_GRAPH_ERR_VTCM_OVERFLOW      = -7,
    MUYU_NPU_GRAPH_ERR_HMX_UNAVAILABLE    = -8,
    MUYU_NPU_GRAPH_ERR_ISA_UNSUPPORTED    = -9,
    MUYU_NPU_GRAPH_ERR_BAD_TENSOR         = -10,
    MUYU_NPU_GRAPH_ERR_BAD_OP             = -11,
} MuyuNpuGraphStatus;

typedef struct {
    MuyuNpuGraphStatus code;
    uint32_t           failing_index;
} MuyuNpuGraphValidateErr;

/*
 * Default SM8635 ("muyu") Hexagon capabilities: strictly zeroed/unverified
 * until runtime status and FDT/vendor modules are confirmed.
 */
static inline MuyuHexagonCapabilities muyu_hexagon_caps_default_sm8635(void)
{
    MuyuHexagonCapabilities caps;
    caps.hexagon_isa_version        = 0u; /* 待对照 muyu 实时 FDT/厂商模块核实 */
    caps.reserved0                  = 0u;
    caps.vtcm_size_bytes            = 0u; /* 待对照 muyu 实时 FDT/厂商模块核实 */
    caps.hmx_supported              = 0u; /* 待对照 muyu 实时 FDT/厂商模块核实 */
    caps.hvx_128b_supported         = 0u; /* 待对照 muyu 实时 FDT/厂商模块核实 */
    caps.unsigned_pd_shell_verified = 0u; /* 待对照 muyu 实时 FDT/厂商模块核实 */
    caps.board_configured           = 0u;
    caps.dma_coherent               = 0u;
    caps.reserved1[0]               = 0u;
    caps.reserved1[1]               = 0u;
    caps.reserved1[2]               = 0u;
    return caps;
}

/*
 * Populate runtime capability descriptor from a live MuyuCdspStatus snapshot
 * plus optional runtime DSP sysinfo query results.
 */
static inline MuyuHexagonCapabilities muyu_hexagon_caps_from_status(
    const MuyuCdspStatus *status,
    uint32_t queried_isa_version,
    uint8_t queried_hvx_128b,
    uint8_t queried_unsigned_shell)
{
    MuyuHexagonCapabilities caps = muyu_hexagon_caps_default_sm8635();
    if (!status || status->abi_version != MUYU_CDSP_ABI_VERSION) {
        return caps;
    }
    caps.board_configured = (status->flags & MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED) ? 1u : 0u;
    if (!caps.board_configured || status->boot_state != MuyuCdspBootReady) {
        return caps;
    }
    caps.vtcm_size_bytes            = status->vtcm_size_bytes;
    caps.hmx_supported              = (status->flags & MUYU_CDSP_STATUS_FLAG_HMX_PRESENT) ? 1u : 0u;
    caps.dma_coherent               = (status->flags & MUYU_CDSP_STATUS_FLAG_DMA_COHERENT) ? 1u : 0u;
    caps.hexagon_isa_version        = queried_isa_version;
    caps.hvx_128b_supported         = queried_hvx_128b ? 1u : 0u;
    caps.unsigned_pd_shell_verified = queried_unsigned_shell ? 1u : 0u;
    return caps;
}

static inline bool muyu_npu_dtype_requires_hmx(uint16_t dtype)
{
    return (dtype == (uint16_t)MUYU_NPU_DTYPE_HMX_F16_PREPACK) ||
           (dtype == (uint16_t)MUYU_NPU_DTYPE_HMX_TILE_NC);
}

static inline bool muyu_npu_dtype_valid(uint16_t dtype)
{
    return dtype <= (uint16_t)MUYU_NPU_DTYPE_HMX_TILE_NC;
}

/*
 * Fail-closed graph validator against runtime Hexagon capabilities.
 */
static inline MuyuNpuGraphStatus muyu_npu_graph_validate(
    const MuyuNpuGraphHdr *hdr,
    const MuyuNpuGraphTensor *tensors,
    const MuyuNpuGraphOp *ops,
    const MuyuHexagonCapabilities *caps,
    uint32_t num_ext_bufs,
    MuyuNpuGraphValidateErr *out_err)
{
    MuyuNpuGraphValidateErr err = { MUYU_NPU_GRAPH_OK, 0u };

    if (!hdr || !tensors || !ops || !caps) {
        err.code = MUYU_NPU_GRAPH_ERR_INVAL;
        goto done;
    }
    if (hdr->magic != MUYU_NPU_GRAPH_MAGIC) {
        err.code = MUYU_NPU_GRAPH_ERR_BAD_MAGIC;
        goto done;
    }
    if (hdr->version != MUYU_NPU_GRAPH_VERSION) {
        err.code = MUYU_NPU_GRAPH_ERR_BAD_VERSION;
        goto done;
    }
    if (hdr->n_tensors == 0u || hdr->n_ops == 0u ||
        hdr->n_tensors > MUYU_NPU_GRAPH_MAX_TENSORS ||
        hdr->n_ops > MUYU_NPU_GRAPH_MAX_OPS) {
        err.code = MUYU_NPU_GRAPH_ERR_LIMIT;
        goto done;
    }

    /* Fail-closed hardware readiness gate */
    if (!caps->board_configured) {
        err.code = MUYU_NPU_GRAPH_ERR_UNCONFIGURED_BOARD;
        goto done;
    }
    if (hdr->min_isa_version > 0u &&
        (caps->hexagon_isa_version == 0u || caps->hexagon_isa_version < hdr->min_isa_version)) {
        err.code = MUYU_NPU_GRAPH_ERR_ISA_UNSUPPORTED;
        goto done;
    }
    if (hdr->arena_bytes > 0u) {
        if (caps->vtcm_size_bytes == 0u) {
            err.code = MUYU_NPU_GRAPH_ERR_VTCM_UNCONFIGURED;
            goto done;
        }
        if ((uint64_t)hdr->arena_bytes > caps->vtcm_size_bytes) {
            err.code = MUYU_NPU_GRAPH_ERR_VTCM_OVERFLOW;
            goto done;
        }
    }

    /* Validate tensors */
    for (uint32_t i = 0u; i < hdr->n_tensors; ++i) {
        const MuyuNpuGraphTensor *t = &tensors[i];
        if (!muyu_npu_dtype_valid(t->dtype) || t->byte_size == 0u) {
            err.code = MUYU_NPU_GRAPH_ERR_BAD_TENSOR;
            err.failing_index = i;
            goto done;
        }
        if (muyu_npu_dtype_requires_hmx(t->dtype) && !caps->hmx_supported) {
            err.code = MUYU_NPU_GRAPH_ERR_HMX_UNAVAILABLE;
            err.failing_index = i;
            goto done;
        }
        if (t->loc == (uint16_t)MUYU_NPU_TLOC_EXT_BUF) {
            if (t->ext_idx >= num_ext_bufs) {
                err.code = MUYU_NPU_GRAPH_ERR_BAD_TENSOR;
                err.failing_index = i;
                goto done;
            }
            if ((uint64_t)t->byte_offset + (uint64_t)t->byte_size < (uint64_t)t->byte_offset) {
                err.code = MUYU_NPU_GRAPH_ERR_BAD_TENSOR;
                err.failing_index = i;
                goto done;
            }
        } else if (t->loc == (uint16_t)MUYU_NPU_TLOC_VTCM_ARENA) {
            if (caps->vtcm_size_bytes == 0u) {
                err.code = MUYU_NPU_GRAPH_ERR_VTCM_UNCONFIGURED;
                err.failing_index = i;
                goto done;
            }
            if (hdr->arena_bytes == 0u) {
                err.code = MUYU_NPU_GRAPH_ERR_VTCM_OVERFLOW;
                err.failing_index = i;
                goto done;
            }
            const uint64_t end = (uint64_t)t->byte_offset + (uint64_t)t->byte_size;
            if (end < (uint64_t)t->byte_offset || end > (uint64_t)hdr->arena_bytes) {
                err.code = MUYU_NPU_GRAPH_ERR_VTCM_OVERFLOW;
                err.failing_index = i;
                goto done;
            }
        } else {
            err.code = MUYU_NPU_GRAPH_ERR_BAD_TENSOR;
            err.failing_index = i;
            goto done;
        }
    }

    /* Validate ops */
    for (uint32_t i = 0u; i < hdr->n_ops; ++i) {
        const MuyuNpuGraphOp *op = &ops[i];
        if (op->opcode == (uint16_t)MUYU_NPU_GOP_INVALID ||
            op->opcode > (uint16_t)MUYU_NPU_GOP_MAX) {
            err.code = MUYU_NPU_GRAPH_ERR_BAD_OP;
            err.failing_index = i;
            goto done;
        }
        if ((op->flags & MUYU_NPU_OP_FLAG_REQUIRE_HMX) != 0u && !caps->hmx_supported) {
            err.code = MUYU_NPU_GRAPH_ERR_HMX_UNAVAILABLE;
            err.failing_index = i;
            goto done;
        }
        if (op->act > (uint16_t)MUYU_NPU_ACT_EXP) {
            err.code = MUYU_NPU_GRAPH_ERR_BAD_OP;
            err.failing_index = i;
            goto done;
        }
        if (op->n_inputs == 0u || op->n_inputs > 4u || op->out >= hdr->n_tensors) {
            err.code = MUYU_NPU_GRAPH_ERR_BAD_OP;
            err.failing_index = i;
            goto done;
        }
        for (uint32_t k = 0u; k < op->n_inputs; ++k) {
            if (op->in[k] >= hdr->n_tensors) {
                err.code = MUYU_NPU_GRAPH_ERR_BAD_OP;
                err.failing_index = i;
                goto done;
            }
        }
        for (uint32_t k = op->n_inputs; k < 4u; ++k) {
            if (op->in[k] != MUYU_NPU_GRAPH_UNUSED_TID) {
                err.code = MUYU_NPU_GRAPH_ERR_BAD_OP;
                err.failing_index = i;
                goto done;
            }
        }
    }

done:
    if (out_err) *out_err = err;
    return err.code;
}

/* Local process bindings, not part of the wire format. Storage stays
 * valid for the entire synchronous call. Results are published only on
 * successful teardown. Each tensor has a distinct storage range. */
typedef struct {
    void *data;
    size_t bytes;
} MuyuNpuBinding;

typedef struct {
    uint64_t hmx_calls;
    uint32_t sessions;
    uint32_t completed_ops;
} MuyuNpuExecution;

/* Execute ordered dense GEMM_F16 (split) and GEMM_W8A8 (signed) operations.
 * params[0..2] = M,N,K. Supports TRANSB, HAS_BIAS (1xN), REQUIRE_HMX
 * and optional ReLU. IM2COL, POOL, GELU and BINARY_EW stage FP16 tensors on
 * the host. Input and output lengths are in descriptor counts. */
int muyu_npu_execute_graph(const char *module, const MuyuNpuGraphHdr *hdr,
                           const MuyuNpuGraphTensor *tensors, size_t tensor_count,
                           const MuyuNpuGraphOp *ops, size_t op_count,
                           const MuyuNpuBinding *buffers, size_t buffer_count,
                           MuyuNpuExecution *execution);

/* Worker-only single-threaded streaming. Start with a NULL slot. A live
 * batch owns the process compute lock. End before idle, model switches,
 * other compute calls or thread exit. Each successful frame is published
 * independently. Check end_batch for deferred shutdown errors. */
typedef struct MuyuNpuBatch MuyuNpuBatch;
uint64_t muyu_npu_clean_batch_exits(void);
uint64_t muyu_npu_batch_rpcs(void);
int muyu_npu_end_batch(MuyuNpuBatch **slot);
int muyu_npu_execute_batch(MuyuNpuBatch **slot, const char *module, const MuyuNpuGraphHdr *hdr,
                           const MuyuNpuGraphTensor *tensors, size_t tensor_count,
                           const MuyuNpuGraphOp *ops, size_t op_count, const MuyuNpuBinding *buffers,
                           size_t buffer_count, MuyuNpuExecution *execution);

/* Requires a matching DSP module with method 11. Uses three session-owned
 * DMA buffers of 224 products each. No implicit inline fallback. */
int muyu_npu_execute_mapped_batch(MuyuNpuBatch **slot, const char *module, const MuyuNpuGraphHdr *hdr,
                           const MuyuNpuGraphTensor *tensors, size_t tensor_count,
                           const MuyuNpuGraphOp *ops, size_t op_count, const MuyuNpuBinding *buffers,
                           size_t buffer_count, MuyuNpuExecution *execution);

#ifdef __cplusplus
}
#endif

#endif /* MUYU_NPU_GRAPH_H */
