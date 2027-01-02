// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room SM8635 (muyu / cliffs) DisplayPort Alt-Mode hardware constants.
//
// All base addresses, sizes, GPIOs, supplies, IRQs, caps, and aux-cfg0..9 values
// are verified from the SM8635 (muyu) live FDT
// and match drivers/soc/display/PianoDpu/DpuHw.h for DPU 10.0.1.
// Zero GPL-2.0 register tables or vendor sequences are included here.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace pianodp {
namespace board {

// ---- USB3/DP QMP Combo PHY (usb_qmp_dp_phy: ssphy@88e8000) ----
constexpr uint64_t kQmpPhyBase          = 0x088e8000ULL;
constexpr uint32_t kQmpPhySize          = 0x3000u;
constexpr uint64_t kUsb3DpComBase       = 0x088e8000ULL;
constexpr uint32_t kUsb3DpComSize       = 0x20u;
constexpr uint64_t kDpPllBase           = 0x088ea000ULL;
constexpr uint32_t kDpPllSize           = 0x200u;
constexpr uint64_t kDpLnTx0Base         = 0x088ea200ULL;
constexpr uint32_t kDpLnTx0Size         = 0x200u;
constexpr uint64_t kDpLnTx1Base         = 0x088ea600ULL;
constexpr uint32_t kDpLnTx1Size         = 0x200u;
constexpr uint64_t kDpPhyBase           = 0x088eaa00ULL;
constexpr uint32_t kDpPhySize           = 0x200u;

constexpr uint32_t kQmpPhyVersion       = 0x600u;        // phy-version
constexpr const char *kQmpPllRevision   = "4nm-v1.1";    // pll-revision
constexpr const char *kQmpVddSupply     = "pmxr2230_l3";
constexpr const char *kQmpCoreSupply    = "pmxr2230_l4";
constexpr uint64_t kGccUsb3PhyGdscAddr  = 0x00150018ULL; // gcc_usb3_phy_gdsc
constexpr uint32_t kUsb0PhyPsGpio       = 122u;          // portselect GPIO (usb0_phy_ps)
constexpr uint32_t kGccUsb3ResetBcr     = 0x14u;         // gcc reset id 0x14
constexpr uint32_t kGccUsb3PhyResetBcr  = 0x16u;         // gcc reset id 0x16

// ---- DisplayPort 1.4 Controller (sde_dp) ----
// NOTE: live-fdt.dts node name has a typo `@ae154000`; actual `reg` base is `0x0af54000`.
constexpr uint64_t kDpAhbBase           = 0x0af54000ULL;
constexpr uint32_t kDpAhbSize           = 0x104u;
constexpr uint64_t kDpAuxBase           = 0x0af54200ULL;
constexpr uint32_t kDpAuxSize           = 0xc0u;
constexpr uint64_t kDpLinkBase          = 0x0af55000ULL;
constexpr uint32_t kDpLinkSize          = 0x770u;
constexpr uint64_t kDpP0Base            = 0x0af56000ULL;
constexpr uint32_t kDpP0Size            = 0x9cu;
constexpr uint64_t kDpP1Base            = 0x0af57000ULL;
constexpr uint32_t kDpP1Size            = 0x9cu;
constexpr uint64_t kHdcpPhysicalBase    = 0x0aee1000ULL;
constexpr uint32_t kHdcpPhysicalSize    = 0x34u;

constexpr uint32_t kDpMdpParentGicSpi   = 0x53u;         // GIC SPI 83 (mdss_mdp)
constexpr uint32_t kDpChildIrq          = 0x0cu;         // MDSS child IRQ 12

// SM8635 cliffs DisplayPort hardware capabilities from live-fdt.dts (sde_dp).
constexpr uint32_t kDpMaxPclkKhz              = 675000u;       // 0xa4cb8
constexpr uint32_t kDpMaxLclkKhz              = 540000u;       // 0x83d60 (HBR2 max)
constexpr bool     kDpHbr3Supported           = false;         // max_lclk=540000 < 810000 (HBR3)
constexpr bool     kDpWidebusSupported        = true;          // qcom,widebus-enable
constexpr bool     kDpDscSupported            = true;          // qcom,dsc-feature-enable
constexpr bool     kDpDscContinuousPps        = true;          // qcom,dsc-continuous-pps
constexpr bool     kDpFecSupported            = true;          // qcom,fec-feature-enable

// Live-verified sde_dp supplies (4 regulators + gcc_usb3_phy_gdsc):
constexpr const char *kDpVdda1p2Supply        = "pmxr2230_l4";    // vdda-1p2
constexpr const char *kDpVdda1p2CmdDb         = "ldob4";
constexpr uint32_t    kDpVdda1p2Uv            = 1200000u;
constexpr uint32_t    kDpVdda1p2LoadUa        = 30100u;           // 0x7594 (30.1 mA)

constexpr const char *kDpVdda0p9Supply        = "pmxr2230_l3";    // vdda-0p9
constexpr const char *kDpVdda0p9CmdDb         = "ldob3";
constexpr uint32_t    kDpVdda0p9Uv            = 912000u;          // 0xdea80
constexpr uint32_t    kDpVdda0p9LoadUa        = 115000u;          // 0x1c138 (115 mA)

constexpr const char *kDpVddaUsb0p9Supply     = "pmxr2230_l2";    // vdda_usb-0p9
constexpr const char *kDpVddaUsb0p9CmdDb      = "ldob2";
constexpr uint32_t    kDpVddaUsb0p9Uv         = 880000u;          // 0xd6d80 (0.88 V)
constexpr uint32_t    kDpVddaUsb0p9LoadUa     = 6500u;            // 0x1964 (6.5 mA)

constexpr const char *kDpVddMxSupply          = "pm_v8_s8_level"; // vdd_mx
constexpr const char *kDpVddMxCmdDb           = "mx.lvl";
constexpr uint32_t    kDpVddMxMinCorner       = 0x180u;           // TURBO corner floor

// Non-DISPCC core clocks required by sde_dp (live-fdt.dts):
constexpr uint64_t    kTcsrCcBase             = 0x01f40000ULL;    // tcsrcc@1f40000
constexpr uint32_t    kRpmhCcClkCxo           = 0x00u;            // rpmh_cxo_clk (rpmhcc 0x00)
constexpr uint32_t    kTcsrCcClkUsbRefSrc     = 0x05u;            // core_usb_ref_clk_src (tcsrcc 0x05)
constexpr uint32_t    kGccClkUsbPipe          = 0x87u;            // core_usb_pipe_clk (gcc 0x87)

// Verbatim DT `aux-cfg0..9` offsets (relative to dp_phy @ 0x088eaa00) and default values.
struct AuxCfgEntry {
    uint16_t off;
    uint8_t  val;
};

constexpr size_t kDpAuxCfgCount = 10u;
constexpr AuxCfgEntry kDpAuxCfg[kDpAuxCfgCount] = {
    {0x20u, 0x00u}, // aux-cfg0: [0x20]
    {0x24u, 0x13u}, // aux-cfg1: [0x24, 0x13]
    {0x28u, 0xa4u}, // aux-cfg2: [0x28, 0xa4]
    {0x2cu, 0x00u}, // aux-cfg3: [0x2c]
    {0x30u, 0x0au}, // aux-cfg4: [0x30, 0x0a]
    {0x34u, 0x26u}, // aux-cfg5: [0x34, 0x26]
    {0x38u, 0x0au}, // aux-cfg6: [0x38, 0x0a]
    {0x3cu, 0x03u}, // aux-cfg7: [0x3c, 0x03]
    {0x40u, 0xb7u}, // aux-cfg8: [0x40, 0xb7]
    {0x44u, 0x03u}, // aux-cfg9: [0x44, 0x03]
};

// Calibration sweep candidates for aux-cfg1 (clean-room retry points).
constexpr uint8_t kDpAuxCfg1Cal[3] = {0x13u, 0x23u, 0x1du};

// ---- DISPCC (dispcc@af00000) & MDSS GDSC ----
constexpr uint64_t kDispCcBase          = 0x0af00000ULL;
constexpr uint32_t kDispCcSize          = 0x20000u;
constexpr uint64_t kDispCcMdssGdscAddr  = 0x0af09000ULL; // disp_cc_mdss_core_gdsc
constexpr uint32_t kDispCcMdssGdscSize  = 0x14u;

// DISPCC clock IDs from SM8635 cliffs DT (indices, NOT byte offsets;
// exact CBCR/RCG byte offsets must be verified against cliffs dispcc on bringup).
constexpr uint32_t kDispCcClkAux        = 0x0cu;
constexpr uint32_t kDispCcClkLink       = 0x0fu;
constexpr uint32_t kDispCcClkLinkSrc    = 0x10u;
constexpr uint32_t kDispCcClkLinkIface  = 0x12u;
constexpr uint32_t kDispCcClkStrm0Pclk  = 0x13u;
constexpr uint32_t kDispCcClkPclkRcg    = 0x14u;
constexpr uint32_t kDispCcClkStrm1Pclk  = 0x15u;
constexpr uint32_t kDispCcClkPclk1Rcg   = 0x16u;

// ---- WCD939x USB-SS SBU/AUX Switch (wcd_usbss: wcd939x_i2c@e) ----
// Replaces sheng's FSA4480 for Type-C SBU/AUX routing and sleep isolation.
constexpr uint64_t    kQupv3Se0I2cBase        = 0x00a80000ULL;    // qupv3_se0_i2c: i2c@a80000
constexpr uint32_t    kQupv3Se0I2cSpi         = 0x161u;           // GIC SPI 353
constexpr uint32_t    kQupv3Se0GccClkId       = 0x41u;            // gcc 0x41
constexpr uint32_t    kQupv3Se0I2cSdaGpio     = 52u;              // gpio52 (qup0_se0_l0, 2mA, bias-pull-up)
constexpr uint32_t    kQupv3Se0I2cSclGpio     = 53u;              // gpio53 (qup0_se0_l1, 2mA, bias-pull-up)
constexpr uint8_t     kWcdUsbssI2cAddr        = 0x0eu;            // 7-bit I2C address
constexpr const char *kWcdUsbssSupply         = "pmxr2230_l7";    // 1.8 V vdd-usb-cp
constexpr const char *kWcdUsbssCmdDb          = "ldob7";          // cmd-db VRM resource name
constexpr uint32_t    kWcdUsbssSupplyUv       = 1800000u;
constexpr uint32_t    kWcdUsbssResetGpio      = 119u;             // reset-gpios
constexpr bool        kWcdUsbssSbuCompliance  = true;             // wcd-usb-sbu-compliance
constexpr uint8_t     kWcdUsbssIrq[4]         = {0x00u, 0xb6u, 0x01u, 0x03u}; // SPMI IRQ spec
constexpr uint32_t    kWcdUsbssSdamOff        = 0xb600u;          // nvmem sdam@b600
constexpr uint32_t    kWcdUsbssSdamSize       = 0x51u;            // covers usb-mode@50

// ---- DisplayPort Audio DT Capability (live-fdt.dts + dmesg) ----
// sde_dp links qcom,ext-disp -> /soc/qcom,msm-ext-disp/qcom,msm-ext-disp-audio-codec-rx;
// pineapple_snd declares qcom,ext-disp-audio-rx = <1> (extcon1/extcon2 for dp_p0/dp_p1).
constexpr bool        kDpAudioRxSupported     = true;             // qcom,ext-disp-audio-rx = <1>
constexpr uint32_t    kDpAudioStreamCount     = 2u;               // dp_p0 (stream 0), dp_p1 (stream 1)
constexpr const char *kDpExtDispCompatible    = "qcom,msm-ext-disp";
constexpr const char *kDpAudioCodecCompat     = "qcom,msm-ext-disp-audio-codec-rx";

// ---- Display SMMU (smmu_sde_unsec) ----
constexpr uint16_t kSmmuDpuSid          = 0x1c00u;
constexpr uint16_t kSmmuDpuMask         = 0x02u;

// ---- DPU 10.0.1 (cliffs) External Scanout Pipeline ----
// Kept aligned with drivers/soc/display/PianoDpu/DpuHw.h.
// On SM8635 cliffs, LM slots 4..7 are dummy (0xf0f), so external DP uses
// CTL_1 + INTF_0 with LM_2/LM_3 and DMA3/DMA4 (never touching internal DSI's
// CTL_0 / INTF_1-2 / LM_0-1). Verify pipe ownership with PianoDpu before live scanout.
constexpr uint64_t kMdssBase            = 0x0ae00000ULL;
constexpr uint32_t kMdssSize            = 0x84000u;
constexpr uint32_t kMdpOff              = 0x01000u;
constexpr uint32_t kDpuCtl1MdssOff      = kMdpOff + 0x16000u; // CTL_1
constexpr uint32_t kDpuIntf0MdssOff     = kMdpOff + 0x34000u; // INTF_0 (DP)
constexpr uint32_t kDpuDma3MdssOff      = kMdpOff + 0x2a000u; // SSPP_DMA3
constexpr uint32_t kDpuDma4MdssOff      = kMdpOff + 0x2c000u; // SSPP_DMA4
constexpr uint32_t kDpuLm2MdssOff       = kMdpOff + 0x46000u; // LM_2
constexpr uint32_t kDpuLm3MdssOff       = kMdpOff + 0x47000u; // LM_3
constexpr uint32_t kDpuMerge3d2MdssOff  = kMdpOff + 0x66700u; // MERGE_3D_2
constexpr uint32_t kDpuTopDpPhyIntfSel  = kMdpOff + 0x00460u;
// TOP0 INTR_STATUS and INTF_0 sticky underrun / vsync bits (verified in PianoDpu/DpuHw.h from msm_drm.ko).
constexpr uint32_t kDpuTopIntrStatusMdssOff = kMdpOff + 0x00014u;
constexpr uint32_t kDpuIntrIntf0Underrun    = 1u << 24;
constexpr uint32_t kDpuIntrIntf0Vsync       = 1u << 25;

// DPU 10.0.1 CTL_FLUSH bits (verified in PianoDpu/DpuHw.h).
constexpr uint32_t kDpuFlushLm2         = 1u << 8;
constexpr uint32_t kDpuFlushLm3         = 1u << 9;
constexpr uint32_t kDpuFlushDma3        = 1u << 25;
constexpr uint32_t kDpuFlushDma4        = 1u << 13;
constexpr uint32_t kDpuFlushCtl         = 1u << 17;
constexpr uint32_t kDpuFlushMerge3d     = 1u << 23;
constexpr uint32_t kDpuFlushPeriph      = 1u << 30;
constexpr uint32_t kDpuFlushIntf        = 1u << 31;

// DPU 10.0.1 CTL_FETCH_PIPE_ACTIVE bits (DMA0..4 -> bits 0..4).
constexpr uint32_t kDpuActiveDma3       = 1u << 3;
constexpr uint32_t kDpuActiveDma4       = 1u << 4;

// DPU 10.0.1 CTL register offsets (relative to CTL_1).
constexpr uint32_t kDpuCtlLayerBase     = 0x000u;
constexpr uint32_t kDpuCtlLayerExt4Base = 0x0b8u;
constexpr uint32_t kDpuCtlTop           = 0x014u;
constexpr uint32_t kDpuCtlFlush         = 0x018u;
constexpr uint32_t kDpuCtlStart         = 0x01cu;
constexpr uint32_t kDpuCtlMerge3dActive = 0x0e4u;
constexpr uint32_t kDpuCtlIntfActive    = 0x0f4u;
constexpr uint32_t kDpuCtlFetchActive   = 0x0fcu;
constexpr uint32_t kDpuCtlMerge3dFlush  = 0x100u;
constexpr uint32_t kDpuCtlIntfFlush     = 0x110u;
constexpr uint32_t kDpuCtlPeriphFlush   = 0x128u;
constexpr uint32_t kDpuCtlIntfMaster    = 0x134u;

// DPU 10.0.1 SSPP register offsets & UBWC 4.0/4.3 formats.
constexpr uint32_t kDpuSsppSrcSize      = 0x000u;
constexpr uint32_t kDpuSsppSrcImgSize   = 0x004u;
constexpr uint32_t kDpuSsppSrcXy        = 0x008u;
constexpr uint32_t kDpuSsppOutSize      = 0x00cu;
constexpr uint32_t kDpuSsppOutXy        = 0x010u;
constexpr uint32_t kDpuSsppSrc0Addr     = 0x014u;
constexpr uint32_t kDpuSsppSrc1Addr     = 0x018u;
constexpr uint32_t kDpuSsppSrc2Addr     = 0x01cu;
constexpr uint32_t kDpuSsppSrc3Addr     = 0x020u;
constexpr uint32_t kDpuSsppYStride0     = 0x024u;
constexpr uint32_t kDpuSsppYStride1     = 0x028u;
constexpr uint32_t kDpuSsppSrcFormat    = 0x030u;
constexpr uint32_t kDpuSsppUnpack       = 0x034u;
constexpr uint32_t kDpuSsppOpMode       = 0x038u;
constexpr uint32_t kDpuSsppConstColor   = 0x03cu;
constexpr uint32_t kDpuSsppUbwcStatic   = 0x044u;
constexpr uint32_t kDpuSsppFetchCfg     = 0x048u;
constexpr uint32_t kDpuSsppUbwcErr      = 0x138u;

constexpr uint32_t kDpuFetchCfgReset    = 0x00000087u;
constexpr uint32_t kDpuOpBwcEn          = 1u << 0;
constexpr uint32_t kDpuOpSolidFill      = 1u << 22;
constexpr uint32_t kDpuOpPeOverride     = 1u << 31;
constexpr uint32_t kDpuFmtBgra8888      = 0x000237ffu;
constexpr uint32_t kDpuFmtUbwcFetch     = 2u << 30;
constexpr uint32_t kDpuUnpackBgra       = 0x03020001u;
constexpr uint32_t kDpuUnpackUbwcWzyx   = 0x03010002u;
constexpr uint32_t kDpuUbwcStaticRgb40  = 1u << 30;
constexpr uint32_t kDpuUbwcErrClear     = 1u << 31;
constexpr uint32_t kDpuUbwcDefaultHbb   = 16u;
constexpr uint32_t kDpuMdssUbwcStatic   = 0x0000103eu; // UBWC 4.3, swizzle=6, HBB=16, 8-ch

// ---- PMIC GLINK Owners ----
constexpr uint32_t kPmicGlinkAltModeOwner = 0x800cu; // PAN
constexpr uint32_t kPmicGlinkUcsiOwner    = 0x800bu; // UCSI (SET_UOR)

// ---- DisplayPort Controller Register Offsets (standard MSM DP block layout) ----
constexpr uint32_t kDpAhbHwVersion      = 0x000u;
constexpr uint32_t kDpAhbSwReset        = 0x010u;
constexpr uint32_t kDpAhbPhyCtrl        = 0x014u;
constexpr uint32_t kDpAhbIntrStatus     = 0x020u;
constexpr uint32_t kDpAhbIntrStatus2    = 0x024u;

constexpr uint32_t kDpAuxHpdCtrl        = 0x000u;
constexpr uint32_t kDpAuxHpdIntMask     = 0x00cu;
constexpr uint32_t kDpAuxHpdRefTimer    = 0x018u;
constexpr uint32_t kDpAuxHpdEventTime0  = 0x01cu;
constexpr uint32_t kDpAuxHpdEventTime1  = 0x020u;
constexpr uint32_t kDpAuxCtrl           = 0x030u;
constexpr uint32_t kDpAuxData           = 0x034u;
constexpr uint32_t kDpAuxTransCtrl      = 0x038u;
constexpr uint32_t kDpAuxTimeoutCnt     = 0x03cu;
constexpr uint32_t kDpAuxLimits         = 0x040u;

constexpr uint32_t kDpLinkMainlinkCtrl  = 0x000u;
constexpr uint32_t kDpLinkStateCtrl     = 0x004u;
constexpr uint32_t kDpLinkConfigCtrl    = 0x008u;
constexpr uint32_t kDpLinkSwMvid        = 0x010u;
constexpr uint32_t kDpLinkSwNvid        = 0x018u;
constexpr uint32_t kDpLinkTotalHorVer   = 0x01cu;
constexpr uint32_t kDpLinkStartHorVer   = 0x020u;
constexpr uint32_t kDpLinkSyncPol       = 0x024u;
constexpr uint32_t kDpLinkActiveHorVer  = 0x028u;
constexpr uint32_t kDpLinkMisc1Misc0    = 0x02cu;
constexpr uint32_t kDpLinkValidBound    = 0x030u;
constexpr uint32_t kDpLinkValidBound2   = 0x034u;
constexpr uint32_t kDpLinkLaneMapping   = 0x038u;
constexpr uint32_t kDpLinkMainlinkReady = 0x040u;
constexpr uint32_t kDpLinkMainlinkLvls  = 0x044u;
constexpr uint32_t kDpLinkTu            = 0x04cu;
constexpr uint32_t kDpLinkScramReset    = 0x054u;

constexpr uint32_t kDpP0BistEnable      = 0x000u;
constexpr uint32_t kDpP0TimingEngEn     = 0x010u;
constexpr uint32_t kDpP0IntfConfig      = 0x014u;
constexpr uint32_t kDpP0TpgMainCtrl     = 0x060u;
constexpr uint32_t kDpP0TpgVideoCfg     = 0x064u;
constexpr uint32_t kDpP0DscDto          = 0x07cu;
constexpr uint32_t kDpP0StreamCfg       = 0x088u;

// DP INTR_STATUS bits (status = bit 3*k, ack = bit 3*k+1, mask = bit 3*k+2)
constexpr uint32_t kDpIntrAuxDone       = 1u << 3;
constexpr uint32_t kDpIntrWrongAddr     = 1u << 6;
constexpr uint32_t kDpIntrTimeout       = 1u << 9;
constexpr uint32_t kDpIntrNackDefer     = 1u << 12;
constexpr uint32_t kDpIntrWrongCnt      = 1u << 15;
constexpr uint32_t kDpIntrI2cNack       = 1u << 18;
constexpr uint32_t kDpIntrI2cDefer      = 1u << 21;
constexpr uint32_t kDpIntrAuxErr        = 1u << 27;
constexpr uint32_t kDpIntrAuxAll        = kDpIntrAuxDone | kDpIntrWrongAddr |
                                          kDpIntrTimeout | kDpIntrNackDefer |
                                          kDpIntrWrongCnt | kDpIntrI2cNack |
                                          kDpIntrI2cDefer | kDpIntrAuxErr;

}  // namespace board
}  // namespace pianodp
