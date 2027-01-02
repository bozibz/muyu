// SPDX-License-Identifier: BSD-2-Clause-Patent
// Turnip's kernel backend over gpu_abi.h: what the rest of the backend asks it for beyond Turnip's own interface.
#pragma once
#include <span>
#include "kernel.h"
#include "tu_queue.h"

// A queue whose Turnip half is a member, so that Turnip's submission path finds the rest of the job here.
struct tu_darwin_queue {
    struct tu_queue tu;
    GpuQueueCreated kernel;

    // What tu.vk.driver_submit is to submit with the command buffers, and the value of the last job it did.
    std::span<const GpuSurfaceUse> surfaces;
    std::span<const GpuPoint> waits, signals;
    uint64_t value;
};

kern_return_t tu_darwin_create(struct tu_device *, const GpuBoCreate &, struct tu_bo **);
uint64_t tu_darwin_handle(const struct tu_bo *);
