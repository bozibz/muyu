// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared default-off GPU frame timeline ring (machdep.erhai_trace_gpu{_on}, 32768 slots = 768 KiB).
// Under non-KERNEL host unit tests, all macros compile cleanly to no-ops with zero extra stub dependencies.
#pragma once
#include <stdint.h>

// GPU trace kind 12 (within FrameTrace.h free GPU slots 12..15): Turnip frame-deadline sample.
// a: ran MHz, b: work duration us, c: budget duration us.
enum : uint32_t {
    kMuyuTraceGpuFrame = 12u,
};

#if defined(KERNEL) && defined(__cplusplus)
#include "FrameTrace.h"
extern ErhaiTraceRing gMuyuGpuTrace;
#define MUYU_GPU_TRACE(kind, a, b, c) ERHAI_TRACE(&gMuyuGpuTrace, (kind), (a), (b), (c))
#define MUYU_GPU_TRACE_ON() erhaiTraceOn(&gMuyuGpuTrace)
#else
#define MUYU_GPU_TRACE(kind, a, b, c) ((void)0)
#define MUYU_GPU_TRACE_ON() (false)
#endif
