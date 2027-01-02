/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 xiaomipad7pro-macos contributors. */
/*
 * Xiaomi Pad 7 Pro (muyu, SM8635 / cliffs) SLPI/SSC/ADSP sensor subsystem
 * constants, extracted directly from live FDT (muyu-live-fdt.dtb).
 *
 * IMPORTANT: SM8635 does NOT have a separate slpi_pas remoteproc node.
 * Sensors run on the ADSP (adsp_pas: remoteproc-adsp@03000000) using the
 * adspslpi_region@9d400000 carveout and qcom,fastrpc-adsp-sensors-pdr.
 */
#ifndef MUYU_SENSORS_BOARD_H
#define MUYU_SENSORS_BOARD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- ADSP / SLPI remoteproc (DT: adsp_pas: remoteproc-adsp@03000000) ---- */
#define MUYU_ADSP_PAS_BASE              0x03000000ULL
#define MUYU_ADSP_PAS_SIZE              0x00010000ULL
#define MUYU_ADSP_REMOTE_PID            2u              /* glink-edge qcom,remote-pid = <0x02> */
#define MUYU_ADSP_GLINK_LABEL           "lpass"
#define MUYU_ADSP_QRTR_CHANNEL          "IPCRTR"
#define MUYU_ADSP_FASTRPC_CHANNEL       "fastrpcglink-apps-dsp"

/* Reserved memory regions (DT: reserved-memory) */
#define MUYU_ADSPSLPI_MEM_PHYS          0x9d400000ULL   /* adspslpi_region@9d400000 */
#define MUYU_ADSPSLPI_MEM_SIZE          0x04500000ULL   /* 69 MiB */
#define MUYU_Q6_ADSP_DTB_PHYS           0xa1900000ULL   /* q6_adsp_dtb_region@a1900000 */
#define MUYU_Q6_ADSP_DTB_SIZE           0x00080000ULL   /* 512 KiB */

/* Shared IPC / platform infrastructure (DT) */
#define MUYU_CMD_DB_PHYS                0x81c60000ULL   /* aop_cmd_db_region@81c60000 */
#define MUYU_CMD_DB_SIZE                0x00020000ULL
#define MUYU_SMEM_PHYS                  0x81d00000ULL   /* smem_region@81d00000 */
#define MUYU_SMEM_SIZE                  0x00200000ULL
#define MUYU_IPCC_BASE                  0x00406000ULL   /* qcom,ipcc@406000 */
#define MUYU_IPCC_CLIENT_ADSP           3u              /* adsp_smem mbox <0x17b 0x03 0x00> */
#define MUYU_IPCC_CLIENT_SLPI           4u              /* ipcc-self-ping-slpi <0x17b 0x04 0x03> */
#define MUYU_APPS_SMMU_BASE             0x15000000ULL   /* apps_smmu: apps-smmu@15000000 */

/* FastRPC sensors PD compute context bank (DT: qcom,msm_fastrpc_compute_cb12) */
#define MUYU_SENSORS_PD_TYPE            2u              /* pd-type = <0x02> (SENSORS_PD) */
#define MUYU_SENSORS_SMMU_SID_A         0x1005u         /* mask 0x80 */
#define MUYU_SENSORS_SMMU_SID_A_MASK    0x80u
#define MUYU_SENSORS_SMMU_SID_B         0x1045u         /* mask 0x20 */
#define MUYU_SENSORS_SMMU_SID_B_MASK    0x20u
#define MUYU_SENSORS_IOVA_BASE          0x10000000ULL
#define MUYU_SENSORS_IOVA_SIZE          0xf0000000ULL

/* Well-known Qualcomm QMI service IDs */
#define MUYU_QMI_SVC_SERVREG_LOCATOR    0x0042u         /* 66 */
#define MUYU_QMI_SVC_SERVREG_NOTIF      0x0043u         /* 67 */
#define MUYU_QMI_SVC_SNS_CLIENT         0x0190u         /* 400 (qcom,no-wake-svc = <0x190>) */
#define MUYU_QMI_SVC_TFTP_RFS           0x1000u         /* 4096 */

/* Standard SSC/SEE message IDs (SNS Client API v01) */
#define MUYU_QMI_SNS_CLIENT_REQ         0x0020u
#define MUYU_SNS_MSG_DISABLE            10u
#define MUYU_SNS_MSG_SUID_LOOKUP        512u
#define MUYU_SNS_MSG_SET_CLIENT_CONFIG  513u
#define MUYU_SNS_MSG_ON_CHANGE_CONFIG   514u
#define MUYU_SNS_MSG_ACCEL_EVENT        1025u
#define MUYU_SNS_MSG_ALS_EVENT          1025u
#define MUYU_SNS_MSG_SUID_EVENT         768u
#define MUYU_SNS_MSG_ERROR_EVENT        130u

#ifdef __cplusplus
}
#endif

#endif /* MUYU_SENSORS_BOARD_H */
