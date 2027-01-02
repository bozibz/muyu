/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MuyuCdspBoard.h: SM8635 (Xiaomi Pad 7 Pro "muyu") CDSP/NPU board descriptor
 * with live-verified hardware truth and strict fail-closed validation.
 *
 * HARDWARE PROVENANCE (live SM8635 muyu Android FDT + dmesg + iomem + sysfs):
 * - Populated below: every 100% live-verified static hardware field
 *   (remoteproc-cdsp@32300000, cdsp_region@99900000, q6_cdsp_dtb_region@9ad00000,
 *    global_sync_region@82600000, remote_pid=5, IPCC 0x00406000 SPI 229 client 6,
 *    wdog SPI 578, SMEM SMP2P 94/432, SMEM GLINK 478/479/480, APPS SMMU 0x15000000,
 *    11 unprivileged dma-coherent compute CBs with ACTLR=0x303 & clamped 32-bit
 *    IOVA window, and integrated SM8635 HMX).
 * - Explicitly excluded: secure compute_cb9 (SID 0x0c09, qcom,iommu-vmid = 0x0a)
 *   is NEVER placed in the unprivileged User PD compute-CB pool.
 * - Explicitly fail-closed (0 until runtime-probed, NEVER fabricated):
 *     1. pas_cdsp, pas_cdsp_dtb (verify via live PAS_IS_SUPPORTED SMC)
 *     2. rails.{cx,mxc,nsp}_addr & boot/perf ARC levels (query runtime AOP cmd-db
 *        at 0x81c60000 for "cx.lvl", shared "mxc.lvl", single "nsp.lvl", vlvl 0x180)
 *     3. hexagon.vtcm_size_bytes & hexagon.dsp_arch_rev (query live FastRPC)
 */
#ifndef MUYU_CDSP_BOARD_H
#define MUYU_CDSP_BOARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "MuyuCdspAbi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MUYU_CDSP_MAX_COMPUTE_CBS 16u
#define MUYU_CDSP_PAGE_SIZE       4096u

/* Live-verified SM8635 ("muyu") CDSP/NPU/HMX static hardware constants */
#define MUYU_CDSP_SM8635_RPROC_PA          0x32300000ULL /* /soc/remoteproc-cdsp@32300000 */
#define MUYU_CDSP_SM8635_RPROC_SIZE        0x00010000ULL /* 64 KiB */
#define MUYU_CDSP_SM8635_REGION_PA         0x99900000ULL /* cdsp_region@99900000 (no-map) */
#define MUYU_CDSP_SM8635_REGION_SIZE       0x01400000ULL /* 20 MiB */
#define MUYU_CDSP_SM8635_DTB_REGION_PA     0x9AD00000ULL /* q6_cdsp_dtb_region@9ad00000 (no-map) */
#define MUYU_CDSP_SM8635_DTB_REGION_SIZE   0x00080000ULL /* 512 KiB */
#define MUYU_CDSP_SM8635_GLOBAL_SYNC_PA    0x82600000ULL /* global_sync_region@82600000 (no-map) */
#define MUYU_CDSP_SM8635_GLOBAL_SYNC_SIZE  0x00100000ULL /* 1 MiB */

#define MUYU_CDSP_SM8635_REMOTE_PID        5u            /* QCOM_SMEM_HOST_CDSP */
#define MUYU_CDSP_SM8635_IPCC_BASE         0x00406000ULL /* qcom,ipcc@406000 (shared SPI 229) */
#define MUYU_CDSP_SM8635_IPCC_SIZE         0x00001000ULL /* 4 KiB */
#define MUYU_CDSP_SM8635_IPCC_SPI          229u          /* GIC INTID 261 (shared w/ ADSP/AOP) */
#define MUYU_CDSP_SM8635_IPCC_CLIENT_ID    6u            /* IPCC_CLIENT_CDSP */
#define MUYU_CDSP_SM8635_IPCC_SIG_GLINK    0u
#define MUYU_CDSP_SM8635_IPCC_SIG_SMP2P    2u
#define MUYU_CDSP_SM8635_WDOG_SPI          578u          /* 0x242, GIC INTID 610 */

#define MUYU_CDSP_SM8635_SMEM_SMP2P_IN     94u           /* 0x5e (CDSP -> APPS) */
#define MUYU_CDSP_SM8635_SMEM_SMP2P_OUT    432u          /* 0x1b0 (APPS -> CDSP) */
#define MUYU_CDSP_SM8635_SMEM_GLINK_DESC   478u          /* partition (0, 5) */
#define MUYU_CDSP_SM8635_SMEM_GLINK_TX     479u          /* partition (0, 5) */
#define MUYU_CDSP_SM8635_SMEM_GLINK_RX     480u          /* partition (0, 5) */
#define MUYU_CDSP_SM8635_GLINK_FIFO_BYTES  0x4000u       /* 16 KiB */

#define MUYU_CDSP_SM8635_APPS_SMMU_PA      0x15000000ULL /* apps-smmu@15000000 (qsmmu-v500) */
#define MUYU_CDSP_SM8635_APPS_SMMU_SIZE    0x00100000ULL /* 1 MiB */
#define MUYU_CDSP_SM8635_IOVA_BASE         0x10000000u   /* DT qcom,iommu-dma-addr-pool base */
#define MUYU_CDSP_SM8635_IOVA_SIZE         0xEFFFF000u   /* DT 0xF0000000 clamped 1 page <= UINT32_MAX */
#define MUYU_CDSP_SM8635_CB_ACTLR          0x00000303u   /* DT apps_smmu qcom,actlr for CDSP SIDs */
#define MUYU_CDSP_SM8635_UNPRIV_CB_COUNT   11u           /* cb1..8, cb15..17 (excludes secure cb9) */
#define MUYU_CDSP_SM8635_SECURE_CB9_SID    0x0C09u       /* compute_cb9: secure-context-bank */
#define MUYU_CDSP_SM8635_SECURE_CB9_VMID   0x0Au         /* compute_cb9: qcom,iommu-vmid = 10 */

/* Live-verified RPMh ARC rail names & boot vlvl (addresses/hlvls resolved from runtime cmd-db) */
#define MUYU_CDSP_SM8635_RAIL_CX_NAME      "cx.lvl"
#define MUYU_CDSP_SM8635_RAIL_MXC_NAME     "mxc.lvl"     /* Shared w/ videocc/camcc/gpucc; NEVER drop */
#define MUYU_CDSP_SM8635_RAIL_NSP_NAME     "nsp.lvl"     /* Single SM8635 NSP rail */
#define MUYU_CDSP_SM8635_RAIL_BOOT_VLVL    0x180u        /* NOM (0x180) target vlvl for cmd-db lookup */

/* Compute context bank descriptor (from DT qcom,msm_fastrpc_compute_cb*). */
typedef struct {
    uint32_t cb_reg;       /* FastRPC bank tag in dsp_iova[39:32] (derived sid & 0x3f) */
    uint16_t sid;          /* APPS SMMU stream ID (0x0c01..0x0c08, 0x0c0c..0x0c0e) */
    uint16_t sid_mask;     /* APPS SMMU stream ID mask (0x0000 on SM8635 CDSP CBs) */
    uint32_t pd_type;      /* MuyuCdspPdMode (Root=0 on cb1, User=1 on cb2..8,15..17) */
    uint32_t actlr;        /* SMMU CBn_ACTLR value from DT qcom,actlr (0x303 on SM8635) */
    uint8_t  dma_coherent; /* 1 = hardware coherent (verified on SM8635 apps_smmu + all CDSP CBs) */
    uint8_t  reserved[3];
} MuyuCdspComputeCbSpec;

/* RPMh rail cmd-db addresses and ARC vote levels for CDSP startup/perf. */
typedef struct {
    uint32_t cx_addr;      /* "cx.lvl" runtime cmd-db addr (0 = unresolved, fail-closed) */
    uint32_t mxc_addr;     /* "mxc.lvl" shared rail runtime cmd-db addr (0 = unresolved) */
    uint32_t nsp_addr;     /* "nsp.lvl" runtime cmd-db addr (0 = unresolved, fail-closed) */
    uint32_t cx_boot_lvl;  /* Runtime cmd-db ARC hlvl for vlvl=0x180 (0 = unresolved) */
    uint32_t mxc_boot_lvl; /* Runtime cmd-db ARC hlvl for vlvl=0x180 (0 = unresolved) */
    uint32_t nsp_boot_lvl; /* Runtime cmd-db ARC hlvl for vlvl=0x180 (0 = unresolved) */
    uint32_t nsp_perf_lvl; /* Runtime cmd-db ARC hlvl for perf boost (0 = use boot lvl) */
    uint32_t reserved;
} MuyuCdspRailTable;

/* Hexagon VTCM and HMX accelerator descriptors. */
typedef struct {
    uint64_t vtcm_size_bytes; /* Runtime-queried via FastRPC (0 = unprobed) */
    uint64_t hmx_region_pa;   /* Standalone HMX carveout PA (0 when hmx_integrated == 1) */
    uint64_t hmx_region_size; /* Standalone HMX carveout size (0 when hmx_integrated == 1) */
    uint32_t hmx_pas_id;      /* Standalone HMX PAS ID (0 when hmx_integrated == 1) */
    uint32_t dsp_arch_rev;    /* Runtime-queried via FastRPC (0 = unprobed) */
    uint8_t  hmx_present;     /* 1 = HMX present (SM8635 nsphmx-0/1 verified in live FDT) */
    uint8_t  hmx_integrated;  /* 1 = integrated in CDSP PAS/carveout (SM8635: no hmx.mdt) */
    uint8_t  reserved[6];
} MuyuCdspHexagonSpec;

/* Complete SM8635 ("muyu") CDSP board hardware table. */
typedef struct MuyuCdspBoardConfig {
    /* PAS identifiers (runtime-probed via PAS_IS_SUPPORTED SMC; 0 = fail-closed) */
    uint32_t pas_cdsp;                /* Runtime-probed (0 = unresolved, fail-closed) */
    uint32_t pas_cdsp_dtb;            /* Runtime-probed (0 = unresolved, fail-closed) */

    /* Remoteproc MMIO & reserved-memory carveouts (100% live-verified) */
    uint64_t remoteproc_pa;           /* remoteproc-cdsp@32300000 base PA */
    uint64_t remoteproc_size;         /* remoteproc-cdsp MMIO size (0x10000) */
    uint64_t cdsp_region_pa;          /* cdsp_region@99900000 base PA */
    uint64_t cdsp_region_size;        /* cdsp_region size (0x01400000, 20 MiB) */
    uint64_t q6_cdsp_dtb_region_pa;   /* q6_cdsp_dtb_region@9ad00000 base PA */
    uint64_t q6_cdsp_dtb_region_size; /* q6_cdsp_dtb_region size (0x00080000, 512 KiB) */
    uint64_t global_sync_pa;          /* global_sync_region@82600000 base PA */
    uint64_t global_sync_size;        /* global_sync_region size (0x00100000, 1 MiB) */

    /* IPCC & SMEM/GLINK transport identifiers (100% live-verified) */
    uint64_t ipcc_base;               /* Shared qcom,ipcc@406000 MMIO PA */
    uint32_t ipcc_spi;                /* Shared IPCC GIC SPI (229, INTID 261) */
    uint32_t wdog_spi;                /* CDSP watchdog GIC SPI (578, INTID 610) */
    uint32_t remote_pid;              /* SMEM host PID for CDSP (5) */
    uint32_t ipcc_client_id;          /* IPCC client ID for CDSP (6) */
    uint32_t ipcc_sig_glink;          /* IPCC GLINK signal (0) */
    uint32_t ipcc_sig_smp2p;          /* IPCC SMP2P signal (2) */
    uint32_t smem_smp2p_in_item;      /* SMEM SMP2P inbound item (94 / 0x5e) */
    uint32_t smem_smp2p_out_item;     /* SMEM SMP2P outbound item (432 / 0x1b0) */
    uint32_t smem_glink_desc_item;    /* SMEM GLINK descriptor item (478) */
    uint32_t smem_glink_tx_item;      /* SMEM GLINK TX FIFO item (479) */
    uint32_t smem_glink_rx_item;      /* SMEM GLINK RX FIFO item (480) */
    uint32_t glink_fifo_bytes;        /* GLINK FIFO length (0x4000, 16 KiB) */

    /* APPS SMMU & unprivileged compute context banks (100% live-verified) */
    uint64_t apps_smmu_pa;            /* APPS SMMU MMIO PA (0x15000000) */
    uint64_t apps_smmu_size;          /* APPS SMMU MMIO size (0x00100000, 1 MiB) */
    uint32_t iova_base;               /* 32-bit IOVA pool base (0x10000000) */
    uint32_t iova_size;               /* Clamped 32-bit IOVA pool size (0xEFFFF000) */
    uint32_t compute_cb_count;        /* Number of valid entries in compute_cbs (11) */
    uint32_t reserved_pad;
    MuyuCdspComputeCbSpec compute_cbs[MUYU_CDSP_MAX_COMPUTE_CBS];

    /* RPMh rails (runtime cmd-db) & Hexagon/HMX specs */
    MuyuCdspRailTable   rails;
    MuyuCdspHexagonSpec hexagon;

#ifdef __cplusplus
    bool isConfigured() const;
    bool isHmxConfigured() const;
#endif
} MuyuCdspBoardConfig;

static inline bool muyu_cdsp_range_valid_page_aligned(uint64_t base, uint64_t size)
{
    if (base == 0ULL || size == 0ULL) return false;
    if ((base & (MUYU_CDSP_PAGE_SIZE - 1ULL)) != 0ULL) return false;
    if ((size & (MUYU_CDSP_PAGE_SIZE - 1ULL)) != 0ULL) return false;
    if (size > (UINT64_MAX - base)) return false;
    return true;
}

static inline bool muyu_cdsp_ranges_overlap(uint64_t a_base, uint64_t a_size,
                                            uint64_t b_base, uint64_t b_size)
{
    const uint64_t a_end = a_base + a_size;
    const uint64_t b_end = b_base + b_size;
    return (a_base < b_end) && (b_base < a_end);
}

static inline bool muyu_cdsp_board_is_hmx_configured(const MuyuCdspBoardConfig *cfg)
{
    if (!cfg || !cfg->hexagon.hmx_present) return false;
    if (cfg->hexagon.hmx_integrated) {
        /*
         * Integrated SM8635 HMX (nsphmx-0/1): no separate HMX PAS or carveout;
         * HMX is brought up inside cdsp.mdt/cdsp_dtb.mdt on nsp.lvl, so it
         * remains fail-closed until runtime pas_cdsp and cdsp_region are valid.
         */
        if (cfg->hexagon.hmx_pas_id != 0u ||
            cfg->hexagon.hmx_region_pa != 0ULL ||
            cfg->hexagon.hmx_region_size != 0ULL) {
            return false;
        }
        return cfg->pas_cdsp != 0u &&
               muyu_cdsp_range_valid_page_aligned(cfg->cdsp_region_pa,
                                                  cfg->cdsp_region_size);
    }
    if (cfg->hexagon.hmx_pas_id == 0u) return false;
    if (!muyu_cdsp_range_valid_page_aligned(cfg->hexagon.hmx_region_pa,
                                            cfg->hexagon.hmx_region_size)) {
        return false;
    }
    return true;
}

/*
 * Fail-closed validation of a board descriptor.
 * Returns true ONLY when every mandatory PAS, remoteproc/carveout, IPC/SMEM,
 * SMMU, unprivileged compute-CB, and runtime RPMh rail field has been
 * populated with non-zero, non-overlapping, aligned values.
 */
static inline bool muyu_cdsp_board_is_configured(const MuyuCdspBoardConfig *cfg)
{
    if (!cfg) return false;

    /* 1. PAS IDs must be populated (runtime-probed) and distinct */
    if (cfg->pas_cdsp == 0u || cfg->pas_cdsp_dtb == 0u ||
        cfg->pas_cdsp == cfg->pas_cdsp_dtb) {
        return false;
    }

    /* 2. Remoteproc MMIO & carveout regions must be page-aligned, non-overflowing, and disjoint */
    if (!muyu_cdsp_range_valid_page_aligned(cfg->remoteproc_pa, cfg->remoteproc_size)) {
        return false;
    }
    if (!muyu_cdsp_range_valid_page_aligned(cfg->cdsp_region_pa, cfg->cdsp_region_size)) {
        return false;
    }
    if (!muyu_cdsp_range_valid_page_aligned(cfg->q6_cdsp_dtb_region_pa,
                                            cfg->q6_cdsp_dtb_region_size)) {
        return false;
    }
    if (!muyu_cdsp_range_valid_page_aligned(cfg->global_sync_pa, cfg->global_sync_size)) {
        return false;
    }
    if (muyu_cdsp_ranges_overlap(cfg->cdsp_region_pa, cfg->cdsp_region_size,
                                 cfg->q6_cdsp_dtb_region_pa, cfg->q6_cdsp_dtb_region_size)) {
        return false;
    }
    if (muyu_cdsp_ranges_overlap(cfg->global_sync_pa, cfg->global_sync_size,
                                 cfg->cdsp_region_pa, cfg->cdsp_region_size) ||
        muyu_cdsp_ranges_overlap(cfg->global_sync_pa, cfg->global_sync_size,
                                 cfg->q6_cdsp_dtb_region_pa, cfg->q6_cdsp_dtb_region_size)) {
        return false;
    }

    /* 3. IPC / IPCC / SMEM / GLINK descriptors */
    if (cfg->ipcc_base == 0ULL || (cfg->ipcc_base & (MUYU_CDSP_PAGE_SIZE - 1ULL)) != 0ULL) {
        return false;
    }
    if (cfg->ipcc_spi == 0u || cfg->wdog_spi == 0u) return false;
    if (cfg->remote_pid == 0u || cfg->ipcc_client_id == 0u) return false;
    if (cfg->smem_smp2p_in_item == 0u || cfg->smem_smp2p_out_item == 0u) return false;
    if (cfg->smem_glink_desc_item == 0u || cfg->smem_glink_tx_item == 0u ||
        cfg->smem_glink_rx_item == 0u || cfg->glink_fifo_bytes == 0u) {
        return false;
    }
    if ((cfg->glink_fifo_bytes & (cfg->glink_fifo_bytes - 1u)) != 0u) {
        return false; /* GLINK FIFO size must be power-of-two */
    }

    /* 4. APPS SMMU & 32-bit IOVA window */
    if (!muyu_cdsp_range_valid_page_aligned(cfg->apps_smmu_pa, cfg->apps_smmu_size)) {
        return false;
    }
    if (cfg->iova_base == 0u || cfg->iova_size == 0u) return false;
    if ((cfg->iova_base & (MUYU_CDSP_PAGE_SIZE - 1u)) != 0u ||
        (cfg->iova_size & (MUYU_CDSP_PAGE_SIZE - 1u)) != 0u) {
        return false;
    }
    if ((uint64_t)cfg->iova_base + (uint64_t)cfg->iova_size > 0xFFFFFFFFULL) {
        return false;
    }

    /* 5. Compute context banks: >= 1 valid entry, unique cb_reg & SID, no secure cb9 */
    if (cfg->compute_cb_count == 0u || cfg->compute_cb_count > MUYU_CDSP_MAX_COMPUTE_CBS) {
        return false;
    }
    for (uint32_t i = 0u; i < cfg->compute_cb_count; ++i) {
        const MuyuCdspComputeCbSpec *cb = &cfg->compute_cbs[i];
        if (cb->cb_reg == 0u || cb->sid == 0u) return false;
        if (cb->sid == MUYU_CDSP_SM8635_SECURE_CB9_SID) return false;
        for (uint32_t j = 0u; j < i; ++j) {
            if (cfg->compute_cbs[j].cb_reg == cb->cb_reg) return false;
            if (cfg->compute_cbs[j].sid == cb->sid) return false;
        }
    }

    /* 6. RPMh rails must have distinct runtime cmd-db addresses and non-zero boot levels */
    if (cfg->rails.cx_addr == 0u || cfg->rails.mxc_addr == 0u || cfg->rails.nsp_addr == 0u) {
        return false;
    }
    if (cfg->rails.cx_addr == cfg->rails.mxc_addr ||
        cfg->rails.cx_addr == cfg->rails.nsp_addr ||
        cfg->rails.mxc_addr == cfg->rails.nsp_addr) {
        return false;
    }
    if (cfg->rails.cx_boot_lvl == 0u || cfg->rails.mxc_boot_lvl == 0u ||
        cfg->rails.nsp_boot_lvl == 0u) {
        return false;
    }

    /* 7. Optional HMX consistency: integrated or standalone must be internally consistent */
    if (!cfg->hexagon.hmx_present && cfg->hexagon.hmx_integrated) {
        return false;
    }
    if (cfg->hexagon.hmx_present && !muyu_cdsp_board_is_hmx_configured(cfg)) {
        return false;
    }

    return true;
}

/*
 * Default SM8635 ("muyu") board table:
 * Populates every 100% live-verified static hardware field from the live Android
 * FDT / dmesg / iomem audit while explicitly leaving the 4 runtime-probed fields
 * (pas_cdsp, pas_cdsp_dtb, rails.* from cmd-db, vtcm_size_bytes/dsp_arch_rev) at
 * 0 so muyu_cdsp_board_is_configured() fails closed until runtime resolution.
 */
static inline MuyuCdspBoardConfig muyu_cdsp_board_default_sm8635(void)
{
    MuyuCdspBoardConfig cfg;
    uint8_t *p = (uint8_t *)&cfg;
    for (size_t i = 0u; i < sizeof(cfg); ++i) p[i] = 0u;

    /* 1. Runtime-probed PAS IDs remain 0 (fail-closed until PAS_IS_SUPPORTED probe) */
    cfg.pas_cdsp     = 0u;
    cfg.pas_cdsp_dtb = 0u;

    /* 2. Live-verified remoteproc MMIO & reserved-memory carveouts */
    cfg.remoteproc_pa           = MUYU_CDSP_SM8635_RPROC_PA;
    cfg.remoteproc_size         = MUYU_CDSP_SM8635_RPROC_SIZE;
    cfg.cdsp_region_pa          = MUYU_CDSP_SM8635_REGION_PA;
    cfg.cdsp_region_size        = MUYU_CDSP_SM8635_REGION_SIZE;
    cfg.q6_cdsp_dtb_region_pa   = MUYU_CDSP_SM8635_DTB_REGION_PA;
    cfg.q6_cdsp_dtb_region_size = MUYU_CDSP_SM8635_DTB_REGION_SIZE;
    cfg.global_sync_pa          = MUYU_CDSP_SM8635_GLOBAL_SYNC_PA;
    cfg.global_sync_size        = MUYU_CDSP_SM8635_GLOBAL_SYNC_SIZE;

    /* 3. Live-verified IPC / IPCC / SMEM / GLINK bindings */
    cfg.ipcc_base            = MUYU_CDSP_SM8635_IPCC_BASE;
    cfg.ipcc_spi             = MUYU_CDSP_SM8635_IPCC_SPI;
    cfg.wdog_spi             = MUYU_CDSP_SM8635_WDOG_SPI;
    cfg.remote_pid           = MUYU_CDSP_SM8635_REMOTE_PID;
    cfg.ipcc_client_id       = MUYU_CDSP_SM8635_IPCC_CLIENT_ID;
    cfg.ipcc_sig_glink       = MUYU_CDSP_SM8635_IPCC_SIG_GLINK;
    cfg.ipcc_sig_smp2p       = MUYU_CDSP_SM8635_IPCC_SIG_SMP2P;
    cfg.smem_smp2p_in_item   = MUYU_CDSP_SM8635_SMEM_SMP2P_IN;
    cfg.smem_smp2p_out_item  = MUYU_CDSP_SM8635_SMEM_SMP2P_OUT;
    cfg.smem_glink_desc_item = MUYU_CDSP_SM8635_SMEM_GLINK_DESC;
    cfg.smem_glink_tx_item   = MUYU_CDSP_SM8635_SMEM_GLINK_TX;
    cfg.smem_glink_rx_item   = MUYU_CDSP_SM8635_SMEM_GLINK_RX;
    cfg.glink_fifo_bytes     = MUYU_CDSP_SM8635_GLINK_FIFO_BYTES;

    /* 4. Live-verified APPS SMMU & 11 unprivileged dma-coherent compute CBs
     *    (explicitly excludes secure compute_cb9 SID 0x0c09 / VMID 0x0a) */
    cfg.apps_smmu_pa     = MUYU_CDSP_SM8635_APPS_SMMU_PA;
    cfg.apps_smmu_size   = MUYU_CDSP_SM8635_APPS_SMMU_SIZE;
    cfg.iova_base        = MUYU_CDSP_SM8635_IOVA_BASE;
    cfg.iova_size        = MUYU_CDSP_SM8635_IOVA_SIZE;
    cfg.compute_cb_count = MUYU_CDSP_SM8635_UNPRIV_CB_COUNT;

    static const uint16_t kUnprivSids[MUYU_CDSP_SM8635_UNPRIV_CB_COUNT] = {
        0x0C01u, 0x0C02u, 0x0C03u, 0x0C04u,
        0x0C05u, 0x0C06u, 0x0C07u, 0x0C08u,
        /* 0x0C09 (secure compute_cb9, vmid=0x0a) intentionally excluded */
        0x0C0Cu, 0x0C0Du, 0x0C0Eu,
    };
    for (uint32_t i = 0u; i < MUYU_CDSP_SM8635_UNPRIV_CB_COUNT; ++i) {
        const uint16_t sid = kUnprivSids[i];
        cfg.compute_cbs[i].cb_reg       = (uint32_t)(sid & 0x3Fu);
        cfg.compute_cbs[i].sid          = sid;
        cfg.compute_cbs[i].sid_mask     = 0x0000u;
        cfg.compute_cbs[i].pd_type      = (i == 0u) ? (uint32_t)MuyuCdspPdRoot
                                                    : (uint32_t)MuyuCdspPdUser;
        cfg.compute_cbs[i].actlr        = MUYU_CDSP_SM8635_CB_ACTLR;
        cfg.compute_cbs[i].dma_coherent = 1u;
    }

    /* 5. Runtime cmd-db RPMh rail addresses & ARC levels remain 0 (fail-closed) */
    /* cfg.rails.* == 0u */

    /* 6. Live-verified integrated SM8635 HMX; runtime-queried VTCM/arch remain 0 */
    cfg.hexagon.vtcm_size_bytes = 0ULL;
    cfg.hexagon.dsp_arch_rev    = 0u;
    cfg.hexagon.hmx_present     = 1u;
    cfg.hexagon.hmx_integrated  = 1u;
    cfg.hexagon.hmx_pas_id      = 0u;
    cfg.hexagon.hmx_region_pa   = 0ULL;
    cfg.hexagon.hmx_region_size = 0ULL;

    return cfg;
}

#ifdef __cplusplus
}

inline bool MuyuCdspBoardConfig::isConfigured() const
{
    return muyu_cdsp_board_is_configured(this);
}

inline bool MuyuCdspBoardConfig::isHmxConfigured() const
{
    return muyu_cdsp_board_is_hmx_configured(this);
}
#endif

#endif /* MUYU_CDSP_BOARD_H */
