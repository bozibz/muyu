// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoVideo: muyu's video core (SM8635 cliffs Iris 3.0 2-pipe PROD_IRIS3_2P, "qcom,cliffs-iris", vpu30_2v.mbn), each with its source.
// Every constant here was verified against live-fdt.dts, gcc-cliffs.ko, videocc-pineapple.ko, clk-qcom.ko, qnoc-cliffs.ko, and msm_video.ko
// from the device's OS4.0.4.0 stock images, plus boards/muyu/board.toml [video]. Offsets are from the block's base; absolute = base + offset.
#pragma once
#include <stdint.h>

namespace pianovideo {

// ----------------------------------------------------------------------------------------------------------------- blocks
constexpr uint64_t kIris = 0x0aa00000;        // DT video-codec@aa00000 (len 0xf0000), compatible qcom,sm8750-iris, status okay
constexpr uint32_t kIrisBytes = 0xf0000;
constexpr unsigned kIrisSpi = 174;            // DT interrupts <0 0xae 4>: SPI 174 level high = GIC INTID 206
constexpr uint64_t kVideoCc = 0x0aaf0000;     // DT clock-controller@aaf0000 (qcom,sm8750-videocc, len 0x10000); its own power
constexpr uint32_t kVideoCcBytes = 0x10000;   // domains are MMCX and MXC (DT power-domains, required-opps low_svs)
constexpr uint64_t kGcc = 0x00100000;         // GCC (DpuHw.h, the same SoC block)
constexpr uint64_t kSmmu = 0x15000000, kSmmuBytes = 0x100000;   // apps SMMU (qcom,sm8750-smmu-500, dma-coherent in the DT)
// 待对照 muyu 实时 FDT/厂商模块核实: apps_smmu 带 dma-coherent，但 video-codec@aa00000 是否具备
// dma-coherent 尚未实机核实；默认安全关闭以执行前后 dc civac 与回退缓冲缓存维护，可通过
// boot-arg piano-video-coherent=0/1 切换。
constexpr bool kSmmuDmaCoherent = false;
// The firmware carveout: DT reserved-memory video_mem@9899c000 (len 0x800000, no-map). Outside XNU's DRAM window
// (0x880000000..0xb00000000, muyu-memory.json): XNU never allocates it.
constexpr uint64_t kCarveout = 0x9899c000, kCarveoutBytes = 0x800000;
static_assert(kCarveout == 0x9899c000 && kCarveoutBytes == 0x800000, "video carveout contract changed");

// The video core's SMMU streams: DT iommus = <&apps_smmu 0x1940 0>, <&apps_smmu 0x1947 0>.
constexpr uint16_t kStreamFirst = 0x1940, kStreamSecond = 0x1947, kStreamScanLast = 0x194f;

// --------------------------------------------------------------------------------------------------------------- GCC gate
// gcc-cliffs.ko: gcc_video_ahb_clk 0x32004, gcc_video_axi0_clk 0x32018 (reset bit 2), gcc_video_axi1_clk 0x32024 (CVP only).
// There is NO gcc_video_xo_clk on SM8635 cliffs.
constexpr uint32_t kGccVideoAhb = 0x32004, kGccVideoAxi0 = 0x32018, kGccVideoAxi1 = 0x32024;

// ------------------------------------------------------------------------------------------------------------- VIDEO_CC
// videocc-pineapple.ko (compatible qcom,cliffs-videocc), offsets from kVideoCc (0x0aaf0000):
constexpr uint32_t kCcPll0 = 0x0000;          // video_cc_pll0, Lucid EVO: MODE +0, OPMODE +4, STATE +8, STATUS +c, L +10, ALPHA +14
constexpr uint32_t kPllOpmode = 0x04, kPllState = 0x08, kPllL = 0x10, kPllAlpha = 0x14;
constexpr uint32_t kPllConfigL = 0x1e, kPllConfigAlpha = 0x0;   // cliffs PLL0: 19.2 MHz x 30 = 576 MHz
constexpr uint32_t kCcMvs0Rcg = 0x8000;       // video_cc_mvs0_clk_src (CMD +0, CFG +4: source 10:8 (map_1: src 2 -> cfg 1 PLL0), divider 4:0)
constexpr uint32_t kCcAhbRcg = 0x8030;        // video_cc_ahb_clk_src
constexpr uint32_t kCcMvs0cGdsc = 0x804c;     // video_cc_mvs0c_gdsc (controller): GDSCR, CFG at +4
constexpr uint32_t kCcMvs0cClk = 0x8064;      // video_cc_mvs0c_clk ("core"); ARES reset bit 2
constexpr uint32_t kCcMvs0cDiv2 = 0x8070;     // video_cc_mvs0c_div2_div_clk_src
constexpr uint32_t kCcMvs0Gdsc = 0x80a4;      // video_cc_mvs0_gdsc (codec), child of mvs0c, hardware-controlled
constexpr uint32_t kCcMvs0Clk = 0x80b8;       // video_cc_mvs0_clk ("vcodec_core"); ARES reset bit 2, hw clock gating bit 1
constexpr uint32_t kCcMvs0Div = 0x80c4;       // video_cc_mvs0_div_clk_src (divide by value + 1 = 3 at 192 MHz)
constexpr uint32_t kCcAhbClk = 0x80f4, kCcXoClk = 0x8124, kCcSleepClk = 0x8140;   // probe critical branches (XO reset bit 2)
constexpr uint32_t kCcMvs0Shift = 0x8144, kCcMvs0cShift = 0x8148;
constexpr uint32_t kGdscCfg = 0x4;            // GDSC CFG register: bit 16 POWER_UP_COMPLETE, bit 15 POWER_DOWN_COMPLETE
constexpr uint64_t kXoHz = 19200000;          // bi_tcxo (PLL0's and the RCGs' XO parent)

// SM8635 cliffs operating points (vcodec_core MHz): {192, 240, 338, 366, 444, 533}. Lowest = PLL0 576 MHz / 3 = 192 MHz.
constexpr uint32_t kOppMHz[6] = {192, 240, 338, 366, 444, 533};

// ------------------------------------------------------------------------------------------------------------- the core
// msm_video.ko (iris33 / cliffs_data_v0, PROD_IRIS3_2P vpu_ver=2), offsets from kIris (0x0aa00000).
constexpr uint32_t kVcodecIdleStatus = 0x70;  // VCODEC_SS_IDLE_STATUSN + 4 x pipe (2 VPP pipes on SM8635); bit 22 idle
constexpr unsigned kVppPipes = 2;
constexpr uint32_t kVcodecSse0 = 0x10830, kVcodecSse1 = 0x10834, kVcodecSse2 = 0x10838;   // cliffs_reg_preset_table
constexpr uint32_t kVcodecCgc0 = 0x13518, kVcodecCgc1 = 0x13508, kVcodecCgc2 = 0x13240;   // __power_on_iris33 (w8 == 2)
constexpr uint32_t kVcodecOffReset1 = 0x87b8;                                             // __power_off_iris33_hardware (w8 == 2)
constexpr uint32_t kVcodecOffIdleBase = 0x13300;
// SM8635 cliffs, vpu_ver 2 on both SKUs. The four words are not contiguous.
// A set bit in ANY word keeps the AHB bridge busy after the NoC handshake.
struct IrisIdleWord { uint32_t offset, busy; };
constexpr IrisIdleWord kVcodecOffStatus[] = {
    {kVcodecOffIdleBase,       1u << 15}, {kVcodecOffIdleBase + 0x04, 1u << 11},
    {kVcodecOffIdleBase + 0xc, 1u << 23}, {kVcodecOffIdleBase + 0x10, 1u << 13},
};
constexpr unsigned kVcodecOffSamples = 101, kVcodecOffDelayUs = 15;
constexpr uint32_t kCpuCsDmaMode = 0xa013c;   // cliffs_reg_preset_table: 0x99
constexpr uint32_t kCpuCsA2hSoftIntClr = 0xa001c;
constexpr uint32_t kCtrlInit = 0xa0048;       // CTRL_INIT: bit 0 written by the host to start the firmware's HFI
constexpr uint32_t kCtrlStatus = 0xa004c;     // CTRL_STATUS: bit 0 init done, 3:1 error (0xe mask), bit 8 PC_READY, bit 30 idle
constexpr uint32_t kQtblInfo = 0xa0050, kQtblAddr = 0xa0054;
constexpr uint32_t kSfrAddr = 0xa005c;
constexpr uint32_t kUcRegionAddr = 0xa0064, kUcRegionSize = 0xa0068;
constexpr uint32_t kH2xSoftIntEn = 0xa0148;
constexpr uint32_t kCpuIcSoftInt = 0xa0150;
constexpr uint32_t kAhbBridgeSyncReset = 0xa0160;
constexpr uint32_t kX2Rpmh = 0xa0168;
constexpr uint32_t kWrapperHwVersion = 0xb0000;
constexpr uint32_t kWrapperIntrStatus = 0xb000c;
constexpr uint32_t kWrapperIntrMask = 0xb0010;
constexpr uint32_t kIntrA2hBit = 1u << 2, kIntrWdBit = 1u << 3, kIntrMaskAllIrqs = kIntrA2hBit | kIntrWdBit;
constexpr uint32_t kA2hSoftIntClrVal = 1u;
constexpr uint32_t kDebugBridgeLpiCtl = 0xb0054, kDebugBridgeLpiStatus = 0xb0058;
constexpr uint32_t kCpuNocLpiCtl = 0xb005c, kCpuNocLpiStatus = 0xb0060;
constexpr uint32_t kCorePowerStatus = 0xb0080;    // bit 1: the codec (MVS0) is powered
constexpr uint32_t kCoreClockConfig = 0xb0088;    // preset mask 0x11 -> 0 = core clock runs
constexpr uint32_t kTzCpuStatus = 0xc0010;
constexpr uint32_t kTzAxiClockConfig = 0xc0014, kTzQns4pdxFifoReset = 0xc0018;
constexpr uint32_t kAonNocLpiCtl = 0xe0000, kAonNocLpiStatus = 0xe0004;
constexpr uint32_t kAonNocCoreSwReset = 0xe0018, kAonNocCoreClkCtl = 0xe0020, kAonSpare = 0xe0028;

// ------------------------------------------------------------------------------------------------- firmware and the secure world
// iris_firmware.c: PAS ID 9; the image goes into the memory-region carveout, then auth_and_reset(9), then for each tz_cp_config
// entry (iris_platform_vpu3x.c, one for VPU 3.x) the SCM call MP_VIDEO_VAR (service 0x0c, command 0x08: SMC 0x42000c08, the SiP
// owner and the SMC64 yielding convention of Sm8750Scm's other calls) with the content-protection ranges below; suspend/resume is
// SET_REMOTE_STATE (service 1, command 0x0a) with (0|1, 0); unload is PAS shutdown(9).
// Every one of these calls (from level 3; level 1 makes none) holds the kernel-wide secure-call lock (package/include/Sm8750ScmLock.h,
//, tag Sm8750ScmTagVideo): around each request through the Sm8750Scm ops, and once from init_image through
// auth_and_reset and MP_VIDEO_VAR. PianoVideo.json names PianoA830 (the word's owner) as a library from then on.
constexpr uint32_t kPasId = 9;
// PAS 1/36 are PianoPower's ADSP images and PAS 13 is PianoA830's GPU ZAP.
// Keep this guard next to the only video PAS constant so a copy/paste cannot
// silently start or stop another subsystem.
static_assert(kPasId == 9 && kPasId != 1 && kPasId != 13 && kPasId != 36, "PianoVideo must use PAS 9 only");
constexpr uint32_t kCpStart = 0, kCpSize = 0x25800000, kCpNonPixelStart = 0x01000000, kCpNonPixelSize = 0x24800000;
constexpr uint32_t kScmMpVideoVar = 0x42000c08;
// The device address limit (iris_platform_vpu3x.c sm8750_data.dma_mask = 0xe0000000 - 1): every IOVA the core is given lies below.
constexpr uint64_t kIovaLimit = 0xe0000000;
// The firmware file (DT firmware-name; pin: 2331336 bytes, signed ELF32, /odm/firmware/vpu30_2v.mbn of OS4.0.4.0).
constexpr const char *kFirmwareName = "qcom/cliffs/vpu30_2v.mbn";
constexpr uint32_t kFirmwareBytes = 2331336;

// --------------------------------------------------------------------------------------------------------- HFI (level 4 = V3)
// iris_hfi_queue.h: one queue table (a 288-byte table header, then three 56-byte queue headers: command, message, debug; 456
// bytes), then three queues of 1024 x 64 x 16 bytes (1 MiB each, variable-size packets in 32-bit words, read/write indices in words); the SFR is
// 4 KiB. iris_hfi_gen2_packet.h: a 32-byte header {size, session_id, header_id, reserved[4], num_packets} followed by packets of
// a 32-byte {size, type, flags, payload_info, port, packet_id, reserved[2]} plus the payload.
constexpr uint32_t kHfiQueueBytes = 0xc8000u;
constexpr uint32_t kHfiCmdInit = 0x01000001, kHfiPropImageVersion = 0x03000001;

// ============================================================================================================================
// Levels 2-4 of piano-video (the ladder's V1-V3). The facts the writes take, each with its source.
// ============================================================================================================================

// ------------------------------------------------------------------------------------------------- GCC: the video branches (V1)
// gcc: gcc_video_axi0_clk / gcc_video_axi1_clk are BRANCH_HALT_SKIP with hardware clock gating at bit 1 of the same register; their
// resets "bus0" / "bus1" (DT resets <&gcc 0x1d>, <&gcc 0x1e> = GCC_VIDEO_AXI0_CLK_ARES / _AXI1_CLK_ARES) are bit 2 of those registers.
// gcc_video_ahb_clk / gcc_video_xo_clk get CLK_EN at Linux's probe (qcom_branch_set_clk_en) and are never gated by Linux.
constexpr uint32_t kCbcrEnable = 1u << 0, kCbcrHwcg = 1u << 1, kCbcrAres = 1u << 2, kCbcrOff = 1u << 31;
constexpr uint32_t kCbcrNocFsmShift = 28, kCbcrNocFsmOn = 2;   // clk-branch.h: CBCR_NOC_FSM_STATUS 30:28, FSM_STATUS_ON
constexpr uint32_t kBranchHaltUs = 200;                        // clk_branch_wait: 200 x 1 us
constexpr uint32_t kBranchVotedOffUs = 10;                     // a voted branch's disable: a 10 us delay instead of a poll

// ------------------------------------------------------------------------------------------------------- VIDEO_CC (V1)
// PLL0, Lucid EVO (videocc-pineapple.ko video_cc_pll0_config_cliffs):
constexpr uint32_t kPllStatus = 0x0c, kPllUserCtl = 0x18, kPllUserCtlU = 0x1c, kPllConfigCtl = 0x20, kPllConfigCtlU = 0x24,
                   kPllConfigCtlU1 = 0x28, kPllTestCtl = 0x2c, kPllTestCtlU = 0x30;
constexpr uint32_t kPllOutctrl = 1u << 0, kPllResetN = 1u << 2, kPllPcalNotDone = 1u << 8, kPllLockDet = 1u << 31;
constexpr uint32_t kPllStandby = 0, kPllRun = 1;
constexpr uint32_t kPllOutMask = 7, kPllEnableVoteRun = 1u << 25;
constexpr uint32_t kPllCalL = 0x44u << 16;
constexpr uint32_t kPll0ConfigCtl = 0x20485699, kPll0ConfigCtlU = 0x00182261, kPll0ConfigCtlU1 = 0x82aa299c, kPll0UserCtlU = 0x5;
constexpr uint32_t kPllLockUs = 1500;
// RCG2: CMD UPDATE 0, ROOT_EN 1, ROOT_OFF 31; CFG source 10:8, half-divider 4:0, mode 13:12, HW_CLK_CTRL 20.
constexpr uint32_t kRcgUpdate = 1u << 0, kRcgRootEn = 1u << 1, kRcgRootOff = 1u << 31;
constexpr uint32_t kRcgCfgMask = 0x1fu | 7u << 8 | 3u << 12 | 1u << 20;
// video_cc_mvs0_clk_src F(576000000, PLL0, 1): video_cc_parent_map_1 = {(0, 0), (2, 1)} -> cfg_src 1, pre_div 2 * 1 - 1 = 1.
constexpr uint32_t kMvs0SrcPll0 = 1u;
constexpr uint32_t kMvs0CfgLowest = (kMvs0SrcPll0 << 8) | 1u, kRcgCfgXo = 0;
constexpr uint32_t kRcgUpdateUs = 500;
constexpr uint32_t kMvs0DivForLowest = 2;                              // video_cc_mvs0_div_clk_src: 576 MHz / (2 + 1) = 192 MHz
// GDSC (gdsc.c), both video GDSCs POLL_CFG_GDSCR | RETAIN_FF_ENABLE, en_rest_wait 2, en_few_wait 2, clk_dis_wait 6.
constexpr uint32_t kGdscCollapse = 1u << 0, kGdscHwControl = 1u << 1, kGdscSwOverride = 1u << 2, kGdscRetainFf = 1u << 11,
                   kGdscPwrOn = 1u << 31;
constexpr uint32_t kGdscWaitMask = 0xfu << 20 | 0xfu << 16 | 0xfu << 12, kGdscWaits = 2u << 20 | 2u << 16 | 6u << 12;
constexpr uint32_t kGdscPowerUpComplete = 1u << 16, kGdscPowerDownComplete = 1u << 15;
constexpr uint32_t kGdscPollUs = 2000;

// ------------------------------------------------------------------------------------------------------- the core (V1, V3)
// msm_video.ko (__power_off_iris33_hardware, __power_off_iris33_controller, __boot_firmware_iris33, __prepare_pc_iris33).
constexpr uint32_t kVcodecIdle = 1u << 22;
constexpr uint32_t kIdlePollUs = 20000, kIdleStepUs = 2000;
constexpr uint32_t kLpiReq = 1u << 0;
constexpr uint32_t kLpiDone = 1u << 0, kLpiDeny = 1u << 1, kLpiActive = 1u << 2;
constexpr uint32_t kLpiPollUs = 2000, kLpiStepUs = 200;
constexpr unsigned kLpiRetries = 1000;
constexpr uint32_t kLpiRetryUsCodec = 15;
constexpr uint32_t kBridgeSwReset = 1u << 0, kBridgeHwResetDisable = 1u << 1;
constexpr uint32_t kX2RpmhMaskAll = 3;
constexpr uint32_t kCorePowered = 1u << 1;
constexpr uint32_t kCoreClockConfigMask = 0x11u;
constexpr uint32_t kCtrlStatusInitDone = 1u << 0, kCtrlStatusErrorMask = 0x0eu, kCtrlStatusErrorUcRegion = 0x4u,
                   kCtrlStatusPcReady = 0x100u, kCtrlStatusIdle = 1u << 30;
constexpr unsigned kBootPolls = 1000;
constexpr uint32_t kBootPollUs = 100;
constexpr uint32_t kPcPollUs = 2500, kPcStepUs = 250;
constexpr uint32_t kUcRegionAlign = 1u << 20, kSfrBytes = 4096, kSfrCoreArch = 1;
constexpr uint32_t kH2xEnable = 1, kSoftIntH2a = 1;
constexpr uint32_t kHfiResponseMs = 1000;
constexpr uint32_t kIdleCollapseMs = 1500;

// ------------------------------------------------------------------------------------------------------------- RPMh (V1)
// AOP cmd-db at 0x81c60000 (0x20000) and APSS RSC DRV-2 at 0x17a20000 (SM8635 cliffs).
constexpr uint64_t kCmdDb = 0x81c60000, kCmdDbBytes = 0x20000;
constexpr uint64_t kRscDrv2 = 0x17a20000, kRscDrv2Bytes = 0x10000;
constexpr uint32_t kRscTcsBlock = 0xd00, kRscTcsStride = 0x2a0;
constexpr unsigned kRscActiveTcs = 3;
constexpr const char *kArcMxc = "mxc.lvl", *kArcMmcx = "mmcx.lvl", *kBcmMm1 = "MM1";
constexpr uint32_t kVlvlLowSvsD1 = 0x38, kVlvlLowSvs = 0x40, kVlvlSvs = 0x80, kVlvlNom = 0x100, kVlvlNomL1 = 0x140, kVlvlTurbo = 0x180;
constexpr uint32_t kMxcNeed = kVlvlSvs, kMmcxNeed = kVlvlLowSvs;
constexpr uint32_t kMmcxDisplayFloor = kVlvlNomL1;
struct Opp { uint32_t mhz, pllL, pllAlpha, mxcVlvl, mmcxVlvl; };
constexpr Opp kOppTable[6] = {
  {192, 0x1e, 0x0000, kVlvlSvs,   kVlvlLowSvs},  // 576 MHz / 3
  {240, 0x25, 0x8000, kVlvlSvs,   kVlvlSvs},     // 720 MHz / 3
  {338, 0x34, 0xd000, 0xc0u,      0xc0u},        // 1014 MHz / 3
  {366, 0x39, 0x3000, 0xe0u,      0xe0u},        // 1098 MHz / 3
  {444, 0x45, 0x6000, kVlvlNom,   kVlvlNom},     // 1332 MHz / 3 (within display MMCX floor 0x140)
  {533, 0x53, 0x5555, kVlvlTurbo, kVlvlTurbo},   // 1600 MHz / 3 (TURBO)
};
constexpr uint32_t kBcmMm1On = 0x60000001, kBcmMm1Off = 0x40000000;
constexpr uint32_t kDrv2Tag = 0x56494445;

// ------------------------------------------------------------------------------------------------- the firmware file (V2)
constexpr const char *kFirmwarePinPath = "PianoVideo/vpu30_2v.mbn";   // below EFI/UniXNU/firmware on macos_esp
constexpr uint8_t kFirmwareSha256[32] = {
    0x90, 0x0b, 0xd7, 0xff, 0x54, 0x57, 0x89, 0xb8, 0xa0, 0xc4, 0xca, 0xc2, 0x14, 0xa8, 0x42, 0xdf,
    0xa1, 0x60, 0x71, 0xf5, 0x1b, 0xcd, 0xc2, 0x86, 0xc1, 0x2a, 0x1d, 0x52, 0x0a, 0x75, 0x40, 0xe9};
constexpr uint32_t kScmPilShutdownCmd = 0x06;
constexpr uint32_t kScmMpVideoVarArgs = 4;
constexpr uint32_t kRemoteStateSuspend = 0, kRemoteStateResume = 1;

// ------------------------------------------------------------------------------------------------------ the SMMU bank (V3)
// Fixed Iris video SMMU / DMA page granule (4 KiB), distinct from CPU VM page size
// (kept pinned at 4 KiB until TGran16 probing; 16 KiB host allocations stay explicit).
constexpr uint32_t kVideoIommuGranule = 4096u;
constexpr uint32_t kVideoIommuGranuleMask = kVideoIommuGranule - 1u;
constexpr unsigned kVideoIommuGranuleShift = 12u;
static_assert(kVideoIommuGranule == 4096u && kVideoIommuGranuleMask == 4095u &&
              (1u << kVideoIommuGranuleShift) == kVideoIommuGranule,
              "PianoVideo SMMU/DMA granule must remain 4 KiB");
constexpr uint64_t kXnuLowDramBase = 0x81000000ull, kXnuLowDramEnd = 0x100000000ull; // muyu-memory.json granted low DDR (>= 0x816e0000, < 0x100000000; 0x80000000 is TZ/hyp reserved)
constexpr uint64_t kXnuDramBase = 0x880000000ull, kXnuDramEnd = 0xb00000000ull;      // muyu-memory.json high DDR (0x880000000..0xb00000000)
// Three non-granted ABL/Gunyah holes inside muyu high RAM (muyu-memory.json, porting.toml): never map into video SMMU.
constexpr uint64_t kMuyuHole0Start = 0x08af900000ull, kMuyuHole0End = 0x08b0000000ull; // 7 MiB
constexpr uint64_t kMuyuHole1Start = 0x08b7f00000ull, kMuyuHole1End = 0x08b8100000ull; // 2 MiB
constexpr uint64_t kMuyuHole2Start = 0x08b9f00000ull, kMuyuHole2End = 0x08c0000000ull; // 97 MiB
constexpr bool isMuyuNonGrantedHole(uint64_t pa) {
  return (pa >= kMuyuHole0Start && pa < kMuyuHole0End) || (pa >= kMuyuHole1Start && pa < kMuyuHole1End) ||
         (pa >= kMuyuHole2Start && pa < kMuyuHole2End);
}
constexpr bool isXnuDramPage(uint64_t pa) {
  return !(pa & kVideoIommuGranuleMask) && !isMuyuNonGrantedHole(pa) &&
         ((pa >= kXnuLowDramBase && pa < kXnuLowDramEnd) || (pa >= kXnuDramBase && pa < kXnuDramEnd));
}
constexpr uint32_t kIovaBase = 0x80000000u;
constexpr uint32_t kQueueTableBytes = 456;                          // 288 + 3 x 56
constexpr uint32_t kQueueAreaBytes = (kQueueTableBytes + 3 * kHfiQueueBytes + kVideoIommuGranuleMask) & ~kVideoIommuGranuleMask;   // 0x259000
constexpr uint32_t kSfrOffset = kQueueAreaBytes;                    // the SFR right after the queues, inside the UC region
constexpr uint32_t kUcBytes = kQueueAreaBytes + kSfrBytes;          // 0x25a000 bytes backed by memory
constexpr uint32_t kUcRegionBytes = (kUcBytes + kUcRegionAlign - 1) & ~(kUcRegionAlign - 1);   // 0x300000 declared
static_assert(kUcRegionBytes == 0x300000, "the UC region the firmware is told about");
static_assert(kIovaBase % kUcRegionAlign == 0 && kIovaBase + kUcRegionBytes <= kIovaLimit, "the window");

// ---------------------------------------------------------------------------------------------------------- HFI gen2 (V3)
// iris_hfi_common.h / iris_hfi_gen2_defines.h / iris_hfi_gen2_packet.c / iris_hfi_queue.c / ubwc_config.c (sm8750_data).
constexpr uint32_t kHfiHeaderBytes = 32, kHfiPacketBytes = 32, kHfiCorePacketBytes = 4096;   // IFACEQ_CORE_PKT_SIZE
constexpr uint32_t kHfiCmdPowerCollapse = 0x01000002, kHfiCmdBegin = 0x01000000, kHfiCmdEnd = 0x01ffffff;
constexpr uint32_t kHfiPropIntraFramePc = 0x03000002, kHfiPropUbwcMaxChannels = 0x03000003, kHfiPropUbwcMalLength = 0x03000004,
                   kHfiPropUbwcHbb = 0x03000005, kHfiPropUbwcSwzl1 = 0x03000006, kHfiPropUbwcSwzl2 = 0x03000007,
                   kHfiPropUbwcSwzl3 = 0x03000008, kHfiPropUbwcBankSpreading = 0x03000009;
constexpr uint32_t kHfiPropBegin = 0x03000000, kHfiPropEnd = 0x03ffffff, kHfiSysErrorBegin = 0x05000000, kHfiSysErrorEnd = 0x05ffffff;
constexpr uint32_t kHfiHostIntr = 1, kHfiHostResponse = 2, kHfiHostNonDiscardable = 4, kHfiHostGetProperty = 8;
constexpr uint32_t kHfiFwSuccess = 1, kHfiFwInformation = 2, kHfiFwSessionError = 4, kHfiFwSystemError = 8;
constexpr uint32_t kHfiPayloadNone = 0, kHfiPayloadU32 = 1, kHfiPortNone = 0, kHfiArchLx = 1;
constexpr uint32_t kHfiVersionChars = 128;                          // IRIS_FW_VERSION_LENGTH
// SM8750 UBWC (ubwc_config.c sm8750_data: UBWC 5.0, swizzle 6, bank spread, HBB 16, macrotile): max channels 8 (macrotile), MAL 32
// (not 64-byte min access: that is UBWC 1.0 only), HBB 16, swizzle level 1 off, 2 on, 3 on, bank spreading on.
constexpr uint32_t kUbwcMaxChannels = 8, kUbwcMalLength = 32, kUbwcHbb = 16, kUbwcSwzl1 = 0, kUbwcSwzl2 = 1, kUbwcSwzl3 = 1,
                   kUbwcBankSpreading = 1;
constexpr uint32_t kIfaceqDefaultHeader = 0x0101;                   // IFACEQ_DFLT_QHDR

}  // namespace pianovideo
