// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifdef TURNIP_METAL_PURGEABLE_HOST_TEST
#include <stdint.h>
#else
#import "Memory.h"
#import "Heap.h"

#include <mach/mach.h>
#include <os/lock.h>
#endif

namespace turnip_memory_policy {

// Mirrors MTLPurgeableState (1..4) and adreno::Purgeable (0..2).
enum class PurgeableState : uint8_t {
    KeepCurrent = 1,
    NonVolatile = 2,
    Volatile = 3,
    Empty = 4,
};

enum class KernelPurgeable : uint8_t {
    Keep = 0,
    Volatile = 1,
    Empty = 2,
};

struct PurgeableTracker {
    PurgeableState state = PurgeableState::NonVolatile;
    bool givenUp = false;
};

// Executes one MTLResource.setPurgeableState: transition on TRACKER, invoking
// kernelSet(KernelPurgeable) ONLY when a kernel state change or volatile status query
// is semantically required.
//
// Invariants:
// - NonVolatile and Empty never transition asynchronously in the kernel:
//   * KeepCurrent on NonVolatile/Empty returns cached state with 0 syscalls.
//   * NonVolatile -> NonVolatile and Empty -> Empty return cached state with 0 syscalls.
//   * Empty -> Volatile stays Empty (discarded storage cannot become Volatile without
//     first returning to NonVolatile) with 0 syscalls.
// - Volatile CAN be asynchronously purged to Empty by XNU under memory pressure:
//   * KeepCurrent and Volatile -> Volatile query the kernel with KernelPurgeable::Volatile.
//   * Volatile -> NonVolatile calls the kernel with KernelPurgeable::Keep to pin and
//     detect whether XNU already purged it to Empty.
//   * If the kernel reports prior state Empty on a Volatile query/set, cached state
//     advances to Empty so subsequent KeepCurrent/Empty/Volatile calls avoid syscalls.
// - Empty -> NonVolatile (or purged Volatile -> NonVolatile) verifies whether the kernel
//   succeeded in re-backing pages (sets givenUp = true and keeps state = Empty on OOM).
template <typename KernelSetFn>
inline PurgeableState applyPurgeableTransition(PurgeableTracker &tracker,
                                               PurgeableState requested,
                                               KernelSetFn &&kernelSet) {
    if (requested < PurgeableState::KeepCurrent || requested > PurgeableState::Empty)
        requested = PurgeableState::KeepCurrent;

    if (requested == PurgeableState::KeepCurrent) {
        if (tracker.state != PurgeableState::Volatile)
            return tracker.state;
        requested = PurgeableState::Volatile;
    }

    if (requested == PurgeableState::NonVolatile && tracker.state == PurgeableState::NonVolatile)
        return PurgeableState::NonVolatile;
    if (tracker.state == PurgeableState::Empty && requested != PurgeableState::NonVolatile)
        return PurgeableState::Empty;

    const auto kernelWanted = KernelPurgeable(uint8_t(requested) - uint8_t(PurgeableState::NonVolatile));
    const KernelPurgeable before = kernelSet(kernelWanted);
    const auto previous = PurgeableState(uint8_t(PurgeableState::NonVolatile) + uint8_t(before));

    if (requested == PurgeableState::NonVolatile) {
        // What was empty may still be (e.g. OOM prevented re-backing): only asking again tells.
        tracker.givenUp = before == KernelPurgeable::Empty &&
                          kernelSet(KernelPurgeable::Keep) != KernelPurgeable::Keep;
        tracker.state = tracker.givenUp ? PurgeableState::Empty : PurgeableState::NonVolatile;
    } else if (requested == PurgeableState::Volatile) {
        // If XNU already purged Volatile -> Empty, the resource stays Empty until set NonVolatile.
        tracker.givenUp = false;
        tracker.state = before == KernelPurgeable::Empty ? PurgeableState::Empty : PurgeableState::Volatile;
    } else {
        tracker.givenUp = false;
        tracker.state = PurgeableState::Empty;
    }

    return previous;
}

}  // namespace turnip_memory_policy

#ifndef TURNIP_METAL_PURGEABLE_HOST_TEST

namespace {

adreno::Storage storageFor(MTLResourceOptions options, const adreno::Limits &limits) {
    switch (storageMode(options)) {
    case MTLStorageModePrivate: return adreno::Storage::Private;
    case MTLStorageModeMemoryless: return adreno::Storage::Memoryless;
    // Clients read back what the GPU wrote, for which write combined memory is slow: it is only for those who ask for it. The GPU snoops
    // the CPU's caches for the rest, as it does for surfaces.
    case MTLStorageModeManaged:
    case MTLStorageModeShared:
        return limits.cachedMemory && !(options & MTLResourceCPUCacheModeWriteCombined) ? adreno::Storage::Cached : adreno::Storage::Shared;
    }
}

}  // namespace

@implementation AdrenoMemory {
    void (^_deallocator)(void *, NSUInteger);
    void *_bytes;                                      // the client's, and how many
    NSUInteger _length;
    os_unfair_lock _purgeableLock;
    turnip_memory_policy::PurgeableTracker _purgeable;
}

- (instancetype)initWithDevice:(AdrenoDevice *)device tracked:(bool)tracked {
    if ((self = [super init])) {
        _device = device;
        _needsZeroInit.store(false, std::memory_order_relaxed);
        _tracked = tracked;
        _purgeableLock = OS_UNFAIR_LOCK_INIT;
        _purgeable = {};
    }
    return self;
}

+ (instancetype)allocate:(NSUInteger)bytes
               alignment:(NSUInteger)alignment
                 options:(MTLResourceOptions)options
                 tracked:(bool)tracked
                  device:(AdrenoDevice *)device {
    return [self allocate:bytes alignment:alignment options:options tracked:tracked device:device zeroed:true];
}

+ (instancetype)allocate:(NSUInteger)bytes
               alignment:(NSUInteger)alignment
                 options:(MTLResourceOptions)options
                 tracked:(bool)tracked
                  device:(AdrenoDevice *)device
                  zeroed:(bool)zeroed {
    AdrenoMemory *memory = [[self alloc] initWithDevice:device tracked:tracked];
    if (!adreno::allocate(device->_gpu, bytes, alignment, storageFor(options, device->_gpu->limits), &memory->_allocation, zeroed)) {
        logRefusal([NSString stringWithFormat:@"%lu bytes of memory, with %llu in use", bytes, device->_allocatedBytes.load()]);
        return nil;
    }
    device->_allocatedBytes += memory->_allocation.bytes;
    memory->_memoryless = storageMode(options) == MTLStorageModeMemoryless;
    memory->_needsZeroInit.store(memory->_allocation.recycled, std::memory_order_release);
    return memory;
}

+ (instancetype)allocateAddresses:(NSUInteger)bytes tracked:(bool)tracked device:(AdrenoDevice *)device {
    if (!device->_gpu->limits.sparse) {
        logRefusal(@"sparse resources are not supported by this kernel");
        return nil;
    }
    AdrenoMemory *memory = [[self alloc] initWithDevice:device tracked:tracked];
    if (!adreno::allocate(device->_gpu, bytes, adreno::pageBytes, adreno::Storage::Sparse, &memory->_allocation)) {
        logRefusal([NSString stringWithFormat:@"%lu bytes of addresses for a sparse resource", bytes]);
        return nil;
    }
    memory->_sparse = true;
    return memory;
}

+ (instancetype)noneYetOn:(AdrenoDevice *)device {
    AdrenoMemory *memory = [[self alloc] initWithDevice:device tracked:true];
    memory->_memoryless = true;
    return memory;
}

+ (instancetype)importSurface:(IOSurfaceRef)surface device:(AdrenoDevice *)device {
    AdrenoMemory *memory = [[self alloc] initWithDevice:device tracked:true];
    if (const kern_return_t failed = adreno::importSurface(device->_gpu, IOSurfaceGetID(surface), &memory->_allocation)) {
        logRefusal([NSString stringWithFormat:@"a surface of %zu bytes: %#x", IOSurfaceGetAllocSize(surface), failed]);
        return nil;
    }
    if (char *first = static_cast<char *>(IOSurfaceGetBaseAddressOfPlane(surface, 0)))
        memory->_allocation.contents = first - IOSurfaceGetOffsetOfPlane(surface, 0);
    memory->_surface = IOSurfaceRef(CFRetain(surface));
    return memory;
}

+ (instancetype)importBytes:(void *)bytes
                     length:(NSUInteger)length
                    tracked:(bool)tracked
                deallocator:(void (^)(void *, NSUInteger))deallocator
                     device:(AdrenoDevice *)device {
    AdrenoMemory *memory = [[self alloc] initWithDevice:device tracked:tracked];
    const uintptr_t offset = uintptr_t(bytes) & vm_page_mask;
    char *pages = static_cast<char *>(bytes) - offset;
    if (const kern_return_t failed = adreno::importPages(device->_gpu, pages, mach_vm_round_page(offset + length), &memory->_allocation)) {
        logRefusal([NSString stringWithFormat:@"%lu bytes of the client's: %#x", length, failed]);
        return nil;
    }
    memory->_allocation.offset = offset;
    memory->_allocation.address += offset;
    memory->_allocation.contents = bytes;
    memory->_bytes = bytes;
    memory->_length = length;
    memory->_deallocator = [deallocator copy];
    return memory;
}

- (void)dealloc {
    if (!_allocation.memory) return;
    adreno::free(_device->_gpu, _allocation);
    if (_allocation.cacheTag) [_device scheduleBoCacheTrim];
    if (_surface) CFRelease(_surface);
    else if (!_bytes && !_sparse) _device->_allocatedBytes -= _allocation.bytes;
    if (_deallocator) _deallocator(_bytes, _length);
}

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    static_assert(MTLPurgeableStateVolatile - MTLPurgeableStateNonVolatile == int(adreno::Purgeable::Volatile) &&
                  MTLPurgeableStateEmpty - MTLPurgeableStateNonVolatile == int(adreno::Purgeable::Empty));
    static_assert(uint8_t(turnip_memory_policy::PurgeableState::KeepCurrent) == MTLPurgeableStateKeepCurrent &&
                  uint8_t(turnip_memory_policy::PurgeableState::NonVolatile) == MTLPurgeableStateNonVolatile &&
                  uint8_t(turnip_memory_policy::PurgeableState::Volatile) == MTLPurgeableStateVolatile &&
                  uint8_t(turnip_memory_policy::PurgeableState::Empty) == MTLPurgeableStateEmpty);
    static_assert(uint8_t(turnip_memory_policy::KernelPurgeable::Keep) == uint8_t(adreno::Purgeable::Keep) &&
                  uint8_t(turnip_memory_policy::KernelPurgeable::Volatile) == uint8_t(adreno::Purgeable::Volatile) &&
                  uint8_t(turnip_memory_policy::KernelPurgeable::Empty) == uint8_t(adreno::Purgeable::Empty));
    // Pages that are not the driver's are never taken away, nor those that the next memoryless texture will use,
    // nor a sparse one's, nor a suballocated range sharing a pool block.
    if (_surface || _bytes || _memoryless || _sparse || _allocation.block) return MTLPurgeableStateNonVolatile;
    if (state < MTLPurgeableStateKeepCurrent || state > MTLPurgeableStateEmpty)
        state = MTLPurgeableStateKeepCurrent;
    os_unfair_lock_lock(&_purgeableLock);
    const auto previous = turnip_memory_policy::applyPurgeableTransition(
        _purgeable, turnip_memory_policy::PurgeableState(state), [&](turnip_memory_policy::KernelPurgeable wanted) {
            return turnip_memory_policy::KernelPurgeable(
                adreno::setPurgeable(_device->_gpu, _allocation, adreno::Purgeable(wanted)));
        });
    if (_givenUp != _purgeable.givenUp) _givenUp = _purgeable.givenUp;
    os_unfair_lock_unlock(&_purgeableLock);
    return MTLPurgeableState(previous);
}

@end

@implementation AdrenoResource

- (instancetype)initWithDevice:(AdrenoDevice *)device memory:(AdrenoMemory *)memory options:(MTLResourceOptions)options {
    if ((self = [super init])) {
        _device = device;
        _memory = memory;
        _options = options;
    }
    return self;
}

- (id<MTLDevice>)device { return _device; }
- (MTLStorageMode)storageMode { return storageMode(_options); }
- (MTLCPUCacheMode)cpuCacheMode {
    return MTLCPUCacheMode((_options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift);
}
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLResourceOptions)unfilteredResourceOptions { return _options; }
- (MTLHazardTrackingMode)hazardTrackingMode {
    return _memory->_tracked ? MTLHazardTrackingModeTracked : MTLHazardTrackingModeUntracked;
}
- (NSUInteger)allocatedSize { return _memory->_allocation.bytes; }
- (IOSurfaceRef)iosurface { return _memory->_surface; }

- (id<MTLHeap>)heap { return _heap; }
- (NSUInteger)heapOffset { return _heapOffset; }
- (void)makeAliasable {
    _aliasable = _heap != nil;
    [(AdrenoHeap *)_heap vacate:self];
}
- (BOOL)isAliasable { return _aliasable; }
- (BOOL)doesAliasResource:(id<MTLResource>)resource {
    AdrenoResource *other = (AdrenoResource *)resource;
    return _heap && other->_heap == _heap && _heapOffset < other->_heapOffset + other->_heapBytes &&
           other->_heapOffset < _heapOffset + _heapBytes;
}
- (BOOL)doesAliasAllResources:(const id<MTLResource> __unsafe_unretained [])others count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; i++)
        if (![self doesAliasResource:others[i]]) return NO;
    return YES;
}
- (BOOL)doesAliasAnyResources:(const id<MTLResource> __unsafe_unretained [])others count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; i++)
        if ([self doesAliasResource:others[i]]) return YES;
    return NO;
}

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    return _heap ? MTLPurgeableStateNonVolatile : [_memory setPurgeableState:state];
}
- (BOOL)isPurgeable { return [self setPurgeableState:MTLPurgeableStateKeepCurrent] == MTLPurgeableStateVolatile; }

// Memory is charged to the process that allocates it.
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)token { return KERN_NOT_SUPPORTED; }
- (int)responsibleProcess { return getpid(); }
- (void)setResponsibleProcess:(int)process {}
- (NSUInteger)protectionOptions { return 0; }

- (BOOL)isComplete { return ![_device isUsing:_memory]; }
- (BOOL)isWriteComplete { return self.isComplete; }
- (void)waitUntilComplete { [_device waitForUseOf:_memory]; }

@end

#endif  // !TURNIP_METAL_PURGEABLE_HOST_TEST
