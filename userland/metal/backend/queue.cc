// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <algorithm>
#include <cstdlib>
#include <shared_mutex>
#include "device.h"
#include "tu_cmd_buffer.h"

namespace adreno {

struct Event {
    uint64_t handle;
    uint32_t slot;
};

Queue *makeQueue(Device *d) { return state(d).jobs.open(state(d).tu); }
void freeQueue(Device *d, Queue *queue) { state(d).jobs.close(queue); }

static Event *event(const GpuEventCreate &request) {
    GpuEventCreated made;
    if (kernel::call(GpuMethodEventCreate, request, &made) != KERN_SUCCESS)
        return nullptr;
    return new Event{made.handle, made.value_slot};
}

Event *makeEvent(Device *, uint64_t value) { return event({.initial = value}); }
Event *openEvent(Device *, mach_port_t port) { return event({.port = port}); }

mach_port_t exportEvent(Device *, Event *event) {
    GpuPort port;
    return kernel::call(GpuMethodEventExport, GpuHandle{event->handle}, &port) == KERN_SUCCESS ? port.name : MACH_PORT_NULL;
}

uint64_t value(const Event *event) { return kernel::slot(event->slot); }
void signal(Device *, Event *event, uint64_t value) { kernel::call(GpuMethodEventSignal, GpuPoint{event->handle, value}); }

void freeEvent(Device *, Event *event) {
    kernel::call(GpuMethodClose, GpuHandle{event->handle});
    delete event;
}

// The heap may have moved since the commands, or some of the commands they execute, were recorded.
static void moveToHeap(tu_cmd_buffer *cmd, uint64_t address) {
    util_dynarray_foreach (&cmd->set0_base_points, uint32_t *, base) {
        (*base)[0] = uint32_t(address) | BINDLESS_DESCRIPTOR_64B;
        (*base)[1] = address >> 32;
    }
}

static constexpr size_t kStackSurfaces = 16;
static constexpr size_t kStackEvents = 8;
static constexpr size_t kStackCommands = 16;

static std::span<const GpuPoint> packPoints(std::span<const EventPoint> events, std::span<const GpuPoint> extra,
                                            GpuPoint *stack, std::vector<GpuPoint> &heap) {
    const size_t total = events.size() + extra.size();
    if (total <= kStackEvents) {
        for (size_t i = 0; i < events.size(); i++)
            stack[i] = {events[i].event->handle, events[i].value};
        for (size_t i = 0; i < extra.size(); i++)
            stack[events.size() + i] = extra[i];
        return {stack, total};
    }
    heap.reserve(total);
    for (const EventPoint &point : events)
        heap.push_back({point.event->handle, point.value});
    heap.insert(heap.end(), extra.begin(), extra.end());
    return heap;
}

void setUploadQueue(Device *d, Queue *uploadQueue) {
    auto &f = state(d).uploadFence;
    std::lock_guard lock(f.mutex);
    f.uploadQueue.store(uploadQueue, std::memory_order_release);
}

void setPendingUpload(Device *d, const Queue *uploadQueue, EventPoint point) {
    auto &f = state(d).uploadFence;
    std::lock_guard lock(f.mutex);
    f.uploadQueue.store(uploadQueue, std::memory_order_release);
    f.queue = uploadQueue;
    f.event = point.event;
    f.value = point.value;
    f.active.store(uploadQueue && point.event && point.value, std::memory_order_release);
}

void clearPendingUpload(Device *d, const Queue *uploadQueue) {
    auto &f = state(d).uploadFence;
    std::lock_guard lock(f.mutex);
    if (f.uploadQueue.load(std::memory_order_relaxed) == uploadQueue)
        f.uploadQueue.store(nullptr, std::memory_order_release);
    if (f.queue == uploadQueue) {
        f.queue = nullptr;
        f.event = nullptr;
        f.value = 0;
        f.active.store(false, std::memory_order_release);
    }
}

uint64_t submit(Device *d, Queue *queue, std::span<const VkCommandBuffer> commands, std::span<const SurfaceUse> surfaces,
                std::span<const EventPoint> waits, std::span<const EventPoint> signals) {
    GpuSurfaceUse stackUses[kStackSurfaces];
    std::vector<GpuSurfaceUse> heapUses;
    std::span<const GpuSurfaceUse> uses;
    if (surfaces.size() <= kStackSurfaces) {
        for (size_t i = 0; i < surfaces.size(); i++)
            stackUses[i] = {.bo = tu_darwin_handle(tu_device_memory_from_handle(surfaces[i].surface)->bo),
                            .access = uint32_t(surfaces[i].written ? GpuSurfaceRead | GpuSurfaceWrite : GpuSurfaceRead)};
        uses = {stackUses, surfaces.size()};
    } else {
        heapUses.reserve(surfaces.size());
        for (const SurfaceUse &use : surfaces)
            heapUses.push_back({.bo = tu_darwin_handle(tu_device_memory_from_handle(use.surface)->bo),
                                .access = uint32_t(use.written ? GpuSurfaceRead | GpuSurfaceWrite : GpuSurfaceRead)});
        uses = heapUses;
    }

    std::vector<GpuPoint> extraWaits;
    std::vector<Queue *> pinnedQueues;
    const Queue *uploadQueue = state(d).uploadFence.uploadQueue.load(std::memory_order_acquire);
    if (uploadQueue && queue == uploadQueue) {
        // Order async texture uploads after any prior in-flight work on other queues (pure GPU wait, no CPU stall).
        // Pinned queue handles stay valid across driver_submit() so concurrent close()/done() cannot free them early.
        state(d).jobs.pinUnfinished(queue, extraWaits, pinnedQueues);
    } else if (state(d).uploadFence.active.load(std::memory_order_acquire)) {
        auto &f = state(d).uploadFence;
        std::lock_guard lock(f.mutex);
        if (f.queue && f.queue != queue && f.event) {
            if (kernel::lost() || value(f.event) >= f.value) {
                f.active.store(false, std::memory_order_release);
            } else {
                extraWaits.push_back({f.event->handle, f.value});
            }
        }
    }

    GpuPoint stackWaits[kStackEvents], stackSignals[kStackEvents];
    std::vector<GpuPoint> heapWaits, heapSignals;
    const std::span<const GpuPoint> waited = packPoints(waits, extraWaits, stackWaits, heapWaits);
    const std::span<const GpuPoint> signalled = packPoints(signals, {}, stackSignals, heapSignals);

    vk_command_buffer *stackBuffers[kStackCommands];
    std::vector<vk_command_buffer *> heapBuffers;
    vk_command_buffer **bufferPtr = stackBuffers;
    if (commands.size() <= kStackCommands) {
        for (size_t i = 0; i < commands.size(); i++)
            stackBuffers[i] = vk_command_buffer_from_handle(commands[i]);
    } else {
        heapBuffers.reserve(commands.size());
        for (VkCommandBuffer handle : commands)
            heapBuffers.push_back(vk_command_buffer_from_handle(handle));
        bufferPtr = heapBuffers.data();
    }
    vk_queue_submit job = {.command_buffer_count = uint32_t(commands.size()), .command_buffers = bufferPtr};

    bool accepted = false;
    uint64_t submittedValue = 0;
    {
        // Shared lock allows concurrent submissions on distinct queues to run moveToHeap() in parallel while
        // preventing heap.cc grow() (unique_lock) from freeing the old heap BO until driver_submit() finishes.
        std::shared_lock lock(state(d).submitting);
        for (VkCommandBuffer handle : commands)
            moveToHeap(tu_cmd_buffer_from_handle(handle), heapAddress(d));
        queue->surfaces = uses;
        queue->waits = waited;
        queue->signals = signalled;
        queue->value = 0;
        accepted = queue->tu.vk.driver_submit(&queue->tu.vk, &job) == VK_SUCCESS;
        submittedValue = queue->value;
        if (submittedValue)                            // the first jobs of a refused submission may be running
            state(d).jobs.add(queue, submittedValue);
    }
    state(d).jobs.unpin(pinnedQueues);
    return accepted ? submittedValue : 0;
}

uint64_t completed(const Queue *queue) { return kernel::slot(queue->kernel.value_slot); }
uint64_t newestFault(const Queue *queue) { return kernel::slot(queue->kernel.fault_slot); }

static bool wait(GpuPoint point, uint32_t slot, uint64_t deadline) {
    // Base spin is 20 us (480 ticks at 24 MHz). Only during back-to-back short synchronous bursts
    // (previous wait < 500 us and gap < 5 ms), adaptively extend the bounded spin up to 250 us
    // (6000 ticks) so short blits avoid the ~65 us GpuMethodWait/thread_call wake penalty without
    // increasing idle/UI/long-compute CPU usage. (Retirement thread uses waitAny/sleepUntil directly
    // in kernel with queue alarm, never spinning here.)
    constexpr uint64_t kTicksPerUs = 24;               // 24 MHz CNTFRQ on SM8635
    constexpr uint64_t kBaseSpinTicks = 480;           // 20 us
    constexpr uint64_t kMaxSpinTicks = 6000;           // 250 us (safe default for bursty short blits)
    constexpr uint64_t kShortWaitCapTicks = 12000;     // 500 us
    constexpr uint64_t kBurstGapTicks = 120000;        // 5 ms
    static const uint64_t maxSpinTicks = [] {
        const char *env = std::getenv("TURNIP_METAL_MAX_SPIN_US");
        if (!env || !*env) return kMaxSpinTicks;
        char *end = nullptr;
        const unsigned long long us = std::strtoull(env, &end, 10);
        if (end == env || *end != '\0') return kMaxSpinTicks;
        return std::min<uint64_t>(us, 1000ull) * kTicksPerUs;
    }();
    const uint64_t baseSpinTicks = std::min(kBaseSpinTicks, maxSpinTicks);
    thread_local uint64_t tlLastDone = 0;
    thread_local uint64_t tlLastWaitTicks = 0;

    const uint64_t start = mach_absolute_time();
    uint64_t spinTicks = baseSpinTicks;
    if (tlLastDone && start >= tlLastDone && (start - tlLastDone) <= kBurstGapTicks &&
        tlLastWaitTicks > 0 && tlLastWaitTicks <= kShortWaitCapTicks) {
        spinTicks = std::min(maxSpinTicks, std::max(baseSpinTicks, tlLastWaitTicks + 960));
    }
    const uint64_t spin = std::min(deadline, start + spinTicks);
    do {
        if (kernel::slot(slot) >= point.value) {
            const uint64_t now = mach_absolute_time();
            tlLastWaitTicks = now - start;
            tlLastDone = now;
            return true;
        }
    } while (mach_absolute_time() < spin && !kernel::lost());

    struct { GpuWait wait; GpuPoint point; } request = {{.deadline = deadline, .count = 1}, point};
    // A signal to the thread ends the call early.
    while (kernel::call(GpuMethodWait, request) == kIOReturnTimeout && mach_absolute_time() < deadline) {}
    const bool reached = kernel::slot(slot) >= point.value;
    const uint64_t now = mach_absolute_time();
    tlLastWaitTicks = now - start;
    tlLastDone = now;
    return reached;
}

bool wait(Device *, const Queue *queue, uint64_t value, uint64_t deadline) {
    return wait({queue->kernel.handle, value}, queue->kernel.value_slot, deadline);
}

bool wait(Device *, const Event *event, uint64_t value, uint64_t deadline) { return wait({event->handle, value}, event->slot, deadline); }

struct AnyOf { GpuWait wait; GpuPoint points[mostWaitPoints]; };
static_assert(sizeof(AnyOf) <= GpuMaxInput && sizeof(AnyOf) + sizeof(GpuPoint) > GpuMaxInput);

static bool sleepUntil(AnyOf &any, size_t count) {
    any.wait = {.deadline = UINT64_MAX, .count = uint32_t(count), .flags = GpuWaitAny};
    kern_return_t result;
    do {                                               // a signal to the thread ends the call early
        result = kernel::call(GpuMethodWait, &any, sizeof any.wait + count * sizeof(GpuPoint), nullptr, 0);
    } while (result == kIOReturnTimeout);
    return result == KERN_SUCCESS;
}

bool waitAny(Device *, std::span<const EventPoint> events) {
    AnyOf any;
    assert(events.size() <= mostWaitPoints);
    std::ranges::transform(events, any.points, [](const EventPoint &one) { return GpuPoint{one.event->handle, one.value}; });
    return sleepUntil(any, events.size());
}

bool waitAny(Device *, const Queue *queue, uint64_t value, const EventPoint &event) {
    AnyOf any;
    any.points[0] = {queue->kernel.handle, value};
    any.points[1] = {event.event->handle, event.value};
    return sleepUntil(any, 2);
}

}  // namespace adreno
