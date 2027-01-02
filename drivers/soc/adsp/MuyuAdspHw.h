// SPDX-License-Identifier: BSD-2-Clause-Patent
// Verified SM8635 (cliffs / Xiaomi Pad 7 Pro "muyu") ADSP, SMEM, SMP2P, IPCC, AOSS QMP,
// Apps RSC DRV-2, and AOP cmd-db hardware constants extracted from muyu-stock-dtb.dtb and
// muyu-memory.json.
#pragma once
#include <stdint.h>

#define MUYU_ADSP_SMEM 0x81d00000ULL
#define MUYU_ADSP_SMEM_SIZE 0x200000U

#define MUYU_ADSP_MUTEX 0x01f43000ULL // tcsr_mutex@1f40000 stride 0x1000 hwlock 3

#define MUYU_ADSP_IPCC 0x00406000ULL
#define MUYU_ADSP_IPCC_SPI 229U
#define MUYU_ADSP_IPCC_INTID (MUYU_ADSP_IPCC_SPI + 32U) // 261
#define MUYU_ADSP_IPCC_CLIENT_AOP 0U
#define MUYU_ADSP_IPCC_CLIENT_LPASS 3U
#define MUYU_ADSP_IPCC_CLIENT_CDSP 6U
#define MUYU_ADSP_IPCC_SIG_GLINK_QMP 0U
#define MUYU_ADSP_IPCC_SIG_SMP2P 2U

#define MUYU_ADSP_AOSS 0x0c300000ULL
#define MUYU_ADSP_AOSS_SIZE 0x400U

#define MUYU_ADSP_RSC_DRV 0x17a20000ULL // apps_rsc DRV-2
#define MUYU_ADSP_CMD_DB 0x81c60000ULL
#define MUYU_ADSP_CMD_DB_SIZE 0x20000U

// Carveouts verified outside XNU RAM window in muyu-memory.json (gap 0x9d3f0000..0xa1980000)
#define MUYU_ADSP_IMAGE_BASE 0x9d400000ULL
#define MUYU_ADSP_IMAGE_SIZE 0x4500000U // adspslpi_region (69 MiB)
#define MUYU_ADSP_DTB_BASE 0xa1900000ULL
#define MUYU_ADSP_DTB_SIZE 0x80000U     // q6_adsp_dtb_region (512 KiB)

#define MUYU_ADSP_PAS_ADSP 1U
#define MUYU_ADSP_PAS_DTB 36U // 0x24
#define MUYU_ADSP_REMOTE_PID 2U

#define MUYU_ADSP_ITEM_SMP2P_IN 443U
#define MUYU_ADSP_ITEM_SMP2P_OUT 429U
#define MUYU_ADSP_ITEM_CRASH 423U
#define MUYU_ADSP_ITEM_GLINK_DESC 478U
#define MUYU_ADSP_ITEM_GLINK_TX 479U
#define MUYU_ADSP_ITEM_GLINK_RX 480U
#define MUYU_ADSP_GLINK_FIFO 0x4000U

#define MUYU_ADSP_SMP2P_FATAL (1U << 0)
#define MUYU_ADSP_SMP2P_READY (1U << 1)
#define MUYU_ADSP_SMP2P_HANDOVER (1U << 2)
#define MUYU_ADSP_SMP2P_STOP_ACK (1U << 3)
