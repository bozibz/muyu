// SPDX-License-Identifier: BSD-2-Clause-Patent
// The backend's parts and how they hang together. Locks are taken in the order they appear here.
#pragma once
#include <atomic>
#include <deque>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include "adreno.h"
#include "bo_cache.h"
#include "cmd_pool.h"
#include "tu_buffer.h"
#include "tu_device.h"
#include "tu_knl_darwin.h"
#include "util/vma.h"

namespace adreno {

struct Queue : tu_darwin_queue {
    struct PendingJob { uint64_t seq, value; };
    std::deque<PendingJob> pending;                    // of its jobs in Jobs, oldest first (strictly monotonic)
    unsigned pinned = 0;                               // temporarily referenced as a cross-queue wait target during submit()
    bool closed = false;
};

// The jobs the GPU has not finished, tracked per queue so a slow queue never blocks reclamation of faster queues' watermarks or closed queues.
// The kernel keeps whole allocations until the jobs that use them are done; this tells when a part of one, a range of a shared block or a
// slot of the heap, can be used again.
class Jobs {
public:
    uint64_t newest() const { return added.load(std::memory_order_acquire); }
    bool done(uint64_t job);
    void add(Queue *, uint64_t value);
    // Pins all other open queues with unfinished jobs so their kernel handles stay valid across driver_submit().
    void pinUnfinished(Queue *exclude, std::vector<GpuPoint> &waits, std::vector<Queue *> &pinned);
    void unpin(std::span<Queue *> pinned);

    Queue *open(tu_device *);
    void close(Queue *);                               // for good once its last job is done

private:
    static void reapQueueLocked(Queue *, bool lost);
    static void drop(Queue *);

    std::mutex mutex;                                  // also guards Turnip's list of queues
    std::vector<Queue *> queues;                       // all open queues
    std::atomic<uint64_t> added = 0;
};

// Memory cut into ranges, for requests too small to have their own.
struct Block {
    Allocation whole;
    bool cached;
    util_vma_heap ranges;                              // of GPU addresses
};

struct Pool {
    std::mutex mutex;
    std::vector<Block *> blocks;
    struct Range { uint64_t job; Block *block; uint64_t address, bytes; };
    std::deque<Range> freed;                           // and maybe still in use by the GPU
};

struct SamplerHash { size_t operator()(const shader::SamplerState &) const; };

struct Heap {
    std::mutex mutex;
    Allocation memory{};
    std::vector<uint8_t> shadow;                       // CPU-cached mirror of Storage::Shared heap so copyDescriptors never reads WC memory
    std::atomic<uint64_t> address = 0;                 // changes only while State::submitting is held
    uint32_t capacity = 0, touched = 0;                // slots
    std::vector<uint32_t> free[2 + maxLevels];         // by how many slots there are in a row
    std::vector<uint8_t> counts;                       // which is kept at the first of them: zero for a pool
    std::unordered_map<uint32_t, uint32_t> pools;      // how many slots that has
    std::multimap<uint32_t, uint32_t> freePools;       // how many, and the first
    std::deque<std::pair<uint64_t, uint32_t>> freed;   // job, slot
    struct Sampler { uint32_t slot, uses; };
    std::unordered_map<shader::SamplerState, Sampler, SamplerHash> samplers;
    std::unordered_map<uint32_t, shader::SamplerState> samplerAt;
};

struct State : Device {
    tu_device *tu;

    Heap heap;
    Pool writeCombined, cached;
    BoCache<Allocation, VkDeviceMemory> boCache;
    std::mutex commandsMutex;
    VkCommandPool commands;
    CommandBufferPool<VkCommandBuffer> commandPool;
    std::shared_mutex submitting;                      // shared by submit() for heap-address stability; unique by heap grow()
    struct UploadFence {
        std::mutex mutex;
        std::atomic<bool> active = false;
        std::atomic<const Queue *> uploadQueue = nullptr;
        const Queue *queue = nullptr;
        Event *event = nullptr;
        uint64_t value = 0;
    } uploadFence;
    Jobs jobs;
    std::mutex stepsMutex;                             // for the builders too
    VkPipeline steps[size_t(Step::Count)] = {};        // made when they are first used
};

// A buffer that lies wherever it is wanted, for as long as a call takes.
struct BufferAt : tu_buffer {
    BufferAt() : tu_buffer{} { vk.base.type = VK_OBJECT_TYPE_BUFFER; }
    BufferAt(uint64_t address, uint64_t bytes) : BufferAt() {
        vk.device_address = address;
        vk.size = bytes;
    }
    operator VkBuffer() { return tu_buffer_to_handle(this); }
};

inline State &state(Device *device) { return *static_cast<State *>(device); }

VkPipeline makeBuiltin(Device *, std::span<const uint8_t> code);        // of a shader that builtin_shaders.cc compiled
bool makeHeap(Device *);
uint64_t heapAddress(Device *);

}  // namespace adreno
