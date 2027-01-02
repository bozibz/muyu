// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8635 ("cliffs") / Xiaomi Pad 7 Pro (muyu) UFS hardware constants.
// Physical host/SMMU/SPI/stream verified from target unit live /sys/firmware/fdt;
// cliffs GCC UFS clock offsets (0x77000 / 0x9e000 relative to GCC_BASE 0x100000)
// verified directly from target unit stock gcc-cliffs.ko and live /sys/firmware/fdt
// (/soc/qcom,gdsc@177004 -> 0x100000 + 0x77004, /soc/qcom,gdsc@19e000 -> 0x100000 + 0x9e000).
#ifndef NATIVE_UFS_GCC_UFS_H
#define NATIVE_UFS_GCC_UFS_H

#define GCC_BASE                       0x00100000ULL
#define UFS_PHY_BASE                   0x01d80000ULL
#define UFS_PHY_SIZE                   0x2000ULL
#define UFS_HC_BASE                    0x01d84000ULL
#define UFS_HC_SIZE                    0x3000ULL
// Live/stock FDT: ufsphy_mem@1d80000 resets = <0x1a6 0x00> where 0x1a6 is ufshc@1d84000
// (NOT GCC); cell 0 is UFSHC REG_UFS_CFG1 (0xdc) bit 1 (UFS_PHY_SOFT_RESET).
#define UFS_HC_REG_CFG1                0xdcU
#define UFS_HC_CFG1_PHY_SOFT_RESET     (1U << 1)

#define GCC_UFS_PHY_GDSCR              0x77004U
#define GCC_UFS_MEM_PHY_GDSCR          0x9e000U
#define GCC_UFS_PAGE_OFFSET            (GCC_UFS_PHY_GDSCR & ~0xfffU)

#define GCC_UFS_PHY_AXI_ENABLE         0x77018U
#define GCC_UFS_PHY_AHB_ENABLE         0x77024U
#define GCC_UFS_PHY_TX_SYMBOL0_ENABLE  0x77028U
#define GCC_UFS_PHY_RX_SYMBOL0_ENABLE  0x7702cU
#define GCC_UFS_PHY_UNIPRO_CORE_ENABLE 0x77068U
#define GCC_UFS_PHY_ICE_CORE_ENABLE    0x77074U
#define GCC_UFS_PHY_PHY_AUX_ENABLE     0x770b0U
#define GCC_UFS_PHY_RX_SYMBOL1_ENABLE  0x770ccU
// gcc_aggre_ufs_phy_axi_clk (hwcg bit 1)
#define GCC_AGGRE_UFS_PHY_AXI_ENABLE   0x770e4U

#define GCC_UFS_BRANCH_ENABLE_BIT      0x1U

// SM8635 TCSR UFS clkref (tcsrcc@1f40000 + 0xb1110 = 0x01ff1110).
// Live FDT confirms tcsrcc@1f40000 (0x01f40000+0xc0000) and ufsphy_mem@1d80000
// qref_clk = <&tcsrcc 0x02>; sibling clkref offsets (PianoUsbHw.h / WifiHw.h):
// pcie0 +0xb1100, usb3 +0xb1108, usb2 +0xb1118 (8-byte stride).
// Runtime native-ufs-gdsc-sleep=1 still fails closed unless bit 0 == 1 is observed at boot.
#define TCSR_UFS_CLKREF_PAGE           0x01ff1000ULL
#define TCSR_UFS_CLKREF_OFF            0x110U

#define UFS_SMMU_BASE                  0x15000000ULL
#define UFS_SMMU_SIZE                  0x100000ULL
constexpr unsigned kUfsStream = 0x60;
constexpr unsigned kUfsSpi = 265;
constexpr char kRootName[] = "macos_root";
constexpr char kDataName[] = "macos_data";
constexpr char kNvramName[] = "macos_nvram";
constexpr char kEspName[] = "macos_esp";
#endif
