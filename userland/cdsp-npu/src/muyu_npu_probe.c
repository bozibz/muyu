/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * muyu_npu_probe.c: Diagnostic & smoke benchmark CLI tool for Xiaomi Pad 7 Pro
 * ("muyu", SM8635) CDSP/NPU bring-up.
 *
 * Capabilities:
 *   - Inspects MuyuCdsp IORegistry properties (muyu-cdsp-state, cdsp-pas-rc,
 *     cdsp-glink-open, cdsp-hmx-present, cdsp-cb-count, cdsp-invokes, etc.).
 *   - Opens MuyuCdspUserClient via libcdsprpc and queries get_caps / status /
 *     stats (HMX, VTCM, CB count, firmware version, unsigned shell path).
 *   - Runs a FastRPC control ping (--ping).
 *   - Runs an optional unsigned PD attach + small HVX/HMX INT8/FP16 GEMM
 *     dispatch benchmark (--bench), reporting not-ready/disabled cleanly with
 *     documented exit codes when muyu-cdsp=0 or firmware is not live.
 *   - Inspects muyu_ane_gate readiness state (--ane).
 */
#include "muyu_npu_probe.h"
#include "muyu_compute.h"
#include "muyu_npu_graph.h"
#include "muyu_npud.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#if defined(__APPLE__) && !defined(MUYU_CDSP_NO_IOKIT) && !defined(MUYU_CDSP_HOST_MOCK)
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#endif

#define MUYU_ANE_DEFAULT_TSV_PATH "/var/db/muyu-ane/gate_status.tsv"
#define MUYU_PROBE_DEFAULT_ITERS  10u
#define MUYU_PROBE_DEFAULT_DIM    64u

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* =========================================================================
 * IORegistry inspection
 * ========================================================================= */

#if defined(__APPLE__) && !defined(MUYU_CDSP_NO_IOKIT) && !defined(MUYU_CDSP_HOST_MOCK)

static bool cf_read_string_prop(io_registry_entry_t entry, CFStringRef key,
                                char *out_buf, size_t out_sz)
{
    if (!out_buf || out_sz == 0u) return false;
    CFTypeRef val = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0u);
    if (!val) return false;

    bool ok = false;
    if (CFGetTypeID(val) == CFStringGetTypeID()) {
        ok = CFStringGetCString((CFStringRef)val, out_buf, (CFIndex)out_sz, kCFStringEncodingUTF8);
    }
    CFRelease(val);
    return ok;
}

static bool cf_read_int64_prop(io_registry_entry_t entry, CFStringRef key, int64_t *out_val)
{
    if (!out_val) return false;
    CFTypeRef val = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0u);
    if (!val) return false;

    bool ok = false;
    CFTypeID tid = CFGetTypeID(val);
    if (tid == CFBooleanGetTypeID()) {
        *out_val = CFBooleanGetValue((CFBooleanRef)val) ? 1 : 0;
        ok = true;
    } else if (tid == CFNumberGetTypeID()) {
        int64_t v = 0;
        if (CFNumberGetValue((CFNumberRef)val, kCFNumberSInt64Type, &v)) {
            *out_val = v;
            ok = true;
        }
    }
    CFRelease(val);
    return ok;
}

static io_service_t match_service(const char *name)
{
    if (!name || !*name) return IO_OBJECT_NULL;
    CFMutableDictionaryRef matching = IOServiceMatching(name);
    if (!matching) return IO_OBJECT_NULL;
    return IOServiceGetMatchingService(kIOMainPortDefault, matching);
}

bool muyu_npu_probe_read_ioreg(muyu_probe_ioreg_info_t *out_info)
{
    if (!out_info) return false;
    memset(out_info, 0, sizeof(*out_info));

    const char *matched_name = MUYU_CDSP_IOKIT_SERVICE_NAME;
    const char *env_svc = getenv("MUYU_CDSP_SERVICE");
    io_service_t svc = IO_OBJECT_NULL;

    if (env_svc && *env_svc) {
        matched_name = env_svc;
        svc = match_service(env_svc);
    } else {
        svc = match_service(MUYU_CDSP_IOKIT_SERVICE_NAME);
        if (svc == IO_OBJECT_NULL) {
            matched_name = MUYU_CDSP_SERVICE_NAME;
            svc = match_service(MUYU_CDSP_SERVICE_NAME);
        }
    }
    if (svc == IO_OBJECT_NULL) {
        return false;
    }

    out_info->found = true;
    snprintf(out_info->service_name, sizeof(out_info->service_name), "%s", matched_name);

    out_info->has_state = cf_read_string_prop(
        svc, CFSTR("muyu-cdsp-state"), out_info->state, sizeof(out_info->state));
    out_info->has_enabled = cf_read_int64_prop(
        svc, CFSTR("muyu-cdsp-enabled"), &out_info->enabled);
    out_info->has_pas_dtb_rc = cf_read_int64_prop(
        svc, CFSTR("cdsp-pas-dtb-rc"), &out_info->pas_dtb_rc);
    out_info->has_pas_rc = cf_read_int64_prop(
        svc, CFSTR("cdsp-pas-rc"), &out_info->pas_rc);
    out_info->has_glink_open = cf_read_int64_prop(
        svc, CFSTR("cdsp-glink-open"), &out_info->glink_open);
    out_info->has_hmx_present = cf_read_int64_prop(
        svc, CFSTR("cdsp-hmx-present"), &out_info->hmx_present);
    out_info->has_cb_count = cf_read_int64_prop(
        svc, CFSTR("cdsp-cb-count"), &out_info->cb_count);
    out_info->has_invokes = cf_read_int64_prop(
        svc, CFSTR("cdsp-invokes"), &out_info->invokes);
    out_info->has_errors = cf_read_int64_prop(
        svc, CFSTR("cdsp-errors"), &out_info->errors);
    out_info->has_dsp_arch_rev = cf_read_int64_prop(
        svc, CFSTR("cdsp-dsp-arch-rev"), &out_info->dsp_arch_rev);
    out_info->has_vtcm_size_bytes = cf_read_int64_prop(
        svc, CFSTR("cdsp-vtcm-size-bytes"), &out_info->vtcm_size_bytes);
    out_info->has_unsigned_pd_support = cf_read_int64_prop(
        svc, CFSTR("cdsp-unsigned-pd-support"), &out_info->unsigned_pd_support);
    out_info->has_hvx_128b = cf_read_int64_prop(
        svc, CFSTR("cdsp-hvx-128b"), &out_info->hvx_128b);
    out_info->has_fw_version = cf_read_string_prop(
        svc, CFSTR("cdsp-fw-version"), out_info->fw_version, sizeof(out_info->fw_version));

    IOObjectRelease(svc);
    return true;
}

#else

bool muyu_npu_probe_read_ioreg(muyu_probe_ioreg_info_t *out_info)
{
    if (!out_info) return false;
    memset(out_info, 0, sizeof(*out_info));
    return false;
}

#endif

/* =========================================================================
 * ANE gate readiness inspection
 * ========================================================================= */

int muyu_npu_probe_read_ane_gate(const char *tsv_path, const char *npud_sock_path,
                                 muyu_probe_ane_summary_t *out_summary)
{
    if (!out_summary) return -EINVAL;
    memset(out_summary, 0, sizeof(*out_summary));

    const char *path = (tsv_path && *tsv_path) ? tsv_path : getenv("MUYU_ANE_GATE_TSV");
    if (!path || !*path) path = MUYU_ANE_DEFAULT_TSV_PATH;
    snprintf(out_summary->tsv_path, sizeof(out_summary->tsv_path), "%s", path);

    const char *sock = (npud_sock_path && *npud_sock_path)
                           ? npud_sock_path
                           : MUYU_NPUD_DEFAULT_SOCK_PATH;
    struct stat st;
    if (stat(sock, &st) == 0) {
        out_summary->npud_sock_exists = true;
    }

    FILE *fp = fopen(path, "r");
    if (!fp) {
        out_summary->tsv_exists = false;
        return 0;
    }
    out_summary->tsv_exists = true;

    char line[1024];
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r' || line[0] == '\0') {
            continue;
        }
        size_t len = strlen(line);
        while (len > 0u && (line[len - 1u] == '\n' || line[len - 1u] == '\r')) {
            line[--len] = '\0';
        }

        /* Columns: hash \t state \t pass_cnt \t min_cos \t max_abs \t max_rel \t runtime_fp \t note */
        char *cols[8];
        size_t ncols = 0u;
        char *p = line;
        while (ncols < 8u) {
            cols[ncols++] = p;
            char *tab = strchr(p, '\t');
            if (!tab) break;
            *tab = '\0';
            p = tab + 1;
        }
        if (ncols < 2u || cols[0][0] == '\0') continue;

        out_summary->total_entries++;
        if (strcmp(cols[1], "PROMOTED_NPU") == 0) {
            out_summary->promoted_npu++;
        } else if (strcmp(cols[1], "DEMOTED_CPU") == 0) {
            out_summary->demoted_cpu++;
        } else {
            out_summary->probing++;
        }
        if (ncols >= 7u && cols[6][0] != '\0') {
            snprintf(out_summary->last_runtime_fp, sizeof(out_summary->last_runtime_fp), "%s", cols[6]);
        }
    }
    fclose(fp);
    return 0;
}

/* =========================================================================
 * Reporting helpers
 * ========================================================================= */

static void print_ioreg_report(FILE *out, const muyu_probe_ioreg_info_t *info)
{
    fprintf(out, "[ioreg]\n");
    if (!info->found) {
        fprintf(out, "  service          : not-found (checked %s, %s)\n",
                MUYU_CDSP_IOKIT_SERVICE_NAME, MUYU_CDSP_SERVICE_NAME);
        return;
    }
    fprintf(out, "  service          : %s\n", info->service_name);
    fprintf(out, "  muyu-cdsp-state  : %s\n", info->has_state ? info->state : "<absent>");
    if (info->has_enabled) {
        fprintf(out, "  muyu-cdsp-enabled: %lld\n", (long long)info->enabled);
    }
    if (info->has_pas_dtb_rc) {
        fprintf(out, "  cdsp-pas-dtb-rc  : %lld\n", (long long)info->pas_dtb_rc);
    }
    fprintf(out, "  cdsp-pas-rc      : ");
    if (info->has_pas_rc) fprintf(out, "%lld\n", (long long)info->pas_rc);
    else fprintf(out, "<absent>\n");

    fprintf(out, "  cdsp-glink-open  : ");
    if (info->has_glink_open) fprintf(out, "%lld\n", (long long)info->glink_open);
    else fprintf(out, "<absent>\n");

    fprintf(out, "  cdsp-hmx-present : ");
    if (info->has_hmx_present) fprintf(out, "%lld\n", (long long)info->hmx_present);
    else fprintf(out, "<absent>\n");

    fprintf(out, "  cdsp-cb-count    : ");
    if (info->has_cb_count) fprintf(out, "%lld\n", (long long)info->cb_count);
    else fprintf(out, "<absent>\n");

    fprintf(out, "  cdsp-invokes     : ");
    if (info->has_invokes) fprintf(out, "%lld\n", (long long)info->invokes);
    else fprintf(out, "<absent>\n");

    if (info->has_errors) {
        fprintf(out, "  cdsp-errors      : %lld\n", (long long)info->errors);
    }
    if (info->has_dsp_arch_rev) {
        fprintf(out, "  cdsp-dsp-arch-rev: 0x%llx\n", (unsigned long long)info->dsp_arch_rev);
    }
    if (info->has_vtcm_size_bytes) {
        fprintf(out, "  cdsp-vtcm-bytes  : %lld (%lld KiB)\n",
                (long long)info->vtcm_size_bytes,
                (long long)(info->vtcm_size_bytes / 1024));
    }
    if (info->has_unsigned_pd_support) {
        fprintf(out, "  cdsp-unsigned-pd : %lld\n", (long long)info->unsigned_pd_support);
    }
    if (info->has_hvx_128b) {
        fprintf(out, "  cdsp-hvx-128b    : %lld\n", (long long)info->hvx_128b);
    }
    if (info->has_fw_version) {
        fprintf(out, "  cdsp-fw-version  : %s\n", info->fw_version);
    }
}

static void print_caps_report(FILE *out, int caps_rc, const muyu_cdsp_caps_t *caps,
                              const muyu_probe_ioreg_info_t *ioreg)
{
    fprintf(out, "[userclient / get_caps]\n");
    if (caps_rc != 0) {
        const char *reason = (caps_rc == -ENOENT) ? "service-not-found"
                           : (caps_rc == -ENODEV) ? "disabled"
                           : (caps_rc == -ENOSYS) ? "iokit-unavailable"
                                                  : "open-or-query-failed";
        fprintf(out, "  status           : unavailable (%s, rc=%d: %s)\n",
                reason, caps_rc, strerror(-caps_rc));
        fprintf(out, "  unsigned_shell   : %s\n",
                caps->shell_found ? caps->shell_path : "not-found");
        return;
    }

    const MuyuCdspStatus *st = &caps->status;
    const bool is_disabled = (!caps->board_configured && st->boot_state == MuyuCdspBootOff);
    fprintf(out, "  abi_version      : %u\n", st->abi_version);
    fprintf(out, "  boot_state       : %s (%u)%s\n",
            muyu_cdsp_boot_state_str((MuyuCdspBootState)st->boot_state),
            st->boot_state,
            is_disabled ? " [muyu-cdsp=0 / disabled]" : "");
    fprintf(out, "  flags            : 0x%08x (board=%u vpu_gate=%u glink=%u coherent=%u mxc_keep=%u hmx=%u unsigned_pd=%u)\n",
            st->flags,
            caps->board_configured ? 1u : 0u,
            caps->vpu_gate_passed ? 1u : 0u,
            caps->glink_up ? 1u : 0u,
            caps->dma_coherent ? 1u : 0u,
            caps->mxc_preserved ? 1u : 0u,
            caps->hmx_present ? 1u : 0u,
            caps->unsigned_pd_supported ? 1u : 0u);
    fprintf(out, "  hmx_present      : %s\n", caps->hmx_present ? "yes" : "no");
    if (ioreg && ioreg->has_dsp_arch_rev && ioreg->dsp_arch_rev > 0) {
        fprintf(out, "  dsp_arch_rev     : 0x%llx\n", (unsigned long long)ioreg->dsp_arch_rev);
    }
    if (ioreg && ioreg->has_hvx_128b) {
        fprintf(out, "  hvx_128b         : %lld\n", (long long)ioreg->hvx_128b);
    }
    if (st->vtcm_size_bytes > 0u) {
        fprintf(out, "  vtcm_size_bytes  : %llu (%llu KiB)\n",
                (unsigned long long)st->vtcm_size_bytes,
                (unsigned long long)(st->vtcm_size_bytes / 1024ULL));
    } else if (ioreg && ioreg->has_vtcm_size_bytes && ioreg->vtcm_size_bytes > 0) {
        fprintf(out, "  vtcm_size_bytes  : %lld (%lld KiB) [ioreg]\n",
                (long long)ioreg->vtcm_size_bytes,
                (long long)(ioreg->vtcm_size_bytes / 1024));
    } else {
        fprintf(out, "  vtcm_size_bytes  : 0 (unprobed)\n");
    }
    fprintf(out, "  cb_count         : %u\n", st->cb_count);
    fprintf(out, "  firmware_version : %s\n",
            (ioreg && ioreg->has_fw_version) ? ioreg->fw_version : "unprobed (runtime)");
    fprintf(out, "  active           : contexts=%u buffers=%u invokes=%u mapped_bytes=%llu\n",
            st->active_contexts, st->active_buffers, st->active_invokes,
            (unsigned long long)st->mapped_bytes);
    fprintf(out, "  last_error       : %d\n", st->last_error);
    fprintf(out, "  unsigned_shell   : %s\n",
            caps->shell_found ? caps->shell_path : "not-found");

    if (caps->stats_valid) {
        const MuyuCdspStats *s = &caps->stats;
        fprintf(out, "  stats            : boot=%llu/%llu faults=%llu invokes=%llu (ok=%llu err=%llu) "
                     "mmap=%llu munmap=%llu mxc_preserved=%llu vpu_reject=%llu\n",
                (unsigned long long)s->boot_successes,
                (unsigned long long)s->boot_attempts,
                (unsigned long long)s->fault_count,
                (unsigned long long)s->invoke_total,
                (unsigned long long)s->invoke_ok,
                (unsigned long long)s->invoke_err,
                (unsigned long long)s->mmap_total,
                (unsigned long long)s->munmap_total,
                (unsigned long long)s->mxc_preserved_teardowns,
                (unsigned long long)s->vpu_gate_rejections);
    }
}

static void print_ane_report(FILE *out, const muyu_probe_ane_summary_t *ane)
{
    const char *readiness = "uninitialized";
    if (ane->tsv_exists) {
        if (ane->promoted_npu > 0u) {
            readiness = "promoted-npu-active";
        } else if (ane->probing > 0u) {
            readiness = "probing";
        } else if (ane->demoted_cpu > 0u) {
            readiness = "demoted-cpu-only";
        } else {
            readiness = "empty";
        }
    }

    fprintf(out, "[muyu_ane_gate]\n");
    fprintf(out, "  readiness        : %s\n", readiness);
    fprintf(out, "  gate_status_tsv  : %s (%s)\n",
            ane->tsv_path, ane->tsv_exists ? "present" : "absent");
    fprintf(out, "  npud_socket      : %s\n",
            ane->npud_sock_exists ? "present" : "absent");
    fprintf(out, "  entries          : total=%u PROMOTED_NPU=%u PROBING=%u DEMOTED_CPU=%u\n",
            ane->total_entries, ane->promoted_npu, ane->probing, ane->demoted_cpu);
    if (ane->last_runtime_fp[0] != '\0') {
        fprintf(out, "  runtime_fp       : %s\n", ane->last_runtime_fp);
    }
}

static int classify_readiness_exit(int caps_rc, const muyu_cdsp_caps_t *caps)
{
    if (caps_rc != 0) {
        return MUYU_PROBE_EXIT_NOT_READY;
    }
    if (caps->status.boot_state == MuyuCdspBootFaulted) {
        return MUYU_PROBE_EXIT_FAULTED;
    }
    if (!caps->board_configured ||
        caps->status.boot_state != MuyuCdspBootReady ||
        !caps->glink_up) {
        return MUYU_PROBE_EXIT_NOT_READY;
    }
    return MUYU_PROBE_EXIT_OK;
}

static void print_dsp_info_line(FILE *out, const muyu_cdsp_dsp_info_t *info)
{
    if (!info || !info->valid) return;
    fprintf(out,
            "  dsp_info         : arch_ver=0x%x unsigned_pd=%u hvx_64b=%u hvx_128b=%u "
            "vtcm=%llu KiB (page=%u x count=%u) hmx_depth=%u hmx_spatial=%u\n",
            info->arch_ver,
            info->unsigned_pd_support,
            info->hvx_support_64b,
            info->hvx_support_128b,
            (unsigned long long)(info->vtcm_size_bytes / 1024ULL),
            info->vtcm_page_bytes,
            info->vtcm_count,
            info->hmx_support_depth,
            info->hmx_support_spatial);
}

static int run_ping(FILE *out, const muyu_probe_options_t *opts,
                    int caps_rc, const muyu_cdsp_caps_t *caps)
{
    fprintf(out, "[ping]\n");
    int ready_exit = classify_readiness_exit(caps_rc, caps);
    if (ready_exit != MUYU_PROBE_EXIT_OK) {
        const char *st_str = (caps_rc == 0)
                                 ? muyu_cdsp_boot_state_str((MuyuCdspBootState)caps->status.boot_state)
                                 : "unavailable";
        fprintf(out, "  result           : %s (state=%s, caps_rc=%d, exit=%d)\n",
                (ready_exit == MUYU_PROBE_EXIT_FAULTED) ? "faulted" : "not-ready/disabled",
                st_str, caps_rc, ready_exit);
        return ready_exit;
    }

    muyu_cdsp_session_config_t scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.pd_mode     = opts->use_user_pd_for_ping ? MuyuCdspPdUser : MuyuCdspPdRoot;
    scfg.unsigned_pd = opts->use_user_pd_for_ping;
    scfg.shell_path  = opts->shell_path;
    scfg.shell_bytes = opts->shell_bytes;
    scfg.shell_len   = opts->shell_len;
    scfg.transport   = opts->transport;
    snprintf(scfg.comm, sizeof(scfg.comm), "muyu-npu-probe");

    muyu_cdsp_session_t *sess = NULL;
    int32_t open_dsp_ret = 0;
    int rc = muyu_cdsp_open_ex(&scfg, &sess, &open_dsp_ret);
    if (rc != 0) {
        fprintf(out, "  result           : open-failed (rc=%d: %s, dsp_ret=%d/0x%x)\n",
                rc, strerror(-rc), open_dsp_ret, (unsigned)open_dsp_ret);
        if (rc == -ENOENT && opts->use_user_pd_for_ping) return MUYU_PROBE_EXIT_SHELL_MISSING;
        if (rc == -ENODEV || rc == -EBUSY) return MUYU_PROBE_EXIT_NOT_READY;
        return MUYU_PROBE_EXIT_ERROR;
    }

    uint32_t rtt_us = 0u;
    muyu_cdsp_dsp_info_t dsp_info;
    muyu_cdsp_invoke_result_t ires;
    memset(&dsp_info, 0, sizeof(dsp_info));
    memset(&ires, 0, sizeof(ires));
    rc = muyu_cdsp_query_dsp_info(sess, &dsp_info, &rtt_us, &ires);
    const bool ok = (rc == 0 && ires.status == 0 && ires.dsp_ret == 0);

    fprintf(out, "  pd_mode          : %s (ctx_id=%u cb_reg=0x%x client_id=%d)\n",
            opts->use_user_pd_for_ping ? "user-unsigned" : "root",
            muyu_cdsp_session_ctx_id(sess),
            muyu_cdsp_session_cb_reg(sess),
            muyu_cdsp_session_client_id(sess));
    if (dsp_info.valid) {
        print_dsp_info_line(out, &dsp_info);
    }
    fprintf(out, "  result           : %s (rc=%d abi_status=%d dsp_ret=%d/0x%x tx_ctx=%llu rtt_us=%u)\n",
            ok ? "ok" : "error",
            rc, ires.status, ires.dsp_ret, (unsigned)ires.dsp_ret,
            (unsigned long long)ires.tx_ctx, rtt_us);

    muyu_cdsp_close(sess);
    return ok ? MUYU_PROBE_EXIT_OK : MUYU_PROBE_EXIT_ERROR;
}

// Both datasets use exact integer references. For split FP16, input scales
// are 1/16 and 1/32. The largest reference fits exactly in binary32.
static uint16_t bench_half(float x)
{
    _Float16 h = (_Float16)x;
    uint16_t bits;
    memcpy(&bits, &h, sizeof(bits));
    return bits;
}

static int run_verified_hmx(FILE *out, const char *module, uint32_t dim, uint32_t iters, bool i8)
{
    size_t count = (size_t)dim * dim;
    int8_t *a = malloc(count), *b = malloc(count);
    uint16_t *ha = malloc(count * sizeof(*ha)), *hb = malloc(count * sizeof(*hb));
    int32_t *ref = malloc(count * sizeof(*ref));
    void *result = malloc(count * sizeof(int32_t));
    int status = MUYU_PROBE_EXIT_ERROR;
    if (!a || !b || !ha || !hb || !ref || !result) goto done;

    uint32_t seed = 8635;
    for (size_t i = 0; i < count; ++i) {
        seed = seed * 1664525u + 1013904223u;
        a[i] = (int)(seed >> 24) - 128;
        seed = seed * 1664525u + 1013904223u;
        b[i] = (int)(seed >> 24) - 128;
        ha[i] = bench_half(a[i] / 16.0f);
        hb[i] = bench_half(b[i] / 32.0f);
    }
    for (unsigned i = 0; i < dim; ++i) {
        for (unsigned j = 0; j < dim; ++j) {
            int32_t sum = 0;
            for (unsigned k = 0; k < dim; ++k)
                sum += a[i * dim + k] * b[k * dim + j];
            ref[i * dim + j] = i8 ? sum : bench_half(sum / 512.0f);
        }
    }

    fprintf(out, "  kernel           : %s %ux%ux%u\n",
            i8 ? "signed INT8 -> INT32 via HMX U8xS8" : "split FP16 via HMX U8xS8", dim, dim, dim);
    uint64_t total_ns = 0, total_calls = 0;
    for (unsigned it = 0; it < iters; ++it) {
        memset(result, 0xa5, count * sizeof(int32_t));
        uint64_t calls = 0, start = mono_ns();
        int rc = i8 ? muyu_hmx_gemm_i8(module, dim, dim, dim, a, count, b, count, result, count, &calls)
                    : muyu_hmx_gemm_f16_split(module, dim, dim, dim, ha, count, hb, count, result, count, &calls);
        total_ns += mono_ns() - start;
        if (rc || !calls) {
            fprintf(out, "  result           : compute failed iteration=%u rc=%d calls=%llu\n",
                    it + 1, rc, (unsigned long long)calls);
            goto done;
        }
        total_calls += calls;
        for (size_t i = 0; i < count; ++i) {
            int32_t got = i8 ? ((int32_t *)result)[i] : ((uint16_t *)result)[i];
            if (got != ref[i]) {
                fprintf(out, "  result           : mismatch iteration=%u element=%zu got=%d expected=%d\n",
                        it + 1, i, got, ref[i]);
                goto done;
            }
        }
    }
    fprintf(out, "  verified         : %zu elements x %u iterations, %llu HMX calls\n",
            count, iters, (unsigned long long)total_calls);
    fprintf(out, "  mean_api_ms      : %.3f (including load, packing and teardown)\n",
            (double)total_ns / 1e6 / iters);
    fprintf(out, "  result           : ok\n");
    status = MUYU_PROBE_EXIT_OK;
done:
    free(a);
    free(b);
    free(ha);
    free(hb);
    free(ref);
    free(result);
    return status;
}

static int run_bench(FILE *out, const muyu_probe_options_t *opts,
                     int caps_rc, const muyu_cdsp_caps_t *caps)
{
    fprintf(out, "[bench]\n");
    int ready_exit = classify_readiness_exit(caps_rc, caps);
    if (ready_exit != MUYU_PROBE_EXIT_OK) {
        const char *st_str = (caps_rc == 0)
                                 ? muyu_cdsp_boot_state_str((MuyuCdspBootState)caps->status.boot_state)
                                 : "unavailable";
        fprintf(out, "  result           : %s (state=%s, muyu-cdsp=0 or firmware not live, exit=%d)\n",
                (ready_exit == MUYU_PROBE_EXIT_FAULTED) ? "faulted" : "not-ready/disabled",
                st_str, ready_exit);
        return ready_exit;
    }

    const uint32_t dim   = (opts->bench_dim >= 16u && opts->bench_dim <= 512u)
                               ? opts->bench_dim
                               : MUYU_PROBE_DEFAULT_DIM;
    const uint32_t iters = (opts->bench_iters > 0u && opts->bench_iters <= 10000u)
                               ? opts->bench_iters
                               : MUYU_PROBE_DEFAULT_ITERS;
    const bool is_int8   = (opts->bench_dtype == MUYU_PROBE_BENCH_INT8);
    const uint32_t elem_bytes = is_int8 ? 1u : 2u;
    const uint32_t out_elem_bytes = is_int8 ? 4u : 2u;
    const uint32_t mat_a_bytes = dim * dim * elem_bytes;
    const uint32_t mat_b_bytes = dim * dim * elem_bytes;
    const uint32_t mat_c_bytes = dim * dim * out_elem_bytes;

    /* Validate graph fail-closed against live runtime capabilities */
    MuyuHexagonCapabilities hex_caps =
        muyu_hexagon_caps_from_status(&caps->status, 0u, 1u, caps->shell_found ? 1u : 0u);

    MuyuNpuGraphHdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic     = MUYU_NPU_GRAPH_MAGIC;
    hdr.version   = MUYU_NPU_GRAPH_VERSION;
    hdr.n_tensors = 3u;
    hdr.n_ops     = 1u;
    hdr.flags     = MUYU_NPU_GRAPH_FLAG_PROFILE;

    MuyuNpuGraphTensor tensors[3];
    memset(tensors, 0, sizeof(tensors));
    tensors[0].loc       = MUYU_NPU_TLOC_EXT_BUF;
    tensors[0].dtype     = is_int8 ? (uint16_t)MUYU_NPU_DTYPE_INT8 : (uint16_t)MUYU_NPU_DTYPE_FP16;
    tensors[0].ext_idx   = 0u;
    tensors[0].byte_size = mat_a_bytes;
    tensors[0].dims[0]   = dim;
    tensors[0].dims[1]   = dim;

    tensors[1].loc       = MUYU_NPU_TLOC_EXT_BUF;
    tensors[1].dtype     = is_int8 ? (uint16_t)MUYU_NPU_DTYPE_INT8 : (uint16_t)MUYU_NPU_DTYPE_FP16;
    tensors[1].ext_idx   = 1u;
    tensors[1].byte_size = mat_b_bytes;
    tensors[1].dims[0]   = dim;
    tensors[1].dims[1]   = dim;

    tensors[2].loc       = MUYU_NPU_TLOC_EXT_BUF;
    tensors[2].dtype     = is_int8 ? (uint16_t)MUYU_NPU_DTYPE_INT32 : (uint16_t)MUYU_NPU_DTYPE_FP16;
    tensors[2].ext_idx   = 2u;
    tensors[2].byte_size = mat_c_bytes;
    tensors[2].dims[0]   = dim;
    tensors[2].dims[1]   = dim;

    MuyuNpuGraphOp op;
    memset(&op, 0, sizeof(op));
    op.opcode    = is_int8 ? (uint16_t)MUYU_NPU_GOP_GEMM_W8A8 : (uint16_t)MUYU_NPU_GOP_GEMM_F16;
    op.flags     = opts->require_hmx ? MUYU_NPU_OP_FLAG_REQUIRE_HMX : MUYU_NPU_OP_FLAG_FORCE_HVX;
    op.act       = (uint16_t)MUYU_NPU_ACT_NONE;
    op.n_inputs  = 2u;
    op.in[0]     = 0u;
    op.in[1]     = 1u;
    op.in[2]     = MUYU_NPU_GRAPH_UNUSED_TID;
    op.in[3]     = MUYU_NPU_GRAPH_UNUSED_TID;
    op.out       = 2u;
    op.params[0] = dim; /* M */
    op.params[1] = dim; /* N */
    op.params[2] = dim; /* K */

    MuyuNpuGraphValidateErr verr;
    MuyuNpuGraphStatus vrc = muyu_npu_graph_validate(&hdr, tensors, &op, &hex_caps, 3u, &verr);
    if (vrc != MUYU_NPU_GRAPH_OK) {
        fprintf(out, "  result           : graph-rejected (code=%d idx=%u hmx_req=%u hmx_avail=%u)\n",
                (int)vrc, verr.failing_index,
                opts->require_hmx ? 1u : 0u,
                hex_caps.hmx_supported ? 1u : 0u);
        return MUYU_PROBE_EXIT_NOT_READY;
    }

    /* Check unsigned PD shell availability unless preloaded bytes were supplied */
    if (!opts->shell_bytes || opts->shell_len == 0u) {
        char resolved[256];
        if (muyu_cdsp_resolve_shell_path(opts->shell_path, true, resolved, sizeof(resolved)) != 0) {
            fprintf(out, "  result           : shell-missing (fastrpc_shell_unsigned_3 not found; "
                         "set %s or place in %s, %s, or %s, exit=%d)\n",
                    MUYU_CDSP_SHELL_PATH_ENV, MUYU_CDSP_SHELL_PATH_SYSTEM,
                    MUYU_CDSP_SHELL_PATH_ESP, MUYU_CDSP_SHELL_PATH_VARDB,
                    MUYU_PROBE_EXIT_SHELL_MISSING);
            return MUYU_PROBE_EXIT_SHELL_MISSING;
        }
    }

    if (opts->compute_module) {
        if (!opts->require_hmx || opts->skel_uri || opts->transport || opts->shell_bytes) {
            fprintf(out, "  result           : incompatible module options\n");
            return MUYU_PROBE_EXIT_ERROR;
        }
        return run_verified_hmx(out, opts->compute_module, dim, iters, is_int8);
    }

    muyu_cdsp_session_config_t scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.pd_mode     = MuyuCdspPdUser;
    scfg.unsigned_pd = true;
    scfg.shell_path  = opts->shell_path;
    scfg.shell_bytes = opts->shell_bytes;
    scfg.shell_len   = opts->shell_len;
    scfg.transport   = opts->transport;
    snprintf(scfg.comm, sizeof(scfg.comm), "muyu-npu-bench");

    muyu_cdsp_session_t *sess = NULL;
    int32_t open_dsp_ret = 0;
    int rc = muyu_cdsp_open_ex(&scfg, &sess, &open_dsp_ret);
    if (rc != 0) {
        fprintf(out, "  result           : userpd-attach-failed (rc=%d: %s, dsp_ret=%d/0x%x)\n",
                rc, strerror(-rc), open_dsp_ret, (unsigned)open_dsp_ret);
        if (rc == -ENOENT) return MUYU_PROBE_EXIT_SHELL_MISSING;
        if (rc == -ENODEV || rc == -EBUSY) return MUYU_PROBE_EXIT_NOT_READY;
        return MUYU_PROBE_EXIT_ERROR;
    }

    fprintf(out, "  user_pd          : ctx_id=%u cb_reg=0x%x client_id=%d\n",
            muyu_cdsp_session_ctx_id(sess),
            muyu_cdsp_session_cb_reg(sess),
            muyu_cdsp_session_client_id(sess));

    /* Verify live UserPD DSP capability query right after attach */
    muyu_cdsp_dsp_info_t dsp_info;
    uint32_t info_rtt_us = 0u;
    muyu_cdsp_invoke_result_t info_res;
    memset(&dsp_info, 0, sizeof(dsp_info));
    memset(&info_res, 0, sizeof(info_res));
    if (muyu_cdsp_query_dsp_info(sess, &dsp_info, &info_rtt_us, &info_res) == 0 && dsp_info.valid) {
        print_dsp_info_line(out, &dsp_info);
    }

    muyu_cdsp_buf_t buf_a, buf_b, buf_c;
    memset(&buf_a, 0, sizeof(buf_a));
    memset(&buf_b, 0, sizeof(buf_b));
    memset(&buf_c, 0, sizeof(buf_c));

    rc = muyu_cdsp_mmap(sess, mat_a_bytes, MUYU_CDSP_MEM_FLAG_CONTIG, 0u, NULL, &buf_a);
    if (rc == 0) rc = muyu_cdsp_mmap(sess, mat_b_bytes, MUYU_CDSP_MEM_FLAG_CONTIG, 0u, NULL, &buf_b);
    if (rc == 0) rc = muyu_cdsp_mmap(sess, mat_c_bytes, MUYU_CDSP_MEM_FLAG_CONTIG, 0u, NULL, &buf_c);
    if (rc != 0) {
        fprintf(out, "  result           : mmap-failed (rc=%d: %s)\n", rc, strerror(-rc));
        muyu_cdsp_close(sess);
        return MUYU_PROBE_EXIT_ERROR;
    }

    if (buf_a.cpu_ptr) memset(buf_a.cpu_ptr, 0x01, mat_a_bytes);
    if (buf_b.cpu_ptr) memset(buf_b.cpu_ptr, 0x01, mat_b_bytes);
    if (buf_c.cpu_ptr) memset(buf_c.cpu_ptr, 0x00, mat_c_bytes);

    /* Pack graph descriptor blob (hdr + 3 tensors + 1 op) */
    uint8_t graph_blob[sizeof(MuyuNpuGraphHdr) + 3u * sizeof(MuyuNpuGraphTensor) + sizeof(MuyuNpuGraphOp)];
    memcpy(graph_blob, &hdr, sizeof(hdr));
    memcpy(graph_blob + sizeof(hdr), tensors, sizeof(tensors));
    memcpy(graph_blob + sizeof(hdr) + sizeof(tensors), &op, sizeof(op));

    muyu_cdsp_arg_t args[4];
    memset(args, 0, sizeof(args));
    args[0].ptr    = graph_blob;
    args[0].len    = sizeof(graph_blob);
    args[1].buf_id = buf_a.buf_id;
    args[1].len    = mat_a_bytes;
    args[2].buf_id = buf_b.buf_id;
    args[2].len    = mat_b_bytes;
    args[3].buf_id = buf_c.buf_id;
    args[3].len    = mat_c_bytes;

    uint32_t dispatch_handle = MUYU_RPC_HANDLE_UTILITIES;
    bool opened_skel = false;
    if (opts->skel_uri && opts->skel_uri[0] != '\0') {
        int32_t dlerr = 0;
        char errstr[64];
        muyu_cdsp_invoke_result_t open_res;
        memset(&open_res, 0, sizeof(open_res));
        rc = muyu_cdsp_remotectl_open(sess, opts->skel_uri, &dispatch_handle,
                                      &dlerr, errstr, sizeof(errstr), &open_res);
        if (rc != 0) {
            fprintf(out, "  result           : skel-open-failed (uri=%s rc=%d dsp_ret=%d/0x%x dlerr=%d err='%s')\n",
                    opts->skel_uri, rc, open_res.dsp_ret, (unsigned)open_res.dsp_ret, dlerr, errstr);
            (void)muyu_cdsp_munmap(sess, &buf_c);
            (void)muyu_cdsp_munmap(sess, &buf_b);
            (void)muyu_cdsp_munmap(sess, &buf_a);
            muyu_cdsp_close(sess);
            return MUYU_PROBE_EXIT_ERROR;
        }
        opened_skel = true;
    }

    (void)muyu_cdsp_perf_vote(sess, true, 0u);

    const uint32_t sc = MUYU_RPC_SCALARS_MAKE(1u, 3u, 1u);
    uint64_t total_ns = 0u;
    uint64_t min_ns   = UINT64_MAX;
    uint64_t max_ns   = 0u;
    int32_t last_dsp_ret = 0;
    bool rpc_smoke_mode = false;

    for (uint32_t i = 0u; i < iters; ++i) {
        muyu_cdsp_invoke_result_t ires;
        memset(&ires, 0, sizeof(ires));
        uint64_t t0 = mono_ns();
        rc = muyu_cdsp_invoke(sess, dispatch_handle, sc, args,
                              MUYU_CDSP_DEFAULT_TIMEOUT_MS, &ires);
        uint64_t dt = mono_ns() - t0;

        /*
         * When no --skel URI was passed and live fastrpc_shell_unsigned_3 rejects
         * HANDLE_UTILITIES method 1 with a non-zero DSP return code (no compute
         * skel loaded yet), switch cleanly to timing real UserPD HANDLE_UTILITIES
         * method 0 round-trips instead of reporting fake GEMM GOPS.
         */
        if (i == 0u && !opened_skel && rc == 0 && ires.status == 0 && ires.dsp_ret != 0 && dsp_info.valid) {
            fprintf(out, "  gemm_skel        : not-loaded (handle=2 method=1 dsp_ret=%d/0x%x; "
                         "pass --skel <uri> for GEMM kernel)\n",
                    ires.dsp_ret, (unsigned)ires.dsp_ret);
            rpc_smoke_mode = true;
            total_ns = 0u;
            min_ns   = UINT64_MAX;
            max_ns   = 0u;
            for (uint32_t k = 0u; k < iters; ++k) {
                uint32_t k_rtt = 0u;
                muyu_cdsp_invoke_result_t kres;
                memset(&kres, 0, sizeof(kres));
                uint64_t kt0 = mono_ns();
                rc = muyu_cdsp_query_dsp_info(sess, NULL, &k_rtt, &kres);
                uint64_t kdt = mono_ns() - kt0;
                if (rc != 0 || kres.status != 0 || kres.dsp_ret != 0) {
                    fprintf(out, "  result           : userpd-rpc-failed iter=%u (rc=%d abi=%d dsp=%d/0x%x)\n",
                            k, rc, kres.status, kres.dsp_ret, (unsigned)kres.dsp_ret);
                    (void)muyu_cdsp_perf_vote(sess, false, 0u);
                    (void)muyu_cdsp_munmap(sess, &buf_c);
                    (void)muyu_cdsp_munmap(sess, &buf_b);
                    (void)muyu_cdsp_munmap(sess, &buf_a);
                    muyu_cdsp_close(sess);
                    return MUYU_PROBE_EXIT_ERROR;
                }
                last_dsp_ret = kres.dsp_ret;
                total_ns += kdt;
                if (kdt < min_ns) min_ns = kdt;
                if (kdt > max_ns) max_ns = kdt;
            }
            break;
        }

        if (rc != 0 || ires.status != 0 || ires.dsp_ret != 0) {
            fprintf(out, "  result           : invoke-failed iter=%u (rc=%d abi=%d dsp=%d/0x%x)\n",
                    i, rc, ires.status, ires.dsp_ret, (unsigned)ires.dsp_ret);
            (void)muyu_cdsp_perf_vote(sess, false, 0u);
            if (opened_skel) (void)muyu_cdsp_remotectl_close(sess, dispatch_handle, NULL, NULL);
            (void)muyu_cdsp_munmap(sess, &buf_c);
            (void)muyu_cdsp_munmap(sess, &buf_b);
            (void)muyu_cdsp_munmap(sess, &buf_a);
            muyu_cdsp_close(sess);
            return MUYU_PROBE_EXIT_ERROR;
        }
        last_dsp_ret = ires.dsp_ret;
        total_ns += dt;
        if (dt < min_ns) min_ns = dt;
        if (dt > max_ns) max_ns = dt;
    }

    (void)muyu_cdsp_perf_vote(sess, false, 0u);
    if (opened_skel) {
        (void)muyu_cdsp_remotectl_close(sess, dispatch_handle, NULL, NULL);
    }
    (void)muyu_cdsp_munmap(sess, &buf_c);
    (void)muyu_cdsp_munmap(sess, &buf_b);
    (void)muyu_cdsp_munmap(sess, &buf_a);
    muyu_cdsp_close(sess);

    const double avg_us = (double)total_ns / ((double)iters * 1000.0);
    const double min_us = (double)min_ns / 1000.0;
    const double max_us = (double)max_ns / 1000.0;
    if (rpc_smoke_mode) {
        fprintf(out, "  mode             : userpd-rpc-smoke (DMA mapped %u+%u+%u B, no GEMM skel loaded)\n",
                mat_a_bytes, mat_b_bytes, mat_c_bytes);
        fprintf(out, "  iters            : %u (last_dsp_ret=%d)\n", iters, last_dsp_ret);
        fprintf(out, "  latency_us       : min=%.2f avg=%.2f max=%.2f\n", min_us, avg_us, max_us);
        fprintf(out, "  result           : ok\n");
    } else {
        const double ops_per_gemm = 2.0 * (double)dim * (double)dim * (double)dim;
        const double gops = (avg_us > 0.0) ? (ops_per_gemm / (avg_us * 1000.0)) : 0.0;

        fprintf(out, "  kernel           : %s GEMM %ux%ux%u (%s)\n",
                is_int8 ? "INT8" : "FP16", dim, dim, dim,
                opts->require_hmx ? "HMX" : "HVX");
        fprintf(out, "  iters            : %u (last_dsp_ret=%d)\n", iters, last_dsp_ret);
        fprintf(out, "  latency_us       : min=%.2f avg=%.2f max=%.2f (est=%.3f GOPS)\n",
                min_us, avg_us, max_us, gops);
        fprintf(out, "  result           : ok\n");
    }
    return MUYU_PROBE_EXIT_OK;
}

int muyu_npu_probe_run(const muyu_probe_options_t *opts, FILE *out_stream)
{
    if (!opts) return MUYU_PROBE_EXIT_ERROR;
    FILE *out = out_stream ? out_stream : stdout;

    muyu_probe_ioreg_info_t ioreg;
    if (opts->ioreg_override) {
        ioreg = *opts->ioreg_override;
    } else {
        (void)muyu_npu_probe_read_ioreg(&ioreg);
    }

    muyu_cdsp_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    int caps_rc = 0;
    bool queried_caps = false;

    if (opts->do_ioreg) {
        print_ioreg_report(out, &ioreg);
    }

    if (opts->do_caps || opts->do_ping || opts->do_bench) {
        caps_rc = muyu_cdsp_get_caps(opts->transport, &caps);
        if (opts->shell_path && opts->shell_path[0] != '\0') {
            caps.shell_found = (muyu_cdsp_resolve_shell_path(
                                    opts->shell_path, true,
                                    caps.shell_path, sizeof(caps.shell_path)) == 0);
        }
        queried_caps = true;
    }

    if (opts->do_caps && queried_caps) {
        print_caps_report(out, caps_rc, &caps, &ioreg);
    }

    if (opts->do_ane) {
        muyu_probe_ane_summary_t ane;
        (void)muyu_npu_probe_read_ane_gate(opts->ane_tsv_path, opts->npud_sock_path, &ane);
        print_ane_report(out, &ane);
    }

    int final_exit = MUYU_PROBE_EXIT_OK;

    if (opts->do_ping) {
        int ping_rc = run_ping(out, opts, caps_rc, &caps);
        if (ping_rc != MUYU_PROBE_EXIT_OK) final_exit = ping_rc;
    }

    if (opts->do_bench) {
        int bench_rc = run_bench(out, opts, caps_rc, &caps);
        if (bench_rc != MUYU_PROBE_EXIT_OK && final_exit == MUYU_PROBE_EXIT_OK) {
            final_exit = bench_rc;
        }
    }

    return final_exit;
}

#ifndef MUYU_NPU_PROBE_NO_MAIN

static void print_usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s [options]\n"
            "Inspect MuyuCdsp IORegistry state, UserClient capabilities, ANE gate, and\n"
            "optionally run FastRPC ping / HVX-HMX GEMM dispatch smoke benchmark.\n\n"
            "Options:\n"
            "  --ioreg               Print MuyuCdsp IORegistry diagnostic properties\n"
            "  --compute-caps <elf>  Test HMX and HVX with a trusted libmuyu_vector.so\n"
            "  --caps                Query MuyuCdspUserClient get_caps / status / stats\n"
            "  --ping                Run FastRPC control ping (RootPD by default)\n"
            "  --user-pd             Use unsigned Compute UserPD for --ping\n"
            "  --bench               Attach unsigned PD and time small GEMM dispatch\n"
            "  --dtype <fp16|int8>   Benchmark tensor dtype (default: fp16)\n"
            "  --dim <N>             Benchmark square matrix dimension 16..512 (default: 64)\n"
            "  --iters <N>           Benchmark iterations (default: 10)\n"
            "  --hmx                 Verify HMX INT8 or split FP16 GEMM with --bench\n"
            "  --module <elf>        Trusted HMX module (default /var/db/muyu-npu/libmuyu_vector.so)\n"
            "  --shell <path>        Override fastrpc_shell_unsigned_3 path\n"
            "  --skel <uri>          Optional FastRPC skel URI to open via remotectl for --bench\n"
            "  --ane                 Print muyu_ane_gate readiness state\n"
            "  --ane-tsv <path>      Override gate_status.tsv path\n"
            "  --verbose             Enable verbose output\n"
            "  --help                Show this help\n\n"
            "Exit codes:\n"
            "  0 = ok, 1 = error, 2 = disabled/not-ready (muyu-cdsp=0), 3 = faulted, 4 = shell missing\n",
            prog);
}

static bool parse_range(const char *arg, uint32_t lo, uint32_t hi, uint32_t *value)
{
    char *end = NULL;
    errno = 0;
    unsigned long n = strtoul(arg, &end, 10);
    if (errno || end == arg || *end || n < lo || n > hi) return false;
    *value = (uint32_t)n;
    return true;
}

int main(int argc, char **argv)
{
    muyu_probe_options_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.bench_dtype = MUYU_PROBE_BENCH_FP16;
    opts.bench_iters = MUYU_PROBE_DEFAULT_ITERS;
    opts.bench_dim   = MUYU_PROBE_DEFAULT_DIM;

    const char *module = NULL;
    bool explicit_section = false;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return MUYU_PROBE_EXIT_OK;
        } else if (strcmp(argv[i], "--ioreg") == 0) {
            opts.do_ioreg = true;
            explicit_section = true;
        } else if (strcmp(argv[i], "--caps") == 0) {
            opts.do_caps = true;
            explicit_section = true;
        } else if (strcmp(argv[i], "--ping") == 0) {
            opts.do_ping = true;
            explicit_section = true;
        } else if (strcmp(argv[i], "--user-pd") == 0) {
            opts.use_user_pd_for_ping = true;
        } else if (strcmp(argv[i], "--bench") == 0) {
            opts.do_bench = true;
            explicit_section = true;
        } else if (strcmp(argv[i], "--ane") == 0) {
            opts.do_ane = true;
            explicit_section = true;
        } else if (strcmp(argv[i], "--hmx") == 0) {
            opts.require_hmx = true;
        } else if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
            opts.verbose = true;
        } else if (strcmp(argv[i], "--dtype") == 0 && i + 1 < argc) {
            const char *dt = argv[++i];
            if (strcmp(dt, "int8") == 0) {
                opts.bench_dtype = MUYU_PROBE_BENCH_INT8;
            } else if (strcmp(dt, "fp16") == 0) {
                opts.bench_dtype = MUYU_PROBE_BENCH_FP16;
            } else {
                fprintf(stderr, "muyu-npu-probe: invalid --dtype '%s' (expected fp16 or int8)\n", dt);
                return MUYU_PROBE_EXIT_ERROR;
            }
        } else if (strcmp(argv[i], "--dim") == 0 && i + 1 < argc) {
            if (!parse_range(argv[++i], 16, 512, &opts.bench_dim)) {
                fprintf(stderr, "--dim must be an integer in 16..512\n");
                return MUYU_PROBE_EXIT_ERROR;
            }
        } else if (strcmp(argv[i], "--iters") == 0 && i + 1 < argc) {
            if (!parse_range(argv[++i], 1, 10000, &opts.bench_iters)) {
                fprintf(stderr, "--iters must be an integer in 1..10000\n");
                return MUYU_PROBE_EXIT_ERROR;
            }
        } else if (strcmp(argv[i], "--module") == 0 && i + 1 < argc) {
            opts.compute_module = argv[++i];
        } else if (strcmp(argv[i], "--compute-caps") == 0 && i + 1 < argc) {
            module = argv[++i];
            explicit_section = true;
        } else if (strcmp(argv[i], "--shell") == 0 && i + 1 < argc) {
            opts.shell_path = argv[++i];
        } else if (strcmp(argv[i], "--skel") == 0 && i + 1 < argc) {
            opts.skel_uri = argv[++i];
        } else if (strcmp(argv[i], "--ane-tsv") == 0 && i + 1 < argc) {
            opts.ane_tsv_path = argv[++i];
        } else {
            fprintf(stderr, "muyu-npu-probe: unknown option '%s'\n", argv[i]);
            print_usage(argv[0]);
            return MUYU_PROBE_EXIT_ERROR;
        }
    }

    if (opts.compute_module && (!opts.do_bench || !opts.require_hmx || opts.skel_uri)) {
        fprintf(stderr, "--module requires --bench --hmx and excludes --skel\n");
        return MUYU_PROBE_EXIT_ERROR;
    }
    if (opts.do_bench && opts.require_hmx && !opts.skel_uri && !opts.compute_module)
        opts.compute_module = "/var/db/muyu-npu/libmuyu_vector.so";
    if ((opts.compute_module || module) && opts.shell_path &&
        setenv(MUYU_CDSP_SHELL_PATH_ENV, opts.shell_path, 1) != 0)
        return MUYU_PROBE_EXIT_ERROR;

    /* Default invocation prints IORegistry + UserClient caps + ANE gate summary */
    if (!explicit_section) {
        opts.do_ioreg = true;
        opts.do_caps  = true;
        opts.do_ane   = true;
    }

    int rc = muyu_npu_probe_run(&opts, stdout);
    if (rc || !module) return rc;
    muyu_compute_caps_t caps;
    if (muyu_compute_probe(module, &caps)) {
        fprintf(stderr, "compute capability query failed for %s\n", module);
        return MUYU_PROBE_EXIT_ERROR;
    }
    const char *native_fp16_state =
        caps.hmx_half_matches == 2048u ? "supported" :
        (caps.hmx_half_zeros == 2048u ? "unsupported-or-disabled" : "failed");
    printf("[compute arithmetic]\n"
           "  hmx_u8_s8        : %u/4096\n"
           "  hvx_fp16_qfloat  : %u/4096\n"
           "  hmx_fp16_native  : %u/2048 (zeros=%u, %s)\n",
           caps.hmx_int_matches, caps.hvx_qf_matches, caps.hmx_half_matches, caps.hmx_half_zeros,
           native_fp16_state);
    return MUYU_PROBE_EXIT_OK;
}

#endif /* MUYU_NPU_PROBE_NO_MAIN */
