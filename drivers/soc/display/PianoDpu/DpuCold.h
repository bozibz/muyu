// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoDpu cold path for Xiaomi Pad 7 Pro (muyu, SM8635 cliffs, DPU 10.0.1, CSOT O81 dual-DSI DSC).
//
// Hardware configuration and sequencing references:
//   - muyu live FDT (muyu-live-fdt.dtb): dispcc@af00000 (qcom,cliffs-dispcc), gdsc@af09000 / gdsc@af0b000,
//     mdss_mdp@ae00000 (DPU 10.0.1, UBWC 4.3, 2 VIG + 5 DMA, 4 LM, 3 DSPP, 2 DSC / 3 encoders),
//     disp_rsc@af20000 (DRV-0, tcs-offset 0x1c00, tcs-stride 0x150), mdss_dsi0/1 (v2.8), mdss_dsi_phy0/1 (v5.2, 4nm),
//     qcom,mdss_dsi_o81_42_02_0b_dualdsi_dsc_vid (reset GPIO 2, VSP GPIO 74, VSN GPIO 75, 30 bpp, 1.18919 GHz).
//   - Existing verified repo headers: DpuHw.h, DpuSurvey.h, DpuPanel.h, DpuSlices.h.
//   - (DPU 10.0.1 live winZ11 readback) and (DISP_RSC stride).
//
//   - O81 stock msm_drm call ordering (see docs/muyu-sleep-wake.md).
// piano-dpu-panel contract:
//   0  off (explicit opt-out).
//   1  light panel sleep (DpuPanel.h): DCS 0x28 (display-off) + 0x10 (sleep-in) + stop INTF1/2 timing engines.
//      Fast wake, zero PLL risk.
//   2  staged system sleep: DCS 0x28/0x10/0x4f, then DSI hosts/PHYs off, then CSOT O81 reset/VSN/VSP/VDDIO off,
//      SM8635 dispcc-cliffs branch clocks off + MDSS_GDSC collapse + drop DISP_RSC/MMCX vote.
//      Wake re-acquires DISP_RSC/MMCX vote, rebuilds dispcc-cliffs Lucid EVO PLL(s), raises MDSS_GDSC, restores
//      branches/UBWC4.3/VBIF/DSI/PHY, runs O81 reset + init sequence + 0x11 + 0x29, restores DPU 10.0.1 state,
//      flushes CTL, compares against the pre-sleep snapshot, and rolls back fail-safely on any error or mismatch.
//
// Compile-time verification gates (all enabled in current SM8635 cliffs tree):
//   kCliffsPllOffsetsVerified, kCliffsAuxClocksVerified, kCliffsGdscCfgVerified, and kO81InitCommandsVerified
//   are currently true; setting any gate to false forces piano-dpu-panel=2 to fall back safely to Level 1.
#pragma once
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include "DpuPanel.h"
#include "DpuSurvey.h"

namespace pianodpu {
namespace cold {

// ------------------------------------------------------------------------------------------------- sleep levels & stages
enum PanelSleepLevel : unsigned {
  kPanelSleepOff = 0u,
  kPanelSleepLight = 1u,
  kPanelSleepCold = 2u,
};

enum : unsigned { kHosts = 0u, kPanel = 1u, kLink = 2u, kMdssDepth = 3u };

// Strict opt-in parser: only exact 2 enables Level 2 cold power-down; any other nonzero value selects Level 1.
constexpr PanelSleepLevel resolvePanelSleepLevel(unsigned bootArg)
{
  return bootArg == kPanelSleepOff    ? kPanelSleepOff
         : bootArg == kPanelSleepCold ? kPanelSleepCold
                                      : kPanelSleepLight;
}

// -------------------------------------------------------------------------------- fail-closed SM8635 verification gates
// Flip to true ONLY after live SM8635 readback/DT/qualification confirms the exact register offsets / init bytes.
//   - kO81InitCommandsVerified: true — exact byte-for-byte table extracted from muyu-live-fdt.dtb
//     (qcom,mdss_dsi_o81_42_02_0b_dualdsi_dsc_vid timing@120/timing@144/timing@90, verified by dpu_cold_o81_host).
//   - kCliffsPllOffsetsVerified: true — winZ22/winZ23-16k live dispcc@0af00000 readback confirmed Lucid EVO PLL0 at 0x0000
//     (locked: mode=e0000005, op=1, l=0044005d [CAL_L=0x44, L=0x5d], alpha=c000, user=1, user_u=5, cfg=20485699/00182261/82aa299c,
//     test=0/3) and PLL1 at 0x1000 (standby: mode=00000100, op=0, user=1, user_u=805, identical cfg).
//   - kCliffsGdscCfgVerified: true — winZ22/winZ23-16k live readback confirmed CFG_GDSCR = GDSCR + 0x4 (0x9004):
//     9000=f822f800/9004=04070000 (ON: bit 31 PWR_ON=1, bit 16 UP=1, bit 15 DOWN=0) vs
//     b000=0022f801/b004=04088000 (OFF: bit 31 PWR_ON=0, bit 16 UP=0, bit 15 DOWN=1).
//   - kCliffsAuxClocksVerified: true — winZ23-16k MuyuDispccProbe scanned 0x8000..0x84fc, 0xc000..0xc03c, 0xe000..0xe080, 0xf000
//     and decoded the exact 0x18-stride RCG2 table (9 DSI/MDSS RCGs + 2 byte reg_div_ctrl regs) and active DSI CBCRs.
//     Ambiguous non-CBCR words (0x8010/0x8014, 0x801c/+4) and RSCC/AON blocks (0xc000..0xc03c, 0xe000..0xe080) remain untouched.
constexpr bool kCliffsPllOffsetsVerified = true;
constexpr bool kCliffsAuxClocksVerified = true;
constexpr bool kCliffsGdscCfgVerified = true;
constexpr bool kO81InitCommandsVerified = true;

// ------------------------------------------------------------------------------- CSOT O81 panel facts (muyu-live-fdt.dtb)
// qcom,mdss_dsi_o81_42_02_0b_dualdsi_dsc_vid
constexpr unsigned kO81ResetGpio = 2u;   // qcom,platform-reset-gpio = <tlmm 0x02 0>
constexpr unsigned kO81VspGpio = 74u;    // display_gpio_regulator_vsp = <tlmm 0x4a 0> (+5.8 V)
constexpr unsigned kO81VsnGpio = 75u;    // display_gpio_regulator_vsn = <tlmm 0x4b 0> (-5.8 V)
constexpr unsigned kO81Pins[3] = {kO81ResetGpio, kO81VspGpio, kO81VsnGpio};

constexpr uint32_t kO81VddioMicrovolts = 1900000u;   // pmxr2230_l8 (0x1cfde0 uV)
constexpr uint32_t kO81BiasMicrovolts = 5800000u;    // vsp/vsn (0x588040 uV)
constexpr uint32_t kO81VddioPostOnMs = 2u, kO81VddioPostOffMs = 2u;
constexpr uint32_t kO81VspPostOnMs = 2u, kO81VspPostOffMs = 2u;
constexpr uint32_t kO81VsnPostOnMs = 2u, kO81VsnPostOffMs = 2u;

// qcom,mdss-dsi-reset-sequence = <0 10 1 3 0 3 1 15>
struct ResetStep {
  bool high;
  uint32_t ms;
};
constexpr ResetStep kO81ResetSeq[4] = {
    {false, 10u},
    {true, 3u},
    {false, 3u},
    {true, 15u},
};

// qcom,mdss-dsi-off-command: <0x5000000 0x14000128 0x5000000 0x64000110 0x5000000 0x14f>
//   (DCS 0x28 display-off wait 20 ms, 0x10 sleep-in wait 100 ms, 0x4f deep standby wait 0 ms; Level 2 only).
// qcom,mdss-dsi-on-command tail: DCS 0x11 (wait 120 ms), 0x29 (wait 0 ms in DTS; 10 ms conservative margin).
struct OffStep {
  uint8_t cmd;
  uint32_t waitMs;
};
constexpr uint8_t kDcsDeepStandby = 0x4fu;
constexpr uint32_t kO81DisplayOffMs = 20u;
constexpr uint32_t kO81SleepInMs = 100u;
constexpr uint32_t kO81DeepStandbyMs = 0u;
constexpr uint32_t kO81SleepOutMs = 120u;
constexpr uint32_t kO81DisplayOnMs = 10u;
constexpr OffStep kO81OffCommands[3] = {
    {panel::kDcsDisplayOff, kO81DisplayOffMs},
    {panel::kDcsSleepIn, kO81SleepInMs},
    {kDcsDeepStandby, kO81DeepStandbyMs},
};
constexpr uint32_t kO81VdoBpp = 30u;                 // qcom,mdss-dsi-bpp = <0x1e>
constexpr uint64_t kO81ClockRateHz = 1189190000ULL;  // qcom,mdss-dsi-panel-clockrate = <0x46e19970>

// Exact CSOT O81 (42_02_0b) timing-switch-video-command payloads from muyu-live-fdt.dtb:
//   timing@120 (120/60 Hz): <0x39000040 0x2ff 0x10390000 0x40000002 0xfb013900 0x400000 0x2b29139 0x00 0x2b340>
//   timing@144 (144 Hz):    <0x39000040 0x2ff 0x10390000 0x40000002 0xfb013900 0x400000 0x2b20039 0x00 0x2b300>
//   timing@90  (90/50/30):  <0x39000040 0x2ff 0x10390000 0x40000002 0xfb013900 0x400000 0x2b20039 0x00 0x2b380>
struct TimingSwitchWrite {
  uint8_t reg;
  uint8_t val;
};
constexpr TimingSwitchWrite kO81TimingSwitch120[4] = {{0xffu, 0x10u}, {0xfbu, 0x01u}, {0xb2u, 0x91u}, {0xb3u, 0x40u}};
constexpr TimingSwitchWrite kO81TimingSwitch144[4] = {{0xffu, 0x10u}, {0xfbu, 0x01u}, {0xb2u, 0x00u}, {0xb3u, 0x00u}};
constexpr TimingSwitchWrite kO81TimingSwitch90[4]  = {{0xffu, 0x10u}, {0xfbu, 0x01u}, {0xb2u, 0x00u}, {0xb3u, 0x80u}};

// Exact CSOT O81 (42_02_0b) qcom,mdss-dsi-on-command body (106 commands, 346 bytes, all dtype 0x39, wait 0 ms)
// from muyu-live-fdt.dtb qcom,mdss_dsi_o81_42_02_0b_dualdsi_dsc_vid/qcom,mdss-dsi-display-timings/timing@120.
// Format: length-prefixed [len, cmd, params...]. Trailing DCS 0x11 (wait 120 ms) and 0x29 (wait 0 ms in DTS;
// 10 ms conservative margin in panelOn()) are sent immediately after this table by panelOn().
// timing@144 differs only in the last two commands (b3 00, b2 00); timing@90 differs only in (b3 80, b2 00).
constexpr unsigned kO81InitCommandCount120 = 106u;
constexpr uint8_t kO81InitCommands120[] = {
    2u, 0xffu, 0x27u,  2u, 0xfbu, 0x01u,  2u, 0xd0u, 0x31u,  2u, 0xd1u, 0x20u,
    2u, 0xd2u, 0x38u,  2u, 0xdeu, 0x43u,  2u, 0xdfu, 0x02u,  3u, 0x08u, 0x24u, 0x0au,
    3u, 0x0cu, 0x1eu, 0x00u,  3u, 0x10u, 0x1eu, 0x00u,  3u, 0x80u, 0x57u, 0x09u,  3u, 0x84u, 0x2du, 0x00u,
    3u, 0x88u, 0x2du, 0x00u,  2u, 0xffu, 0x23u,  2u, 0xfbu, 0x01u,  2u, 0x00u, 0x80u,
    2u, 0x01u, 0x84u,  2u, 0x05u, 0xf6u,  2u, 0x06u, 0x02u,  2u, 0x11u, 0x03u,
    2u, 0x12u, 0x2au,  2u, 0x15u, 0xd0u,  2u, 0x16u, 0x16u,  2u, 0x29u, 0x0au,
    2u, 0x30u, 0xffu,  2u, 0x31u, 0xfeu,  2u, 0x32u, 0xfdu,  2u, 0x33u, 0xfbu,
    2u, 0x34u, 0xf8u,  2u, 0x35u, 0xf5u,  2u, 0x36u, 0xf3u,  2u, 0x37u, 0xf2u,
    2u, 0x38u, 0xf2u,  2u, 0x39u, 0xf2u,  2u, 0x3au, 0xefu,  2u, 0x3bu, 0xecu,
    2u, 0x3du, 0xe9u,  2u, 0x3fu, 0xe5u,  2u, 0x40u, 0xe5u,  2u, 0x41u, 0xe5u,
    2u, 0x2au, 0x13u,  2u, 0x45u, 0xffu,  2u, 0x46u, 0xf4u,  2u, 0x47u, 0xe7u,
    2u, 0x48u, 0xdau,  2u, 0x49u, 0xcdu,  2u, 0x4au, 0xc0u,  2u, 0x4bu, 0xb3u,
    2u, 0x4cu, 0xb1u,  2u, 0x4du, 0xb1u,  2u, 0x4eu, 0xb1u,  2u, 0x4fu, 0x95u,
    2u, 0x50u, 0x79u,  2u, 0x51u, 0x5cu,  2u, 0x52u, 0x58u,  2u, 0x53u, 0x58u,
    2u, 0x54u, 0x58u,  2u, 0xffu, 0x23u,  2u, 0xfbu, 0x01u,  2u, 0x58u, 0xffu,
    2u, 0x59u, 0xfbu,  2u, 0x5au, 0xf7u,  2u, 0x5bu, 0xf3u,  2u, 0x5cu, 0xefu,
    2u, 0x5du, 0xe3u,  2u, 0x5eu, 0xd9u,  2u, 0x5fu, 0xd7u,  2u, 0x60u, 0xd7u,
    2u, 0x61u, 0xd7u,  2u, 0x62u, 0xc9u,  2u, 0x63u, 0xb9u,  2u, 0x64u, 0xacu,
    2u, 0x65u, 0xaau,  2u, 0x66u, 0xaau,  2u, 0x67u, 0xaau,  2u, 0xffu, 0x25u,
    2u, 0xfbu, 0x01u,  2u, 0x0fu, 0x20u,  2u, 0xffu, 0x2au,  2u, 0xfbu, 0x01u,
    2u, 0xc4u, 0x82u,  2u, 0xffu, 0x26u,  2u, 0xfbu, 0x01u,  2u, 0x3bu, 0x06u,
    2u, 0x4bu, 0x06u,  2u, 0xffu, 0x22u,  2u, 0xfbu, 0x01u,  2u, 0xc4u, 0x06u,
    2u, 0xffu, 0xf0u,  2u, 0xfbu, 0x01u,  2u, 0xfau, 0x05u,  2u, 0x76u, 0x16u,
    2u, 0xffu, 0x20u,  2u, 0xfbu, 0x01u,  2u, 0x30u, 0x00u,  2u, 0xffu, 0x10u,
    2u, 0xfbu, 0x01u,  3u, 0x51u, 0x0fu, 0xffu,  2u, 0x53u, 0x24u,  7u, 0x3bu, 0x03u, 0x94u, 0x1au, 0x04u, 0x04u, 0x00u,
    2u, 0x90u, 0x03u,  17u, 0x91u, 0xabu, 0x28u, 0x00u, 0x18u, 0xd2u, 0x00u, 0x02u, 0xb2u, 0x02u, 0x9fu, 0x00u, 0x0bu, 0x04u, 0x86u, 0x02u, 0xdcu,  3u, 0x92u, 0x10u, 0xf0u,  2u, 0x9du, 0x01u,
    2u, 0xb3u, 0x40u,  2u, 0xb2u, 0x91u,
};
static_assert(sizeof(kO81InitCommands120) == 346u, "CSOT O81 120 Hz init command table size mismatch");

// Patch CSOT O81 page 0x10 rate-group registers (0xb2 / 0xb3) for the active refresh rate:
//   timing@120 (120 / 60 Hz):       b3=0x40, b2=0x91
//   timing@144 (144 Hz):            b3=0x00, b2=0x00
//   timing@90  (90 / 50 / 48 / 30): b3=0x80, b2=0x00
inline uint8_t o81RateGroupByte(unsigned rateHz, uint8_t reg)
{
  const unsigned hz = rateHz ? rateHz : 120u;
  if (hz == 144u) return 0x00u;
  if (hz == 90u || hz == 50u || hz == 48u || hz == 30u) return reg == 0xb3u ? 0x80u : 0x00u;
  return reg == 0xb3u ? 0x40u : 0x91u;
}

// TLMM pin registers (CFG +0: func[5:2], OE bit 9; IN_OUT +4: output bit 1).
constexpr uint64_t pinCfg(unsigned gpio) { return kTlmm + uint64_t(kTlmmStride) * gpio; }
constexpr uint64_t pinIo(unsigned gpio) { return pinCfg(gpio) + 4u; }
constexpr uint32_t kPinFunc = 0xfu << 2, kPinOe = 1u << 9, kPinOut = 1u << 1;

// ----------------------------------------------------------------------------- DISP_RSC facts (muyu-live-fdt.dtb, winZ16)
constexpr uint64_t kDispRsc = 0x0af20000ULL;
constexpr uint32_t kDispRscBytes = 0x10000u;
constexpr uint32_t kDispRscTcsOffset = 0x1c00u;
constexpr uint32_t kDispRscTcsStride = 0x150u;   // confirmed via live winZ16 dump (0x1ec8 - 0x1c28 = 2 * 0x150)

// ------------------------------------------------------------------------- SM8635 dispcc-cliffs (Lucid EVO PLL) facts
// Verified offsets come from DpuHw.h / DpuSurvey.h / muyu-live-fdt.dtb:
//   kDispCc=0x0af00000, kCcMdssGdsc=0x9000, kCcMdssCoreInt2Gdsc=0xb000, kCcAhb=0x80a4, kCcNonGdscAhb=0xc004,
//   kCcMdp=0x800c, kCcVsync=0x8024, kCcPclk0=0x8004, kCcPclk1=0x8008, kCcByte0=0x8028, kCcByte1=0x8030,
//   kCcEsc0=0x8038, kCcMdpRcg=0x80d8, kCcMiscCmd=0xf000 (mdss_dsi0/1 reg-names "disp_cc_base").
// Verified from winZ23-16k live dispcc@0af00000 MuyuDispccProbe (0x8000..0x84fc, stride 0x18 + 4B reg_div_ctrl):
//   Active DSI/MDSS CBCRs (0x00000001): pclk0=0x8004, pclk1=0x8008, mdp=0x800c, vsync=0x8024, byte0=0x8028,
//     byte0_intf=0x802c, byte1=0x8030, byte1_intf=0x8034, esc0=0x8038, esc1=0x803c, ahb=0x80a4.
//   Idle DP/optional CBCRs: 0x8040..0x80a0 (25 words, all 0x80000000 CLK_OFF=1).
//   Non-CBCR pairs left untouched: 0x8010/0x8014 & 0x801c/0x801c+4 (0x00010c00 / 0x03c82020); 0x8018=0.
//   0x8170..0x82e4: 15 idle DP TX RCGs (all CMD=0x80000000 ROOT_OFF) + 4 DIV4 regs (0x8188/0x821c/0x8250/0x82cc=0x3).
//   0xc000..0xc03c (two active words at +8/+0xc, +4=0) & 0xe000..0xe080 (18 non-zero RSCC/AON words): left untouched (aonCount=0).
constexpr uint32_t kCcByte0Intf = 0x802cu, kCcByte1Intf = 0x8034u, kCcEsc1 = 0x803cu;
constexpr uint32_t kCcPclk0Rcg = 0x80a8u;    // CFG=0x80ac=0x2100, M/N/D=0x80b0/b4/b8 (2/fe/fd -> 2/3 MND)
constexpr uint32_t kCcPclk1Rcg = 0x80c0u;    // CFG=0x80c4=0x2100, M/N/D=0x80c8/cc/d0 (2/fe/fd -> 2/3 MND)
// kCcMdpRcg = 0x80d8u (DpuHw.h)             // CFG=0x80dc=0x0105 (PLL0, hid_div=5 -> /3 = 600 MHz)
constexpr uint32_t kCcVsyncRcg = 0x80f0u;    // CFG=0x80f4=0x0001 (bi_tcxo, hid_div=1 -> /1 = 19.2 MHz)
constexpr uint32_t kCcByte0Rcg = 0x8108u;    // CFG=0x810c=0x0201 (DSI0 byte, /1)
constexpr uint32_t kCcByte0Div = 0x8120u;    // reg_div_ctrl=0x00000001 (/2)
constexpr uint32_t kCcByte1Rcg = 0x8124u;    // CFG=0x8128=0x0201 (DSI1/0 byte, /1)
constexpr uint32_t kCcByte1Div = 0x813cu;    // reg_div_ctrl=0x00000001 (/2)
constexpr uint32_t kCcEsc0Rcg = 0x8140u;     // CMD=0, CFG=0 (bi_tcxo /1, root ON; slot 1/2 in 0x8140..0x816c)
constexpr uint32_t kCcEsc1Rcg = 0x8158u;     // CMD=0, CFG=0 (bi_tcxo /1, root ON; slot 2/2 in 0x8140..0x816c)
constexpr uint32_t kCcAhbRcg = 0x82e8u;      // CFG=0x82ec=0x0001 (bi_tcxo, hid_div=1 -> /1 = 19.2 MHz)
constexpr uint32_t kCcPll[2] = {0x0000u, 0x1000u};          // live winZ22/winZ23-16k: PLL0 locked, PLL1 standby
constexpr uint32_t kCcMdssGdscCfg = kCcMdssGdsc + 4u;       // 0x9004, live winZ22/winZ23-16k: bit 16 UP, bit 15 DOWN
constexpr uint32_t kCcMdssCoreInt2Gdsc = 0xb000u;           // live winZ22/winZ23-16k: b000=0022f801 (collapsed when active)
constexpr uint32_t kCcMiscCmd = 0xf000u;
constexpr uint32_t kCcBytes = 0x20000u;   // DT dispcc@af00000 len 0x20000

// Standard Lucid EVO alpha-PLL register offsets relative to PLL base (matches PianoVideo/VideoPower.h):
constexpr uint32_t kPllMode = 0x00u, kPllOpmode = 0x04u, kPllUserCtl = 0x18u;
constexpr uint32_t kPllOutctrl = 1u << 0, kPllResetN = 1u << 2, kPllPcalNotDone = 1u << 8, kPllLockDet = 1u << 31;
constexpr uint32_t kPllRun = 1u, kPllStandby = 0u, kPllOutputs = 7u, kPllVote = 1u << 25;
// Lucid EVO configure word order: L/CAL_L, ALPHA, CONFIG_CTL, _U, _U1, USER_CTL, _U, TEST_CTL, _U.
constexpr uint32_t kPllWords[] = {0x10u, 0x14u, 0x20u, 0x24u, 0x28u, 0x18u, 0x1cu, 0x2cu, 0x30u};
constexpr unsigned kPllWordCount = sizeof kPllWords / sizeof kPllWords[0];
constexpr unsigned kPllUserCtlWord = 5u;
static_assert(kPllWords[kPllUserCtlWord] == kPllUserCtl, "USER_CTL slot in Lucid EVO word list");

constexpr bool pllRunning(uint32_t mode, uint32_t opmode)
{
  return (opmode & kPllRun) && (mode & (kPllLockDet | kPllOutctrl)) == (kPllLockDet | kPllOutctrl);
}

// Generic RCG2 fields (CMD; CFG +4, M +8, N +0xc, D +0x10).
constexpr uint32_t kRcgUpdate = 1u << 0, kRcgRootEn = 1u << 1, kRcgRootOff = 1u << 31;
constexpr uint32_t kRcgSrcShift = 8u, kRcgSrcMask = 7u << kRcgSrcShift;
constexpr unsigned rcgSource(uint32_t cfg) { return (cfg & kRcgSrcMask) >> kRcgSrcShift; }

// CBCR and GDSC bits.
constexpr uint32_t kCbcrOff = 1u << 31;
constexpr uint32_t kGdscCollapse = 1u << 0, kGdscHwCtrl = 1u << 1;
constexpr uint32_t kGdscCfgUp = 1u << 16, kGdscCfgDown = 1u << 15;

// RCG slots used by SM8635 cold path; all 9 offsets verified from winZ23-16k MuyuDispccProbe.
enum Rcg : unsigned { kRcgMdp, kRcgAhb, kRcgEsc0, kRcgEsc1, kRcgVsync, kRcgByte0, kRcgByte1, kRcgPclk0, kRcgPclk1, kRcgCount };

// ----------------------------------------------------------------------------- VBIF & MDSS top (muyu-live-fdt.dtb)
constexpr uint32_t kVbifBytes = 0x1074u;   // DT qcom,sde-vbif-size = <0x1074>
constexpr uint32_t kVbifClkOn = 0x004u, kVbifAxiHalt0 = 0x208u, kVbifAxiHalt1 = 0x20cu;
constexpr uint32_t kVbifHaltInitialUs = 20000u;   // Bound the drain without resetting live CTLs.
constexpr uint32_t kCtlRollbackLatchTimeoutUs = 100000u;  // 100 ms post-rollback latch wait (covers 3 frames at 30 Hz VRR)
constexpr uint32_t kColdFrameDrainUs = 40000u;    // 40 ms bounded VBlank/frame-edge drain (covers 30 Hz VRR)
constexpr uint32_t vbifWord(unsigned i)
{
  return i < 4u ? 0x0b0u + 4u * i : i < 8u ? 0x0c0u + 4u * (i - 4u) : i < 10u ? 0x160u + 4u * (i - 8u) : 0x550u + 4u * (i - 10u);
}
constexpr unsigned kVbifWords = 10u + 32u;

// UBWC 4.3 (qcom,sde-ubwc-version = 0x40030001).
constexpr uint32_t kMdssUbwc[3] = {kMdssUbwcStatic, kMdssUbwcCtrl2, kMdssUbwcPredMode};

// ----------------------------------------------------------------------------- DSI 6G v2.8 & PHY v5.2 (4nm)
constexpr uint32_t kDsiWords[] = {kDsiVidCfg0, kDsiVidCfg1, kDsiActiveH, kDsiActiveV, kDsiTotal, kDsiActiveHsync, kDsiVsyncHpos,
                                  kDsiVsyncVpos, slices::kDsiCmdDmaCtrl, slices::kDsiTrigCtrl, kDsiLaneCtrl, 0x0b0u, 0x0bcu, 0x0c4u,
                                  0x0ccu, kDsiErrIntMask0, kDsiIntrCtrl, kDsiClkCtrl, kDsiVidCompress, slices::kDsiDmaCtrl1, kDsiCtrl};
constexpr unsigned kDsiWordCount = sizeof kDsiWords / sizeof kDsiWords[0];
constexpr unsigned dsiIndex(uint32_t off)
{
  for (unsigned k = 0; k < kDsiWordCount; ++k)
    if (kDsiWords[k] == off) return k;
  return kDsiWordCount;
}
static_assert(dsiIndex(kDsiCtrl) < kDsiWordCount && dsiIndex(kDsiIntrCtrl) < kDsiWordCount && dsiIndex(kDsiClkCtrl) < kDsiWordCount,
              "DSI words must include CTRL, INTR_CTRL, CLK_CTRL");
constexpr uint32_t kDsiEnableClocks = 0x23fu;
constexpr uint32_t kDsiIntrMasks = 0xaaaaaaaau;

constexpr uint32_t kDsiCheckWords[] = {
    0x014u, 0x018u, 0x01cu, 0x040u, 0x044u, 0x050u, 0x054u, 0x058u, 0x05cu, 0x060u, 0x064u, 0x088u, 0x08cu, 0x0a0u, 0x0a4u, 0x0b8u,
    0x0c8u, 0x124u, 0x130u, 0x144u, 0x15cu, 0x160u, 0x164u, 0x168u, 0x16cu, 0x170u, 0x174u, 0x178u, 0x194u, 0x19cu, 0x1a0u, 0x1a4u,
    0x1a8u, 0x1acu, 0x1b0u, 0x1b4u, 0x1b8u, 0x1bcu, 0x1c0u, 0x1ccu, 0x1d0u, 0x1d4u, 0x1e4u, 0x1e8u, 0x1ecu, 0x1f0u, 0x1f8u, 0x1fcu,
    0x200u, 0x2a4u, 0x2a8u, 0x2acu, 0x2b0u, 0x2b4u, 0x2bcu, 0x2c0u, 0x2c8u, 0x2d0u, 0x2d4u, 0x2d8u, 0x310u, 0x330u};
constexpr unsigned kDsiCheckCount = sizeof kDsiCheckWords / sizeof kDsiCheckWords[0];
// DSI_RDBK_DATA_CTRL (0x1d4): bit 0 is self-clearing CLR trigger; bits 16-23 are read-only
// hardware DCS readback byte COUNT (0x0e = 14 leftover bytes on dsi0 from boot DCS panel
// readback; 0x00 on dsi1). winZ26b-16k silicon proof:
// d0(s=e0000 pre=0 pw=0 sh=0 sw=0 hr=0 rr=0 r=0) d1(s=0 pre=0 pw=0 sh=0 sw=0 hr=0 rr=0 r=0).
constexpr uint32_t kDsiRdbkDataCtrl = 0x1d4u;
constexpr unsigned dsiCheckIndex(uint32_t off)
{
  for (unsigned k = 0; k < kDsiCheckCount; ++k)
    if (kDsiCheckWords[k] == off) return k;
  return kDsiCheckCount;
}
static_assert(dsiCheckIndex(kDsiRdbkDataCtrl) < kDsiCheckCount, "kDsiCheckWords must include 0x1d4");
constexpr uint32_t kDsiTimingFlush = 0x1e4u;
constexpr bool rebuiltAsRead(uint32_t off)
{
  return off != slices::kDsiTpgCtrl && off != slices::kDsiShadow[2] && off != kDsiTimingFlush && off != kDsiRdbkDataCtrl;
}

// PHY v5.2 common & lane words (bases 0x0ae95000 / 0x0ae97000, pll_base 0x0ae95500 / 0x0ae97500).
constexpr uint32_t kPhyClkCfg0 = 0x010u, kPhyClkCfg1 = 0x014u, kPhyRbuf = 0x01cu, kPhyCtrl3 = 0x030u, kPhyPllCntrl = 0x03cu,
                   kPhyLaneCtrl0 = 0x0a0u, kPhyDigReset = 0x128u, kPhyStatus = 0x140u, kPhyRefgen = 0x1acu;
constexpr uint32_t kPhyClkEn = 1u << 5, kPhyDsiClkSel = 3u, kPhyPixDiv = 0xf0u, kPhyPllBias = 1u << 5, kPhyLanesOn = 0x1fu;
constexpr uint32_t kLaneLprx = 0x14u;
constexpr uint32_t kPllSystemMuxes = 0x028u, kPllOutdivRate = 0x154u, kPllStatusOne = 0x1b0u, kPllPerfOptimize = 0x260u,
                   kPllBiasOn = 0xc0u;
constexpr uint32_t kDsiLaneStopData = 0x0fu, kDsiLaneStopAll = 0x1fu;   // DSI_LANE_STATUS (0x0a8): DLN0..3 + CLKLN stop state

constexpr uint32_t kPhyEarlyWords[] = {0x114u, 0x034u, 0x038u, 0x018u, 0x020u, 0x110u, 0x030u, 0x10cu,
                                       0x0ecu, 0x0f0u, 0x104u, 0x108u, 0x0f4u, 0x0f8u, 0x0fcu, 0x100u};
constexpr uint32_t kPhyLateWords[] = {0x0a0u, 0x0a4u, 0x0a8u, 0x0acu, 0x0b0u, 0x028u, 0x02cu, 0x1b0u,
                                      0x040u, 0x0b4u, 0x0b8u, 0x0bcu, 0x0c0u, 0x0c4u, 0x0c8u, 0x0ccu,
                                      0x0d0u, 0x0d4u, 0x0d8u, 0x0dcu, 0x0e0u, 0x0e4u, 0x0e8u};
constexpr uint32_t kPllOrder[] = {0x0bcu, 0x0e0u, 0x0e4u, 0x0e8u, 0x0ecu, 0x158u, 0x194u, 0x250u, 0x248u, 0x258u, 0x240u,
                                  0x018u, 0x004u, 0x010u, 0x020u, 0x024u, 0x044u, 0x068u, 0x078u, 0x0a8u, 0x0b8u, 0x0c8u,
                                  0x160u, 0x168u, 0x170u, 0x178u, 0x190u, 0x090u, 0x094u, 0x260u, 0x150u, 0x154u};

// ----------------------------------------------------------------------------- DPU 10.0.1 word list (muyu-live-fdt.dtb)
// Matches DpuHw.h: 2 VIG + 5 DMA pipes, 4 LMs (11 stages, no FG_SRC_SEL), 3 DSPPs, 4 Pingpongs, 2 DSC blocks (3 encoders),
// 4 CTLs (CTL_LAYER* + EXT..EXT4; never CTL_LAYER_ACTIVE), INTF1 and INTF2.
constexpr uint32_t kTopWords[] = {kTopIntfSel, 0x028u, kTopSplitEn, kTopSplitUpper, kTopSplitLower, kTopVsyncSel, kTopDceSel,
                                  kTopDpPhyIntfSel};
constexpr uint32_t kSsppWords[] = {kSrcSize, kSrcXy, kOutSize, kOutXy, kSrc0Addr, kSrc1Addr, kSrc2Addr, kSrc3Addr, kYStride0,
                                   kYStride1, kSrcFormat, kUnpack, kOpMode, kConstColor, kUbwcStatic, kFetchConfig, 0x060u, 0x064u,
                                   kQosCtrl, 0x074u, 0x078u, 0x100u, 0x104u, 0x108u, 0x110u, 0x114u, 0x118u, 0x120u, 0x124u, 0x128u,
                                   0x134u, kOutSizeRec1, kOutXyRec1, kSrcXyRec1, kSrcSizeRec1, kMultirect, kSrcFormatRec1,
                                   kUnpackRec1, kOpModeRec1, 0x330u};
constexpr uint32_t kVigQseedWords[] = {0xa04u, 0xa10u, 0xa14u, 0xa18u, 0xa1cu, 0xa20u, 0xa40u, 0xa44u, 0xa48u, 0xa90u, 0xa94u, 0xa98u,
                                       0xa9cu};
constexpr unsigned kCscWords = 18u;   // CSC10 at +0x1a00..+0x1a44 on VIG pipes
constexpr uint32_t kPpBase = 0x69000u, kPpStride = 0x1000u, kPpDither = 0xe0u;   // DT qcom,sde-pp-off - 0x1000
constexpr uint32_t kIntfWords[] = {kIntfConfig, kIntfHsyncCtl, kIntfVsyncPeriod, kIntfVsyncWidth, kIntfDispVStart, kIntfDispVEnd,
                                   kIntfActVStart, kIntfActVEnd, kIntfDispHctl, kIntfActHctl, kIntfBorder, kIntfUnderflowColor,
                                   kIntfHsyncSkew, kIntfPolarity, kIntfConfig2, kIntfDataHctl, 0x068u, kIntfPanelFormat,
                                   kIntfCountEn, kIntfProgFetch, kIntfMux, kIntfIntrEn};
constexpr uint32_t kLmWords[] = {kLmOpMode, kLmOutSize, kLmBgSrcSel};
constexpr uint32_t kLmStageWords[] = {kLmBlendOp, kLmConstAlpha};   // DPU 10.x: +0x0 BLEND_OP, +0x4 CONST_ALPHA
constexpr uint32_t kDscCtlWords[] = {0x00u, 0x04u, 0x10u, 0x14u};
constexpr uint32_t kCtlWords[] = {kCtlTop, kCtlMerge3dActive, kCtlDscActive, kCtlWbActive, kCtlCwbActive, kCtlIntfActive,
                                  kCtlCdmActive, kCtlFetchActive, kCtlPipeActive, kCtlIntfMaster};

struct DpuList {
  uint32_t off[1280] = {};
  unsigned n = 0;
  constexpr void add(uint64_t pa) { off[n++] = uint32_t(pa - kMdss); }
};
constexpr DpuList dpuList()
{
  DpuList l{};
  for (uint32_t w : kMdssUbwc) l.add(kMdss + w);
  for (uint32_t w : kTopWords) l.add(kMdp + w);
  for (unsigned p = 0; p < kPipeCount; ++p) {
    for (uint32_t w : kSsppWords) l.add(kMdp + kPipes[p].base + w);
    if (kPipes[p].vig) {
      for (uint32_t w : kVigQseedWords) l.add(kMdp + kPipes[p].base + w);
      for (unsigned k = 0; k < kCscWords; ++k) l.add(kMdp + kPipes[p].base + 0x1a00u + 4u * k);
    }
  }
  for (unsigned m = 0; m < kLmCount; ++m) {
    const uint64_t b = kMdp + kLmBase + kLmStride * m;
    for (uint32_t w : kLmWords) l.add(b + w);
    for (unsigned s = 0; s < kLmStages; ++s)
      for (uint32_t w : kLmStageWords) l.add(b + lmStage(s) + w);
  }
  for (unsigned d = 0; d < kDsppCount; ++d) {
    const uint64_t b = kMdp + kDsppBase + kDsppStride * d;
    for (unsigned k = 0; k < 13u; ++k) l.add(b + kPcc + 4u * k);
    l.add(b + kGc);
  }
  for (unsigned p = 0; p < 4u; ++p)
    for (unsigned k = 0; k < 6u; ++k) l.add(kMdp + kPpBase + kPpStride * p + kPpDither + 4u * k);
  for (unsigned c = 0; c < kDscCount; ++c) {
    const uint64_t b = kMdp + kDscBase + kDscStride * c;
    l.add(b);
    for (unsigned e = 0; e < 2u; ++e) {
      if (c == 1u && e == 1u) continue;   // SM8635 has 3 DSC encoders total: dsc0 enc0/1, dsc1 enc0 only
      l.add(b + kDscEnc[e]);
      for (uint32_t w = 0x30u; w <= 0x98u; w += 4u) l.add(b + kDscEnc[e] + w);
      for (uint32_t w : kDscCtlWords) l.add(b + kDscCtl[e] + w);
    }
  }
  for (uint32_t m : kMerge3dBase) {
    l.add(kMdp + m);
    l.add(kMdp + m + 4u);
  }
  for (unsigned i = 1u; i <= 2u; ++i)
    for (uint32_t w : kIntfWords) l.add(kMdp + kIntfBase + kIntfStride * i + w);
  for (unsigned c = 0; c < kCtlCount; ++c) {
    const uint64_t b = kMdp + kCtlBase + kCtlStride * c;
    for (uint32_t w : kCtlWords) l.add(b + w);
    for (unsigned lm = 0; lm < kLmCount; ++lm) {
      l.add(b + kCtlLayerBase + 4u * lm);
      l.add(b + kCtlLayerExtBase + 4u * lm);
      l.add(b + kCtlLayerExt2Base + 4u * lm);
      l.add(b + kCtlLayerExt3Base + 4u * lm);
      l.add(b + kCtlLayerExt4Base + 4u * lm);
    }
  }
  return l;
}
constexpr DpuList kDpu = dpuList();
static_assert(kDpu.n < sizeof kDpu.off / sizeof kDpu.off[0], "DPU 10.0.1 word list overflow");
constexpr unsigned kDpuUbwcWords = 3u;   // kDpu.off[0..2]: MDSS UBWC 4.3 words

// ----------------------------------------------------------------------------- ColdConfig (runtime SM8635 platform map)
struct OnCommands {
  const uint8_t *data = nullptr;   // length-prefixed DCS writes: [len, cmd, params...], repeated `count` times
  unsigned count = 0;
};

constexpr OnCommands o81OnCommands120() { return {kO81InitCommands120, kO81InitCommandCount120}; }

constexpr unsigned kMaxAonWords = 8u;

struct ColdConfig {
  bool allowUnverified = false;          // host unit tests ONLY; live kernel keeps false
  uint32_t pllBase[2] = {kCcPll[0], kCcPll[1]};  // dispcc-cliffs PLL0/PLL1 offsets (live winZ22/winZ23-16k verified)
  uint32_t pllMask = 0x3u;                       // bit p: PLL p is configured
  uint32_t rcg[kRcgCount] = {kCcMdpRcg, kCcAhbRcg, kCcEsc0Rcg, kCcEsc1Rcg, kCcVsyncRcg,
                             kCcByte0Rcg, kCcByte1Rcg, kCcPclk0Rcg, kCcPclk1Rcg};
  uint32_t byteDiv[2] = {kCcByte0Div, kCcByte1Div};
  uint32_t byteIntf[2] = {kCcByte0Intf, kCcByte1Intf};
  uint32_t esc1 = kCcEsc1;
  uint32_t mdpLut = 0u;                          // 0x8010/0x801c are non-CBCR words (0x00010c00); left 0 (safe no-op)
  uint32_t gdscCfgOff = kCcMdssGdscCfg;          // 0x9004 (live winZ22/winZ23-16k verified CFG_GDSCR; bits 16/15)
  uint32_t aon[kMaxAonWords] = {};               // non-GDSC/RSCC/AON words left untouched until MMCX drop verified
  unsigned aonCount = 0u;
  // Optional parent-map callback: returns 0/1 (DISPCC PLL index), kCcXo (2), or kCcOutside (3).
  unsigned (*parentPll)(bool mdp, uint32_t cfg) = nullptr;
  OnCommands onCommands = o81OnCommands120();
  bool noDeepStandby = false;            // piano-dpu-cold-nods=1: skip DCS 0x4f deep standby in panelOff()
  // Optional board handshake, serialized with the cold transaction. Exit is
  // also called on rollback, including when entry did not get to the trigger.
  bool (*rscMode2)(bool enter) = nullptr;
};

enum : unsigned { kCcXo = 2u, kCcOutside = 3u };

inline unsigned defaultParentPll(bool mdp, uint32_t cfg)
{
  const unsigned src = rcgSource(cfg);
  if (src == 0u) return kCcXo;
  if (src == 1u) return mdp ? 0u : kCcOutside;
  if (src == 4u || src == 6u) return 1u;
  return kCcOutside;
}

inline const char *fullColdGateReason(const ColdConfig &cfg)
{
  if (!cfg.allowUnverified) {
    if (!kCliffsPllOffsetsVerified) return "SM8635 dispcc-cliffs Lucid EVO PLL offsets not yet hardware-verified";
    if (!kCliffsAuxClocksVerified) return "SM8635 dispcc-cliffs aux RCG/branch offsets not yet hardware-verified";
    if (!kCliffsGdscCfgVerified) return "SM8635 dispcc-cliffs CFG_GDSCR offset not yet hardware-verified";
    if (!kO81InitCommandsVerified) return "CSOT O81 panel init command sequence not yet hardware-verified";
  }
  if (!cfg.pllMask) return "SM8635 dispcc-cliffs PLL base map is empty";
  if (!cfg.rcg[kRcgMdp] || !cfg.rcg[kRcgAhb]) return "SM8635 MDP or AHB RCG offset missing";
  if (!cfg.onCommands.data || !cfg.onCommands.count) return "CSOT O81 on-command sequence missing";
  return nullptr;
}

inline bool fullColdAvailable(const ColdConfig &cfg) { return fullColdGateReason(cfg) == nullptr; }

// Store allow-list parameterized by the active SM8635 ColdConfig. Never permits DP, REGDMA, SMMU,
// unrelated TLMM pins, or unrelated GCC registers.
inline bool storeAllowed(uint64_t pa, const ColdConfig &cfg)
{
  if (pa & 3u) return false;
  for (unsigned g : kO81Pins)
    if (pa == pinIo(g)) return true;
  if (pa == kGcc + kGccDispHfAxi) return true;
  if (pa >= kDispCc && pa < kDispCc + kCcBytes) {
    const uint32_t o = uint32_t(pa - kDispCc);
    for (unsigned p = 0; p < 2u; ++p)
      if ((cfg.pllMask & (1u << p)) && o >= cfg.pllBase[p] && o <= cfg.pllBase[p] + 0x30u) return true;
    for (unsigned r = 0; r < kRcgCount; ++r)
      if (cfg.rcg[r] && o >= cfg.rcg[r] && o <= cfg.rcg[r] + 0x10u) return true;
    const uint32_t fixed[] = {kCcMdssGdsc, kCcAhb, kCcMdp, kCcVsync, kCcEsc0, kCcByte0, kCcByte1, kCcPclk0, kCcPclk1,
                              kCcMiscCmd, cfg.byteDiv[0], cfg.byteDiv[1], cfg.byteIntf[0], cfg.byteIntf[1], cfg.esc1,
                              cfg.mdpLut, cfg.gdscCfgOff};
    for (uint32_t n : fixed)
      if (n && o == n) return true;
    for (unsigned k = 0; k < cfg.aonCount && k < kMaxAonWords; ++k)
      if (cfg.aon[k] && o == cfg.aon[k]) return true;
    return false;
  }
  for (uint32_t w : kMdssUbwc)
    if (pa == kMdss + w) return true;
  if (pa >= kMdp && pa < kMdp + kMdpBytes) return true;
  if (pa >= kVbif && pa < kVbif + kVbifBytes) return true;
  for (unsigned l = 0; l < 2u; ++l)
    if ((pa >= kDsi[l] && pa < kDsi[l] + kDsiBytes) ||
        (pa >= kDsiPhy[l] && pa < kDsiPhy[l] + kDsiPhyLanes + 5u * kDsiPhyLaneStride) ||
        (pa >= kDsiPll[l] && pa < kDsiPll[l] + kDsiPllBytes))
      return true;
  return false;
}

// ---------------------------------------------------------------------------------------------------------- the snapshot
struct Snapshot {
  bool valid = false;
  unsigned depth = 0;
  unsigned rateHz = 0;   // active refresh rate saved before cold sleep (0 = default 120 Hz)
  uint32_t pinCfg[3] = {};
  uint32_t dsi[2][kDsiWordCount] = {};
  uint32_t dsiCheck[2][kDsiCheckCount] = {};
  PhyRegs phy[2] = {};
  uint32_t pll[2][kPllWordCount] = {};
  uint32_t rcgCfg[kRcgCount] = {}, rcgMnd[kRcgCount][3] = {}, byteDiv[2] = {};
  bool ccRead = false;
  unsigned ccUse = 0;   // bit p: DISPCC PLL p feeds MDP or AHB source
  uint32_t ccMode[2] = {}, ccOpmode[2] = {};
  int ccRefused = -1;
  uint32_t gdscr = 0, aon[kMaxAonWords] = {}, gccAxi = 0, mdp = 0, vsync = 0, mdpLut = 0;
  uint32_t vbifClkOn = 0, vbif[kVbifWords] = {};
  uint32_t mixerMask[kCtlCount] = {};
  uint32_t intfEn[2] = {};   // INTF1/INTF2 TIMING_ENGINE_EN (0x000), restored after CTL flush
  uint32_t dpu[kDpu.n] = {}, intrEn = 0, intr2En = 0;
  bool rscVoteHeld = false;
  uint32_t dsiWord(unsigned l, uint32_t off) const { return dsi[l][dsiIndex(off)]; }
};

inline uint32_t phyWord(const PhyRegs &p, uint32_t off) { return p.cmn[wordIndex(kPhyCmnWords, off)]; }
inline uint32_t pllWord(const PhyRegs &p, uint32_t off) { return p.pll[wordIndex(kPhyPllWords, off)]; }

template <class Io>
bool readCcPlls(Io &io, const ColdConfig &cfg, Snapshot &s)
{
  const auto mapFn = cfg.parentPll ? cfg.parentPll : defaultParentPll;
  s.rcgCfg[kRcgMdp] = io.rd(kDispCc + cfg.rcg[kRcgMdp] + 4u);
  s.rcgCfg[kRcgAhb] = io.rd(kDispCc + cfg.rcg[kRcgAhb] + 4u);
  for (unsigned p = 0; p < 2u; ++p) {
    if (!(cfg.pllMask & (1u << p))) continue;
    s.ccMode[p] = io.rd(kDispCc + cfg.pllBase[p] + kPllMode);
    s.ccOpmode[p] = io.rd(kDispCc + cfg.pllBase[p] + kPllOpmode);
    for (unsigned k = 0; k < kPllWordCount; ++k) s.pll[p][k] = io.rd(kDispCc + cfg.pllBase[p] + kPllWords[k]);
  }
  s.ccRead = true;
  const unsigned mdp = mapFn(true, s.rcgCfg[kRcgMdp]);
  const unsigned ahb = mapFn(false, s.rcgCfg[kRcgAhb]);
  s.ccUse = (mdp < 2u ? 1u << mdp : 0u) | (ahb < 2u ? 1u << ahb : 0u);
  return mdp != kCcOutside && ahb != kCcOutside && ((s.ccUse & ~cfg.pllMask) == 0u);
}

inline uint32_t linkBranch(const ColdConfig &cfg, unsigned kind, unsigned link)
{
  switch (kind) {
    case 0u: return link ? cfg.esc1 : kCcEsc0;
    case 1u: return link ? kCcByte1 : kCcByte0;
    case 2u: return link ? kCcPclk1 : kCcPclk0;
    case 3u: return cfg.byteIntf[link];
    default: return 0u;
  }
}

template <class Io>
__attribute__((noinline)) bool capture(Io &io, const ColdConfig &cfg, unsigned depth, Snapshot &s, const char **why)
{
  static constexpr Snapshot kEmpty{};   // >5 KB: not for the stack
  s = kEmpty;
  s.depth = depth;
  if (depth >= kMdssDepth) {
    if (const char *gate = fullColdGateReason(cfg)) {
      if (why) *why = gate;
      return false;
    }
  }
  for (unsigned i = 0; i < 3u; ++i) {
    s.pinCfg[i] = io.rd(pinCfg(kO81Pins[i]));
    if ((s.pinCfg[i] & (kPinFunc | kPinOe)) != kPinOe) {
      if (why) *why = "an O81 panel pin (reset GPIO 2, VSP 74, or VSN 75) is not a GPIO output";
      return false;
    }
  }
  for (unsigned l = 0; l < 2u; ++l) {
    for (unsigned kind = 0; kind < 3u; ++kind) {
      const uint32_t br = linkBranch(cfg, kind, l);
      if (br && (io.rd(kDispCc + br) & kCbcrOff)) {
        if (why) *why = "a DSI link clock is off";
        return false;
      }
    }
  }
  for (unsigned l = 0; l < 2u; ++l)
    for (unsigned k = 0; k < kDsiWordCount; ++k) s.dsi[l][k] = io.rd(kDsi[l] + kDsiWords[k]);
  for (unsigned l = 0; l < 2u; ++l) {
    if ((s.dsiWord(l, kDsiCtrl) & (panel::kCtrlEnable | panel::kCtrlVideo)) != (panel::kCtrlEnable | panel::kCtrlVideo)) {
      if (why) *why = "a DSI host is not in video mode";
      return false;
    }
  }
  if (depth >= kLink) {
    for (unsigned l = 0; l < 2u; ++l) {
      PhyRegs &p = s.phy[l];
      for (unsigned k = 0; k < kPhyCmnCount; ++k) p.cmn[k] = io.rd(kDsiPhy[l] + kPhyCmnWords[k]);
      for (unsigned n = 0; n < kPhyLaneCount; ++n)
        for (unsigned k = 0; k < kPhyLaneWords; ++k) p.lane[n][k] = io.rd(kDsiPhy[l] + kDsiPhyLanes + kDsiPhyLaneStride * n + 4u * k);
      p.pllRead = (phyWord(p, kPhyCtrl0) & 0x60u) == 0x60u;
      if (!p.pllRead) {
        if (why) *why = "a DSI PHY's digital top or PLL bias is off";
        return false;
      }
      for (unsigned k = 0; k < kPhyPllCount; ++k) p.pll[k] = io.rd(kDsiPll[l] + kPhyPllWords[k]);
    }
    if (!(pllWord(s.phy[0], kPllStatusOne) & 1u)) {
      if (why) *why = "the DSI PLL is not locked";
      return false;
    }
    for (unsigned l = 0; l < 2u; ++l)
      for (unsigned k = 0; k < kDsiCheckCount; ++k) s.dsiCheck[l][k] = io.rd(kDsi[l] + kDsiCheckWords[k]);
    for (unsigned r = 0; r < kRcgCount; ++r) {
      if (!cfg.rcg[r]) continue;
      s.rcgCfg[r] = io.rd(kDispCc + cfg.rcg[r] + 4u);
      for (unsigned k = 0; k < 3u; ++k) s.rcgMnd[r][k] = io.rd(kDispCc + cfg.rcg[r] + 8u + 4u * k);
    }
    for (unsigned l = 0; l < 2u; ++l)
      if (cfg.byteDiv[l]) s.byteDiv[l] = io.rd(kDispCc + cfg.byteDiv[l]);
  }
  if (depth >= kMdssDepth) {
    if (!readCcPlls(io, cfg, s)) {
      if (why) *why = "the MDP or AHB source selects an unsupported dispcc-cliffs parent";
      return false;
    }
    for (unsigned p = 0; p < 2u; ++p) {
      if (!(s.ccUse & (1u << p))) continue;
      s.ccRefused = int(p);
      if (!pllRunning(s.ccMode[p], s.ccOpmode[p])) {
        if (why) *why = "a dispcc-cliffs PLL in use is not running and locked";
        return false;
      }
      if (s.pll[p][kPllUserCtlWord] & kPllVote) {
        if (why) *why = "a dispcc-cliffs PLL in use is in FSM voting mode";
        return false;
      }
      s.ccRefused = -1;
    }
    s.gdscr = io.rd(kDispCc + kCcMdssGdsc);
    for (unsigned k = 0; k < cfg.aonCount && k < kMaxAonWords; ++k)
      s.aon[k] = cfg.aon[k] ? io.rd(kDispCc + cfg.aon[k]) : 0u;
    s.mdp = io.rd(kDispCc + kCcMdp);
    s.vsync = io.rd(kDispCc + kCcVsync);
    s.mdpLut = cfg.mdpLut ? io.rd(kDispCc + cfg.mdpLut) : 0u;
    s.gccAxi = io.rd(kGcc + kGccDispHfAxi);
    s.vbifClkOn = io.rd(kVbif + kVbifClkOn);
    for (unsigned k = 0; k < kVbifWords; ++k) s.vbif[k] = io.rd(kVbif + vbifWord(k));
    for (unsigned k = 0; k < kDpu.n; ++k) s.dpu[k] = io.rd(kMdss + kDpu.off[k]);
    for (unsigned c = 0; c < kCtlCount; ++c) s.mixerMask[c] = slices::activeMixers(io, c);
    for (unsigned i = 0; i < 2u; ++i) s.intfEn[i] = io.rd(slices::intfReg(i + 1u, kIntfEn));
    s.intrEn = io.rd(kMdp + kTopIntrEn);
    s.intr2En = io.rd(kMdp + kTopIntr2En);
    s.rscVoteHeld = true;
  }
  s.valid = true;
  return true;
}

// ------------------------------------------------------------------------------------------------------------- reporting
struct Diff {
  uint8_t block = 0;   // 0=DSI, 1=DISPCC PLL, 2=DPU
  uint8_t index = 0;   // link / pll / 0
  uint32_t off = 0;
  uint32_t was = 0, now = 0;
};

struct MismatchEntry {
  const char *domain = "";
  uint32_t addr = 0;
  uint32_t want = 0;
  uint32_t got = 0;
};
static constexpr unsigned kMaxMismatches = 4u;

inline const char *mismatchDomainName(uint8_t block, uint8_t index)
{
  if (block == 0u) return index ? "dsi1" : "dsi0";
  if (block == 1u) return "pll";
  if (block == 3u) return index ? "phy1" : "phy0";
  if (block == 4u) return index ? "dsipll1" : "dsipll0";
  return "dpu";
}

struct DiagSnapshot {
  bool phyCaptured = false;
  uint32_t phySnapClkCfg0[2] = {}, phyGotClkCfg0[2] = {};
  uint32_t phySnapClkCfg1[2] = {}, phyGotClkCfg1[2] = {};
  uint32_t phySnapCtrl0[2] = {}, phyGotCtrl0[2] = {};
  uint32_t phySnapCtrl3[2] = {}, phyGotCtrl3[2] = {};
  uint32_t phySnapRbuf[2] = {}, phyGotRbuf[2] = {};
  uint32_t pllSnapOutdiv[2] = {}, pllGotOutdiv[2] = {};
  uint32_t pllSnapPerfOpt[2] = {}, pllGotPerfOpt[2] = {};
  uint32_t pllSnapStatusOne[2] = {}, pllGotStatusOne[2] = {};
  uint32_t pinCfg[3] = {}, pinIo[3] = {};
  uint32_t lanePreReset[2] = {};
  bool lp11Checked = false, lp11Ok = false;
  uint32_t savedIntfEn[2] = {};
  bool livenessChecked = false;
  uint32_t intfFrame0[2] = {}, intfFrame1[2] = {}, intfDf[2] = {};
  uint32_t intfLine[2] = {}, intfStatus[2] = {}, intfEn[2] = {};
  uint32_t dsiStatus0[2] = {}, dsiLaneStatus[2] = {}, dsiAckErr[2] = {};
  bool dcs0aAttempted = false, dcs0aOk = false;
  uint32_t dcs0aVal = 0;
  bool rollbackCtlCaptured = false;
  uint8_t rollbackCtlIndex = 0;
  uint32_t rollbackCtlFlush = 0, rollbackCtlStart = 0, rollbackCtlTop = 0;
  uint32_t rollbackCtlIntfActive = 0, rollbackCtlIntfMaster = 0, rollbackCtlIntfFlush = 0;
  uint32_t rollbackVbifHalt0 = 0, rollbackVbifHalt1 = 0, rollbackVbifHalt1Abort = 0;
  uint32_t rollbackTimeoutUs = 0;
  uint32_t rollbackFrame0[2] = {}, rollbackFrame1[2] = {};
};

struct Dsi01d4Probe {
  uint32_t snap = 0;
  uint32_t preWrite = 0;
  uint32_t postWrite = 0;
  uint32_t postShadow = 0;
  uint32_t postSwReset = 0;
  uint32_t postHostReset = 0;
  uint32_t postRestore = 0;
  bool captured = false;
  bool reRestored = false;
};

struct Report {
  bool ok = true;
  unsigned reached = kHosts;
  const char *failed = "";
  const char *step = "";
  const char *dcsWhy = "";
  uint32_t stores = 0, refused = 0, dcsSent = 0, dcsFailed = 0;
  uint8_t lastDcs = 0;
  uint64_t us = 0;
  bool rscVoteDropped = false;
  bool dsiChecked = false, pllChecked = false, dpuChecked = false, phyChecked = false;
  bool snapshotMismatch = false;
  bool rollbackAttempted = false, rollbackOk = false, fallbackToLight = false;
  uint32_t tpgFound[2] = {};
  unsigned resetDiffer[2] = {}, resets = 0;
  Diff reset[12] = {};
  unsigned dsiDiffer[2] = {}, pllDiffer[2] = {}, phyDiffer[2] = {}, dpuDiffer = 0, diffs = 0;
  Diff diff[16] = {};
  Dsi01d4Probe dsi01d4[2] = {};
  DiagSnapshot diag{};
  const char *mismatchDomain = "";
  uint32_t mismatchAddr = 0;
  uint32_t mismatchWant = 0;
  uint32_t mismatchGot = 0;
  uint32_t mismatchCount = 0;
  MismatchEntry mismatches[kMaxMismatches] = {};
};

inline void recordDiffAt(Report &r, uint8_t block, uint8_t index, uint32_t off, uint32_t addr, uint32_t was, uint32_t now)
{
  if (r.diffs < sizeof r.diff / sizeof r.diff[0]) r.diff[r.diffs++] = {block, index, off, was, now};
  const char *domain = mismatchDomainName(block, index);
  const unsigned slot = r.mismatchCount++;
  if (slot == 0u) {
    r.mismatchDomain = domain;
    r.mismatchAddr = addr;
    r.mismatchWant = was;
    r.mismatchGot = now;
  }
  if (slot < kMaxMismatches) {
    r.mismatches[slot] = {domain, addr, was, now};
  }
  r.snapshotMismatch = true;
}

inline void recordDiff(Report &r, uint8_t block, uint8_t index, uint32_t off, uint32_t was, uint32_t now)
{
  recordDiffAt(r, block, index, off, off, was, now);
}

inline size_t formatMismatchSummary(const Report &r, char *out, size_t cap)
{
  if (!out || cap == 0u) return 0u;
  out[0] = '\0';
  if (r.mismatchCount == 0u) return 0u;
  size_t pos = 0u;
  auto append = [&](const char *fmt, ...) __attribute__((format(printf, 2, 3))) {
    if (pos + 1u >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(out + pos, cap - pos, fmt, ap);
    va_end(ap);
    if (n > 0) {
      const size_t avail = cap - 1u - pos;
      pos += size_t(n) < avail ? size_t(n) : avail;
    }
  };
  const MismatchEntry &first = r.mismatches[0];
  append("%s addr=0x%08x want=0x%08x got=0x%08x (count=%u)",
         first.domain ? first.domain : "?", first.addr, first.want, first.got, r.mismatchCount);
  const unsigned limit = r.mismatchCount < kMaxMismatches ? r.mismatchCount : kMaxMismatches;
  for (unsigned i = 1u; i < limit; ++i) {
    const MismatchEntry &m = r.mismatches[i];
    append("; %s addr=0x%08x want=0x%08x got=0x%08x",
           m.domain ? m.domain : "?", m.addr, m.want, m.got);
  }
  return pos;
}

inline size_t formatFailReason(const Report &r, const char *baseWhy, char *out, size_t cap)
{
  if (!out || cap == 0u) return 0u;
  const char *base = (baseWhy && baseWhy[0]) ? baseWhy : "";
  if (r.mismatchCount == 0u) {
    const int n = snprintf(out, cap, "%s", base);
    if (n <= 0) {
      out[0] = '\0';
      return 0u;
    }
    return size_t(n) < cap ? size_t(n) : cap - 1u;
  }
  const MismatchEntry &first = r.mismatches[0];
  const int n = snprintf(out, cap, "%s: %s addr=0x%08x want=0x%08x got=0x%08x (count=%u)",
                         base[0] ? base : "post-wake snapshot mismatch",
                         first.domain ? first.domain : "?", first.addr, first.want, first.got, r.mismatchCount);
  if (n <= 0) {
    out[0] = '\0';
    return 0u;
  }
  return size_t(n) < cap ? size_t(n) : cap - 1u;
}

inline size_t formatDsi01d4Probe(const Report &r, char *out, size_t cap)
{
  if (!out || cap == 0u) return 0u;
  out[0] = '\0';
  if (!r.dsi01d4[0].captured && !r.dsi01d4[1].captured) return 0u;
  const Dsi01d4Probe &a = r.dsi01d4[0], &b = r.dsi01d4[1];
  const int n = snprintf(out, cap,
                         "d0(s=%x pre=%x pw=%x sh=%x sw=%x hr=%x rr=%x r=%u) "
                         "d1(s=%x pre=%x pw=%x sh=%x sw=%x hr=%x rr=%x r=%u)",
                         a.snap, a.preWrite, a.postWrite, a.postShadow, a.postSwReset, a.postHostReset, a.postRestore,
                         unsigned(a.reRestored),
                         b.snap, b.preWrite, b.postWrite, b.postShadow, b.postSwReset, b.postHostReset, b.postRestore,
                         unsigned(b.reRestored));
  if (n <= 0) {
    out[0] = '\0';
    return 0u;
  }
  return size_t(n) < cap ? size_t(n) : cap - 1u;
}

inline size_t formatDiagSummary(const Report &r, char *out, size_t cap)
{
  if (!out || cap == 0u) return 0u;
  out[0] = '\0';
  const DiagSnapshot &d = r.diag;
  const int n = snprintf(
      out, cap,
      "i1(df=%u,f=%u->%u,l=%u,st=%x,en=%x) i2(df=%u,f=%u->%u,l=%u,st=%x,en=%x) "
      "d0(st=%x,ln=%x,ack=%x,lp=%x) d1(st=%x,ln=%x,ack=%x,lp=%x) lp11=%u "
      "p0(c0=%x/%x,c1=%x/%x,k0=%x/%x,k3=%x/%x,rb=%x/%x,od=%x/%x,po=%x/%x,s1=%x/%x) "
      "p1(c0=%x/%x,c1=%x/%x,k0=%x/%x,k3=%x/%x,rb=%x/%x,od=%x/%x,po=%x/%x,s1=%x/%x) "
      "gpio(2=%x/%x,74=%x/%x,75=%x/%x) d0a=%s",
      d.intfDf[0], d.intfFrame0[0], d.intfFrame1[0], d.intfLine[0], d.intfStatus[0], d.intfEn[0],
      d.intfDf[1], d.intfFrame0[1], d.intfFrame1[1], d.intfLine[1], d.intfStatus[1], d.intfEn[1],
      d.dsiStatus0[0], d.dsiLaneStatus[0], d.dsiAckErr[0], d.lanePreReset[0],
      d.dsiStatus0[1], d.dsiLaneStatus[1], d.dsiAckErr[1], d.lanePreReset[1], unsigned(d.lp11Ok),
      d.phySnapClkCfg0[0], d.phyGotClkCfg0[0], d.phySnapClkCfg1[0], d.phyGotClkCfg1[0],
      d.phySnapCtrl0[0], d.phyGotCtrl0[0], d.phySnapCtrl3[0], d.phyGotCtrl3[0],
      d.phySnapRbuf[0], d.phyGotRbuf[0], d.pllSnapOutdiv[0], d.pllGotOutdiv[0],
      d.pllSnapPerfOpt[0], d.pllGotPerfOpt[0], d.pllSnapStatusOne[0], d.pllGotStatusOne[0],
      d.phySnapClkCfg0[1], d.phyGotClkCfg0[1], d.phySnapClkCfg1[1], d.phyGotClkCfg1[1],
      d.phySnapCtrl0[1], d.phyGotCtrl0[1], d.phySnapCtrl3[1], d.phyGotCtrl3[1],
      d.phySnapRbuf[1], d.phyGotRbuf[1], d.pllSnapOutdiv[1], d.pllGotOutdiv[1],
      d.pllSnapPerfOpt[1], d.pllGotPerfOpt[1], d.pllSnapStatusOne[1], d.pllGotStatusOne[1],
      d.pinCfg[0], d.pinIo[0], d.pinCfg[1], d.pinIo[1], d.pinCfg[2], d.pinIo[2],
      d.dcs0aAttempted ? (d.dcs0aOk ? "ok" : "err") : "skip");
  if (n <= 0) {
    out[0] = '\0';
    return 0u;
  }
  return size_t(n) < cap ? size_t(n) : cap - 1u;
}

inline size_t formatRollbackDiag(const Report &r, char *out, size_t cap)
{
  if (!out || cap == 0u) return 0u;
  out[0] = '\0';
  const DiagSnapshot &d = r.diag;
  if (!d.rollbackCtlCaptured) return 0u;
  const int n = snprintf(
      out, cap,
      "ctl=%u(fl=%x,st=%x,top=%x,ia=%x,im=%x,if=%x) "
      "i1(f=%u->%u,st=%x,en=%x) i2(f=%u->%u,st=%x,en=%x) "
      "vbif(h0=%x,h1=%x,ab=%x) to=%uus",
      unsigned(d.rollbackCtlIndex), d.rollbackCtlFlush, d.rollbackCtlStart, d.rollbackCtlTop,
      d.rollbackCtlIntfActive, d.rollbackCtlIntfMaster, d.rollbackCtlIntfFlush,
      d.rollbackFrame0[0], d.rollbackFrame1[0], d.intfStatus[0], d.intfEn[0],
      d.rollbackFrame0[1], d.rollbackFrame1[1], d.intfStatus[1], d.intfEn[1],
      d.rollbackVbifHalt0, d.rollbackVbifHalt1, d.rollbackVbifHalt1Abort, d.rollbackTimeoutUs);
  if (n <= 0) {
    out[0] = '\0';
    return 0u;
  }
  return size_t(n) < cap ? size_t(n) : cap - 1u;
}

// Compare active DPU 10.0.1 words (excluding volatile INTF counters / status) against the pre-sleep snapshot.
inline bool isVolatileDpuOffset(uint32_t mdssOff)
{
  for (unsigned i = 1u; i <= 2u; ++i) {
    const uint32_t base = uint32_t(kMdp - kMdss) + kIntfBase + kIntfStride * i;
    if (mdssOff == base + kIntfFrameCount || mdssOff == base + kIntfLineCount || mdssOff == base + kIntfStatus) return true;
  }
  return false;
}

template <class Io>
bool verifyDpuSnapshot(Io &io, const Snapshot &s, Report &r)
{
  r.dpuChecked = true;
  unsigned mismatches = 0u;
  for (unsigned k = 0; k < kDpu.n; ++k) {
    if (isVolatileDpuOffset(kDpu.off[k])) continue;
    const uint32_t now = io.rd(kMdss + kDpu.off[k]);
    if (now != s.dpu[k]) {
      ++mismatches;
      recordDiff(r, 2u, 0u, kDpu.off[k], s.dpu[k], now);
    }
  }
  for (unsigned i = 0; i < 2u; ++i) {
    if (!(s.intfEn[i] & 1u)) continue;
    const uint64_t pa = slices::intfReg(i + 1u, kIntfEn);
    const uint32_t en = io.rd(pa);
    if (en != s.intfEn[i]) {
      ++mismatches;
      recordDiff(r, 2u, 0u, uint32_t(pa - kMdss), s.intfEn[i], en);
    }
  }
  r.dpuDiffer = mismatches;
  return mismatches == 0u;
}

struct ExpectedPhyPll {
  uint32_t dsiClkSel = 0;
  uint32_t clkCfg0[2] = {};
  uint32_t clkCfg1[2] = {};
  uint32_t ctrl0[2] = {};
  uint32_t ctrl3[2] = {};
  uint32_t rbuf[2] = {};
  uint32_t outdiv[2] = {};
  uint32_t perfOpt[2] = {};
  uint32_t statusOne[2] = {};
};

// Shared by linkOn() and verifyPhyPllSnapshot() so post-wake verification checks the exact values
// intentionally programmed for bonded dual-DSI (while piano-dpu-cold-diag still records raw s.phy[l]).
inline ExpectedPhyPll expectedPhyPllProgram(const Snapshot &s)
{
  const PhyRegs &master = s.phy[0];
  const PhyRegs &slave = s.phy[1];
  const uint32_t masterDsiClkSel = phyWord(master, kPhyClkCfg1) & kPhyDsiClkSel;
  const uint32_t slaveSnapDsiClkSel = phyWord(slave, kPhyClkCfg1) & kPhyDsiClkSel;
  ExpectedPhyPll exp;
  exp.dsiClkSel = slaveSnapDsiClkSel ? slaveSnapDsiClkSel : masterDsiClkSel;
  exp.clkCfg0[0] = phyWord(master, kPhyClkCfg0);
  exp.clkCfg0[1] = (phyWord(slave, kPhyClkCfg0) & ~(kPhyPixDiv | 1u)) | (phyWord(master, kPhyClkCfg0) & kPhyPixDiv) | 1u;
  exp.clkCfg1[0] = phyWord(master, kPhyClkCfg1);
  exp.clkCfg1[1] = (phyWord(slave, kPhyClkCfg1) & ~kPhyDsiClkSel) | exp.dsiClkSel;
  for (unsigned l = 0; l < 2u; ++l) {
    exp.ctrl0[l] = phyWord(s.phy[l], kPhyCtrl0);
    exp.ctrl3[l] = phyWord(s.phy[l], kPhyCtrl3);
    exp.rbuf[l] = 1u;
    exp.statusOne[l] = pllWord(s.phy[l], kPllStatusOne);
  }
  exp.outdiv[0] = exp.outdiv[1] = pllWord(master, kPllOutdivRate);
  exp.perfOpt[0] = exp.perfOpt[1] = pllWord(master, kPllPerfOptimize);
  return exp;
}

template <class Io>
bool verifyPhyPllSnapshot(Io &io, const Snapshot &s, Report &r)
{
  r.phyChecked = true;
  DiagSnapshot &d = r.diag;
  d.phyCaptured = true;
  const ExpectedPhyPll exp = expectedPhyPllProgram(s);
  bool ok = true;
  for (unsigned l = 0; l < 2u; ++l) {
    const PhyRegs &ph = s.phy[l];
    auto checkPhy = [&](uint32_t off, uint32_t want, uint32_t &snapOut, uint32_t &gotOut) {
      const uint32_t now = io.rd(kDsiPhy[l] + off);
      snapOut = phyWord(ph, off);   // record raw snapshot for diagnostics
      gotOut = now;
      if (now != want) {
        ++r.phyDiffer[l];
        recordDiffAt(r, 3u, uint8_t(l), off, off, want, now);
        ok = false;
      }
    };
    auto checkPll = [&](uint32_t off, uint32_t want, uint32_t &snapOut, uint32_t &gotOut, uint32_t mask, bool checkAlways) {
      const uint32_t now = io.rd(kDsiPll[l] + off);
      snapOut = pllWord(ph, off);   // record raw snapshot for diagnostics
      gotOut = now;
      if (checkAlways && (now & mask) != (want & mask)) {
        ++r.phyDiffer[l];
        recordDiffAt(r, 4u, uint8_t(l), off, off, want & mask, now & mask);
        ok = false;
      }
    };
    checkPhy(kPhyClkCfg0, exp.clkCfg0[l], d.phySnapClkCfg0[l], d.phyGotClkCfg0[l]);
    checkPhy(kPhyClkCfg1, exp.clkCfg1[l], d.phySnapClkCfg1[l], d.phyGotClkCfg1[l]);
    checkPhy(kPhyCtrl0, exp.ctrl0[l], d.phySnapCtrl0[l], d.phyGotCtrl0[l]);
    checkPhy(kPhyCtrl3, exp.ctrl3[l], d.phySnapCtrl3[l], d.phyGotCtrl3[l]);
    checkPhy(kPhyRbuf, exp.rbuf[l], d.phySnapRbuf[l], d.phyGotRbuf[l]);
    checkPll(kPllOutdivRate, exp.outdiv[l], d.pllSnapOutdiv[l], d.pllGotOutdiv[l], 0xffffffffu, true);
    checkPll(kPllPerfOptimize, exp.perfOpt[l], d.pllSnapPerfOpt[l], d.pllGotPerfOpt[l], 0xffffffffu, true);
    // COMMON_STATUS_ONE is RO status: bit 0 is PLL lock. Check bit 0 on master (always locked) and on slave only if
    // captured locked so unstarted slave PLL RO noise never triggers a false mismatch.
    checkPll(kPllStatusOne, exp.statusOne[l], d.pllSnapStatusOne[l], d.pllGotStatusOne[l], 1u,
             l == 0u || (exp.statusOne[l] & 1u) != 0u);
  }
  return ok;
}

// Tracks consecutive cleanly-rolled-back transient cold-sleep failures (e.g. hot-display VBIF AXI
// halt timeout that rolled back cleanly without touching GDSC/PLL/MMCX) so a single transient
// falls back to Level 1 light sleep for that sleep cycle without permanently killing panel=2,
// while repeated consecutive rollbacks or any fatal/unrecovered error degrade permanently.
struct ColdFallbackTracker {
  static constexpr uint32_t kDefaultTransientThreshold = 3u;
  uint32_t threshold = kDefaultTransientThreshold;
  uint32_t consecutiveTransients = 0u;
  uint32_t totalFailures = 0u;
  bool degradedToLight = false;

  void recordSuccess() { consecutiveTransients = 0u; }

  bool recordFailure(bool fatal, bool mmcxBusy)
  {
    ++totalFailures;
    if (fatal) {
      degradedToLight = true;
      return true;
    }
    if (mmcxBusy) return degradedToLight;
    ++consecutiveTransients;
    const uint32_t limit = threshold ? threshold : 1u;
    if (consecutiveTransients >= limit) degradedToLight = true;
    return degradedToLight;
  }
};

template <class Io>
bool stopIntfsBeforeCold(Io &io, uint32_t savedIntfEn[2], const char **why, bool *frameDrainedOut = nullptr)
{
  if (frameDrainedOut) *frameDrainedOut = false;
  auto drainPendingFlushes = [&]() {
    // Best-effort wait (bounded 20 ms) for any pending CTL_FLUSH on active CTLs to retire before
    // stopping INTF1/INTF2 so in-flight flips finish cleanly before VBIF AXI halt.
    for (unsigned c = 0; c < kCtlCount; ++c) {
      const uint64_t b = kMdp + kCtlBase + kCtlStride * c;
      if (!io.rd(b + kCtlIntfActive)) continue;
      for (uint32_t waited = 0u; waited < panel::kEngineStopUs / 2u && io.rd(b + kCtlFlush); waited += 100u) {
        io.delayUs(100u);
      }
    }
  };
  drainPendingFlushes();
  bool intfRunning[2] = {};
  uint32_t frameStart[2] = {};
  for (unsigned i = 0; i < 2u; ++i) {
    savedIntfEn[i] = io.rd(slices::intfReg(i + 1u, kIntfEn));
    intfRunning[i] = (savedIntfEn[i] & 1u) != 0u && (io.rd(slices::intfReg(i + 1u, kIntfStatus)) & slices::kIntfStatusOn) != 0u;
    if (intfRunning[i]) frameStart[i] = io.rd(slices::intfReg(i + 1u, kIntfFrameCount));
  }
  // Wait for a real VBlank / frame-done drain boundary while active INTF1/2 are still scanning so
  // recently-latched UBWC/DMA0 cursor AXI bursts retire cleanly before disabling INTF1/2 and before
  // linkOff()/mdssOff() asserts VBIF_AXI_HALT_CTRL0=1. Skips with 0 wait if INTFs are already stopped,
  // and falls through non-blockingly at kColdFrameDrainUs if already idle/stalled.
  if (intfRunning[0] || intfRunning[1]) {
    bool edgeSeen = false;
    for (uint32_t waited = 0u; waited < kColdFrameDrainUs; waited += 100u) {
      bool allAdvanced = true;
      for (unsigned i = 0; i < 2u; ++i) {
        if (!intfRunning[i]) continue;
        if (io.rd(slices::intfReg(i + 1u, kIntfFrameCount)) == frameStart[i]) allAdvanced = false;
      }
      if (allAdvanced) {
        edgeSeen = true;
        break;
      }
      io.delayUs(100u);
    }
    if (frameDrainedOut) *frameDrainedOut = edgeSeen;
    drainPendingFlushes();
  }
  // Stop INTF1 (master) first, then INTF2 (slave), waiting for each INTF_STATUS bit to clear.
  for (unsigned i = 0; i < 2u; ++i) {
    if (savedIntfEn[i] & 1u) {
      if (!io.wr(slices::intfReg(i + 1u, kIntfEn), 0u)) {
        if (why) *why = i ? "refused to disable INTF2 before cold sleep" : "refused to disable INTF1 before cold sleep";
        return false;
      }
    }
    uint32_t elapsed = 0u;
    while (io.rd(slices::intfReg(i + 1u, kIntfStatus)) & slices::kIntfStatusOn) {
      if (elapsed >= panel::kEngineStopUs) {
        if (why) *why = i ? "INTF2 did not stop before cold sleep" : "INTF1 did not stop before cold sleep";
        return false;
      }
      io.delayUs(100u);
      elapsed += 100u;
    }
  }
  uint32_t frameBefore[2] = {}, lineBefore[2] = {};
  for (unsigned i = 0; i < 2u; ++i) {
    frameBefore[i] = io.rd(slices::intfReg(i + 1u, kIntfFrameCount));
    lineBefore[i] = io.rd(slices::intfReg(i + 1u, kIntfLineCount));
  }
  io.delayUs(100u);
  for (unsigned i = 0; i < 2u; ++i) {
    if ((io.rd(slices::intfReg(i + 1u, kIntfStatus)) & slices::kIntfStatusOn) ||
        (io.rd(slices::intfReg(i + 1u, kIntfEn)) & 1u) ||
        io.rd(slices::intfReg(i + 1u, kIntfFrameCount)) != frameBefore[i] ||
        io.rd(slices::intfReg(i + 1u, kIntfLineCount)) != lineBefore[i]) {
      if (why) *why = i ? "INTF2 did not quiesce before cold sleep" : "INTF1 did not quiesce before cold sleep";
      return false;
    }
  }
  return true;
}

template <class Io>
bool verifyCtlFlushLatchedAfterAbort(Io &io, const Snapshot &s, uint32_t timeoutUs = kCtlRollbackLatchTimeoutUs,
                                     DiagSnapshot *diag = nullptr)
{
  if (!((s.intfEn[0] & 1u) || (s.intfEn[1] & 1u))) return true;
  uint32_t frame0[2] = {};
  if (diag) {
    for (unsigned i = 0; i < 2u; ++i) frame0[i] = io.rd(slices::intfReg(i + 1u, kIntfFrameCount));
  }
  auto dpuWordOf = [&](uint64_t pa) -> uint32_t {
    for (unsigned k = 0; k < kDpu.n; ++k)
      if (kMdss + kDpu.off[k] == pa) return s.dpu[k];
    return 0u;
  };
  for (unsigned c = 0; c < kCtlCount; ++c) {
    const uint64_t b = kMdp + kCtlBase + kCtlStride * c;
    if (!dpuWordOf(b + kCtlIntfActive)) continue;
    uint32_t elapsed = 0u;
    uint32_t pending = io.rd(b + kCtlFlush);
    while (pending != 0u) {
      if (elapsed >= timeoutUs) {
        if (diag) {
          diag->rollbackCtlCaptured = true;
          diag->rollbackCtlIndex = uint8_t(c);
          diag->rollbackCtlFlush = pending;
          diag->rollbackCtlStart = io.rd(b + kCtlStart);
          diag->rollbackCtlTop = io.rd(b + kCtlTop);
          diag->rollbackCtlIntfActive = io.rd(b + kCtlIntfActive);
          diag->rollbackCtlIntfMaster = io.rd(b + kCtlIntfMaster);
          diag->rollbackCtlIntfFlush = io.rd(b + kCtlIntfFlush);
          diag->rollbackVbifHalt0 = io.rd(kVbif + kVbifAxiHalt0);
          diag->rollbackVbifHalt1 = io.rd(kVbif + kVbifAxiHalt1);
          diag->rollbackTimeoutUs = timeoutUs;
          for (unsigned i = 0; i < 2u; ++i) {
            diag->rollbackFrame0[i] = frame0[i];
            diag->rollbackFrame1[i] = io.rd(slices::intfReg(i + 1u, kIntfFrameCount));
            diag->intfStatus[i] = io.rd(slices::intfReg(i + 1u, kIntfStatus));
            diag->intfEn[i] = io.rd(slices::intfReg(i + 1u, kIntfEn));
          }
        }
        return false;
      }
      io.delayUs(100u);
      elapsed += 100u;
      pending = io.rd(b + kCtlFlush);
    }
  }
  return true;
}

template <class Io>
bool restartIntfsAfterAbort(Io &io, const uint32_t savedIntfEn[2])
{
  bool ok = true;
  const uintptr_t irq = io.irqOff();
  for (unsigned i = 0; i < 2u; ++i)
    if (savedIntfEn[i] & 1u) ok &= io.wr(slices::intfReg(i + 1u, kIntfEn), savedIntfEn[i]);
  io.irqRestore(irq);
  return ok;
}

template <class Io>
bool verifyLiveness(Io &io, const Snapshot &s, Report &r, uint32_t waitMs = 40u)
{
  DiagSnapshot &d = r.diag;
  d.livenessChecked = true;
  d.savedIntfEn[0] = s.intfEn[0];
  d.savedIntfEn[1] = s.intfEn[1];
  for (unsigned i = 0; i < 2u; ++i) d.intfFrame0[i] = io.rd(slices::intfReg(i + 1u, kIntfFrameCount));
  if (waitMs) io.sleepMs(waitMs);
  for (unsigned i = 0; i < 2u; ++i) {
    d.intfFrame1[i] = io.rd(slices::intfReg(i + 1u, kIntfFrameCount));
    d.intfDf[i] = d.intfFrame1[i] - d.intfFrame0[i];
    d.intfLine[i] = io.rd(slices::intfReg(i + 1u, kIntfLineCount));
    d.intfStatus[i] = io.rd(slices::intfReg(i + 1u, kIntfStatus));
    d.intfEn[i] = io.rd(slices::intfReg(i + 1u, kIntfEn));
  }
  for (unsigned l = 0; l < 2u; ++l) {
    d.dsiStatus0[l] = io.rd(kDsi[l] + kDsiStatus0);
    d.dsiLaneStatus[l] = io.rd(kDsi[l] + kDsiLaneStatus);
    d.dsiAckErr[l] = io.rd(kDsi[l] + slices::kDsiAckErr);
    if (!d.phyCaptured) {
      d.phySnapClkCfg0[l] = phyWord(s.phy[l], kPhyClkCfg0);
      d.phyGotClkCfg0[l] = io.rd(kDsiPhy[l] + kPhyClkCfg0);
      d.phySnapClkCfg1[l] = phyWord(s.phy[l], kPhyClkCfg1);
      d.phyGotClkCfg1[l] = io.rd(kDsiPhy[l] + kPhyClkCfg1);
      d.pllSnapOutdiv[l] = pllWord(s.phy[l], kPllOutdivRate);
      d.pllGotOutdiv[l] = io.rd(kDsiPll[l] + kPllOutdivRate);
      d.pllSnapPerfOpt[l] = pllWord(s.phy[l], kPllPerfOptimize);
      d.pllGotPerfOpt[l] = io.rd(kDsiPll[l] + kPllPerfOptimize);
      d.pllSnapStatusOne[l] = pllWord(s.phy[l], kPllStatusOne);
      d.pllGotStatusOne[l] = io.rd(kDsiPll[l] + kPllStatusOne);
    }
  }
  return d.intfDf[0] > 0u && d.intfDf[1] > 0u;
}

template <class Io>
bool verifyPllSnapshot(Io &io, const ColdConfig &cfg, const Snapshot &s, Report &r)
{
  r.pllChecked = true;
  bool ok = true;
  for (unsigned p = 0; p < 2u; ++p) {
    if (!(s.ccUse & (1u << p))) continue;
    const uint64_t b = kDispCc + cfg.pllBase[p];
    const uint32_t mode = io.rd(b + kPllMode);
    const uint32_t opmode = io.rd(b + kPllOpmode);
    if (!pllRunning(mode, opmode)) {
      ++r.pllDiffer[p];
      if (mode == s.ccMode[p] && opmode != s.ccOpmode[p]) {
        recordDiffAt(r, 1u, uint8_t(p), kPllOpmode, cfg.pllBase[p] + kPllOpmode, s.ccOpmode[p], opmode);
      } else {
        recordDiffAt(r, 1u, uint8_t(p), kPllMode, cfg.pllBase[p] + kPllMode, s.ccMode[p], mode);
      }
      ok = false;
    }
    for (unsigned k = 0; k < kPllWordCount; ++k) {
      const uint32_t now = io.rd(b + kPllWords[k]);
      if (now != s.pll[p][k]) {
        ++r.pllDiffer[p];
        recordDiffAt(r, 1u, uint8_t(p), kPllWords[k], cfg.pllBase[p] + kPllWords[k], s.pll[p][k], now);
        ok = false;
      }
    }
  }
  return ok;
}

template <class Io>
struct Run {
  Io &io;
  const ColdConfig &cfg;
  const Snapshot &s;
  Report &r;
  uint64_t t0;
  Run(Io &i, const ColdConfig &c, const Snapshot &snap, Report &rep) : io(i), cfg(c), s(snap), r(rep), t0(i.nowUs()) {}
  ~Run() { r.us = io.nowUs() - t0; }

  void at(const char *step) { r.step = step; }
  bool fail(const char *what)
  {
    if (r.ok) r.failed = what;
    r.ok = false;
    return false;
  }
  void wr(uint64_t pa, uint32_t v)
  {
    ++r.stores;
    if (!storeAllowed(pa, cfg) || !io.wr(pa, v)) {
      ++r.refused;
      fail("a store was refused");
    }
  }
  void set(uint64_t pa, uint32_t bits) { wr(pa, io.rd(pa) | bits); }
  void clear(uint64_t pa, uint32_t bits) { wr(pa, io.rd(pa) & ~bits); }
  bool pollQuiet(uint64_t pa, uint32_t mask, uint32_t want, uint32_t stepUs, uint32_t limitUs)
  {
    for (uint32_t t = 0;; t += stepUs) {
      if ((io.rd(pa) & mask) == want) return true;
      if (t >= limitUs) return false;
      io.delayUs(stepUs);
    }
  }
  bool poll(uint64_t pa, uint32_t mask, uint32_t want, uint32_t stepUs, uint32_t limitUs, const char *what)
  {
    return pollQuiet(pa, mask, want, stepUs, limitUs) ? true : fail(what);
  }
  void ms(uint32_t n)
  {
    if (n) io.delayUs(1000u * n);
  }

  // --------------------------------------------------------------------------------------------------------- DSI hosts
  void swReset()
  {
    for (unsigned l = 0; l < 2u; ++l) wr(kDsi[l] + kDsiClkCtrl, kDsiEnableClocks);
    for (unsigned l = 0; l < 2u; ++l) wr(kDsi[l] + slices::kDsiSwReset, 1u);
    ms(20u);
    for (unsigned l = 0; l < 2u; ++l) wr(kDsi[l] + slices::kDsiSwReset, 0u);
  }
  void resetHosts()
  {
    for (unsigned l = 0; l < 2u; ++l) {
      const uint64_t d = kDsi[l];
      const uint32_t ctrl = io.rd(d + kDsiCtrl), clk = io.rd(d + kDsiClkCtrl);
      wr(d + kDsiCtrl, ctrl & ~panel::kCtrlRun);
      wr(d + kDsiClkCtrl, clk | slices::kDsiResetClocks);
      wr(d + slices::kDsiSwReset, 1u);
      io.delayUs(1u);
      wr(d + slices::kDsiSwReset, 0u);
      wr(d + kDsiClkCtrl, clk);
      wr(d + kDsiCtrl, ctrl);
    }
  }
  void commandMode()
  {
    for (unsigned l = 0; l < 2u; ++l)
      wr(kDsi[l] + kDsiCtrl, (s.dsiWord(l, kDsiCtrl) & ~panel::kCtrlRun) | panel::kCtrlEnable | panel::kCtrlCommand);
  }
  void videoMode()
  {
    for (unsigned l = 0; l < 2u; ++l) wr(kDsi[l] + kDsiCtrl, s.dsiWord(l, kDsiCtrl));
  }
  bool dcsPacket(const panel::Packet &p, uint8_t cmd)
  {
    const panel::Sent sent = panel::sendPacket(io, p, cmd, panel::Options(), true);
    r.stores += sent.stores;
    r.refused += sent.refused;
    if (sent.ok) {
      ++r.dcsSent;
      return true;
    }
    ++r.dcsFailed;
    r.lastDcs = cmd;
    r.dcsWhy = sent.why;
    if (sent.triggerAttempted && (!sent.done[0] || !sent.done[1])) {
      resetHosts();
      for (unsigned l = 0; l < 2u; ++l)
        if (!sent.done[l]) panel::restoreDcsLink(io, l, sent.before[l], false, [this](uint64_t pa, uint32_t v) { wr(pa, v); });
    }
    return false;
  }
  bool dcs(const uint8_t *bytes, unsigned n)
  {
    panel::Packet p;
    if (!panel::dcsWrite(bytes, n, &p)) return fail("a command is not a valid DCS write");
    return dcsPacket(p, bytes[0]);
  }
  bool dcsLong(const uint8_t *bytes, unsigned n)
  {
    panel::Packet p;
    if (!panel::dcsWriteLong(bytes, n, &p)) return fail("a command is not a valid DCS long write");
    return dcsPacket(p, bytes[0]);
  }
  bool dcs1(uint8_t cmd) { return dcs(&cmd, 1u); }
  bool dcs1Long(uint8_t cmd) { return dcsLong(&cmd, 1u); }
  void pin(unsigned gpio, bool high) { wr(pinIo(gpio), high ? kPinOut : 0u); }

  // --------------------------------------------------------------------------------------------------------- CSOT O81
  bool panelOff(bool deepStandby)
  {
    at("hosts disabled");
    for (unsigned l = 0; l < 2u; ++l) wr(kDsi[l] + kDsiCtrl, s.dsiWord(l, kDsiCtrl) & ~panel::kCtrlRun);
    swReset();
    commandMode();
    at("display-off");
    if (!dcs1(panel::kDcsDisplayOff)) return fail("display-off (0x28) was not sent");
    ms(kO81DisplayOffMs);
    at("sleep-in");
    if (!dcs1(panel::kDcsSleepIn)) return fail("sleep-in (0x10) was not sent");
    ms(kO81SleepInMs);
    if (!deepStandby) return r.ok;
    if (!cfg.noDeepStandby) {
      at("deep-standby");
      if (!dcs1(kDcsDeepStandby)) return fail("deep-standby (0x4f) was not sent");
      ms(kO81DeepStandbyMs);
    }
    r.reached = kPanel;
    return r.ok;
  }

  bool panelRailsOff()
  {
    // Preserve kLink for rollback if the supply vote fails after host shutdown.
    at("O81 panel power off");
    pin(kO81ResetGpio, false);
    ms(kO81VsnPostOffMs);
    pin(kO81VsnGpio, false);
    ms(kO81VspPostOffMs);
    pin(kO81VspGpio, false);
    ms(kO81VddioPostOffMs);
    if (!io.vddio(false)) return fail("O81 vddio vote (off) did not complete");
    return r.ok;
  }

  bool panelOn()
  {
    at("O81 panel power on");
    for (unsigned i = 0; i < 3u; ++i) {
      const uint32_t c = io.rd(pinCfg(kO81Pins[i]));
      r.diag.pinCfg[i] = c;
      r.diag.pinIo[i] = io.rd(pinIo(kO81Pins[i]));
      if ((c & (kPinFunc | kPinOe)) != kPinOe)
        return fail("an O81 panel pin (reset GPIO 2, VSP 74, or VSN 75) lost GPIO output enable");
    }
    if (!io.vddio(true)) return fail("O81 vddio vote (on) did not complete");
    ms(kO81VddioPostOnMs);
    pin(kO81VspGpio, true);
    ms(kO81VspPostOnMs);
    pin(kO81VsnGpio, true);
    ms(kO81VsnPostOnMs);
    // CSOT O81 requires qcom,mdss-dsi-lp11-init: enter command mode and confirm DSI0/DSI1 lanes are in LP11
    // BEFORE releasing GPIO 2 reset.
    commandMode();
    at("O81 LP11 wait");
    r.diag.lp11Checked = true;
    r.diag.lp11Ok = true;
    for (unsigned l = 0; l < 2u; ++l) {
      const bool ok = poll(kDsi[l] + kDsiLaneStatus, kDsiLaneStopData, kDsiLaneStopData, 100u, 10000u,
                           "DSI lanes did not enter LP11 before panel reset");
      r.diag.lanePreReset[l] = io.rd(kDsi[l] + kDsiLaneStatus);
      if (!ok) {
        r.diag.lp11Ok = false;
        return false;
      }
    }
    at("O81 panel reset");
    for (const ResetStep &st : kO81ResetSeq) {
      pin(kO81ResetGpio, st.high);
      ms(st.ms);
    }
    for (unsigned i = 0; i < 3u; ++i) r.diag.pinIo[i] = io.rd(pinIo(kO81Pins[i]));
    if (!r.ok) return false;
    at("O81 on-commands");
    if (!cfg.onCommands.data || !cfg.onCommands.count) return fail("O81 on-command sequence missing");
    // Live FDT encodes all 108 O81 on-commands (106 body + 0x11 + 0x29) as dtype=0x39 (DCS Long Write).
    // Patch page 0x10 rate-group registers (0xb2 / 0xb3) dynamically for s.rateHz so waking from 90/144 Hz
    // never leaves the panel IC in the 120 Hz rate group while DPU/INTF run at 90/144 Hz.
    const uint8_t *b = cfg.onCommands.data;
    uint8_t page = 0u;
    for (unsigned c = 0; c < cfg.onCommands.count; ++c, b += 1u + b[0]) {
      const uint8_t len = b[0];
      const uint8_t *cmd = b + 1u;
      if (len == 2u && cmd[0] == 0xffu) page = cmd[1];
      if (s.rateHz && page == 0x10u && len == 2u && (cmd[0] == 0xb2u || cmd[0] == 0xb3u)) {
        const uint8_t patched[2] = {cmd[0], o81RateGroupByte(s.rateHz, cmd[0])};
        if (!dcsLong(patched, 2u)) return fail("an O81 on-command was not sent");
      } else {
        if (!dcsLong(cmd, len)) return fail("an O81 on-command was not sent");
      }
    }
    at("sleep-out");
    if (!dcs1Long(panel::kDcsSleepOut)) return fail("sleep-out (0x11) was not sent");
    ms(kO81SleepOutMs);
    at("display-on");
    if (!dcs1Long(panel::kDcsDisplayOn)) return fail("display-on (0x29) was not sent");
    ms(kO81DisplayOnMs);
    videoMode();
    return r.ok;
  }

  bool hostsBack()
  {
    at("O81 panel resume");
    resetHosts();
    commandMode();
    if (!dcs1Long(panel::kDcsSleepOut)) return fail("sleep-out (0x11) was not sent");
    ms(kO81SleepOutMs);
    if (!dcs1Long(panel::kDcsDisplayOn)) return fail("display-on (0x29) was not sent");
    ms(kO81DisplayOnMs);
    videoMode();
    return r.ok;
  }

  // ----------------------------------------------------------------------------------------------------- clocks & PLL
  bool branch(uint32_t cbcr, bool on)
  {
    if (!cbcr) return true;
    const uint64_t pa = kDispCc + cbcr;
    if (on) {
      set(pa, kCbcrEnable);
      return poll(pa, kCbcrOff, 0u, 1u, 200u, "a dispcc-cliffs branch did not start");
    }
    clear(pa, kCbcrEnable);
    io.delayUs(10u);
    return r.ok;
  }
  bool rcgUpdate(unsigned i)
  {
    const uint64_t cmd = kDispCc + cfg.rcg[i];
    set(cmd, kRcgUpdate);
    return poll(cmd, kRcgUpdate, 0u, 1u, 500u, "a dispcc-cliffs clock source did not switch");
  }
  bool rcgPark(unsigned i, bool park)
  {
    if (!cfg.rcg[i]) return true;
    const uint64_t cmd = kDispCc + cfg.rcg[i];
    set(cmd, kRcgRootEn);
    if (!poll(cmd, kRcgRootOff, 0u, 1u, 500u, "a dispcc-cliffs clock root did not come on")) {
      clear(cmd, kRcgRootEn);
      return false;
    }
    if (!park)
      for (unsigned k = 0; k < 3u; ++k) wr(cmd + 8u + 4u * k, s.rcgMnd[i][k]);
    wr(cmd + 4u, park ? 0u : s.rcgCfg[i]);
    const bool ok = rcgUpdate(i);
    clear(cmd, kRcgRootEn);
    return ok && r.ok;
  }
  bool rcgRestore(unsigned i)
  {
    if (!cfg.rcg[i]) return true;
    const uint64_t cmd = kDispCc + cfg.rcg[i];
    for (unsigned k = 0; k < 3u; ++k) wr(cmd + 8u + 4u * k, s.rcgMnd[i][k]);
    wr(cmd + 4u, s.rcgCfg[i]);
    return rcgUpdate(i);
  }

  // Lucid EVO disable/enable sequence (mirrors PianoVideo/VideoPower.h clean-room).
  void pllOff(unsigned p)
  {
    const uint64_t b = kDispCc + cfg.pllBase[p];
    clear(b + kPllMode, kPllOutctrl);
    clear(b + kPllUserCtl, kPllOutputs);
    wr(b + kPllOpmode, kPllStandby);
  }
  bool pllEnable(unsigned p)
  {
    const uint64_t b = kDispCc + cfg.pllBase[p];
    set(b + kPllMode, kPllResetN);
    wr(b + kPllOpmode, kPllRun);
    if (!poll(b + kPllMode, kPllLockDet, kPllLockDet, 1u, 1500u, "a dispcc-cliffs Lucid EVO PLL did not lock")) {
      wr(b + kPllOpmode, kPllStandby);
      return false;
    }
    // Restore only the output bits that were enabled in the snapshot (live SM8635 pll@0000 USER_CTL is 0x1, not 0x7).
    set(b + kPllUserCtl, s.pll[p][kPllUserCtlWord] & kPllOutputs);
    set(b + kPllMode, kPllOutctrl);
    return r.ok;
  }
  bool pllOn(unsigned p)
  {
    const uint64_t b = kDispCc + cfg.pllBase[p];
    if (pllRunning(io.rd(b + kPllMode), io.rd(b + kPllOpmode))) return true;
    for (unsigned k = 0; k < kPllWordCount; ++k)
      wr(b + kPllWords[k], k == kPllUserCtlWord ? s.pll[p][k] & ~kPllOutputs : s.pll[p][k]);
    clear(b + kPllMode, kPllOutctrl);
    wr(b + kPllOpmode, kPllStandby);
    set(b + kPllMode, kPllResetN);
    if (io.rd(b + kPllMode) & kPllPcalNotDone) {
      if (!pllEnable(p)) return false;
      pllOff(p);
    }
    return pllEnable(p);
  }

  // --------------------------------------------------------------------------------------------------------- link
  bool linkOff()
  {
    at("link off");
    r.reached = kLink;
    static constexpr unsigned kOffOrder[4] = {0u, 2u, 3u, 1u};   // esc, pclk, byte_intf, byte
    for (int l = 1; l >= 0; --l) {
      wr(kDsi[l] + kDsiCtrl, 0u);
      for (unsigned kind : kOffOrder)
        if (!branch(linkBranch(cfg, kind, unsigned(l)), false)) return false;
    }
    for (unsigned l = 0; l < 2u; ++l) {
      const uint64_t p = kDsiPhy[l];
      clear(p + kPhyClkCfg1, kPhyClkEn);
      if (!l) wr(p + kPhyPllCntrl, 0u);
      wr(p + kPhyRbuf, 0u);
      wr(kDsiPll[l] + kPllSystemMuxes, 0u);
      clear(p + kPhyCtrl0, kPhyPllBias);
      io.delayUs(1u);
    }
    for (int l = 1; l >= 0; --l) {
      const uint64_t p = kDsiPhy[l];
      wr(p + kDsiPhyLanes + kLaneLprx, 0u);
      wr(p + kPhyRefgen, 0u);
      io.delayUs(2u);
      clear(p + kPhyCtrl0, kPhyLanesOn);
      wr(p + kPhyLaneCtrl0, 0u);
      wr(p + kPhyCtrl0, 0u);
    }
    return r.ok;
  }

  bool phyOn(unsigned l)
  {
    const uint64_t p = kDsiPhy[l];
    const PhyRegs &ph = s.phy[l];
    wr(p + kPhyRefgen, 1u);
    io.delayUs(500u);
    if (!poll(p + kPhyStatus, 1u, 1u, 5u, 1000u, "a DSI PHY v5.2 reference did not come up")) return false;
    wr(p + kPhyCtrl0, 0x60u);
    wr(p + kPhyPllCntrl, 0u);
    wr(p + kPhyRbuf, 0u);
    for (uint32_t w : kPhyEarlyWords) wr(p + w, phyWord(ph, w));
    wr(p + kPhyCtrl0, phyWord(ph, kPhyCtrl0));
    for (uint32_t w : kPhyLateWords) wr(p + w, phyWord(ph, w));
    for (unsigned n = 0; n < kPhyLaneCount; ++n)
      for (unsigned k = 0; k < kPhyLaneWords; ++k) wr(p + kDsiPhyLanes + kDsiPhyLaneStride * n + 4u * k, ph.lane[n][k]);
    return r.ok;
  }

  bool linkOn()
  {
    at("PHYs on");
    for (unsigned l = 0; l < 2u; ++l)
      if (!phyOn(l)) return false;
    at("DSI PLL on");
    // Dual-DSI bonded clocking (qcom,dsi-select-clocks = "pll_byte_clk0", "pll_dsi_clk0"): program master PLL0,
    // program DSI1 slave OUTDIV_RATE, CLK_CFG0 pixel divider, CLK_CFG1 DSICLK_SEL (preserving a non-zero live slave
    // snapshot select if SM8635 differs from master), and PERF_OPTIMIZE before starting PLL0.
    const ExpectedPhyPll exp = expectedPhyPllProgram(s);
    for (unsigned l = 0; l < 2u; ++l) wr(kDsiPll[l] + kPllSystemMuxes, kPllBiasOn);
    io.delayUs(1u);
    for (uint32_t w : kPllOrder) wr(kDsiPll[0] + w, pllWord(s.phy[0], w));
    wr(kDsiPhy[0] + kPhyClkCfg0, exp.clkCfg0[0]);
    wr(kDsiPll[1] + kPllOutdivRate, exp.outdiv[1]);
    wr(kDsiPhy[1] + kPhyClkCfg0, exp.clkCfg0[1]);
    wr(kDsiPhy[1] + kPhyClkCfg1, (io.rd(kDsiPhy[1] + kPhyClkCfg1) & ~kPhyDsiClkSel) | exp.dsiClkSel);
    wr(kDsiPll[1] + kPllPerfOptimize, exp.perfOpt[1]);
    wr(kDsiPhy[0] + kPhyPllCntrl, 1u);
    if (!poll(kDsiPll[0] + kPllStatusOne, 1u, 1u, 100u, 5000u, "the DSI PLL did not lock")) {
      wr(kDsiPhy[0] + kPhyPllCntrl, 0u);
      return false;
    }
    for (unsigned l = 0; l < 2u; ++l) {
      wr(kDsiPhy[l] + kPhyDigReset, 1u);
      wr(kDsiPhy[l] + kPhyDigReset, 0u);
    }
    for (unsigned l = 0; l < 2u; ++l) {
      wr(kDsiPhy[l] + kPhyCtrl3, exp.ctrl3[l]);
      wr(kDsiPhy[l] + kPhyClkCfg1, exp.clkCfg1[l]);
    }
    for (unsigned l = 0; l < 2u; ++l) wr(kDsiPhy[l] + kPhyRbuf, exp.rbuf[l]);
    at("link clocks on");
    static constexpr unsigned kOnOrder[4] = {0u, 1u, 2u, 3u};   // esc, byte, pclk, byte_intf
    for (unsigned l = 0; l < 2u; ++l) {
      if (!rcgRestore(l ? kRcgByte1 : kRcgByte0) || !rcgRestore(l ? kRcgPclk1 : kRcgPclk0)) return false;
      if (cfg.byteDiv[l]) wr(kDispCc + cfg.byteDiv[l], s.byteDiv[l]);
      for (unsigned kind : kOnOrder)
        if (!branch(linkBranch(cfg, kind, l), true)) return false;
    }
    at("DSI hosts on");
    const unsigned idx01d4 = dsiCheckIndex(kDsiRdbkDataCtrl);
    for (unsigned l = 0; l < 2u; ++l) {
      r.tpgFound[l] = io.rd(kDsi[l] + slices::kDsiTpgCtrl);
      r.dsi01d4[l].snap = s.dsiCheck[l][idx01d4];
      r.dsi01d4[l].preWrite = io.rd(kDsi[l] + kDsiRdbkDataCtrl);
      r.dsi01d4[l].captured = true;
      for (unsigned k = 0; k < kDsiCheckCount; ++k) {
        const uint32_t found = io.rd(kDsi[l] + kDsiCheckWords[k]);
        if (found == s.dsiCheck[l][k] || !rebuiltAsRead(kDsiCheckWords[k])) continue;
        ++r.resetDiffer[l];
        if (r.resets < 12u) r.reset[r.resets++] = {0u, uint8_t(l), kDsiCheckWords[k], found, s.dsiCheck[l][k]};
      }
    }
    for (unsigned l = 0; l < 2u; ++l)
      for (unsigned k = 0; k < kDsiWordCount; ++k)
        if (kDsiWords[k] != kDsiCtrl && kDsiWords[k] != kDsiIntrCtrl) wr(kDsi[l] + kDsiWords[k], s.dsi[l][k]);
    for (unsigned l = 0; l < 2u; ++l)
      for (unsigned k = 0; k < kDsiCheckCount; ++k) {
        if (!rebuiltAsRead(kDsiCheckWords[k])) continue;
        wr(kDsi[l] + kDsiCheckWords[k], s.dsiCheck[l][k]);
      }
    for (unsigned l = 0; l < 2u; ++l) {
      wr(kDsi[l] + slices::kDsiTpgCtrl, 0u);
      wr(kDsi[l] + slices::kDsiShadow[2], 1u);
      io.delayUs(1u);
      wr(kDsi[l] + slices::kDsiShadow[2], 0u);
      r.dsi01d4[l].postShadow = io.rd(kDsi[l] + kDsiRdbkDataCtrl);
    }
    swReset();
    for (unsigned l = 0; l < 2u; ++l) r.dsi01d4[l].postSwReset = io.rd(kDsi[l] + kDsiRdbkDataCtrl);
    for (unsigned l = 0; l < 2u; ++l) {
      wr(kDsi[l] + kDsiClkCtrl, s.dsiWord(l, kDsiClkCtrl));
      wr(kDsi[l] + kDsiIntrCtrl, s.dsiWord(l, kDsiIntrCtrl) & kDsiIntrMasks);
      wr(kDsi[l] + kDsiCtrl, (s.dsiWord(l, kDsiCtrl) & ~panel::kCtrlRun) | panel::kCtrlEnable);
    }
    for (unsigned l = 0; l < 2u; ++l) {
      wr(kDsiPhy[l] + kPhyRbuf, 0u);
      wr(kDsiPhy[l] + kPhyRbuf, 1u);
    }
    resetHosts();
    for (unsigned l = 0; l < 2u; ++l) {
      Dsi01d4Probe &pr = r.dsi01d4[l];
      pr.postHostReset = io.rd(kDsi[l] + kDsiRdbkDataCtrl);
      pr.postRestore = pr.postHostReset;
    }
    checkHosts();
    return r.ok;
  }

  void checkHosts()
  {
    r.dsiChecked = true;
    const auto same = [this](unsigned l, uint32_t off, uint32_t was) {
      const uint32_t now = io.rd(kDsi[l] + off);
      if (now == was) return;
      ++r.dsiDiffer[l];
      recordDiff(r, 0u, uint8_t(l), off, was, now);
    };
    for (unsigned l = 0; l < 2u; ++l) {
      for (unsigned k = 0; k < kDsiWordCount; ++k)
        if (kDsiWords[k] != kDsiCtrl && kDsiWords[k] != kDsiIntrCtrl) same(l, kDsiWords[k], s.dsi[l][k]);
      for (unsigned k = 0; k < kDsiCheckCount; ++k)
        if (rebuiltAsRead(kDsiCheckWords[k])) same(l, kDsiCheckWords[k], s.dsiCheck[l][k]);
    }
  }

  // --------------------------------------------------------------------------------------------------------- MDSS
  bool mdssOff()
  {
    at("MDSS off");
    // Keep r.reached at kLink until VBIF AXI halt succeeds: no DISPCC branches, RCGs, GDSC, PLLs,
    // or DISP_RSC/MMCX votes have been touched yet, so a VBIF timeout rolls back cleanly from kLink.
    set(kVbif + kVbifClkOn, 1u);
    wr(kVbif + kVbifAxiHalt0, 1u);
    const bool halted = pollQuiet(kVbif + kVbifAxiHalt1, 1u, 1u, 100u, kVbifHaltInitialUs);
    if (!halted) {
      // Never leave VBIF AXI halt asserted on abort; restore VBIF clock control before rollback.
      r.diag.rollbackVbifHalt1Abort = io.rd(kVbif + kVbifAxiHalt1);
      wr(kVbif + kVbifAxiHalt0, 0u);
      wr(kVbif + kVbifClkOn, s.vbifClkOn);
      return fail("VBIF AXI port did not halt");
    }
    r.reached = kMdssDepth;
    // PRE_STOP puts the display RSC into idle before STOP disables MDP and
    // AHB. The interfaces are already stopped and VBIF has acknowledged.
    if (cfg.rscMode2 && (!r.ok || !cfg.rscMode2(true))) return fail("display RSC entry failed");
    if (!branch(kCcVsync, false) || !branch(cfg.mdpLut, false) || !branch(kCcMdp, false) || !rcgPark(kRcgMdp, true) ||
        !rcgPark(kRcgEsc0, true) || !rcgPark(kRcgEsc1, true))
      return false;
    wr(kGcc + kGccDispHfAxi, s.gccAxi & ~kCbcrEnable);
    if (!branch(kCcAhb, false) || !rcgPark(kRcgAhb, true)) return false;
    const uint64_t g = kDispCc + kCcMdssGdsc;
    if (!cfg.rscMode2 && (io.rd(g) & kGdscHwCtrl)) {
      clear(g, kGdscHwCtrl);
      io.delayUs(1u);
    }
    set(g, kGdscCollapse);
    if (cfg.gdscCfgOff) {
      if (!poll(kDispCc + cfg.gdscCfgOff, kGdscCfgDown, kGdscCfgDown, 1u, 2000u, "MDSS GDSC did not power down")) return false;
    } else {
      if (!poll(g, 1u << 31, 0u, 1u, 2000u, "MDSS GDSC PWR_ON did not clear")) return false;
    }
    for (unsigned p = 0; p < 2u; ++p)
      if (s.ccUse & (1u << p)) pllOff(p);
    at("DISP_RSC/MMCX vote off");
    if (!io.dispRscMmcxVote(false)) return fail("DISP_RSC/MMCX vote drop failed");
    r.rscVoteDropped = true;
    return r.ok;
  }

  bool mdssOn()
  {
    at("DISP_RSC/MMCX vote on");
    if (!io.dispRscMmcxVote(true)) return fail("DISP_RSC/MMCX vote acquire failed");
    at("MDSS on");
    for (unsigned k = 0; k < cfg.aonCount && k < kMaxAonWords; ++k)
      if (cfg.aon[k]) wr(kDispCc + cfg.aon[k], s.aon[k]);
    for (unsigned p = 0; p < 2u; ++p)
      if ((s.ccUse & (1u << p)) && !pllOn(p)) return false;
    const uint64_t g = kDispCc + kCcMdssGdsc;
    if (cfg.rscMode2 && !cfg.rscMode2(false)) return fail("display RSC exit failed");
    wr(g, s.gdscr & ~kGdscCollapse);
    if (cfg.gdscCfgOff) {
      if (!poll(kDispCc + cfg.gdscCfgOff, kGdscCfgUp, kGdscCfgUp, 1u, 2000u, "MDSS GDSC did not power up")) return false;
    } else {
      if (!poll(g, 1u << 31, 1u << 31, 1u, 2000u, "MDSS GDSC PWR_ON did not assert")) return false;
    }
    io.delayUs(1u);
    if (!rcgPark(kRcgAhb, false) || !branch(kCcAhb, true)) return false;
    wr(kGcc + kGccDispHfAxi, s.gccAxi);
    if (!rcgPark(kRcgMdp, false) || ((s.mdp & kCbcrEnable) && !branch(kCcMdp, true)) || !rcgPark(kRcgEsc0, false) ||
        !rcgPark(kRcgEsc1, false))
      return false;
    if (cfg.mdpLut && (s.mdpLut & kCbcrEnable) && !branch(cfg.mdpLut, true)) return false;
    if (!rcgRestore(kRcgVsync) || ((s.vsync & kCbcrEnable) && !branch(kCcVsync, true))) return false;
    for (unsigned k = 0; k < kDpuUbwcWords; ++k) wr(kMdss + kDpu.off[k], s.dpu[k]);
    wr(kVbif + kVbifAxiHalt0, 0u);
    for (unsigned k = 0; k < kVbifWords; ++k) wr(kVbif + vbifWord(k), s.vbif[k]);
    wr(kVbif + kVbifClkOn, s.vbifClkOn);
    return r.ok;
  }

  uint32_t dpuWord(uint64_t pa) const
  {
    for (unsigned k = 0; k < kDpu.n; ++k)
      if (kMdss + kDpu.off[k] == pa) return s.dpu[k];
    return 0u;
  }

  bool dpuOn()
  {
    at("DPU 10.0.1 configuration");
    for (unsigned k = kDpuUbwcWords; k < kDpu.n; ++k) wr(kMdss + kDpu.off[k], s.dpu[k]);
    for (unsigned c = 0; c < kCtlCount; ++c) {
      const uint64_t b = kMdp + kCtlBase + kCtlStride * c;
      const uint32_t intf = dpuWord(b + kCtlIntfActive);
      if (!intf) continue;
      const uint32_t pipes = dpuWord(b + kCtlPipeActive) | dpuWord(b + kCtlFetchActive), lms = s.mixerMask[c];
      uint32_t flush = slices::kFlushIntf | (1u << 17);
      for (const Pipe &p : kPipes)
        if (pipes & (1u << p.activeBit)) flush |= 1u << p.flushBit;
      for (unsigned m = 0; m < kLmCount; ++m)
        if (lms & (1u << m)) flush |= 1u << kLmFlushBit[m];
      if (const uint32_t dsc = dpuWord(b + kCtlDscActive)) {
        wr(b + kCtlDscFlush, dsc);
        flush |= 1u << 22;
      }
      if (const uint32_t merge = dpuWord(b + kCtlMerge3dActive)) {
        wr(b + kCtlMerge3dFlush, merge);
        flush |= 1u << 23;
      }
      for (unsigned d = 0; d < kDsppCount; ++d) {
        if (lms & (1u << d)) {
          wr(b + kCtlDspp0Flush + 4u * d, slices::kDsppFlushPcc);
          flush |= slices::kFlushDspp;
        }
      }
      wr(b + kCtlIntfFlush, intf);
      wr(b + kCtlFlush, flush);
    }
    // Re-enable active DSI INTF timing engines ONLY after timing, DSC, LM, CTL, and flush words are restored.
    // MDSS_GDSC collapse clears INTF_TIMING_ENGINE_EN (0x000), which is intentionally kept out of kIntfWords[]
    // so engines never start with stale timing registers.
    const uintptr_t irq = io.irqOff();
    for (unsigned i = 0; i < 2u; ++i)
      if (s.intfEn[i] & 1u) wr(slices::intfReg(i + 1u, kIntfEn), s.intfEn[i]);
    io.irqRestore(irq);
    for (unsigned i = 0; i < 2u; ++i) {
      if ((s.intfEn[i] & 1u) &&
          !poll(slices::intfReg(i + 1u, kIntfStatus), slices::kIntfStatusOn, slices::kIntfStatusOn, 100u, 50000u,
                "an INTF timing engine did not start after cold wake"))
        return false;
    }
    return r.ok;
  }
};

// Power-off down to snapshot depth. Stops at the first failure; Report::reached records the deepest stage entered.
template <class Io>
__attribute__((noinline)) Report powerOff(Io &io, const ColdConfig &cfg, const Snapshot &s)
{
  Report r;
  {
    Run<Io> run(io, cfg, s, r);
    if (!s.valid) {
      run.fail("no snapshot");
    } else if (s.depth >= kMdssDepth && !fullColdAvailable(cfg)) {
      run.fail(fullColdGateReason(cfg));
    } else {
      const bool deep = s.depth >= kPanel;
      // O81 dsi_display_unprepare deinitializes the hosts and disables
      // the PHY before dsi_panel_post_unprepare removes panel power.
      if (run.panelOff(deep) && deep &&
          (s.depth < kLink || run.linkOff()) && run.panelRailsOff() &&
          s.depth >= kMdssDepth) run.mdssOff();
    }
  }
  return r;
}

// Power-on from `depth` with snapshot comparison for PLLs, DSI hosts, and DPU 10.0.1 state.
// On snapshot mismatch or restore error, marks fallbackToLight so callers drop back to Level 1.
template <class Io>
__attribute__((noinline)) Report powerOn(Io &io, const ColdConfig &cfg, const Snapshot &s, unsigned depth)
{
  Report r;
  {
    Run<Io> run(io, cfg, s, r);
    if (!s.valid || depth > s.depth) {
      run.fail("no snapshot of that depth");
    } else if (depth >= kMdssDepth && !fullColdAvailable(cfg)) {
      run.fail(fullColdGateReason(cfg));
    } else if (depth == kHosts) {
      run.hostsBack();
    } else if ((depth < kMdssDepth || run.mdssOn()) && (depth < kLink || run.linkOn())) {
      if (depth == kPanel) run.resetHosts();
      if (run.panelOn() && depth >= kMdssDepth) {
        if (run.dpuOn()) {
          const bool pllOk = verifyPllSnapshot(io, cfg, s, r);
          const bool phyOk = verifyPhyPllSnapshot(io, s, r);
          const bool dpuOk = verifyDpuSnapshot(io, s, r);
          if (!pllOk || !phyOk || !dpuOk || r.dsiDiffer[0] || r.dsiDiffer[1]) {
            r.fallbackToLight = true;
            run.fail("post-wake snapshot mismatch");
          }
        }
      }
    }
    if (!r.ok && s.valid && depth >= kMdssDepth && fullColdAvailable(cfg)) r.fallbackToLight = true;
  }
  return r;
}

// Keep rollback's Report off powerOffWithRollback's stack frame (two Report structs exceed 2 KiB).
template <class Io>
__attribute__((noinline)) bool rollbackPowerOn(Io &io, const ColdConfig &cfg, const Snapshot &s, unsigned depth,
                                               uint32_t *stores, uint32_t *refused)
{
  const Report back = powerOn(io, cfg, s, depth);
  if (stores) *stores += back.stores;
  if (refused) *refused += back.refused;
  return back.ok;
}

// Full cold power-off with fail-safe rollback: if powerOff fails at any stage, automatically unwinds back
// from `r.reached` and records rollbackAttempted/rollbackOk/fallbackToLight.
template <class Io>
__attribute__((noinline)) Report powerOffWithRollback(Io &io, const ColdConfig &cfg, const Snapshot &s)
{
  Report off = powerOff(io, cfg, s);
  if (off.ok || !s.valid) return off;
  if (off.reached == kHosts && off.step[0] == 0) return off;
  if (off.failed && !fullColdAvailable(cfg) && s.depth >= kMdssDepth) return off;
  off.rollbackAttempted = true;
  off.fallbackToLight = true;
  off.rollbackOk = rollbackPowerOn(io, cfg, s, off.reached, &off.stores, &off.refused);
  // When unwinding from kHosts/kPanel/kLink, powerOn() skips dpuOn() so INTF1/2 stay stopped unless restarted here.
  // A failed VBIF halt leaves CTLs untouched. Never rewrite the active
  // route or pulse CTL_START against a domain that did not collapse.
  if (off.rollbackOk && off.reached < kMdssDepth) {
    if (!restartIntfsAfterAbort(io, s.intfEn)) {
      off.rollbackOk = false;
      off.failed = "INTF restart after rollback failed";
    } else if (!verifyCtlFlushLatchedAfterAbort(io, s, kCtlRollbackLatchTimeoutUs, &off.diag)) {
      off.rollbackOk = false;
      off.failed = "CTL did not latch after rollback";
    }
  }
  return off;
}

template <class Io>
void interruptsOn(Io &io, const Snapshot &s)
{
  if (!s.valid || s.depth < kMdssDepth) return;
  io.wr(kMdp + kTopIntr2En, s.intr2En);
  io.wr(kMdp + kTopIntrEn, s.intrEn);
}

}  // namespace cold
}  // namespace pianodpu
