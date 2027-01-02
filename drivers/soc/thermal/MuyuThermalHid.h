// SPDX-License-Identifier: BSD-2-Clause-Patent
// AppleARMPMUTempSensor-compatible IOHIDEventService definitions for MuyuThermal.
#pragma once

#include <MuyuHidSensor.h>

MUYU_HID_SENSOR_SERVICE(MuyuThermalHidService)

namespace muyu_thermal {

// Fed strictly by MuyuThermal's SM8635 TSENS cluster/GPU properties (signed deci-C).
// Per-cluster TSENS index mapping & Mac sensor names: 待对照 muyu 实时 FDT/厂商模块核实.
inline constexpr const char *kHidCpu0Key = "Cpu0DeciC";
inline constexpr const char *kHidCpu1Key = "Cpu1DeciC";
inline constexpr const char *kHidCpu2Key = "Cpu2DeciC";
inline constexpr const char *kHidGpuKey = "GpuMaxDeciC";

inline constexpr muyu_hid::Sensor kThermalHidSensors[] = {
    {"eACC MTR Temp Sensor0", kHidCpu0Key, muyu_hid::kTemperature, 10},
    {"pACC MTR Temp Sensor0", kHidCpu1Key, muyu_hid::kTemperature, 10},
    {"pACC MTR Temp Sensor1", kHidCpu2Key, muyu_hid::kTemperature, 10},
    {"GPU MTR Temp Sensor0", kHidGpuKey, muyu_hid::kTemperature, 10},
};

}  // namespace muyu_thermal
