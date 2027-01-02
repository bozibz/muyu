// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MUYU_GPU_FRAME_H
#define MUYU_GPU_FRAME_H
#include <stdint.h>

// What the reader of a frame (the display, the video encoder) waits for: the GPU's writes of the frame's surfaces. MuyuGpu's service
// answers callPlatformFunction(kGpuFrameFunction, false, GpuFrame *) (and accepts kGpuFrameFunctionAlias for compatibility) before it
// is read: kIOReturnSuccess, kIOReturnTimeout, kIOReturnUnsupported (when legacy mode is active), or NotReady and NotResponding when
// no GPU writes any more. A kext linked after MuyuGpu may call muyu_gpu_frame_wait / sm8750_gpu_frame_wait directly.
constexpr const char *kGpuFrameFunction = "muyu-gpu-frame";
constexpr const char *kGpuFrameFunctionAlias = "sm8750-gpu-frame";

struct GpuFrame {
  const void *surfaces[2];   // IOSurface objects the caller holds, or null
  uint64_t deadline;         // mach_absolute_time, UINT64_MAX for none
  uint64_t wanted;           // when the reader needs the frame (mach_absolute_time, 0 for no wish): the GPU's clock follows it
  uint64_t period;           // with wanted: a frame that misses it is needed this much later
  uint32_t fence;            // out: the ring's number of the frame's last job, 0 when unknown (the trace)
  uint64_t done;             // out: when that job ended (mach_absolute_time), 0 when unknown
};

extern "C" int muyu_gpu_frame_wait(GpuFrame *);
extern "C" int sm8750_gpu_frame_wait(GpuFrame *);

#endif /* MUYU_GPU_FRAME_H */
