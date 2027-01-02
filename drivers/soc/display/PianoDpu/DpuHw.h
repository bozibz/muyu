// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoDpu: hardware facts of Xiaomi Pad 7 Pro (muyu, SM8635 cliffs MDSS / DPU 10.x, two DSI 6G controllers driving one CSOT O81
// panel), each verified from the device's live FDT (live-fdt.dts) and stock OS4.0.4.0 kernel modules (gcc-cliffs.ko,
// dispcc-pineapple.ko, msm_drm.ko). Offsets are from the block's base; the absolute address is base + offset.
#pragma once
#include "ErhaiDpuBoard.h"

namespace pianodpu {

// ----------------------------------------------------------------------------------------------------------------- blocks
constexpr uint64_t kMdss = 0x0ae00000;        // DT qcom,mdss_mdp@ae00000 (reg 0xae00000 len 0x84000); SPI 83 (0x53) level-high;
                                              // its own interrupt controller: DPU hwirq 0, DSI0 4, DSI1 5
constexpr uint64_t kMdp = 0x0ae01000;         // DT qcom,sde-off = 0x1000 -> MDP base 0xae01000 (len 0x83000 inside 0x84000 window)
constexpr uint32_t kMdpBytes = 0x83000;
constexpr uint64_t kVbif = 0x0aeb0000;        // DT "vbif_phys" (len 0x2008): not read
constexpr uint64_t kRegDma = 0x0af80000;      // DT "regdma_phys" (len 0x7000): LUT DMA engine; not read
constexpr uint64_t kDsi[2] = {0x0ae94000, 0x0ae96000};     // DT mdss_dsi0@ae94000 and mdss_dsi1@ae96000 (qcom,dsi-ctrl-hw-v2.8)
constexpr uint32_t kDsiBytes = 0x400;
constexpr uint64_t kDsiPhy[2] = {0x0ae95000, 0x0ae97000};  // DT mdss_dsi_phy0/1 (qcom,dsi-phy-v5.2, 4nm, len 0xa00)
constexpr uint32_t kDsiPhyBytes = 0x200;                   // PHY common only; lane and PLL resources are separate
constexpr uint32_t kDsiPhyLanes = 0x200, kDsiPhyLaneStride = 0x80;   // five lanes: 4 data and clock
constexpr uint64_t kDsiPll[2] = {0x0ae95500, 0x0ae97500};  // DT pll_base resources for the same PHYs (len 0x400)
constexpr uint32_t kDsiPllBytes = 0x400;
constexpr uint32_t kPhyCtrl0 = 0x24;          // CMN_CTRL_0: bit 6 DIGTOP_PWRDN_B, bit 5 PLL_SHUTDOWNB
constexpr uint64_t kDispCc = 0x0af00000;      // DT dispcc@af00000 (qcom,cliffs-dispcc, len 0x20000)
constexpr uint64_t kSmmu = 0x15000000, kSmmuBytes = 0x100000;   // apps_smmu@15000000 (qcom,qsmmu-v500), 1 MiB
constexpr uint64_t kTlmm = 0x0f100000;        // main TLMM register base, pin n at + n * 0x1000 (CFG +0, IO +4)
constexpr uint32_t kTlmmStride = 0x1000;
// DPU SMMU streams (DT smmu_sde_unsec iommus = <&apps_smmu 0x1c00 0x02>, apps_smmu qcom,handoff-smrs = <0x1c00 0x02>,
// qcom,sde-secure-sid-mask = <0x1c01>).
constexpr uint16_t kStreamDpu = 0x1c00, kStreamDpuMask = 0x2, kStreamDpuSecure = 0x1c01;

// ------------------------------------------------------------------------------------------------------------ DISPCC gate
// Verified from stock dispcc-pineapple.ko (.data) and live-fdt.dts (qcom,gdsc@af09000):
// mdss_core_gdsc 0x9000, mdss_ahb 0x80a4, mdss_mdp 0x800c, mdss_vsync 0x8024, pclk0/1 0x8004/0x8008, byte0/1 0x8028/0x8030,
// esc0 0x8038, mdss_mdp_clk_src RCG 0x80d8 (CFG +4: source 10:8, half-integer divider 4:0).
constexpr uint32_t kCcMdssGdsc = 0x9000, kCcAhb = 0x80a4, kCcMdp = 0x800c, kCcVsync = 0x8024, kCcPclk0 = 0x8004, kCcPclk1 = 0x8008,
                   kCcByte0 = 0x8028, kCcByte1 = 0x8030, kCcEsc0 = 0x8038, kCcMdpRcg = 0x80d8;

// ------------------------------------------------------------------------------------------------------------- MDSS top
constexpr uint32_t kMdssHwVersion = 0x00, kMdssIntrStatus = 0x10;   // HW_INTR_STATUS, bit 0 = DPU (hwirq 0)
constexpr uint32_t kMdssUbwcStatic = 0x144, kMdssUbwcCtrl2 = 0x150, kMdssUbwcPredMode = 0x154;
// SM8635 cliffs live FDT: ubwc-version=0x40030001 (UBWC 4.3), swizzle=6 (LVL2+LVL3), ubwc-static=1,
// highest-bank-bit=3 (HBB=16 for LPDDR5/LPDDR5X), macrotile-mode=1 (8-channel).
// Matches Linux msm_mdss_setup_ubwc_dec_40().
constexpr uint32_t kMdssUbwcHbbCode = 3u;     // highest_bank_bit(16) - 13
constexpr uint32_t kMdssUbwcStaticVal = (6u & 0x7u) | ((1u & 0x1u) << 3) | ((kMdssUbwcHbbCode & 0x7u) << 4) | ((1u & 0x1u) << 12); // 0x0000103e
constexpr uint32_t kMdssUbwcCtrl2Val = 3u;     // UBWC 4.3
constexpr uint32_t kMdssUbwcPredModeVal = 1u;  // prediction enabled

// ---------------------------------------------------------------------------------------------------------------- DPU top
// Verified from stock msm_drm.ko (sde_hw_intr_init TOP0_INTR table): INTR_EN 0x010, INTR_STATUS 0x014, INTR_CLEAR 0x018.
constexpr uint32_t kTopIntfSel = 0x004, kTopIntr2En = 0x008, kTopIntr2Status = 0x00c, kTopIntrEn = 0x010, kTopIntrStatus = 0x014,
                   kTopSplitEn = 0x2f4, kTopSplitUpper = 0x2f8, kTopSplitLower = 0x3f0, kTopDanger = 0x360, kTopSafe = 0x364,
                   kTopVsyncSel = 0x414, kTopDceSel = 0x450, kTopDpPhyIntfSel = 0x460;
// TOP0 INTR bits (verified in msm_drm.ko): INTF0 underrun 24 / vsync 25, INTF1 26/27, INTF2 28/29, INTF3 30/31.
constexpr unsigned kIntrIntfUnderrun[4] = {24, 26, 28, 30}, kIntrIntfVsync[4] = {25, 27, 29, 31};

// ------------------------------------------------------------------------------------------------------------------ SSPP
// SM8635 cliffs catalog (live-fdt.dts qcom,sde-sspp-off minus 0x1000, qcom,sde-sspp-type): 2 VIG + 5 DMA = 7 pipes, 0x344 each.
// Flush bits and fetch-active bits verified in stock msm_drm.ko (sde_hw_ctl_setup_blendstage / sde_hw_ctl_set_fetch_pipe_active).
struct Pipe {
  const char *name;   // pipe name
  uint32_t base;      // from kMdp
  bool vig;
  unsigned id;        // index within its type (VIG 0..1, DMA 0..4)
  unsigned flushBit;  // CTL_FLUSH bit of the pipe
  unsigned activeBit; // CTL_FETCH_PIPE_ACTIVE bit (DMA0..4: 0..4, VIG0..1: 16..17)
};
constexpr Pipe kPipes[] = {
  {"VIG0", 0x04000, true, 0, 0, 16},  {"VIG1", 0x06000, true, 1, 1, 17},
  {"DMA0", 0x24000, false, 0, 11, 0}, {"DMA1", 0x26000, false, 1, 12, 1},
  {"DMA2", 0x28000, false, 2, 24, 2}, {"DMA3", 0x2a000, false, 3, 25, 3},
  {"DMA4", 0x2c000, false, 4, 13, 4},
};
constexpr unsigned kPipeCount = sizeof kPipes / sizeof kPipes[0];
// SSPP registers. Sizes and positions are height << 16 | width, y << 16 | x. Rect 1 (multirect) has its own copies.
constexpr uint32_t kSrcSize = 0x00, kSrcXy = 0x08, kOutSize = 0x0c, kOutXy = 0x10, kSrc0Addr = 0x14, kSrc1Addr = 0x18,
                   kSrc2Addr = 0x1c, kSrc3Addr = 0x20, kYStride0 = 0x24, kYStride1 = 0x28, kSrcFormat = 0x30, kUnpack = 0x34,
                   kOpMode = 0x38, kConstColor = 0x3c, kUbwcStatic = 0x44, kFetchConfig = 0x48, kQosCtrl = 0x6c,
                   kAddrSwStatus = 0x70, kUbwcError = 0x138, kOutSizeRec1 = 0x160, kOutXyRec1 = 0x164, kSrcXyRec1 = 0x168,
                   kSrcSizeRec1 = 0x16c, kMultirect = 0x170, kSrcFormatRec1 = 0x174, kUnpackRec1 = 0x178, kOpModeRec1 = 0x17c;

// -------------------------------------------------------------------------------------------------------------------- CTL
// SM8635 cliffs (live-fdt.dts qcom,sde-ctl-off minus 0x1000): CTL0..3 at 0x15000 + 0x1000 * n.
// DPU 10.x stages pipes per LM in CTL_LAYER(lm) / CTL_LAYER_EXT(lm)..EXT4(lm) (verified from stock msm_drm.ko
// sde_hw_ctl_setup_blendstage), unlike DPU 12.0 which moved staging into LM FG_SRC_SEL and CTL_LAYER_ACTIVE (0x130).
constexpr uint32_t kCtlBase = 0x15000, kCtlStride = 0x1000;
constexpr unsigned kCtlCount = 4;
constexpr uint32_t kCtlLayerBase = 0x000, kCtlLayerExtBase = 0x040, kCtlLayerExt2Base = 0x070, kCtlLayerExt3Base = 0x0a0,
                   kCtlLayerExt4Base = 0x0b8;
constexpr uint32_t kCtlLayerBorderOut = 1u << 24;
constexpr uint32_t kCtlTop = 0x014, kCtlFlush = 0x018, kCtlStart = 0x01c, kCtlSwReset = 0x030, kCtlPrepare = 0x0d0, kCtlMerge3dActive = 0x0e4,
                   kCtlDscActive = 0x0e8, kCtlWbActive = 0x0ec, kCtlCwbActive = 0x0f0, kCtlIntfActive = 0x0f4,
                   kCtlCdmActive = 0x0f8, kCtlFetchActive = 0x0fc, kCtlMerge3dFlush = 0x100, kCtlDscFlush = 0x104,
                   kCtlIntfFlush = 0x110, kCtlPeriphFlush = 0x128, kCtlPipeActive = 0x12c, kCtlLayerActive = 0x130,
                   kCtlIntfMaster = 0x134, kCtlDspp0Flush = 0x13c;
// CTL_FLUSH: LM0..3 bits 6,7,8,9; bit 17 the CTL itself; 22 DSC, 23 MERGE_3D, 29 DSPP, 31 INTF.
constexpr unsigned kLmFlushBit[8] = {6, 7, 8, 9, 10, 20, 21, 27};

// --------------------------------------------------------------------------------------------------------------------- LM
// SM8635 cliffs (live-fdt.dts qcom,sde-mixer-off minus 0x1000): LM0..3 at 0x44000 + 0x1000 * n (slots 4..7 are dummy 0xf0f).
constexpr uint32_t kLmBase = 0x44000, kLmStride = 0x1000;
constexpr unsigned kLmCount = 4;
constexpr uint32_t kLmOpMode = 0x00, kLmOutSize = 0x04, kLmBgSrcSel = 0x14, kLmBorder0 = 0x1c, kLmBorder1 = 0x20;
// SM8635 cliffs (live-fdt.dts qcom,sde-mixer-blend-op-off = <0x20 0x38 0x50 ... 0x110>): 11 blend stages at 0x20 + 0x18 * s.
// On DPU 10.x, pipe staging is in CTL_LAYER* (not LM FG_SRC_SEL); BLEND_OP is +0x0 and CONST_ALPHA is +0x4.
constexpr unsigned kLmStages = 11;
constexpr uint32_t lmStage(unsigned s) { return 0x20 + 0x18 * s; }
constexpr uint32_t kLmBlendOp = 0x0, kLmFgSrcSel = 0x4, kLmConstAlpha = 0x4;

// ------------------------------------------------------------------------------------------------------------------- DSPP
// SM8635 cliffs (live-fdt.dts qcom,sde-dspp-off minus 0x1000): DSPP0..2 at 0x54000 + 0x2000 * n (len 0x1800).
// PCC at +0x1700, GC at +0x17c0 (verified in live-fdt.dts qcom,sde-dspp-pcc / qcom,sde-dspp-gc).
constexpr uint32_t kDsppBase = 0x54000, kDsppStride = 0x2000;
constexpr unsigned kDsppCount = 3;
constexpr uint32_t kPcc = 0x1700, kGc = 0x17c0;
constexpr uint32_t kPccCoef[3][3] = {{0x10, 0x1c, 0x28}, {0x14, 0x20, 0x2c}, {0x18, 0x24, 0x30}};   // [out][in]
constexpr uint32_t kPccWordMask = 0x3ffffu;

inline int32_t pccSignedQ15(uint32_t raw)
{
  const int32_t word = int32_t(raw & kPccWordMask);
  return word & 0x20000 ? word - 0x40000 : word;
}

// ---------------------------------------------------------------------------------------------------------- MERGE_3D, DSC
// SM8635 cliffs (live-fdt.dts qcom,sde-merge-3d-off minus 0x1000).
constexpr uint32_t kMerge3dBase[4] = {0x4e000, 0x4f000, 0x66700, 0x7e700};
// SM8635 cliffs (live-fdt.dts qcom,sde-dsc-off = <0x81000 0x81000 0x82000> minus 0x1000): 2 blocks at 0x80000, 0x81000.
constexpr uint32_t kDscBase = 0x80000, kDscStride = 0x1000;
constexpr unsigned kDscCount = 2;
constexpr uint32_t kDscEnc[2] = {0x100, 0x200}, kDscCtl[2] = {0xf00, 0xf80};

// ------------------------------------------------------------------------------------------------------------------- INTF
// SM8635 cliffs (live-fdt.dts qcom,sde-intf-off minus 0x1000): INTF0 DP, INTF1 DSI0, INTF2 DSI1, INTF3 DP at 0x34000 + 0x1000 * n.
constexpr uint32_t kIntfBase = 0x34000, kIntfStride = 0x1000;
constexpr unsigned kIntfCount = 4;
constexpr uint32_t kIntfEn = 0x000, kIntfConfig = 0x004, kIntfHsyncCtl = 0x008, kIntfVsyncPeriod = 0x00c, kIntfVsyncWidth = 0x014,
                   kIntfDispVStart = 0x01c, kIntfDispVEnd = 0x024, kIntfActVStart = 0x02c, kIntfActVEnd = 0x034,
                   kIntfDispHctl = 0x03c, kIntfActHctl = 0x040, kIntfBorder = 0x044, kIntfUnderflowColor = 0x048,
                   kIntfHsyncSkew = 0x04c, kIntfPolarity = 0x050, kIntfConfig2 = 0x060, kIntfDataHctl = 0x064,
                   kIntfPanelFormat = 0x090, kIntfCountEn = 0x0a8, kIntfFrameCount = 0x0ac, kIntfLineCount = 0x0b0,
                   kIntfProgFetch = 0x170, kIntfMux = 0x25c, kIntfStatus = 0x26c, kIntfAvrControl = 0x270, kIntfIntrEn = 0x1c0,
                   kIntfIntrStatus = 0x1c4;

// -------------------------------------------------------------------------------------------------------------- DSI 6G ctrl
constexpr uint32_t kDsiHwVersion = 0x000, kDsiCtrl = 0x004, kDsiStatus0 = 0x008, kDsiFifoStatus = 0x00c, kDsiVidCfg0 = 0x010,
                   kDsiVidCfg1 = 0x020, kDsiActiveH = 0x024, kDsiActiveV = 0x028, kDsiTotal = 0x02c, kDsiActiveHsync = 0x030,
                   kDsiVsyncHpos = 0x034, kDsiVsyncVpos = 0x038, kDsiLaneStatus = 0x0a8, kDsiLaneCtrl = 0x0ac,
                   kDsiErrIntMask0 = 0x10c, kDsiIntrCtrl = 0x110, kDsiClkCtrl = 0x11c, kDsiClkStatus = 0x120,
                   kDsiVersion = 0x1f4, kDsiVidCompress = 0x2a0;
constexpr uint32_t kDsiTimingWords[3] = {0x1e4, 0x1e8, 0x1ec};

// ------------------------------------------------------------------------------------------------------- the panel's modes
constexpr unsigned kStillHz = 30u;   // slowest rate of the CSOT O81 120-family VFP stretch table (erhai 317c6d55)
constexpr unsigned modeHtotal(const Mode &m) { return kPanelWidth + m.hfp + m.hsync + m.hbp; }
constexpr unsigned modeVtotal(const Mode &m) { return kPanelHeight + m.vfp + m.vsync + m.vbp; }

}  // namespace pianodpu
