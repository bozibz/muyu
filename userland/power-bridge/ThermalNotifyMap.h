// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room mapping between MuyuThermal's IORegistry "thermal-state" (0..3)
// property and macOS OSThermalPressureLevel values broadcast via notify(3)
// on "com.apple.system.thermalpressurelevel".
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MUYU_THERMAL_SERVICE_CLASS "MuyuThermal"
#define MUYU_THERMAL_STATE_PROP "thermal-state"
#define MUYU_THERMAL_NOTIFY_NAME "com.apple.system.thermalpressurelevel"

// Matches OSThermalPressureLevel in <libkern/OSThermalNotification.h> on macOS:
// Foundation maps 1 (Moderate) / 2 (Heavy) -> Fair, 3 (Trapping) -> Serious,
// 4 (Sleeping) -> Critical so Spotlight/Safari/Photos/Metal back off under heat.
enum {
    MUYU_OSX_THERMAL_PRESSURE_NOMINAL = 0,
    MUYU_OSX_THERMAL_PRESSURE_MODERATE = 1,
    MUYU_OSX_THERMAL_PRESSURE_HEAVY = 2,
    MUYU_OSX_THERMAL_PRESSURE_TRAPPING = 3,
    MUYU_OSX_THERMAL_PRESSURE_SLEEPING = 4,
};

// Sentinel for missing, unreadable, or negative thermal-state values.
#define MUYU_THERMAL_PRESSURE_UNKNOWN UINT64_MAX

static inline uint64_t muyu_thermal_pressure_from_state(int64_t state) {
    if (state < 0) {
        return MUYU_THERMAL_PRESSURE_UNKNOWN;
    }
    if (state == 0) {
        return MUYU_OSX_THERMAL_PRESSURE_NOMINAL;
    }
    if (state == 1) {
        return MUYU_OSX_THERMAL_PRESSURE_MODERATE;
    }
    if (state == 2) {
        return MUYU_OSX_THERMAL_PRESSURE_TRAPPING;
    }
    return MUYU_OSX_THERMAL_PRESSURE_SLEEPING;
}

// Post strictly on valid transitions; unknown leaves the last posted level untouched.
static inline int muyu_thermal_pressure_should_post(uint64_t last, uint64_t next) {
    return next != MUYU_THERMAL_PRESSURE_UNKNOWN && next != last;
}

#ifdef __cplusplus
}
#endif
