// SPDX-License-Identifier: BSD-2-Clause-Patent
// The process's connection to the GPU driver, over gpu_abi.h.
#pragma once
#include <IOKit/IOKitLib.h>
#include "gpu_abi.h"

namespace kernel {

bool connect(io_service_t accelerator);
const GpuInfo &info();
const GpuPage *page();

// Maps Turnip methods whose legacy selector numbers (1, 3, 4, 18) trigger Seatbelt (with report)
// telemetry in arm64 WebKit.GPU onto silent-allowlisted IOAccelerator/AGXDeviceUserClient
// selectors (10, 14, 15, 21). Older kernels fall back automatically to legacy selectors.
// OpenGL window selectors are frozen at 16u / 17u (never colliding with 10 / 14 / 15 / 21).
constexpr uint32_t wireWindowSelector = 16u;
constexpr uint32_t wireWindowImageSelector = 17u;
constexpr uint32_t wireBindSelector = 21u;

constexpr uint32_t wireSelector(GpuMethod method) {
    switch (method) {
    case GpuMethodBoCreate: return 10;
    case GpuMethodQueueCreate: return 14;
    case GpuMethodEventCreate: return 15;
    case GpuMethodBind: return wireBindSelector;
    default: return uint32_t(method);
    }
}

kern_return_t call(GpuMethod, const void *in, size_t inBytes, void *out, size_t outBytes);
kern_return_t callRaw(uint32_t selector, const void *in, size_t inBytes, void *out, size_t outBytes);

template <class In>
kern_return_t call(GpuMethod method, const In &in) { return call(method, &in, sizeof(in), nullptr, 0); }
template <class In, class Out>
kern_return_t call(GpuMethod method, const In &in, Out *out) { return call(method, &in, sizeof(in), out, sizeof(*out)); }
template <class In, class Out>
kern_return_t callRaw(uint32_t selector, const In &in, Out *out) { return callRaw(selector, &in, sizeof(in), out, sizeof(*out)); }

inline uint64_t slot(uint32_t index) { return __atomic_load_n(&page()->slots[index], __ATOMIC_ACQUIRE); }
inline bool lost() { return __atomic_load_n(&page()->lost, __ATOMIC_ACQUIRE); }

}  // namespace kernel
