/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MuyuCdspRuntime.h: Clean-room portable bring-up, VPU-gate parsing, PAS
 * rollback orchestration, compute-CB SMMU Stage-1 helpers, and UserClient ABI
 * dispatch validation shared between the arm64e kext (MuyuCdsp.cpp /
 * MuyuCdspUserClient.cpp) and host ASan/UBSan tests (cdsp_core_host.cpp).
 */
#ifndef MUYU_CDSP_RUNTIME_H
#define MUYU_CDSP_RUNTIME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "MuyuCdspAbi.h"
#include "MuyuCdspBoard.h"
#include "MuyuCdspCore.h"
#include "MuyuCdspPowerPolicy.h"
#include "MuyuCdspSmmu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* SM8635 ("muyu") CDSP PAS identifiers (verified at runtime via PAS_IS_SUPPORTED) */
#define MUYU_CDSP_SM8635_PAS_ID             18u /* 0x12: QCOM_SCM_PIL_PAS_CDSP */
#define MUYU_CDSP_SM8635_DTB_PAS_ID         37u /* 0x25: QCOM_SCM_PIL_PAS_CDSP_DTB */
#define MUYU_CDSP_SM8635_DTB_PAS_ALT_ID     36u /* 0x24: fallback only if 37 unsupported */
#define MUYU_CDSP_SCM_LOCK_TAG              0x43445350u /* 'CDSP' */
#define MUYU_CDSP_SMMU_LOCK_TAG             0x43445331u /* 'CDS1' */

#define MUYU_CDSP_DEFAULT_FW_PATH           "EFI/UniXNU/firmware/MuyuCdsp"
#define MUYU_CDSP_DEFAULT_PACK_NAME         "muyu-cdsp.pack"
#define MUYU_CDSP_GLINK_CHANNEL_NAME        "fastrpcglink-apps-dsp"
#define MUYU_CDSP_FW_PATH_MAX               128u
#define MUYU_CDSP_MAX_SHELL_BYTES           (8u * 1024u * 1024u)
#define MUYU_CDSP_MAX_INIT_MEM_BYTES        (16u * 1024u * 1024u)

/* FastRPC UserPD defaults to four times the ELF size, rounded to MiB.
 * Keep the existing allocation ceiling for larger shells. */
static inline uint32_t muyu_cdsp_init_mem_bytes(uint32_t shell_bytes, uint32_t requested)
{
    if (requested != 0u) return requested;
    const uint64_t mib = 1024ULL * 1024ULL;
    const uint64_t bytes = (4ULL * shell_bytes + mib - 1ULL) & ~(mib - 1ULL);
    if (bytes < MUYU_CDSP_DEFAULT_INIT_MEM_BYTES) return MUYU_CDSP_DEFAULT_INIT_MEM_BYTES;
    if (bytes > MUYU_CDSP_MAX_INIT_MEM_BYTES) return MUYU_CDSP_MAX_INIT_MEM_BYTES;
    return (uint32_t)bytes;
}

#define MUYU_CDSP_MAX_MAP_BYTES             (256u * 1024u * 1024u)
#define MUYU_CDSP_MAX_INLINE_BYTES          (64u * 1024u)
#define MUYU_CDSP_MIN_INVOKE_TIMEOUT_MS     100u
#define MUYU_CDSP_DEFAULT_INVOKE_TIMEOUT_MS 5000u
#define MUYU_CDSP_MAX_INVOKE_TIMEOUT_MS     30000u

/* SMP2P slave-kernel state bits (matching MuyuAdspHw.h and live FDT 0x19a) */
#define MUYU_CDSP_SMP2P_FATAL               (1u << 0)
#define MUYU_CDSP_SMP2P_READY               (1u << 1)
#define MUYU_CDSP_SMP2P_HANDOVER            (1u << 2)
#define MUYU_CDSP_SMP2P_STOP_ACK            (1u << 3)

/*
 * Qualcomm SMEM GLINK FIFO descriptor (item 478) is 32 bytes (8 x uint32_t),
 * matching MuyuAdspGlink.cpp:
 *   word 0 = tx_tail (read by APPS, written by CDSP)
 *   word 1 = tx_head (written by APPS, read by CDSP)
 *   word 2 = rx_tail (written by APPS, read by CDSP)
 *   word 3 = rx_head (read by APPS, written by CDSP)
 */
#define MUYU_CDSP_GLINK_DESC_BYTES          32u
#define MUYU_CDSP_GLINK_DESC_TX_TAIL_WORD   0u
#define MUYU_CDSP_GLINK_DESC_TX_HEAD_WORD   1u
#define MUYU_CDSP_GLINK_DESC_RX_TAIL_WORD   2u
#define MUYU_CDSP_GLINK_DESC_RX_HEAD_WORD   3u
#define MUYU_CDSP_SMEM_CRASH_ITEM           601u /* SMEM_SSR_REASON_CDSP (Linux qcom_q6v5_pas) */
#define MUYU_CDSP_SMEM_CRASH_ITEM_ALT       421u /* Legacy Q6V5 crash reason slot (check both) */

/* AOSS QMP load_state messages required by remoteproc-cdsp (qcom,signal-aop; qcom,qmp = <0x23>) */
#define MUYU_CDSP_QMP_LOAD_STATE_ON         "{class: image, res: load_state, name: cdsp, val: on}"
#define MUYU_CDSP_QMP_LOAD_STATE_OFF        "{class: image, res: load_state, name: cdsp, val: off}"

/* ARM SMMUv2 SMR stream-match coverage test (bit 31 = VALID, bits 30:16 = MASK, bits 14:0 = ID). */
static inline bool muyu_cdsp_smmu_smr_covers(uint32_t smr, uint16_t sid)
{
    if ((smr & 0x80000000u) == 0u) return false;
    const uint32_t mask = (smr >> 16) & 0x7FFFu;
    return (((smr ^ (uint32_t)sid) & 0x7FFFu) & ~mask) == 0u;
}

/* Extract the NSP-only command from a rail batch for RPMh WAKE/SLEEP set mirroring
 * (fdt.dts rpmh-regulator-nsplvl qcom,set = <0x03>). NEVER includes mxc.lvl or cx.lvl. */
static inline bool muyu_cdsp_extract_nsp_vote(const MuyuCdspRailBatch *batch,
                                              uint32_t nsp_addr,
                                              uint32_t mxc_addr,
                                              uint32_t *out_val)
{
    if (!batch || nsp_addr == 0u || nsp_addr == mxc_addr || !out_val) return false;
    if (batch->count > MUYU_CDSP_RAIL_BATCH_MAX) return false;
    for (uint32_t i = 0u; i < batch->count; ++i) {
        if (batch->addrs[i] == nsp_addr) {
            *out_val = batch->vals[i];
            return true;
        }
    }
    return false;
}

/* Boot-arg configuration (muyu-cdsp defaults to 0: zero hardware touches!) */
typedef struct {
    uint32_t enabled;          /* muyu-cdsp (default 0) */
    uint32_t skip_vpu_gate;    /* muyu-cdsp-skip-vpu-gate (default 0) */
    uint32_t vpu_settle_ms;    /* muyu-cdsp-vpu-settle-ms (default 60000) */
    uint32_t vpu_timeout_ms;   /* muyu-cdsp-vpu-timeout-ms (default 90000) */
    uint32_t vpu_stable_ms;    /* muyu-cdsp-vpu-stable-ms (default 3000) */
    char     fw_path[MUYU_CDSP_FW_PATH_MAX];
} MuyuCdspBootConfig;

static inline void muyu_cdsp_boot_config_defaults(MuyuCdspBootConfig *cfg)
{
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->enabled        = 0u; /* Opt-in guardrail: NEVER touch CDSP on default boots */
    cfg->skip_vpu_gate  = 0u;
    cfg->vpu_settle_ms  = MUYU_CDSP_DEFAULT_BOOT_SETTLE_MS;
    cfg->vpu_timeout_ms = MUYU_CDSP_DEFAULT_VPU_TIMEOUT_MS;
    cfg->vpu_stable_ms  = MUYU_CDSP_DEFAULT_VPU_STABLE_MS;
    const char *def     = MUYU_CDSP_DEFAULT_FW_PATH;
    size_t i = 0u;
    while (def[i] != '\0' && i + 1u < sizeof(cfg->fw_path)) {
        cfg->fw_path[i] = def[i];
        ++i;
    }
    cfg->fw_path[i] = '\0';
}

static inline void muyu_cdsp_boot_config_apply(MuyuCdspBootConfig *cfg,
                                               uint32_t enabled,
                                               uint32_t skip_vpu_gate,
                                               uint32_t settle_ms,
                                               uint32_t timeout_ms,
                                               uint32_t stable_ms,
                                               const char *fw_path)
{
    if (!cfg) return;
    muyu_cdsp_boot_config_defaults(cfg);
    cfg->enabled       = enabled ? 1u : 0u;
    cfg->skip_vpu_gate = skip_vpu_gate ? 1u : 0u;
    if (settle_ms > 0u) {
        cfg->vpu_settle_ms = (settle_ms > 300000u) ? 300000u : settle_ms;
    }
    if (timeout_ms > 0u) {
        cfg->vpu_timeout_ms = (timeout_ms > 300000u) ? 300000u : timeout_ms;
    }
    if (stable_ms > 0u) {
        cfg->vpu_stable_ms = (stable_ms > 30000u) ? 30000u : stable_ms;
    }
    if (fw_path && fw_path[0] != '\0') {
        size_t i = 0u;
        while (fw_path[i] != '\0' && i + 1u < sizeof(cfg->fw_path)) {
            cfg->fw_path[i] = fw_path[i];
            ++i;
        }
        cfg->fw_path[i] = '\0';
    }
}

static inline const char *muyu_cdsp_state_name(uint32_t enabled, uint32_t boot_state)
{
    if (!enabled) return "disabled";
    switch (boot_state) {
    case MuyuCdspBootOff:        return "stopped";
    case MuyuCdspBootWaitingVpu: return "waiting-vpu";
    case MuyuCdspBootPasAuth:    return "pas-auth";
    case MuyuCdspBootGlinkUp:    return "glink-wait";
    case MuyuCdspBootReady:      return "ready";
    case MuyuCdspBootFaulted:    return "faulted";
    default:                     return "unknown";
    }
}

static inline bool muyu_cdsp_str_contains(const char *haystack, const char *needle)
{
    if (!haystack || !needle || needle[0] == '\0') return false;
    for (size_t i = 0u; haystack[i] != '\0'; ++i) {
        size_t j = 0u;
        while (needle[j] != '\0' && haystack[i + j] == needle[j]) {
            ++j;
        }
        if (needle[j] == '\0') return true;
    }
    return false;
}

static inline bool muyu_cdsp_str_starts_with(const char *str, const char *prefix)
{
    if (!str || !prefix) return false;
    size_t i = 0u;
    while (prefix[i] != '\0') {
        if (str[i] != prefix[i]) return false;
        ++i;
    }
    return true;
}

static inline bool muyu_cdsp_str_ends_with(const char *str, const char *suffix)
{
    if (!str || !suffix) return false;
    const size_t slen = strlen(str);
    const size_t tlen = strlen(suffix);
    if (tlen == 0u || tlen > slen) return false;
    return memcmp(str + (slen - tlen), suffix, tlen) == 0;
}

/*
 * Parse PianoVideo IORegistry properties ("piano-video-bringup" and
 * "piano-video-first-error") into a fail-closed MuyuCdspVpuSnapshot.
 *
 * Matches PianoVideo VideoBringup.h summarize():
 *   - Failure: "V1 FAILED...", "V2 FAILED...", "V3 FAILED...", "V4 FAILED..."
 *     or any non-empty "piano-video-first-error" -> vpu_sys_err = 1.
 *   - Ready: "V5 native core ready: ..." or "V4 ok: ..." or "V3 ok: ..." or
 *     "V2 ok: ..." or "V1 ok: ..." -> vpu_ready = 1.
 */
static inline void muyu_cdsp_parse_vpu_properties(const char *bringup,
                                                  const char *first_error,
                                                  uint64_t now_ms,
                                                  MuyuCdspVpuSnapshot *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->now_ms = now_ms;

    if (first_error && first_error[0] != '\0') {
        out->vpu_sys_err = 1u;
        out->vpu_ready   = 0u;
        return;
    }
    if (!bringup || bringup[0] == '\0') {
        return;
    }
    if (muyu_cdsp_str_contains(bringup, "FAILED") ||
        muyu_cdsp_str_contains(bringup, "ERROR") ||
        muyu_cdsp_str_contains(bringup, "fault")) {
        out->vpu_sys_err = 1u;
        out->vpu_ready   = 0u;
        return;
    }
    if (muyu_cdsp_str_starts_with(bringup, "V6 vt ready") ||
        muyu_cdsp_str_starts_with(bringup, "V5 native core ready") ||
        muyu_cdsp_str_starts_with(bringup, "V4 ok:") ||
        muyu_cdsp_str_starts_with(bringup, "V3 ok:") ||
        muyu_cdsp_str_starts_with(bringup, "V2 ok:") ||
        muyu_cdsp_str_starts_with(bringup, "V1 ok:")) {
        out->vpu_ready = 1u;
    }
}

/* ==================== PAS Auth + Rollback Orchestrator ==================== */

typedef struct {
    void *ctx;
    void (*scm_lock)(void *ctx);
    void (*scm_unlock)(void *ctx);
    int  (*prepare_dtb)(void *ctx, uint64_t *meta_phys, uint64_t *span, uint8_t *relocatable);
    int  (*load_dtb_segments)(void *ctx, uint64_t base, uint64_t size);
    int  (*prepare_cdsp)(void *ctx, uint64_t *meta_phys, uint64_t *span, uint8_t *relocatable);
    int  (*load_cdsp_segments)(void *ctx, uint64_t base, uint64_t size);
    int  (*pas_init_image)(void *ctx, uint32_t pas_id, uint64_t meta_phys);
    int  (*pas_mem_setup)(void *ctx, uint32_t pas_id, uint64_t base, uint64_t size);
    int  (*pas_auth_and_reset)(void *ctx, uint32_t pas_id);
    int  (*pas_shutdown)(void *ctx, uint32_t pas_id);
} MuyuCdspPasOps;

typedef struct {
    int32_t  dtb_rc;
    int32_t  cdsp_rc;
    uint8_t  own_dtb;
    uint8_t  own_cdsp;
    uint8_t  rolled_back;
    uint8_t  reserved;
} MuyuCdspPasOutcome;

static inline int muyu_cdsp_pas_boot_one(const MuyuCdspPasOps *ops,
                                         uint32_t pas_id,
                                         uint64_t region_pa,
                                         uint64_t region_size,
                                         bool is_dtb,
                                         uint8_t *owned_out)
{
    uint64_t meta_phys = 0ULL;
    uint64_t span = region_size;
    uint8_t reloc = 0u;
    int rc = is_dtb
           ? ops->prepare_dtb(ops->ctx, &meta_phys, &span, &reloc)
           : ops->prepare_cdsp(ops->ctx, &meta_phys, &span, &reloc);
    if (rc != 0) return rc;
    if (meta_phys == 0ULL || (meta_phys & (MUYU_CDSP_PAGE_SIZE - 1ULL)) != 0ULL) {
        return MUYU_CDSP_ERR_INVAL;
    }
    if (span == 0ULL || span > region_size) {
        return MUYU_CDSP_ERR_INVAL;
    }

    rc = ops->pas_init_image(ops->ctx, pas_id, meta_phys);
    if (rc != 0) return rc;
    *owned_out = 1u;

    if (reloc) {
        rc = ops->pas_mem_setup(ops->ctx, pas_id, region_pa, span);
        if (rc != 0) return rc;
    }

    const uint64_t load_size = reloc ? span : region_size;
    rc = is_dtb
       ? ops->load_dtb_segments(ops->ctx, region_pa, load_size)
       : ops->load_cdsp_segments(ops->ctx, region_pa, load_size);
    if (rc != 0) return rc;

    rc = ops->pas_auth_and_reset(ops->ctx, pas_id);
    return rc;
}

/*
 * Run serialized PAS bring-up for cdsp_dtb (PAS 36 -> 0x9AD00000) followed by
 * cdsp (PAS 18 -> 0x99900000) under Sm8750ScmLock. On ANY failure, shuts down
 * any initialized PAS IDs in reverse order before unlocking.
 */
static inline int muyu_cdsp_run_pas_bringup(const MuyuCdspBoardConfig *board,
                                            const MuyuCdspPasOps *ops,
                                            MuyuCdspPasOutcome *out)
{
    if (out) memset(out, 0, sizeof(*out));
    if (!board || !ops || !out ||
        !ops->scm_lock || !ops->scm_unlock ||
        !ops->prepare_dtb || !ops->load_dtb_segments ||
        !ops->prepare_cdsp || !ops->load_cdsp_segments ||
        !ops->pas_init_image || !ops->pas_mem_setup ||
        !ops->pas_auth_and_reset || !ops->pas_shutdown) {
        return MUYU_CDSP_ERR_INVAL;
    }
    if (!muyu_cdsp_board_is_configured(board)) {
        return MUYU_CDSP_ERR_UNCONFIGURED;
    }

    ops->scm_lock(ops->ctx);

    int rc = muyu_cdsp_pas_boot_one(ops,
                                    board->pas_cdsp_dtb,
                                    board->q6_cdsp_dtb_region_pa,
                                    board->q6_cdsp_dtb_region_size,
                                    true,
                                    &out->own_dtb);
    out->dtb_rc = rc;

    if (rc == 0) {
        rc = muyu_cdsp_pas_boot_one(ops,
                                    board->pas_cdsp,
                                    board->cdsp_region_pa,
                                    board->cdsp_region_size,
                                    false,
                                    &out->own_cdsp);
        out->cdsp_rc = rc;
    }

    if (rc != 0) {
        if (out->own_cdsp) {
            if (ops->pas_shutdown(ops->ctx, board->pas_cdsp) == 0) {
                out->own_cdsp = 0u;
            }
            out->rolled_back = 1u;
        }
        if (out->own_dtb) {
            if (ops->pas_shutdown(ops->ctx, board->pas_cdsp_dtb) == 0) {
                out->own_dtb = 0u;
            }
            out->rolled_back = 1u;
        }
    }

    ops->scm_unlock(ops->ctx);
    return rc;
}

static inline void muyu_cdsp_run_pas_shutdown(const MuyuCdspBoardConfig *board,
                                              const MuyuCdspPasOps *ops,
                                              uint8_t *own_dtb,
                                              uint8_t *own_cdsp)
{
    if (!board || !ops || !ops->scm_lock || !ops->scm_unlock || !ops->pas_shutdown) return;
    const bool do_cdsp = own_cdsp && *own_cdsp;
    const bool do_dtb  = own_dtb && *own_dtb;
    if (!do_cdsp && !do_dtb) return;

    ops->scm_lock(ops->ctx);
    if (do_cdsp) {
        (void)ops->pas_shutdown(ops->ctx, board->pas_cdsp);
        *own_cdsp = 0u;
    }
    if (do_dtb) {
        (void)ops->pas_shutdown(ops->ctx, board->pas_cdsp_dtb);
        *own_dtb = 0u;
    }
    ops->scm_unlock(ops->ctx);
}

/* ==================== UserClient Ownership & ABI Dispatch ==================== */

#define MUYU_CDSP_CLIENT_MAX_BUFS 64u

typedef struct {
    uint8_t  used;
    uint8_t  dsp_mapped;
    uint8_t  unmapping;
    uint8_t  reserved;
    uint32_t buf_id;
    uint32_t cpu_token;
    uint32_t flags;
    uint32_t iova32;
    uint64_t aligned_size;
    uint64_t dsp_vaddr;
    void    *backing_cookie; /* IOMemoryDescriptor* in kernel, host buffer in tests */
} MuyuCdspClientBuf;

typedef struct MuyuCdspClientState {
    uint32_t                    ctx_id;
    int32_t                     client_id;
    uint32_t                    cb_reg;
    uint32_t                    pd_mode;
    uint32_t                    buf_count;
    uint32_t                    active_ops;
    uint8_t                     perf_voted;
    uint8_t                     closing;
    uint8_t                     hw_invalidated;
    uint8_t                     dsp_attached;
    uint8_t                     ctrl_in_progress;
    uint8_t                     teardown_active;
    uint8_t                     state_pad[2];
    uint32_t                    hw_generation;
    void                       *shell_cookie;
    uint32_t                    shell_iova32;
    uint32_t                    shell_pad;
    uint64_t                    shell_aligned_size;
    void                       *initmem_cookie;
    uint32_t                    initmem_iova32;
    uint32_t                    initmem_pad;
    uint64_t                    initmem_aligned_size;
    struct MuyuCdspClientState *next_client;
    MuyuCdspClientBuf           bufs[MUYU_CDSP_CLIENT_MAX_BUFS];
} MuyuCdspClientState;

typedef struct {
    void *ctx;
    int  (*alloc_dma)(void *ctx, uint32_t ctx_id, uint32_t cb_reg, uint32_t flags,
                      uint64_t user_va, uint32_t iova32, uint64_t aligned_size,
                      void **out_cookie);
    void (*free_dma)(void *ctx, uint32_t ctx_id, uint32_t cb_reg, uint32_t iova32,
                     uint64_t aligned_size, void *cookie);
    int  (*execute_invoke)(void *ctx, const MuyuCdspInvokeIn *in, MuyuCdspInvokeOut *out);
    int  (*apply_rails)(void *ctx, const MuyuCdspRailBatch *batch);
    /* Optional FastRPC wire-control callbacks (NULL in pure state-machine tests) */
    int  (*dsp_init_attach)(void *ctx, uint32_t ctx_id, uint32_t pd_mode,
                            int32_t client_id, uint32_t cb_reg, int32_t *out_dsp_ret);
    int  (*dsp_init_create)(void *ctx, uint32_t ctx_id, int32_t client_id, uint32_t cb_reg,
                            const MuyuCdspInitCreateIn *in,
                            void **out_shell_cookie, uint32_t *out_shell_iova32,
                            uint64_t *out_shell_aligned,
                            void **out_initmem_cookie, uint32_t *out_initmem_iova32,
                            uint64_t *out_initmem_aligned,
                            int32_t *out_dsp_ret);
    void (*dsp_init_release)(void *ctx, uint32_t ctx_id, uint32_t pd_mode,
                             int32_t client_id, uint32_t cb_reg);
    int  (*dsp_mem_map)(void *ctx, uint32_t ctx_id, uint32_t pd_mode,
                        int32_t client_id, uint32_t cb_reg, uint32_t buf_id,
                        uint32_t flags, uint64_t dsp_iova, uint64_t aligned_size,
                        uint64_t *out_dsp_vaddr, int32_t *out_dsp_ret);
    void (*dsp_mem_unmap)(void *ctx, uint32_t ctx_id, uint32_t pd_mode,
                          int32_t client_id, uint32_t cb_reg, uint32_t buf_id,
                          uint64_t dsp_vaddr, uint64_t aligned_size);
} MuyuCdspUcBackend;

static inline void muyu_cdsp_client_state_init(MuyuCdspClientState *cs)
{
    if (!cs) return;
    memset(cs, 0, sizeof(*cs));
}

static inline MuyuCdspClientBuf *muyu_cdsp_client_find_buf(MuyuCdspClientState *cs, uint32_t buf_id)
{
    if (!cs || buf_id == 0u) return NULL;
    for (uint32_t i = 0u; i < MUYU_CDSP_CLIENT_MAX_BUFS; ++i) {
        if (cs->bufs[i].used && cs->bufs[i].buf_id == buf_id) {
            return &cs->bufs[i];
        }
    }
    return NULL;
}

static inline MuyuCdspClientBuf *muyu_cdsp_client_find_token(MuyuCdspClientState *cs, uint32_t cpu_token)
{
    if (!cs || cpu_token == 0u) return NULL;
    for (uint32_t i = 0u; i < MUYU_CDSP_CLIENT_MAX_BUFS; ++i) {
        if (cs->bufs[i].used && cs->bufs[i].cpu_token == cpu_token) {
            return &cs->bufs[i];
        }
    }
    return NULL;
}

static inline bool muyu_cdsp_client_has_in_flight(const MuyuCdspCore *core,
                                                  const MuyuCdspClientState *cs)
{
    if (!core || !cs || cs->ctx_id == 0u) return false;
    for (uint32_t i = 0u; i < MUYU_CDSP_MAX_CONTEXTS; ++i) {
        if (core->contexts[i].used && core->contexts[i].ctx_id == cs->ctx_id &&
            core->contexts[i].in_flight_invokes > 0u) {
            return true;
        }
    }
    return false;
}

/*
 * Release a client's active NSP performance vote if held. Refcounted across
 * clients so one client exiting never drops another active client's boost,
 * while the last voting client exiting always releases nsp.lvl = 0 (preserving
 * shared cx.lvl and mxc.lvl).
 */
static inline int muyu_cdsp_client_release_perf_vote(MuyuCdspCore *core,
                                                     MuyuCdspClientState *cs,
                                                     const MuyuCdspUcBackend *be)
{
    if (!core || !cs) return MUYU_CDSP_ERR_INVAL;
    if (!cs->perf_voted) return MUYU_CDSP_OK;

    cs->perf_voted = 0u;
    if (core->perf_vote_refs > 0u) {
        core->perf_vote_refs--;
    }
    if (core->perf_vote_refs == 0u && core->perf_voted) {
        if (core->boot_state == MuyuCdspBootReady) {
            MuyuCdspPerfVoteIn rel_in = { 0u, 0u };
            MuyuCdspRailBatch rails;
            const int rc = muyu_cdsp_core_perf_vote(core, &rel_in, &rails);
            if (rc != MUYU_CDSP_OK) {
                core->perf_voted = 0u;
                return rc;
            }
            if (!muyu_cdsp_power_batch_preserves_mxc(&rails, core->board.rails.mxc_addr)) {
                return MUYU_CDSP_ERR_INVAL;
            }
            if (be && be->apply_rails && rails.count > 0u) {
                return be->apply_rails(be->ctx, &rails);
            }
        } else {
            core->perf_voted = 0u;
        }
    }
    return MUYU_CDSP_OK;
}

/*
 * Invalidate an active client's hardware session on sleep/stop/fatal teardown
 * after compute SMMU tables and core contexts have already been torn down.
 * Releases each backing cookie without invoking SMMU unmap and marks the
 * client invalidated so post-resume cleanup never touches fresh SMMU CBs.
 */
static inline void muyu_cdsp_client_invalidate_hw(MuyuCdspClientState *cs,
                                                  void (*free_backing_only)(void *ctx, void *cookie),
                                                  void *ctx)
{
    if (!cs) return;
    for (uint32_t i = 0u; i < MUYU_CDSP_CLIENT_MAX_BUFS; ++i) {
        MuyuCdspClientBuf *b = &cs->bufs[i];
        if (!b->used) continue;
        if (free_backing_only && b->backing_cookie) {
            free_backing_only(ctx, b->backing_cookie);
        }
        memset(b, 0, sizeof(*b));
    }
    if (free_backing_only && cs->initmem_cookie) {
        free_backing_only(ctx, cs->initmem_cookie);
    }
    if (free_backing_only && cs->shell_cookie) {
        free_backing_only(ctx, cs->shell_cookie);
    }
    cs->initmem_cookie       = NULL;
    cs->initmem_iova32       = 0u;
    cs->initmem_aligned_size = 0ULL;
    cs->shell_cookie         = NULL;
    cs->shell_iova32         = 0u;
    cs->shell_aligned_size   = 0ULL;
    cs->buf_count            = 0u;
    cs->ctx_id               = 0u;
    cs->client_id            = 0;
    cs->cb_reg               = 0u;
    cs->pd_mode              = 0u;
    cs->perf_voted           = 0u;
    cs->dsp_attached         = 0u;
    cs->hw_invalidated       = 1u;
}

/*
 * Portable FastRPC control-buffer allocation + prepare + VA-map rollback
 * helper: guarantees desc/va/prepared are ALL cleanly rolled back and left
 * NULL/false on any failure so subsequent retries can allocate cleanly.
 */
typedef struct {
    void    *desc;
    uint8_t *va;
    uint32_t iova32;
    uint8_t  prepared;
    uint8_t  reserved[3];
} MuyuCdspCtrlBuf;

typedef struct {
    void     *ctx;
    void    *(*alloc_desc)(void *ctx, uint32_t bytes);
    int      (*prepare_desc)(void *ctx, void *desc);
    uint8_t *(*map_va)(void *ctx, void *desc);
    void     (*complete_desc)(void *ctx, void *desc);
    void     (*release_desc)(void *ctx, void *desc);
} MuyuCdspCtrlBufOps;

static inline bool muyu_cdsp_ctrl_buf_ensure(MuyuCdspCtrlBuf *buf,
                                             uint32_t bytes,
                                             uint32_t iova32,
                                             const MuyuCdspCtrlBufOps *ops)
{
    if (!buf || !ops || !ops->alloc_desc || !ops->prepare_desc ||
        !ops->map_va || !ops->complete_desc || !ops->release_desc || bytes == 0u) {
        return false;
    }
    if (buf->desc) {
        return buf->prepared != 0u && buf->va != NULL;
    }
    void *desc = ops->alloc_desc(ops->ctx, bytes);
    if (!desc) return false;
    if (ops->prepare_desc(ops->ctx, desc) != 0) {
        ops->release_desc(ops->ctx, desc);
        return false;
    }
    uint8_t *va = ops->map_va(ops->ctx, desc);
    if (!va) {
        ops->complete_desc(ops->ctx, desc);
        ops->release_desc(ops->ctx, desc);
        return false;
    }
    buf->desc     = desc;
    buf->va       = va;
    buf->iova32   = iova32;
    buf->prepared = 1u;
    return true;
}

static inline void muyu_cdsp_ctrl_buf_release(MuyuCdspCtrlBuf *buf,
                                              const MuyuCdspCtrlBufOps *ops)
{
    if (!buf || !buf->desc || !ops) return;
    if (buf->prepared && ops->complete_desc) {
        ops->complete_desc(ops->ctx, buf->desc);
    }
    if (ops->release_desc) {
        ops->release_desc(ops->ctx, buf->desc);
    }
    buf->desc     = NULL;
    buf->va       = NULL;
    buf->iova32   = 0u;
    buf->prepared = 0u;
}

/*
 * Teardown a client's entire session (called on explicit Close selector AND on
 * clientClose() / process exit!). Always releases every DMA descriptor, closes
 * the context in MuyuCdspCore, and drops any active NSP perf vote.
 */
static inline int muyu_cdsp_client_teardown(MuyuCdspCore *core,
                                            MuyuCdspClientState *cs,
                                            const MuyuCdspUcBackend *be)
{
    if (!core || !cs) return MUYU_CDSP_ERR_INVAL;
    if (cs->teardown_active) return MUYU_CDSP_ERR_BUSY;
    if (cs->ctx_id == 0u) {
        (void)muyu_cdsp_client_release_perf_vote(core, cs, be);
        return MUYU_CDSP_OK;
    }

    const uint32_t cid  = cs->ctx_id;
    const uint32_t cb   = cs->cb_reg;
    const uint32_t pd   = cs->pd_mode;
    const int32_t  clid = cs->client_id;

    /* First verify no in-flight invokes remain on this context */
    if (muyu_cdsp_client_has_in_flight(core, cs)) {
        return MUYU_CDSP_ERR_BUSY;
    }

    cs->teardown_active = 1u;

    /* Mark every buffer unmapping BEFORE any lock-dropping DSP control calls */
    for (uint32_t i = 0u; i < MUYU_CDSP_CLIENT_MAX_BUFS; ++i) {
        if (cs->bufs[i].used) cs->bufs[i].unmapping = 1u;
    }

    /* Unmap any persistent DSP MEM_MAP buffers before releasing the PD */
    for (uint32_t i = 0u; i < MUYU_CDSP_CLIENT_MAX_BUFS; ++i) {
        MuyuCdspClientBuf *b = &cs->bufs[i];
        if (!b->used || !b->dsp_mapped) continue;
        const uint32_t old_bid     = b->buf_id;
        const uint64_t old_vaddr   = b->dsp_vaddr;
        const uint64_t old_aligned = b->aligned_size;
        b->dsp_mapped = 0u;
        b->dsp_vaddr  = 0ULL;
        if (be && be->dsp_mem_unmap) {
            be->dsp_mem_unmap(be->ctx, cid, pd, clid, cb, old_bid, old_vaddr, old_aligned);
        }
        if (cs->hw_invalidated) break;
    }

    /* Clear dsp_attached BEFORE calling dsp_init_release (prevents duplicate release) */
    const uint8_t was_attached = cs->dsp_attached;
    cs->dsp_attached = 0u;
    if (was_attached && !cs->hw_invalidated && be && be->dsp_init_release) {
        be->dsp_init_release(be->ctx, cid, pd, clid, cb);
    }

    /*
     * If sleep/fatal teardown invalidated this client while fLock was dropped
     * inside dsp_mem_unmap / dsp_init_release, invalidateAllClientsLocked()
     * already freed all backing cookies and wiped core contexts. Never double-free!
     */
    if (cs->hw_invalidated) {
        cs->teardown_active = 0u;
        return MUYU_CDSP_OK;
    }

    for (uint32_t i = 0u; i < MUYU_CDSP_CLIENT_MAX_BUFS; ++i) {
        MuyuCdspClientBuf *b = &cs->bufs[i];
        if (!b->used) continue;
        MuyuCdspMunmapIn min;
        MuyuCdspMunmapOut mout;
        min.ctx_id = cid;
        min.buf_id = b->buf_id;
        (void)muyu_cdsp_buf_munmap(core, &min, &mout);
        if (be && be->free_dma && b->backing_cookie) {
            be->free_dma(be->ctx, cid, cb, b->iova32, b->aligned_size, b->backing_cookie);
        }
        memset(b, 0, sizeof(*b));
    }
    cs->buf_count = 0u;

    /* Release UserPD init_mem and shell DMA mappings after INIT_RELEASE */
    if (cs->initmem_cookie) {
        void *im_cookie       = cs->initmem_cookie;
        const uint32_t im_va  = cs->initmem_iova32;
        const uint64_t im_sz  = cs->initmem_aligned_size;
        cs->initmem_cookie       = NULL;
        cs->initmem_iova32       = 0u;
        cs->initmem_aligned_size = 0ULL;
        if (be && be->free_dma) {
            be->free_dma(be->ctx, cid, cb, im_va, im_sz, im_cookie);
        }
    }
    if (cs->shell_cookie) {
        void *sh_cookie       = cs->shell_cookie;
        const uint32_t sh_va  = cs->shell_iova32;
        const uint64_t sh_sz  = cs->shell_aligned_size;
        cs->shell_cookie       = NULL;
        cs->shell_iova32       = 0u;
        cs->shell_aligned_size = 0ULL;
        if (be && be->free_dma) {
            be->free_dma(be->ctx, cid, cb, sh_va, sh_sz, sh_cookie);
        }
    }

    const int rc = muyu_cdsp_ctx_close(core, cid);
    cs->ctx_id          = 0u;
    cs->client_id       = 0;
    cs->cb_reg          = 0u;
    cs->pd_mode         = 0u;
    cs->teardown_active = 0u;
    (void)muyu_cdsp_client_release_perf_vote(core, cs, be);
    return (rc == MUYU_CDSP_ERR_NOENT) ? MUYU_CDSP_OK : rc;
}

static inline uint32_t muyu_cdsp_clamp_timeout_ms(uint32_t req_ms)
{
    if (req_ms == 0u) return MUYU_CDSP_DEFAULT_INVOKE_TIMEOUT_MS;
    if (req_ms < MUYU_CDSP_MIN_INVOKE_TIMEOUT_MS) return MUYU_CDSP_MIN_INVOKE_TIMEOUT_MS;
    if (req_ms > MUYU_CDSP_MAX_INVOKE_TIMEOUT_MS) return MUYU_CDSP_MAX_INVOKE_TIMEOUT_MS;
    return req_ms;
}

/*
 * Strict UserClient ABI selector dispatcher matching MuyuCdspAbi.h.
 * Returns 0 (MUYU_CDSP_OK) when the transport call itself succeeded (with any
 * per-method ABI error recorded in the output struct's `status` field), or a
 * negative MUYU_CDSP_ERR_* when selector/buffer sizes are malformed.
 */
static inline int muyu_cdsp_uc_dispatch(MuyuCdspCore *core,
                                        MuyuCdspClientState *cs,
                                        const MuyuCdspUcBackend *be,
                                        uint32_t selector,
                                        const void *in_buf, size_t in_size,
                                        void *out_buf, size_t *out_size)
{
    if (!core || !cs) return MUYU_CDSP_ERR_INVAL;

    switch (selector) {
    case MuyuCdspMethodStatus: {
        if (!out_buf || !out_size || *out_size < sizeof(MuyuCdspStatus)) {
            return MUYU_CDSP_ERR_INVAL;
        }
        MuyuCdspStatus st;
        muyu_cdsp_core_get_status(core, &st);
        memcpy(out_buf, &st, sizeof(st));
        *out_size = sizeof(st);
        return MUYU_CDSP_OK;
    }

    case MuyuCdspMethodStats: {
        if (!out_buf || !out_size || *out_size < sizeof(MuyuCdspStats)) {
            return MUYU_CDSP_ERR_INVAL;
        }
        MuyuCdspStats st;
        muyu_cdsp_core_get_stats(core, &st);
        memcpy(out_buf, &st, sizeof(st));
        *out_size = sizeof(st);
        return MUYU_CDSP_OK;
    }

    case MuyuCdspMethodInitAttach: {
        if (!in_buf || in_size != sizeof(MuyuCdspInitAttachIn) ||
            !out_buf || !out_size || *out_size < sizeof(MuyuCdspInitAttachOut)) {
            return MUYU_CDSP_ERR_INVAL;
        }
        MuyuCdspInitAttachIn in;
        memcpy(&in, in_buf, sizeof(in));
        MuyuCdspInitAttachOut out;
        memset(&out, 0, sizeof(out));

        if (cs->closing || cs->hw_invalidated || cs->teardown_active) {
            out.status = MUYU_CDSP_ERR_BAD_STATE;
        } else if (cs->ctrl_in_progress) {
            out.status = MUYU_CDSP_ERR_BUSY;
        } else if (in.abi_version != MUYU_CDSP_ABI_VERSION || in.pd_mode > MuyuCdspPdSensors) {
            out.status = MUYU_CDSP_ERR_INVAL;
        } else if (cs->ctx_id != 0u) {
            out.status = MUYU_CDSP_ERR_BUSY;
        } else {
            cs->ctrl_in_progress = 1u;
            uint32_t cid = 0u, cb = 0u;
            int32_t clid = 0;
            const int rc = muyu_cdsp_ctx_open(core, in.pd_mode, in.flags, &cid, &clid, &cb);
            out.status = rc;
            if (rc == MUYU_CDSP_OK) {
                int32_t dsp_ret = 0;
                int drc = MUYU_CDSP_OK;
                if (be && be->dsp_init_attach) {
                    drc = be->dsp_init_attach(be->ctx, cid, in.pd_mode, clid, cb, &dsp_ret);
                }
                if (cs->hw_invalidated || cs->closing) {
                    if (!cs->hw_invalidated) {
                        (void)muyu_cdsp_ctx_close(core, cid);
                    }
                    out.status  = MUYU_CDSP_ERR_BAD_STATE;
                    out.dsp_ret = dsp_ret;
                } else if (drc != MUYU_CDSP_OK || dsp_ret != 0) {
                    (void)muyu_cdsp_ctx_close(core, cid);
                    out.status  = (drc != MUYU_CDSP_OK) ? drc : MUYU_CDSP_ERR_PROTO;
                    out.dsp_ret = dsp_ret;
                } else {
                    cs->ctx_id       = cid;
                    cs->client_id    = clid;
                    cs->cb_reg       = cb;
                    cs->pd_mode      = in.pd_mode;
                    cs->dsp_attached = (be && be->dsp_init_attach) ? 1u : 0u;
                    out.ctx_id       = cid;
                    out.cb_reg       = cb;
                    out.client_id    = clid;
                    out.dsp_ret      = 0;
                }
            }
            cs->ctrl_in_progress = 0u;
        }
        memcpy(out_buf, &out, sizeof(out));
        *out_size = sizeof(out);
        return MUYU_CDSP_OK;
    }

    case MuyuCdspMethodInitCreate: {
        if (!in_buf || in_size != sizeof(MuyuCdspInitCreateIn) ||
            !out_buf || !out_size || *out_size < sizeof(MuyuCdspInitCreateOut)) {
            return MUYU_CDSP_ERR_INVAL;
        }
        MuyuCdspInitCreateIn in;
        memcpy(&in, in_buf, sizeof(in));
        MuyuCdspInitCreateOut out;
        memset(&out, 0, sizeof(out));

        if (cs->closing || cs->hw_invalidated || cs->teardown_active) {
            out.status = MUYU_CDSP_ERR_BAD_STATE;
        } else if (cs->ctrl_in_progress) {
            out.status = MUYU_CDSP_ERR_BUSY;
        } else if (in.abi_version != MUYU_CDSP_ABI_VERSION ||
            in.shell_len == 0u || in.shell_len > MUYU_CDSP_MAX_SHELL_BYTES ||
            in.init_mem_bytes > MUYU_CDSP_MAX_INIT_MEM_BYTES ||
            in.shell_user_va == 0ULL) {
            out.status = MUYU_CDSP_ERR_INVAL;
        } else if (cs->ctx_id != 0u) {
            out.status = MUYU_CDSP_ERR_BUSY;
        } else {
            cs->ctrl_in_progress = 1u;
            uint32_t cid = 0u, cb = 0u;
            int32_t clid = 0;
            const int rc = muyu_cdsp_ctx_open(core, MuyuCdspPdUser, in.attrs, &cid, &clid, &cb);
            out.status = rc;
            if (rc == MUYU_CDSP_OK) {
                void *shell_cookie = NULL;
                void *initmem_cookie = NULL;
                uint32_t shell_iova32 = 0u, initmem_iova32 = 0u;
                uint64_t shell_aligned = 0ULL, initmem_aligned = 0ULL;
                int32_t dsp_ret = 0;
                int drc = MUYU_CDSP_OK;
                if (be && be->dsp_init_create) {
                    drc = be->dsp_init_create(be->ctx, cid, clid, cb, &in,
                                              &shell_cookie, &shell_iova32, &shell_aligned,
                                              &initmem_cookie, &initmem_iova32, &initmem_aligned,
                                              &dsp_ret);
                }
                const bool invalidated = (cs->hw_invalidated != 0u || cs->closing != 0u);
                if (invalidated || drc != MUYU_CDSP_OK || dsp_ret != 0) {
                    if (initmem_cookie && be && be->free_dma) {
                        be->free_dma(be->ctx, cid, cb, initmem_iova32, initmem_aligned, initmem_cookie);
                    }
                    if (shell_cookie && be && be->free_dma) {
                        be->free_dma(be->ctx, cid, cb, shell_iova32, shell_aligned, shell_cookie);
                    }
                    if (!cs->hw_invalidated) {
                        (void)muyu_cdsp_ctx_close(core, cid);
                    }
                    out.status  = invalidated ? MUYU_CDSP_ERR_BAD_STATE
                                              : ((drc != MUYU_CDSP_OK) ? drc : MUYU_CDSP_ERR_PROTO);
                    out.dsp_ret = dsp_ret;
                } else {
                    cs->ctx_id               = cid;
                    cs->client_id            = clid;
                    cs->cb_reg               = cb;
                    cs->pd_mode              = MuyuCdspPdUser;
                    cs->dsp_attached         = (be && be->dsp_init_create) ? 1u : 0u;
                    cs->shell_cookie         = shell_cookie;
                    cs->shell_iova32         = shell_iova32;
                    cs->shell_aligned_size   = shell_aligned;
                    cs->initmem_cookie       = initmem_cookie;
                    cs->initmem_iova32       = initmem_iova32;
                    cs->initmem_aligned_size = initmem_aligned;
                    out.ctx_id               = cid;
                    out.cb_reg               = cb;
                    out.client_id            = clid;
                    out.dsp_ret              = 0;
                }
            }
            cs->ctrl_in_progress = 0u;
        }
        memcpy(out_buf, &out, sizeof(out));
        *out_size = sizeof(out);
        return MUYU_CDSP_OK;
    }

    case MuyuCdspMethodMmap: {
        if (!in_buf || in_size != sizeof(MuyuCdspMmapIn) ||
            !out_buf || !out_size || *out_size < sizeof(MuyuCdspMmapOut)) {
            return MUYU_CDSP_ERR_INVAL;
        }
        MuyuCdspMmapIn in;
        memcpy(&in, in_buf, sizeof(in));
        MuyuCdspMmapOut out;
        memset(&out, 0, sizeof(out));

        if (cs->closing || cs->hw_invalidated || cs->teardown_active) {
            out.status = MUYU_CDSP_ERR_BAD_STATE;
        } else if (cs->ctrl_in_progress) {
            out.status = MUYU_CDSP_ERR_BUSY;
        } else if (cs->ctx_id == 0u || in.ctx_id != cs->ctx_id) {
            out.status = MUYU_CDSP_ERR_PERM;
        } else if ((in.flags & MUYU_CDSP_MEM_FLAG_HEAP) &&
                   (cs->pd_mode != MuyuCdspPdUser || !cs->dsp_attached || !be || !be->dsp_mem_map ||
                    in.flags != (MUYU_CDSP_MEM_FLAG_HEAP | MUYU_CDSP_MEM_FLAG_DSP_ONLY |
                                 MUYU_CDSP_MEM_FLAG_DSP_MAP | MUYU_CDSP_MEM_FLAG_CONTIG))) {
            out.status = MUYU_CDSP_ERR_INVAL;
        } else if (in.size == 0ULL || in.size > MUYU_CDSP_MAX_MAP_BYTES) {
            out.status = MUYU_CDSP_ERR_INVAL;
        } else if ((in.flags & MUYU_CDSP_MEM_FLAG_IMPORT_USER) != 0u && in.user_va == 0ULL) {
            out.status = MUYU_CDSP_ERR_INVAL;
        } else {
            cs->ctrl_in_progress = 1u;
            int free_slot = -1;
            for (uint32_t i = 0u; i < MUYU_CDSP_CLIENT_MAX_BUFS; ++i) {
                if (!cs->bufs[i].used) {
                    free_slot = (int)i;
                    break;
                }
            }
            if (free_slot < 0) {
                out.status = MUYU_CDSP_ERR_NOMEM;
            } else {
                const uint32_t cb_reg    = cs->cb_reg;
                const uint32_t pd_mode   = cs->pd_mode;
                const int32_t  client_id = cs->client_id;
                const uint8_t  attached  = cs->dsp_attached;
                const int rc = muyu_cdsp_buf_mmap(core, &in, &out);
                if (rc == MUYU_CDSP_OK) {
                    const uint32_t iova32 = (uint32_t)(out.dsp_iova & 0xFFFFFFFFULL);
                    void *cookie = NULL;
                    int dma_rc = MUYU_CDSP_OK;
                    if (be && be->alloc_dma) {
                        dma_rc = be->alloc_dma(be->ctx, in.ctx_id, cb_reg, in.flags,
                                               in.user_va, iova32, out.aligned_size, &cookie);
                    }
                    if (dma_rc != MUYU_CDSP_OK) {
                        MuyuCdspMunmapIn r_in = { in.ctx_id, out.buf_id };
                        MuyuCdspMunmapOut r_out;
                        (void)muyu_cdsp_buf_munmap(core, &r_in, &r_out);
                        memset(&out, 0, sizeof(out));
                        out.status = dma_rc;
                    } else {
                        uint64_t dsp_vaddr = 0ULL;
                        uint8_t  dsp_mapped = 0u;
                        int      map_fail_rc = MUYU_CDSP_OK;
                        if (pd_mode == MuyuCdspPdUser && attached &&
                            be && be->dsp_mem_map) {
                            int32_t map_dsp_ret = 0;
                            const int mrc = be->dsp_mem_map(
                                be->ctx, in.ctx_id, pd_mode, client_id, cb_reg,
                                out.buf_id, in.flags, out.dsp_iova, out.aligned_size,
                                &dsp_vaddr, &map_dsp_ret);
                            const bool invalidated = (cs->hw_invalidated != 0u ||
                                                      cs->closing != 0u ||
                                                      cs->teardown_active != 0u);
                            if (invalidated || mrc == MUYU_CDSP_ERR_BAD_STATE) {
                                /* ALWAYS roll back on sleep/fatal invalidation regardless of DSP_MAP flag */
                                map_fail_rc = MUYU_CDSP_ERR_BAD_STATE;
                            } else if (mrc == MUYU_CDSP_OK && map_dsp_ret == 0) {
                                dsp_mapped = 1u;
                            } else if ((in.flags & MUYU_CDSP_MEM_FLAG_DSP_MAP) != 0u) {
                                map_fail_rc = (mrc != MUYU_CDSP_OK) ? mrc : MUYU_CDSP_ERR_PROTO;
                            }
                        }
                        if (map_fail_rc != MUYU_CDSP_OK) {
                            if (be && be->free_dma && cookie) {
                                be->free_dma(be->ctx, in.ctx_id, cb_reg,
                                             iova32, out.aligned_size, cookie);
                            }
                            if (!cs->hw_invalidated) {
                                MuyuCdspMunmapIn r_in = { in.ctx_id, out.buf_id };
                                MuyuCdspMunmapOut r_out;
                                (void)muyu_cdsp_buf_munmap(core, &r_in, &r_out);
                            }
                            memset(&out, 0, sizeof(out));
                            out.status = map_fail_rc;
                        } else {
                            MuyuCdspClientBuf *slot = &cs->bufs[free_slot];
                            slot->used           = 1u;
                            slot->dsp_mapped     = dsp_mapped;
                            slot->unmapping      = 0u;
                            slot->buf_id         = out.buf_id;
                            slot->cpu_token      = ((in.flags & MUYU_CDSP_MEM_FLAG_DSP_ONLY) == 0u)
                                                 ? out.cpu_token : 0u;
                            slot->flags          = in.flags;
                            slot->iova32         = iova32;
                            slot->aligned_size   = out.aligned_size;
                            slot->dsp_vaddr      = dsp_vaddr;
                            slot->backing_cookie = cookie;
                            out.cpu_token        = slot->cpu_token;
                            if (in.flags & MUYU_CDSP_MEM_FLAG_HEAP) out.dsp_va = dsp_vaddr;
                            cs->buf_count++;
                        }
                    }
                }
            }
            cs->ctrl_in_progress = 0u;
        }
        memcpy(out_buf, &out, sizeof(out));
        *out_size = sizeof(out);
        return MUYU_CDSP_OK;
    }

    case MuyuCdspMethodMunmap: {
        if (!in_buf || in_size != sizeof(MuyuCdspMunmapIn) ||
            !out_buf || !out_size || *out_size < sizeof(MuyuCdspMunmapOut)) {
            return MUYU_CDSP_ERR_INVAL;
        }
        MuyuCdspMunmapIn in;
        memcpy(&in, in_buf, sizeof(in));
        MuyuCdspMunmapOut out;
        memset(&out, 0, sizeof(out));

        if (cs->closing || cs->hw_invalidated || cs->teardown_active) {
            out.status = MUYU_CDSP_ERR_BAD_STATE;
        } else if (cs->ctrl_in_progress) {
            out.status = MUYU_CDSP_ERR_BUSY;
        } else if (cs->ctx_id == 0u || in.ctx_id != cs->ctx_id) {
            out.status = MUYU_CDSP_ERR_PERM;
        } else {
            cs->ctrl_in_progress = 1u;
            MuyuCdspClientBuf *slot = muyu_cdsp_client_find_buf(cs, in.buf_id);
            if (!slot) {
                out.status = MUYU_CDSP_ERR_NOENT;
            } else if (slot->unmapping || muyu_cdsp_buf_is_busy(core, cs->ctx_id, in.buf_id)) {
                out.status = MUYU_CDSP_ERR_BUSY;
            } else {
                const uint32_t old_ctx        = cs->ctx_id;
                const uint32_t old_pd         = cs->pd_mode;
                const int32_t  old_clid       = cs->client_id;
                const uint32_t old_cb         = cs->cb_reg;
                const uint8_t  was_dsp_mapped = slot->dsp_mapped;
                const uint64_t old_dsp_vaddr  = slot->dsp_vaddr;
                const uint32_t old_iova32     = slot->iova32;
                const uint64_t old_aligned    = slot->aligned_size;
                void          *old_cookie     = slot->backing_cookie;
                slot->unmapping  = 1u;
                slot->dsp_mapped = 0u;
                slot->dsp_vaddr  = 0ULL;
                if (was_dsp_mapped && be && be->dsp_mem_unmap) {
                    be->dsp_mem_unmap(be->ctx, old_ctx, old_pd, old_clid,
                                      old_cb, in.buf_id, old_dsp_vaddr, old_aligned);
                }
                if (cs->hw_invalidated) {
                    /* Sleep/fatal invalidation already freed all cookies and cleared slots */
                    out.status = MUYU_CDSP_ERR_BAD_STATE;
                } else {
                    const int rc = muyu_cdsp_buf_munmap(core, &in, &out);
                    if (rc == MUYU_CDSP_OK) {
                        if (be && be->free_dma && old_cookie) {
                            be->free_dma(be->ctx, old_ctx, old_cb,
                                         old_iova32, old_aligned, old_cookie);
                        }
                        memset(slot, 0, sizeof(*slot));
                        if (cs->buf_count > 0u) cs->buf_count--;
                    } else {
                        slot->unmapping = 0u;
                    }
                }
            }
            cs->ctrl_in_progress = 0u;
        }
        memcpy(out_buf, &out, sizeof(out));
        *out_size = sizeof(out);
        return MUYU_CDSP_OK;
    }

    case MuyuCdspMethodInvoke: {
        if (!in_buf || in_size != sizeof(MuyuCdspInvokeIn) ||
            !out_buf || !out_size || *out_size < sizeof(MuyuCdspInvokeOut)) {
            return MUYU_CDSP_ERR_INVAL;
        }
        const MuyuCdspInvokeIn *in = (const MuyuCdspInvokeIn *)in_buf;
        MuyuCdspInvokeOut out;
        memset(&out, 0, sizeof(out));

        const uint32_t total = muyu_cdsp_sc_total(in->sc);
        if (cs->closing || cs->hw_invalidated || cs->teardown_active) {
            out.status = MUYU_CDSP_ERR_BAD_STATE;
        } else if (cs->ctx_id == 0u || in->ctx_id != cs->ctx_id) {
            out.status = MUYU_CDSP_ERR_PERM;
        } else if (core->boot_state != MuyuCdspBootReady) {
            out.status = MUYU_CDSP_ERR_BAD_STATE;
        } else if (in->handle == MUYU_CDSP_HANDLE_INIT) {
            /* FASTRPC_INIT_HANDLE (1) is kernel-only (matches Linux fastrpc.c) */
            out.status = MUYU_CDSP_ERR_PERM;
        } else if (total > MUYU_CDSP_MAX_INVOKE_ARGS) {
            out.status = MUYU_CDSP_ERR_INVAL;
        } else {
            /* Enforce per-client buffer ownership and inline bounds before backend dispatch */
            bool args_ok = true;
            int32_t arg_err = MUYU_CDSP_OK;
            uint64_t inline_total = 0ULL;
            for (uint32_t i = 0u; i < total; ++i) {
                const MuyuCdspInvokeArg *a = &in->args[i];
                if (a->buf_id != 0u) {
                    MuyuCdspClientBuf *slot = muyu_cdsp_client_find_buf(cs, a->buf_id);
                    if (!slot) {
                        args_ok = false;
                        arg_err = MUYU_CDSP_ERR_PERM;
                        break;
                    }
                    if (slot->unmapping) {
                        args_ok = false;
                        arg_err = MUYU_CDSP_ERR_BUSY;
                        break;
                    }
                    if (a->ptr_or_offset > slot->aligned_size ||
                        a->length > (slot->aligned_size - a->ptr_or_offset)) {
                        args_ok = false;
                        arg_err = MUYU_CDSP_ERR_INVAL;
                        break;
                    }
                } else if (a->length > 0ULL) {
                    if (a->ptr_or_offset == 0ULL ||
                        a->length > MUYU_CDSP_MAX_INLINE_BYTES ||
                        inline_total > (MUYU_CDSP_MAX_INLINE_BYTES - a->length)) {
                        args_ok = false;
                        arg_err = MUYU_CDSP_ERR_INVAL;
                        break;
                    }
                    inline_total += a->length;
                }
            }
            if (!args_ok) {
                out.status = arg_err;
            } else if (!be || !be->execute_invoke) {
                out.status = MUYU_CDSP_ERR_BAD_STATE;
            } else {
                const int rc = be->execute_invoke(be->ctx, in, &out);
                if (rc != MUYU_CDSP_OK && out.status == MUYU_CDSP_OK) {
                    out.status = rc;
                }
            }
        }
        memcpy(out_buf, &out, sizeof(out));
        *out_size = sizeof(out);
        return MUYU_CDSP_OK;
    }

    case MuyuCdspMethodPerfVote: {
        if (!in_buf || in_size != sizeof(MuyuCdspPerfVoteIn)) {
            return MUYU_CDSP_ERR_INVAL;
        }
        if (cs->closing || cs->hw_invalidated) {
            return MUYU_CDSP_ERR_BAD_STATE;
        }
        /* Require an open CDSP context before voting NSP rails */
        if (cs->ctx_id == 0u) {
            return MUYU_CDSP_ERR_PERM;
        }
        MuyuCdspPerfVoteIn in;
        memcpy(&in, in_buf, sizeof(in));
        if (in.enable != 0u) {
            MuyuCdspRailBatch rails;
            const uint8_t prev_core_voted = core->perf_voted;
            const int rc = muyu_cdsp_core_perf_vote(core, &in, &rails);
            if (rc != MUYU_CDSP_OK) return rc;
            if (!muyu_cdsp_power_batch_preserves_mxc(&rails, core->board.rails.mxc_addr)) {
                core->perf_voted = prev_core_voted;
                return MUYU_CDSP_ERR_INVAL;
            }
            if (be && be->apply_rails && rails.count > 0u) {
                const int arc = be->apply_rails(be->ctx, &rails);
                if (arc != MUYU_CDSP_OK) {
                    core->perf_voted = prev_core_voted;
                    return arc;
                }
            }
            if (!cs->perf_voted) {
                cs->perf_voted = 1u;
                core->perf_vote_refs++;
            }
            return MUYU_CDSP_OK;
        }
        if (cs->perf_voted) {
            if (core->boot_state != MuyuCdspBootReady) {
                return MUYU_CDSP_ERR_BAD_STATE;
            }
            if (core->perf_vote_refs > 1u) {
                cs->perf_voted = 0u;
                core->perf_vote_refs--;
                return MUYU_CDSP_OK;
            }
            MuyuCdspRailBatch rails;
            const int rc = muyu_cdsp_core_perf_vote(core, &in, &rails);
            if (rc != MUYU_CDSP_OK) return rc;
            if (!muyu_cdsp_power_batch_preserves_mxc(&rails, core->board.rails.mxc_addr)) {
                core->perf_voted = 1u;
                return MUYU_CDSP_ERR_INVAL;
            }
            if (be && be->apply_rails && rails.count > 0u) {
                const int arc = be->apply_rails(be->ctx, &rails);
                if (arc != MUYU_CDSP_OK) {
                    core->perf_voted = 1u;
                    return arc;
                }
            }
            cs->perf_voted = 0u;
            core->perf_vote_refs = 0u;
            return MUYU_CDSP_OK;
        }
        /* Client does not hold a vote: never drop another client's active boost */
        if (core->boot_state != MuyuCdspBootReady) {
            return MUYU_CDSP_ERR_BAD_STATE;
        }
        if (core->perf_vote_refs > 0u) {
            return MUYU_CDSP_OK;
        }
        MuyuCdspRailBatch rails;
        const int rc = muyu_cdsp_core_perf_vote(core, &in, &rails);
        if (rc != MUYU_CDSP_OK) return rc;
        if (!muyu_cdsp_power_batch_preserves_mxc(&rails, core->board.rails.mxc_addr)) {
            return MUYU_CDSP_ERR_INVAL;
        }
        if (be && be->apply_rails && rails.count > 0u) {
            return be->apply_rails(be->ctx, &rails);
        }
        return MUYU_CDSP_OK;
    }

    case MuyuCdspMethodClose: {
        if (!in_buf || in_size != sizeof(MuyuCdspCloseIn) ||
            !out_buf || !out_size || *out_size < sizeof(MuyuCdspCloseOut)) {
            return MUYU_CDSP_ERR_INVAL;
        }
        MuyuCdspCloseIn in;
        memcpy(&in, in_buf, sizeof(in));
        MuyuCdspCloseOut out;
        memset(&out, 0, sizeof(out));
        if (cs->hw_invalidated && cs->ctx_id == 0u) {
            out.status = MUYU_CDSP_OK;
        } else if (cs->teardown_active || cs->ctrl_in_progress) {
            out.status = MUYU_CDSP_ERR_BUSY;
        } else if (cs->ctx_id == 0u || in.ctx_id != cs->ctx_id) {
            out.status = MUYU_CDSP_ERR_PERM;
        } else {
            cs->ctrl_in_progress = 1u;
            out.status = muyu_cdsp_client_teardown(core, cs, be);
            cs->ctrl_in_progress = 0u;
        }
        memcpy(out_buf, &out, sizeof(out));
        *out_size = sizeof(out);
        return MUYU_CDSP_OK;
    }

    default:
        return MUYU_CDSP_ERR_INVAL;
    }
}

#ifdef __cplusplus
}
#endif

#endif /* MUYU_CDSP_RUNTIME_H */
