// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Xiaomi Pad 7 Pro (muyu, SM8635 cliffs) facts for the WCN7850 ("Hamilton 2.0") Bluetooth path, as Sm8750Bluetooth reads them.
// Sources verified against this unit's live /sys/firmware/fdt, gcc-cliffs.ko, pinctrl-cliffs.ko, and /vendor/bt_firmware/image/:
//   DT    = live-fdt.dts: qupv3_1_geni_se@8c0000 (clocks m-ahb / s-ahb, iommus <apps_smmu 0x423 0>),
//           qupv3_se10_4uart@888000 (qcom,msm-geni-serial-hs: interrupts <0 0x248 4> -> SPI 584 / INTID 616, clock se-clk,
//           pinctrl qupv3_se10_cts..rx gpio40..43), bt_wcn6750 (qcom,wcn6750-bt: bt-reset-gpio <tlmm 156 0>,
//           wl-reset-gpio <tlmm 35 0>, bt-sw-ctrl-gpio <tlmm 80 0>, shared PMU supplies via PianoWcnRails.h).
//   GCC   = stock gcc-cliffs.ko: wrapper 1 vote register 0x52010 (core bit 0, s-ahb bit 1, m-ahb bit 2, core2x bit 3, s2 bit 6),
//           branch CBCRs 0x23150/0x23154/0x23158/0x23168/0x1e274, RCG gcc_qupv3_wrap1_s2_clk_src at 0x1e280, gcc_parent_map_0,
//           16-entry ftbl_gcc_qupv3_wrap0_s0_clk_src (7.3728 MHz .. 120 MHz).
//   PINS  = stock pinctrl-cliffs.ko: gpio40..43 function 1 = qup1_se2_l0..l3; gpio35 WLAN_EN, gpio80 SW_CTRL, gpio156 BT_EN (func 0).
#pragma once
#include <stdint.h>
#include "MuyuWifiBoard.h"

namespace sm8750bt {

// ---- the serial engine: QUP1 (wrapper qupv3_1_geni_se@8c0000) SE2 = "hsuart0" (qupv3_se10_4uart@888000) ----
constexpr uint64_t kSe6 = 0x00888000, kSe6Bytes = 0x4000;
constexpr uint64_t kQup2 = 0x008c0000, kQup2Bytes = 0x2000;
constexpr uint32_t kQupHwVersion = 0x4;        // the wrapper's QUPV3_HW_VER (major 31:28, minor 27:16, step 15:0)
constexpr uint32_t kSpiUart14 = 584;           // DT interrupts <0 0x248 4>: GIC INTID 616
constexpr uint16_t kStreamQup2 = 0x423;        // the wrapper's SMMU stream (SE DMA); the GPI DMA engine is 0x436 (not used)

// ---- GCC (clock-controller@100000) ----
constexpr uint64_t kGcc = 0x00100000;
// The QUP1 votes: one word, one bit per branch (BRANCH_HALT_VOTED). The word is shared with every QUP1 user.
constexpr uint32_t kGccQup2Vote = 0x52010;
enum : uint32_t { kVoteCore = 1u << 0, kVoteSAhb = 1u << 1, kVoteMAhb = 1u << 2, kVoteCore2x = 1u << 3, kVoteS6 = 1u << 6 };
constexpr uint32_t kVoteBits = kVoteCore | kVoteSAhb | kVoteMAhb | kVoteCore2x | kVoteS6;
// Branch CBCRs: bit 31 CLK_OFF, bit 1 HW_CTL (hardware gating: may read CLK_OFF while idle although voted), bit 0 CLK_ENABLE.
struct Branch {
  const char *name;
  uint32_t cbcr;
  uint32_t vote;
  bool hwcg;   // GCC's hwcg_reg/hwcg_bit: the AHB branches are gated by hardware when idle
};
constexpr Branch kBranches[] = {
  {"m-ahb", 0x23150, kVoteMAhb, true}, {"s-ahb", 0x23154, kVoteSAhb, true}, {"core", 0x23158, kVoteCore, false},
  {"core2x", 0x23168, kVoteCore2x, false}, {"s2", 0x1e274, kVoteS6, false},
};
constexpr unsigned kBranchCount = sizeof kBranches / sizeof kBranches[0];
enum : unsigned { kBrMAhb = 0, kBrSAhb, kBrCore, kBrCore2x, kBrS6 };
constexpr uint32_t kCbcrClkOff = 1u << 31, kCbcrHwCtl = 1u << 1;
// The SE2 clock source: an RCG (gcc_qupv3_wrap1_s2_clk_src, DFS-capable) at 0x1e280: CMD +0 (bit 0 update, bit 31 root off),
// CFG +4 (4:0 half divider 2d-1, 10:8 source, 13:12 M/N mode), M +8, N +0xc (~(N - M)), D +0x10, 16-bit M/N; DFS (RCG): CMD_DFSR
// +0x14 (bit 0 enabled, 4:1 the current level), PERF_DFSR(l) +0x1c + 4l (CFG's layout), PERF_M_DFSR(l) +0x5c + 4l,
// PERF_N_DFSR(l) +0x9c + 4l, eight levels.
constexpr uint32_t kGccS6Rcg = 0x1e280;
constexpr uint32_t kRcgCfg = 0x4, kRcgM = 0x8, kRcgN = 0xc, kRcgD = 0x10, kRcgDfsCmd = 0x14, kRcgDfsPerf = 0x1c, kRcgDfsM = 0x5c,
                   kRcgDfsN = 0x9c, kRcgDfsLevels = 8;
// gcc_parent_map_0 of gcc-cliffs.ko: 0 TCXO 19.2 MHz, 1 GPLL0 600 MHz, 6 GPLL0 even 300 MHz (GPLL0 / 2).
constexpr uint32_t kRcgParentHz[8] = {19200000, 600000000, 0, 0, 0, 0, 300000000, 0};
// The RCG's frequency table (ftbl_gcc_qupv3_wrap0_s0_clk_src in gcc-cliffs.ko). 115200 x 16 = 1.8432 MHz is 7.3728 MHz / 4;
// 3200000 x 16 = 51.2 MHz is the 51.2 MHz entry itself (GPLL0 even x 64 / 375).
constexpr uint32_t kS6Rates[] = {7372800,  14745600, 19200000, 29491200,  32000000,  48000000,  51200000,  64000000,
                                 75000000, 80000000, 96000000, 100000000, 102400000, 112000000, 117964800, 120000000};
constexpr unsigned kS6RateCount = sizeof kS6Rates / sizeof kS6Rates[0];
struct RcgEntry {
  uint32_t hz;
  uint8_t source, halfDivider;
  uint16_t m, n;
};
constexpr RcgEntry kS6Table[] = {
  {7372800, 6, 1, 384, 15625},  {14745600, 6, 1, 768, 15625},  {19200000, 0, 1, 0, 0},       {29491200, 6, 1, 1536, 15625},
  {32000000, 6, 1, 8, 75},      {48000000, 6, 1, 4, 25},       {51200000, 6, 1, 64, 375},    {64000000, 6, 1, 16, 75},
  {75000000, 6, 7, 0, 0},       {80000000, 6, 1, 4, 15},       {96000000, 6, 1, 8, 25},      {100000000, 1, 11, 0, 0},
  {102400000, 6, 1, 128, 375},  {112000000, 6, 1, 28, 75},     {117964800, 6, 1, 6144, 15625}, {120000000, 1, 9, 0, 0},
};
static_assert(sizeof kS6Table / sizeof kS6Table[0] == kS6RateCount, "one table entry per rate");
constexpr uint32_t kRcgCmdUpdate = 1u << 0, kRcgCmdRootOff = 1u << 31, kRcgUpdatePolls = 500;
constexpr uint32_t kRcgCfgMask = 0x1fu | 7u << 8 | 3u << 12 | 1u << 20;   // half divider, source, M/N mode, hardware control
// The GCC window levels 2 and up map: the vote word, the five CBCRs and the RCG (0x100000 + 0x60000, MuyuTouch's window).
constexpr uint64_t kGccBytes = 0x60000;

// ---- TLMM (pinctrl@f000000 + tile 0x100000 = 0x0f100000): the UART's pins and the PMU's TLMM lines (including BT_EN) ----
// Pin n: configuration at n * 0x1000 (pull 1:0 (0 none, 1 down, 2 keeper, 3 up), function 5:2, drive 8:6 ((v + 1) * 2 mA),
// output enable 9), input (bit 0) and output (bit 1) at +4.
constexpr uint64_t kTlmm = 0x0f100000;
constexpr uint32_t kTlmmStride = 0x1000;
struct Pin {
  const char *name;
  unsigned gpio;
  uint8_t function;   // the function the DT's state selects (0 = plain GPIO)
  int8_t pull;        // -1 down, 0 none, 1 up (the DT's state)
  bool output;        // a GPIO driven by the platform/PMU (WLAN_EN, BT_EN)
};
// DT: qupv3_se10_cts gpio40 none, rts gpio41 pull-down, tx gpio42 pull-up, rx gpio43 none (function 1 = qup1_se2_l0..l3, 2 mA);
// wlan-en-gpio gpio35, bt-sw-ctrl-gpio gpio80, bt-reset-gpio gpio156 (bt_en_sleep: gpio, pull-down, output-low, 2 mA).
constexpr Pin kPins[] = {
  {"CTS", 40, 1, 0, false},
  {"RTS", 41, 1, -1, false},
  {"TX", 42, 1, 1, false},
  {"RX", 43, 1, 0, false},
  {"WLAN_EN", MUYU_WIFI_WLAN_EN, 0, -1, true},
  {"SW_CTRL", MUYU_WIFI_SW_CTRL, 0, 0, false},
  {"BT_EN", MUYU_WIFI_BT_EN, 0, -1, true},
};
constexpr unsigned kPinCount = sizeof kPins / sizeof kPins[0];
enum : unsigned { kPinCts = 0, kPinRts, kPinTx, kPinRx, kPinWlanEn, kPinSwCtrl, kPinBtEn };
constexpr uint64_t tlmmCfg(unsigned gpio) { return kTlmm + uint64_t(gpio) * kTlmmStride; }
constexpr uint64_t tlmmIo(unsigned gpio) { return tlmmCfg(gpio) + 4; }
// Level 2+ window: gpio0 .. gpio159 (covers UART 40..43, WLAN_EN 35, SW_CTRL 80, BT_EN 156); only UART 40..43 and BT_EN 156 are written.
constexpr uint64_t kTlmmBytes = 0xa0000;
constexpr unsigned kUartDriveMa = 2;   // the DT's drive-strength for all four UART pins and BT_EN
// BT_EN low before it rises when it was found high (an earlier start stopped first).
constexpr unsigned kBtEnLowMs = 100;

// ---- apps SMMU (iommu@15000000, ARM SMMUv2 / MMU-500): read only here ----
constexpr uint64_t kSmmu = 0x15000000, kSmmuBytes = 0x100000;

// ---- the link and the controller ----
// Initial 115200 (QCA UART ROM default), operating 3200000 (baud index 0x11 in stock hmtnv20.bin tag 17). Hardware flow control (CTS/RTS).
constexpr uint32_t kInitBaud = 115200, kOperBaud = 3200000;
// WCN7850 PMU power-up delay (matches PianoWifi/WifiHw.h kPmuPowerUpMs = 100).
constexpr unsigned kPmuPowerUpMs = 100;

// ---- firmware (never in this repository: read at run time from the tablet's own partition) ----
// Stock bluetooth_a FAT image, directory image/: hmtbtfw20.tlv (266260 bytes, ROM 0x20 TLV patch),
// hmtnv20.bin (9492 bytes) and board-specific hmtnv20.bXX / hmtnv20.bXXXX.
constexpr const char *const kFirmwarePartitions[] = {"bluetooth_a", "bluetooth_b"};
constexpr const char *const kFirmwareDirs[] = {"image"};
constexpr uint32_t kStockRampatchBytes = 266260, kStockNvmBytes = 9492;
constexpr uint8_t kStockRom = 0x20;
// The largest file level 4 holds in memory at once (the rampatch is read whole once, then sent from memory).
constexpr uint32_t kFirmwareMaxBytes = 512 * 1024, kNvmMaxBytes = 16 * 1024;

// ---- the unit's Bluetooth address (private: never in this repository, never logged) ----
// Check /arm-io/sm8750-bt then /arm-io/piano-bt for the optional six-byte bt-address
// (most significant byte first). Level 4 reads the
// property at run time, writes it with the vendor command and checks it by Read BD_ADDR.
// Without it the controller keeps its NVM's default address (reported as such).
constexpr const char *kAddressNode = "/arm-io/sm8750-bt";
constexpr const char *kAddressNodeAlt = "/arm-io/piano-bt";
constexpr const char *kAddressProperty = "bt-address";

// ---- RPMh for the rails (PianoWcnRails.h): the AOP command database and apps DRV-2, as PianoWifi's WifiHw.h has them ----
constexpr uint64_t kCmdDb = 0x81c60000, kCmdDbBytes = 0x20000;
constexpr uint64_t kRscDrv2 = 0x17a20000, kRscDrv2Bytes = 0x10000;
constexpr uint32_t kRscTcsBlock = 0xd00;

}  // namespace sm8750bt
