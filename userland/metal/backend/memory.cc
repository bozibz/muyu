// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifdef TURNIP_METAL_MEMORY_HOST_TEST
#include <stdint.h>
#include "coherent_policy.h"
namespace adreno {
enum class Storage : uint8_t { Private, Shared, Cached, Memoryless, Sparse };
enum class Purgeable : uint8_t { Keep, Volatile, Empty };
}
#else
#include <algorithm>
#include <chrono>
#include "coherent_policy.h"
#include "device.h"
#include "util/u_math.h"
#endif

namespace adreno {

// The kernel hands out 16 KiB pages, so a request of two or more wastes little by having its own.
constexpr uint64_t blockBytes = 256 << 10, largestShared = 32 << 10;
constexpr uint64_t cacheLine = 64;                     // of the GPU: neighbours in a block must not share one

// Small <=32 KiB allocations share 256 KiB pools; route Private to IO-coherent Storage::Cached
// (CPU VM_WIMG_DEFAULT WB-IS + GPU MAIR[1]=0xff SH=3 LLCC SCID 9) when coherentInternalEnabled()
// is true, falling back to writeCombined (Storage::Shared) when uncached or disabled via
// TURNIP_METAL_COHERENT_INTERNAL=0.
inline bool shouldPoolRange(Storage storage, uint64_t bytes) {
    return storage != Storage::Sparse && storage != Storage::Memoryless && bytes <= largestShared;
}

inline bool useCachedRangePool(Storage storage, bool deviceCachedMemory, bool coherentInternal) {
    if (storage == Storage::Cached)
        return true;
    if (storage == Storage::Private)
        return deviceCachedMemory && coherentInternal;
    return false;
}

inline bool useCachedRangePool(Storage storage, bool deviceCachedMemory) {
    return useCachedRangePool(storage, deviceCachedMemory, coherentInternalEnabled(deviceCachedMemory));
}

// Reused <=32 KiB ranges come from host-visible writeCombined/Cached pool blocks.
// Always zero Private ranges on reuse (<=32 KiB WC memset is microsecond-level, zero GPU submits,
// and prevents stale pixels/UBWC metadata on small standalone Private textures).
inline bool shouldZeroPooledRange(Storage storage, bool zeroed) {
    return zeroed || storage == Storage::Private;
}

// Whole allocations reused from BoCache without CPU zero-init (i.e. GpuBoNoCpu Private BOs)
// require lazy GPU zero-initialization on first use. Fresh kernel pages are already zeroed by XNU.
inline bool shouldMarkRecycledAllocation(bool fromCache, bool cpuZeroed) {
    return fromCache && !cpuZeroed;
}

enum class PurgeableCacheAction : uint8_t {
    KeepAsIs,
    MarkUncacheable,
    ClearUncacheable,
};

// Determines BoCache eligibility updates after GpuMethodBoState.
// Transient NonVolatile -> Volatile -> NonVolatile (unpurged) clears uncacheable so the BO can
// recycle into BoCache on free(), whereas Volatile/Empty, purged (before == Empty), or failed
// kernel transitions mark it uncacheable so non-NonVolatile or purged BOs never enter BoCache.
// Keep -> Keep keeps existing status so Memory.mm's post-Empty re-back probe cannot re-enable
// caching for a BO that was purged.
inline PurgeableCacheAction purgeableCacheAction(Purgeable wanted, bool kernelOk, Purgeable before) {
    if (!kernelOk || wanted != Purgeable::Keep || before == Purgeable::Empty)
        return PurgeableCacheAction::MarkUncacheable;
    if (before == Purgeable::Volatile)
        return PurgeableCacheAction::ClearUncacheable;
    return PurgeableCacheAction::KeepAsIs;
}

#ifndef TURNIP_METAL_MEMORY_HOST_TEST

using Cache = BoCache<Allocation, VkDeviceMemory>;

static uint64_t monotonicNs() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
}

static unsigned cacheStorageClass(Storage storage) {
    switch (storage) {
    case Storage::Private: return 0;
    case Storage::Shared: return 1;
    case Storage::Cached: return 2;
    case Storage::Memoryless:
    case Storage::Sparse: return Cache::storageClasses; // never cache
    }
    return Cache::storageClasses;
}

static VkMemoryPropertyFlags properties(Storage storage) {
    constexpr VkMemoryPropertyFlags device = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    constexpr VkMemoryPropertyFlags shared = device | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    switch (storage) {
    case Storage::Private: return device;
    case Storage::Shared: return shared;
    case Storage::Cached: return shared | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    case Storage::Memoryless: return device | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT;
    case Storage::Sparse: break;
    }
    UNREACHABLE("a storage");
}

size_t drainBoCache(Device *d) {
    return state(d).boCache.drain([d](const Allocation &a) {
        if (a.memory) vkFreeMemory(d->handle, a.memory, nullptr);
    });
}

size_t pruneBoCache(Device *d, bool *stillNonEmpty) {
    return state(d).boCache.prune(
        monotonicNs(),
        [d](const Allocation &a) {
            if (a.memory) vkFreeMemory(d->handle, a.memory, nullptr);
        },
        stillNonEmpty);
}

uint64_t boCacheNextTrimNs(Device *d) {
    return state(d).boCache.nextTrimDelayNs(monotonicNs());
}

static bool allocateWhole(Device *d, VkDeviceSize bytes, VkDeviceSize alignment, Storage storage, Allocation *out, bool zeroed) {
    const unsigned sc = cacheStorageClass(storage);
    const int bucket = sc < Cache::storageClasses ? Cache::bucketIndex(bytes) : -1;
    // Keep Private allocations strictly GpuBoNoCpu (never downgrade to Shared WC!).
    // Private textures (zeroed == false) reuse GpuBoNoCpu BOs from BoCache with zero CPU memset(0).
    // Private buffers/heaps (zeroed == true) bypass BoCache so the kernel provides clean GpuBoNoCpu pages
    // without WC CPU mapping or 2 MiB synchronous WC memset(0).
    const bool allowPrivateCache = storage != Storage::Private || !zeroed;
    const bool cacheable = allowPrivateCache && bucket >= 0 && alignment <= Cache::bucketBytes(unsigned(bucket));
    const VkDeviceSize allocBytes = cacheable ? Cache::bucketBytes(unsigned(bucket)) : bytes;
    const uint8_t tag = cacheable ? Cache::encodeTag(sc, unsigned(bucket)) : 0;

    if (cacheable) {
        auto done = [d](uint64_t job) { return state(d).jobs.done(job); };
        auto destroy = [d](const Allocation &a) {
            if (a.memory) vkFreeMemory(d->handle, a.memory, nullptr);
        };
        if (state(d).boCache.acquire(sc, bytes, monotonicNs(), done, destroy, out)) {
            const tu_device_memory *memory = tu_device_memory_from_handle(out->memory);
            void *map = memory->bo ? memory->bo->map : nullptr;
            const bool cpuZeroed = zeroed && map;
            if (cpuZeroed)
                memset(map, 0, bytes);
            out->bytes = bytes;
            out->contents = storage == Storage::Private ? nullptr : map;
            out->recycled = shouldMarkRecycledAllocation(true, cpuZeroed);
            return true;
        }
    }

    const VkMemoryPropertyFlags wanted = properties(storage);
    const auto &types = state(d).tu->physical_device->memory;
    const uint32_t type = std::find(types.types, types.types + types.type_count, wanted) - types.types;
    if (type == types.type_count)
        return false;
    const VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = allocBytes, .memoryTypeIndex = type};
    VkDeviceMemory handle;
    if (vkAllocateMemory(d->handle, &info, nullptr, &handle) != VK_SUCCESS) {
        if (drainBoCache(d) == 0 || vkAllocateMemory(d->handle, &info, nullptr, &handle) != VK_SUCCESS)
            return false;
    }
    const tu_device_memory *memory = tu_device_memory_from_handle(handle);
    void *map = memory->bo ? memory->bo->map : nullptr;
    *out = {.memory = handle, .offset = 0, .bytes = bytes, .address = memory->iova,
            .contents = storage == Storage::Private ? nullptr : map, .block = nullptr, .cacheTag = tag,
            .recycled = shouldMarkRecycledAllocation(false, false)};
    return true;
}

static void reuse(Device *d, Pool &pool) {
    while (!pool.freed.empty() && state(d).jobs.done(pool.freed.front().job)) {
        const Pool::Range range = pool.freed.front();
        pool.freed.pop_front();
        util_vma_heap_free(&range.block->ranges, range.address, range.bytes);
        if (range.block->ranges.free_size == blockBytes && pool.blocks.size() > 1) {
            std::erase(pool.blocks, range.block);
            util_vma_heap_finish(&range.block->ranges);
            free(d, range.block->whole);
            delete range.block;
        }
    }
}

static bool allocateRange(Device *d, VkDeviceSize bytes, VkDeviceSize alignment, Storage storage, Allocation *out, bool zeroed) {
    const bool useCached = useCachedRangePool(storage, d->limits.cachedMemory);
    Pool &pool = useCached ? state(d).cached : state(d).writeCombined;
    std::unique_lock lock(pool.mutex);
    reuse(d, pool);

    const VkDeviceSize taken = align64(bytes, cacheLine);
    uint64_t address = 0;
    Block *block = nullptr;
    for (size_t i = 0; i < pool.blocks.size() && !address; i++) {
        block = pool.blocks[i];
        address = util_vma_heap_alloc(&block->ranges, taken, std::max(alignment, cacheLine));
    }
    if (!address) {
        Allocation whole;
        const Storage blockStorage = useCached ? Storage::Cached : Storage::Shared;
        if (!allocateWhole(d, blockBytes, cacheLine, blockStorage, &whole, true))
            return false;
        block = new Block{.whole = whole, .cached = useCached};
        util_vma_heap_init(&block->ranges, whole.address, blockBytes);
        pool.blocks.push_back(block);
        address = util_vma_heap_alloc(&block->ranges, taken, std::max(alignment, cacheLine));
    }
    lock.unlock();

    const VkDeviceSize offset = address - block->whole.address;
    char *contents = static_cast<char *>(block->whole.contents) + offset;
    if (shouldZeroPooledRange(storage, zeroed))
        memset(contents, 0, taken);
    *out = {.memory = block->whole.memory, .offset = offset, .bytes = bytes, .address = address,
            .contents = storage == Storage::Private ? nullptr : contents, .block = block, .recycled = false};
    return true;
}

static kern_return_t create(Device *d, const GpuBoCreate &request, void *contents, Allocation *out) {
    tu_device *tu = state(d).tu;
    struct tu_bo *bo;
    if (kern_return_t failed = tu_darwin_create(tu, request, &bo))
        return failed;
    const VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = bo->size};
    auto *memory = static_cast<tu_device_memory *>(vk_device_memory_create(&tu->vk, &info, nullptr, sizeof(tu_device_memory)));
    if (!memory) {
        tu_bo_finish(tu, bo);
        return kIOReturnNoMemory;
    }
    memory->bo = bo;
    memory->iova = bo->iova;
    memory->size = bo->size;
    memory->refcnt = 1;
    vk_memory_budget_add(tu->physical_device->memory_budget, 0, bo->size);    // vkFreeMemory takes it off
    *out = {.memory = tu_device_memory_to_handle(memory), .bytes = bo->size, .address = bo->iova, .contents = contents};
    return KERN_SUCCESS;
}

kern_return_t importSurface(Device *d, uint32_t surfaceID, Allocation *out) {
    return create(d, {.object = surfaceID, .source = GpuBoSurface}, nullptr, out);
}

kern_return_t importPages(Device *d, void *pages, VkDeviceSize bytes, Allocation *out) {
    return create(d, {.object = reinterpret_cast<uintptr_t>(pages), .bytes = bytes, .source = GpuBoPages}, pages, out);
}

bool allocate(Device *d, VkDeviceSize bytes, VkDeviceSize alignment, Storage storage, Allocation *out, bool zeroed) {
    if (storage == Storage::Sparse)
        return create(d, {.bytes = bytes, .source = GpuBoNew, .flags = GpuBoSparse}, nullptr, out) == KERN_SUCCESS;
    if (!shouldPoolRange(storage, bytes))
        return allocateWhole(d, bytes, alignment, storage, out, zeroed);
    return allocateRange(d, bytes, alignment, storage, out, zeroed);
}

void free(Device *d, const Allocation &allocation) {
    if (!allocation.block) {
        if (!allocation.memory)
            return;
        const bool uncacheable = state(d).boCache.takeUncacheable(allocation.memory);
        if (!uncacheable && allocation.cacheTag) {
            auto destroy = [d](const Allocation &a) {
                if (a.memory) vkFreeMemory(d->handle, a.memory, nullptr);
            };
            state(d).boCache.release(allocation.cacheTag, allocation, state(d).jobs.newest(), monotonicNs(), destroy);
            return;
        }
        vkFreeMemory(d->handle, allocation.memory, nullptr);
        return;
    }
    Pool &pool = allocation.block->cached ? state(d).cached : state(d).writeCombined;
    std::lock_guard lock(pool.mutex);
    pool.freed.push_back({state(d).jobs.newest(), allocation.block, allocation.address, align64(allocation.bytes, cacheLine)});
}

bool givePages(Device *d, const Allocation &allocation) {
    return tu_allocate_lazy_memory(state(d).tu, tu_device_memory_from_handle(allocation.memory)) == VK_SUCCESS;
}

Purgeable setPurgeable(Device *d, const Allocation &allocation, Purgeable wanted) {
    static_assert(int(Purgeable::Keep) == GpuBoKeep && int(Purgeable::Volatile) == GpuBoVolatile && int(Purgeable::Empty) == GpuBoEmpty);
    if (allocation.block)
        return Purgeable::Keep;
    const tu_device_memory *memory = tu_device_memory_from_handle(allocation.memory);
    const tu_bo *bo = memory->lazy ? memory->lazy_vma.kgsl.virtual_bo : memory->bo;
    GpuBoState boState = {.handle = tu_darwin_handle(bo), .state = uint32_t(wanted)};
    const bool ok = kernel::call(GpuMethodBoState, boState, &boState) == KERN_SUCCESS;
    const Purgeable before = ok ? Purgeable(boState.state) : Purgeable::Empty;
    switch (purgeableCacheAction(wanted, ok, before)) {
    case PurgeableCacheAction::MarkUncacheable:
        state(d).boCache.markUncacheable(allocation.memory);
        break;
    case PurgeableCacheAction::ClearUncacheable:
        (void)state(d).boCache.takeUncacheable(allocation.memory);
        break;
    case PurgeableCacheAction::KeepAsIs:
        break;
    }
    return before;
}

#endif  // !TURNIP_METAL_MEMORY_HOST_TEST

}  // namespace adreno
