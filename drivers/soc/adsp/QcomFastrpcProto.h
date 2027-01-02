/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room freestanding C11 FastRPC wire protocol for Xiaomi Pad 7 Pro (muyu, SM8635 / cliffs)
 * ADSP "fastrpcglink-apps-dsp" channel and compute_cb12 (pd-type=2, sensors PD).
 *
 * Verified SM8635 hardware constants from live-fdt.dts:
 *   qcom,msm_fastrpc_compute_cb12:
 *     pd-type = <0x02>
 *     iommus = <0x129 0x1005 0x80 0x129 0x1045 0x20>
 *     qcom,iommu-dma-addr-pool = <0x10000000 0xf0000000>
 *   qcom,msm_fastrpc_rpmsg:
 *     qcom,glink-channels = "fastrpcglink-apps-dsp"
 *     qcom,intents = <0x64 0x40>
 */
#ifndef QCOM_FASTRPC_PROTO_H
#define QCOM_FASTRPC_PROTO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QCOM_FASTRPC_INIT_HANDLE             1u
#define QCOM_FASTRPC_RMID_INIT_ATTACH        0u
#define QCOM_FASTRPC_RMID_INIT_CREATE_STATIC 8u
#define QCOM_FASTRPC_PD_ROOT                 0u
#define QCOM_FASTRPC_PD_USER                 1u
#define QCOM_FASTRPC_PD_SENSORS              2u
#define QCOM_FASTRPC_ALIGN                   128u
#define QCOM_FASTRPC_MAX_FDLIST              16u
#define QCOM_FASTRPC_MAX_CRCLIST             64u
#define QCOM_FASTRPC_PAGE_SIZE               4096u
#define QCOM_FASTRPC_MAX_SCALARS             16u

/* SM8635 (muyu / cliffs) compute_cb12 (sensors PD) DT constants */
#define MUYU_FASTRPC_CHANNEL                 "fastrpcglink-apps-dsp"
#define MUYU_FASTRPC_COMPUTE_CB              12u
#define MUYU_FASTRPC_PD_SENSORS              2u
#define MUYU_FASTRPC_SID_A                   0x1005u
#define MUYU_FASTRPC_SID_A_MASK              0x80u
#define MUYU_FASTRPC_SID_B                   0x1045u
#define MUYU_FASTRPC_SID_B_MASK              0x20u
#define MUYU_FASTRPC_IOVA_BASE               0x10000000ull
#define MUYU_FASTRPC_IOVA_SIZE               0xf0000000ull
#define MUYU_FASTRPC_SID_INDEX               12ull
#define MUYU_FASTRPC_MIN_SERVLOC_ANS         7u

#define QCOM_FASTRPC_SCALARS(method, inbufs, outbufs) \
    ((((uint32_t)(method) & 0x1fu) << 24) | (((uint32_t)(inbufs) & 0xffu) << 16) | (((uint32_t)(outbufs) & 0xffu) << 8))

typedef enum {
    QcomFastrpcIdle            = 0,
    QcomFastrpcRootAttach      = 1,
    QcomFastrpcWaitServloc     = 2,
    QcomFastrpcSensorsAttach   = 4,
    QcomFastrpcInit2           = 6,
    QcomFastrpcOpenDefault     = 7,
    QcomFastrpcRegisterDefault = 8,
    QcomFastrpcActive          = 9,
    QcomFastrpcPaused          = 10,
    QcomFastrpcFault           = -1,
} QcomFastrpcStage;

#pragma pack(push, 1)

typedef struct {
    uint64_t pv;
    uint64_t len;
} QcomFastrpcRemoteBuf;

typedef struct {
    uint32_t num;
    uint32_t pgidx;
} QcomFastrpcInvokeBuf;

typedef struct {
    uint64_t addr;
    uint64_t size;
} QcomFastrpcPhyPage;

typedef struct {
    int32_t  client_id;
    int32_t  tid;
    uint64_t ctx;
    uint32_t handle;
    uint32_t sc;
    uint64_t addr;
    uint64_t size;
} QcomFastrpcMsg;

typedef struct {
    uint64_t ctx;
    int32_t  retval;
} QcomFastrpcInvokeRsp;

#pragma pack(pop)

typedef struct {
    uint32_t cb;
    uint32_t pd_type;
    uint16_t sid_a;
    uint16_t sid_a_mask;
    uint16_t sid_b;
    uint16_t sid_b_mask;
    uint64_t iova_base;
    uint64_t iova_size;
    int32_t  stage;
    int32_t  last_rv;
    uint32_t ch_up;
    uint32_t paused;
    uint32_t rx_count;
    uint32_t tx_count;
    uint32_t last_sc;
    uint32_t last_handle;
    uint32_t servloc_seen;
} QcomFastrpcState;

static inline void qcom_fastrpc_state_init(QcomFastrpcState *st)
{
    if (!st) return;
    for (size_t i = 0; i < sizeof(*st); ++i) ((uint8_t *)st)[i] = 0;
    st->cb = MUYU_FASTRPC_COMPUTE_CB;
    st->pd_type = MUYU_FASTRPC_PD_SENSORS;
    st->sid_a = MUYU_FASTRPC_SID_A;
    st->sid_a_mask = MUYU_FASTRPC_SID_A_MASK;
    st->sid_b = MUYU_FASTRPC_SID_B;
    st->sid_b_mask = MUYU_FASTRPC_SID_B_MASK;
    st->iova_base = MUYU_FASTRPC_IOVA_BASE;
    st->iova_size = MUYU_FASTRPC_IOVA_SIZE;
    st->stage = QcomFastrpcIdle;
}

static inline int qcom_fastrpc_validate_sid(uint16_t sid, uint16_t mask)
{
    if (sid == MUYU_FASTRPC_SID_A && mask == MUYU_FASTRPC_SID_A_MASK) return 1;
    if (sid == MUYU_FASTRPC_SID_B && mask == MUYU_FASTRPC_SID_B_MASK) return 1;
    return 0;
}

static inline int qcom_fastrpc_validate_dma_range(uint64_t pa, uint64_t bytes)
{
    if (!pa || !bytes) return 0;
    if ((pa & (QCOM_FASTRPC_PAGE_SIZE - 1u)) != 0u) return 0;
    if (pa > 0x100000000ull || bytes > 0x100000000ull - pa) return 0;
    if (pa < MUYU_FASTRPC_IOVA_BASE) return 0;
    if (pa - MUYU_FASTRPC_IOVA_BASE > MUYU_FASTRPC_IOVA_SIZE) return 0;
    if (bytes > MUYU_FASTRPC_IOVA_SIZE - (pa - MUYU_FASTRPC_IOVA_BASE)) return 0;
    return 1;
}

static inline int qcom_fastrpc_can_transmit(const QcomFastrpcState *st)
{
    if (!st) return 0;
    return st->ch_up != 0u && st->paused == 0u && st->stage >= 0;
}

static inline uint32_t qcom_fastrpc_align_up(uint32_t v, uint32_t a)
{
    if (a == 0u || (a & (a - 1u)) != 0u) return 0u;
    if (v > UINT32_MAX - (a - 1u)) return 0u;
    return (v + a - 1u) & ~(a - 1u);
}

static inline uint32_t qcom_fastrpc_meta_size(uint32_t nscalars)
{
    if (nscalars > QCOM_FASTRPC_MAX_SCALARS) return 0u;
    return (uint32_t)(
        (sizeof(QcomFastrpcRemoteBuf) + sizeof(QcomFastrpcInvokeBuf) + sizeof(QcomFastrpcPhyPage)) * nscalars +
        sizeof(uint64_t) * QCOM_FASTRPC_MAX_FDLIST +
        sizeof(uint32_t) * QCOM_FASTRPC_MAX_CRCLIST +
        sizeof(uint32_t));
}

static inline uint64_t qcom_fastrpc_iova_for_cb(uint64_t sid_index, uint64_t pa)
{
    return (sid_index << 32) | (pa & 0xffffffffull);
}

static inline uint64_t qcom_fastrpc_iova(uint64_t pa)
{
    return qcom_fastrpc_iova_for_cb(MUYU_FASTRPC_SID_INDEX, pa);
}

static inline int qcom_fastrpc_parse_rsp(const uint8_t *data, uint32_t len, uint64_t *out_ctx, int32_t *out_rv)
{
    if (!data || len < sizeof(QcomFastrpcInvokeRsp)) return -1;
    uint64_t ctx = 0u;
    int32_t rv = 0;
    for (size_t i = 0; i < 8u; ++i) ctx |= ((uint64_t)data[i]) << (8u * i);
    uint32_t urv = 0u;
    for (size_t i = 0; i < 4u; ++i) urv |= ((uint32_t)data[8u + i]) << (8u * i);
    rv = (int32_t)urv;
    if (out_ctx) *out_ctx = ctx;
    if (out_rv) *out_rv = rv;
    return 0;
}

static inline int qcom_fastrpc_build_attach_pd(
    uint8_t *page_va, uint64_t page_pa, uint32_t seq, int32_t client_id, uint32_t pd, QcomFastrpcMsg *out_msg)
{
    if (!page_va || !out_msg || !qcom_fastrpc_validate_dma_range(page_pa, QCOM_FASTRPC_PAGE_SIZE)) return -1;
    for (uint32_t i = 0; i < QCOM_FASTRPC_PAGE_SIZE; ++i) page_va[i] = 0u;

    const uint32_t metalen = qcom_fastrpc_meta_size(1u);
    const uint32_t arg_off = qcom_fastrpc_align_up(metalen, QCOM_FASTRPC_ALIGN);
    if (!metalen || !arg_off || arg_off + 16u > QCOM_FASTRPC_PAGE_SIZE) return -1;

    QcomFastrpcRemoteBuf *rpra = (QcomFastrpcRemoteBuf *)page_va;
    QcomFastrpcInvokeBuf *list = (QcomFastrpcInvokeBuf *)(rpra + 1);
    QcomFastrpcPhyPage   *pgs  = (QcomFastrpcPhyPage *)(list + 1);
    const uint64_t iova = qcom_fastrpc_iova(page_pa);

    rpra[0].pv  = (uint64_t)arg_off;
    rpra[0].len = sizeof(int32_t);
    list[0].num = 1u;
    list[0].pgidx = 0u;
    pgs[0].addr = iova;
    pgs[0].size = QCOM_FASTRPC_PAGE_SIZE;

    const uint32_t cid = (uint32_t)client_id;
    page_va[arg_off + 0] = (uint8_t)(cid & 0xffu);
    page_va[arg_off + 1] = (uint8_t)((cid >> 8) & 0xffu);
    page_va[arg_off + 2] = (uint8_t)((cid >> 16) & 0xffu);
    page_va[arg_off + 3] = (uint8_t)((cid >> 24) & 0xffu);

    out_msg->client_id = 0;
    out_msg->tid       = 1;
    out_msg->ctx       = ((uint64_t)(seq ? seq : 1u) << 16) | (uint64_t)(pd & 0x3u);
    out_msg->handle    = QCOM_FASTRPC_INIT_HANDLE;
    out_msg->sc        = QCOM_FASTRPC_SCALARS(QCOM_FASTRPC_RMID_INIT_ATTACH, 1u, 0u);
    out_msg->addr      = iova;
    out_msg->size      = QCOM_FASTRPC_PAGE_SIZE;
    return 0;
}

static inline int qcom_fastrpc_build_attach_sns(
    uint8_t *page_va, uint64_t page_pa, uint32_t seq, int32_t client_id, QcomFastrpcMsg *out_msg)
{
    return qcom_fastrpc_build_attach_pd(page_va, page_pa, seq, client_id, QCOM_FASTRPC_PD_SENSORS, out_msg);
}

static inline int qcom_fastrpc_build_remotectl_open(
    uint8_t *page_va, uint64_t page_pa, uint32_t seq, int32_t client_id, uint32_t pd,
    const char *name, uint32_t *out0_off_ret, QcomFastrpcMsg *out_msg)
{
    if (!page_va || !name || !out_msg || !qcom_fastrpc_validate_dma_range(page_pa, QCOM_FASTRPC_PAGE_SIZE)) return -1;
    uint32_t nlen = 0u;
    while (name[nlen] && nlen < 120u) ++nlen;
    if (name[nlen] != '\0') return -1;
    const uint32_t str_bytes = nlen + 1u;
    const uint32_t err_bytes = 64u;
    for (uint32_t i = 0; i < QCOM_FASTRPC_PAGE_SIZE; ++i) page_va[i] = 0u;

    const uint32_t metalen = qcom_fastrpc_meta_size(4u);
    const uint32_t off0 = qcom_fastrpc_align_up(metalen, QCOM_FASTRPC_ALIGN);
    const uint32_t off1 = qcom_fastrpc_align_up(off0 + 8u, QCOM_FASTRPC_ALIGN);
    const uint32_t off2 = qcom_fastrpc_align_up(off1 + str_bytes, QCOM_FASTRPC_ALIGN);
    const uint32_t off3 = qcom_fastrpc_align_up(off2 + 8u, QCOM_FASTRPC_ALIGN);
    if (!metalen || !off0 || !off1 || !off2 || !off3 || off3 + err_bytes > QCOM_FASTRPC_PAGE_SIZE) return -1;

    QcomFastrpcRemoteBuf *rpra = (QcomFastrpcRemoteBuf *)page_va;
    QcomFastrpcInvokeBuf *list = (QcomFastrpcInvokeBuf *)(rpra + 4);
    QcomFastrpcPhyPage   *pgs  = (QcomFastrpcPhyPage *)(list + 4);
    const uint64_t iova = qcom_fastrpc_iova(page_pa);

    rpra[0].pv = off0; rpra[0].len = 8u;
    rpra[1].pv = off1; rpra[1].len = str_bytes;
    rpra[2].pv = off2; rpra[2].len = 8u;
    rpra[3].pv = off3; rpra[3].len = err_bytes;

    for (uint32_t i = 0; i < 4u; ++i) {
        list[i].num = 1u;
        list[i].pgidx = i;
        pgs[i].addr = iova;
        pgs[i].size = QCOM_FASTRPC_PAGE_SIZE;
    }

    page_va[off0 + 0] = (uint8_t)(str_bytes & 0xffu);
    page_va[off0 + 1] = (uint8_t)((str_bytes >> 8) & 0xffu);
    page_va[off0 + 4] = (uint8_t)(err_bytes & 0xffu);
    page_va[off0 + 5] = (uint8_t)((err_bytes >> 8) & 0xffu);
    for (uint32_t i = 0; i < nlen; ++i) page_va[off1 + i] = (uint8_t)name[i];
    page_va[off1 + nlen] = 0u;

    if (out0_off_ret) *out0_off_ret = off2;

    out_msg->client_id = client_id;
    out_msg->tid       = client_id;
    out_msg->ctx       = ((uint64_t)(seq ? seq : 1u) << 16) | (uint64_t)(pd & 0x3u);
    out_msg->handle    = 0u;
    out_msg->sc        = QCOM_FASTRPC_SCALARS(0u, 2u, 2u);
    out_msg->addr      = iova;
    out_msg->size      = QCOM_FASTRPC_PAGE_SIZE;
    return 0;
}

static inline int qcom_fastrpc_build_invoke0(
    uint8_t *page_va, uint64_t page_pa, uint32_t seq, int32_t client_id, uint32_t pd,
    uint32_t handle, uint32_t mid, QcomFastrpcMsg *out_msg)
{
    if (!page_va || !out_msg || !qcom_fastrpc_validate_dma_range(page_pa, QCOM_FASTRPC_PAGE_SIZE)) return -1;
    for (uint32_t i = 0; i < QCOM_FASTRPC_PAGE_SIZE; ++i) page_va[i] = 0u;
    const uint64_t iova = qcom_fastrpc_iova(page_pa);

    out_msg->client_id = client_id;
    out_msg->tid       = client_id;
    out_msg->ctx       = ((uint64_t)(seq ? seq : 1u) << 16) | (uint64_t)(pd & 0x3u);
    out_msg->handle    = handle;
    out_msg->sc        = QCOM_FASTRPC_SCALARS(mid, 0u, 0u);
    out_msg->addr      = iova;
    out_msg->size      = QCOM_FASTRPC_PAGE_SIZE;
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* QCOM_FASTRPC_PROTO_H */
