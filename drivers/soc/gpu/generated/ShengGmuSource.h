/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Board-verified SM8635 (cliffs / muyu) Adreno 735 (gen7_11_0) GMU inputs.
 * Every window address and size is verified against the SM8635 (muyu) live FDT. */
#include <stdint.h>
#include <stddef.h>
#define REG_GMU_CM3_ITCM_START UINT32_C(0x1b400)
#define REG_GMU_CM3_DTCM_START UINT32_C(0x1c400)
#define REG_GMU_CM3_SYSRESET UINT32_C(0x1f800)
#define REG_GMU_CM3_BOOT_CONFIG UINT32_C(0x1f801)
#define REG_GMU_CM3_FW_INIT_RESULT UINT32_C(0x1f81c)
#define REG_GMU_CM3_CFG UINT32_C(0x1f82d)
#define REG_GMU_HFI_QTBL_ADDR UINT32_C(0x1f985)
#define REG_GMU_HFI_QTBL_INFO UINT32_C(0x1f984)
#define REG_GMU_HFI_CTRL_INIT UINT32_C(0x1f986)
#define REG_GMU_HFI_CTRL_STATUS UINT32_C(0x1f980)
#define REG_GMU_HOST2GMU_INTR_SET UINT32_C(0x1f994)
#define REG_GMU_SYS_BUS_CONFIG UINT32_C(0x1f40f)
#define REG_GMU_ICACHE_CONFIG UINT32_C(0x1f400)
#define REG_GMU_DCACHE_CONFIG UINT32_C(0x1f401)
#define REG_GMU_AHB_FENCE_RANGE_0 UINT32_C(0x23b11)
#define REG_GMU_GMU2HOST_INTR_INFO UINT32_C(0x1f992)
#define REG_GMU_AO_HOST_INTERRUPT_STATUS UINT32_C(0x23b05)
#define REG_GPU_GMU_CX_GMU_CX_FALNEXT_INTF UINT32_C(0x1f8f1)
#define REG_GPU_GMU_CX_GMU_CX_FAL_INTF UINT32_C(0x1f8f0)
#define REG_GMU_GENERAL_8 UINT32_C(0x1f9cd)
#define REG_GMU_GENERAL_9 UINT32_C(0x1f9ce)
#define REG_GMU_GENERAL_10 UINT32_C(0x1f9cf)
#define REG_GPU_RSCC_RSC_STATUS0_DRV0 UINT32_C(0x4)
#define REG_RSCC_PDC_SLAVE_ID_DRV0 UINT32_C(0xb)
#define REG_RSCC_HIDDEN_TCS_CMD0_ADDR UINT32_C(0xd)
#define REG_RSCC_HIDDEN_TCS_CMD0_DATA UINT32_C(0xe)
#define REG_RSCC_OVERRIDE_START_ADDR UINT32_C(0x100)
#define REG_RSCC_PDC_SEQ_START_ADDR UINT32_C(0x8)
#define REG_RSCC_PDC_MATCH_VALUE_LO UINT32_C(0x9)
#define REG_RSCC_PDC_MATCH_VALUE_HI UINT32_C(0xa)
#define REG_RSCC_SEQ_BUSY_DRV0 UINT32_C(0x101)
#define REG_RSCC_SEQ_MEM_0_DRV0_A740 UINT32_C(0x154)
#define REG_CX_MISC_TCM_RET_CNTL UINT32_C(0x39)
#define REG_GBIF_QSB_SIDE0 UINT32_C(0x3c03)
#define REG_PDC_GPU_SEQ_START_ADDR UINT32_C(0x1148)
#define REG_PDC_GPU_ENABLE_PDC UINT32_C(0x1140)
#define SHENG_GMU_CHIP_ID UINT32_C(0x43030b00)
#define SHENG_GMU_FW_CHIP_ID UINT32_C(0x70b0000)
#define SHENG_GMU_CORE_GPU_DELTA 0x68000u
#define SHENG_GMU_FIRMWARE_BYTES 80680u
#define SHENG_GMU_AO_FATAL_MASK 0x29u
#define SHENG_GMU_CM3_FATAL_MASK 0x800000u
static const uint8_t sheng_gmu_firmware_sha256[32] = {
    0x43, 0x5c, 0x7b, 0xac, 0x9a, 0x32, 0x8b, 0x8a,
    0x10, 0x0d, 0xf9, 0x30, 0xb8, 0x4b, 0x65, 0xb4,
    0xd5, 0x79, 0xe4, 0x2b, 0xe4, 0x47, 0x85, 0xd0,
    0xe6, 0x0e, 0x37, 0x29, 0x29, 0x1b, 0xb8, 0x64
};
static const uint64_t sheng_gmu_window_physical[5] = {
    0x3d68000, 0x3d50000, 0xb280000, 0x3d00000, 0x3d9e000
};
static const size_t sheng_gmu_window_bytes[5] = {
    0x37000, 0x10000, 0x10000, 0x40000, 0x1000
};
typedef struct { unsigned window; size_t byte_offset; uint32_t value; } ShengGmuSetupWrite;
#define SHENG_GMU_RSC_SETUP_COUNT 19u
static const ShengGmuSetupWrite sheng_gmu_rsc_setup[19] = {
    {1, 0x10, 0x1000000},
    {1, 0x2c, 0x1},
    {1, 0x38, 0x0},
    {1, 0x34, 0x0},
    {1, 0x40, 0x0},
    {1, 0x3c, 0x0},
    {1, 0x48, 0x80000021},
    {1, 0x44, 0x0},
    {1, 0x400, 0x0},
    {1, 0x20, 0x4520},
    {1, 0x24, 0x4510},
    {1, 0x28, 0x4514},
    {1, 0x550, 0xeaaae5a0},
    {1, 0x554, 0xe1a1ebab},
    {1, 0x558, 0xa2e0a581},
    {1, 0x55c, 0xecac82e2},
    {1, 0x560, 0x20edad},
    {2, 0x4520, 0x0},
    {2, 0x4500, 0x80000001},
};
