// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifdef TURNIP_METAL_JOBS_HOST_TEST
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <limits>
#include <mutex>
#include <span>
#include <vector>
#else
#include <algorithm>
#include <limits>
#include "device.h"
#endif

namespace adreno {

void Jobs::reapQueueLocked(Queue *queue, bool lost) {
    if (queue->pending.empty())
        return;
    const uint64_t doneValue = lost ? UINT64_MAX : completed(queue);
    while (!queue->pending.empty() && (lost || doneValue >= queue->pending.front().value))
        queue->pending.pop_front();
}

bool Jobs::done(uint64_t job) {
    std::lock_guard lock(mutex);
    const bool lost = kernel::lost();
    uint64_t minUnfinished = std::numeric_limits<uint64_t>::max();
    size_t i = 0;
    while (i < queues.size()) {
        Queue *queue = queues[i];
        reapQueueLocked(queue, lost);
        if (queue->pending.empty() && queue->closed && !queue->pinned) {
            queues[i] = queues.back();
            queues.pop_back();
            drop(queue);
            continue;
        }
        if (!queue->pending.empty())
            minUnfinished = std::min(minUnfinished, queue->pending.front().seq);
        i++;
    }
    if (minUnfinished == std::numeric_limits<uint64_t>::max())
        return job <= newest();
    // Exact equivalent of "every job with seq <= job has completed on its queue", without global FIFO head-of-line blocking.
    return job < minUnfinished;
}

void Jobs::add(Queue *queue, uint64_t value) {
    std::lock_guard lock(mutex);
    const uint64_t seq = added.load(std::memory_order_relaxed) + 1;
    queue->pending.push_back({seq, value});
    added.store(seq, std::memory_order_release);
}

#ifndef TURNIP_METAL_JOBS_HOST_TEST
void Jobs::pinUnfinished(Queue *exclude, std::vector<GpuPoint> &waits, std::vector<Queue *> &pinned) {
    std::lock_guard lock(mutex);
    const bool lost = kernel::lost();
    if (lost)
        return;
    size_t i = 0;
    while (i < queues.size()) {
        Queue *queue = queues[i];
        reapQueueLocked(queue, false);
        if (queue->pending.empty() && queue->closed && !queue->pinned) {
            queues[i] = queues.back();
            queues.pop_back();
            drop(queue);
            continue;
        }
        if (queue != exclude && !queue->pending.empty()) {
            queue->pinned++;
            pinned.push_back(queue);
            waits.push_back({queue->kernel.handle, queue->pending.back().value});
        }
        i++;
    }
}

void Jobs::unpin(std::span<Queue *> pinned) {
    if (pinned.empty())
        return;
    std::lock_guard lock(mutex);
    const bool lost = kernel::lost();
    for (Queue *queue : pinned) {
        if (!--queue->pinned) {
            reapQueueLocked(queue, lost);
            if (queue->pending.empty() && queue->closed) {
                std::erase(queues, queue);
                drop(queue);
            }
        }
    }
}
#endif

#ifndef TURNIP_METAL_JOBS_HOST_TEST
Queue *Jobs::open(tu_device *device) {
    auto *queue = new Queue{};
    if (kernel::call(GpuMethodQueueCreate, nullptr, 0, &queue->kernel, sizeof(queue->kernel)) != KERN_SUCCESS) {
        delete queue;
        return nullptr;
    }
    const VkDeviceQueueCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1};
    std::lock_guard lock(mutex);
    if (tu_queue_init(device, &queue->tu, TU_QUEUE_GFX, VK_QUEUE_GLOBAL_PRIORITY_MEDIUM, 0, &info, nullptr) != VK_SUCCESS) {
        kernel::call(GpuMethodClose, GpuHandle{queue->kernel.handle});
        delete queue;
        return nullptr;
    }
    queues.push_back(queue);
    return queue;
}
#endif

void Jobs::close(Queue *queue) {
    std::lock_guard lock(mutex);
    queue->closed = true;
    reapQueueLocked(queue, kernel::lost());
    if (queue->pending.empty() && !queue->pinned) {
        std::erase(queues, queue);
        drop(queue);
    }
}

#ifndef TURNIP_METAL_JOBS_HOST_TEST
void Jobs::drop(Queue *queue) {
    tu_queue_finish(&queue->tu);
    kernel::call(GpuMethodClose, GpuHandle{queue->kernel.handle});
    delete queue;
}
#endif

}  // namespace adreno
