/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * muyu_npud.h: Multi-process persistent UserPD multiplexer daemon & client
 * protocol for Xiaomi Pad 7 Pro ("muyu", SM8635).
 *
 * Holds ONE persistent CDSP UserPD session on a single dedicated DSP worker
 * thread and multiplexes arbitrary macOS processes over a Unix domain socket
 * (/var/run/muyu-npud.sock by default) with bounded client slots, per-client
 * buffer ownership isolation, reference-counted NSP perf votes, and automatic
 * cleanup on client disconnect or daemon shutdown.
 */
#ifndef MUYU_NPUD_H
#define MUYU_NPUD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "MuyuCdspAbi.h"
#include "muyu_cdsprpc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MUYU_NPUD_DEFAULT_SOCK_PATH   "/var/run/muyu-npud.sock"
#define MUYU_NPUD_MAGIC               0x4D594E44u /* "MYND" */
#define MUYU_NPUD_PROTO_VERSION       1u
#define MUYU_NPUD_DEFAULT_MAX_CLIENTS 128u
#define MUYU_NPUD_MAX_CLIENTS_CAP     256u
#define MUYU_NPUD_MAX_BUFS_PER_CLIENT 64u
#define MUYU_NPUD_MAX_INLINE_BYTES    (1024u * 1024u)
#define MUYU_NPUD_CLIENT_NAME_MAX     32u

/* Wire command IDs */
typedef enum {
    MUYU_NPUD_CMD_HELLO      = 1u,
    MUYU_NPUD_CMD_GET_STATUS = 2u,
    MUYU_NPUD_CMD_MMAP       = 3u,
    MUYU_NPUD_CMD_MUNMAP     = 4u,
    MUYU_NPUD_CMD_INVOKE     = 5u,
    MUYU_NPUD_CMD_PERF_VOTE  = 6u,
    MUYU_NPUD_CMD_STATS      = 7u,
} MuyuNpudCmd;

/* Fixed-size wire frame header (20 bytes) */
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t cmd;
    uint32_t flags;
    int32_t  status;
    uint32_t payload_len;
} muyu_npud_hdr_t;

typedef struct {
    uint32_t client_pid;
    uint32_t reserved;
    char     client_name[MUYU_NPUD_CLIENT_NAME_MAX];
} muyu_npud_hello_req_t;

typedef struct {
    uint32_t daemon_pid;
    uint32_t abi_version;
    uint32_t ctx_id;
    uint32_t cb_reg;
    int32_t  client_id;
    uint32_t active_clients;
    uint32_t max_clients;
    uint32_t active_bufs;
    uint32_t status_flags;
    uint32_t reserved;
    uint64_t vtcm_size_bytes; /* 待对照 muyu 实时 FDT/厂商模块核实 */
} muyu_npud_hello_resp_t;

typedef struct {
    uint64_t size;
    uint32_t flags;
    uint32_t align;
} muyu_npud_mmap_req_t;

typedef struct {
    uint32_t buf_id;
    uint32_t cpu_token;
    uint64_t aligned_size;
    uint64_t dsp_iova;
} muyu_npud_mmap_resp_t;

typedef struct {
    uint32_t buf_id;
    uint32_t reserved;
} muyu_npud_munmap_req_t;

typedef struct {
    uint32_t enable;
    uint32_t nsp_level;
} muyu_npud_perf_req_t;

typedef struct {
    uint32_t handle;
    uint32_t sc;
    uint32_t timeout_ms;
    uint32_t n_args;
} muyu_npud_invoke_req_t;

typedef struct {
    uint32_t buf_id;
    uint32_t offset;
    uint32_t len;
    uint16_t is_inline_in;
    uint16_t is_inline_out;
    uint32_t attr;
} muyu_npud_invoke_arg_t;

typedef struct {
    int32_t  status;
    int32_t  dsp_ret;
    uint64_t tx_ctx;
    uint32_t out_inline_bytes;
    uint32_t reserved;
} muyu_npud_invoke_resp_t;

typedef struct {
    uint32_t daemon_pid;
    uint32_t max_clients;
    uint32_t active_clients;
    uint32_t peak_clients;
    uint32_t active_bufs;
    uint32_t perf_vote_refs;
    uint64_t total_clients_served;
    uint64_t rejected_clients;
    uint64_t total_invokes;
    uint64_t total_invoke_errs;
    uint64_t userpd_opens;
    uint64_t uptime_sec;
} muyu_npud_stats_t;

MUYU_CDSP_STATIC_ASSERT(sizeof(muyu_npud_hdr_t)         == 20u, "muyu_npud_hdr_t size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(muyu_npud_hello_req_t)   == 40u, "muyu_npud_hello_req_t size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(muyu_npud_hello_resp_t)  == 48u, "muyu_npud_hello_resp_t size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(muyu_npud_mmap_req_t)    == 16u, "muyu_npud_mmap_req_t size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(muyu_npud_mmap_resp_t)   == 24u, "muyu_npud_mmap_resp_t size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(muyu_npud_munmap_req_t)  == 8u,  "muyu_npud_munmap_req_t size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(muyu_npud_perf_req_t)    == 8u,  "muyu_npud_perf_req_t size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(muyu_npud_invoke_req_t)  == 16u, "muyu_npud_invoke_req_t size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(muyu_npud_invoke_arg_t)  == 20u, "muyu_npud_invoke_arg_t size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(muyu_npud_invoke_resp_t) == 24u, "muyu_npud_invoke_resp_t size mismatch");
MUYU_CDSP_STATIC_ASSERT(sizeof(muyu_npud_stats_t)       == 72u, "muyu_npud_stats_t size mismatch");

/* Daemon configuration */
typedef struct {
    const char                 *sock_path;   /* NULL -> MUYU_NPUD_DEFAULT_SOCK_PATH */
    uint32_t                    max_clients; /* 0 -> MUYU_NPUD_DEFAULT_MAX_CLIENTS */
    uint32_t                    sock_mode;   /* 0 -> 0660 */
    muyu_cdsp_session_config_t  session_cfg; /* backing single persistent UserPD config */
} muyu_npud_config_t;

typedef struct muyu_npud_server muyu_npud_server_t;
typedef struct muyu_npud_client muyu_npud_client_t;

/* Daemon server lifecycle */
int  muyu_npud_start(const muyu_npud_config_t *cfg, muyu_npud_server_t **out_srv);
void muyu_npud_stop(muyu_npud_server_t *srv);
int  muyu_npud_server_get_stats(muyu_npud_server_t *srv, muyu_npud_stats_t *out_stats);

/* Client socket API */
int  muyu_npud_client_connect(const char *sock_path, const char *client_name,
                              muyu_npud_client_t **out_cli,
                              muyu_npud_hello_resp_t *out_hello);
void muyu_npud_client_close(muyu_npud_client_t *cli);
int  muyu_npud_client_get_status(muyu_npud_client_t *cli, MuyuCdspStatus *out_status);
int  muyu_npud_client_mmap(muyu_npud_client_t *cli, uint64_t size, uint32_t flags,
                           uint32_t align, muyu_npud_mmap_resp_t *out_buf);
int  muyu_npud_client_munmap(muyu_npud_client_t *cli, uint32_t buf_id);
int  muyu_npud_client_invoke(muyu_npud_client_t *cli, uint32_t handle, uint32_t sc,
                             const muyu_cdsp_arg_t *args, uint32_t timeout_ms,
                             muyu_cdsp_invoke_result_t *out_res);
int  muyu_npud_client_perf_vote(muyu_npud_client_t *cli, bool enable, uint32_t nsp_level);
int  muyu_npud_client_get_stats(muyu_npud_client_t *cli, muyu_npud_stats_t *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* MUYU_NPUD_H */
