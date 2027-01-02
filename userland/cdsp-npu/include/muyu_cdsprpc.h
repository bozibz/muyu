/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * muyu_cdsprpc.h: Clean-room C11 FastRPC userland client speaking Track 4C
 * drivers/soc/cdsp/MuyuCdspAbi.h with pluggable IOUserClient / mock transport.
 *
 * ZERO HARDWARE GUESSING:
 * SM8635 Hexagon ISA version, VTCM size, HMX support, and
 * fastrpc_shell_unsigned_3 availability are NEVER hardcoded:
 *   待对照 muyu 实时 FDT/厂商模块核实
 */
#ifndef MUYU_CDSPRPC_H
#define MUYU_CDSPRPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "MuyuCdspAbi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Additive MuyuCdspAbi.h v1 constants (guarded for cross-worktree build alignment) */
#ifndef MUYU_CDSP_MEM_FLAG_DSP_MAP
#define MUYU_CDSP_MEM_FLAG_DSP_MAP       (1u << 4)
#endif
#ifndef MUYU_CDSP_STATUS_FLAG_UNSIGNED_PD
#define MUYU_CDSP_STATUS_FLAG_UNSIGNED_PD (1u << 6)
#endif
#ifndef MUYU_CDSP_DEFAULT_INIT_MEM_BYTES
#define MUYU_CDSP_DEFAULT_INIT_MEM_BYTES (2u * 1024u * 1024u)
#endif

/* Primary macOS IOKit service class name (with fallback to MUYU_CDSP_SERVICE_NAME) */
#define MUYU_CDSP_IOKIT_SERVICE_NAME "MuyuCdsp"

/* Standard SM8635 unsigned Compute PD shell locations & env override */
#define MUYU_CDSP_SHELL_PATH_ENV    "MUYU_CDSP_SHELL_PATH"
#define MUYU_CDSP_SHELL_PATH_SYSTEM \
    "/Library/Application Support/Muyu/firmware/cdsp/fastrpc_shell_unsigned_3"
#define MUYU_CDSP_SHELL_PATH_ESP \
    "/Volumes/MACOS_ESP/EFI/UniXNU/firmware/MuyuCdsp/fastrpc_shell_unsigned_3"
#define MUYU_CDSP_SHELL_PATH_VARDB \
    "/var/db/muyu-npu/fastrpc_shell_unsigned_3"

/* FastRPC domain identifiers */
#define ADSP_DOMAIN_ID 0u
#define MDSP_DOMAIN_ID 1u
#define SDSP_DOMAIN_ID 2u
#define CDSP_DOMAIN_ID 3u

/* FastRPC scalar encoding helpers */
#define MUYU_RPC_SCALARS_MAKEX(attr, method, in_bufs, out_bufs, in_h, out_h) \
    ((((uint32_t)(attr) & 0x7u) << 29) | (((uint32_t)(method) & 0x1Fu) << 24) | \
     (((uint32_t)(in_bufs) & 0xFFu) << 16) | (((uint32_t)(out_bufs) & 0xFFu) << 8) | \
     (((uint32_t)(in_h) & 0xFu) << 4) | ((uint32_t)(out_h) & 0xFu))

#define MUYU_RPC_SCALARS_MAKE(method, in_bufs, out_bufs) \
    MUYU_RPC_SCALARS_MAKEX(0u, (method), (in_bufs), (out_bufs), 0u, 0u)

#define MUYU_RPC_SC_METHOD(sc)     (((uint32_t)(sc) >> 24) & 0x1Fu)
#define MUYU_RPC_SC_INBUFS(sc)     (((uint32_t)(sc) >> 16) & 0xFFu)
#define MUYU_RPC_SC_OUTBUFS(sc)    (((uint32_t)(sc) >> 8)  & 0xFFu)
#define MUYU_RPC_SC_INHANDLES(sc)  (((uint32_t)(sc) >> 4)  & 0xFu)
#define MUYU_RPC_SC_OUTHANDLES(sc) ((uint32_t)(sc) & 0xFu)
#define MUYU_RPC_SC_TOTAL(sc) \
    (MUYU_RPC_SC_INBUFS(sc) + MUYU_RPC_SC_OUTBUFS(sc) + \
     MUYU_RPC_SC_INHANDLES(sc) + MUYU_RPC_SC_OUTHANDLES(sc))

/* Reserved FastRPC handles */
#define MUYU_RPC_HANDLE_REMOTECTL  0u
#define MUYU_RPC_HANDLE_INIT       1u
#define MUYU_RPC_HANDLE_UTILITIES  2u
#define MUYU_RPC_HANDLE_LISTENER   3u

/* Standard FastRPC DSP attribute array indices (index 0 is HLOS-filled DOMAIN_SUPPORT;
 * MUYU_RPC_HANDLE_UTILITIES method 0 writes indices 1..count into out[0..count-1]). */
#define MUYU_CDSP_DSP_ATTR_MAX                260u
#define MUYU_CDSP_DSP_ATTR_FALLBACK_COUNT     31u
#define MUYU_CDSP_ATTR_DOMAIN_SUPPORT         0u
#define MUYU_CDSP_ATTR_UNSIGNED_PD_SUPPORT    1u
#define MUYU_CDSP_ATTR_HVX_SUPPORT_64B        2u
#define MUYU_CDSP_ATTR_HVX_SUPPORT_128B       3u
#define MUYU_CDSP_ATTR_VTCM_PAGE              4u
#define MUYU_CDSP_ATTR_VTCM_COUNT             5u
#define MUYU_CDSP_ATTR_ARCH_VER               6u
#define MUYU_CDSP_ATTR_HMX_SUPPORT_DEPTH      7u
#define MUYU_CDSP_ATTR_HMX_SUPPORT_SPATIAL    8u
#define MUYU_CDSP_ATTR_ASYNC_FASTRPC_SUPPORT  9u
#define MUYU_CDSP_ATTR_STATUS_NOTIF_SUPPORT   10u
#define MUYU_CDSP_ATTR_AUDIO_PD_SUPPORT       11u

/* Default invoke timeout in milliseconds */
#define MUYU_CDSP_DEFAULT_TIMEOUT_MS 5000u

/* Maximum tracked buffers per userland session */
#define MUYU_CDSP_CLIENT_MAX_BUFS    256u

typedef struct muyu_cdsp_session muyu_cdsp_session_t;

/*
 * Pluggable transport vtable speaking MuyuCdspMethod selectors and ABI structs.
 */
typedef struct muyu_cdsp_transport_ops {
    int  (*open)(void *user_ctx, void **out_conn);
    void (*close)(void *user_ctx, void *conn);
    int  (*call)(void *user_ctx, void *conn, uint32_t selector,
                 const void *in_buf, size_t in_size,
                 void *out_buf, size_t *out_size);
    int  (*map_cpu_buf)(void *user_ctx, void *conn,
                        uint32_t cpu_token, uint64_t size, void **out_ptr);
    void (*unmap_cpu_buf)(void *user_ctx, void *conn,
                          uint32_t cpu_token, void *ptr, uint64_t size);
    void *user_ctx;
} muyu_cdsp_transport_ops_t;

/* Session creation configuration */
typedef struct {
    MuyuCdspPdMode                   pd_mode;
    bool                             unsigned_pd;      /* fastrpc_shell_unsigned_3: 待对照 muyu 实时 FDT/厂商模块核实 */
    const char                      *shell_path;       /* optional explicit shell path override (no X1E80100 hardcode) */
    const uint8_t                   *shell_bytes;      /* optional preloaded shell image (for host tests / embedded) */
    size_t                           shell_len;
    uint32_t                         init_mem_bytes;
    char                             comm[MUYU_CDSP_COMM_MAX];
    const muyu_cdsp_transport_ops_t *transport;        /* NULL => active default transport (IOKit on macOS) */
} muyu_cdsp_session_config_t;

/* Mapped CDSP buffer handle */
typedef struct {
    uint32_t buf_id;
    uint32_t cpu_token;
    uint32_t flags;
    uint32_t reserved;
    uint64_t size;
    uint64_t aligned_size;
    union { uint64_t dsp_iova; uint64_t dsp_va; };
    void    *cpu_ptr;
    bool     cpu_mapped;
} muyu_cdsp_buf_t;

/* FastRPC invoke argument descriptor */
typedef struct {
    void    *ptr;      /* user VA for inline arg (buf_id == 0), else NULL */
    uint64_t len;
    uint32_t buf_id;   /* 0 = inline copy, non-zero = mapped DMA buffer ID */
    uint32_t offset;   /* byte offset inside buf_id when buf_id != 0 */
    uint32_t attr;
} muyu_cdsp_arg_t;

/* FastRPC invoke completion info */
typedef struct {
    int32_t  status;
    int32_t  dsp_ret;
    uint64_t tx_ctx;
} muyu_cdsp_invoke_result_t;

/* Live DSP capability attributes returned by MUYU_RPC_HANDLE_UTILITIES method 0 */
typedef struct {
    bool     valid;
    uint32_t domain_support;
    uint32_t unsigned_pd_support;
    uint32_t hvx_support_64b;
    uint32_t hvx_support_128b;
    uint32_t vtcm_page_bytes;
    uint32_t vtcm_count;
    uint64_t vtcm_size_bytes;
    uint32_t arch_ver;
    uint32_t hmx_support_depth;
    uint32_t hmx_support_spatial;
    uint32_t attr_count;
    uint32_t raw_attrs[16];
} muyu_cdsp_dsp_info_t;

/* High-level capability snapshot returned by muyu_cdsp_get_caps() */
typedef struct {
    MuyuCdspStatus status;
    MuyuCdspStats  stats;
    bool           stats_valid;
    bool           board_configured;
    bool           vpu_gate_passed;
    bool           glink_up;
    bool           dma_coherent;
    bool           mxc_preserved;
    bool           hmx_present;
    bool           unsigned_pd_supported;
    bool           shell_found;
    char           shell_path[256];
} muyu_cdsp_caps_t;

/* Default IOUserClient transport speaking MuyuCdsp / MUYU_CDSP_SERVICE_NAME */
const muyu_cdsp_transport_ops_t *muyu_cdsp_transport_iokit(void);

/* Runtime backend override (NULL restores muyu_cdsp_transport_iokit()) */
void muyu_cdsp_set_default_transport(const muyu_cdsp_transport_ops_t *ops);
const muyu_cdsp_transport_ops_t *muyu_cdsp_get_default_transport(void);

/* Human-readable boot state name */
const char *muyu_cdsp_boot_state_str(MuyuCdspBootState state);

/* Resolve unsigned Compute PD shell file path with strict precedence */
int muyu_cdsp_resolve_shell_path(const char *explicit_path, bool unsigned_pd,
                                 char *out_path, size_t out_path_sz);

/* Non-attaching status/stats/caps query (safe even when muyu-cdsp=0 / not ready) */
int muyu_cdsp_query_status(const muyu_cdsp_transport_ops_t *transport,
                           MuyuCdspStatus *out_status,
                           MuyuCdspStats *out_stats);
int muyu_cdsp_get_caps(const muyu_cdsp_transport_ops_t *transport,
                       muyu_cdsp_caps_t *out_caps);

/* Process counters for booked but unsent UserPD calls retried by this library. */
void muyu_cdsp_retry_counts(uint64_t *listener, uint64_t *remotectl);

/* Session lifecycle */
int  muyu_cdsp_open(const muyu_cdsp_session_config_t *cfg, muyu_cdsp_session_t **out_sess);
int  muyu_cdsp_open_ex(const muyu_cdsp_session_config_t *cfg, muyu_cdsp_session_t **out_sess,
                       int32_t *out_dsp_ret);
void muyu_cdsp_close(muyu_cdsp_session_t *sess);

/* Session identity & state queries */
uint32_t muyu_cdsp_session_ctx_id(const muyu_cdsp_session_t *sess);
uint32_t muyu_cdsp_session_cb_reg(const muyu_cdsp_session_t *sess);
int32_t  muyu_cdsp_session_client_id(const muyu_cdsp_session_t *sess);
bool     muyu_cdsp_session_is_faulted(const muyu_cdsp_session_t *sess);

/* ABI status / stats */
int muyu_cdsp_get_status(muyu_cdsp_session_t *sess, MuyuCdspStatus *out_status);
int muyu_cdsp_get_stats(muyu_cdsp_session_t *sess, MuyuCdspStats *out_stats);

/* Buffer mmap / munmap */
int muyu_cdsp_mmap(muyu_cdsp_session_t *sess, uint64_t size, uint32_t flags,
                   uint32_t align, void *user_ptr, muyu_cdsp_buf_t *out_buf);
int muyu_cdsp_munmap(muyu_cdsp_session_t *sess, muyu_cdsp_buf_t *buf);

/* FastRPC invoke, live DSP capability query / ping, remotectl & perf vote */
/* One listener thread per UserPD. Join it before closing the session.
 * next2 returns the previous response and waits for the next inbound call. */
typedef struct {
    uint32_t ctx, handle, sc, size;
} muyu_cdsp_request_t;
int muyu_cdsp_listener_next(muyu_cdsp_session_t *sess, uint32_t previous_ctx,
                            int32_t result, const void *reply, uint32_t reply_size,
                            muyu_cdsp_request_t *request, void *data, uint32_t capacity,
                            uint32_t timeout_ms);

int muyu_cdsp_invoke(muyu_cdsp_session_t *sess, uint32_t handle, uint32_t sc,
                     const muyu_cdsp_arg_t *args, uint32_t timeout_ms,
                     muyu_cdsp_invoke_result_t *out_res);
int muyu_cdsp_query_dsp_info(muyu_cdsp_session_t *sess,
                             muyu_cdsp_dsp_info_t *out_info,
                             uint32_t *out_rtt_us,
                             muyu_cdsp_invoke_result_t *out_res);
int muyu_cdsp_ping(muyu_cdsp_session_t *sess, uint32_t *out_rtt_us,
                   muyu_cdsp_invoke_result_t *out_res);
int muyu_cdsp_remotectl_open(muyu_cdsp_session_t *sess, const char *uri,
                             uint32_t *out_handle32, int32_t *out_dlerr,
                             char *out_errstr, size_t errstr_sz,
                             muyu_cdsp_invoke_result_t *out_res);
int muyu_cdsp_remotectl_close(muyu_cdsp_session_t *sess, uint32_t handle32,
                              int32_t *out_dlerr,
                              muyu_cdsp_invoke_result_t *out_res);
int muyu_cdsp_perf_vote(muyu_cdsp_session_t *sess, bool enable, uint32_t nsp_level);

/* =========================================================================
 * Clean-room FastRPC remote_handle64 compatibility API (CDSP_DOMAIN_ID)
 * ========================================================================= */

typedef uint64_t remote_handle64;

typedef struct {
    void  *pv;
    size_t n;
} remote_buf_t;

typedef struct {
    int32_t  fd;
    uint32_t offset;
} remote_dma_handle_t;

typedef union {
    remote_buf_t        buf;
    remote_handle64     h;
    remote_dma_handle_t dma;
} remote_arg_t;

#define DSPRPC_CONTROL_UNSIGNED_MODULE 8u

typedef struct {
    int32_t domain;
    int32_t enable;
} muyu_rpc_unsigned_module_req_t;

int remote_session_control(uint32_t req, void *data, uint32_t datalen);
int remote_handle64_open(const char *name, remote_handle64 *ph);
int remote_handle64_invoke(remote_handle64 h, uint32_t sc, remote_arg_t *pra);
int remote_handle64_close(remote_handle64 h);

/* =========================================================================
 * In-memory mock transport for full offline verification (ASan/UBSan safe)
 * ========================================================================= */

typedef struct muyu_cdsp_mock muyu_cdsp_mock_t;

/*
 * Optional custom invoke handler for mock transport.
 * Receives the full MuyuCdspInvokeIn plus resolved pointers to mock backing
 * memory for mapped buffers (or inline user VAs for buf_id == 0).
 * Returning 0 sets out->status = 0 and out->dsp_ret = *out_dsp_ret.
 */
typedef int (*muyu_cdsp_mock_invoke_fn)(
    void *cb_ctx,
    const MuyuCdspInvokeIn *in,
    void *const *arg_ptrs,
    int32_t *out_dsp_ret);

typedef struct {
    MuyuCdspBootState        boot_state;
    uint32_t                 status_flags;
    uint32_t                 max_contexts;      /* 0 -> default 8 */
    uint32_t                 max_buffers;       /* 0 -> default 128 */
    uint64_t                 vtcm_size_bytes;   /* 0 = unconfigured (待对照 muyu 实时 FDT/厂商模块核实) */
    uint32_t                 cb_reg_base;       /* 0 -> default 0x10 */
    muyu_cdsp_mock_invoke_fn invoke_cb;
    void                    *invoke_cb_ctx;
} muyu_cdsp_mock_config_t;

muyu_cdsp_mock_t *muyu_cdsp_mock_create(const muyu_cdsp_mock_config_t *cfg);
void              muyu_cdsp_mock_destroy(muyu_cdsp_mock_t *mock);
const muyu_cdsp_transport_ops_t *muyu_cdsp_mock_transport(muyu_cdsp_mock_t *mock);

/* Mock fault / state injection & inspection */
void     muyu_cdsp_mock_set_boot_state(muyu_cdsp_mock_t *mock, MuyuCdspBootState state, int32_t last_error);
void     muyu_cdsp_mock_set_status_flags(muyu_cdsp_mock_t *mock, uint32_t flags);
void     muyu_cdsp_mock_set_vtcm_size(muyu_cdsp_mock_t *mock, uint64_t vtcm_bytes);
void     muyu_cdsp_mock_set_dsp_attrs(muyu_cdsp_mock_t *mock, const uint32_t *attrs, uint32_t count);
void     muyu_cdsp_mock_inject_next_open_error(muyu_cdsp_mock_t *mock, int32_t abi_status, int32_t dsp_ret);
void     muyu_cdsp_mock_inject_next_invoke_error(muyu_cdsp_mock_t *mock, int32_t abi_status, int32_t dsp_ret);
void     muyu_cdsp_mock_get_status(muyu_cdsp_mock_t *mock, MuyuCdspStatus *out_status);
void     muyu_cdsp_mock_get_stats(muyu_cdsp_mock_t *mock, MuyuCdspStats *out_stats);
uint32_t muyu_cdsp_mock_perf_vote_active(muyu_cdsp_mock_t *mock);
uint32_t muyu_cdsp_mock_total_opens(muyu_cdsp_mock_t *mock);

#ifdef __cplusplus
}
#endif

#endif /* MUYU_CDSPRPC_H */
