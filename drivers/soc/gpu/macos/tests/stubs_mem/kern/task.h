// SPDX-License-Identifier: MIT
// Minimal host-test stub for XNU <kern/task.h> (kernel task_t is opaque pointer, unlike userspace mach_port_t).
#pragma once
#include <IOKit/IOTypes.h>

typedef void *muyu_kern_task_t;
#define task_t muyu_kern_task_t
extern "C" task_t kernel_task;
static inline void *current_task(void) { return nullptr; }
