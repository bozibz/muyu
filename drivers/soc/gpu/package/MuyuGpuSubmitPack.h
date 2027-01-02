// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++20 evaluation & boundary classifier for gpu-submit-pack (logical CB batching).
// Reference mechanism: submit coalescing / batching while preserving logical CB semantics (no GPL code copied).
// Zero IOKit dependencies so ASan/UBSan host tests exercise the exact logic.
#pragma once

#include <stdint.h>

namespace muyu_gpu_submit_pack {

enum class SubmitPackBoundary : uint8_t {
    Packable = 0,       // eligible to coalesce with previous submit on same queue
    QueueChange = 1,    // different queue ID
    WaitFence = 2,      // explicit wait_fence barrier before submit
    Readback = 3,       // CPU-visible readback requires immediate flush
    Present = 4,        // display present boundary
    ExplicitFlush = 5,  // caller requested flush / waitUntilSubmitted
    Capacity = 6,       // exceeding maxBuffers (128 IBs) per physical submit
    Error = 7,          // error / recovery state
    Count = 8,
};

struct SubmitPackInput {
    uint64_t queue = 0u;
    uint64_t prevQueue = 0u;
    uint32_t bufferCount = 0u;
    uint32_t packedBuffers = 0u;
    uint32_t waitFence = 0u;
    bool hasPrev = false;
    bool hasReadback = false;
    bool isPresent = false;
    bool explicitFlush = false;
    bool hasError = false;
    uint32_t maxBuffers = 128u;
};

inline SubmitPackBoundary classifySubmitPack(const SubmitPackInput &in)
{
    if (in.hasError) return SubmitPackBoundary::Error;
    if (in.explicitFlush) return SubmitPackBoundary::ExplicitFlush;
    if (in.hasReadback) return SubmitPackBoundary::Readback;
    if (in.isPresent) return SubmitPackBoundary::Present;
    if (in.waitFence != 0u) return SubmitPackBoundary::WaitFence;
    if (!in.hasPrev || in.queue != in.prevQueue) return SubmitPackBoundary::QueueChange;
    const uint32_t cap = in.maxBuffers ? in.maxBuffers : 128u;
    if (in.bufferCount == 0u || in.packedBuffers >= cap || in.bufferCount > cap - in.packedBuffers)
        return SubmitPackBoundary::Capacity;
    return SubmitPackBoundary::Packable;
}

struct SubmitPackTracker {
    uint64_t logicalSubmits = 0u;
    uint64_t physicalSubmits = 0u;
    uint64_t packableCount = 0u;
    uint64_t boundaryCounts[uint8_t(SubmitPackBoundary::Count)]{};
    uint64_t lastQueue = 0u;
    uint32_t currentPackBuffers = 0u;
    bool hasPrev = false;

    void reset()
    {
        *this = SubmitPackTracker{};
    }

    SubmitPackBoundary observe(uint64_t queue, uint32_t bufferCount, uint32_t waitFence,
                               bool hasReadback = false, bool isPresent = false,
                               bool explicitFlush = false, bool hasError = false,
                               uint32_t maxBuffers = 128u)
    {
        const SubmitPackBoundary b = classifySubmitPack(SubmitPackInput{
            queue, lastQueue, bufferCount, currentPackBuffers, waitFence,
            hasPrev, hasReadback, isPresent, explicitFlush, hasError, maxBuffers,
        });
        __atomic_fetch_add(&logicalSubmits, 1ull, __ATOMIC_RELAXED);
        __atomic_fetch_add(&boundaryCounts[uint8_t(b)], 1ull, __ATOMIC_RELAXED);
        if (b == SubmitPackBoundary::Packable) {
            __atomic_fetch_add(&packableCount, 1ull, __ATOMIC_RELAXED);
            currentPackBuffers += bufferCount;
            lastQueue = queue;
            hasPrev = true;
        } else {
            __atomic_fetch_add(&physicalSubmits, 1ull, __ATOMIC_RELAXED);
            const bool closesPack = (b == SubmitPackBoundary::Error ||
                                     b == SubmitPackBoundary::ExplicitFlush ||
                                     b == SubmitPackBoundary::Readback ||
                                     b == SubmitPackBoundary::Present);
            if (closesPack) {
                hasPrev = false;
                currentPackBuffers = 0u;
            } else {
                hasPrev = true;
                lastQueue = queue;
                currentPackBuffers = bufferCount;
            }
        }
        return b;
    }

    uint32_t reductionPermille() const
    {
        const uint64_t logical = __atomic_load_n(&logicalSubmits, __ATOMIC_RELAXED);
        const uint64_t physical = __atomic_load_n(&physicalSubmits, __ATOMIC_RELAXED);
        if (!logical || physical >= logical) return 0u;
        return uint32_t(((logical - physical) * 1000ull) / logical);
    }
};

} // namespace muyu_gpu_submit_pack
