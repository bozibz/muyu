// SPDX-License-Identifier: MIT
// Minimal host-test stub for <kern/clock.h>.
#pragma once
#include <stdint.h>

extern "C" uint64_t mach_absolute_time(void);
extern "C" void nanoseconds_to_absolutetime(uint64_t nanoseconds, uint64_t *result);
