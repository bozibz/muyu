// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared frame-deadline telemetry snapshot passed from MuyuThermal (Idea #1 work_interval_notify)
// to MuyuGpu (gpu-frame-dcvs) via IOService::callPlatformFunction("muyu-thermal-deadline-snapshot").
// Zero IOKit dependencies so host unit tests and both kexts share the exact ABI.
#pragma once

#include <stdint.h>

struct MuyuFrameDeadlineSnapshot {
    uint32_t version = 1u;
    uint32_t valid = 0u;           // non-zero when an active deadline window is present
    uint64_t notifyTotal = 0u;     // total work_interval_notify events observed across domains
    uint64_t lateTotal = 0u;       // total late finishes
    uint64_t overrunTotal = 0u;    // total overruns
    uint64_t wiRemainingNs = 0u;   // remaining ns to earliest active deadline (0 if expired/overrun)
    uint64_t wiWorkEstNs = 0u;     // EWMA estimated work duration (ns) for the active interval
    uint32_t wiRefKhz = 0u;        // CPU frequency at which wiWorkEstNs was sampled
    uint32_t activeDomain = 0u;    // domain index (0..2) owning the earliest active deadline
};
static_assert(sizeof(MuyuFrameDeadlineSnapshot) == 56, "MuyuFrameDeadlineSnapshot ABI");
