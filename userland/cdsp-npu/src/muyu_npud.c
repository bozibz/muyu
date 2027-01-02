/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * muyu_npud.c: Multi-process persistent UserPD multiplexer daemon & Unix
 * socket client for Xiaomi Pad 7 Pro ("muyu", SM8635).
 *
 * Maintains a SINGLE persistent MuyuCdsp UserPD session on ONE dedicated DSP
 * dispatch thread so 60+ concurrent userland processes share CDSP/NPU compute
 * without exhausting compute context bank / UserPD slots.
 */
#include "muyu_npud.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static uint64_t mono_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec;
}

static void disable_sigpipe_fd(int fd)
{
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, (socklen_t)sizeof(one));
#else
    (void)fd;
#endif
}

static int send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0u;
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, flags);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (n == 0) return -EPIPE;
        sent += (size_t)n;
    }
    return 0;
}

static int recv_all(int fd, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0u;
    while (got < len) {
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (n == 0) return -ECONNRESET;
        got += (size_t)n;
    }
    return 0;
}

static int send_frame(int fd, uint16_t cmd, int32_t status,
                      const void *payload, uint32_t payload_len)
{
    muyu_npud_hdr_t hdr;
    hdr.magic       = MUYU_NPUD_MAGIC;
    hdr.version     = MUYU_NPUD_PROTO_VERSION;
    hdr.cmd         = cmd;
    hdr.flags       = 0u;
    hdr.status      = status;
    hdr.payload_len = payload_len;

    int rc = send_all(fd, &hdr, sizeof(hdr));
    if (rc != 0) return rc;
    if (payload_len > 0u && payload) {
        rc = send_all(fd, payload, payload_len);
    }
    return rc;
}

static int recv_frame_hdr(int fd, muyu_npud_hdr_t *out_hdr)
{
    int rc = recv_all(fd, out_hdr, sizeof(*out_hdr));
    if (rc != 0) return rc;
    if (out_hdr->magic != MUYU_NPUD_MAGIC ||
        out_hdr->version != MUYU_NPUD_PROTO_VERSION) {
        return -EPROTO;
    }
    if (out_hdr->payload_len > MUYU_NPUD_MAX_INLINE_BYTES + 4096u) {
        return -EMSGSIZE;
    }
    return 0;
}

/* =========================================================================
 * DSP Worker Thread (single owner of the single persistent UserPD session)
 * ========================================================================= */

typedef enum {
    DSP_JOB_GET_STATUS = 1,
    DSP_JOB_MMAP,
    DSP_JOB_MUNMAP,
    DSP_JOB_INVOKE,
    DSP_JOB_PERF_VOTE,
    DSP_JOB_SHUTDOWN,
} dsp_job_op_t;

struct client_slot;

typedef struct dsp_job {
    dsp_job_op_t              op;
    pthread_mutex_t           mu;
    pthread_cond_t            cv;
    bool                      done;
    int                       rc;

    MuyuCdspStatus           *status_out;
    uint64_t                  mmap_size;
    uint32_t                  mmap_flags;
    uint32_t                  mmap_align;
    muyu_cdsp_buf_t          *buf_inout;
    uint32_t                  handle;
    uint32_t                  sc;
    const muyu_cdsp_arg_t    *args;
    uint32_t                  timeout_ms;
    muyu_cdsp_invoke_result_t *invoke_res;
    struct client_slot       *perf_slot;
    bool                      perf_enable;
    bool                      perf_force_release;
    uint32_t                  perf_level;

    struct dsp_job           *next;
} dsp_job_t;

typedef enum {
    SLOT_FREE = 0,
    SLOT_ACTIVE,
    SLOT_EXITED,
} client_slot_state_t;

typedef struct {
    bool            used;
    muyu_cdsp_buf_t buf;
} client_buf_entry_t;

typedef struct client_slot {
    struct muyu_npud_server *srv;
    client_slot_state_t      state;
    int                      fd;
    pthread_t                thread;
    uint32_t                 slot_idx;
    char                     name[MUYU_NPUD_CLIENT_NAME_MAX];
    bool                     perf_voted;
    client_buf_entry_t       bufs[MUYU_NPUD_MAX_BUFS_PER_CLIENT];
} client_slot_t;

struct muyu_npud_server {
    char                   sock_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    int                    listen_fd;
    int                    stop_pipe[2];
    uint32_t               max_clients;
    uint64_t               start_sec;

    muyu_cdsp_session_t   *sess;
    pthread_t              dsp_thread;
    pthread_mutex_t        job_mu;
    pthread_cond_t         job_cv;
    dsp_job_t             *job_head;
    dsp_job_t             *job_tail;

    pthread_t              accept_thread;
    pthread_mutex_t        state_mu;
    bool                   stop_requested;
    uint32_t               active_clients;
    uint32_t               peak_clients;
    uint32_t               active_bufs;
    uint32_t               perf_vote_refs;
    uint64_t               total_clients_served;
    uint64_t               rejected_clients;
    uint64_t               total_invokes;
    uint64_t               total_invoke_errs;
    uint64_t               userpd_opens;

    client_slot_t         *slots;
};

static int submit_dsp_job(muyu_npud_server_t *srv, dsp_job_t *job)
{
    pthread_mutex_init(&job->mu, NULL);
    pthread_cond_init(&job->cv, NULL);
    job->done = false;
    job->rc   = 0;
    job->next = NULL;

    pthread_mutex_lock(&srv->job_mu);
    if (srv->job_tail) {
        srv->job_tail->next = job;
        srv->job_tail = job;
    } else {
        srv->job_head = job;
        srv->job_tail = job;
    }
    pthread_cond_signal(&srv->job_cv);
    pthread_mutex_unlock(&srv->job_mu);

    pthread_mutex_lock(&job->mu);
    while (!job->done) {
        pthread_cond_wait(&job->cv, &job->mu);
    }
    int rc = job->rc;
    pthread_mutex_unlock(&job->mu);

    pthread_cond_destroy(&job->cv);
    pthread_mutex_destroy(&job->mu);
    return rc;
}

static void *dsp_worker_main(void *arg)
{
    muyu_npud_server_t *srv = (muyu_npud_server_t *)arg;

    for (;;) {
        pthread_mutex_lock(&srv->job_mu);
        while (!srv->job_head) {
            pthread_cond_wait(&srv->job_cv, &srv->job_mu);
        }
        dsp_job_t *job = srv->job_head;
        srv->job_head = job->next;
        if (!srv->job_head) srv->job_tail = NULL;
        pthread_mutex_unlock(&srv->job_mu);

        int rc = 0;
        bool shutdown = false;

        switch (job->op) {
        case DSP_JOB_GET_STATUS:
            rc = muyu_cdsp_get_status(srv->sess, job->status_out);
            break;

        case DSP_JOB_MMAP:
            rc = muyu_cdsp_mmap(srv->sess, job->mmap_size, job->mmap_flags,
                                job->mmap_align, NULL, job->buf_inout);
            break;

        case DSP_JOB_MUNMAP:
            rc = muyu_cdsp_munmap(srv->sess, job->buf_inout);
            break;

        case DSP_JOB_INVOKE:
            rc = muyu_cdsp_invoke(srv->sess, job->handle, job->sc,
                                  job->args, job->timeout_ms, job->invoke_res);
            break;

        case DSP_JOB_PERF_VOTE: {
            /*
             * Execute perf-vote refcount transition and DSP perf_vote RPC
             * strictly sequentially on dsp_thread so a concurrent enable=false
             * can NEVER overtake enable=true, and a failed DSP call cleanly
             * leaves slot->perf_voted and srv->perf_vote_refs rolled back.
             */
            client_slot_t *slot = job->perf_slot;
            bool call_dsp = false;
            bool dsp_enable = false;

            pthread_mutex_lock(&srv->state_mu);
            if (job->perf_enable && !slot->perf_voted) {
                if (srv->perf_vote_refs == 0u) {
                    call_dsp   = true;
                    dsp_enable = true;
                } else {
                    slot->perf_voted = true;
                    srv->perf_vote_refs++;
                }
            } else if (!job->perf_enable && slot->perf_voted) {
                if (srv->perf_vote_refs <= 1u) {
                    call_dsp   = true;
                    dsp_enable = false;
                } else {
                    slot->perf_voted = false;
                    srv->perf_vote_refs--;
                }
            }
            pthread_mutex_unlock(&srv->state_mu);

            if (call_dsp) {
                rc = muyu_cdsp_perf_vote(srv->sess, dsp_enable, job->perf_level);
                pthread_mutex_lock(&srv->state_mu);
                if (dsp_enable) {
                    if (rc == 0) {
                        slot->perf_voted = true;
                        srv->perf_vote_refs++;
                    }
                } else {
                    if (rc == 0 || job->perf_force_release) {
                        slot->perf_voted = false;
                        if (srv->perf_vote_refs > 0u) srv->perf_vote_refs--;
                    }
                }
                pthread_mutex_unlock(&srv->state_mu);
            }
            break;
        }

        case DSP_JOB_SHUTDOWN:
            shutdown = true;
            rc = 0;
            break;
        }

        pthread_mutex_lock(&job->mu);
        job->rc   = rc;
        job->done = true;
        pthread_cond_signal(&job->cv);
        pthread_mutex_unlock(&job->mu);

        if (shutdown) break;
    }

    return NULL;
}

/* =========================================================================
 * Per-client connection handler
 * ========================================================================= */

static client_buf_entry_t *client_find_buf(client_slot_t *slot, uint32_t buf_id)
{
    if (buf_id == 0u) return NULL;
    for (uint32_t i = 0u; i < MUYU_NPUD_MAX_BUFS_PER_CLIENT; ++i) {
        if (slot->bufs[i].used && slot->bufs[i].buf.buf_id == buf_id) {
            return &slot->bufs[i];
        }
    }
    return NULL;
}

static client_buf_entry_t *client_alloc_buf_slot(client_slot_t *slot)
{
    for (uint32_t i = 0u; i < MUYU_NPUD_MAX_BUFS_PER_CLIENT; ++i) {
        if (!slot->bufs[i].used) return &slot->bufs[i];
    }
    return NULL;
}

static int handle_client_perf_vote(client_slot_t *slot, bool enable,
                                   uint32_t nsp_level, bool force_release)
{
    muyu_npud_server_t *srv = slot->srv;
    dsp_job_t job;
    memset(&job, 0, sizeof(job));
    job.op                 = DSP_JOB_PERF_VOTE;
    job.perf_slot          = slot;
    job.perf_enable        = enable;
    job.perf_force_release = force_release;
    job.perf_level         = nsp_level;
    return submit_dsp_job(srv, &job);
}

static void cleanup_client_resources(client_slot_t *slot)
{
    muyu_npud_server_t *srv = slot->srv;

    for (uint32_t i = 0u; i < MUYU_NPUD_MAX_BUFS_PER_CLIENT; ++i) {
        if (!slot->bufs[i].used) continue;
        dsp_job_t job;
        memset(&job, 0, sizeof(job));
        job.op        = DSP_JOB_MUNMAP;
        job.buf_inout = &slot->bufs[i].buf;
        (void)submit_dsp_job(srv, &job);
        slot->bufs[i].used = false;
        pthread_mutex_lock(&srv->state_mu);
        if (srv->active_bufs > 0u) srv->active_bufs--;
        pthread_mutex_unlock(&srv->state_mu);
    }

    pthread_mutex_lock(&srv->state_mu);
    const bool need_perf_release = slot->perf_voted;
    pthread_mutex_unlock(&srv->state_mu);
    if (need_perf_release) {
        (void)handle_client_perf_vote(slot, false, 0u, true);
    }
}

static int handle_invoke_cmd(client_slot_t *slot, const uint8_t *payload, uint32_t payload_len)
{
    muyu_npud_server_t *srv = slot->srv;
    if (payload_len < sizeof(muyu_npud_invoke_req_t)) {
        return send_frame(slot->fd, MUYU_NPUD_CMD_INVOKE, -EINVAL, NULL, 0u);
    }

    muyu_npud_invoke_req_t req;
    memcpy(&req, payload, sizeof(req));
    const uint32_t total = MUYU_RPC_SC_TOTAL(req.sc);
    if (req.n_args != total || req.n_args > MUYU_CDSP_MAX_INVOKE_ARGS) {
        return send_frame(slot->fd, MUYU_NPUD_CMD_INVOKE, -EINVAL, NULL, 0u);
    }

    const size_t descs_bytes = (size_t)req.n_args * sizeof(muyu_npud_invoke_arg_t);
    if (payload_len < sizeof(req) + descs_bytes) {
        return send_frame(slot->fd, MUYU_NPUD_CMD_INVOKE, -EINVAL, NULL, 0u);
    }

    muyu_npud_invoke_arg_t wire_args[MUYU_CDSP_MAX_INVOKE_ARGS];
    if (descs_bytes > 0u) {
        memcpy(wire_args, payload + sizeof(req), descs_bytes);
    }

    size_t in_cursor = sizeof(req) + descs_bytes;
    size_t out_total = 0u;

    for (uint32_t i = 0u; i < req.n_args; ++i) {
        if (wire_args[i].buf_id != 0u) {
            client_buf_entry_t *be = client_find_buf(slot, wire_args[i].buf_id);
            if (!be) {
                return send_frame(slot->fd, MUYU_NPUD_CMD_INVOKE, -EPERM, NULL, 0u);
            }
            if ((uint64_t)wire_args[i].len > be->buf.aligned_size ||
                (uint64_t)wire_args[i].offset > be->buf.aligned_size - (uint64_t)wire_args[i].len) {
                return send_frame(slot->fd, MUYU_NPUD_CMD_INVOKE, -EINVAL, NULL, 0u);
            }
        } else {
            if (wire_args[i].is_inline_in && wire_args[i].is_inline_out) {
                return send_frame(slot->fd, MUYU_NPUD_CMD_INVOKE, -EINVAL, NULL, 0u);
            }
            if (wire_args[i].is_inline_in) {
                if ((size_t)wire_args[i].len > payload_len - in_cursor) {
                    return send_frame(slot->fd, MUYU_NPUD_CMD_INVOKE, -EINVAL, NULL, 0u);
                }
                in_cursor += (size_t)wire_args[i].len;
            }
            if (wire_args[i].is_inline_out) {
                if ((size_t)wire_args[i].len > MUYU_NPUD_MAX_INLINE_BYTES - out_total) {
                    return send_frame(slot->fd, MUYU_NPUD_CMD_INVOKE, -EMSGSIZE, NULL, 0u);
                }
                out_total += (size_t)wire_args[i].len;
            }
        }
    }

    uint8_t *out_blob = NULL;
    if (out_total > 0u) {
        out_blob = (uint8_t *)calloc(1u, out_total);
        if (!out_blob) {
            return send_frame(slot->fd, MUYU_NPUD_CMD_INVOKE, -ENOMEM, NULL, 0u);
        }
    }

    /* Assemble muyu_cdsp_arg_t array */
    muyu_cdsp_arg_t cdsp_args[MUYU_CDSP_MAX_INVOKE_ARGS];
    memset(cdsp_args, 0, sizeof(cdsp_args));

    size_t in_off  = sizeof(req) + descs_bytes;
    size_t out_off = 0u;
    for (uint32_t i = 0u; i < req.n_args; ++i) {
        cdsp_args[i].buf_id = wire_args[i].buf_id;
        cdsp_args[i].offset = wire_args[i].offset;
        cdsp_args[i].len    = wire_args[i].len;
        cdsp_args[i].attr   = wire_args[i].attr;
        if (wire_args[i].buf_id == 0u) {
            if (wire_args[i].is_inline_in) {
                cdsp_args[i].ptr = (void *)(uintptr_t)(payload + in_off);
                in_off += (size_t)wire_args[i].len;
            } else if (wire_args[i].is_inline_out) {
                cdsp_args[i].ptr = out_blob + out_off;
                out_off += (size_t)wire_args[i].len;
            }
        }
    }

    muyu_cdsp_invoke_result_t res;
    memset(&res, 0, sizeof(res));

    dsp_job_t job;
    memset(&job, 0, sizeof(job));
    job.op         = DSP_JOB_INVOKE;
    job.handle     = req.handle;
    job.sc         = req.sc;
    job.args       = cdsp_args;
    job.timeout_ms = req.timeout_ms;
    job.invoke_res = &res;

    int rc = submit_dsp_job(srv, &job);

    pthread_mutex_lock(&srv->state_mu);
    srv->total_invokes++;
    if (rc != 0 || res.status != 0 || res.dsp_ret != 0) {
        srv->total_invoke_errs++;
    }
    pthread_mutex_unlock(&srv->state_mu);

    muyu_npud_invoke_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    resp.status           = res.status;
    resp.dsp_ret          = res.dsp_ret;
    resp.tx_ctx           = res.tx_ctx;
    resp.out_inline_bytes = (rc == 0) ? (uint32_t)out_total : 0u;

    size_t total_resp_len = sizeof(resp) + (size_t)resp.out_inline_bytes;
    uint8_t *resp_buf = (uint8_t *)malloc(total_resp_len);
    if (!resp_buf) {
        free(out_blob);
        return send_frame(slot->fd, MUYU_NPUD_CMD_INVOKE, -ENOMEM, NULL, 0u);
    }
    memcpy(resp_buf, &resp, sizeof(resp));
    if (resp.out_inline_bytes > 0u && out_blob) {
        memcpy(resp_buf + sizeof(resp), out_blob, resp.out_inline_bytes);
    }

    int send_rc = send_frame(slot->fd, MUYU_NPUD_CMD_INVOKE, rc,
                             resp_buf, (uint32_t)total_resp_len);
    free(resp_buf);
    free(out_blob);
    return send_rc;
}

static void *client_thread_main(void *arg)
{
    client_slot_t *slot = (client_slot_t *)arg;
    muyu_npud_server_t *srv = slot->srv;
    int fd = slot->fd;

    for (;;) {
        muyu_npud_hdr_t hdr;
        int rc = recv_frame_hdr(fd, &hdr);
        if (rc != 0) break;

        uint8_t *payload = NULL;
        if (hdr.payload_len > 0u) {
            payload = (uint8_t *)malloc(hdr.payload_len);
            if (!payload) break;
            rc = recv_all(fd, payload, hdr.payload_len);
            if (rc != 0) {
                free(payload);
                break;
            }
        }

        int send_rc = 0;
        switch (hdr.cmd) {
        case MUYU_NPUD_CMD_HELLO: {
            if (payload && hdr.payload_len >= sizeof(muyu_npud_hello_req_t)) {
                muyu_npud_hello_req_t hreq;
                memcpy(&hreq, payload, sizeof(hreq));
                hreq.client_name[MUYU_NPUD_CLIENT_NAME_MAX - 1u] = '\0';
                snprintf(slot->name, sizeof(slot->name), "%s", hreq.client_name);
            }
            MuyuCdspStatus st;
            memset(&st, 0, sizeof(st));
            dsp_job_t job;
            memset(&job, 0, sizeof(job));
            job.op         = DSP_JOB_GET_STATUS;
            job.status_out = &st;
            (void)submit_dsp_job(srv, &job);

            muyu_npud_hello_resp_t hresp;
            memset(&hresp, 0, sizeof(hresp));
            hresp.daemon_pid      = (uint32_t)getpid();
            hresp.abi_version     = MUYU_CDSP_ABI_VERSION;
            hresp.ctx_id          = muyu_cdsp_session_ctx_id(srv->sess);
            hresp.cb_reg          = muyu_cdsp_session_cb_reg(srv->sess);
            hresp.client_id       = muyu_cdsp_session_client_id(srv->sess);
            hresp.max_clients     = srv->max_clients;
            hresp.status_flags    = st.flags;
            hresp.vtcm_size_bytes = st.vtcm_size_bytes;

            pthread_mutex_lock(&srv->state_mu);
            hresp.active_clients = srv->active_clients;
            hresp.active_bufs    = srv->active_bufs;
            pthread_mutex_unlock(&srv->state_mu);

            send_rc = send_frame(fd, MUYU_NPUD_CMD_HELLO, 0, &hresp, sizeof(hresp));
            break;
        }

        case MUYU_NPUD_CMD_GET_STATUS: {
            MuyuCdspStatus st;
            memset(&st, 0, sizeof(st));
            dsp_job_t job;
            memset(&job, 0, sizeof(job));
            job.op         = DSP_JOB_GET_STATUS;
            job.status_out = &st;
            int jrc = submit_dsp_job(srv, &job);
            send_rc = send_frame(fd, MUYU_NPUD_CMD_GET_STATUS, jrc,
                                 (jrc == 0) ? &st : NULL,
                                 (jrc == 0) ? (uint32_t)sizeof(st) : 0u);
            break;
        }

        case MUYU_NPUD_CMD_MMAP: {
            if (!payload || hdr.payload_len != sizeof(muyu_npud_mmap_req_t)) {
                send_rc = send_frame(fd, MUYU_NPUD_CMD_MMAP, -EINVAL, NULL, 0u);
                break;
            }
            muyu_npud_mmap_req_t mreq;
            memcpy(&mreq, payload, sizeof(mreq));
            client_buf_entry_t *be = client_alloc_buf_slot(slot);
            if (!be) {
                send_rc = send_frame(fd, MUYU_NPUD_CMD_MMAP, -ENOMEM, NULL, 0u);
                break;
            }
            muyu_cdsp_buf_t b;
            memset(&b, 0, sizeof(b));
            dsp_job_t job;
            memset(&job, 0, sizeof(job));
            job.op         = DSP_JOB_MMAP;
            job.mmap_size  = mreq.size;
            job.mmap_flags = mreq.flags & ~MUYU_CDSP_MEM_FLAG_IMPORT_USER;
            job.mmap_align = mreq.align;
            job.buf_inout  = &b;
            int jrc = submit_dsp_job(srv, &job);
            if (jrc != 0) {
                send_rc = send_frame(fd, MUYU_NPUD_CMD_MMAP, jrc, NULL, 0u);
            } else {
                be->used = true;
                be->buf  = b;
                pthread_mutex_lock(&srv->state_mu);
                srv->active_bufs++;
                pthread_mutex_unlock(&srv->state_mu);

                muyu_npud_mmap_resp_t mresp;
                memset(&mresp, 0, sizeof(mresp));
                mresp.buf_id       = b.buf_id;
                mresp.cpu_token    = b.cpu_token;
                mresp.aligned_size = b.aligned_size;
                mresp.dsp_iova     = b.dsp_iova;
                send_rc = send_frame(fd, MUYU_NPUD_CMD_MMAP, 0, &mresp, sizeof(mresp));
            }
            break;
        }

        case MUYU_NPUD_CMD_MUNMAP: {
            if (!payload || hdr.payload_len != sizeof(muyu_npud_munmap_req_t)) {
                send_rc = send_frame(fd, MUYU_NPUD_CMD_MUNMAP, -EINVAL, NULL, 0u);
                break;
            }
            muyu_npud_munmap_req_t ureq;
            memcpy(&ureq, payload, sizeof(ureq));
            client_buf_entry_t *be = client_find_buf(slot, ureq.buf_id);
            if (!be) {
                send_rc = send_frame(fd, MUYU_NPUD_CMD_MUNMAP, -EPERM, NULL, 0u);
                break;
            }
            dsp_job_t job;
            memset(&job, 0, sizeof(job));
            job.op        = DSP_JOB_MUNMAP;
            job.buf_inout = &be->buf;
            int jrc = submit_dsp_job(srv, &job);
            be->used = false;
            pthread_mutex_lock(&srv->state_mu);
            if (srv->active_bufs > 0u) srv->active_bufs--;
            pthread_mutex_unlock(&srv->state_mu);
            send_rc = send_frame(fd, MUYU_NPUD_CMD_MUNMAP, jrc, NULL, 0u);
            break;
        }

        case MUYU_NPUD_CMD_INVOKE:
            send_rc = handle_invoke_cmd(slot, payload, hdr.payload_len);
            break;

        case MUYU_NPUD_CMD_PERF_VOTE: {
            if (!payload || hdr.payload_len != sizeof(muyu_npud_perf_req_t)) {
                send_rc = send_frame(fd, MUYU_NPUD_CMD_PERF_VOTE, -EINVAL, NULL, 0u);
                break;
            }
            muyu_npud_perf_req_t preq;
            memcpy(&preq, payload, sizeof(preq));
            int prc = handle_client_perf_vote(slot, preq.enable != 0u, preq.nsp_level, false);
            send_rc = send_frame(fd, MUYU_NPUD_CMD_PERF_VOTE, prc, NULL, 0u);
            break;
        }

        case MUYU_NPUD_CMD_STATS: {
            muyu_npud_stats_t st;
            (void)muyu_npud_server_get_stats(srv, &st);
            send_rc = send_frame(fd, MUYU_NPUD_CMD_STATS, 0, &st, sizeof(st));
            break;
        }

        default:
            send_rc = send_frame(fd, hdr.cmd, -ENOSYS, NULL, 0u);
            break;
        }

        free(payload);
        if (send_rc != 0) break;
    }

    cleanup_client_resources(slot);

    pthread_mutex_lock(&srv->state_mu);
    if (slot->fd >= 0) {
        close(slot->fd);
        slot->fd = -1;
    }
    if (srv->active_clients > 0u) srv->active_clients--;
    slot->state = SLOT_EXITED;
    pthread_mutex_unlock(&srv->state_mu);
    return NULL;
}

/* =========================================================================
 * Accept loop & bounded client slot management
 * ========================================================================= */

static void reap_exited_slots(muyu_npud_server_t *srv)
{
    for (uint32_t i = 0u; i < srv->max_clients; ++i) {
        pthread_t tid;
        bool need_join = false;

        pthread_mutex_lock(&srv->state_mu);
        if (srv->slots[i].state == SLOT_EXITED) {
            tid = srv->slots[i].thread;
            srv->slots[i].state = SLOT_FREE;
            need_join = true;
        }
        pthread_mutex_unlock(&srv->state_mu);

        if (need_join) {
            pthread_join(tid, NULL);
        }
    }
}

static void reject_busy_client(int cfd)
{
    disable_sigpipe_fd(cfd);
    struct pollfd pfd;
    pfd.fd = cfd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (poll(&pfd, 1u, 50) > 0 && (pfd.revents & POLLIN) != 0) {
        muyu_npud_hdr_t hdr;
        if (recv_frame_hdr(cfd, &hdr) == 0 && hdr.payload_len <= 128u) {
            uint8_t drain[128];
            if (hdr.payload_len == 0u || recv_all(cfd, drain, hdr.payload_len) == 0) {
                (void)send_frame(cfd, hdr.cmd, -EBUSY, NULL, 0u);
            }
        }
    }
    close(cfd);
}

static void *accept_loop_main(void *arg)
{
    muyu_npud_server_t *srv = (muyu_npud_server_t *)arg;

    for (;;) {
        reap_exited_slots(srv);

        struct pollfd pfds[2];
        pfds[0].fd      = srv->listen_fd;
        pfds[0].events  = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd      = srv->stop_pipe[0];
        pfds[1].events  = POLLIN;
        pfds[1].revents = 0;

        int prc = poll(pfds, 2u, 100);
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if ((pfds[1].revents & POLLIN) != 0) {
            break;
        }
        if ((pfds[0].revents & POLLIN) == 0) {
            continue;
        }

        int cfd = accept(srv->listen_fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            break;
        }

        reap_exited_slots(srv);

        pthread_mutex_lock(&srv->state_mu);
        if (srv->stop_requested) {
            pthread_mutex_unlock(&srv->state_mu);
            close(cfd);
            break;
        }
        client_slot_t *chosen = NULL;
        for (uint32_t i = 0u; i < srv->max_clients; ++i) {
            if (srv->slots[i].state == SLOT_FREE) {
                chosen = &srv->slots[i];
                break;
            }
        }
        if (!chosen) {
            srv->rejected_clients++;
            pthread_mutex_unlock(&srv->state_mu);
            reject_busy_client(cfd);
            continue;
        }

        disable_sigpipe_fd(cfd);
        chosen->srv        = srv;
        chosen->state      = SLOT_ACTIVE;
        chosen->fd         = cfd;
        chosen->perf_voted = false;
        snprintf(chosen->name, sizeof(chosen->name), "client-%u", chosen->slot_idx);
        memset(chosen->bufs, 0, sizeof(chosen->bufs));

        srv->active_clients++;
        srv->total_clients_served++;
        if (srv->active_clients > srv->peak_clients) {
            srv->peak_clients = srv->active_clients;
        }

        int trc = pthread_create(&chosen->thread, NULL, client_thread_main, chosen);
        if (trc != 0) {
            chosen->state = SLOT_FREE;
            chosen->fd    = -1;
            srv->active_clients--;
            srv->rejected_clients++;
            pthread_mutex_unlock(&srv->state_mu);
            close(cfd);
            continue;
        }
        pthread_mutex_unlock(&srv->state_mu);
    }

    return NULL;
}

/* =========================================================================
 * Daemon server public API
 * ========================================================================= */

int muyu_npud_start(const muyu_npud_config_t *cfg, muyu_npud_server_t **out_srv)
{
    if (!cfg || !out_srv) return -EINVAL;
    *out_srv = NULL;

    const char *path = (cfg->sock_path && cfg->sock_path[0])
                           ? cfg->sock_path
                           : MUYU_NPUD_DEFAULT_SOCK_PATH;
    if (strlen(path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        return -ENAMETOOLONG;
    }

    uint32_t max_cli = cfg->max_clients ? cfg->max_clients : MUYU_NPUD_DEFAULT_MAX_CLIENTS;
    if (max_cli > MUYU_NPUD_MAX_CLIENTS_CAP) max_cli = MUYU_NPUD_MAX_CLIENTS_CAP;

    muyu_npud_server_t *srv = (muyu_npud_server_t *)calloc(1u, sizeof(*srv));
    if (!srv) return -ENOMEM;

    snprintf(srv->sock_path, sizeof(srv->sock_path), "%s", path);
    srv->listen_fd    = -1;
    srv->stop_pipe[0] = -1;
    srv->stop_pipe[1] = -1;
    srv->max_clients  = max_cli;
    srv->start_sec    = mono_sec();

    srv->slots = (client_slot_t *)calloc(max_cli, sizeof(client_slot_t));
    if (!srv->slots) {
        free(srv);
        return -ENOMEM;
    }
    for (uint32_t i = 0u; i < max_cli; ++i) {
        srv->slots[i].fd       = -1;
        srv->slots[i].slot_idx = i;
        srv->slots[i].state    = SLOT_FREE;
    }

    if (pthread_mutex_init(&srv->job_mu, NULL) != 0) {
        free(srv->slots);
        free(srv);
        return -ENOMEM;
    }
    if (pthread_cond_init(&srv->job_cv, NULL) != 0) {
        pthread_mutex_destroy(&srv->job_mu);
        free(srv->slots);
        free(srv);
        return -ENOMEM;
    }
    if (pthread_mutex_init(&srv->state_mu, NULL) != 0) {
        pthread_cond_destroy(&srv->job_cv);
        pthread_mutex_destroy(&srv->job_mu);
        free(srv->slots);
        free(srv);
        return -ENOMEM;
    }

    if (pipe(srv->stop_pipe) != 0) {
        int err = -errno;
        pthread_mutex_destroy(&srv->state_mu);
        pthread_cond_destroy(&srv->job_cv);
        pthread_mutex_destroy(&srv->job_mu);
        free(srv->slots);
        free(srv);
        return err;
    }

    /* Open the ONE persistent CDSP session shared across all clients */
    int rc = muyu_cdsp_open(&cfg->session_cfg, &srv->sess);
    if (rc != 0) {
        goto fail_pipe;
    }
    srv->userpd_opens = 1u;

    /* Create Unix domain listening socket */
    srv->listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv->listen_fd < 0) {
        rc = -errno;
        goto fail_sess;
    }

    (void)unlink(srv->sock_path);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", srv->sock_path);

    if (bind(srv->listen_fd, (struct sockaddr *)&addr, (socklen_t)sizeof(addr)) != 0) {
        rc = -errno;
        goto fail_sock;
    }
    mode_t mode = cfg->sock_mode ? (mode_t)cfg->sock_mode : (mode_t)0660;
    (void)chmod(srv->sock_path, mode);

    if (listen(srv->listen_fd, (int)max_cli) != 0) {
        rc = -errno;
        goto fail_bind;
    }

    if (pthread_create(&srv->dsp_thread, NULL, dsp_worker_main, srv) != 0) {
        rc = -ENOMEM;
        goto fail_bind;
    }

    if (pthread_create(&srv->accept_thread, NULL, accept_loop_main, srv) != 0) {
        dsp_job_t stop_job;
        memset(&stop_job, 0, sizeof(stop_job));
        stop_job.op = DSP_JOB_SHUTDOWN;
        (void)submit_dsp_job(srv, &stop_job);
        pthread_join(srv->dsp_thread, NULL);
        rc = -ENOMEM;
        goto fail_bind;
    }

    *out_srv = srv;
    return 0;

fail_bind:
    (void)unlink(srv->sock_path);
fail_sock:
    close(srv->listen_fd);
fail_sess:
    muyu_cdsp_close(srv->sess);
fail_pipe:
    close(srv->stop_pipe[0]);
    close(srv->stop_pipe[1]);
    pthread_mutex_destroy(&srv->state_mu);
    pthread_cond_destroy(&srv->job_cv);
    pthread_mutex_destroy(&srv->job_mu);
    free(srv->slots);
    free(srv);
    return rc;
}

void muyu_npud_stop(muyu_npud_server_t *srv)
{
    if (!srv) return;

    pthread_mutex_lock(&srv->state_mu);
    srv->stop_requested = true;
    pthread_mutex_unlock(&srv->state_mu);

    uint8_t wake = 1u;
    (void)write(srv->stop_pipe[1], &wake, sizeof(wake));

    /* 1. Stop accepting new clients */
    pthread_join(srv->accept_thread, NULL);

    /* 2. Wake any active client threads and join every active/exited slot */
    pthread_mutex_lock(&srv->state_mu);
    for (uint32_t i = 0u; i < srv->max_clients; ++i) {
        if (srv->slots[i].state == SLOT_ACTIVE && srv->slots[i].fd >= 0) {
            (void)shutdown(srv->slots[i].fd, SHUT_RDWR);
        }
    }
    pthread_mutex_unlock(&srv->state_mu);

    for (uint32_t i = 0u; i < srv->max_clients; ++i) {
        pthread_t tid;
        bool need_join = false;
        pthread_mutex_lock(&srv->state_mu);
        if (srv->slots[i].state != SLOT_FREE) {
            tid = srv->slots[i].thread;
            srv->slots[i].state = SLOT_FREE;
            need_join = true;
        }
        pthread_mutex_unlock(&srv->state_mu);
        if (need_join) {
            pthread_join(tid, NULL);
        }
    }

    /* 3. Drain and stop the single DSP dispatch thread */
    dsp_job_t stop_job;
    memset(&stop_job, 0, sizeof(stop_job));
    stop_job.op = DSP_JOB_SHUTDOWN;
    (void)submit_dsp_job(srv, &stop_job);
    pthread_join(srv->dsp_thread, NULL);

    /* 4. Close the single persistent UserPD session & OS resources */
    muyu_cdsp_close(srv->sess);
    srv->sess = NULL;

    if (srv->listen_fd >= 0) close(srv->listen_fd);
    (void)unlink(srv->sock_path);
    if (srv->stop_pipe[0] >= 0) close(srv->stop_pipe[0]);
    if (srv->stop_pipe[1] >= 0) close(srv->stop_pipe[1]);

    pthread_mutex_destroy(&srv->state_mu);
    pthread_cond_destroy(&srv->job_cv);
    pthread_mutex_destroy(&srv->job_mu);
    free(srv->slots);
    free(srv);
}

int muyu_npud_server_get_stats(muyu_npud_server_t *srv, muyu_npud_stats_t *out_stats)
{
    if (!srv || !out_stats) return -EINVAL;
    memset(out_stats, 0, sizeof(*out_stats));

    pthread_mutex_lock(&srv->state_mu);
    out_stats->daemon_pid           = (uint32_t)getpid();
    out_stats->max_clients          = srv->max_clients;
    out_stats->active_clients       = srv->active_clients;
    out_stats->peak_clients         = srv->peak_clients;
    out_stats->active_bufs          = srv->active_bufs;
    out_stats->perf_vote_refs       = srv->perf_vote_refs;
    out_stats->total_clients_served = srv->total_clients_served;
    out_stats->rejected_clients     = srv->rejected_clients;
    out_stats->total_invokes        = srv->total_invokes;
    out_stats->total_invoke_errs    = srv->total_invoke_errs;
    out_stats->userpd_opens         = srv->userpd_opens;
    uint64_t now = mono_sec();
    out_stats->uptime_sec = (now >= srv->start_sec) ? (now - srv->start_sec) : 0u;
    pthread_mutex_unlock(&srv->state_mu);
    return 0;
}

/* =========================================================================
 * Client Unix socket API
 * ========================================================================= */

struct muyu_npud_client {
    int             fd;
    pthread_mutex_t lock;
};

int muyu_npud_client_connect(const char *sock_path, const char *client_name,
                             muyu_npud_client_t **out_cli,
                             muyu_npud_hello_resp_t *out_hello)
{
    if (!out_cli) return -EINVAL;
    *out_cli = NULL;

    const char *path = (sock_path && sock_path[0]) ? sock_path : MUYU_NPUD_DEFAULT_SOCK_PATH;
    if (strlen(path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        return -ENAMETOOLONG;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    disable_sigpipe_fd(fd);

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

    if (connect(fd, (struct sockaddr *)&addr, (socklen_t)sizeof(addr)) != 0) {
        int err = -errno;
        close(fd);
        return err;
    }

    muyu_npud_hello_req_t hreq;
    memset(&hreq, 0, sizeof(hreq));
    hreq.client_pid = (uint32_t)getpid();
    snprintf(hreq.client_name, sizeof(hreq.client_name), "%s",
             (client_name && client_name[0]) ? client_name : "muyu-client");

    int rc = send_frame(fd, MUYU_NPUD_CMD_HELLO, 0, &hreq, sizeof(hreq));
    if (rc != 0) {
        close(fd);
        return rc;
    }

    muyu_npud_hdr_t hdr;
    rc = recv_frame_hdr(fd, &hdr);
    if (rc != 0) {
        close(fd);
        return rc;
    }
    if (hdr.status != 0) {
        close(fd);
        return hdr.status;
    }
    if (hdr.payload_len != sizeof(muyu_npud_hello_resp_t)) {
        close(fd);
        return -EPROTO;
    }

    muyu_npud_hello_resp_t hresp;
    rc = recv_all(fd, &hresp, sizeof(hresp));
    if (rc != 0) {
        close(fd);
        return rc;
    }

    muyu_npud_client_t *cli = (muyu_npud_client_t *)calloc(1u, sizeof(*cli));
    if (!cli) {
        close(fd);
        return -ENOMEM;
    }
    cli->fd = fd;
    if (pthread_mutex_init(&cli->lock, NULL) != 0) {
        close(fd);
        free(cli);
        return -ENOMEM;
    }

    if (out_hello) *out_hello = hresp;
    *out_cli = cli;
    return 0;
}

void muyu_npud_client_close(muyu_npud_client_t *cli)
{
    if (!cli) return;
    pthread_mutex_lock(&cli->lock);
    if (cli->fd >= 0) {
        close(cli->fd);
        cli->fd = -1;
    }
    pthread_mutex_unlock(&cli->lock);
    pthread_mutex_destroy(&cli->lock);
    free(cli);
}

static int client_rpc_fixed(muyu_npud_client_t *cli, uint16_t cmd,
                            const void *req, uint32_t req_len,
                            void *resp, uint32_t resp_len)
{
    if (!cli) return -EINVAL;
    pthread_mutex_lock(&cli->lock);
    int rc = send_frame(cli->fd, cmd, 0, req, req_len);
    if (rc != 0) {
        pthread_mutex_unlock(&cli->lock);
        return rc;
    }
    muyu_npud_hdr_t hdr;
    rc = recv_frame_hdr(cli->fd, &hdr);
    if (rc != 0) {
        pthread_mutex_unlock(&cli->lock);
        return rc;
    }
    if (hdr.cmd != cmd) {
        pthread_mutex_unlock(&cli->lock);
        return -EPROTO;
    }
    if (hdr.status != 0) {
        if (hdr.payload_len > 0u) {
            uint8_t *discard = (uint8_t *)malloc(hdr.payload_len);
            if (discard) {
                (void)recv_all(cli->fd, discard, hdr.payload_len);
                free(discard);
            }
        }
        pthread_mutex_unlock(&cli->lock);
        return hdr.status;
    }
    if (hdr.payload_len != resp_len) {
        pthread_mutex_unlock(&cli->lock);
        return -EPROTO;
    }
    if (resp_len > 0u && resp) {
        rc = recv_all(cli->fd, resp, resp_len);
    }
    pthread_mutex_unlock(&cli->lock);
    return rc;
}

int muyu_npud_client_get_status(muyu_npud_client_t *cli, MuyuCdspStatus *out_status)
{
    if (!out_status) return -EINVAL;
    return client_rpc_fixed(cli, MUYU_NPUD_CMD_GET_STATUS, NULL, 0u,
                            out_status, (uint32_t)sizeof(*out_status));
}

int muyu_npud_client_mmap(muyu_npud_client_t *cli, uint64_t size, uint32_t flags,
                          uint32_t align, muyu_npud_mmap_resp_t *out_buf)
{
    if (!out_buf || size == 0u) return -EINVAL;
    muyu_npud_mmap_req_t req;
    req.size  = size;
    req.flags = flags;
    req.align = align;
    return client_rpc_fixed(cli, MUYU_NPUD_CMD_MMAP, &req, (uint32_t)sizeof(req),
                            out_buf, (uint32_t)sizeof(*out_buf));
}

int muyu_npud_client_munmap(muyu_npud_client_t *cli, uint32_t buf_id)
{
    muyu_npud_munmap_req_t req;
    req.buf_id   = buf_id;
    req.reserved = 0u;
    return client_rpc_fixed(cli, MUYU_NPUD_CMD_MUNMAP, &req, (uint32_t)sizeof(req),
                            NULL, 0u);
}

int muyu_npud_client_perf_vote(muyu_npud_client_t *cli, bool enable, uint32_t nsp_level)
{
    muyu_npud_perf_req_t req;
    req.enable    = enable ? 1u : 0u;
    req.nsp_level = nsp_level;
    return client_rpc_fixed(cli, MUYU_NPUD_CMD_PERF_VOTE, &req, (uint32_t)sizeof(req),
                            NULL, 0u);
}

int muyu_npud_client_get_stats(muyu_npud_client_t *cli, muyu_npud_stats_t *out_stats)
{
    if (!out_stats) return -EINVAL;
    return client_rpc_fixed(cli, MUYU_NPUD_CMD_STATS, NULL, 0u,
                            out_stats, (uint32_t)sizeof(*out_stats));
}

int muyu_npud_client_invoke(muyu_npud_client_t *cli, uint32_t handle, uint32_t sc,
                            const muyu_cdsp_arg_t *args, uint32_t timeout_ms,
                            muyu_cdsp_invoke_result_t *out_res)
{
    if (!cli) return -EINVAL;
    const uint32_t n_in  = MUYU_RPC_SC_INBUFS(sc);
    const uint32_t n_out = MUYU_RPC_SC_OUTBUFS(sc);
    const uint32_t total = MUYU_RPC_SC_TOTAL(sc);
    if (total > MUYU_CDSP_MAX_INVOKE_ARGS) return -EINVAL;
    if (total > 0u && !args) return -EINVAL;

    muyu_npud_invoke_req_t req;
    req.handle     = handle;
    req.sc         = sc;
    req.timeout_ms = timeout_ms;
    req.n_args     = total;

    muyu_npud_invoke_arg_t wire_args[MUYU_CDSP_MAX_INVOKE_ARGS];
    memset(wire_args, 0, sizeof(wire_args));

    size_t in_inline_total  = 0u;
    size_t out_inline_total = 0u;

    for (uint32_t i = 0u; i < total; ++i) {
        if (args[i].len > UINT32_MAX) return -EINVAL;
        wire_args[i].buf_id = args[i].buf_id;
        wire_args[i].offset = args[i].offset;
        wire_args[i].len    = (uint32_t)args[i].len;
        wire_args[i].attr   = args[i].attr;
        if (args[i].buf_id == 0u) {
            if (i < n_in) {
                if (args[i].len > 0u && !args[i].ptr) return -EINVAL;
                if (args[i].len > MUYU_NPUD_MAX_INLINE_BYTES - in_inline_total) return -EMSGSIZE;
                wire_args[i].is_inline_in = 1u;
                in_inline_total += (size_t)args[i].len;
            } else if (i < n_in + n_out) {
                if (args[i].len > 0u && !args[i].ptr) return -EINVAL;
                if (args[i].len > MUYU_NPUD_MAX_INLINE_BYTES - out_inline_total) return -EMSGSIZE;
                wire_args[i].is_inline_out = 1u;
                out_inline_total += (size_t)args[i].len;
            }
        }
    }

    const size_t descs_len = (size_t)total * sizeof(muyu_npud_invoke_arg_t);
    const size_t payload_len = sizeof(req) + descs_len + in_inline_total;
    uint8_t *payload = (uint8_t *)malloc(payload_len);
    if (!payload) return -ENOMEM;

    memcpy(payload, &req, sizeof(req));
    if (descs_len > 0u) memcpy(payload + sizeof(req), wire_args, descs_len);
    size_t cursor = sizeof(req) + descs_len;
    for (uint32_t i = 0u; i < total; ++i) {
        if (wire_args[i].is_inline_in && wire_args[i].len > 0u) {
            memcpy(payload + cursor, args[i].ptr, wire_args[i].len);
            cursor += wire_args[i].len;
        }
    }

    pthread_mutex_lock(&cli->lock);
    int rc = send_frame(cli->fd, MUYU_NPUD_CMD_INVOKE, 0, payload, (uint32_t)payload_len);
    free(payload);
    if (rc != 0) {
        pthread_mutex_unlock(&cli->lock);
        return rc;
    }

    muyu_npud_hdr_t hdr;
    rc = recv_frame_hdr(cli->fd, &hdr);
    if (rc != 0) {
        pthread_mutex_unlock(&cli->lock);
        return rc;
    }
    if (hdr.cmd != MUYU_NPUD_CMD_INVOKE) {
        pthread_mutex_unlock(&cli->lock);
        return -EPROTO;
    }

    uint8_t *rbuf = NULL;
    if (hdr.payload_len > 0u) {
        rbuf = (uint8_t *)malloc(hdr.payload_len);
        if (!rbuf) {
            pthread_mutex_unlock(&cli->lock);
            return -ENOMEM;
        }
        rc = recv_all(cli->fd, rbuf, hdr.payload_len);
        if (rc != 0) {
            free(rbuf);
            pthread_mutex_unlock(&cli->lock);
            return rc;
        }
    }
    pthread_mutex_unlock(&cli->lock);

    if (hdr.status != 0) {
        if (out_res && rbuf && hdr.payload_len >= sizeof(muyu_npud_invoke_resp_t)) {
            muyu_npud_invoke_resp_t err_resp;
            memcpy(&err_resp, rbuf, sizeof(err_resp));
            out_res->status  = err_resp.status;
            out_res->dsp_ret = err_resp.dsp_ret;
            out_res->tx_ctx  = err_resp.tx_ctx;
        }
        free(rbuf);
        return hdr.status;
    }
    if (!rbuf || hdr.payload_len < sizeof(muyu_npud_invoke_resp_t)) {
        free(rbuf);
        return -EPROTO;
    }

    muyu_npud_invoke_resp_t resp;
    memcpy(&resp, rbuf, sizeof(resp));
    if (resp.out_inline_bytes != out_inline_total ||
        hdr.payload_len != sizeof(resp) + (size_t)resp.out_inline_bytes) {
        free(rbuf);
        return -EPROTO;
    }

    size_t out_cursor = sizeof(resp);
    for (uint32_t i = 0u; i < total; ++i) {
        if (wire_args[i].is_inline_out && wire_args[i].len > 0u) {
            memcpy(args[i].ptr, rbuf + out_cursor, wire_args[i].len);
            out_cursor += wire_args[i].len;
        }
    }
    if (out_res) {
        out_res->status  = resp.status;
        out_res->dsp_ret = resp.dsp_ret;
        out_res->tx_ctx  = resp.tx_ctx;
    }
    free(rbuf);
    return 0;
}

#ifdef MUYU_NPUD_MAIN
static volatile sig_atomic_t g_npud_sig_stop = 0;

static void npud_sig_handler(int sig)
{
    (void)sig;
    g_npud_sig_stop = 1;
}

static void npud_usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s [options] [socket_path]\n"
            "Options:\n"
            "  --socket <path>       Unix domain socket path (default: %s)\n"
            "  --shell <path>        Unsigned Compute PD shell path override\n"
            "  --max-clients <N>     Maximum concurrent clients (default: %u, cap: %u)\n"
            "  --root-pd             Attach to static RootPD instead of unsigned UserPD\n"
            "  --help                Show this help\n",
            prog, MUYU_NPUD_DEFAULT_SOCK_PATH,
            MUYU_NPUD_DEFAULT_MAX_CLIENTS, MUYU_NPUD_MAX_CLIENTS_CAP);
}

int main(int argc, char **argv)
{
    muyu_npud_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.sock_path               = MUYU_NPUD_DEFAULT_SOCK_PATH;
    cfg.max_clients             = MUYU_NPUD_DEFAULT_MAX_CLIENTS;
    cfg.sock_mode               = 0660u;
    cfg.session_cfg.pd_mode     = MuyuCdspPdUser;
    cfg.session_cfg.unsigned_pd = true;
    snprintf(cfg.session_cfg.comm, sizeof(cfg.session_cfg.comm), "muyu-npud");

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            npud_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            cfg.sock_path = argv[++i];
        } else if (strcmp(argv[i], "--shell") == 0 && i + 1 < argc) {
            cfg.session_cfg.shell_path = argv[++i];
        } else if (strcmp(argv[i], "--max-clients") == 0 && i + 1 < argc) {
            unsigned long v = strtoul(argv[++i], NULL, 10);
            if (v > 0ul && v <= MUYU_NPUD_MAX_CLIENTS_CAP) {
                cfg.max_clients = (uint32_t)v;
            }
        } else if (strcmp(argv[i], "--root-pd") == 0) {
            cfg.session_cfg.pd_mode     = MuyuCdspPdRoot;
            cfg.session_cfg.unsigned_pd = false;
        } else if (argv[i][0] != '-') {
            cfg.sock_path = argv[i];
        } else {
            fprintf(stderr, "muyu-npud: unknown argument: %s\n", argv[i]);
            npud_usage(argv[0]);
            return 1;
        }
    }

    signal(SIGINT, npud_sig_handler);
    signal(SIGTERM, npud_sig_handler);
    signal(SIGPIPE, SIG_IGN);

    muyu_npud_server_t *srv = NULL;
    int rc = muyu_npud_start(&cfg, &srv);
    if (rc != 0) {
        /*
         * On default boots (muyu-cdsp=0) or when MuyuCdsp is not loaded,
         * exit 0 cleanly so launchd (KeepAlive SuccessfulExit=false) does
         * not respawn-loop.
         */
        if (rc == -ENODEV) {
            fprintf(stderr, "muyu-npud: CDSP disabled or unconfigured (muyu-cdsp=0, rc=%d); exiting cleanly\n", rc);
            return 0;
        }
        if (rc == -ENOENT) {
            fprintf(stderr, "muyu-npud: MuyuCdsp service or unsigned shell not found (rc=%d); exiting cleanly\n", rc);
            return 0;
        }
        if (rc == -ENOEXEC) {
            fprintf(stderr, "muyu-npud: unsigned shell file is not a valid ELF image (rc=%d)\n", rc);
            return 1;
        }
        fprintf(stderr, "muyu-npud: start failed (rc=%d: %s)\n", rc, strerror(-rc));
        return 1;
    }

    fprintf(stderr, "muyu-npud: listening on %s (max_clients=%u, pd=%s, ctx_id=%u, cb_reg=0x%x, client_id=%d)\n",
            cfg.sock_path, cfg.max_clients,
            (cfg.session_cfg.pd_mode == MuyuCdspPdUser) ? "user-unsigned" : "root",
            muyu_cdsp_session_ctx_id(srv->sess),
            muyu_cdsp_session_cb_reg(srv->sess),
            muyu_cdsp_session_client_id(srv->sess));

    while (!g_npud_sig_stop) {
        struct timespec ts = { 0, 200000000L };
        nanosleep(&ts, NULL);
    }

    muyu_npud_stop(srv);
    return 0;
}
#endif
