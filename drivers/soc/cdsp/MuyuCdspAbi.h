/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MuyuCdspAbi.h: Clean-room versioned FastRPC / CDSP user-client ABI for
 * Xiaomi Pad 7 Pro ("muyu", SM8635) CDSP/NPU skeleton.
 *
 * All wire/user-client structs are fixed-size, naturally aligned with explicit
 * padding, and validated via compile-time size assertions.
 */
#ifndef MUYU_CDSP_ABI_H
#define MUYU_CDSP_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MUYU_CDSP_SERVICE_NAME     "MuyuCdsp"
#define MUYU_CDSP_ABI_VERSION      1u
#define MUYU_CDSP_MAX_INVOKE_ARGS  16u
#define MUYU_CDSP_COMM_MAX         32u

#if defined(__cplusplus)
#define MUYU_CDSP_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define MUYU_CDSP_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

/* User-client selector IDs */
typedef enum {
    MuyuCdspMethodStatus     = 0u,
    MuyuCdspMethodStats      = 1u,
    MuyuCdspMethodInitAttach = 2u,
    MuyuCdspMethodInitCreate = 3u,
    MuyuCdspMethodMmap       = 4u,
    MuyuCdspMethodMunmap     = 5u,
    MuyuCdspMethodInvoke     = 6u,
    MuyuCdspMethodPerfVote   = 7u,
    MuyuCdspMethodClose      = 8u,
    MuyuCdspMethodCount      = 9u,
} MuyuCdspMethod;

/* Protection domain modes */
typedef enum {
    MuyuCdspPdRoot    = 0u,
    MuyuCdspPdUser    = 1u,
    MuyuCdspPdSensors = 2u,
} MuyuCdspPdMode;

/* Boot state machine stages reported in ABI status */
typedef enum {
    MuyuCdspBootOff        = 0u,
    MuyuCdspBootWaitingVpu = 1u,
    MuyuCdspBootPasAuth    = 2u,
    MuyuCdspBootGlinkUp    = 3u,
    MuyuCdspBootReady      = 4u,
    MuyuCdspBootFaulted    = 5u,
} MuyuCdspBootState;

/* Context creation attributes & defaults */
#define MUYU_CDSP_ATTR_UNSIGNED_MODULE    (1u << 3)
#define MUYU_CDSP_DEFAULT_INIT_MEM_BYTES  (2u * 1024u * 1024u)

/* Buffer mapping flags */
#define MUYU_CDSP_MEM_FLAG_HEAP       (1u << 5) /* UserPD ADD_PAGES, DSP only */
#define MUYU_CDSP_MEM_FLAG_CONTIG      (1u << 0)
#define MUYU_CDSP_MEM_FLAG_STATIC_RO   (1u << 1)
#define MUYU_CDSP_MEM_FLAG_DSP_ONLY    (1u << 2)
#define MUYU_CDSP_MEM_FLAG_IMPORT_USER (1u << 3)
#define MUYU_CDSP_MEM_FLAG_DSP_MAP     (1u << 4) /* Require persistent DSP MEM_MAP */

/* Status capability flags */
#define MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED (1u << 0)
#define MUYU_CDSP_STATUS_FLAG_VPU_GATE_PASSED  (1u << 1)
#define MUYU_CDSP_STATUS_FLAG_GLINK_UP         (1u << 2)
#define MUYU_CDSP_STATUS_FLAG_DMA_COHERENT     (1u << 3)
#define MUYU_CDSP_STATUS_FLAG_MXC_PRESERVED    (1u << 4)
#define MUYU_CDSP_STATUS_FLAG_HMX_PRESENT      (1u << 5)
#define MUYU_CDSP_STATUS_FLAG_UNSIGNED_PD      (1u << 6)

/*
 * FastRPC DSP capability attribute indices (HANDLE_UTILITIES=2, method 0,
 * SC(0, 1, 1)). Note the wire off-by-one: index 0 (DomainSupport) is HLOS-local,
 * so the DSP writes attr[1..N] into out[0..N-1].
 */
typedef enum {
    MuyuCdspAttrDomainSupport     = 0u,  /* HLOS-local */
    MuyuCdspAttrUnsignedPdSupport = 1u,  /* wire out[0] */
    MuyuCdspAttrHvxSupport64B     = 2u,  /* wire out[1] */
    MuyuCdspAttrHvxSupport128B    = 3u,  /* wire out[2] */
    MuyuCdspAttrVtcmPage          = 4u,  /* wire out[3] (bytes) */
    MuyuCdspAttrVtcmCount         = 5u,  /* wire out[4] */
    MuyuCdspAttrArchVer           = 6u,  /* wire out[5] */
    MuyuCdspAttrHmxSupportDepth   = 7u,  /* wire out[6] */
    MuyuCdspAttrHmxSupportSpatial = 8u,  /* wire out[7] */
    MuyuCdspAttrAsyncFastrpc      = 9u,  /* wire out[8] */
    MuyuCdspAttrStatusNotify      = 10u, /* wire out[9] */
} MuyuCdspDspAttr;

/* Init: attach to an existing static PD (e.g., root PD) */
typedef struct {
    uint32_t abi_version;
    uint32_t pd_mode;      /* MuyuCdspPdMode */
    uint32_t flags;
    uint32_t reserved;
} MuyuCdspInitAttachIn;

typedef struct {
    int32_t  status;
    int32_t  dsp_ret;
    uint32_t ctx_id;
    uint32_t cb_reg;
    int32_t  client_id;
    uint32_t reserved;
} MuyuCdspInitAttachOut;

/* Init: create a dynamic user PD (unsigned/signed shell) */
typedef struct {
    uint32_t abi_version;
    uint32_t shell_len;
    uint64_t shell_user_va;
    uint32_t attrs;
    uint32_t sig_len;
    uint32_t init_mem_bytes;
    uint32_t reserved;
    char     comm[MUYU_CDSP_COMM_MAX];
} MuyuCdspInitCreateIn;

typedef struct {
    int32_t  status;
    int32_t  dsp_ret;
    uint32_t ctx_id;
    uint32_t cb_reg;
    int32_t  client_id;
    uint32_t reserved;
} MuyuCdspInitCreateOut;

/* Buffer mmap / allocation */
typedef struct {
    uint32_t ctx_id;
    uint32_t flags;        /* MUYU_CDSP_MEM_FLAG_* */
    uint64_t size;
    uint64_t user_va;      /* optional when MUYU_CDSP_MEM_FLAG_IMPORT_USER */
    uint32_t align;        /* 0 -> default 4 KiB; >= 2 MiB requests 2 MiB alignment */
    uint32_t reserved;
} MuyuCdspMmapIn;

typedef struct {
    int32_t  status;
    uint32_t buf_id;
    union {
        uint64_t dsp_iova;
        uint64_t dsp_va; /* HEAP only: address returned by INIT_MMAP */
    };
    uint64_t aligned_size;
    uint32_t cpu_token;
    uint32_t reserved;
} MuyuCdspMmapOut;

/* Buffer munmap / release */
typedef struct {
    uint32_t ctx_id;
    uint32_t buf_id;
} MuyuCdspMunmapIn;

typedef struct {
    int32_t  status;
    uint32_t reserved;
} MuyuCdspMunmapOut;

/* FastRPC invoke argument descriptor */
typedef struct {
    uint64_t ptr_or_offset; /* inline user VA when buf_id == 0, else byte offset inside buf_id */
    uint64_t length;
    uint32_t buf_id;        /* 0 = inline copy, non-zero = mapped DMA buffer ID */
    uint32_t attr;
} MuyuCdspInvokeArg;

/* FastRPC invoke request & response */
typedef struct {
    uint32_t          ctx_id;
    uint32_t          handle;
    uint32_t          sc;
    uint32_t          timeout_ms;
    uint32_t          flags;
    uint32_t          reserved;
    MuyuCdspInvokeArg args[MUYU_CDSP_MAX_INVOKE_ARGS];
} MuyuCdspInvokeIn;

typedef struct {
    int32_t  status;
    int32_t  dsp_ret;
    uint64_t tx_ctx;
} MuyuCdspInvokeOut;

/* Performance vote request (NSP rail boost; never lowers shared mxc.lvl) */
typedef struct {
    uint32_t enable;       /* 1 = boost NSP floor, 0 = release NSP boost */
    uint32_t nsp_level;    /* 0 = board default perf level */
} MuyuCdspPerfVoteIn;

/* Explicit session close request & response */
typedef struct {
    uint32_t ctx_id;
    uint32_t reserved;
} MuyuCdspCloseIn;

typedef struct {
    int32_t  status;
    uint32_t reserved;
} MuyuCdspCloseOut;

/* Live driver status snapshot */
typedef struct {
    uint32_t abi_version;
    uint32_t boot_state;        /* MuyuCdspBootState */
    uint32_t flags;             /* MUYU_CDSP_STATUS_FLAG_* */
    int32_t  last_error;
    uint32_t active_contexts;
    uint32_t active_buffers;
    uint32_t active_invokes;
    uint32_t cb_count;
    uint64_t mapped_bytes;
    uint64_t vtcm_size_bytes;
} MuyuCdspStatus;

/* Monotonic operational counters */
typedef struct {
    uint32_t abi_version;
    uint32_t reserved;
    uint64_t boot_attempts;
    uint64_t boot_successes;
    uint64_t fault_count;
    uint64_t invoke_total;
    uint64_t invoke_ok;
    uint64_t invoke_err;
    uint64_t mmap_total;
    uint64_t munmap_total;
    uint64_t mxc_preserved_teardowns;
    uint64_t vpu_gate_rejections;
} MuyuCdspStats;

/* Fixed-size ABI assertions */
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuCdspInitAttachIn)  == 16u,  "MuyuCdspInitAttachIn size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuCdspInitAttachOut) == 24u,  "MuyuCdspInitAttachOut size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuCdspInitCreateIn)  == 64u,  "MuyuCdspInitCreateIn size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuCdspInitCreateOut) == 24u,  "MuyuCdspInitCreateOut size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuCdspMmapIn)        == 32u,  "MuyuCdspMmapIn size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuCdspMmapOut)       == 32u,  "MuyuCdspMmapOut size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuCdspMunmapIn)      == 8u,   "MuyuCdspMunmapIn size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuCdspMunmapOut)     == 8u,   "MuyuCdspMunmapOut size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuCdspInvokeArg)     == 24u,  "MuyuCdspInvokeArg size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuCdspInvokeIn)      == 408u, "MuyuCdspInvokeIn size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuCdspInvokeOut)     == 16u,  "MuyuCdspInvokeOut size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuCdspPerfVoteIn)    == 8u,   "MuyuCdspPerfVoteIn size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuCdspCloseIn)       == 8u,   "MuyuCdspCloseIn size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuCdspCloseOut)      == 8u,   "MuyuCdspCloseOut size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuCdspStatus)        == 48u,  "MuyuCdspStatus size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuCdspStats)         == 88u,  "MuyuCdspStats size mismatch");

/* Ensure every ABI struct stays well within the 2 KiB stack frame budget */
MUYU_CDSP_STATIC_ASSERT(sizeof(MuyuCdspInvokeIn) <= 1024u, "MuyuCdspInvokeIn too large for inline transport");

#ifdef __cplusplus
}
#endif

#endif /* MUYU_CDSP_ABI_H */
