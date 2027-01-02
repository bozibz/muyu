// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-only harness for wifi-qwz-rxdma.py. Synthetic ring handles 0,1,2,3.
// RXDMA_BUF has no host2rxdma MSI group and RXDMA_DST has no MSI group.
#define HAL_SRNG_SW2RXDMA_BUF0 0
#define HAL_SRNG_SW2RXDMA_BUF1 1
struct hal_srng { unsigned idx; };
struct ring { unsigned ring_id; };
struct qwz_dp {
    struct { struct ring refill_buf_ring; } rx_refill_buf_ring;
    struct ring rx_mac_buf_ring[2], rxdma_err_dst_ring[1];
    int eid;
};
struct qwz_softc {
    struct { int rx_mac_buf_ring, num_rxmda_per_pdev, num_rxdma_dst_ring; } hw_params;
    struct { unsigned hal_desc_sz; struct hal_srng srng_list[4]; } hal;
    struct { const char *dv_xname; } sc_dev;
    struct qwz_dp dp;
    int htc;
};
struct mbuf { size_t bytes; uint8_t buf[256]; };
#define mtod(m,t) ((t)((m)->buf))
static struct mbuf *qwz_htc_alloc_mbuf(size_t n)
{
    static struct mbuf m;
    if (n + sizeof(struct ath12k_htc_hdr) > sizeof m.buf) return NULL;
    memset(&m, 0, sizeof m);
    m.bytes = n;
    return &m;
}
static void m_freem(struct mbuf *m) {}
static int qwz_htc_send(int *htc, int eid, struct mbuf *m)
{
    printf("htt");
    for (size_t i = 0; i < m->bytes; i += 4) {
        uint32_t word;
        memcpy(&word, m->buf + sizeof(struct ath12k_htc_hdr) + i, sizeof word);
        printf(" %08x", word);
    }
    puts("");
    return 0;
}
static unsigned qwz_hal_srng_get_entrysize(struct qwz_softc *s, unsigned type)
{
    return type == HAL_RXDMA_BUF ? sizeof(struct hal_wbm_buffer_ring) : sizeof(struct hal_reo_entrance_ring);
}
// Metadata from qwz_dp_rx_alloc, qwz_dp_srng_setup and qwz_hal_srng_setup.
// Pointers are synthetic, deliberately distinct, and never dereferenced.
static void qwz_hal_srng_get_params(struct qwz_softc *s, struct hal_srng *r, struct hal_srng_params *p)
{
    p->ring_base_paddr = 0x100000 + r->idx * 0x10000;
    if (r->idx == 3) {
        p->num_entries = DP_RXDMA_ERR_DST_RING_SIZE;
        p->intr_batch_cntr_thres_entries = HAL_SRNG_INT_BATCH_THRESHOLD_OTHER;
        p->intr_timer_thres_us = HAL_SRNG_INT_TIMER_THRESHOLD_OTHER;
    } else {
        p->num_entries = r->idx ? 2048 : DP_RXDMA_BUF_RING_SIZE;
        p->intr_timer_thres_us = HAL_SRNG_INT_TIMER_THRESHOLD_RX;
        p->flags = HAL_SRNG_FLAGS_LOW_THRESH_INTR_EN;
        p->low_threshold = (p->num_entries >> 3) * (sizeof(struct hal_wbm_buffer_ring) / 4);
    }
}
static uint64_t qwz_hal_srng_get_hp_addr(struct qwz_softc *s, struct hal_srng *r) { return 0x8000 + r->idx * 8; }
static uint64_t qwz_hal_srng_get_tp_addr(struct qwz_softc *s, struct hal_srng *r) { return 0x8004 + r->idx * 8; }
