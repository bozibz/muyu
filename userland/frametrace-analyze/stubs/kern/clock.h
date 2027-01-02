// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host stub for FrameTrace.h unit testing only.
#pragma once
#include <cstdint>
#include <IOKit/IOLib.h>

typedef struct mach_timebase_info {
    uint32_t numer;
    uint32_t denom;
} mach_timebase_info_data_t;

inline uint64_t mach_absolute_time() {
    return mockTraceEnv().now_ticks++;
}

inline void clock_timebase_info(mach_timebase_info_data_t *tb) {
    tb->numer = mockTraceEnv().numer;
    tb->denom = mockTraceEnv().denom;
}
