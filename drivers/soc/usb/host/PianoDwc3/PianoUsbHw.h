// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi Pad 7 Pro (muyu), stock SM8635 DT and gcc-cliffs.ko.
#pragma once
#include <stdint.h>

namespace pianohw {

// DWC3 core (DT usb@a600000 reg 0xa600000 + 0x100000, qcom,dwc-usb3-msm: QSCRATCH inside it)
constexpr uint64_t kDwc3 = 0x0a600000, kDwc3Bytes = 0x10000;   // global/device registers at +0xc100..+0xcfff
constexpr uint64_t kQscratch = 0x0a6f8800;                      // QSCRATCH_REG_OFFSET 0xf8800
constexpr uint32_t kQsGeneralCfg = 0x08, kQsHsPhyCtrl = 0x10, kQsSsPhyCtrl = 0x30;
constexpr uint32_t kQsPipeUtmiClkSel = 1u << 0, kQsPipe3PhystatusSw = 1u << 3, kQsPipeUtmiClkDis = 1u << 8;   // GENERAL_CFG
constexpr uint32_t kQsUtmiOtgVbusValid = 1u << 20, kQsSwSessvldSel = 1u << 28;                              // HS_PHY_CTRL
constexpr uint32_t kQsLane0PwrPresent = 1u << 24;                                                           // SS_PHY_CTRL
// Interrupts (DT): dwc_usb3 GIC SPI 133 level-high; not used (PianoDwc3 polls; GEVNTSIZ.INTMASK keeps the line quiet)
constexpr uint32_t kDwc3Spi = 133;
// SMMU (DT iommus = <&apps_smmu 0x40 0x0>; apps SMMU 0x15000000 + 1 MiB, SID 0x40)
constexpr uint64_t kSmmu = 0x15000000, kSmmuBytes = 0x100000;
constexpr uint16_t kUsbStream = 0x40;

// GCC (DT clock-controller@100000; SM8635 cliffs offsets verified from stock gcc-cliffs.ko)
constexpr uint64_t kGcc = 0x00100000;
constexpr uint32_t kGccUsb30Bcr = 0x39000, kGccUsb30Gdsc = 0x39004, kGccUsb30Master = 0x39018, kGccUsb30Sleep = 0x39024,
                   kGccUsb30MockUtmi = 0x39028, kGccUsb30MasterRcg = 0x3902c, kGccUsb30MockUtmiRcg = 0x39044,
                   kGccUsb3PhyAux = 0x39060, kGccUsb3PhyComAux = 0x39064, kGccUsb3PhyPipe = 0x39068,
                   kGccCfgNocUsb3Axi = 0x39088, kGccAggreUsb3Axi = 0x3908c,   // BRANCH_HALT_VOTED, enable bit in the same word
                   kGccQusb2PhyBcr = 0x12000, kGccUsb3PhyGdsc = 0x50018;
constexpr uint32_t kGdscPwrOn = 1u << 31, kGdscSwCollapse = 1u << 0, kCbcrClkOff = 1u << 31, kCbcrClkEnable = 1u << 0;
// TCSR clock references (DT clock-controller@1f40000; offsets verified from stock tcsrcc-pineapple.ko): eUSB2 "ref" = USB2, QMP = USB3
constexpr uint64_t kTcsrUsb2ClkRef = 0x01f40000 + 0xb1118, kTcsrUsb3ClkRef = 0x01f40000 + 0xb1108;

// /soc/hsphy@88e3000: qcom,usb-snps-eusb2-phy, not the larger M31 window.
constexpr uint64_t kEusb = 0x088e3000;
constexpr uint32_t kEusbBytes = 0x154;
constexpr uint64_t kEudEnable = 0x088e2000;

// PM7550BA SID 7 eusb2-repeater@fd00
constexpr uint32_t kRepeaterPpid = 0x7fd;
constexpr uint8_t kRepeaterStatus = 0x08, kRepeaterEnable = 0x46;
// SPMI arbiter v7 (DT spmi@c400000: core 0xc400000+0x3000, obsrvr 0xc440000+0x80000, cnfg 0xc42d000+0x4000, qcom,ee = 0)
constexpr uint64_t kSpmiCore = 0x0c400000, kSpmiObs = 0x0c440000, kSpmiCnfg = 0x0c42d000;
// The write channels (DT chnls 0xc500000): 0x1000 an APID; command +0x00 (opcode 0 = extended write, register << 4, bytes - 1),
// status +0x08 (bit 0 done, bits 1-3 failure), write data +0x10. The monitor's `reset fastboot` (setRestartReason) uses the same.
// A write reaches the PMIC only for an APID whose owner (cnfg + 4 * APID, bits 2:0) is EE 0.
constexpr uint64_t kSpmiChnl = 0x0c500000;
constexpr uint32_t kSpmiChnlStride = 0x1000;

// ---------------------------------------------------------------------------------- the cold start (piano-usb-cold, UsbCold.h)
// GCC (GCC offsets; GDSC/RCG bit facts from Linux drivers/clk/qcom/gdsc.c and clk-rcg2.c, read as the specification):
//   USB30_PRIM GDSCR 0x39004: PWR_ON b31, SW_COLLAPSE b0, RETAIN_FF_ENABLE b11, the wait fields EN_REST 23:20, EN_FEW 19:16,
//   CLK_DIS 15:12 (inherited fields kept intact); CFG_GDSCR +4: POWER_UP_COMPLETE b16.
//   RCGs: CMD_RCGR (UPDATE b0, ROOT_EN b1, ROOT_OFF b31), CFG_RCGR +4 (SRC_DIV 4:0 = 2 x divider - 1, SRC_SEL 10:8, MODE 13:12,
//   HW_CLK_CONTROL b20 kept as found). usb30_prim_master_clk_src 0x39030: GPLL0 main (source 1) / 3 = 200 MHz, the DT's
//   assigned rate, CFG 0x105 (the fastboot path reads 00100105); mock_utmi 0x39048: TCXO (source 0) / 1 = 19.2 MHz, CFG 0x001.
//   GPLL0 (the master RCG's source): PLL_MODE at GCC +0 (lock detect b31), its enable vote GCC_APCS_GPLL_ENA_VOTE 0x52020 b0 (a
//   shared vote word: read-modify-written only under the shared GCC vote lock, bits only ever set).
constexpr uint32_t kGccGpll0Mode = 0x00000, kGccGpllVote = 0x52020, kGpll0Vote = 1u << 0, kPllLockDet = 1u << 31;
constexpr uint32_t kGdscRetainFf = 1u << 11, kGdscWaitMask = 0x00fff000u, kGdscWaits = 2u << 20 | 2u << 16 | 0xfu << 12,
                   kGdscCfgOff = 4, kGdscPowerUpComplete = 1u << 16;
constexpr uint32_t kRcgUpdate = 1u << 0, kRcgRootEn = 1u << 1, kRcgRootOff = 1u << 31, kRcgCfgMask = 0x371fu;
constexpr uint32_t kRcgMasterCfg = 0x105, kRcgMockUtmiCfg = 0x001;
// TLMM (DT pinctrl@f100000): SM8635 usb3phy_portselect uses gpio122 (0x0f100000 + 122 * 0x1000).
constexpr uint64_t kTlmmGpioOrientation = 0x0f100000 + 122u * 0x1000u;

// eUSB2 repeater registers (pm7550ba SID 7 @0xfd00; Linux phy-qcom-eusb2-repeater.c read as the specification): status 0x08 (b7
// repeater OK), EN_CTL1 0x46 (b7 enable), FORCE_EN_5 0xe8 / FORCE_VAL_5 0xed (b6 the 19.2 MHz clock forced: host mode; 0 in
// device mode), tuning 0x50..0x5b (0x51 IUSB2 amplitude, 0x52 RES_FSDIF, 0x53 HSDISC threshold, 0x54 SQUELCH_U, 0x57 USB2 PREEM).
constexpr uint8_t kRptForceEn5 = 0xe8, kRptForceVal5 = 0xed, kRptClk19p2 = 1u << 6, kRptOk = 1u << 7, kRptEnable = 1u << 7;
constexpr uint8_t kRptTuneFirst = 0x50, kRptTuneLast = 0x5b;
// RPMh (SM8635 apps_rsc, qcom,drv-id 2): this processor's DRV at 0x17a20000, its TCS block +0xd00.
constexpr uint64_t kRscDrv2 = 0x17a20000, kRscDrv2Bytes = 0x10000, kCmdDb = 0x81c60000, kCmdDbBytes = 0x20000;
constexpr uint32_t kRscTcsBlock = 0xd00;

}  // namespace pianohw
