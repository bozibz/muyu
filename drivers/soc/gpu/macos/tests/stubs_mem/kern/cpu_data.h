// SPDX-License-Identifier: MIT
// Minimal host-test stub for <kern/cpu_data.h>.
#pragma once
#include <mach/boolean.h>
#include <mach/vm_types.h>
#include <stdint.h>

extern "C" void disable_preemption(void);
extern "C" void enable_preemption(void);
