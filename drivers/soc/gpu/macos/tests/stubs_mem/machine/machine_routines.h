// SPDX-License-Identifier: MIT
// Minimal host-test stub for <machine/machine_routines.h>.
#pragma once
#include <mach/boolean.h>

extern "C" boolean_t ml_get_interrupts_enabled(void);
extern "C" boolean_t ml_at_interrupt_context(void);
