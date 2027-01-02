// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 xiaomipad7pro-macos contributors.
//
// Xiaomi Pad 7 Pro (muyu, SM8635 / cliffs) Nanosic WN8030 keyboard cover & Hall
// sensor board constants, extracted directly from live FDT (muyu-live-fdt.dtb).
// Do NOT substitute SM8750 (piano) or SM8550 (sheng) pin/regulator constants.
#ifndef MUYU_KEYBOARD_BOARD_H
#define MUYU_KEYBOARD_BOARD_H

#include <stdint.h>

namespace muyukb {

// ---- QUPv3_0 Serial Engine 3 I2C bus (DT: qupv3_se3_i2c: i2c@a8c000) ----
constexpr uint64_t kQupSe3Base = 0x00a8c000ULL;
constexpr uint64_t kQupSe3Size = 0x00004000ULL;
constexpr uint32_t kQupSe3GicSpi = 0x164u;             // interrupts = <0x00 0x164 0x04> (SPI 356, INTID 388)
constexpr uint32_t kQupSe3GicIntId = kQupSe3GicSpi + 32u;
constexpr uint32_t kQupSe3ClkFreqHz = 1000000u;        // qcom,clk-freq-out = <0xf4240> (1 MHz)
constexpr uint32_t kQupSe3GccClkIndex = 0x47u;         // clocks = <gcc 0x47> (71)

// ---- TLMM (DT: tlmm: pinctrl@f000000, qcom,cliffs-pinctrl) ----
// On SM8635 (cliffs), pinctrl-cliffs.c maps GPIO ctl/io starting at DT_BASE + 0x100000.
constexpr uint64_t kTlmmDtBase = 0x0f000000ULL;
constexpr uint64_t kTlmmBase = 0x0f100000ULL;
constexpr uint64_t kTlmmWindowSize = 0x00200000ULL;
constexpr uint32_t kTlmmStride = 0x1000u;
constexpr uint32_t kTlmmGicSpi = 0xd0u;                // 208

// SE3 I2C pins (DT: mi_qupv3_se3_i2c_pins)
constexpr uint32_t kGpioSda = 12u;                     // qup0_se3_l0, drive-strength 2, bias-disable
constexpr uint32_t kGpioScl = 13u;                     // qup0_se3_l1, drive-strength 2, bias-disable

// Nanosic WN8030 child node (DT: nanosic@4c, compatible = "nanosic,803")
constexpr uint8_t kI2cAddr = 0x4cu;                    // reg = <0x4c>
constexpr uint32_t kGpioIrq = 116u;                    // irq_pin = <tlmm 0x74 0x2001>
constexpr uint32_t kGpioIrqFlags = 0x2001u;            // active-low + rising-edge IRQ flag in DT
constexpr uint32_t kGpioReset = 127u;                  // reset_pin = <tlmm 0x7f 0x00>
constexpr uint32_t kGpioStatus = 128u;                 // status_pin = <tlmm 0x80 0x00>
constexpr uint32_t kGpioSleep = 98u;                   // sleep_pin = <tlmm 0x62 0x00> (bias-pull-down; 1 = awake, 0 = sleep)

// Xiaomi Hall sensors (DT: xiaomi_hall, compatible = "xiaomi-hall")
constexpr uint32_t kGpioLidHall = 99u;                 // lid_hall: hall_pin = <tlmm 0x63 0x01> (active-low)
constexpr uint32_t kGpioTableHall = 100u;              // table_hall: hall_pin = <tlmm 0x64 0x01> (active-low)
constexpr uint16_t kLidHallInputCode = 0x00u;          // EV_SW / SW_LID
constexpr uint16_t kTableHallInputCode = 0x01u;        // EV_SW / SW_TABLET_MODE
constexpr const char *kLidHallSmp2p = "mi_hall_lid";
constexpr const char *kTableHallSmp2p = "mi_hall_table";

// ---- Power rails (DT: vdd-supply = pmxr2230_l22, dvdd-supply = pmxr2230_l23) ----
constexpr const char *kVddRailName = "ldob22";         // pmxr2230_l22
constexpr uint32_t kVddMicrovolts = 3300000u;          // 0x325aa0 uV (3.3 V; init 2.7 V, mode 4)
constexpr uint32_t kVddMillivolts = 3300u;
constexpr const char *kDvddRailName = "ldob23";        // pmxr2230_l23
constexpr uint32_t kDvddMicrovolts = 1800000u;         // 0x1b7740 uV (1.8 V; init 1.65 V, mode 4)
constexpr uint32_t kDvddMillivolts = 1800u;

// ---- Shared infrastructure (DT) ----
constexpr uint64_t kCmdDbPhys = 0x81c60000ULL;         // aop_cmd_db_region@81c60000
constexpr uint64_t kCmdDbSize = 0x00020000ULL;
constexpr uint64_t kAppsRscBase = 0x17a00000ULL;       // apps_rsc: rsc@17a00000
constexpr uint64_t kAppsRscDrv2Base = 0x17a20000ULL;   // drv-2
constexpr uint32_t kAppsRscTcsOffset = 0xd00u;

// ---- Touchpad geometry & gesture thresholds (DT: nanosic@4c) ----
constexpr uint16_t kTouchpadMaxX = 3199u;              // 0x0c7f (edge right max)
constexpr uint16_t kTouchpadMaxY = 2135u;              // 0x0857 (edge bottom max)
constexpr uint16_t kEdgeLeftMin = 0u;
constexpr uint16_t kEdgeLeftMax = 320u;                // 0x140
constexpr uint16_t kEdgeRightMin = 2879u;              // 0xb3f
constexpr uint16_t kEdgeRightMax = 3199u;              // 0xc7f
constexpr uint16_t kEdgeTopMin = 0u;
constexpr uint16_t kEdgeTopMax = 427u;                 // 0x1ab
constexpr uint16_t kEdgeBottomMin = 1708u;             // 0x6ac
constexpr uint16_t kEdgeBottomMax = 2135u;             // 0x857
constexpr uint32_t kShieldFrameCountLimit = 140u;      // 0x8c
constexpr uint32_t kOneSwipeDisLimit = 40000u;         // 0x9c40
constexpr uint32_t kTwoSwipeDisLimit = 2500u;          // 0x9c4
constexpr uint32_t kTwoPinchDisLimit = 2500u;          // 0x9c4
constexpr uint32_t kThreeSwipeDisLimit = 10000u;       // 0x2710
constexpr uint32_t kTwoFingerGestureDis = 925444u;     // 0xe1f04

// TLMM register helpers (relative to kTlmmBase).
constexpr uint32_t tlmmCtlOffset(uint32_t gpio) { return gpio * kTlmmStride; }
constexpr uint32_t tlmmIoOffset(uint32_t gpio) { return gpio * kTlmmStride + 4u; }
constexpr uint32_t tlmmIntrCfgOffset(uint32_t gpio) { return gpio * kTlmmStride + 8u; }
constexpr uint32_t tlmmIntrStatusOffset(uint32_t gpio) { return gpio * kTlmmStride + 12u; }

constexpr uint32_t kTlmmOeBit = (1u << 9);
constexpr uint32_t kTlmmIoInBit = (1u << 0);
constexpr uint32_t kTlmmIoOutBit = (1u << 1);
constexpr uint32_t kTlmmPullMask = 0x3u;
constexpr uint32_t kTlmmPullDown = 0x1u;
constexpr uint32_t kTlmmPullUp = 0x3u;

// Live Android nanodev GPIO98 sleep_pin polarity: HIGH (1) = awake, LOW (0) = sleep
// (matching DT bias-pull-down default).
constexpr uint32_t sleepPinIoOut(bool assertSleep) {
  return assertSleep ? 0u : kTlmmIoOutBit;
}

}  // namespace muyukb

#endif  // MUYU_KEYBOARD_BOARD_H
