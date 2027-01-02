// SPDX-License-Identifier: BSD-2-Clause-Patent
// AppleARMPMUPowerSensor-compatible IOHIDEventService definitions for MuyuPower.
#pragma once

#include <MuyuHidSensor.h>
#include <stdint.h>

MUYU_HID_SENSOR_SERVICE(MuyuPowerHidService)

namespace muyupower {

inline constexpr const char *kHidTempKey = "PackTemperatureCentiC";
inline constexpr const char *kHidCurrentKey = "NetChargeCurrentUA";
inline constexpr const char *kHidVoltageKey = "PackVoltageUV";

// Convert raw battmgr current (uA) into macOS net charge current (+ charging, - discharging).
inline constexpr int32_t netChargeCurrentUa(int32_t rawCurrentUa, bool chargePositive)
{
    if (chargePositive) return rawCurrentUa;
    return rawCurrentUa == INT32_MIN ? INT32_MAX : -rawCurrentUa;
}

// Encode a signed 32-bit telemetry value as sign-extended 64-bit two's complement for
// OSNumber(..., 64), matching AppleSmartBattery::InstantAmperage / IOPMPowerSource convention:
//   - 64-bit readers (int64_t(num->unsigned64BitValue()), CFNumber kCFNumberSInt64Type, ioreg -a)
//     recover the exact signed negative value (e.g. -647000 uA) instead of zero-extended 2^32-647000.
//   - 32-bit readers (MuyuHidSensor.h: int32_t(num->unsigned32BitValue())) also recover -647000 uA.
inline constexpr unsigned kHidSignedNumberBits = 64u;

inline constexpr uint64_t encodeSignedHidNumber64(int32_t value)
{
    return static_cast<uint64_t>(static_cast<int64_t>(value));
}

// Current and voltage are battery pack readings; macOS power-rail sensors on page 0xff08
// have no reading on SM8635 battmgr (待对照 muyu 实时 FDT/厂商模块核实).
inline constexpr muyu_hid::Sensor kBatteryHidSensors[] = {
    {"gas gauge battery", kHidTempKey, muyu_hid::kTemperature, 100},
    {"Battery Current", kHidCurrentKey, muyu_hid::kCurrent, 1000000},
    {"Battery Voltage", kHidVoltageKey, muyu_hid::kVoltage, 1000000},
};

}  // namespace muyupower
