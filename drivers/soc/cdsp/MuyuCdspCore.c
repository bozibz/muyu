/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MuyuCdspCore.c: Pure-C11 FastRPC SMQ v2 invoke/context/buffer state machine
 * and fail-closed boot FSM for SM8635 ("muyu") CDSP/NPU.
 */
#include "MuyuCdspCore.h"

#include <string.h>

static inline uint32_t rd32_le(const uint8_t *p)
{
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static inline uint64_t rd64_le(const uint8_t *p)
{
    return (uint64_t)rd32_le(p) | ((uint64_t)rd32_le(p + 4u) << 32);
}

static inline void wr32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void wr64_le(uint8_t *p, uint64_t v)
{
    wr32_le(p, (uint32_t)(v & 0xFFFFFFFFu));
    wr32_le(p + 4u, (uint32_t)(v >> 32));
}

static inline uint32_t align_up32_checked(uint32_t v, uint32_t align)
{
    if (align == 0u || (align & (align - 1u)) != 0u) return 0u;
    if (v > (UINT32_MAX - (align - 1u))) return 0u;
    return (v + (align - 1u)) & ~(align - 1u);
}

static MuyuCdspContextEntry *find_ctx(MuyuCdspCore *core, uint32_t ctx_id)
{
    if (!core || ctx_id == 0u) return NULL;
    for (uint32_t i = 0u; i < MUYU_CDSP_MAX_CONTEXTS; ++i) {
        if (core->contexts[i].used && core->contexts[i].ctx_id == ctx_id) {
            return &core->contexts[i];
        }
    }
    return NULL;
}

static MuyuCdspBufferEntry *find_buf(MuyuCdspCore *core, uint32_t buf_id)
{
    if (!core || buf_id == 0u) return NULL;
    for (uint32_t i = 0u; i < MUYU_CDSP_MAX_BUFFERS; ++i) {
        if (core->buffers[i].used && core->buffers[i].buf_id == buf_id) {
            return &core->buffers[i];
        }
    }
    return NULL;
}

static void release_ctx_buffers(MuyuCdspCore *core, MuyuCdspContextEntry *ctx)
{
    for (uint32_t i = 0u; i < MUYU_CDSP_MAX_BUFFERS; ++i) {
        MuyuCdspBufferEntry *b = &core->buffers[i];
        if (!b->used || b->ctx_id != ctx->ctx_id) continue;
        (void)muyu_cdsp_iova_free(&ctx->smmu_cb.iova, b->iova32);
        if (core->mapped_bytes >= b->aligned_size) {
            core->mapped_bytes -= b->aligned_size;
        } else {
            core->mapped_bytes = 0ULL;
        }
        if (core->active_buffers > 0u) core->active_buffers--;
        core->stats.munmap_total++;
        memset(b, 0, sizeof(*b));
    }
}

static void teardown_all_sessions(MuyuCdspCore *core)
{
    for (uint32_t i = 0u; i < MUYU_CDSP_MAX_INVOKES; ++i) {
        memset(&core->invokes[i], 0, sizeof(core->invokes[i]));
    }
    core->active_invokes = 0u;

    for (uint32_t i = 0u; i < MUYU_CDSP_MAX_CONTEXTS; ++i) {
        MuyuCdspContextEntry *ctx = &core->contexts[i];
        if (!ctx->used) continue;
        release_ctx_buffers(core, ctx);
        if (ctx->cb_index < MUYU_CDSP_MAX_COMPUTE_CBS) {
            core->cb_used_mask &= ~(1u << ctx->cb_index);
        }
        muyu_cdsp_smmu_cb_reset(&ctx->smmu_cb);
        memset(ctx, 0, sizeof(*ctx));
    }
    core->active_contexts = 0u;
    core->active_buffers  = 0u;
    core->mapped_bytes    = 0ULL;
}

/* ==================== Pure SMQ v2 Packet Codec ==================== */

int muyu_cdsp_pack_invoke(uint8_t *ctrl_va, uint64_t ctrl_iova, uint32_t ctrl_cap,
                          int32_t client_id, int32_t tid, uint64_t ctx,
                          uint32_t handle, uint32_t sc,
                          const MuyuCdspPackArg *args,
                          MuyuCdspPackLayout *out_layout,
                          MuyuCdspMsg *out_msg)
{
    if (!ctrl_va || !out_layout || !out_msg || ctrl_cap < MUYU_CDSP_PAGE_SIZE) {
        return MUYU_CDSP_ERR_INVAL;
    }

    const uint32_t in_bufs     = muyu_cdsp_sc_inbufs(sc);
    const uint32_t out_bufs    = muyu_cdsp_sc_outbufs(sc);
    const uint32_t in_handles  = muyu_cdsp_sc_inhandles(sc);
    const uint32_t out_handles = muyu_cdsp_sc_outhandles(sc);
    const uint32_t nbufs       = in_bufs + out_bufs;
    const uint32_t n           = nbufs + in_handles + out_handles;
    if (n > MUYU_CDSP_MAX_INVOKE_ARGS || (n > 0u && !args)) {
        return MUYU_CDSP_ERR_INVAL;
    }

    memset(out_layout, 0, sizeof(*out_layout));
    out_layout->in_bufs     = in_bufs;
    out_layout->out_bufs    = out_bufs;
    out_layout->in_handles  = in_handles;
    out_layout->out_handles = out_handles;
    out_layout->total_count = n;

    const uint32_t rpra_off  = 0u;
    const uint32_t list_off  = rpra_off + n * 16u;
    const uint32_t pages_off = list_off + n * 8u;
    const uint32_t metalen   = pages_off + n * 16u
                             + MUYU_CDSP_MAX_FDLIST * 8u
                             + MUYU_CDSP_MAX_CRCLIST * 4u
                             + 4u;

    uint32_t cur = align_up32_checked(metalen, MUYU_CDSP_ALIGN);
    if (cur == 0u || cur > ctrl_cap) return MUYU_CDSP_ERR_NOMEM;

    for (uint32_t i = 0u; i < nbufs; ++i) {
        out_layout->arg_len[i]   = args[i].len;
        out_layout->is_mapped[i] = args[i].is_mapped;
        if (!args[i].is_mapped && args[i].len > 0u) {
            if (args[i].len > (uint64_t)ctrl_cap) return MUYU_CDSP_ERR_NOMEM;
            cur = align_up32_checked(cur, MUYU_CDSP_ALIGN);
            if (cur == 0u || cur > ctrl_cap - (uint32_t)args[i].len) {
                return MUYU_CDSP_ERR_NOMEM;
            }
            out_layout->arg_off[i] = cur;
            cur += (uint32_t)args[i].len;
        }
    }

    const uint32_t aligned_sz = align_up32_checked(cur, MUYU_CDSP_PAGE_SIZE);
    if (aligned_sz == 0u || aligned_sz > ctrl_cap) return MUYU_CDSP_ERR_NOMEM;

    memset(ctrl_va, 0, aligned_sz);
    out_layout->pkt_size     = cur;
    out_layout->aligned_size = aligned_sz;

    for (uint32_t i = 0u; i < nbufs; ++i) {
        const uint64_t len = args[i].len;
        uint8_t *rpra_p = ctrl_va + rpra_off + i * 16u;
        uint8_t *list_p = ctrl_va + list_off + i * 8u;
        uint8_t *page_p = ctrl_va + pages_off + i * 16u;

        wr64_le(rpra_p + 8u, len);
        wr32_le(list_p + 0u, (len > 0u) ? 1u : 0u);
        wr32_le(list_p + 4u, i);

        if (len > 0u) {
            if (args[i].is_mapped) {
                if (args[i].offset > (UINT64_MAX - args[i].mapped_iova)) {
                    return MUYU_CDSP_ERR_INVAL;
                }
                const uint64_t arg_iova = args[i].mapped_iova + args[i].offset;
                if ((len - 1ULL) > (UINT64_MAX - arg_iova)) {
                    return MUYU_CDSP_ERR_INVAL;
                }
                const uint64_t pg_start = arg_iova & ~4095ULL;
                const uint64_t pg_end   = (arg_iova + len - 1ULL) & ~4095ULL;
                const uint64_t pg_size  = (pg_end - pg_start) + 4096ULL;
                wr64_le(rpra_p + 0u, arg_iova);
                wr64_le(page_p + 0u, pg_start);
                wr64_le(page_p + 8u, pg_size);
            } else {
                const uint32_t off = out_layout->arg_off[i];
                const uint64_t arg_iova = ctrl_iova + (uint64_t)off;
                const uint64_t pg_start = arg_iova & ~4095ULL;
                const uint64_t pg_end   = (arg_iova + len - 1ULL) & ~4095ULL;
                const uint64_t pg_size  = (pg_end - pg_start) + 4096ULL;
                wr64_le(rpra_p + 0u, arg_iova);
                wr64_le(page_p + 0u, pg_start);
                wr64_le(page_p + 8u, pg_size);
                if (i < in_bufs && args[i].in_ptr) {
                    memcpy(ctrl_va + off, args[i].in_ptr, (size_t)len);
                }
            }
        }
    }

    for (uint32_t i = nbufs; i < n; ++i) {
        const uint64_t len = args[i].len;
        uint8_t *rpra_p = ctrl_va + rpra_off + i * 16u;
        uint8_t *list_p = ctrl_va + list_off + i * 8u;
        uint8_t *page_p = ctrl_va + pages_off + i * 16u;

        wr32_le(list_p + 0u, (len > 0u) ? 1u : 0u);
        wr32_le(list_p + 4u, i);
        if (args[i].is_mapped && len > 0u) {
            wr64_le(page_p + 0u, args[i].mapped_iova & ~4095ULL);
            wr64_le(page_p + 8u, args[i].mapped_page_size);
        }
        wr32_le(rpra_p + 0u, (uint32_t)args[i].dmabuf_fd);
        wr32_le(rpra_p + 4u, (uint32_t)args[i].offset);
        wr32_le(rpra_p + 8u, (uint32_t)len);
    }

    out_msg->client_id = client_id;
    out_msg->tid       = tid;
    out_msg->ctx       = ctx;
    out_msg->handle    = handle;
    out_msg->sc        = sc;
    out_msg->addr      = ctrl_iova;
    out_msg->size      = aligned_sz;
    return MUYU_CDSP_OK;
}

void muyu_cdsp_unpack_outputs(const uint8_t *ctrl_va, const MuyuCdspPackLayout *layout,
                              void *const *out_ptrs)
{
    if (!ctrl_va || !layout || !out_ptrs) return;
    const uint32_t end = layout->in_bufs + layout->out_bufs;
    for (uint32_t i = layout->in_bufs; i < end && i < MUYU_CDSP_MAX_INVOKE_ARGS; ++i) {
        if (!layout->is_mapped[i] && layout->arg_len[i] > 0u && out_ptrs[i]) {
            memcpy(out_ptrs[i], ctrl_va + layout->arg_off[i], (size_t)layout->arg_len[i]);
        }
    }
}

int muyu_cdsp_parse_rsp(const uint8_t *buf, uint32_t len, MuyuCdspRsp *out)
{
    if (!buf || !out || len < 12u) return MUYU_CDSP_ERR_PROTO;
    out->ctx    = rd64_le(buf + 0u);
    out->retval = (int32_t)rd32_le(buf + 8u);
    out->pad    = (len >= 16u) ? rd32_le(buf + 12u) : 0u;
    return MUYU_CDSP_OK;
}

uint64_t muyu_cdsp_next_tx_ctx(MuyuCdspCore *core, uint32_t pd_mode)
{
    if (!core) return muyu_cdsp_encode_tx_ctx(1ULL, pd_mode);
    uint64_t seq = core->next_tx_ctx++;
    if (seq == 0ULL || (seq >> 60) != 0ULL) {
        core->next_tx_ctx = 1ULL;
        seq = core->next_tx_ctx++;
    }
    return muyu_cdsp_encode_tx_ctx(seq, pd_mode);
}

int muyu_cdsp_pack_init_attach(uint8_t *ctrl_va, uint64_t ctrl_iova, uint32_t ctrl_cap,
                               uint64_t tx_ctx, int32_t client_id,
                               MuyuCdspPackLayout *out_layout, MuyuCdspMsg *out_msg)
{
    if (client_id <= 0) return MUYU_CDSP_ERR_INVAL;
    uint8_t pid_buf[4];
    wr32_le(pid_buf, (uint32_t)client_id);

    MuyuCdspPackArg arg;
    memset(&arg, 0, sizeof(arg));
    arg.in_ptr = pid_buf;
    arg.len    = sizeof(pid_buf);

    const uint32_t sc = muyu_cdsp_scalars(0u, MUYU_CDSP_RMID_INIT_ATTACH, 1u, 0u, 0u, 0u);
    return muyu_cdsp_pack_invoke(ctrl_va, ctrl_iova, ctrl_cap,
                                 0 /* kernel */, client_id, tx_ctx,
                                 MUYU_CDSP_HANDLE_INIT, sc, &arg,
                                 out_layout, out_msg);
}

int muyu_cdsp_pack_init_release(uint8_t *ctrl_va, uint64_t ctrl_iova, uint32_t ctrl_cap,
                                uint64_t tx_ctx, int32_t client_id,
                                MuyuCdspPackLayout *out_layout, MuyuCdspMsg *out_msg)
{
    if (client_id <= 0) return MUYU_CDSP_ERR_INVAL;
    uint8_t pid_buf[4];
    wr32_le(pid_buf, (uint32_t)client_id);

    MuyuCdspPackArg arg;
    memset(&arg, 0, sizeof(arg));
    arg.in_ptr = pid_buf;
    arg.len    = sizeof(pid_buf);

    const uint32_t sc = muyu_cdsp_scalars(0u, MUYU_CDSP_RMID_INIT_RELEASE, 1u, 0u, 0u, 0u);
    return muyu_cdsp_pack_invoke(ctrl_va, ctrl_iova, ctrl_cap,
                                 0 /* kernel */, client_id, tx_ctx,
                                 MUYU_CDSP_HANDLE_INIT, sc, &arg,
                                 out_layout, out_msg);
}

int muyu_cdsp_pack_init_create(uint8_t *ctrl_va, uint64_t ctrl_iova, uint32_t ctrl_cap,
                               uint64_t tx_ctx, int32_t client_id,
                               const char *comm,
                               uint64_t shell_dsp_iova, uint32_t shell_len,
                               uint64_t init_mem_dsp_iova, uint64_t init_mem_size,
                               uint32_t attrs, uint32_t sig_len,
                               MuyuCdspPackLayout *out_layout, MuyuCdspMsg *out_msg)
{
    if (client_id <= 0 || shell_dsp_iova == 0ULL || shell_len == 0u ||
        init_mem_dsp_iova == 0ULL || init_mem_size == 0ULL) {
        return MUYU_CDSP_ERR_INVAL;
    }

    char name_buf[MUYU_CDSP_COMM_MAX];
    memset(name_buf, 0, sizeof(name_buf));
    const char *src_name = (comm && comm[0] != '\0') ? comm : "muyu-cdsp";
    uint32_t nlen = 0u;
    while (src_name[nlen] != '\0' && nlen + 1u < MUYU_CDSP_COMM_MAX) {
        name_buf[nlen] = src_name[nlen];
        ++nlen;
    }
    name_buf[nlen] = '\0';
    const uint32_t name_bytes = nlen + 1u;

    /*
     * Qualcomm SMQ v2 INIT_CREATE / INIT_CREATE_ATTR payload (both SC(rmid, 4, 0)):
     *   args[0]: inbuf (24B): { client_id, namelen, filelen, pageslen(=1), attrs, siglen }
     *   args[1]: comm (namelen bytes, NUL-terminated)
     *   args[2]: mapped shell ELF (filelen bytes at shell_dsp_iova)
     *   args[3]: pages[1] (16B): { init_mem_dsp_iova, init_mem_size }
     */
    uint8_t inbuf[24];
    wr32_le(inbuf + 0u,  (uint32_t)client_id);
    wr32_le(inbuf + 4u,  name_bytes);
    wr32_le(inbuf + 8u,  shell_len);
    wr32_le(inbuf + 12u, 1u); /* pageslen = 1 contiguous init_mem region */
    wr32_le(inbuf + 16u, attrs);
    wr32_le(inbuf + 20u, sig_len);

    uint8_t page_desc[16];
    wr64_le(page_desc + 0u, init_mem_dsp_iova);
    wr64_le(page_desc + 8u, init_mem_size);

    MuyuCdspPackArg args[4];
    memset(args, 0, sizeof(args));
    args[0].in_ptr      = inbuf;
    args[0].len         = sizeof(inbuf);
    args[1].in_ptr      = name_buf;
    args[1].len         = name_bytes;
    args[2].is_mapped   = 1u;
    args[2].mapped_iova = shell_dsp_iova;
    args[2].len         = shell_len;
    args[3].in_ptr      = page_desc;
    args[3].len         = sizeof(page_desc);

    const uint32_t rmid = (attrs != 0u) ? MUYU_CDSP_RMID_INIT_CREATE_ATTR
                                        : MUYU_CDSP_RMID_INIT_CREATE;
    const uint32_t sc   = muyu_cdsp_scalars(0u, rmid, 4u, 0u, 0u, 0u);
    return muyu_cdsp_pack_invoke(ctrl_va, ctrl_iova, ctrl_cap,
                                 0 /* kernel */, client_id, tx_ctx,
                                 MUYU_CDSP_HANDLE_INIT, sc, args,
                                 out_layout, out_msg);
}

int muyu_cdsp_pack_mem_map(uint8_t *ctrl_va, uint64_t ctrl_iova, uint32_t ctrl_cap,
                           uint64_t tx_ctx, int32_t client_id, int32_t fd,
                           uint32_t flags, uint64_t dsp_iova, uint64_t aligned_size,
                           MuyuCdspPackLayout *out_layout, MuyuCdspMsg *out_msg)
{
    if (client_id <= 0 || dsp_iova == 0ULL || aligned_size == 0ULL) {
        return MUYU_CDSP_ERR_INVAL;
    }

    /*
     * Qualcomm SMQ v2 FASTRPC_RMID_INIT_MEM_MAP (10), SC(10, 3, 1):
     *   args[0]: req_msg (32B): { client_id, fd, offset=0, flags, vaddrin=0, num=16, data_len=0 }
     *   args[1]: pages[1] (16B): { dsp_iova, aligned_size }
     *   args[2]: empty (0B)
     *   args[3] (out): rsp_msg (8B): { uint64_t vaddrout }
     */
    uint8_t req_msg[32];
    memset(req_msg, 0, sizeof(req_msg));
    wr32_le(req_msg + 0u,  (uint32_t)client_id);
    wr32_le(req_msg + 4u,  (uint32_t)fd);
    wr32_le(req_msg + 8u,  0u); /* offset */
    wr32_le(req_msg + 12u, flags);
    wr64_le(req_msg + 16u, 0ULL); /* vaddrin */
    wr32_le(req_msg + 24u, 16u);  /* byte length of the page descriptor */
    wr32_le(req_msg + 28u, 0u);   /* data_len = 0 */

    uint8_t page_desc[16];
    wr64_le(page_desc + 0u, dsp_iova);
    wr64_le(page_desc + 8u, aligned_size);

    MuyuCdspPackArg args[4];
    memset(args, 0, sizeof(args));
    args[0].in_ptr = req_msg;
    args[0].len    = sizeof(req_msg);
    args[1].in_ptr = page_desc;
    args[1].len    = sizeof(page_desc);
    args[2].in_ptr = NULL;
    args[2].len    = 0ULL;
    args[3].in_ptr = NULL;
    args[3].len    = 8ULL; /* output uint64_t vaddrout */

    const uint32_t sc = muyu_cdsp_scalars(0u, MUYU_CDSP_RMID_INIT_MEM_MAP, 3u, 1u, 0u, 0u);
    return muyu_cdsp_pack_invoke(ctrl_va, ctrl_iova, ctrl_cap,
                                 0 /* kernel */, client_id, tx_ctx,
                                 MUYU_CDSP_HANDLE_INIT, sc, args,
                                 out_layout, out_msg);
}

int muyu_cdsp_unpack_mem_map_rsp(const uint8_t *ctrl_va, const MuyuCdspPackLayout *layout,
                                 uint64_t *out_dsp_vaddr)
{
    if (!ctrl_va || !layout || !out_dsp_vaddr) return MUYU_CDSP_ERR_INVAL;
    if (layout->in_bufs != 3u || layout->out_bufs != 1u ||
        layout->is_mapped[3] || layout->arg_len[3] < 8ULL) {
        return MUYU_CDSP_ERR_PROTO;
    }
    *out_dsp_vaddr = rd64_le(ctrl_va + layout->arg_off[3]);
    return MUYU_CDSP_OK;
}

int muyu_cdsp_pack_mem_unmap(uint8_t *ctrl_va, uint64_t ctrl_iova, uint32_t ctrl_cap,
                             uint64_t tx_ctx, int32_t client_id, int32_t fd,
                             uint64_t dsp_vaddr, uint64_t aligned_size,
                             MuyuCdspPackLayout *out_layout, MuyuCdspMsg *out_msg)
{
    if (client_id <= 0 || aligned_size == 0ULL) return MUYU_CDSP_ERR_INVAL;

    /*
     * Qualcomm SMQ v2 FASTRPC_RMID_INIT_MEM_UNMAP (11), SC(11, 1, 0):
     *   args[0]: req_msg (24B): { int32_t client_id, int32_t fd, uint64_t vaddrin, uint64_t len }
     */
    uint8_t req_msg[24];
    wr32_le(req_msg + 0u,  (uint32_t)client_id);
    wr32_le(req_msg + 4u,  (uint32_t)fd);
    wr64_le(req_msg + 8u,  dsp_vaddr);
    wr64_le(req_msg + 16u, aligned_size);

    MuyuCdspPackArg arg;
    memset(&arg, 0, sizeof(arg));
    arg.in_ptr = req_msg;
    arg.len    = sizeof(req_msg);

    const uint32_t sc = muyu_cdsp_scalars(0u, MUYU_CDSP_RMID_INIT_MEM_UNMAP, 1u, 0u, 0u, 0u);
    return muyu_cdsp_pack_invoke(ctrl_va, ctrl_iova, ctrl_cap,
                                 0 /* kernel */, client_id, tx_ctx,
                                 MUYU_CDSP_HANDLE_INIT, sc, &arg,
                                 out_layout, out_msg);
}

int muyu_cdsp_pack_get_dsp_info(uint8_t *ctrl_va, uint64_t ctrl_iova, uint32_t ctrl_cap,
                                uint64_t tx_ctx, int32_t tid, uint32_t attr_count,
                                MuyuCdspPackLayout *out_layout, MuyuCdspMsg *out_msg)
{
    if (attr_count == 0u || attr_count > 255u) return MUYU_CDSP_ERR_INVAL;

    uint8_t count_buf[4];
    wr32_le(count_buf, attr_count);

    MuyuCdspPackArg args[2];
    memset(args, 0, sizeof(args));
    args[0].in_ptr = count_buf;
    args[0].len    = sizeof(count_buf);
    args[1].in_ptr = NULL;
    args[1].len    = (uint64_t)attr_count * 4ULL;

    const uint32_t sc = muyu_cdsp_scalars(0u, 0u, 1u, 1u, 0u, 0u);
    return muyu_cdsp_pack_invoke(ctrl_va, ctrl_iova, ctrl_cap,
                                 0 /* kernel */, (tid > 0) ? tid : 1, tx_ctx,
                                 MUYU_CDSP_HANDLE_UTILITIES, sc, args,
                                 out_layout, out_msg);
}

void muyu_cdsp_apply_dsp_attrs(MuyuCdspCore *core, const uint32_t *wire_out, uint32_t wire_count)
{
    if (!core || !wire_out || wire_count == 0u) return;

    /*
     * Wire off-by-one: wire_out[k] corresponds to MuyuCdspDspAttr index (k + 1)
     * because index 0 (DomainSupport) is HLOS-local and not returned by DSP.
     */
    if (wire_count >= 1u) {
        core->dsp_unsigned_pd_supported = (wire_out[0] != 0u) ? 1u : 0u;
    }
    if (wire_count >= 2u) {
        core->dsp_hvx_64b_units = wire_out[1];
    }
    if (wire_count >= 3u) {
        core->dsp_hvx_128b_units = wire_out[2];
    }
    if (wire_count >= 5u) {
        const uint32_t vtcm_page  = wire_out[3];
        const uint32_t vtcm_count = wire_out[4];
        core->dsp_vtcm_page  = vtcm_page;
        core->dsp_vtcm_count = vtcm_count;
        if (vtcm_page > 0u) {
            const uint64_t mult = (vtcm_count > 0u) ? (uint64_t)vtcm_count : 1ULL;
            if (mult <= (UINT64_MAX / (uint64_t)vtcm_page)) {
                const uint64_t total = (uint64_t)vtcm_page * mult;
                /* Sanity cap (<= 256 MiB) to reject garbage/corrupt wire payloads */
                if (total <= (256ULL * 1024ULL * 1024ULL)) {
                    core->board.hexagon.vtcm_size_bytes = total;
                }
            }
        }
    }
    if (wire_count >= 6u) {
        core->board.hexagon.dsp_arch_rev = wire_out[5];
    }
    if (wire_count >= 7u) {
        core->dsp_hmx_depth = wire_out[6];
    }
    if (wire_count >= 8u) {
        core->dsp_hmx_spatial = wire_out[7];
    }
    core->dsp_caps_probed = 1u;
}

int muyu_cdsp_unpack_dsp_info(MuyuCdspCore *core, const uint8_t *ctrl_va,
                              const MuyuCdspPackLayout *layout,
                              uint32_t *out_attrs, uint32_t max_attrs)
{
    if (!ctrl_va || !layout) return MUYU_CDSP_ERR_INVAL;
    if (layout->in_bufs != 1u || layout->out_bufs != 1u ||
        layout->is_mapped[1] || layout->arg_len[1] < 4ULL) {
        return MUYU_CDSP_ERR_PROTO;
    }

    uint32_t nwords = (uint32_t)(layout->arg_len[1] / 4ULL);
    if (nwords > MUYU_CDSP_DSP_INFO_QUERY_COUNT) {
        nwords = MUYU_CDSP_DSP_INFO_QUERY_COUNT;
    }
    uint32_t parsed[MUYU_CDSP_DSP_INFO_QUERY_COUNT];
    for (uint32_t i = 0u; i < nwords; ++i) {
        parsed[i] = rd32_le(ctrl_va + layout->arg_off[1] + i * 4u);
    }
    if (core) {
        muyu_cdsp_apply_dsp_attrs(core, parsed, nwords);
    }
    if (out_attrs && max_attrs > 0u) {
        const uint32_t copy_n = (nwords < max_attrs) ? nwords : max_attrs;
        for (uint32_t i = 0u; i < copy_n; ++i) {
            out_attrs[i] = parsed[i];
        }
    }
    return MUYU_CDSP_OK;
}

/* ==================== Fail-Closed Boot FSM ==================== */

void muyu_cdsp_core_init(MuyuCdspCore *core, const MuyuCdspBoardConfig *board)
{
    if (!core) return;
    memset(core, 0, sizeof(*core));
    if (board) {
        core->board = *board;
    } else {
        core->board = muyu_cdsp_board_default_sm8635();
    }
    core->boot_state        = MuyuCdspBootOff;
    core->next_ctx_id       = 1u;
    core->next_client_id    = 1;
    core->next_buf_id       = 1u;
    core->next_tx_ctx       = 1ULL;
    core->stats.abi_version = MUYU_CDSP_ABI_VERSION;
}

int muyu_cdsp_core_start(MuyuCdspCore *core, uint64_t now_ms,
                         uint32_t boot_settle_ms, uint32_t vpu_timeout_ms,
                         uint32_t vpu_stable_ms)
{
    if (!core) return MUYU_CDSP_ERR_INVAL;
    core->stats.boot_attempts++;

    /* Strict fail-closed check: refuse bring-up unless board table is fully verified */
    if (!muyu_cdsp_board_is_configured(&core->board)) {
        core->last_error = MUYU_CDSP_ERR_UNCONFIGURED;
        return MUYU_CDSP_ERR_UNCONFIGURED;
    }

    /* Never replay bring-up from intermediate, ready, or faulted states */
    if (core->boot_state != MuyuCdspBootOff) {
        core->last_error = MUYU_CDSP_ERR_BAD_STATE;
        return MUYU_CDSP_ERR_BAD_STATE;
    }

    muyu_cdsp_vpu_gate_init(&core->vpu_gate, now_ms, boot_settle_ms,
                            vpu_timeout_ms, vpu_stable_ms);
    core->vpu_gate_passed = 0u;
    core->glink_up        = 0u;
    core->rails_voted     = 0u;
    core->perf_voted      = 0u;
    core->perf_vote_refs  = 0u;
    core->last_error      = MUYU_CDSP_OK;
    core->boot_state      = MuyuCdspBootWaitingVpu;
    return MUYU_CDSP_OK;
}

int muyu_cdsp_core_poll_vpu(MuyuCdspCore *core, const MuyuCdspVpuSnapshot *snap,
                            MuyuCdspRailBatch *out_rails)
{
    if (out_rails) muyu_cdsp_rail_batch_clear(out_rails);
    if (!core || !snap) return MUYU_CDSP_ERR_INVAL;
    if (core->boot_state != MuyuCdspBootWaitingVpu) return MUYU_CDSP_ERR_BAD_STATE;

    const MuyuCdspVpuGateState gs = muyu_cdsp_vpu_gate_poll(&core->vpu_gate, snap);
    if (gs == MuyuCdspVpuGatePending || gs == MuyuCdspVpuGateStabilize) {
        return MUYU_CDSP_OK;
    }

    if (gs == MuyuCdspVpuGatePassed) {
        MuyuCdspRailBatch batch;
        if (!muyu_cdsp_power_encode_startup(&core->board.rails, &batch)) {
            core->last_error = MUYU_CDSP_ERR_UNCONFIGURED;
            core->boot_state = MuyuCdspBootFaulted;
            core->stats.fault_count++;
            return MUYU_CDSP_ERR_UNCONFIGURED;
        }
        if (out_rails) *out_rails = batch;
        core->vpu_gate_passed = 1u;
        core->rails_voted     = 1u;
        core->boot_state      = MuyuCdspBootPasAuth;
        return MUYU_CDSP_OK;
    }

    /* TimedOut, VpuError, or VpuLost -> fail closed, NEVER boot on timeout */
    core->stats.vpu_gate_rejections++;
    core->stats.fault_count++;
    core->last_error = MUYU_CDSP_ERR_VPU_GATE;
    core->boot_state = MuyuCdspBootFaulted;
    return MUYU_CDSP_ERR_VPU_GATE;
}

int muyu_cdsp_core_on_pas_result(MuyuCdspCore *core, bool pas_ok, int32_t pas_err,
                                 MuyuCdspRailBatch *out_rails)
{
    if (out_rails) muyu_cdsp_rail_batch_clear(out_rails);
    if (!core) return MUYU_CDSP_ERR_INVAL;
    if (core->boot_state != MuyuCdspBootPasAuth) return MUYU_CDSP_ERR_BAD_STATE;

    if (pas_ok) {
        /*
         * Qualcomm Q6V5 PAS invariant: keep startup proxy rails (cx, mxc, nsp)
         * voted AFTER PAS auth_and_reset while CDSP firmware boots QuRT and
         * votes its own rails. Proxy release happens only on SMP2P HANDOVER
         * (muyu_cdsp_core_on_handover), GLINK open fallback, or fault/timeout.
         */
        core->last_error = MUYU_CDSP_OK;
        core->boot_state = MuyuCdspBootGlinkUp;
        return MUYU_CDSP_OK;
    }

    /*
     * On PAS error rollback, release ONLY nsp.lvl = 0 immediately.
     * Shared APPS RSC rails (cx.lvl and mxc.lvl) MUST remain untouched.
     */
    if (core->rails_voted) {
        MuyuCdspRailBatch rel;
        if (muyu_cdsp_power_encode_release(&core->board.rails, &rel)) {
            if (out_rails) *out_rails = rel;
            core->stats.mxc_preserved_teardowns++;
        }
        core->rails_voted = 0u;
    }

    core->last_error = (pas_err != 0) ? pas_err : MUYU_CDSP_ERR_PROTO;
    core->boot_state = MuyuCdspBootFaulted;
    core->stats.fault_count++;
    return core->last_error;
}

int muyu_cdsp_core_on_handover(MuyuCdspCore *core, MuyuCdspRailBatch *out_rails)
{
    if (out_rails) muyu_cdsp_rail_batch_clear(out_rails);
    if (!core) return MUYU_CDSP_ERR_INVAL;
    if (core->boot_state != MuyuCdspBootGlinkUp &&
        core->boot_state != MuyuCdspBootReady) {
        return MUYU_CDSP_ERR_BAD_STATE;
    }

    /*
     * Release ONLY nsp=0 once CDSP has taken ownership of its rails
     * (SMP2P HANDOVER or GLINK-open fallback). Shared cx.lvl and mxc.lvl
     * on APPS RSC are preserved.
     */
    if (core->rails_voted) {
        MuyuCdspRailBatch rel;
        if (muyu_cdsp_power_encode_release(&core->board.rails, &rel)) {
            if (out_rails) *out_rails = rel;
            core->stats.mxc_preserved_teardowns++;
        }
        core->rails_voted = 0u;
    }
    return MUYU_CDSP_OK;
}

int muyu_cdsp_core_on_glink_up(MuyuCdspCore *core)
{
    if (!core) return MUYU_CDSP_ERR_INVAL;
    if (core->boot_state != MuyuCdspBootGlinkUp) return MUYU_CDSP_ERR_BAD_STATE;

    core->glink_up   = 1u;
    core->last_error = MUYU_CDSP_OK;
    core->boot_state = MuyuCdspBootReady;
    core->stats.boot_successes++;
    return MUYU_CDSP_OK;
}

int muyu_cdsp_core_on_fault(MuyuCdspCore *core, int32_t fault_err,
                            MuyuCdspRailBatch *out_rails)
{
    if (out_rails) muyu_cdsp_rail_batch_clear(out_rails);
    if (!core) return MUYU_CDSP_ERR_INVAL;

    teardown_all_sessions(core);

    if (muyu_cdsp_board_is_configured(&core->board) &&
        (core->rails_voted || core->perf_voted || core->boot_state != MuyuCdspBootOff)) {
        MuyuCdspRailBatch rel;
        if (muyu_cdsp_power_encode_release(&core->board.rails, &rel)) {
            if (out_rails) *out_rails = rel;
            core->stats.mxc_preserved_teardowns++;
        }
    }

    core->rails_voted    = 0u;
    core->perf_voted     = 0u;
    core->perf_vote_refs = 0u;
    core->glink_up       = 0u;
    core->last_error  = (fault_err != 0) ? fault_err : MUYU_CDSP_ERR_PROTO;
    core->boot_state  = MuyuCdspBootFaulted;
    core->stats.fault_count++;
    return MUYU_CDSP_OK;
}

int muyu_cdsp_core_stop(MuyuCdspCore *core, MuyuCdspRailBatch *out_rails)
{
    if (out_rails) muyu_cdsp_rail_batch_clear(out_rails);
    if (!core) return MUYU_CDSP_ERR_INVAL;

    teardown_all_sessions(core);

    if (muyu_cdsp_board_is_configured(&core->board) &&
        (core->rails_voted || core->perf_voted || core->boot_state != MuyuCdspBootOff)) {
        MuyuCdspRailBatch rel;
        if (muyu_cdsp_power_encode_release(&core->board.rails, &rel)) {
            if (out_rails) *out_rails = rel;
            core->stats.mxc_preserved_teardowns++;
        }
    }

    core->rails_voted               = 0u;
    core->perf_voted                = 0u;
    core->perf_vote_refs            = 0u;
    core->glink_up                  = 0u;
    core->vpu_gate_passed           = 0u;
    core->dsp_caps_probed           = 0u;
    core->dsp_unsigned_pd_supported = 0u;
    core->dsp_hvx_64b_units         = 0u;
    core->dsp_hvx_128b_units        = 0u;
    core->dsp_vtcm_page             = 0u;
    core->dsp_vtcm_count            = 0u;
    core->dsp_hmx_depth             = 0u;
    core->dsp_hmx_spatial           = 0u;
    core->board.hexagon.vtcm_size_bytes = 0ULL;
    core->board.hexagon.dsp_arch_rev    = 0u;
    core->last_error                = MUYU_CDSP_OK;
    core->boot_state                = MuyuCdspBootOff;
    return MUYU_CDSP_OK;
}

int muyu_cdsp_core_perf_vote(MuyuCdspCore *core, const MuyuCdspPerfVoteIn *in,
                             MuyuCdspRailBatch *out_rails)
{
    if (out_rails) muyu_cdsp_rail_batch_clear(out_rails);
    if (!core || !in) return MUYU_CDSP_ERR_INVAL;
    if (core->boot_state != MuyuCdspBootReady) return MUYU_CDSP_ERR_BAD_STATE;

    MuyuCdspRailBatch batch;
    if (!muyu_cdsp_power_encode_perf(&core->board.rails, in->enable != 0u,
                                     in->nsp_level, &batch)) {
        return MUYU_CDSP_ERR_INVAL;
    }
    if (out_rails) *out_rails = batch;
    core->perf_voted = (in->enable != 0u) ? 1u : 0u;
    return MUYU_CDSP_OK;
}

/* ==================== Context Table Lifecycle ==================== */

int muyu_cdsp_ctx_open(MuyuCdspCore *core, uint32_t pd_mode, uint32_t attrs,
                       uint32_t *out_ctx_id, int32_t *out_client_id, uint32_t *out_cb_reg)
{
    if (!core || !out_ctx_id || !out_client_id || !out_cb_reg) return MUYU_CDSP_ERR_INVAL;
    if (core->boot_state != MuyuCdspBootReady) return MUYU_CDSP_ERR_BAD_STATE;
    if (pd_mode > MuyuCdspPdSensors) return MUYU_CDSP_ERR_INVAL;

    int slot = -1;
    for (uint32_t i = 0u; i < MUYU_CDSP_MAX_CONTEXTS; ++i) {
        if (!core->contexts[i].used) {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) return MUYU_CDSP_ERR_NOMEM;

    /* Select an unused compute CB: prefer matching pd_type first, then any free CB */
    int chosen_cb = -1;
    for (uint32_t i = 0u; i < core->board.compute_cb_count; ++i) {
        if (core->cb_used_mask & (1u << i)) continue;
        if (core->board.compute_cbs[i].pd_type == pd_mode) {
            chosen_cb = (int)i;
            break;
        }
    }
    if (chosen_cb < 0) {
        for (uint32_t i = 0u; i < core->board.compute_cb_count; ++i) {
            if (!(core->cb_used_mask & (1u << i))) {
                chosen_cb = (int)i;
                break;
            }
        }
    }
    if (chosen_cb < 0) return MUYU_CDSP_ERR_NOMEM;

    MuyuCdspContextEntry *ctx = &core->contexts[slot];
    memset(ctx, 0, sizeof(*ctx));
    if (!muyu_cdsp_smmu_cb_bind(&ctx->smmu_cb, &core->board.compute_cbs[chosen_cb],
                                core->board.iova_base, core->board.iova_size)) {
        return MUYU_CDSP_ERR_INVAL;
    }

    uint32_t cid = core->next_ctx_id++;
    if (cid == 0u) cid = core->next_ctx_id++;
    int32_t clid = core->next_client_id++;
    if (clid <= 0) {
        core->next_client_id = 1;
        clid = core->next_client_id++;
    }

    ctx->used      = 1u;
    ctx->pd_mode   = (uint8_t)pd_mode;
    ctx->ctx_id    = cid;
    ctx->client_id = clid;
    ctx->cb_index  = (uint32_t)chosen_cb;
    ctx->attrs     = attrs;

    core->cb_used_mask |= (1u << chosen_cb);
    core->active_contexts++;

    *out_ctx_id    = ctx->ctx_id;
    *out_client_id = ctx->client_id;
    *out_cb_reg    = ctx->smmu_cb.cb_reg;
    return MUYU_CDSP_OK;
}

int muyu_cdsp_ctx_close(MuyuCdspCore *core, uint32_t ctx_id)
{
    if (!core || ctx_id == 0u) return MUYU_CDSP_ERR_INVAL;
    MuyuCdspContextEntry *ctx = find_ctx(core, ctx_id);
    if (!ctx) return MUYU_CDSP_ERR_NOENT;
    if (ctx->in_flight_invokes > 0u) return MUYU_CDSP_ERR_BUSY;

    release_ctx_buffers(core, ctx);
    if (ctx->cb_index < MUYU_CDSP_MAX_COMPUTE_CBS) {
        core->cb_used_mask &= ~(1u << ctx->cb_index);
    }
    muyu_cdsp_smmu_cb_reset(&ctx->smmu_cb);
    memset(ctx, 0, sizeof(*ctx));
    if (core->active_contexts > 0u) core->active_contexts--;
    return MUYU_CDSP_OK;
}

/* ==================== Buffer Table Lifecycle ==================== */

int muyu_cdsp_buf_mmap(MuyuCdspCore *core, const MuyuCdspMmapIn *in, MuyuCdspMmapOut *out)
{
    if (out) memset(out, 0, sizeof(*out));
    if (!core || !in || !out) return MUYU_CDSP_ERR_INVAL;
    if (core->boot_state != MuyuCdspBootReady) {
        out->status = MUYU_CDSP_ERR_BAD_STATE;
        return MUYU_CDSP_ERR_BAD_STATE;
    }
    if (in->size == 0ULL || in->size > 0x80000000ULL) {
        out->status = MUYU_CDSP_ERR_INVAL;
        return MUYU_CDSP_ERR_INVAL;
    }

    MuyuCdspContextEntry *ctx = find_ctx(core, in->ctx_id);
    if (!ctx) {
        out->status = MUYU_CDSP_ERR_NOENT;
        return MUYU_CDSP_ERR_NOENT;
    }

    int slot = -1;
    for (uint32_t i = 0u; i < MUYU_CDSP_MAX_BUFFERS; ++i) {
        if (!core->buffers[i].used) {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) {
        out->status = MUYU_CDSP_ERR_NOMEM;
        return MUYU_CDSP_ERR_NOMEM;
    }

    const uint32_t aligned_sz = align_up32_checked((uint32_t)in->size, MUYU_CDSP_PAGE_SIZE);
    if (aligned_sz == 0u) {
        out->status = MUYU_CDSP_ERR_INVAL;
        return MUYU_CDSP_ERR_INVAL;
    }

    uint32_t eff_align = in->align;
    if (eff_align == 0u) {
        eff_align = (aligned_sz >= MUYU_CDSP_IOVA_BLOCK_SIZE)
                  ? MUYU_CDSP_IOVA_BLOCK_SIZE
                  : MUYU_CDSP_IOVA_PAGE_SIZE;
    } else if ((eff_align & (eff_align - 1u)) != 0u) {
        out->status = MUYU_CDSP_ERR_INVAL;
        return MUYU_CDSP_ERR_INVAL;
    }

    uint32_t iova32 = muyu_cdsp_iova_alloc(&ctx->smmu_cb.iova, aligned_sz, eff_align);
    if (iova32 == 0u && eff_align > MUYU_CDSP_IOVA_PAGE_SIZE) {
        iova32 = muyu_cdsp_iova_alloc(&ctx->smmu_cb.iova, aligned_sz, MUYU_CDSP_IOVA_PAGE_SIZE);
    }
    if (iova32 == 0u) {
        out->status = MUYU_CDSP_ERR_NOMEM;
        return MUYU_CDSP_ERR_NOMEM;
    }

    uint32_t bid = core->next_buf_id++;
    if (bid == 0u) bid = core->next_buf_id++;

    MuyuCdspBufferEntry *b = &core->buffers[slot];
    memset(b, 0, sizeof(*b));
    b->used         = 1u;
    b->buf_id       = bid;
    b->ctx_id       = ctx->ctx_id;
    b->flags        = in->flags;
    b->iova32       = iova32;
    b->dsp_iova     = muyu_cdsp_smmu_compose_dsp_iova(ctx->smmu_cb.cb_reg, iova32);
    b->size         = in->size;
    b->aligned_size = (uint64_t)aligned_sz;

    core->active_buffers++;
    core->mapped_bytes += b->aligned_size;
    core->stats.mmap_total++;

    out->status       = MUYU_CDSP_OK;
    out->buf_id       = b->buf_id;
    out->dsp_iova     = b->dsp_iova;
    out->aligned_size = b->aligned_size;
    out->cpu_token    = b->buf_id;
    return MUYU_CDSP_OK;
}

int muyu_cdsp_buf_munmap(MuyuCdspCore *core, const MuyuCdspMunmapIn *in, MuyuCdspMunmapOut *out)
{
    if (out) memset(out, 0, sizeof(*out));
    if (!core || !in || !out) return MUYU_CDSP_ERR_INVAL;

    MuyuCdspBufferEntry *b = find_buf(core, in->buf_id);
    if (!b) {
        out->status = MUYU_CDSP_ERR_NOENT;
        return MUYU_CDSP_ERR_NOENT;
    }
    if (b->ctx_id != in->ctx_id) {
        out->status = MUYU_CDSP_ERR_PERM;
        return MUYU_CDSP_ERR_PERM;
    }
    if (b->in_flight_refs > 0u) {
        out->status = MUYU_CDSP_ERR_BUSY;
        return MUYU_CDSP_ERR_BUSY;
    }

    MuyuCdspContextEntry *ctx = find_ctx(core, b->ctx_id);
    if (ctx) {
        (void)muyu_cdsp_iova_free(&ctx->smmu_cb.iova, b->iova32);
    }
    if (core->mapped_bytes >= b->aligned_size) {
        core->mapped_bytes -= b->aligned_size;
    } else {
        core->mapped_bytes = 0ULL;
    }
    if (core->active_buffers > 0u) core->active_buffers--;
    core->stats.munmap_total++;
    memset(b, 0, sizeof(*b));

    out->status = MUYU_CDSP_OK;
    return MUYU_CDSP_OK;
}

/* ==================== FastRPC Invoke Transaction Lifecycle ==================== */

int muyu_cdsp_invoke_begin(MuyuCdspCore *core, const MuyuCdspInvokeIn *in,
                           const void *const *inline_in_ptrs,
                           uint8_t *ctrl_va, uint64_t ctrl_iova, uint32_t ctrl_cap,
                           MuyuCdspPackLayout *out_layout, MuyuCdspMsg *out_msg,
                           uint64_t *out_tx_ctx)
{
    if (!core || !in || !ctrl_va || !out_layout || !out_msg || !out_tx_ctx) {
        return MUYU_CDSP_ERR_INVAL;
    }
    if (core->boot_state != MuyuCdspBootReady) return MUYU_CDSP_ERR_BAD_STATE;

    MuyuCdspContextEntry *ctx = find_ctx(core, in->ctx_id);
    if (!ctx) return MUYU_CDSP_ERR_NOENT;

    const uint32_t in_bufs = muyu_cdsp_sc_inbufs(in->sc);
    const uint32_t total   = muyu_cdsp_sc_total(in->sc);
    if (total > MUYU_CDSP_MAX_INVOKE_ARGS) return MUYU_CDSP_ERR_INVAL;

    int txn_slot = -1;
    for (uint32_t i = 0u; i < MUYU_CDSP_MAX_INVOKES; ++i) {
        if (!core->invokes[i].used) {
            txn_slot = (int)i;
            break;
        }
    }
    if (txn_slot < 0) return MUYU_CDSP_ERR_BUSY;

    MuyuCdspPackArg *pack_args = core->pack_scratch;
    memset(pack_args, 0, sizeof(core->pack_scratch));

    uint32_t ref_ids[MUYU_CDSP_MAX_INVOKE_ARGS];
    uint32_t ref_cnt = 0u;

    for (uint32_t i = 0u; i < total; ++i) {
        const MuyuCdspInvokeArg *a = &in->args[i];
        pack_args[i].len = a->length;
        if (a->buf_id != 0u) {
            MuyuCdspBufferEntry *b = find_buf(core, a->buf_id);
            if (!b) return MUYU_CDSP_ERR_NOENT;
            if (b->ctx_id != ctx->ctx_id) return MUYU_CDSP_ERR_PERM;
            if (a->ptr_or_offset > b->size || a->length > (b->size - a->ptr_or_offset)) {
                return MUYU_CDSP_ERR_INVAL;
            }
            pack_args[i].is_mapped        = 1u;
            pack_args[i].mapped_iova      = b->dsp_iova;
            pack_args[i].mapped_page_size = b->aligned_size;
            pack_args[i].offset           = a->ptr_or_offset;
            pack_args[i].dmabuf_fd        = (int32_t)b->buf_id;
            ref_ids[ref_cnt++]            = b->buf_id;
        } else {
            pack_args[i].is_mapped = 0u;
            if (i < in_bufs && a->length > 0u) {
                if (!inline_in_ptrs || !inline_in_ptrs[i]) {
                    return MUYU_CDSP_ERR_INVAL;
                }
                pack_args[i].in_ptr = inline_in_ptrs[i];
            }
        }
    }

    const uint64_t tx_ctx = muyu_cdsp_next_tx_ctx(core, ctx->pd_mode);
    const int32_t wire_client_id =
        (in->handle == MUYU_CDSP_HANDLE_INIT ||
         muyu_cdsp_is_dsp_info_invoke(in->handle, in->sc))
            ? 0
            : ctx->client_id;

    // UserPD dispatches each caller on a DSP worker keyed by tid. A blocking
    // listener must never share the foreground thread's request queue.
    const int32_t wire_tid = in->handle == MUYU_CDSP_HANDLE_LISTENER
        ? (ctx->client_id ^ 0x40000000) : ctx->client_id;
    const int rc = muyu_cdsp_pack_invoke(ctrl_va, ctrl_iova, ctrl_cap,
                                         wire_client_id, wire_tid, tx_ctx,
                                         in->handle, in->sc, pack_args,
                                         out_layout, out_msg);
    if (rc != MUYU_CDSP_OK) return rc;

    /* Commit transaction & pin referenced mapped buffers */
    MuyuCdspInvokeTxn *txn = &core->invokes[txn_slot];
    memset(txn, 0, sizeof(*txn));
    txn->used      = 1u;
    txn->ctx_id    = ctx->ctx_id;
    txn->handle    = in->handle;
    txn->sc        = in->sc;
    txn->tx_ctx    = tx_ctx;
    txn->ref_count = (uint8_t)ref_cnt;
    for (uint32_t i = 0u; i < ref_cnt; ++i) {
        txn->ref_buf_ids[i] = ref_ids[i];
        MuyuCdspBufferEntry *b = find_buf(core, ref_ids[i]);
        if (b) b->in_flight_refs++;
    }
    ctx->in_flight_invokes++;
    core->active_invokes++;
    core->stats.invoke_total++;

    *out_tx_ctx = tx_ctx;
    return MUYU_CDSP_OK;
}

int muyu_cdsp_invoke_complete(MuyuCdspCore *core, uint64_t tx_ctx, int32_t dsp_ret,
                              const uint8_t *ctrl_va, const MuyuCdspPackLayout *layout,
                              void *const *inline_out_ptrs, MuyuCdspInvokeOut *out)
{
    if (out) memset(out, 0, sizeof(*out));
    if (!core || tx_ctx == 0ULL || !out) return MUYU_CDSP_ERR_INVAL;

    MuyuCdspInvokeTxn *txn = NULL;
    for (uint32_t i = 0u; i < MUYU_CDSP_MAX_INVOKES; ++i) {
        if (core->invokes[i].used && core->invokes[i].tx_ctx == tx_ctx) {
            txn = &core->invokes[i];
            break;
        }
    }
    if (!txn) {
        out->status = MUYU_CDSP_ERR_NOENT;
        return MUYU_CDSP_ERR_NOENT;
    }

    for (uint32_t i = 0u; i < txn->ref_count; ++i) {
        MuyuCdspBufferEntry *b = find_buf(core, txn->ref_buf_ids[i]);
        if (b && b->in_flight_refs > 0u) b->in_flight_refs--;
    }

    MuyuCdspContextEntry *ctx = find_ctx(core, txn->ctx_id);
    if (ctx && ctx->in_flight_invokes > 0u) ctx->in_flight_invokes--;

    const uint32_t txn_handle = txn->handle;
    const uint32_t txn_sc     = txn->sc;

    memset(txn, 0, sizeof(*txn));
    if (core->active_invokes > 0u) core->active_invokes--;

    if (dsp_ret == 0) {
        if (ctrl_va && layout) {
            if (muyu_cdsp_is_dsp_info_invoke(txn_handle, txn_sc)) {
                (void)muyu_cdsp_unpack_dsp_info(core, ctrl_va, layout, NULL, 0u);
            }
            if (inline_out_ptrs) {
                muyu_cdsp_unpack_outputs(ctrl_va, layout, inline_out_ptrs);
            }
        }
        core->stats.invoke_ok++;
    } else {
        core->stats.invoke_err++;
        /* Preserve the raw nonzero count. The listener completion code
         * alone does not prove a clean close: userland must still check
         * lease release and join. A submitted DSP -11 is not an unsent RPC. */
        if (txn_handle == MUYU_CDSP_HANDLE_LISTENER &&
            txn_sc == muyu_cdsp_scalars(0u, 4u, 2u, 2u, 0u, 0u) &&
            (uint32_t)dsp_ret == 0x8000040du && ctrl_va && layout)
            core->listener_end_returns++;
        else if (dsp_ret == MUYU_CDSP_ERR_BUSY && !ctrl_va && !layout)
            core->unsent_busy_returns++;
    }

    out->status  = MUYU_CDSP_OK;
    out->dsp_ret = dsp_ret;
    out->tx_ctx  = tx_ctx;
    return MUYU_CDSP_OK;
}

/* ==================== Status & Stats Snapshots ==================== */

void muyu_cdsp_core_get_status(const MuyuCdspCore *core, MuyuCdspStatus *out)
{
    if (!core || !out) return;
    memset(out, 0, sizeof(*out));
    out->abi_version = MUYU_CDSP_ABI_VERSION;
    out->boot_state  = (uint32_t)core->boot_state;
    out->last_error  = core->last_error;

    uint32_t flags = MUYU_CDSP_STATUS_FLAG_MXC_PRESERVED;
    if (muyu_cdsp_board_is_configured(&core->board)) {
        flags |= MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED;
    }
    if (core->vpu_gate_passed) {
        flags |= MUYU_CDSP_STATUS_FLAG_VPU_GATE_PASSED;
    }
    if (core->glink_up) {
        flags |= MUYU_CDSP_STATUS_FLAG_GLINK_UP;
    }
    if (muyu_cdsp_board_is_hmx_configured(&core->board)) {
        flags |= MUYU_CDSP_STATUS_FLAG_HMX_PRESENT;
    }
    if (core->dsp_unsigned_pd_supported) {
        flags |= MUYU_CDSP_STATUS_FLAG_UNSIGNED_PD;
    }
    /* Report DMA coherent ONLY if configured and ALL compute CBs declare dma_coherent */
    if (muyu_cdsp_board_is_configured(&core->board) && core->board.compute_cb_count > 0u) {
        bool all_coh = true;
        for (uint32_t i = 0u; i < core->board.compute_cb_count; ++i) {
            if (!core->board.compute_cbs[i].dma_coherent) {
                all_coh = false;
                break;
            }
        }
        if (all_coh) flags |= MUYU_CDSP_STATUS_FLAG_DMA_COHERENT;
    }

    out->flags           = flags;
    out->active_contexts = core->active_contexts;
    out->active_buffers  = core->active_buffers;
    out->active_invokes  = core->active_invokes;
    out->cb_count        = core->board.compute_cb_count;
    out->mapped_bytes    = core->mapped_bytes;
    out->vtcm_size_bytes = core->board.hexagon.vtcm_size_bytes;
}

void muyu_cdsp_core_get_stats(const MuyuCdspCore *core, MuyuCdspStats *out)
{
    if (!core || !out) return;
    *out = core->stats;
    out->abi_version = MUYU_CDSP_ABI_VERSION;
}
