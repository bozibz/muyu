// SPDX-License-Identifier: BSD-2-Clause-Patent
// A GPU driver of gpu_abi.h within the test's process. Its GPU runs nothing: jobs are kept as submitted, and finish when the test says so.
#pragma once
#include <map>
#include <vector>
#include "../../../drivers/soc/gpu/gpu_abi.h"

namespace fake {

struct Bo {
    uint64_t handle, iova, bytes, object;
    char *memory;                                      // what the GPU sees; freed memory is filled with 0xdd. Null if GpuBoSparse
    uint32_t source, flags, state;
    bool closed;
    uint64_t lastJob;                                  // submitted before it was closed
    std::map<uint32_t, const char *> bound;            // the pages of a GpuBoSparse that have memory
};

struct Job {
    uint64_t queue, value;
    std::vector<GpuIb> ibs;
    std::vector<GpuSurfaceUse> surfaces;
    std::vector<GpuPoint> waits, signals;
    GpuBind bind;                                      // and its ranges, of a job that binds
    std::vector<GpuBindRange> ranges;
    bool done;
};

extern GpuPage page;
extern std::vector<Job> jobs;
extern unsigned calls[GpuMethodCount];
extern uint64_t budget;                                // bytes; BoCreate fails beyond it
extern bool refuseSubmit;
extern bool muyu;

void finishAtOnce(bool);                               // whether a job is done as it is submitted; true at first
void finish(size_t count);                             // the oldest unfinished jobs
void fault(size_t count);                              // the same, as skipped
void loseGpu();

const Bo *find(uint64_t iova);                         // the memory there, unless it is gone
const Bo *byHandle(uint64_t handle);
size_t live();                                         // Bos that still take memory
uint64_t liveBytes();

}  // namespace fake
