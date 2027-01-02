/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MuyuCdspPowerPolicy.h: Clean-room CDSP RPMh rail vote policy and VPU-ready
 * delayed-boot readiness gate.
 *
 * Key safety invariants encoded here:
 * 1. Shared cx.lvl & mxc.lvl preservation (APPS RSC single-voter rule):
 *    The APPS RPMh voter for cx.lvl is shared with MuyuThermal (dynamic bus/CX
 *    floor), MuyuGpu, and PianoVideo, and mxc.lvl is shared with PianoVideo
 *    (VPU) and PianoDpu (display scanout). Because RPMh does not aggregate
 *    across EL1 drivers inside APPS RSC, CDSP startup may vote {cx, mxc, nsp},
 *    but CDSP handover, normal teardown, error teardown, and fault recovery
 *    MUST ONLY release {nsp = 0} and MUST NEVER write a zero (or any) vote to
 *    cx.lvl or mxc.lvl, preventing VDD_CX brownout resets, VPU wedges, and
 *    display hangs.
 *
 * 2. Delayed-boot VPU readiness gate (sqlsec 5057ceb):
 *    Both VPU and CDSP initialize APPS SMMU state during bring-up. CDSP PAS
 *    start MUST wait for:
 *      (a) minimum post-boot settle duration,
 *      (b) VPU reporting READY with zero system errors, and
 *      (c) VPU remaining continuously ready across a stability hold window.
 *    The gate MUST NEVER boot on timeout or when VPU readiness drops.
 */
#ifndef MUYU_CDSP_POWER_POLICY_H
#define MUYU_CDSP_POWER_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "MuyuCdspBoard.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MUYU_CDSP_RAIL_BATCH_MAX 3u

typedef enum {
    MuyuCdspRailOpNone          = 0u,
    MuyuCdspRailOpStartupVote   = 1u, /* Votes cx, mxc, nsp */
    MuyuCdspRailOpProxyRelease  = 2u, /* Releases ONLY nsp=0; preserves shared cx & mxc */
    MuyuCdspRailOpPerfBoost     = 3u, /* Boosts ONLY nsp */
    MuyuCdspRailOpPerfRelease   = 4u, /* Releases ONLY nsp=0; preserves shared cx & mxc */
} MuyuCdspRailOpKind;

typedef struct {
    uint32_t           op_kind; /* MuyuCdspRailOpKind */
    uint32_t           count;
    uint32_t           addrs[MUYU_CDSP_RAIL_BATCH_MAX];
    uint32_t           vals[MUYU_CDSP_RAIL_BATCH_MAX];
    uint8_t            preserves_mxc;
    uint8_t            reserved[3];
} MuyuCdspRailBatch;

static inline void muyu_cdsp_rail_batch_clear(MuyuCdspRailBatch *b)
{
    if (!b) return;
    b->op_kind = MuyuCdspRailOpNone;
    b->count = 0u;
    for (uint32_t i = 0u; i < MUYU_CDSP_RAIL_BATCH_MAX; ++i) {
        b->addrs[i] = 0u;
        b->vals[i] = 0u;
    }
    b->preserves_mxc = 1u;
    b->reserved[0] = 0u;
    b->reserved[1] = 0u;
    b->reserved[2] = 0u;
}

/*
 * Encode startup proxy votes for CDSP PAS authentication:
 * writes cx.lvl, mxc.lvl, and nsp.lvl.
 */
static inline bool muyu_cdsp_power_encode_startup(const MuyuCdspRailTable *rails,
                                                  MuyuCdspRailBatch *out)
{
    if (!rails || !out) return false;
    muyu_cdsp_rail_batch_clear(out);
    if (rails->cx_addr == 0u || rails->mxc_addr == 0u || rails->nsp_addr == 0u) return false;
    if (rails->cx_addr == rails->mxc_addr || rails->cx_addr == rails->nsp_addr ||
        rails->mxc_addr == rails->nsp_addr) {
        return false;
    }
    if (rails->cx_boot_lvl == 0u || rails->mxc_boot_lvl == 0u || rails->nsp_boot_lvl == 0u) {
        return false;
    }
    out->op_kind       = MuyuCdspRailOpStartupVote;
    out->count         = 3u;
    out->addrs[0]      = rails->cx_addr;
    out->vals[0]       = rails->cx_boot_lvl;
    out->addrs[1]      = rails->mxc_addr;
    out->vals[1]       = rails->mxc_boot_lvl;
    out->addrs[2]      = rails->nsp_addr;
    out->vals[2]       = rails->nsp_boot_lvl;
    out->preserves_mxc = 1u; /* Raising/flooring mxc during boot never drops it */
    return true;
}

/*
 * Encode handover / stop / error / fault proxy rail release:
 * Releases ONLY nsp.lvl = 0. NEVER touches shared cx.lvl or mxc.lvl on APPS RSC.
 */
static inline bool muyu_cdsp_power_encode_release(const MuyuCdspRailTable *rails,
                                                  MuyuCdspRailBatch *out)
{
    if (!rails || !out) return false;
    muyu_cdsp_rail_batch_clear(out);
    if (rails->cx_addr == 0u || rails->mxc_addr == 0u || rails->nsp_addr == 0u) return false;
    if (rails->cx_addr == rails->mxc_addr || rails->nsp_addr == rails->mxc_addr ||
        rails->cx_addr == rails->nsp_addr) {
        return false;
    }
    out->op_kind       = MuyuCdspRailOpProxyRelease;
    out->count         = 1u;
    out->addrs[0]      = rails->nsp_addr;
    out->vals[0]       = 0u;
    out->preserves_mxc = 1u;
    return true;
}

/*
 * Encode NSP performance boost or release: touches ONLY nsp.lvl.
 */
static inline bool muyu_cdsp_power_encode_perf(const MuyuCdspRailTable *rails,
                                               bool enable,
                                               uint32_t requested_level,
                                               MuyuCdspRailBatch *out)
{
    if (!rails || !out) return false;
    muyu_cdsp_rail_batch_clear(out);
    if (rails->nsp_addr == 0u || rails->mxc_addr == 0u || rails->nsp_addr == rails->mxc_addr) {
        return false;
    }
    if (enable) {
        uint32_t lvl = (requested_level != 0u) ? requested_level : rails->nsp_perf_lvl;
        if (lvl == 0u) lvl = rails->nsp_boot_lvl;
        if (lvl == 0u) return false;
        out->op_kind  = MuyuCdspRailOpPerfBoost;
        out->count    = 1u;
        out->addrs[0] = rails->nsp_addr;
        out->vals[0]  = lvl;
    } else {
        out->op_kind  = MuyuCdspRailOpPerfRelease;
        out->count    = 1u;
        out->addrs[0] = rails->nsp_addr;
        out->vals[0]  = 0u;
    }
    out->preserves_mxc = 1u;
    return true;
}

/*
 * Safety invariant checker: verifies that a teardown/release/perf batch NEVER
 * writes to shared cx_addr or mxc_addr, and that a startup batch NEVER writes
 * 0 to cx_addr or mxc_addr.
 */
static inline bool muyu_cdsp_power_batch_preserves_shared_rails(const MuyuCdspRailBatch *batch,
                                                                uint32_t cx_addr,
                                                                uint32_t mxc_addr)
{
    if (!batch || cx_addr == 0u || mxc_addr == 0u || cx_addr == mxc_addr ||
        batch->count > MUYU_CDSP_RAIL_BATCH_MAX) {
        return false;
    }
    for (uint32_t i = 0u; i < batch->count; ++i) {
        if (batch->addrs[i] == cx_addr || batch->addrs[i] == mxc_addr) {
            if (batch->op_kind == MuyuCdspRailOpStartupVote) {
                if (batch->vals[i] == 0u) return false;
            } else {
                /* Release/perf batches must never touch shared cx_addr or mxc_addr */
                return false;
            }
        }
    }
    return true;
}

/*
 * Legacy helper checking shared mxc_addr preservation.
 */
static inline bool muyu_cdsp_power_batch_preserves_mxc(const MuyuCdspRailBatch *batch,
                                                       uint32_t mxc_addr)
{
    if (!batch || mxc_addr == 0u || batch->count > MUYU_CDSP_RAIL_BATCH_MAX) return false;
    for (uint32_t i = 0u; i < batch->count; ++i) {
        if (batch->addrs[i] == mxc_addr) {
            if (batch->op_kind == MuyuCdspRailOpStartupVote) {
                if (batch->vals[i] == 0u) return false;
            } else {
                /* Release/perf batches must never touch mxc_addr at all */
                return false;
            }
        }
    }
    return true;
}

/* ==================== Delayed-Boot VPU Readiness Gate (5057ceb) ==================== */

#define MUYU_CDSP_DEFAULT_BOOT_SETTLE_MS 60000u /* 60s login/video settle */
#define MUYU_CDSP_DEFAULT_VPU_TIMEOUT_MS 90000u /* 90s wait for VPU READY */
#define MUYU_CDSP_DEFAULT_VPU_STABLE_MS  3000u  /* 3s continuous VPU READY hold */

typedef enum {
    MuyuCdspVpuGatePending    = 0u, /* Still waiting for settle or VPU READY */
    MuyuCdspVpuGateStabilize  = 1u, /* VPU READY observed, holding stability window */
    MuyuCdspVpuGatePassed     = 2u, /* Safe to start CDSP PAS */
    MuyuCdspVpuGateTimedOut   = 3u, /* Fail-closed: timeout expired, NEVER boot */
    MuyuCdspVpuGateVpuError   = 4u, /* Fail-closed: VPU reported sys_err != 0 */
    MuyuCdspVpuGateVpuLost    = 5u, /* Fail-closed: VPU lost readiness during hold */
} MuyuCdspVpuGateState;

typedef struct {
    uint64_t now_ms;        /* Monotonic clock in milliseconds */
    uint8_t  vpu_ready;     /* 1 iff PianoVideo VPU reports READY */
    uint8_t  vpu_sys_err;   /* Non-zero iff VPU reports a system error */
    uint8_t  reserved[6];
} MuyuCdspVpuSnapshot;

typedef struct {
    uint32_t boot_settle_ms;
    uint32_t vpu_timeout_ms;
    uint32_t vpu_stable_ms;
    uint32_t state;             /* MuyuCdspVpuGateState */
    uint64_t wait_start_ms;
    uint64_t ready_since_ms;
    uint8_t  initialized;
    uint8_t  saw_ready;
    uint8_t  reserved[6];
} MuyuCdspVpuGate;

static inline void muyu_cdsp_vpu_gate_init(MuyuCdspVpuGate *g,
                                           uint64_t start_ms,
                                           uint32_t boot_settle_ms,
                                           uint32_t vpu_timeout_ms,
                                           uint32_t vpu_stable_ms)
{
    if (!g) return;
    g->boot_settle_ms = (boot_settle_ms > 0u) ? boot_settle_ms : MUYU_CDSP_DEFAULT_BOOT_SETTLE_MS;
    g->vpu_timeout_ms = (vpu_timeout_ms > 0u) ? vpu_timeout_ms : MUYU_CDSP_DEFAULT_VPU_TIMEOUT_MS;
    g->vpu_stable_ms  = (vpu_stable_ms > 0u)  ? vpu_stable_ms  : MUYU_CDSP_DEFAULT_VPU_STABLE_MS;
    g->state          = MuyuCdspVpuGatePending;
    g->wait_start_ms  = start_ms;
    g->ready_since_ms = 0ULL;
    g->initialized    = 1u;
    g->saw_ready      = 0u;
    for (uint32_t i = 0u; i < 6u; ++i) g->reserved[i] = 0u;
}

/*
 * Advance the delayed-boot VPU readiness gate with a fresh VPU status snapshot.
 * Enforces fail-closed rules:
 *   - Monotonic time regression is rejected safely without advancing.
 *   - Any VPU system error transitions immediately to MuyuCdspVpuGateVpuError.
 *   - Before boot_settle_ms has elapsed, gate stays Pending (even if VPU is already ready).
 *   - After boot_settle_ms, if VPU is not ready before wait_start_ms + boot_settle_ms + vpu_timeout_ms,
 *     gate fails closed to MuyuCdspVpuGateTimedOut (NEVER boots on timeout).
 *   - Once VPU is ready after settle, it must remain continuously ready for vpu_stable_ms;
 *     losing readiness during stabilization fails closed to MuyuCdspVpuGateVpuLost.
 */
static inline MuyuCdspVpuGateState muyu_cdsp_vpu_gate_poll(MuyuCdspVpuGate *g,
                                                           const MuyuCdspVpuSnapshot *snap)
{
    if (!g || !snap || !g->initialized) return MuyuCdspVpuGateVpuError;
    if (g->state == MuyuCdspVpuGatePassed ||
        g->state == MuyuCdspVpuGateTimedOut ||
        g->state == MuyuCdspVpuGateVpuError ||
        g->state == MuyuCdspVpuGateVpuLost) {
        return (MuyuCdspVpuGateState)g->state;
    }

    if (snap->vpu_sys_err != 0u) {
        g->state = MuyuCdspVpuGateVpuError;
        return MuyuCdspVpuGateVpuError;
    }

    if (snap->now_ms < g->wait_start_ms) {
        return (MuyuCdspVpuGateState)g->state;
    }

    const uint64_t elapsed_ms = snap->now_ms - g->wait_start_ms;
    if (elapsed_ms < (uint64_t)g->boot_settle_ms) {
        return MuyuCdspVpuGatePending;
    }

    if (g->state == MuyuCdspVpuGateStabilize) {
        if (!snap->vpu_ready) {
            g->state = MuyuCdspVpuGateVpuLost;
            return MuyuCdspVpuGateVpuLost;
        }
        if (snap->now_ms >= g->ready_since_ms &&
            (snap->now_ms - g->ready_since_ms) >= (uint64_t)g->vpu_stable_ms) {
            g->state = MuyuCdspVpuGatePassed;
            return MuyuCdspVpuGatePassed;
        }
        return MuyuCdspVpuGateStabilize;
    }

    /* Past boot settle window, waiting for VPU READY */
    const uint64_t wait_elapsed = elapsed_ms - (uint64_t)g->boot_settle_ms;
    if (snap->vpu_ready) {
        g->saw_ready      = 1u;
        g->ready_since_ms = snap->now_ms;
        g->state          = MuyuCdspVpuGateStabilize;
        return MuyuCdspVpuGateStabilize;
    }

    if (wait_elapsed >= (uint64_t)g->vpu_timeout_ms) {
        g->state = MuyuCdspVpuGateTimedOut;
        return MuyuCdspVpuGateTimedOut;
    }

    return MuyuCdspVpuGatePending;
}

#ifdef __cplusplus
}
#endif

#endif /* MUYU_CDSP_POWER_POLICY_H */
