/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * libcdsprpc.c: Clean-room C11 FastRPC userland runtime speaking Track 4C
 * drivers/soc/cdsp/MuyuCdspAbi.h with pluggable IOUserClient and in-memory
 * mock transport backends.
 *
 * ZERO HARDWARE GUESSING:
 * SM8635 Hexagon ISA version, VTCM size, HMX support, and
 * fastrpc_shell_unsigned_3 availability are never hardcoded:
 *   待对照 muyu 实时 FDT/厂商模块核实
 */
#include "muyu_cdsprpc.h"
#include "MuyuCdspCore.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <stdatomic.h>

#if defined(__APPLE__) && !defined(MUYU_CDSP_NO_IOKIT) && !defined(MUYU_CDSP_HOST_MOCK)
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOReturn.h>
#include <mach/mach.h>
#endif

#define MUYU_RPC_PAGE_SIZE       4096ULL
#define MUYU_CDSP_MAX_SHELL_SIZE (8ULL * 1024ULL * 1024ULL)
#define MUYU_CDSP_MIN_ELF_SIZE   16u
#define MUYU_CDSP_MOCK_MAX_CTXS  32u
#define MUYU_CDSP_MOCK_MAX_BUFS  512u
#define MUYU_CDSP_MAX_REMOTE_H64 64u

typedef struct {
    bool            used;
    muyu_cdsp_buf_t buf;
} session_buf_slot_t;

struct muyu_cdsp_session {
    const muyu_cdsp_transport_ops_t *ops;
    void                            *conn;
    pthread_mutex_t                  lock;
    uint32_t                         ctx_id;
    uint32_t                         cb_reg;
    int32_t                          client_id;
    MuyuCdspPdMode                   pd_mode;
    bool                             unsigned_pd;
    bool                             faulted;
    session_buf_slot_t               bufs[MUYU_CDSP_CLIENT_MAX_BUFS];
};

static uint64_t align_up_u64(uint64_t val, uint64_t align)
{
    if (align == 0u) return val;
    uint64_t rem = val % align;
    if (rem == 0u) return val;
    if (val > UINT64_MAX - (align - rem)) return 0u;
    return val + (align - rem);
}

static bool shell_elf_valid(const uint8_t *buf, size_t len)
{
    return (buf != NULL) && (len >= MUYU_CDSP_MIN_ELF_SIZE) &&
           (buf[0] == 0x7Fu) && (buf[1] == 'E') && (buf[2] == 'L') && (buf[3] == 'F');
}

static bool shell_file_readable(const char *path)
{
    if (!path || !*path) return false;
    struct stat st;
    if (stat(path, &st) != 0) return false;
    if (!S_ISREG(st.st_mode)) return false;
    if (st.st_size <= 0 || (uint64_t)st.st_size > MUYU_CDSP_MAX_SHELL_SIZE) return false;
    return true;
}

int muyu_cdsp_resolve_shell_path(const char *explicit_path, bool unsigned_pd,
                                 char *out_path, size_t out_path_sz)
{
    if (!out_path || out_path_sz == 0u) return -EINVAL;
    out_path[0] = '\0';

    /* 1. Explicit caller path or environment override (fail closed if missing) */
    const char *override = (explicit_path && *explicit_path) ? explicit_path : NULL;
    if (!override) {
        const char *env_path = getenv(MUYU_CDSP_SHELL_PATH_ENV);
        if (env_path && *env_path) {
            override = env_path;
        } else {
            const char *legacy_env = getenv("MUYU_CDSP_SHELL");
            if (legacy_env && *legacy_env) override = legacy_env;
        }
    }
    if (override) {
        if (!shell_file_readable(override)) return -ENOENT;
        int n = snprintf(out_path, out_path_sz, "%s", override);
        if (n < 0 || (size_t)n >= out_path_sz) return -ENAMETOOLONG;
        return 0;
    }

    /* 2. Standard Muyu unsigned Compute PD firmware search paths */
    if (unsigned_pd) {
        static const char *const kDefaultShellPaths[] = {
            MUYU_CDSP_SHELL_PATH_SYSTEM,
            MUYU_CDSP_SHELL_PATH_ESP,
            MUYU_CDSP_SHELL_PATH_VARDB,
        };
        for (size_t i = 0u; i < sizeof(kDefaultShellPaths) / sizeof(kDefaultShellPaths[0]); ++i) {
            if (shell_file_readable(kDefaultShellPaths[i])) {
                int n = snprintf(out_path, out_path_sz, "%s", kDefaultShellPaths[i]);
                if (n < 0 || (size_t)n >= out_path_sz) return -ENAMETOOLONG;
                return 0;
            }
        }
    }

    return -ENOENT;
}

static uint8_t *load_shell_file(const char *path, size_t *out_len)
{
    if (!path || !*path || !out_len) return NULL;
    struct stat st;
    if (stat(path, &st) != 0) return NULL;
    if (!S_ISREG(st.st_mode)) return NULL;
    if (st.st_size <= 0 || (uint64_t)st.st_size > MUYU_CDSP_MAX_SHELL_SIZE) return NULL;

    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;

    size_t sz = (size_t)st.st_size;
    size_t alloc_sz = (size_t)align_up_u64((uint64_t)sz, MUYU_RPC_PAGE_SIZE);
    if (alloc_sz == 0u) {
        fclose(fp);
        return NULL;
    }

    void *raw = NULL;
    if (posix_memalign(&raw, (size_t)MUYU_RPC_PAGE_SIZE, alloc_sz) != 0 || !raw) {
        fclose(fp);
        return NULL;
    }
    memset(raw, 0, alloc_sz);
    size_t got = fread(raw, 1u, sz, fp);
    fclose(fp);
    if (got != sz) {
        free(raw);
        return NULL;
    }
    *out_len = sz;
    return (uint8_t *)raw;
}

static bool validate_abi_method_sizes(uint32_t selector,
                                      size_t in_size,
                                      const size_t *out_size)
{
    const size_t osz = out_size ? *out_size : 0u;
    switch (selector) {
    case MuyuCdspMethodStatus:
        return (in_size == 0u) && (out_size != NULL) && (osz == sizeof(MuyuCdspStatus));
    case MuyuCdspMethodStats:
        return (in_size == 0u) && (out_size != NULL) && (osz == sizeof(MuyuCdspStats));
    case MuyuCdspMethodInitAttach:
        return (in_size == sizeof(MuyuCdspInitAttachIn)) &&
               (out_size != NULL) && (osz == sizeof(MuyuCdspInitAttachOut));
    case MuyuCdspMethodInitCreate:
        return (in_size == sizeof(MuyuCdspInitCreateIn)) &&
               (out_size != NULL) && (osz == sizeof(MuyuCdspInitCreateOut));
    case MuyuCdspMethodMmap:
        return (in_size == sizeof(MuyuCdspMmapIn)) &&
               (out_size != NULL) && (osz == sizeof(MuyuCdspMmapOut));
    case MuyuCdspMethodMunmap:
        return (in_size == sizeof(MuyuCdspMunmapIn)) &&
               (out_size != NULL) && (osz == sizeof(MuyuCdspMunmapOut));
    case MuyuCdspMethodInvoke:
        return (in_size == sizeof(MuyuCdspInvokeIn)) &&
               (out_size != NULL) && (osz == sizeof(MuyuCdspInvokeOut));
    case MuyuCdspMethodPerfVote:
        return (in_size == sizeof(MuyuCdspPerfVoteIn)) && (osz == 0u);
    case MuyuCdspMethodClose:
        return (in_size == sizeof(MuyuCdspCloseIn)) &&
               (out_size != NULL) && (osz == sizeof(MuyuCdspCloseOut));
    default:
        return false;
    }
}

/* =========================================================================
 * Default macOS IOUserClient transport ("MuyuCdsp" / "MuyuCdspCore")
 * ========================================================================= */

#if defined(__APPLE__) && !defined(MUYU_CDSP_NO_IOKIT) && !defined(MUYU_CDSP_HOST_MOCK)

typedef struct {
    io_connect_t conn;
} iokit_conn_t;

static int iokit_kr_to_errno(kern_return_t kr)
{
    switch (kr) {
    case KERN_SUCCESS:
        return 0;
    case kIOReturnNoDevice:
    case kIOReturnOffline:
    case kIOReturnNotOpen:
    case kIOReturnNotAttached:
        return -ENODEV;
    case kIOReturnBusy:
    case kIOReturnNotReady:
    case kIOReturnExclusiveAccess:
        return -EBUSY;
    case kIOReturnBadArgument:
    case kIOReturnInvalid:
        return -EINVAL;
    case kIOReturnNoMemory:
    case kIOReturnNoResources:
        return -ENOMEM;
    case kIOReturnNotPrivileged:
    case kIOReturnNotPermitted:
        return -EPERM;
    case kIOReturnTimeout:
        return -ETIMEDOUT;
    case kIOReturnUnsupported:
    case kIOReturnUnsupportedMode:
        return -ENOSYS;
    default:
        return -EIO;
    }
}

static io_service_t iokit_find_cdsp_service(const char *service_name)
{
    if (!service_name || !*service_name) return IO_OBJECT_NULL;
    CFMutableDictionaryRef matching = IOServiceMatching(service_name);
    if (!matching) return IO_OBJECT_NULL;
    return IOServiceGetMatchingService(kIOMainPortDefault, matching);
}

static int iokit_open(void *user_ctx, void **out_conn)
{
    (void)user_ctx;
    if (!out_conn) return -EINVAL;

    io_service_t svc = IO_OBJECT_NULL;
    const char *env_svc = getenv("MUYU_CDSP_SERVICE");
    if (env_svc && *env_svc) {
        svc = iokit_find_cdsp_service(env_svc);
    } else {
        svc = iokit_find_cdsp_service(MUYU_CDSP_IOKIT_SERVICE_NAME);
        if (svc == IO_OBJECT_NULL) {
            svc = iokit_find_cdsp_service(MUYU_CDSP_SERVICE_NAME);
        }
    }
    if (svc == IO_OBJECT_NULL) {
        return -ENOENT;
    }

    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0u, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) {
        return (kr != KERN_SUCCESS) ? iokit_kr_to_errno(kr) : -EIO;
    }

    iokit_conn_t *wrap = (iokit_conn_t *)calloc(1u, sizeof(*wrap));
    if (!wrap) {
        IOServiceClose(conn);
        return -ENOMEM;
    }
    wrap->conn = conn;
    *out_conn = wrap;
    return 0;
}

static void iokit_close(void *user_ctx, void *conn)
{
    (void)user_ctx;
    if (!conn) return;
    iokit_conn_t *wrap = (iokit_conn_t *)conn;
    if (wrap->conn != IO_OBJECT_NULL) {
        IOServiceClose(wrap->conn);
    }
    free(wrap);
}

static int iokit_call(void *user_ctx, void *conn, uint32_t selector,
                      const void *in_buf, size_t in_size,
                      void *out_buf, size_t *out_size)
{
    (void)user_ctx;
    if (!conn) return -EINVAL;
    if (!validate_abi_method_sizes(selector, in_size, out_size)) return -EINVAL;

    iokit_conn_t *wrap = (iokit_conn_t *)conn;
    size_t sz = out_size ? *out_size : 0u;
    kern_return_t kr = IOConnectCallStructMethod(
        wrap->conn, selector,
        in_buf, in_size,
        out_buf, out_size ? &sz : NULL);
    if (out_size) *out_size = sz;
    return iokit_kr_to_errno(kr);
}

static int iokit_map_cpu_buf(void *user_ctx, void *conn,
                             uint32_t cpu_token, uint64_t size, void **out_ptr)
{
    (void)user_ctx;
    if (!conn || !out_ptr || size == 0u) return -EINVAL;
    iokit_conn_t *wrap = (iokit_conn_t *)conn;
    mach_vm_address_t addr = 0;
    mach_vm_size_t len = (mach_vm_size_t)size;
    kern_return_t kr = IOConnectMapMemory64(
        wrap->conn, cpu_token, mach_task_self(), &addr, &len, kIOMapAnywhere);
    if (kr != KERN_SUCCESS) return iokit_kr_to_errno(kr);
    if (len < (mach_vm_size_t)size) {
        (void)IOConnectUnmapMemory64(wrap->conn, cpu_token, mach_task_self(), addr);
        return -EPROTO;
    }
    *out_ptr = (void *)(uintptr_t)addr;
    return 0;
}

static void iokit_unmap_cpu_buf(void *user_ctx, void *conn,
                                uint32_t cpu_token, void *ptr, uint64_t size)
{
    (void)user_ctx;
    (void)size;
    if (!conn || !ptr) return;
    iokit_conn_t *wrap = (iokit_conn_t *)conn;
    (void)IOConnectUnmapMemory64(
        wrap->conn, cpu_token, mach_task_self(), (mach_vm_address_t)(uintptr_t)ptr);
}

#else

static int iokit_open(void *user_ctx, void **out_conn)
{
    (void)user_ctx;
    (void)out_conn;
    return -ENOSYS;
}

static void iokit_close(void *user_ctx, void *conn)
{
    (void)user_ctx;
    (void)conn;
}

static int iokit_call(void *user_ctx, void *conn, uint32_t selector,
                      const void *in_buf, size_t in_size,
                      void *out_buf, size_t *out_size)
{
    (void)user_ctx;
    (void)conn;
    (void)selector;
    (void)in_buf;
    (void)in_size;
    (void)out_buf;
    (void)out_size;
    return -ENOSYS;
}

static int iokit_map_cpu_buf(void *user_ctx, void *conn,
                             uint32_t cpu_token, uint64_t size, void **out_ptr)
{
    (void)user_ctx;
    (void)conn;
    (void)cpu_token;
    (void)size;
    (void)out_ptr;
    return -ENOSYS;
}

static void iokit_unmap_cpu_buf(void *user_ctx, void *conn,
                                uint32_t cpu_token, void *ptr, uint64_t size)
{
    (void)user_ctx;
    (void)conn;
    (void)cpu_token;
    (void)ptr;
    (void)size;
}

#endif

static const muyu_cdsp_transport_ops_t g_iokit_transport = {
    .open          = iokit_open,
    .close         = iokit_close,
    .call          = iokit_call,
    .map_cpu_buf   = iokit_map_cpu_buf,
    .unmap_cpu_buf = iokit_unmap_cpu_buf,
    .user_ctx      = NULL,
};

static pthread_mutex_t g_default_transport_lock = PTHREAD_MUTEX_INITIALIZER;
static const muyu_cdsp_transport_ops_t *g_default_transport = NULL;

const muyu_cdsp_transport_ops_t *muyu_cdsp_transport_iokit(void)
{
    return &g_iokit_transport;
}

void muyu_cdsp_set_default_transport(const muyu_cdsp_transport_ops_t *ops)
{
    pthread_mutex_lock(&g_default_transport_lock);
    g_default_transport = ops;
    pthread_mutex_unlock(&g_default_transport_lock);
}

const muyu_cdsp_transport_ops_t *muyu_cdsp_get_default_transport(void)
{
    pthread_mutex_lock(&g_default_transport_lock);
    const muyu_cdsp_transport_ops_t *ops = g_default_transport ? g_default_transport : &g_iokit_transport;
    pthread_mutex_unlock(&g_default_transport_lock);
    return ops;
}

const char *muyu_cdsp_boot_state_str(MuyuCdspBootState state)
{
    switch (state) {
    case MuyuCdspBootOff:        return "off";
    case MuyuCdspBootWaitingVpu: return "waiting-vpu";
    case MuyuCdspBootPasAuth:    return "pas-auth";
    case MuyuCdspBootGlinkUp:    return "glink-up";
    case MuyuCdspBootReady:      return "ready";
    case MuyuCdspBootFaulted:    return "faulted";
    default:                     return "unknown";
    }
}

int muyu_cdsp_query_status(const muyu_cdsp_transport_ops_t *transport,
                           MuyuCdspStatus *out_status,
                           MuyuCdspStats *out_stats)
{
    if (!out_status && !out_stats) return -EINVAL;

    const muyu_cdsp_transport_ops_t *ops = transport ? transport : muyu_cdsp_get_default_transport();
    if (!ops || !ops->open || !ops->close || !ops->call) return -EINVAL;

    void *conn = NULL;
    int rc = ops->open(ops->user_ctx, &conn);
    if (rc != 0) return rc;

    if (out_status) {
        memset(out_status, 0, sizeof(*out_status));
        size_t sz = sizeof(*out_status);
        rc = ops->call(ops->user_ctx, conn, MuyuCdspMethodStatus, NULL, 0u, out_status, &sz);
        if (rc == 0 && (sz != sizeof(*out_status) || out_status->abi_version != MUYU_CDSP_ABI_VERSION)) {
            rc = -EPROTO;
        }
    }

    if (rc == 0 && out_stats) {
        memset(out_stats, 0, sizeof(*out_stats));
        size_t sz = sizeof(*out_stats);
        int src = ops->call(ops->user_ctx, conn, MuyuCdspMethodStats, NULL, 0u, out_stats, &sz);
        if (src != 0) {
            rc = src;
        } else if (sz != sizeof(*out_stats) || out_stats->abi_version != MUYU_CDSP_ABI_VERSION) {
            rc = -EPROTO;
        }
    }

    ops->close(ops->user_ctx, conn);
    return rc;
}

int muyu_cdsp_get_caps(const muyu_cdsp_transport_ops_t *transport,
                       muyu_cdsp_caps_t *out_caps)
{
    if (!out_caps) return -EINVAL;
    memset(out_caps, 0, sizeof(*out_caps));

    if (muyu_cdsp_resolve_shell_path(NULL, true, out_caps->shell_path, sizeof(out_caps->shell_path)) == 0) {
        out_caps->shell_found = true;
    }

    MuyuCdspStatus st;
    MuyuCdspStats stats;
    memset(&st, 0, sizeof(st));
    memset(&stats, 0, sizeof(stats));

    int rc = muyu_cdsp_query_status(transport, &st, NULL);
    if (rc != 0) return rc;

    out_caps->status           = st;
    out_caps->board_configured = (st.flags & MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED) != 0u;
    out_caps->vpu_gate_passed  = (st.flags & MUYU_CDSP_STATUS_FLAG_VPU_GATE_PASSED) != 0u;
    out_caps->glink_up         = (st.flags & MUYU_CDSP_STATUS_FLAG_GLINK_UP) != 0u;
    out_caps->dma_coherent     = (st.flags & MUYU_CDSP_STATUS_FLAG_DMA_COHERENT) != 0u;
    out_caps->mxc_preserved         = (st.flags & MUYU_CDSP_STATUS_FLAG_MXC_PRESERVED) != 0u;
    out_caps->hmx_present           = (st.flags & MUYU_CDSP_STATUS_FLAG_HMX_PRESENT) != 0u;
    out_caps->unsigned_pd_supported = (st.flags & MUYU_CDSP_STATUS_FLAG_UNSIGNED_PD) != 0u;

    if (muyu_cdsp_query_status(transport, NULL, &stats) == 0) {
        out_caps->stats       = stats;
        out_caps->stats_valid = true;
    }
    return 0;
}

/* =========================================================================
 * Client session implementation
 * ========================================================================= */

static int call_abi_unlocked(muyu_cdsp_session_t *sess, uint32_t selector,
                             const void *in_buf, size_t in_size,
                             void *out_buf, size_t expected_out_size)
{
    size_t out_sz = expected_out_size;
    if (!validate_abi_method_sizes(selector, in_size, out_buf ? &out_sz : NULL)) {
        return -EINVAL;
    }
    int rc = sess->ops->call(sess->ops->user_ctx, sess->conn, selector,
                             in_buf, in_size, out_buf,
                             out_buf ? &out_sz : NULL);
    if (rc != 0) return rc;
    if (out_buf && out_sz != expected_out_size) return -EPROTO;
    return 0;
}

static session_buf_slot_t *find_buf_unlocked(muyu_cdsp_session_t *sess, uint32_t buf_id)
{
    if (buf_id == 0u) return NULL;
    for (size_t i = 0u; i < MUYU_CDSP_CLIENT_MAX_BUFS; ++i) {
        if (sess->bufs[i].used && sess->bufs[i].buf.buf_id == buf_id) {
            return &sess->bufs[i];
        }
    }
    return NULL;
}

static session_buf_slot_t *alloc_buf_slot_unlocked(muyu_cdsp_session_t *sess)
{
    for (size_t i = 0u; i < MUYU_CDSP_CLIENT_MAX_BUFS; ++i) {
        if (!sess->bufs[i].used) return &sess->bufs[i];
    }
    return NULL;
}

int muyu_cdsp_open_ex(const muyu_cdsp_session_config_t *cfg,
                      muyu_cdsp_session_t **out_sess,
                      int32_t *out_dsp_ret)
{
    if (out_dsp_ret) *out_dsp_ret = 0;
    if (!cfg || !out_sess) return -EINVAL;
    *out_sess = NULL;

    const muyu_cdsp_transport_ops_t *ops = cfg->transport ? cfg->transport : muyu_cdsp_get_default_transport();
    if (!ops || !ops->open || !ops->close || !ops->call) return -EINVAL;

    muyu_cdsp_session_t *sess = (muyu_cdsp_session_t *)calloc(1u, sizeof(*sess));
    if (!sess) return -ENOMEM;

    sess->ops         = ops;
    sess->pd_mode     = cfg->pd_mode;
    sess->unsigned_pd = cfg->unsigned_pd;

    if (pthread_mutex_init(&sess->lock, NULL) != 0) {
        free(sess);
        return -ENOMEM;
    }

    int rc = ops->open(ops->user_ctx, &sess->conn);
    if (rc != 0) {
        pthread_mutex_destroy(&sess->lock);
        free(sess);
        return rc;
    }

    /* Fail-closed readiness check against MuyuCdspMethodStatus */
    MuyuCdspStatus st;
    memset(&st, 0, sizeof(st));
    rc = call_abi_unlocked(sess, MuyuCdspMethodStatus, NULL, 0u, &st, sizeof(st));
    if (rc != 0) goto fail;

    if (st.abi_version != MUYU_CDSP_ABI_VERSION) {
        rc = -EPROTO;
        goto fail;
    }
    if ((st.flags & MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED) == 0u) {
        rc = -ENODEV;
        goto fail;
    }
    if (st.boot_state == MuyuCdspBootFaulted) {
        sess->faulted = true;
        rc = -EIO;
        goto fail;
    }
    if (st.boot_state != MuyuCdspBootReady ||
        (st.flags & MUYU_CDSP_STATUS_FLAG_GLINK_UP) == 0u) {
        rc = -EBUSY;
        goto fail;
    }

    if (cfg->pd_mode == MuyuCdspPdUser) {
        uint8_t *owned_shell = NULL;
        const uint8_t *shell_ptr = cfg->shell_bytes;
        size_t shell_len = cfg->shell_len;

        if (!shell_ptr || shell_len == 0u) {
            char resolved_path[512];
            int rrc = muyu_cdsp_resolve_shell_path(cfg->shell_path, cfg->unsigned_pd,
                                                   resolved_path, sizeof(resolved_path));
            if (rrc == 0) {
                owned_shell = load_shell_file(resolved_path, &shell_len);
                shell_ptr = owned_shell;
            }
        }

        if (!shell_ptr || shell_len == 0u || shell_len > UINT32_MAX) {
            free(owned_shell);
            rc = -ENOENT;
            goto fail;
        }
        if (!shell_elf_valid(shell_ptr, shell_len)) {
            free(owned_shell);
            rc = -ENOEXEC;
            goto fail;
        }

        MuyuCdspInitCreateIn in;
        MuyuCdspInitCreateOut out;
        memset(&in, 0, sizeof(in));
        memset(&out, 0, sizeof(out));

        in.abi_version    = MUYU_CDSP_ABI_VERSION;
        in.shell_len      = (uint32_t)shell_len;
        in.shell_user_va  = (uint64_t)(uintptr_t)shell_ptr;
        in.attrs          = cfg->unsigned_pd ? MUYU_CDSP_ATTR_UNSIGNED_MODULE : 0u;
        in.init_mem_bytes = cfg->init_mem_bytes;
        if (cfg->comm[0] != '\0') {
            snprintf(in.comm, sizeof(in.comm), "%.*s",
                     (int)(sizeof(in.comm) - 1u), cfg->comm);
        } else {
            snprintf(in.comm, sizeof(in.comm), "muyu-cdsp-client");
        }

        rc = call_abi_unlocked(sess, MuyuCdspMethodInitCreate,
                               &in, sizeof(in), &out, sizeof(out));
        free(owned_shell);
        if (rc != 0) goto fail;
        if (out_dsp_ret) *out_dsp_ret = out.dsp_ret;
        if (out.status != 0) {
            rc = (out.status < 0 && out.status > -4096) ? out.status : -EIO;
            goto fail;
        }
        if (out.dsp_ret != 0) {
            rc = -EIO;
            goto fail;
        }
        sess->ctx_id    = out.ctx_id;
        sess->cb_reg    = out.cb_reg;
        sess->client_id = out.client_id;
    } else if (cfg->pd_mode == MuyuCdspPdRoot || cfg->pd_mode == MuyuCdspPdSensors) {
        MuyuCdspInitAttachIn in;
        MuyuCdspInitAttachOut out;
        memset(&in, 0, sizeof(in));
        memset(&out, 0, sizeof(out));

        in.abi_version = MUYU_CDSP_ABI_VERSION;
        in.pd_mode     = (uint32_t)cfg->pd_mode;
        in.flags       = 0u;

        rc = call_abi_unlocked(sess, MuyuCdspMethodInitAttach,
                               &in, sizeof(in), &out, sizeof(out));
        if (rc != 0) goto fail;
        if (out_dsp_ret) *out_dsp_ret = out.dsp_ret;
        if (out.status != 0) {
            rc = (out.status < 0 && out.status > -4096) ? out.status : -EIO;
            goto fail;
        }
        if (out.dsp_ret != 0) {
            rc = -EIO;
            goto fail;
        }
        sess->ctx_id    = out.ctx_id;
        sess->cb_reg    = out.cb_reg;
        sess->client_id = out.client_id;
    } else {
        rc = -EINVAL;
        goto fail;
    }

    *out_sess = sess;
    return 0;

fail:
    ops->close(ops->user_ctx, sess->conn);
    pthread_mutex_destroy(&sess->lock);
    free(sess);
    return rc;
}

int muyu_cdsp_open(const muyu_cdsp_session_config_t *cfg, muyu_cdsp_session_t **out_sess)
{
    return muyu_cdsp_open_ex(cfg, out_sess, NULL);
}

void muyu_cdsp_close(muyu_cdsp_session_t *sess)
{
    if (!sess) return;

    pthread_mutex_lock(&sess->lock);
    for (size_t i = 0u; i < MUYU_CDSP_CLIENT_MAX_BUFS; ++i) {
        if (!sess->bufs[i].used) continue;
        muyu_cdsp_buf_t *b = &sess->bufs[i].buf;
        if (b->cpu_mapped && b->cpu_ptr && sess->ops->unmap_cpu_buf) {
            sess->ops->unmap_cpu_buf(sess->ops->user_ctx, sess->conn,
                                     b->cpu_token, b->cpu_ptr, b->aligned_size);
        }
        MuyuCdspMunmapIn in;
        MuyuCdspMunmapOut out;
        in.ctx_id = sess->ctx_id;
        in.buf_id = b->buf_id;
        memset(&out, 0, sizeof(out));
        (void)call_abi_unlocked(sess, MuyuCdspMethodMunmap,
                                &in, sizeof(in), &out, sizeof(out));
        sess->bufs[i].used = false;
    }
    if (sess->ctx_id != 0u) {
        MuyuCdspCloseIn cin;
        MuyuCdspCloseOut cout;
        memset(&cin, 0, sizeof(cin));
        memset(&cout, 0, sizeof(cout));
        cin.ctx_id = sess->ctx_id;
        (void)call_abi_unlocked(sess, MuyuCdspMethodClose,
                                &cin, sizeof(cin), &cout, sizeof(cout));
        sess->ctx_id = 0u;
    }
    sess->ops->close(sess->ops->user_ctx, sess->conn);
    sess->conn = NULL;
    pthread_mutex_unlock(&sess->lock);

    pthread_mutex_destroy(&sess->lock);
    free(sess);
}

uint32_t muyu_cdsp_session_ctx_id(const muyu_cdsp_session_t *sess)
{
    return sess ? sess->ctx_id : 0u;
}

uint32_t muyu_cdsp_session_cb_reg(const muyu_cdsp_session_t *sess)
{
    return sess ? sess->cb_reg : 0u;
}

int32_t muyu_cdsp_session_client_id(const muyu_cdsp_session_t *sess)
{
    return sess ? sess->client_id : -1;
}

bool muyu_cdsp_session_is_faulted(const muyu_cdsp_session_t *sess)
{
    return sess ? sess->faulted : true;
}

int muyu_cdsp_get_status(muyu_cdsp_session_t *sess, MuyuCdspStatus *out_status)
{
    if (!sess || !out_status) return -EINVAL;
    pthread_mutex_lock(&sess->lock);
    memset(out_status, 0, sizeof(*out_status));
    int rc = call_abi_unlocked(sess, MuyuCdspMethodStatus, NULL, 0u,
                               out_status, sizeof(*out_status));
    if (rc == 0 && out_status->boot_state == MuyuCdspBootFaulted) {
        sess->faulted = true;
    }
    pthread_mutex_unlock(&sess->lock);
    return rc;
}

int muyu_cdsp_get_stats(muyu_cdsp_session_t *sess, MuyuCdspStats *out_stats)
{
    if (!sess || !out_stats) return -EINVAL;
    pthread_mutex_lock(&sess->lock);
    memset(out_stats, 0, sizeof(*out_stats));
    int rc = call_abi_unlocked(sess, MuyuCdspMethodStats, NULL, 0u,
                               out_stats, sizeof(*out_stats));
    pthread_mutex_unlock(&sess->lock);
    return rc;
}

int muyu_cdsp_mmap(muyu_cdsp_session_t *sess, uint64_t size, uint32_t flags,
                   uint32_t align, void *user_ptr, muyu_cdsp_buf_t *out_buf)
{
    if (!sess || !out_buf || size == 0u) return -EINVAL;
    if ((flags & MUYU_CDSP_MEM_FLAG_IMPORT_USER) != 0u && !user_ptr) return -EINVAL;
    if (align != 0u && (align & (align - 1u)) != 0u) return -EINVAL;

    memset(out_buf, 0, sizeof(*out_buf));

    pthread_mutex_lock(&sess->lock);
    if (sess->faulted) {
        pthread_mutex_unlock(&sess->lock);
        return -EIO;
    }

    session_buf_slot_t *slot = alloc_buf_slot_unlocked(sess);
    if (!slot) {
        pthread_mutex_unlock(&sess->lock);
        return -ENOMEM;
    }

    MuyuCdspMmapIn in;
    MuyuCdspMmapOut out;
    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));

    in.ctx_id  = sess->ctx_id;
    in.flags   = flags;
    in.size    = size;
    in.user_va = (uint64_t)(uintptr_t)user_ptr;
    in.align   = align;

    int rc = call_abi_unlocked(sess, MuyuCdspMethodMmap,
                               &in, sizeof(in), &out, sizeof(out));
    if (rc != 0) {
        pthread_mutex_unlock(&sess->lock);
        return rc;
    }
    if (out.status != 0) {
        if (out.status == -16 /* BAD_STATE */) {
            MuyuCdspStatus st;
            if (call_abi_unlocked(sess, MuyuCdspMethodStatus, NULL, 0u, &st, sizeof(st)) == 0 &&
                st.boot_state == MuyuCdspBootFaulted) {
                sess->faulted = true;
            }
        }
        pthread_mutex_unlock(&sess->lock);
        return (out.status < 0) ? out.status : -EIO;
    }
    if (out.buf_id == 0u || out.aligned_size < size) {
        pthread_mutex_unlock(&sess->lock);
        return -EPROTO;
    }

    muyu_cdsp_buf_t b;
    memset(&b, 0, sizeof(b));
    b.buf_id       = out.buf_id;
    b.cpu_token    = out.cpu_token;
    b.flags        = flags;
    b.size         = size;
    b.aligned_size = out.aligned_size;
    b.dsp_iova     = out.dsp_iova;

    if ((flags & MUYU_CDSP_MEM_FLAG_IMPORT_USER) != 0u) {
        b.cpu_ptr    = user_ptr;
        b.cpu_mapped = false;
    } else if ((flags & MUYU_CDSP_MEM_FLAG_DSP_ONLY) == 0u &&
               out.cpu_token != 0u && sess->ops->map_cpu_buf != NULL) {
        void *mapped = NULL;
        int mrc = sess->ops->map_cpu_buf(sess->ops->user_ctx, sess->conn,
                                         out.cpu_token, out.aligned_size, &mapped);
        if (mrc != 0) {
            MuyuCdspMunmapIn uin = { sess->ctx_id, out.buf_id };
            MuyuCdspMunmapOut uout;
            memset(&uout, 0, sizeof(uout));
            (void)call_abi_unlocked(sess, MuyuCdspMethodMunmap,
                                    &uin, sizeof(uin), &uout, sizeof(uout));
            pthread_mutex_unlock(&sess->lock);
            return mrc;
        }
        b.cpu_ptr    = mapped;
        b.cpu_mapped = true;
    }

    slot->used = true;
    slot->buf  = b;
    *out_buf   = b;
    pthread_mutex_unlock(&sess->lock);
    return 0;
}

int muyu_cdsp_munmap(muyu_cdsp_session_t *sess, muyu_cdsp_buf_t *buf)
{
    if (!sess || !buf) return -EINVAL;
    if (buf->buf_id == 0u) return 0;

    pthread_mutex_lock(&sess->lock);
    session_buf_slot_t *slot = find_buf_unlocked(sess, buf->buf_id);
    if (!slot) {
        pthread_mutex_unlock(&sess->lock);
        return -ENOENT;
    }

    if (slot->buf.cpu_mapped && slot->buf.cpu_ptr && sess->ops->unmap_cpu_buf) {
        sess->ops->unmap_cpu_buf(sess->ops->user_ctx, sess->conn,
                                 slot->buf.cpu_token, slot->buf.cpu_ptr, slot->buf.aligned_size);
    }

    MuyuCdspMunmapIn in;
    MuyuCdspMunmapOut out;
    in.ctx_id = sess->ctx_id;
    in.buf_id = slot->buf.buf_id;
    memset(&out, 0, sizeof(out));

    int rc = call_abi_unlocked(sess, MuyuCdspMethodMunmap,
                               &in, sizeof(in), &out, sizeof(out));
    slot->used = false;
    memset(&slot->buf, 0, sizeof(slot->buf));
    memset(buf, 0, sizeof(*buf));
    pthread_mutex_unlock(&sess->lock);

    if (rc != 0) return rc;
    if (out.status != 0) return (out.status < 0) ? out.status : -EIO;
    return 0;
}

static _Atomic uint64_t listener_retries, remotectl_retries;

void muyu_cdsp_retry_counts(uint64_t *listener, uint64_t *remotectl)
{
    if (listener) *listener = atomic_load(&listener_retries);
    if (remotectl) *remotectl = atomic_load(&remotectl_retries);
}

// executeClientInvoke reports an unsent transaction with BUSY in both
// fields and a booked tx_ctx. A real DSP reply has status zero, even
// when its return value is -11. Never replay transport errors or timeouts.
static int submit_invoke(muyu_cdsp_session_t *sess, const MuyuCdspInvokeIn *in,
                         MuyuCdspInvokeOut *out)
{
    for (unsigned attempt = 0; ; ++attempt) {
        memset(out, 0, sizeof(*out));
        int rc = call_abi_unlocked(sess, MuyuCdspMethodInvoke, in, sizeof(*in), out, sizeof(*out));
        if (rc || sess->pd_mode != MuyuCdspPdUser || !out->tx_ctx ||
            (in->handle != MUYU_RPC_HANDLE_LISTENER && in->handle != MUYU_RPC_HANDLE_REMOTECTL) ||
            out->status != MUYU_CDSP_ERR_BUSY || out->dsp_ret != MUYU_CDSP_ERR_BUSY ||
            attempt >= 8)
            return rc;
        if (in->handle == MUYU_RPC_HANDLE_LISTENER)
            atomic_fetch_add(&listener_retries, 1);
        else
            atomic_fetch_add(&remotectl_retries, 1);
        const struct timespec delay = {0, 2000000};
        nanosleep(&delay, NULL);
    }
}

int muyu_cdsp_listener_next(muyu_cdsp_session_t *sess, uint32_t previous_ctx,
                            int32_t result, const void *reply, uint32_t reply_size,
                            muyu_cdsp_request_t *request, void *data, uint32_t capacity,
                            uint32_t timeout_ms)
{
    if (!sess || sess->pd_mode != MuyuCdspPdUser || !request || !data ||
        !capacity || (reply_size && !reply)) return -EINVAL;
    if ((uint64_t)reply_size + capacity + 32u > 64u * 1024u)
        return -EMSGSIZE;

    // The foreground RPC can be waiting for this reply while holding sess->lock.
    // Use only immutable connection fields and private inline buffers.
    uint32_t header[4] = { previous_ctx, (uint32_t)result, reply_size, capacity };
    uint32_t response[4] = {0};
    MuyuCdspInvokeIn in = {0};
    MuyuCdspInvokeOut out = {0};
    in.ctx_id = sess->ctx_id;
    in.handle = MUYU_RPC_HANDLE_LISTENER;
    in.sc = MUYU_RPC_SCALARS_MAKE(4u, 2u, 2u);
    in.timeout_ms = timeout_ms;
    in.args[0].ptr_or_offset = (uintptr_t)header;
    in.args[0].length = sizeof(header);
    in.args[1].ptr_or_offset = (uintptr_t)reply;
    in.args[1].length = reply_size;
    in.args[2].ptr_or_offset = (uintptr_t)response;
    in.args[2].length = sizeof(response);
    in.args[3].ptr_or_offset = (uintptr_t)data;
    in.args[3].length = capacity;
    int rc = submit_invoke(sess, &in, &out);
    if (rc) return rc;
    if (out.status) return out.status;
    if (out.dsp_ret) return out.dsp_ret;
    *request = (muyu_cdsp_request_t){response[0], response[1], response[2], response[3]};
    return request->size > capacity ? -EMSGSIZE : 0;
}

int muyu_cdsp_invoke(muyu_cdsp_session_t *sess, uint32_t handle, uint32_t sc,
                     const muyu_cdsp_arg_t *args, uint32_t timeout_ms,
                     muyu_cdsp_invoke_result_t *out_res)
{
    if (!sess) return -EINVAL;
    const uint32_t total_args = MUYU_RPC_SC_TOTAL(sc);
    if (total_args > MUYU_CDSP_MAX_INVOKE_ARGS) return -EINVAL;
    if (total_args > 0u && !args) return -EINVAL;

    if (out_res) memset(out_res, 0, sizeof(*out_res));

    pthread_mutex_lock(&sess->lock);
    if (sess->faulted) {
        pthread_mutex_unlock(&sess->lock);
        return -EIO;
    }

    MuyuCdspInvokeIn in;
    MuyuCdspInvokeOut out;
    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));

    in.ctx_id     = sess->ctx_id;
    in.handle     = handle;
    in.sc         = sc;
    in.timeout_ms = timeout_ms ? timeout_ms : MUYU_CDSP_DEFAULT_TIMEOUT_MS;
    in.flags      = 0u;

    for (uint32_t i = 0u; i < total_args; ++i) {
        const muyu_cdsp_arg_t *a = &args[i];
        if (a->buf_id != 0u) {
            session_buf_slot_t *slot = find_buf_unlocked(sess, a->buf_id);
            if (!slot) {
                pthread_mutex_unlock(&sess->lock);
                return -ENOENT;
            }
            const uint64_t off = (uint64_t)a->offset;
            if (a->len > slot->buf.aligned_size || off > slot->buf.aligned_size - a->len) {
                pthread_mutex_unlock(&sess->lock);
                return -EINVAL;
            }
            in.args[i].buf_id        = a->buf_id;
            in.args[i].ptr_or_offset = off;
            in.args[i].length        = a->len;
            in.args[i].attr          = a->attr;
        } else {
            if (a->len > 0u && !a->ptr) {
                pthread_mutex_unlock(&sess->lock);
                return -EINVAL;
            }
            in.args[i].buf_id        = 0u;
            in.args[i].ptr_or_offset = (uint64_t)(uintptr_t)a->ptr;
            in.args[i].length        = a->len;
            in.args[i].attr          = a->attr;
        }
    }

    int rc = submit_invoke(sess, &in, &out);
    if (rc != 0) {
        MuyuCdspStatus st;
        if (call_abi_unlocked(sess, MuyuCdspMethodStatus, NULL, 0u, &st, sizeof(st)) == 0 &&
            st.boot_state == MuyuCdspBootFaulted) {
            sess->faulted = true;
        }
        pthread_mutex_unlock(&sess->lock);
        return rc;
    }

    if (out_res) {
        out_res->status  = out.status;
        out_res->dsp_ret = out.dsp_ret;
        out_res->tx_ctx  = out.tx_ctx;
    }

    if (out.status != 0) {
        MuyuCdspStatus st;
        if (call_abi_unlocked(sess, MuyuCdspMethodStatus, NULL, 0u, &st, sizeof(st)) == 0 &&
            st.boot_state == MuyuCdspBootFaulted) {
            sess->faulted = true;
        }
        pthread_mutex_unlock(&sess->lock);
        return (out.status < 0) ? out.status : -EIO;
    }

    pthread_mutex_unlock(&sess->lock);
    return 0;
}

static int dsp_ret_to_errno(int32_t dsp_ret)
{
    if (dsp_ret == 0) return 0;
    if (dsp_ret < 0 && dsp_ret > -4096) return (int)dsp_ret;
    return -EIO;
}

static int query_dsp_attrs_once(muyu_cdsp_session_t *sess, uint32_t query_cnt,
                                uint32_t *dsp_attrs, uint32_t *out_rtt_us,
                                muyu_cdsp_invoke_result_t *out_res)
{
    memset(dsp_attrs, 0, (size_t)(query_cnt + 1u) * sizeof(uint32_t));

    muyu_cdsp_arg_t args[2];
    memset(args, 0, sizeof(args));
    args[0].ptr = &query_cnt;
    args[0].len = sizeof(query_cnt);
    args[1].ptr = &dsp_attrs[1];
    args[1].len = (uint64_t)query_cnt * sizeof(uint32_t);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    muyu_cdsp_invoke_result_t res;
    memset(&res, 0, sizeof(res));
    const uint32_t sc = MUYU_RPC_SCALARS_MAKE(0u, 1u, 1u);
    int rc = muyu_cdsp_invoke(sess, MUYU_RPC_HANDLE_UTILITIES, sc, args,
                              MUYU_CDSP_DEFAULT_TIMEOUT_MS, &res);

    clock_gettime(CLOCK_MONOTONIC, &t1);
    if (out_rtt_us) {
        int64_t sec_diff  = (int64_t)t1.tv_sec - (int64_t)t0.tv_sec;
        int64_t nsec_diff = (int64_t)t1.tv_nsec - (int64_t)t0.tv_nsec;
        int64_t total_us  = sec_diff * 1000000LL + nsec_diff / 1000LL;
        *out_rtt_us = (total_us > 0) ? (uint32_t)total_us : 0u;
    }
    if (out_res) *out_res = res;

    if (rc != 0) return rc;
    if (res.status != 0) return dsp_ret_to_errno(res.status);
    if (res.dsp_ret != 0) return dsp_ret_to_errno(res.dsp_ret);
    dsp_attrs[MUYU_CDSP_ATTR_DOMAIN_SUPPORT] = 1u;
    return 0;
}

int muyu_cdsp_query_dsp_info(muyu_cdsp_session_t *sess,
                             muyu_cdsp_dsp_info_t *out_info,
                             uint32_t *out_rtt_us,
                             muyu_cdsp_invoke_result_t *out_res)
{
    if (out_info) memset(out_info, 0, sizeof(*out_info));
    if (!sess) return -EINVAL;

    uint32_t attrs[MUYU_CDSP_DSP_ATTR_MAX];
    uint32_t query_cnt = MUYU_CDSP_DSP_ATTR_MAX - 1u;
    muyu_cdsp_invoke_result_t res;
    memset(&res, 0, sizeof(res));
    uint32_t rtt_us = 0u;

    int rc = query_dsp_attrs_once(sess, query_cnt, attrs, &rtt_us, &res);
    const uint32_t ur = (uint32_t)res.dsp_ret;
    const bool size_or_parm_err = (res.dsp_ret == 14 || res.dsp_ret == 77 ||
                                   ur == 0x8000040Eu || ur == 0x8000044Du);
    if (rc != 0 && res.tx_ctx != 0u && size_or_parm_err &&
        query_cnt > MUYU_CDSP_DSP_ATTR_FALLBACK_COUNT) {
        /* Fallback once for DSP firmwares exposing a smaller capability table */
        uint32_t fb_cnt = MUYU_CDSP_DSP_ATTR_FALLBACK_COUNT;
        muyu_cdsp_invoke_result_t fb_res;
        memset(&fb_res, 0, sizeof(fb_res));
        uint32_t fb_rtt = 0u;
        int fb_rc = query_dsp_attrs_once(sess, fb_cnt, attrs, &fb_rtt, &fb_res);
        if (fb_rc == 0) {
            rc        = 0;
            query_cnt = fb_cnt;
            res       = fb_res;
            rtt_us    = fb_rtt;
        }
    }

    if (out_rtt_us) *out_rtt_us = rtt_us;
    if (out_res) *out_res = res;
    if (rc != 0) return rc;

    if (out_info) {
        const uint32_t total = query_cnt + 1u;
        out_info->valid               = true;
        out_info->domain_support      = attrs[MUYU_CDSP_ATTR_DOMAIN_SUPPORT];
        out_info->unsigned_pd_support = (total > MUYU_CDSP_ATTR_UNSIGNED_PD_SUPPORT)
                                            ? attrs[MUYU_CDSP_ATTR_UNSIGNED_PD_SUPPORT] : 0u;
        out_info->hvx_support_64b     = (total > MUYU_CDSP_ATTR_HVX_SUPPORT_64B)
                                            ? attrs[MUYU_CDSP_ATTR_HVX_SUPPORT_64B] : 0u;
        out_info->hvx_support_128b    = (total > MUYU_CDSP_ATTR_HVX_SUPPORT_128B)
                                            ? attrs[MUYU_CDSP_ATTR_HVX_SUPPORT_128B] : 0u;
        out_info->vtcm_page_bytes     = (total > MUYU_CDSP_ATTR_VTCM_PAGE)
                                            ? attrs[MUYU_CDSP_ATTR_VTCM_PAGE] : 0u;
        out_info->vtcm_count          = (total > MUYU_CDSP_ATTR_VTCM_COUNT)
                                            ? attrs[MUYU_CDSP_ATTR_VTCM_COUNT] : 0u;
        out_info->vtcm_size_bytes     = (uint64_t)out_info->vtcm_page_bytes *
                                        (out_info->vtcm_count ? (uint64_t)out_info->vtcm_count : 1ULL);
        out_info->arch_ver            = (total > MUYU_CDSP_ATTR_ARCH_VER)
                                            ? attrs[MUYU_CDSP_ATTR_ARCH_VER] : 0u;
        out_info->hmx_support_depth   = (total > MUYU_CDSP_ATTR_HMX_SUPPORT_DEPTH)
                                            ? attrs[MUYU_CDSP_ATTR_HMX_SUPPORT_DEPTH] : 0u;
        out_info->hmx_support_spatial = (total > MUYU_CDSP_ATTR_HMX_SUPPORT_SPATIAL)
                                            ? attrs[MUYU_CDSP_ATTR_HMX_SUPPORT_SPATIAL] : 0u;
        out_info->attr_count          = total;
        const uint32_t copy_n = (total < 16u) ? total : 16u;
        for (uint32_t i = 0u; i < copy_n; ++i) {
            out_info->raw_attrs[i] = attrs[i];
        }
    }
    return 0;
}

int muyu_cdsp_ping(muyu_cdsp_session_t *sess, uint32_t *out_rtt_us,
                   muyu_cdsp_invoke_result_t *out_res)
{
    return muyu_cdsp_query_dsp_info(sess, NULL, out_rtt_us, out_res);
}

int muyu_cdsp_remotectl_open(muyu_cdsp_session_t *sess, const char *uri,
                             uint32_t *out_handle32, int32_t *out_dlerr,
                             char *out_errstr, size_t errstr_sz,
                             muyu_cdsp_invoke_result_t *out_res)
{
    if (out_handle32) *out_handle32 = 0u;
    if (out_dlerr) *out_dlerr = 0;
    if (out_errstr && errstr_sz > 0u) out_errstr[0] = '\0';
    if (!sess || !uri || !*uri || !out_handle32) return -EINVAL;

    const size_t name_len = strlen(uri) + 1u;
    if (name_len > 1024u) return -ENAMETOOLONG;

    char dlerr_buf[64];
    memset(dlerr_buf, 0, sizeof(dlerr_buf));
    uint32_t open_in[2]  = { (uint32_t)name_len, (uint32_t)sizeof(dlerr_buf) };
    uint32_t open_out[2] = { 0u, 0u };

    muyu_cdsp_arg_t args[4];
    memset(args, 0, sizeof(args));
    args[0].ptr = open_in;
    args[0].len = sizeof(open_in);
    args[1].ptr = (void *)(uintptr_t)uri;
    args[1].len = name_len;
    args[2].ptr = open_out;
    args[2].len = sizeof(open_out);
    args[3].ptr = dlerr_buf;
    args[3].len = sizeof(dlerr_buf);

    muyu_cdsp_invoke_result_t res;
    memset(&res, 0, sizeof(res));
    const uint32_t sc = MUYU_RPC_SCALARS_MAKE(0u, 2u, 2u);
    int rc = muyu_cdsp_invoke(sess, MUYU_RPC_HANDLE_REMOTECTL, sc, args,
                              MUYU_CDSP_DEFAULT_TIMEOUT_MS, &res);
    if (out_res) *out_res = res;

    dlerr_buf[sizeof(dlerr_buf) - 1u] = '\0';
    if (out_errstr && errstr_sz > 0u) {
        snprintf(out_errstr, errstr_sz, "%s", dlerr_buf);
    }
    const int32_t dlerr = (int32_t)open_out[1];
    if (out_dlerr) *out_dlerr = dlerr;

    if (rc != 0) return rc;
    if (res.status != 0) return dsp_ret_to_errno(res.status);
    if (res.dsp_ret != 0) return dsp_ret_to_errno(res.dsp_ret);
    if (dlerr != 0) return dsp_ret_to_errno(dlerr);
    if (open_out[0] == 0u) return -EPROTO;

    *out_handle32 = open_out[0];
    return 0;
}

int muyu_cdsp_remotectl_close(muyu_cdsp_session_t *sess, uint32_t handle32,
                              int32_t *out_dlerr,
                              muyu_cdsp_invoke_result_t *out_res)
{
    if (out_dlerr) *out_dlerr = 0;
    if (!sess || handle32 == 0u) return -EINVAL;

    char dlerr_buf[64];
    memset(dlerr_buf, 0, sizeof(dlerr_buf));
    uint32_t close_in[2] = { handle32, (uint32_t)sizeof(dlerr_buf) };
    uint32_t dlerr_out   = 0u;

    muyu_cdsp_arg_t args[3];
    memset(args, 0, sizeof(args));
    args[0].ptr = close_in;
    args[0].len = sizeof(close_in);
    args[1].ptr = &dlerr_out;
    args[1].len = sizeof(dlerr_out);
    args[2].ptr = dlerr_buf;
    args[2].len = sizeof(dlerr_buf);

    muyu_cdsp_invoke_result_t res;
    memset(&res, 0, sizeof(res));
    const uint32_t sc = MUYU_RPC_SCALARS_MAKE(1u, 1u, 2u);
    int rc = muyu_cdsp_invoke(sess, MUYU_RPC_HANDLE_REMOTECTL, sc, args,
                              MUYU_CDSP_DEFAULT_TIMEOUT_MS, &res);
    if (out_res) *out_res = res;
    if (out_dlerr) *out_dlerr = (int32_t)dlerr_out;

    if (rc != 0) return rc;
    if (res.status != 0) return dsp_ret_to_errno(res.status);
    if (res.dsp_ret != 0) return dsp_ret_to_errno(res.dsp_ret);
    if (dlerr_out != 0u) return dsp_ret_to_errno((int32_t)dlerr_out);
    return 0;
}

int muyu_cdsp_perf_vote(muyu_cdsp_session_t *sess, bool enable, uint32_t nsp_level)
{
    if (!sess) return -EINVAL;
    pthread_mutex_lock(&sess->lock);
    if (sess->faulted) {
        pthread_mutex_unlock(&sess->lock);
        return -EIO;
    }
    MuyuCdspPerfVoteIn in;
    in.enable    = enable ? 1u : 0u;
    in.nsp_level = nsp_level;
    int rc = call_abi_unlocked(sess, MuyuCdspMethodPerfVote,
                               &in, sizeof(in), NULL, 0u);
    pthread_mutex_unlock(&sess->lock);
    return rc;
}

/* =========================================================================
 * Clean-room FastRPC remote_handle64 compatibility layer (CDSP_DOMAIN_ID)
 * ========================================================================= */

typedef struct {
    bool                 used;
    remote_handle64      h64;
    uint32_t             remote_handle32;
    uint32_t             domain_id;
    muyu_cdsp_session_t *sess;
} remote_handle_slot_t;

static pthread_mutex_t      g_remote_lock = PTHREAD_MUTEX_INITIALIZER;
static muyu_cdsp_session_t *g_cdsp_shared_sess = NULL;
static uint32_t             g_cdsp_shared_refs = 0u;
static MuyuCdspPdMode       g_cdsp_shared_pd_mode = MuyuCdspPdUser;
static bool                 g_cdsp_unsigned_pd = true;
static uint32_t             g_remote_seq = 0u;
static remote_handle_slot_t g_remote_slots[MUYU_CDSP_MAX_REMOTE_H64];

static int parse_uri_domain_and_pd(const char *name, uint32_t *out_domain,
                                   MuyuCdspPdMode *out_pd_mode, bool *out_unsigned)
{
    if (!name || !*name || !out_domain || !out_pd_mode || !out_unsigned) return -EINVAL;

    *out_domain   = CDSP_DOMAIN_ID;
    *out_pd_mode  = MuyuCdspPdUser;
    *out_unsigned = g_cdsp_unsigned_pd;

    const char *dom = strstr(name, "_dom=");
    if (dom) {
        dom += 5;
        if (strncmp(dom, "cdsp", 4) == 0 && (dom[4] == '\0' || dom[4] == '&')) {
            *out_domain = CDSP_DOMAIN_ID;
        } else if (strncmp(dom, "adsp", 4) == 0 && (dom[4] == '\0' || dom[4] == '&')) {
            *out_domain = ADSP_DOMAIN_ID;
        } else if (strncmp(dom, "mdsp", 4) == 0 && (dom[4] == '\0' || dom[4] == '&')) {
            *out_domain = MDSP_DOMAIN_ID;
        } else if (strncmp(dom, "sdsp", 4) == 0 && (dom[4] == '\0' || dom[4] == '&')) {
            *out_domain = SDSP_DOMAIN_ID;
        } else {
            return -EINVAL;
        }
    }

    const char *pd = strstr(name, "_pd=");
    if (pd) {
        pd += 4;
        if (strncmp(pd, "root", 4) == 0 && (pd[4] == '\0' || pd[4] == '&')) {
            *out_pd_mode  = MuyuCdspPdRoot;
            *out_unsigned = false;
        } else if (strncmp(pd, "user", 4) == 0 && (pd[4] == '\0' || pd[4] == '&')) {
            *out_pd_mode = MuyuCdspPdUser;
        }
    }

    const char *uns = strstr(name, "_unsigned=");
    if (uns) {
        uns += 10;
        *out_unsigned = (uns[0] != '0');
    }
    return 0;
}

int remote_session_control(uint32_t req, void *data, uint32_t datalen)
{
    if (!data) return -EINVAL;
    if (req == DSPRPC_CONTROL_UNSIGNED_MODULE) {
        if (datalen < sizeof(muyu_rpc_unsigned_module_req_t)) return -EINVAL;
        const muyu_rpc_unsigned_module_req_t *um = (const muyu_rpc_unsigned_module_req_t *)data;
        if (um->domain != (int32_t)CDSP_DOMAIN_ID && um->domain != -1) {
            return -ENODEV;
        }
        pthread_mutex_lock(&g_remote_lock);
        g_cdsp_unsigned_pd = (um->enable != 0);
        pthread_mutex_unlock(&g_remote_lock);
        return 0;
    }
    return -ENOSYS;
}

int remote_handle64_open(const char *name, remote_handle64 *ph)
{
    if (!name || !*name || !ph) return -EINVAL;
    *ph = 0u;

    uint32_t domain = CDSP_DOMAIN_ID;
    MuyuCdspPdMode pd_mode = MuyuCdspPdUser;
    bool unsigned_pd = true;

    pthread_mutex_lock(&g_remote_lock);
    int prc = parse_uri_domain_and_pd(name, &domain, &pd_mode, &unsigned_pd);
    if (prc != 0) {
        pthread_mutex_unlock(&g_remote_lock);
        return prc;
    }
    if (domain != CDSP_DOMAIN_ID) {
        pthread_mutex_unlock(&g_remote_lock);
        return -ENODEV;
    }

    remote_handle_slot_t *slot = NULL;
    for (size_t i = 0u; i < MUYU_CDSP_MAX_REMOTE_H64; ++i) {
        if (!g_remote_slots[i].used) {
            slot = &g_remote_slots[i];
            break;
        }
    }
    if (!slot) {
        pthread_mutex_unlock(&g_remote_lock);
        return -ENOMEM;
    }

    muyu_cdsp_session_t *sess = g_cdsp_shared_sess;
    if (!sess) {
        muyu_cdsp_session_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.pd_mode     = pd_mode;
        cfg.unsigned_pd = unsigned_pd;
        snprintf(cfg.comm, sizeof(cfg.comm), "libcdsprpc");

        pthread_mutex_unlock(&g_remote_lock);
        int orc = muyu_cdsp_open(&cfg, &sess);
        if (orc != 0) return orc;

        pthread_mutex_lock(&g_remote_lock);
        if (g_cdsp_shared_sess != NULL) {
            /* Another thread opened the shared session concurrently */
            muyu_cdsp_session_t *dup = sess;
            sess = g_cdsp_shared_sess;
            g_cdsp_shared_refs++;
            pthread_mutex_unlock(&g_remote_lock);
            muyu_cdsp_close(dup);
            pthread_mutex_lock(&g_remote_lock);
        } else {
            g_cdsp_shared_sess    = sess;
            g_cdsp_shared_refs    = 1u;
            g_cdsp_shared_pd_mode = pd_mode;
        }
    } else {
        (void)g_cdsp_shared_pd_mode;
        g_cdsp_shared_refs++;
    }

    /* Re-find a free slot in case we dropped the lock */
    slot = NULL;
    for (size_t i = 0u; i < MUYU_CDSP_MAX_REMOTE_H64; ++i) {
        if (!g_remote_slots[i].used) {
            slot = &g_remote_slots[i];
            break;
        }
    }
    if (!slot) {
        if (g_cdsp_shared_refs > 0u) g_cdsp_shared_refs--;
        muyu_cdsp_session_t *to_close = NULL;
        if (g_cdsp_shared_refs == 0u) {
            to_close = g_cdsp_shared_sess;
            g_cdsp_shared_sess = NULL;
        }
        pthread_mutex_unlock(&g_remote_lock);
        if (to_close) muyu_cdsp_close(to_close);
        return -ENOMEM;
    }

    /* Reserve slot before invoking remotectl open on the DSP */
    slot->used            = true;
    slot->h64             = 0x4D59000000000000ULL | (uint64_t)(++g_remote_seq);
    slot->remote_handle32 = 0u;
    slot->domain_id       = domain;
    slot->sess            = sess;
    const remote_handle64 assigned_h64 = slot->h64;
    pthread_mutex_unlock(&g_remote_lock);

    /* Invoke remotectl open (handle 0, method 0, SC(0, 2, 2)) */
    uint32_t remote_h32 = 0u;
    int32_t dlerr = 0;
    muyu_cdsp_invoke_result_t ires;
    memset(&ires, 0, sizeof(ires));
    int irc = muyu_cdsp_remotectl_open(sess, name, &remote_h32, &dlerr, NULL, 0u, &ires);
    if (irc != 0) {
        muyu_cdsp_session_t *to_close = NULL;
        pthread_mutex_lock(&g_remote_lock);
        for (size_t i = 0u; i < MUYU_CDSP_MAX_REMOTE_H64; ++i) {
            if (g_remote_slots[i].used && g_remote_slots[i].h64 == assigned_h64) {
                memset(&g_remote_slots[i], 0, sizeof(g_remote_slots[i]));
                break;
            }
        }
        if (g_cdsp_shared_refs > 0u) g_cdsp_shared_refs--;
        if (g_cdsp_shared_refs == 0u) {
            to_close = g_cdsp_shared_sess;
            g_cdsp_shared_sess = NULL;
        }
        pthread_mutex_unlock(&g_remote_lock);
        if (to_close) muyu_cdsp_close(to_close);
        return irc;
    }

    pthread_mutex_lock(&g_remote_lock);
    for (size_t i = 0u; i < MUYU_CDSP_MAX_REMOTE_H64; ++i) {
        if (g_remote_slots[i].used && g_remote_slots[i].h64 == assigned_h64) {
            g_remote_slots[i].remote_handle32 = remote_h32 ? remote_h32 : (uint32_t)(assigned_h64 & 0xFFFFFFFFu);
            break;
        }
    }
    pthread_mutex_unlock(&g_remote_lock);

    *ph = assigned_h64;
    return 0;
}

int remote_handle64_invoke(remote_handle64 h, uint32_t sc, remote_arg_t *pra)
{
    if (h == 0u) return -EINVAL;
    const uint32_t n_in  = MUYU_RPC_SC_INBUFS(sc);
    const uint32_t n_out = MUYU_RPC_SC_OUTBUFS(sc);
    const uint32_t n_inh = MUYU_RPC_SC_INHANDLES(sc);
    const uint32_t total = MUYU_RPC_SC_TOTAL(sc);
    if (total > MUYU_CDSP_MAX_INVOKE_ARGS) return -EINVAL;
    if (total > 0u && !pra) return -EINVAL;

    muyu_cdsp_session_t *sess = NULL;
    uint32_t remote_h32 = 0u;

    pthread_mutex_lock(&g_remote_lock);
    for (size_t i = 0u; i < MUYU_CDSP_MAX_REMOTE_H64; ++i) {
        if (g_remote_slots[i].used && g_remote_slots[i].h64 == h) {
            sess       = g_remote_slots[i].sess;
            remote_h32 = g_remote_slots[i].remote_handle32;
            g_cdsp_shared_refs++;
            break;
        }
    }
    pthread_mutex_unlock(&g_remote_lock);

    if (!sess) return -ENOENT;

    muyu_cdsp_arg_t args[MUYU_CDSP_MAX_INVOKE_ARGS];
    memset(args, 0, sizeof(args));
    for (uint32_t i = 0u; i < total; ++i) {
        if (i < n_in + n_out) {
            args[i].ptr = pra[i].buf.pv;
            args[i].len = (uint64_t)pra[i].buf.n;
        } else if (i < n_in + n_out + n_inh) {
            args[i].buf_id = (pra[i].dma.fd > 0) ? (uint32_t)pra[i].dma.fd : 0u;
            args[i].offset = pra[i].dma.offset;
        } else {
            args[i].buf_id = (pra[i].dma.fd > 0) ? (uint32_t)pra[i].dma.fd : 0u;
            args[i].offset = pra[i].dma.offset;
        }
    }

    muyu_cdsp_invoke_result_t res;
    memset(&res, 0, sizeof(res));
    int rc = muyu_cdsp_invoke(sess, remote_h32, sc, args, MUYU_CDSP_DEFAULT_TIMEOUT_MS, &res);

    muyu_cdsp_session_t *to_close = NULL;
    pthread_mutex_lock(&g_remote_lock);
    if (g_cdsp_shared_refs > 0u) g_cdsp_shared_refs--;
    if (g_cdsp_shared_refs == 0u && g_cdsp_shared_sess == sess) {
        to_close = g_cdsp_shared_sess;
        g_cdsp_shared_sess = NULL;
    }
    pthread_mutex_unlock(&g_remote_lock);
    if (to_close) muyu_cdsp_close(to_close);

    return (rc != 0) ? rc : res.dsp_ret;
}

int remote_handle64_close(remote_handle64 h)
{
    if (h == 0u) return -EINVAL;

    muyu_cdsp_session_t *sess = NULL;
    uint32_t remote_h32 = 0u;

    pthread_mutex_lock(&g_remote_lock);
    for (size_t i = 0u; i < MUYU_CDSP_MAX_REMOTE_H64; ++i) {
        if (g_remote_slots[i].used && g_remote_slots[i].h64 == h) {
            sess       = g_remote_slots[i].sess;
            remote_h32 = g_remote_slots[i].remote_handle32;
            memset(&g_remote_slots[i], 0, sizeof(g_remote_slots[i]));
            break;
        }
    }
    pthread_mutex_unlock(&g_remote_lock);

    if (!sess) return -ENOENT;

    /* Best-effort remotectl close (handle 0, method 1, SC(1, 1, 2)) if session is healthy */
    if (!muyu_cdsp_session_is_faulted(sess) && remote_h32 != 0u) {
        (void)muyu_cdsp_remotectl_close(sess, remote_h32, NULL, NULL);
    }

    muyu_cdsp_session_t *to_close = NULL;
    pthread_mutex_lock(&g_remote_lock);
    if (g_cdsp_shared_refs > 0u) g_cdsp_shared_refs--;
    if (g_cdsp_shared_refs == 0u && g_cdsp_shared_sess == sess) {
        to_close = g_cdsp_shared_sess;
        g_cdsp_shared_sess = NULL;
    }
    pthread_mutex_unlock(&g_remote_lock);
    if (to_close) muyu_cdsp_close(to_close);

    return 0;
}

/* =========================================================================
 * In-memory mock transport speaking MuyuCdspAbi.h
 * ========================================================================= */

typedef struct {
    bool     used;
    uint32_t ctx_id;
    uint32_t cb_reg;
    int32_t  client_id;
    uint32_t pd_mode;
} mock_ctx_t;

typedef struct {
    bool     used;
    uint32_t buf_id;
    uint32_t ctx_id;
    uint32_t cpu_token;
    uint32_t flags;
    uint64_t size;
    uint64_t aligned_size;
    uint64_t dsp_iova;
    void    *backing;
    bool     owned_backing;
} mock_buf_t;

typedef struct {
    uint32_t ctx_id;
} mock_conn_t;

struct muyu_cdsp_mock {
    pthread_mutex_t          lock;
    muyu_cdsp_transport_ops_t ops;

    MuyuCdspBootState        boot_state;
    uint32_t                 status_flags;
    int32_t                  last_error;
    uint32_t                 max_contexts;
    uint32_t                 max_buffers;
    uint64_t                 vtcm_size_bytes;
    uint32_t                 cb_reg_base;

    uint32_t                 next_ctx_id;
    int32_t                  next_client_id;
    uint32_t                 next_buf_id;
    uint32_t                 next_cpu_token;
    uint64_t                 next_tx_ctx;
    uint32_t                 next_iova32;

    uint32_t                 active_contexts;
    uint32_t                 active_buffers;
    uint64_t                 mapped_bytes;
    uint32_t                 perf_vote_active;
    uint32_t                 total_opens;

    bool                     inject_open_err;
    int32_t                  inject_open_status;
    int32_t                  inject_open_dsp_ret;
    bool                     inject_invoke_err;
    int32_t                  inject_abi_status;
    int32_t                  inject_dsp_ret;

    bool                     has_custom_dsp_attrs;
    uint32_t                 dsp_attr_count;
    uint32_t                 dsp_attrs[MUYU_CDSP_DSP_ATTR_MAX];

    muyu_cdsp_mock_invoke_fn invoke_cb;
    void                    *invoke_cb_ctx;

    mock_ctx_t               ctxs[MUYU_CDSP_MOCK_MAX_CTXS];
    mock_buf_t               bufs[MUYU_CDSP_MOCK_MAX_BUFS];
    MuyuCdspStats            stats;
};

static mock_ctx_t *mock_find_ctx(muyu_cdsp_mock_t *m, uint32_t ctx_id)
{
    if (ctx_id == 0u) return NULL;
    for (uint32_t i = 0u; i < m->max_contexts; ++i) {
        if (m->ctxs[i].used && m->ctxs[i].ctx_id == ctx_id) return &m->ctxs[i];
    }
    return NULL;
}

static mock_buf_t *mock_find_buf(muyu_cdsp_mock_t *m, uint32_t ctx_id, uint32_t buf_id)
{
    if (ctx_id == 0u || buf_id == 0u) return NULL;
    for (uint32_t i = 0u; i < m->max_buffers; ++i) {
        if (m->bufs[i].used && m->bufs[i].ctx_id == ctx_id && m->bufs[i].buf_id == buf_id) {
            return &m->bufs[i];
        }
    }
    return NULL;
}

static int mock_open(void *user_ctx, void **out_conn)
{
    (void)user_ctx;
    if (!out_conn) return -EINVAL;
    mock_conn_t *c = (mock_conn_t *)calloc(1u, sizeof(*c));
    if (!c) return -ENOMEM;
    *out_conn = c;
    return 0;
}

static void mock_close(void *user_ctx, void *conn)
{
    muyu_cdsp_mock_t *m = (muyu_cdsp_mock_t *)user_ctx;
    mock_conn_t *c = (mock_conn_t *)conn;
    if (!m || !c) {
        free(c);
        return;
    }
    pthread_mutex_lock(&m->lock);
    if (c->ctx_id != 0u) {
        for (uint32_t i = 0u; i < m->max_buffers; ++i) {
            if (m->bufs[i].used && m->bufs[i].ctx_id == c->ctx_id) {
                if (m->bufs[i].owned_backing) free(m->bufs[i].backing);
                m->mapped_bytes -= m->bufs[i].aligned_size;
                m->active_buffers--;
                m->stats.munmap_total++;
                memset(&m->bufs[i], 0, sizeof(m->bufs[i]));
            }
        }
        mock_ctx_t *ctx = mock_find_ctx(m, c->ctx_id);
        if (ctx) {
            memset(ctx, 0, sizeof(*ctx));
            m->active_contexts--;
        }
    }
    pthread_mutex_unlock(&m->lock);
    free(c);
}

static int mock_map_cpu_buf(void *user_ctx, void *conn,
                            uint32_t cpu_token, uint64_t size, void **out_ptr)
{
    muyu_cdsp_mock_t *m = (muyu_cdsp_mock_t *)user_ctx;
    mock_conn_t *c = (mock_conn_t *)conn;
    if (!m || !c || !out_ptr || cpu_token == 0u || size == 0u) return -EINVAL;

    pthread_mutex_lock(&m->lock);
    for (uint32_t i = 0u; i < m->max_buffers; ++i) {
        if (m->bufs[i].used && m->bufs[i].ctx_id == c->ctx_id &&
            m->bufs[i].cpu_token == cpu_token && m->bufs[i].aligned_size >= size) {
            *out_ptr = m->bufs[i].backing;
            pthread_mutex_unlock(&m->lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&m->lock);
    return -ENOENT;
}

static void mock_unmap_cpu_buf(void *user_ctx, void *conn,
                               uint32_t cpu_token, void *ptr, uint64_t size)
{
    (void)user_ctx;
    (void)conn;
    (void)cpu_token;
    (void)ptr;
    (void)size;
}

static int mock_alloc_ctx_unlocked(muyu_cdsp_mock_t *m, mock_conn_t *c, uint32_t pd_mode,
                                   uint32_t *out_ctx_id, uint32_t *out_cb_reg,
                                   int32_t *out_client_id)
{
    if (m->boot_state != MuyuCdspBootReady) return -EBUSY;
    if ((m->status_flags & MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED) == 0u) return -ENODEV;
    if (c->ctx_id != 0u) return -EBUSY;

    for (uint32_t i = 0u; i < m->max_contexts; ++i) {
        if (!m->ctxs[i].used) {
            m->ctxs[i].used      = true;
            m->ctxs[i].ctx_id    = ++m->next_ctx_id;
            m->ctxs[i].cb_reg    = m->cb_reg_base + i;
            m->ctxs[i].client_id = ++m->next_client_id;
            m->ctxs[i].pd_mode   = pd_mode;
            m->active_contexts++;
            m->total_opens++;
            c->ctx_id      = m->ctxs[i].ctx_id;
            *out_ctx_id    = m->ctxs[i].ctx_id;
            *out_cb_reg    = m->ctxs[i].cb_reg;
            *out_client_id = m->ctxs[i].client_id;
            return 0;
        }
    }
    return -EBUSY;
}

static int mock_call(void *user_ctx, void *conn, uint32_t selector,
                     const void *in_buf, size_t in_size,
                     void *out_buf, size_t *out_size)
{
    muyu_cdsp_mock_t *m = (muyu_cdsp_mock_t *)user_ctx;
    mock_conn_t *c = (mock_conn_t *)conn;
    if (!m || !c) return -EINVAL;

    pthread_mutex_lock(&m->lock);
    int rc = 0;

    switch (selector) {
    case MuyuCdspMethodStatus: {
        if (!out_buf || !out_size || *out_size < sizeof(MuyuCdspStatus)) {
            rc = -EINVAL;
            break;
        }
        MuyuCdspStatus st;
        memset(&st, 0, sizeof(st));
        st.abi_version     = MUYU_CDSP_ABI_VERSION;
        st.boot_state      = (uint32_t)m->boot_state;
        st.flags           = m->status_flags;
        st.last_error      = m->last_error;
        st.active_contexts = m->active_contexts;
        st.active_buffers  = m->active_buffers;
        st.active_invokes  = 0u;
        st.cb_count        = m->max_contexts;
        st.mapped_bytes    = m->mapped_bytes;
        st.vtcm_size_bytes = m->vtcm_size_bytes;
        memcpy(out_buf, &st, sizeof(st));
        *out_size = sizeof(st);
        break;
    }

    case MuyuCdspMethodStats: {
        if (!out_buf || !out_size || *out_size < sizeof(MuyuCdspStats)) {
            rc = -EINVAL;
            break;
        }
        memcpy(out_buf, &m->stats, sizeof(m->stats));
        *out_size = sizeof(m->stats);
        break;
    }

    case MuyuCdspMethodInitAttach: {
        if (!in_buf || in_size != sizeof(MuyuCdspInitAttachIn) ||
            !out_buf || !out_size || *out_size < sizeof(MuyuCdspInitAttachOut)) {
            rc = -EINVAL;
            break;
        }
        const MuyuCdspInitAttachIn *in = (const MuyuCdspInitAttachIn *)in_buf;
        MuyuCdspInitAttachOut out;
        memset(&out, 0, sizeof(out));
        if (in->abi_version != MUYU_CDSP_ABI_VERSION) {
            out.status = -22;
        } else if (m->inject_open_err) {
            m->inject_open_err = false;
            out.status  = m->inject_open_status;
            out.dsp_ret = m->inject_open_dsp_ret;
        } else {
            out.status = mock_alloc_ctx_unlocked(m, c, in->pd_mode,
                                                 &out.ctx_id, &out.cb_reg, &out.client_id);
        }
        memcpy(out_buf, &out, sizeof(out));
        *out_size = sizeof(out);
        break;
    }

    case MuyuCdspMethodInitCreate: {
        if (!in_buf || in_size != sizeof(MuyuCdspInitCreateIn) ||
            !out_buf || !out_size || *out_size < sizeof(MuyuCdspInitCreateOut)) {
            rc = -EINVAL;
            break;
        }
        const MuyuCdspInitCreateIn *in = (const MuyuCdspInitCreateIn *)in_buf;
        MuyuCdspInitCreateOut out;
        memset(&out, 0, sizeof(out));
        if (in->abi_version != MUYU_CDSP_ABI_VERSION ||
            in->shell_len < 4u || in->shell_user_va == 0u) {
            out.status = -22;
        } else if (m->inject_open_err) {
            m->inject_open_err = false;
            out.status  = m->inject_open_status;
            out.dsp_ret = m->inject_open_dsp_ret;
        } else {
            out.status = mock_alloc_ctx_unlocked(m, c, MuyuCdspPdUser,
                                                 &out.ctx_id, &out.cb_reg, &out.client_id);
        }
        memcpy(out_buf, &out, sizeof(out));
        *out_size = sizeof(out);
        break;
    }

    case MuyuCdspMethodMmap: {
        if (!in_buf || in_size != sizeof(MuyuCdspMmapIn) ||
            !out_buf || !out_size || *out_size < sizeof(MuyuCdspMmapOut)) {
            rc = -EINVAL;
            break;
        }
        const MuyuCdspMmapIn *in = (const MuyuCdspMmapIn *)in_buf;
        MuyuCdspMmapOut out;
        memset(&out, 0, sizeof(out));

        mock_ctx_t *ctx = mock_find_ctx(m, in->ctx_id);
        if (m->boot_state != MuyuCdspBootReady) {
            out.status = -16;
        } else if (!ctx || in->ctx_id != c->ctx_id || in->size == 0u) {
            out.status = -22;
        } else {
            uint64_t align = (in->align >= (2u * 1024u * 1024u))
                                 ? (2ULL * 1024ULL * 1024ULL)
                                 : MUYU_RPC_PAGE_SIZE;
            uint64_t aligned = align_up_u64(in->size, align);
            if (aligned == 0u || aligned > (64ULL * 1024ULL * 1024ULL)) {
                out.status = -12;
            } else {
                mock_buf_t *slot = NULL;
                for (uint32_t i = 0u; i < m->max_buffers; ++i) {
                    if (!m->bufs[i].used) {
                        slot = &m->bufs[i];
                        break;
                    }
                }
                if (!slot) {
                    out.status = -12;
                } else {
                    void *backing = NULL;
                    bool owned = false;
                    if ((in->flags & MUYU_CDSP_MEM_FLAG_IMPORT_USER) != 0u) {
                        backing = (void *)(uintptr_t)in->user_va;
                        owned   = false;
                    } else {
                        if (posix_memalign(&backing, (size_t)MUYU_RPC_PAGE_SIZE, (size_t)aligned) == 0 && backing) {
                            memset(backing, 0, (size_t)aligned);
                            owned = true;
                        }
                    }
                    if (!backing) {
                        out.status = -12;
                    } else {
                        uint32_t iova32 = m->next_iova32;
                        m->next_iova32 += (uint32_t)aligned;
                        slot->used          = true;
                        slot->buf_id        = ++m->next_buf_id;
                        slot->ctx_id        = ctx->ctx_id;
                        slot->cpu_token     = ((in->flags & MUYU_CDSP_MEM_FLAG_DSP_ONLY) == 0u)
                                                  ? ++m->next_cpu_token
                                                  : 0u;
                        slot->flags         = in->flags;
                        slot->size          = in->size;
                        slot->aligned_size  = aligned;
                        slot->dsp_iova      = ((uint64_t)ctx->cb_reg << 32) | (uint64_t)iova32;
                        slot->backing       = backing;
                        slot->owned_backing = owned;

                        m->active_buffers++;
                        m->mapped_bytes += aligned;
                        m->stats.mmap_total++;

                        out.status       = 0;
                        out.buf_id       = slot->buf_id;
                        out.dsp_iova     = slot->dsp_iova;
                        out.aligned_size = aligned;
                        out.cpu_token    = slot->cpu_token;
                    }
                }
            }
        }
        memcpy(out_buf, &out, sizeof(out));
        *out_size = sizeof(out);
        break;
    }

    case MuyuCdspMethodMunmap: {
        if (!in_buf || in_size != sizeof(MuyuCdspMunmapIn) ||
            !out_buf || !out_size || *out_size < sizeof(MuyuCdspMunmapOut)) {
            rc = -EINVAL;
            break;
        }
        const MuyuCdspMunmapIn *in = (const MuyuCdspMunmapIn *)in_buf;
        MuyuCdspMunmapOut out;
        memset(&out, 0, sizeof(out));
        mock_buf_t *slot = mock_find_buf(m, in->ctx_id, in->buf_id);
        if (!slot || in->ctx_id != c->ctx_id) {
            out.status = -2;
        } else {
            if (slot->owned_backing) free(slot->backing);
            m->mapped_bytes -= slot->aligned_size;
            m->active_buffers--;
            m->stats.munmap_total++;
            memset(slot, 0, sizeof(*slot));
            out.status = 0;
        }
        memcpy(out_buf, &out, sizeof(out));
        *out_size = sizeof(out);
        break;
    }

    case MuyuCdspMethodInvoke: {
        if (!in_buf || in_size != sizeof(MuyuCdspInvokeIn) ||
            !out_buf || !out_size || *out_size < sizeof(MuyuCdspInvokeOut)) {
            rc = -EINVAL;
            break;
        }
        const MuyuCdspInvokeIn *in = (const MuyuCdspInvokeIn *)in_buf;
        MuyuCdspInvokeOut out;
        memset(&out, 0, sizeof(out));
        m->stats.invoke_total++;

        mock_ctx_t *ctx = mock_find_ctx(m, in->ctx_id);
        uint32_t total = MUYU_RPC_SC_TOTAL(in->sc);
        if (m->boot_state != MuyuCdspBootReady) {
            out.status = -16;
            m->stats.invoke_err++;
        } else if (!ctx || in->ctx_id != c->ctx_id || total > MUYU_CDSP_MAX_INVOKE_ARGS) {
            out.status = -22;
            m->stats.invoke_err++;
        } else if (m->inject_invoke_err) {
            m->inject_invoke_err = false;
            out.status  = m->inject_abi_status;
            out.dsp_ret = m->inject_dsp_ret;
            out.tx_ctx  = ++m->next_tx_ctx;
            m->stats.invoke_err++;
        } else {
            void *arg_ptrs[MUYU_CDSP_MAX_INVOKE_ARGS];
            memset(arg_ptrs, 0, sizeof(arg_ptrs));
            bool valid = true;
            for (uint32_t i = 0u; i < total; ++i) {
                const MuyuCdspInvokeArg *a = &in->args[i];
                if (a->buf_id != 0u) {
                    mock_buf_t *b = mock_find_buf(m, in->ctx_id, a->buf_id);
                    if (!b || a->length > b->aligned_size ||
                        a->ptr_or_offset > b->aligned_size - a->length) {
                        valid = false;
                        break;
                    }
                    arg_ptrs[i] = (uint8_t *)b->backing + a->ptr_or_offset;
                } else {
                    arg_ptrs[i] = (void *)(uintptr_t)a->ptr_or_offset;
                }
            }
            if (!valid) {
                out.status = -22;
                m->stats.invoke_err++;
            } else {
                out.tx_ctx = ++m->next_tx_ctx;
                int32_t dsp_ret = 0;
                if (m->invoke_cb) {
                    int cb_rc = m->invoke_cb(m->invoke_cb_ctx, in, arg_ptrs, &dsp_ret);
                    out.status  = cb_rc;
                    out.dsp_ret = dsp_ret;
                } else {
                    const uint32_t method = MUYU_RPC_SC_METHOD(in->sc);
                    const uint32_t n_in   = MUYU_RPC_SC_INBUFS(in->sc);
                    const uint32_t n_out  = MUYU_RPC_SC_OUTBUFS(in->sc);
                    if (in->handle == MUYU_RPC_HANDLE_UTILITIES && method == 0u &&
                        n_in == 1u && n_out == 1u && arg_ptrs[0] && arg_ptrs[1] &&
                        in->args[0].length == sizeof(uint32_t)) {
                        uint32_t req_cnt = 0u;
                        memcpy(&req_cnt, arg_ptrs[0], sizeof(req_cnt));
                        if (req_cnt == 0u || req_cnt >= MUYU_CDSP_DSP_ATTR_MAX ||
                            in->args[1].length < (uint64_t)req_cnt * sizeof(uint32_t)) {
                            out.status  = 0;
                            out.dsp_ret = -22;
                        } else {
                            uint32_t *dst = (uint32_t *)arg_ptrs[1];
                            memset(dst, 0, (size_t)req_cnt * sizeof(uint32_t));
                            if (m->has_custom_dsp_attrs) {
                                for (uint32_t k = 0u; k < req_cnt && (k + 1u) < m->dsp_attr_count; ++k) {
                                    dst[k] = m->dsp_attrs[k + 1u];
                                }
                            } else {
                                if (req_cnt > (MUYU_CDSP_ATTR_UNSIGNED_PD_SUPPORT - 1u)) {
                                    dst[MUYU_CDSP_ATTR_UNSIGNED_PD_SUPPORT - 1u] =
                                        (m->status_flags & MUYU_CDSP_STATUS_FLAG_UNSIGNED_PD) ? 1u : 0u;
                                }
                                if (req_cnt > (MUYU_CDSP_ATTR_VTCM_PAGE - 1u)) {
                                    dst[MUYU_CDSP_ATTR_VTCM_PAGE - 1u] =
                                        (uint32_t)(m->vtcm_size_bytes & 0xFFFFFFFFu);
                                }
                                if (req_cnt > (MUYU_CDSP_ATTR_VTCM_COUNT - 1u)) {
                                    dst[MUYU_CDSP_ATTR_VTCM_COUNT - 1u] =
                                        (m->vtcm_size_bytes > 0u) ? 1u : 0u;
                                }
                                if (req_cnt > (MUYU_CDSP_ATTR_HMX_SUPPORT_DEPTH - 1u)) {
                                    dst[MUYU_CDSP_ATTR_HMX_SUPPORT_DEPTH - 1u] =
                                        (m->status_flags & MUYU_CDSP_STATUS_FLAG_HMX_PRESENT) ? 1u : 0u;
                                }
                                if (req_cnt > (MUYU_CDSP_ATTR_HMX_SUPPORT_SPATIAL - 1u)) {
                                    dst[MUYU_CDSP_ATTR_HMX_SUPPORT_SPATIAL - 1u] =
                                        (m->status_flags & MUYU_CDSP_STATUS_FLAG_HMX_PRESENT) ? 1u : 0u;
                                }
                            }
                            out.status  = 0;
                            out.dsp_ret = 0;
                        }
                    } else if (in->handle == MUYU_RPC_HANDLE_REMOTECTL && method == 0u &&
                               n_in == 2u && n_out == 2u && arg_ptrs[2] &&
                               in->args[2].length >= 2u * sizeof(uint32_t)) {
                        uint32_t resp[2] = { 0x5500u + (uint32_t)(out.tx_ctx & 0xFFFFu), 0u };
                        memcpy(arg_ptrs[2], resp, sizeof(resp));
                        out.status  = 0;
                        out.dsp_ret = 0;
                    } else if (in->handle == MUYU_RPC_HANDLE_REMOTECTL && method == 1u &&
                               n_in == 1u && n_out == 2u && arg_ptrs[1] &&
                               in->args[1].length >= sizeof(uint32_t)) {
                        uint32_t dlerr = 0u;
                        memcpy(arg_ptrs[1], &dlerr, sizeof(dlerr));
                        out.status  = 0;
                        out.dsp_ret = 0;
                    } else {
                        /* Default echo behavior: copy arg[0] into first output arg if sizes match */
                        if (n_in >= 1u && n_out >= 1u && arg_ptrs[0] && arg_ptrs[n_in]) {
                            uint64_t copy_len = in->args[0].length;
                            if (in->args[n_in].length < copy_len) copy_len = in->args[n_in].length;
                            if (copy_len > 0u) memcpy(arg_ptrs[n_in], arg_ptrs[0], (size_t)copy_len);
                        }
                        out.status  = 0;
                        out.dsp_ret = 0;
                    }
                }
                if (out.status == 0 && out.dsp_ret == 0) {
                    m->stats.invoke_ok++;
                } else {
                    m->stats.invoke_err++;
                }
            }
        }
        memcpy(out_buf, &out, sizeof(out));
        *out_size = sizeof(out);
        break;
    }

    case MuyuCdspMethodPerfVote: {
        if (!in_buf || in_size != sizeof(MuyuCdspPerfVoteIn)) {
            rc = -EINVAL;
            break;
        }
        if (m->boot_state != MuyuCdspBootReady) {
            rc = -EBUSY;
            break;
        }
        const MuyuCdspPerfVoteIn *in = (const MuyuCdspPerfVoteIn *)in_buf;
        m->perf_vote_active = in->enable ? 1u : 0u;
        break;
    }

    case MuyuCdspMethodClose: {
        if (!in_buf || in_size != sizeof(MuyuCdspCloseIn) ||
            !out_buf || !out_size || *out_size < sizeof(MuyuCdspCloseOut)) {
            rc = -EINVAL;
            break;
        }
        const MuyuCdspCloseIn *in = (const MuyuCdspCloseIn *)in_buf;
        MuyuCdspCloseOut out;
        memset(&out, 0, sizeof(out));
        if (c->ctx_id == 0u || in->ctx_id != c->ctx_id) {
            out.status = -1;
        } else {
            for (uint32_t i = 0u; i < m->max_buffers; ++i) {
                if (m->bufs[i].used && m->bufs[i].ctx_id == c->ctx_id) {
                    if (m->bufs[i].owned_backing) free(m->bufs[i].backing);
                    m->mapped_bytes -= m->bufs[i].aligned_size;
                    m->active_buffers--;
                    m->stats.munmap_total++;
                    memset(&m->bufs[i], 0, sizeof(m->bufs[i]));
                }
            }
            mock_ctx_t *ctx = mock_find_ctx(m, c->ctx_id);
            if (ctx) {
                memset(ctx, 0, sizeof(*ctx));
                m->active_contexts--;
            }
            c->ctx_id = 0u;
            out.status = 0;
        }
        memcpy(out_buf, &out, sizeof(out));
        *out_size = sizeof(out);
        break;
    }

    default:
        rc = -EINVAL;
        break;
    }

    pthread_mutex_unlock(&m->lock);
    return rc;
}

muyu_cdsp_mock_t *muyu_cdsp_mock_create(const muyu_cdsp_mock_config_t *cfg)
{
    muyu_cdsp_mock_t *m = (muyu_cdsp_mock_t *)calloc(1u, sizeof(*m));
    if (!m) return NULL;
    if (pthread_mutex_init(&m->lock, NULL) != 0) {
        free(m);
        return NULL;
    }

    m->boot_state      = cfg ? cfg->boot_state : MuyuCdspBootReady;
    m->status_flags    = cfg ? cfg->status_flags
                             : (MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED |
                                MUYU_CDSP_STATUS_FLAG_VPU_GATE_PASSED |
                                MUYU_CDSP_STATUS_FLAG_GLINK_UP |
                                MUYU_CDSP_STATUS_FLAG_MXC_PRESERVED);
    m->max_contexts    = (cfg && cfg->max_contexts > 0u && cfg->max_contexts <= MUYU_CDSP_MOCK_MAX_CTXS)
                             ? cfg->max_contexts : 8u;
    m->max_buffers     = (cfg && cfg->max_buffers > 0u && cfg->max_buffers <= MUYU_CDSP_MOCK_MAX_BUFS)
                             ? cfg->max_buffers : 128u;
    m->vtcm_size_bytes = cfg ? cfg->vtcm_size_bytes : 0u;
    m->cb_reg_base     = (cfg && cfg->cb_reg_base > 0u) ? cfg->cb_reg_base : 0x10u;
    m->invoke_cb       = cfg ? cfg->invoke_cb : NULL;
    m->invoke_cb_ctx   = cfg ? cfg->invoke_cb_ctx : NULL;
    m->next_iova32     = 0x10000000u;

    m->stats.abi_version = MUYU_CDSP_ABI_VERSION;
    if (m->boot_state == MuyuCdspBootReady) {
        m->stats.boot_attempts  = 1u;
        m->stats.boot_successes = 1u;
    }

    m->ops.open          = mock_open;
    m->ops.close         = mock_close;
    m->ops.call          = mock_call;
    m->ops.map_cpu_buf   = mock_map_cpu_buf;
    m->ops.unmap_cpu_buf = mock_unmap_cpu_buf;
    m->ops.user_ctx      = m;
    return m;
}

void muyu_cdsp_mock_destroy(muyu_cdsp_mock_t *mock)
{
    if (!mock) return;
    pthread_mutex_lock(&mock->lock);
    for (uint32_t i = 0u; i < mock->max_buffers; ++i) {
        if (mock->bufs[i].used && mock->bufs[i].owned_backing) {
            free(mock->bufs[i].backing);
        }
    }
    pthread_mutex_unlock(&mock->lock);
    pthread_mutex_destroy(&mock->lock);
    free(mock);
}

const muyu_cdsp_transport_ops_t *muyu_cdsp_mock_transport(muyu_cdsp_mock_t *mock)
{
    return mock ? &mock->ops : NULL;
}

void muyu_cdsp_mock_set_boot_state(muyu_cdsp_mock_t *mock, MuyuCdspBootState state, int32_t last_error)
{
    if (!mock) return;
    pthread_mutex_lock(&mock->lock);
    mock->boot_state = state;
    mock->last_error = last_error;
    if (state == MuyuCdspBootFaulted) {
        mock->stats.fault_count++;
    }
    pthread_mutex_unlock(&mock->lock);
}

void muyu_cdsp_mock_set_status_flags(muyu_cdsp_mock_t *mock, uint32_t flags)
{
    if (!mock) return;
    pthread_mutex_lock(&mock->lock);
    mock->status_flags = flags;
    pthread_mutex_unlock(&mock->lock);
}

void muyu_cdsp_mock_set_vtcm_size(muyu_cdsp_mock_t *mock, uint64_t vtcm_bytes)
{
    if (!mock) return;
    pthread_mutex_lock(&mock->lock);
    mock->vtcm_size_bytes = vtcm_bytes;
    pthread_mutex_unlock(&mock->lock);
}

void muyu_cdsp_mock_set_dsp_attrs(muyu_cdsp_mock_t *mock, const uint32_t *attrs, uint32_t count)
{
    if (!mock) return;
    pthread_mutex_lock(&mock->lock);
    memset(mock->dsp_attrs, 0, sizeof(mock->dsp_attrs));
    if (attrs && count > 0u) {
        const uint32_t n = (count > MUYU_CDSP_DSP_ATTR_MAX) ? MUYU_CDSP_DSP_ATTR_MAX : count;
        memcpy(mock->dsp_attrs, attrs, (size_t)n * sizeof(uint32_t));
        mock->dsp_attr_count       = n;
        mock->has_custom_dsp_attrs = true;
    } else {
        mock->dsp_attr_count       = 0u;
        mock->has_custom_dsp_attrs = false;
    }
    pthread_mutex_unlock(&mock->lock);
}

void muyu_cdsp_mock_inject_next_open_error(muyu_cdsp_mock_t *mock, int32_t abi_status, int32_t dsp_ret)
{
    if (!mock) return;
    pthread_mutex_lock(&mock->lock);
    mock->inject_open_err     = true;
    mock->inject_open_status  = abi_status;
    mock->inject_open_dsp_ret = dsp_ret;
    pthread_mutex_unlock(&mock->lock);
}

void muyu_cdsp_mock_inject_next_invoke_error(muyu_cdsp_mock_t *mock, int32_t abi_status, int32_t dsp_ret)
{
    if (!mock) return;
    pthread_mutex_lock(&mock->lock);
    mock->inject_invoke_err = true;
    mock->inject_abi_status = abi_status;
    mock->inject_dsp_ret    = dsp_ret;
    pthread_mutex_unlock(&mock->lock);
}

void muyu_cdsp_mock_get_status(muyu_cdsp_mock_t *mock, MuyuCdspStatus *out_status)
{
    if (!mock || !out_status) return;
    pthread_mutex_lock(&mock->lock);
    memset(out_status, 0, sizeof(*out_status));
    out_status->abi_version     = MUYU_CDSP_ABI_VERSION;
    out_status->boot_state      = (uint32_t)mock->boot_state;
    out_status->flags           = mock->status_flags;
    out_status->last_error      = mock->last_error;
    out_status->active_contexts = mock->active_contexts;
    out_status->active_buffers  = mock->active_buffers;
    out_status->cb_count        = mock->max_contexts;
    out_status->mapped_bytes    = mock->mapped_bytes;
    out_status->vtcm_size_bytes = mock->vtcm_size_bytes;
    pthread_mutex_unlock(&mock->lock);
}

void muyu_cdsp_mock_get_stats(muyu_cdsp_mock_t *mock, MuyuCdspStats *out_stats)
{
    if (!mock || !out_stats) return;
    pthread_mutex_lock(&mock->lock);
    *out_stats = mock->stats;
    pthread_mutex_unlock(&mock->lock);
}

uint32_t muyu_cdsp_mock_perf_vote_active(muyu_cdsp_mock_t *mock)
{
    if (!mock) return 0u;
    pthread_mutex_lock(&mock->lock);
    uint32_t v = mock->perf_vote_active;
    pthread_mutex_unlock(&mock->lock);
    return v;
}

uint32_t muyu_cdsp_mock_total_opens(muyu_cdsp_mock_t *mock)
{
    if (!mock) return 0u;
    pthread_mutex_lock(&mock->lock);
    uint32_t v = mock->total_opens;
    pthread_mutex_unlock(&mock->lock);
    return v;
}
