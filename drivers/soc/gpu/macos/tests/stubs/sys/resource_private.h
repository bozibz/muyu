// SPDX-License-Identifier: MIT
// Minimal host-test stub for <sys/resource_private.h>.
#pragma once

#define PRIO_DARWIN_GPU_ALLOW 1
#define PRIO_DARWIN_GPU_DENY 2
#define PRIO_DARWIN_GPU_BACKGROUND 3
#define PRIO_DARWIN_GPU_UTILITY 4

extern "C" int task_get_gpu_role(void *task);
