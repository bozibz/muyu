/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MuyuCdspCore.h: Pure-C11 FastRPC invoke / context-ID / buffer-table state
 * machine and fail-closed boot FSM for SM8635 ("muyu") CDSP/NPU.
 */
#ifndef MUYU_CDSP_CORE_H
#define MUYU_CDSP_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "MuyuCdspAbi.h"
#include "MuyuCdspBoard.h"
#include "MuyuCdspPowerPolicy.h"
#include "MuyuCdspSmmu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Protocol constants aligned with SMQ v2 / QcomFastrpcProto */
#define MUYU_CDSP_ALIGN            128u
#define MUYU_CDSP_MAX_FDLIST       16u
#define MUYU_CDSP_MAX_CRCLIST      64u
#define MUYU_CDSP_MAX_CONTEXTS     8u
#define MUYU_CDSP_MAX_BUFFERS      64u
#define MUYU_CDSP_MAX_INVOKES      16u

#define MUYU_CDSP_HANDLE_REMOTECTL 0u
#define MUYU_CDSP_HANDLE_INIT      1u
#define MUYU_CDSP_HANDLE_UTILITIES 2u
#define MUYU_CDSP_HANDLE_LISTENER  3u

#define MUYU_CDSP_RMID_INIT_ATTACH      0u
#define MUYU_CDSP_RMID_INIT_RELEASE     1u
#define MUYU_CDSP_RMID_INIT_MMAP        4u
#define MUYU_CDSP_RMID_INIT_MUNMAP      5u
#define MUYU_CDSP_RMID_INIT_CREATE      6u
#define MUYU_CDSP_RMID_INIT_CREATE_ATTR 7u
#define MUYU_CDSP_RMID_INIT_MEM_MAP     10u
#define MUYU_CDSP_RMID_INIT_MEM_UNMAP   11u

/* FastRPC MEM_MAP flags (Qualcomm SMQ v2) */
#define MUYU_CDSP_FASTRPC_MAP_STATIC    0u
#define MUYU_CDSP_FASTRPC_MAP_FD        2u

/* Max attributes queried in one HANDLE_UTILITIES (2) method 0 call */
#define MUYU_CDSP_DSP_INFO_QUERY_COUNT  16u

/* Negative error codes */
enum {
    MUYU_CDSP_OK               = 0,
    MUYU_CDSP_ERR_PERM         = -1,
    MUYU_CDSP_ERR_NOENT        = -2,
    MUYU_CDSP_ERR_BUSY         = -11,
    MUYU_CDSP_ERR_NOMEM        = -12,
    MUYU_CDSP_ERR_BAD_STATE    = -16,
    MUYU_CDSP_ERR_UNCONFIGURED = -19,
    MUYU_CDSP_ERR_INVAL        = -22,
    MUYU_CDSP_ERR_PROTO        = -71,
    MUYU_CDSP_ERR_VPU_GATE     = -110,
};

static inline uint32_t muyu_cdsp_scalars(uint32_t attr, uint32_t method,
                                         uint32_t in_bufs, uint32_t out_bufs,
                                         uint32_t in_handles, uint32_t out_handles)
{
    return ((attr & 0x7u) << 29)
         | ((method & 0x1Fu) << 24)
         | ((in_bufs & 0xFFu) << 16)
         | ((out_bufs & 0xFFu) << 8)
         | ((in_handles & 0xFu) << 4)
         | (out_handles & 0xFu);
}

static inline uint32_t muyu_cdsp_sc_method(uint32_t sc)     { return (sc >> 24) & 0x1Fu; }
static inline uint32_t muyu_cdsp_sc_inbufs(uint32_t sc)     { return (sc >> 16) & 0xFFu; }
static inline uint32_t muyu_cdsp_sc_outbufs(uint32_t sc)    { return (sc >> 8)  & 0xFFu; }
static inline uint32_t muyu_cdsp_sc_inhandles(uint32_t sc)  { return (sc >> 4)  & 0xFu; }
static inline uint32_t muyu_cdsp_sc_outhandles(uint32_t sc) { return sc & 0xFu; }
static inline uint32_t muyu_cdsp_sc_total(uint32_t sc)
{
    return muyu_cdsp_sc_inbufs(sc) + muyu_cdsp_sc_outbufs(sc)
         + muyu_cdsp_sc_inhandles(sc) + muyu_cdsp_sc_outhandles(sc);
}

/*
 * Encode wire msg.ctx for Qualcomm SMQ v2:
 *   bits [1:0] = Protection Domain (0=RootPD, 1=UserPD, 2=SensorsPD)
 *   bits [63:4] = non-zero monotonic transaction sequence number
 */
static inline uint64_t muyu_cdsp_encode_tx_ctx(uint64_t seq, uint32_t pd_mode)
{
    const uint64_t s = (seq == 0ULL) ? 1ULL : (seq & 0x0FFFFFFFFFFFFFFFULL);
    return (s << 4) | (uint64_t)(pd_mode & 0x3u);
}

static inline uint32_t muyu_cdsp_tx_ctx_pd(uint64_t tx_ctx)
{
    return (uint32_t)(tx_ctx & 0x3u);
}

static inline bool muyu_cdsp_is_dsp_info_invoke(uint32_t handle, uint32_t sc)
{
    return handle == MUYU_CDSP_HANDLE_UTILITIES
        && muyu_cdsp_sc_method(sc) == 0u
        && muyu_cdsp_sc_inbufs(sc) == 1u
        && muyu_cdsp_sc_outbufs(sc) == 1u
        && muyu_cdsp_sc_inhandles(sc) == 0u
        && muyu_cdsp_sc_outhandles(sc) == 0u;
}

typedef struct {
    int32_t  client_id;
    int32_t  tid;
    uint64_t ctx;
    uint32_t handle;
    uint32_t sc;
    uint64_t addr;
    uint64_t size;
} MuyuCdspMsg;

typedef struct {
    uint64_t ctx;
    int32_t  retval;
    uint32_t pad;
} MuyuCdspRsp;

typedef struct {
    const void *in_ptr;
    uint64_t    len;
    uint64_t    mapped_iova;
    uint64_t    mapped_page_size;
    uint64_t    offset;
    int32_t     dmabuf_fd;
    uint8_t     is_mapped;
    uint8_t     reserved[3];
} MuyuCdspPackArg;

typedef struct {
    uint32_t in_bufs;
    uint32_t out_bufs;
    uint32_t in_handles;
    uint32_t out_handles;
    uint32_t total_count;
    uint32_t pkt_size;
    uint32_t aligned_size;
    uint32_t arg_off[MUYU_CDSP_MAX_INVOKE_ARGS];
    uint64_t arg_len[MUYU_CDSP_MAX_INVOKE_ARGS];
    uint8_t  is_mapped[MUYU_CDSP_MAX_INVOKE_ARGS];
} MuyuCdspPackLayout;

typedef struct {
    uint8_t              used;
    uint8_t              pd_mode;
    uint16_t             reserved;
    uint32_t             ctx_id;
    int32_t              client_id;
    uint32_t             cb_index;
    uint32_t             attrs;
    uint32_t             in_flight_invokes;
    MuyuCdspSmmuCbState  smmu_cb;
} MuyuCdspContextEntry;

typedef struct {
    uint8_t  used;
    uint8_t  reserved[3];
    uint32_t buf_id;
    uint32_t ctx_id;
    uint32_t flags;
    uint32_t iova32;
    uint32_t in_flight_refs;
    uint64_t dsp_iova;
    uint64_t size;
    uint64_t aligned_size;
} MuyuCdspBufferEntry;

typedef struct {
    uint8_t  used;
    uint8_t  ref_count;
    uint16_t reserved;
    uint32_t ctx_id;
    uint32_t handle;
    uint32_t sc;
    uint64_t tx_ctx;
    uint32_t ref_buf_ids[MUYU_CDSP_MAX_INVOKE_ARGS];
} MuyuCdspInvokeTxn;

typedef struct {
    MuyuCdspBoardConfig  board;
    MuyuCdspBootState    boot_state;
    int32_t              last_error;
    uint8_t              vpu_gate_passed;
    uint8_t              glink_up;
    uint8_t              rails_voted;
    uint8_t              perf_voted;
    uint32_t             perf_vote_refs;
    MuyuCdspVpuGate      vpu_gate;

    /* Live DSP attributes queried via HANDLE_UTILITIES (2) method 0 */
    uint8_t              dsp_caps_probed;
    uint8_t              dsp_unsigned_pd_supported;
    uint16_t             dsp_caps_reserved;
    uint32_t             dsp_hvx_64b_units;
    uint32_t             dsp_hvx_128b_units;
    uint32_t             dsp_vtcm_page;
    uint32_t             dsp_vtcm_count;
    uint32_t             dsp_hmx_depth;
    uint32_t             dsp_hmx_spatial;

    uint32_t             cb_used_mask;
    uint32_t             next_ctx_id;
    int32_t              next_client_id;
    uint32_t             next_buf_id;
    uint64_t             next_tx_ctx;

    uint32_t             active_contexts;
    uint32_t             active_buffers;
    uint32_t             active_invokes;
    uint64_t             mapped_bytes;

    MuyuCdspContextEntry contexts[MUYU_CDSP_MAX_CONTEXTS];
    MuyuCdspBufferEntry  buffers[MUYU_CDSP_MAX_BUFFERS];
    MuyuCdspInvokeTxn    invokes[MUYU_CDSP_MAX_INVOKES];
    MuyuCdspPackArg      pack_scratch[MUYU_CDSP_MAX_INVOKE_ARGS];
    MuyuCdspStats        stats;
    /* Private observation only. Keep MuyuCdspStats and the wire ABI unchanged. */
    uint64_t             listener_end_returns;
    uint64_t             unsent_busy_returns;
} MuyuCdspCore;

/* Pure SMQ v2 packet packing / unpacking / response parsing */
int  muyu_cdsp_pack_invoke(uint8_t *ctrl_va, uint64_t ctrl_iova, uint32_t ctrl_cap,
                           int32_t client_id, int32_t tid, uint64_t ctx,
                           uint32_t handle, uint32_t sc,
                           const MuyuCdspPackArg *args,
                           MuyuCdspPackLayout *out_layout,
                           MuyuCdspMsg *out_msg);
void muyu_cdsp_unpack_outputs(const uint8_t *ctrl_va, const MuyuCdspPackLayout *layout,
                              void *const *out_ptrs);
int  muyu_cdsp_parse_rsp(const uint8_t *buf, uint32_t len, MuyuCdspRsp *out);

/* Pure SMQ v2 kernel control packet builders (msg.client_id=0, encoded PD ctx) */
uint64_t muyu_cdsp_next_tx_ctx(MuyuCdspCore *core, uint32_t pd_mode);
int  muyu_cdsp_pack_init_attach(uint8_t *ctrl_va, uint64_t ctrl_iova, uint32_t ctrl_cap,
                                uint64_t tx_ctx, int32_t client_id,
                                MuyuCdspPackLayout *out_layout, MuyuCdspMsg *out_msg);
int  muyu_cdsp_pack_init_release(uint8_t *ctrl_va, uint64_t ctrl_iova, uint32_t ctrl_cap,
                                 uint64_t tx_ctx, int32_t client_id,
                                 MuyuCdspPackLayout *out_layout, MuyuCdspMsg *out_msg);
int  muyu_cdsp_pack_init_create(uint8_t *ctrl_va, uint64_t ctrl_iova, uint32_t ctrl_cap,
                                uint64_t tx_ctx, int32_t client_id,
                                const char *comm,
                                uint64_t shell_dsp_iova, uint32_t shell_len,
                                uint64_t init_mem_dsp_iova, uint64_t init_mem_size,
                                uint32_t attrs, uint32_t sig_len,
                                MuyuCdspPackLayout *out_layout, MuyuCdspMsg *out_msg);
int  muyu_cdsp_pack_mem_map(uint8_t *ctrl_va, uint64_t ctrl_iova, uint32_t ctrl_cap,
                            uint64_t tx_ctx, int32_t client_id, int32_t fd,
                            uint32_t flags, uint64_t dsp_iova, uint64_t aligned_size,
                            MuyuCdspPackLayout *out_layout, MuyuCdspMsg *out_msg);
int  muyu_cdsp_unpack_mem_map_rsp(const uint8_t *ctrl_va, const MuyuCdspPackLayout *layout,
                                  uint64_t *out_dsp_vaddr);
int  muyu_cdsp_pack_mem_unmap(uint8_t *ctrl_va, uint64_t ctrl_iova, uint32_t ctrl_cap,
                              uint64_t tx_ctx, int32_t client_id, int32_t fd,
                              uint64_t dsp_vaddr, uint64_t aligned_size,
                              MuyuCdspPackLayout *out_layout, MuyuCdspMsg *out_msg);
int  muyu_cdsp_pack_get_dsp_info(uint8_t *ctrl_va, uint64_t ctrl_iova, uint32_t ctrl_cap,
                                 uint64_t tx_ctx, int32_t tid, uint32_t attr_count,
                                 MuyuCdspPackLayout *out_layout, MuyuCdspMsg *out_msg);
void muyu_cdsp_apply_dsp_attrs(MuyuCdspCore *core, const uint32_t *wire_out, uint32_t wire_count);
int  muyu_cdsp_unpack_dsp_info(MuyuCdspCore *core, const uint8_t *ctrl_va,
                               const MuyuCdspPackLayout *layout,
                               uint32_t *out_attrs, uint32_t max_attrs);

/* Boot FSM lifecycle */
void muyu_cdsp_core_init(MuyuCdspCore *core, const MuyuCdspBoardConfig *board);
int  muyu_cdsp_core_start(MuyuCdspCore *core, uint64_t now_ms,
                          uint32_t boot_settle_ms, uint32_t vpu_timeout_ms,
                          uint32_t vpu_stable_ms);
int  muyu_cdsp_core_poll_vpu(MuyuCdspCore *core, const MuyuCdspVpuSnapshot *snap,
                             MuyuCdspRailBatch *out_rails);
int  muyu_cdsp_core_on_pas_result(MuyuCdspCore *core, bool pas_ok, int32_t pas_err,
                                  MuyuCdspRailBatch *out_rails);
int  muyu_cdsp_core_on_handover(MuyuCdspCore *core, MuyuCdspRailBatch *out_rails);
int  muyu_cdsp_core_on_glink_up(MuyuCdspCore *core);
int  muyu_cdsp_core_on_fault(MuyuCdspCore *core, int32_t fault_err,
                             MuyuCdspRailBatch *out_rails);
int  muyu_cdsp_core_stop(MuyuCdspCore *core, MuyuCdspRailBatch *out_rails);
int  muyu_cdsp_core_perf_vote(MuyuCdspCore *core, const MuyuCdspPerfVoteIn *in,
                              MuyuCdspRailBatch *out_rails);

/* Context table lifecycle */
int muyu_cdsp_ctx_open(MuyuCdspCore *core, uint32_t pd_mode, uint32_t attrs,
                       uint32_t *out_ctx_id, int32_t *out_client_id, uint32_t *out_cb_reg);
int muyu_cdsp_ctx_close(MuyuCdspCore *core, uint32_t ctx_id);

/* Buffer table lifecycle */
int muyu_cdsp_buf_mmap(MuyuCdspCore *core, const MuyuCdspMmapIn *in, MuyuCdspMmapOut *out);
int muyu_cdsp_buf_munmap(MuyuCdspCore *core, const MuyuCdspMunmapIn *in, MuyuCdspMunmapOut *out);

static inline bool muyu_cdsp_buf_is_busy(const MuyuCdspCore *core, uint32_t ctx_id, uint32_t buf_id)
{
    if (!core || ctx_id == 0u || buf_id == 0u) return false;
    for (uint32_t i = 0u; i < MUYU_CDSP_MAX_BUFFERS; ++i) {
        if (core->buffers[i].used &&
            core->buffers[i].buf_id == buf_id &&
            core->buffers[i].ctx_id == ctx_id) {
            return core->buffers[i].in_flight_refs > 0u;
        }
    }
    return false;
}

/* FastRPC invoke transaction lifecycle */
int muyu_cdsp_invoke_begin(MuyuCdspCore *core, const MuyuCdspInvokeIn *in,
                           const void *const *inline_in_ptrs,
                           uint8_t *ctrl_va, uint64_t ctrl_iova, uint32_t ctrl_cap,
                           MuyuCdspPackLayout *out_layout, MuyuCdspMsg *out_msg,
                           uint64_t *out_tx_ctx);
int muyu_cdsp_invoke_complete(MuyuCdspCore *core, uint64_t tx_ctx, int32_t dsp_ret,
                              const uint8_t *ctrl_va, const MuyuCdspPackLayout *layout,
                              void *const *inline_out_ptrs, MuyuCdspInvokeOut *out);

/* Status / stats ABI snapshots */
void muyu_cdsp_core_get_status(const MuyuCdspCore *core, MuyuCdspStatus *out);
void muyu_cdsp_core_get_stats(const MuyuCdspCore *core, MuyuCdspStats *out);

#ifdef __cplusplus
}
#endif

#endif /* MUYU_CDSP_CORE_H */
