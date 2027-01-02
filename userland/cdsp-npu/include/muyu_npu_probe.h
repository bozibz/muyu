/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * muyu_npu_probe.h: CLI diagnostic and smoke benchmark interfaces for
 * Xiaomi Pad 7 Pro ("muyu", SM8635) CDSP/NPU bring-up verification.
 */
#ifndef MUYU_NPU_PROBE_H
#define MUYU_NPU_PROBE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "muyu_cdsprpc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Documented exit codes for muyu-npu-probe */
#define MUYU_PROBE_EXIT_OK            0
#define MUYU_PROBE_EXIT_ERROR         1
#define MUYU_PROBE_EXIT_NOT_READY     2 /* muyu-cdsp=0 / disabled / not ready / service absent */
#define MUYU_PROBE_EXIT_FAULTED       3 /* MuyuCdspBootFaulted */
#define MUYU_PROBE_EXIT_SHELL_MISSING 4 /* unsigned PD shell missing for --bench */

typedef enum {
    MUYU_PROBE_BENCH_FP16 = 0,
    MUYU_PROBE_BENCH_INT8 = 1,
} muyu_probe_bench_dtype_t;

typedef struct {
    bool     found;
    char     service_name[64];
    bool     has_state;
    char     state[64];
    bool     has_enabled;
    int64_t  enabled;
    bool     has_pas_dtb_rc;
    int64_t  pas_dtb_rc;
    bool     has_pas_rc;
    int64_t  pas_rc;
    bool     has_glink_open;
    int64_t  glink_open;
    bool     has_hmx_present;
    int64_t  hmx_present;
    bool     has_cb_count;
    int64_t  cb_count;
    bool     has_invokes;
    int64_t  invokes;
    bool     has_errors;
    int64_t  errors;
    bool     has_dsp_arch_rev;
    int64_t  dsp_arch_rev;
    bool     has_vtcm_size_bytes;
    int64_t  vtcm_size_bytes;
    bool     has_unsigned_pd_support;
    int64_t  unsigned_pd_support;
    bool     has_hvx_128b;
    int64_t  hvx_128b;
    bool     has_fw_version;
    char     fw_version[96];
} muyu_probe_ioreg_info_t;

typedef struct {
    bool     tsv_exists;
    bool     npud_sock_exists;
    uint32_t total_entries;
    uint32_t promoted_npu;
    uint32_t probing;
    uint32_t demoted_cpu;
    char     tsv_path[256];
    char     last_runtime_fp[128];
} muyu_probe_ane_summary_t;

typedef struct {
    bool                             do_ioreg;
    bool                             do_caps;
    bool                             do_ping;
    bool                             do_bench;
    bool                             do_ane;
    bool                             use_user_pd_for_ping;
    bool                             require_hmx;
    bool                             verbose;
    muyu_probe_bench_dtype_t         bench_dtype;
    uint32_t                         bench_iters;
    uint32_t                         bench_dim;
    const char                      *shell_path;
    const uint8_t                   *shell_bytes;
    size_t                           shell_len;
    const char                      *skel_uri;
    const char                      *ane_tsv_path;
    const char                      *npud_sock_path;
    const muyu_cdsp_transport_ops_t *transport;
    const muyu_probe_ioreg_info_t   *ioreg_override; /* optional for offline host tests */
    const char                      *compute_module; /* trusted local ELF for verified HMX GEMM */
} muyu_probe_options_t;

/* Query MuyuCdsp IORegistry properties on macOS (returns false if absent or non-Apple) */
bool muyu_npu_probe_read_ioreg(muyu_probe_ioreg_info_t *out_info);

/* Parse muyu_ane_gate gate_status.tsv readiness summary */
int muyu_npu_probe_read_ane_gate(const char *tsv_path, const char *npud_sock_path,
                                 muyu_probe_ane_summary_t *out_summary);

/* Execute probe according to opts, writing diagnostics to out_stream (stdout if NULL) */
int muyu_npu_probe_run(const muyu_probe_options_t *opts, FILE *out_stream);

#ifdef __cplusplus
}
#endif

#endif /* MUYU_NPU_PROBE_H */
