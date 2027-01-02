// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "Device.h"

NS_ASSUME_NONNULL_BEGIN

// A piece of GPU memory, freed with the last object made of it. Those objects are one resource to hazard tracking.
@interface AdrenoMemory : NSObject {
@public
    AdrenoDevice *__unsafe_unretained _device;
    adreno::Allocation _allocation;
    std::atomic<uint64_t> _place;                      // in the last HazardTable to have seen it
    std::atomic<bool> _needsZeroInit;                  // recycled GpuBoNoCpu BO awaiting first-use GPU zero-init
    bool _tracked;
    bool _memoryless;                                  // see takeMemoryless:
    bool _sparse;                                      // addresses, whose memory others own: see SparseTiles
    bool _givenUp;                                     // made purgeable, and there was no memory to undo that with
    IOSurfaceRef _Nullable _surface;                   // whose memory this is, and other processes' too
}
+ (nullable instancetype)allocate:(NSUInteger)bytes
                        alignment:(NSUInteger)alignment
                          options:(MTLResourceOptions)options
                          tracked:(bool)tracked
                           device:(AdrenoDevice *)device;
+ (nullable instancetype)allocate:(NSUInteger)bytes
                        alignment:(NSUInteger)alignment
                          options:(MTLResourceOptions)options
                          tracked:(bool)tracked
                           device:(AdrenoDevice *)device
                           zeroed:(bool)zeroed;
+ (nullable instancetype)allocateAddresses:(NSUInteger)bytes tracked:(bool)tracked device:(AdrenoDevice *)device;
+ (instancetype)noneYetOn:(AdrenoDevice *)device;      // of a memoryless texture, until a pass uses it
+ (nullable instancetype)importSurface:(IOSurfaceRef)surface device:(AdrenoDevice *)device;
// The client's own memory. Metal's documentation asks for whole pages, yet MPSGraph passes its constants wherever they are.
+ (nullable instancetype)importBytes:(void *)bytes
                              length:(NSUInteger)length
                             tracked:(bool)tracked
                         deallocator:(nullable void (^)(void *, NSUInteger))deallocator
                              device:(AdrenoDevice *)device;
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state;
@end

// The state every resource has. OPTIONS are the ones it was made with.
@interface AdrenoResource : _MTLResource {
@public
    AdrenoDevice *__unsafe_unretained _device;
    AdrenoMemory *_memory;
    std::atomic<uint64_t> _retainer;                   // the last command buffer to have retained it
    MTLResourceOptions _options;
    id<MTLHeap> _Nullable _heap;
    NSUInteger _heapOffset, _heapBytes;
    bool _aliasable;
}
- (instancetype)initWithDevice:(AdrenoDevice *)device memory:(nullable AdrenoMemory *)memory options:(MTLResourceOptions)options;
@property (nonatomic, readonly, nullable) IOSurfaceRef iosurface;
@end

// A resource is tracked unless its options, or being in a heap that is not, say otherwise.
constexpr bool isTracked(MTLResourceOptions options, bool byDefault = true) {
    const MTLResourceOptions mode = options & MTLResourceHazardTrackingModeMask;
    return mode == MTLResourceHazardTrackingModeDefault ? byDefault : mode == MTLResourceHazardTrackingModeTracked;
}
constexpr MTLStorageMode storageMode(MTLResourceOptions options) {
    return MTLStorageMode((options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift);
}

NS_ASSUME_NONNULL_END
