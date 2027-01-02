// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Heap.h"
#import "AccelerationStructure.h"
#import "Buffer.h"
#import "Sparse.h"

#include <algorithm>
#include <map>
#include <os/lock.h>

namespace {

constexpr NSUInteger nowhere = NSUIntegerMax;

constexpr NSUInteger alignUp(NSUInteger value, NSUInteger alignment) { return (value + alignment - 1) / alignment * alignment; }

struct Range {
    NSUInteger offset, bytes;
};

}  // namespace

@implementation AdrenoHeap {
    AdrenoDevice *__unsafe_unretained _device;
    NSUInteger _size;
    os_unfair_lock _lock;
    std::map<const void *, Range> _live;               // the resources whose range nothing else may take
    MTLSparsePageSize _page;                           // of a sparse heap
    std::vector<uint32_t> _freeTiles;                  // of it, under the device's _sparseLock
}

- (instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTLHeapDescriptor *)descriptor {
    const bool sparse = descriptor.type == MTLHeapTypeSparse;
    if (sparse && !device->_gpu->limits.sparse) {
        logRefusal(@"a sparse heap on a kernel without GpuInfoSparse");
        return nil;
    }
    if (!(self = [super initWithType:descriptor.type options:descriptor.resourceOptions])) return nil;
    _device = device;
    if (sparse) _page = bytesOf(descriptor.sparsePageSize) ? descriptor.sparsePageSize : MTLSparsePageSize16;
    // Whole pages, or one as large as a small buffer could not hold it.
    _size = alignUp(descriptor.size, sparse ? bytesOf(_page) : vm_page_size);
    _lock = OS_UNFAIR_LOCK_INIT;
    const MTLResourceOptions options = descriptor.resourceOptions;
    constexpr NSUInteger alignment = 4096;             // the most an image asks for
    _memory = [AdrenoMemory allocate:_size alignment:alignment options:options tracked:isTracked(options, false) device:device];
    if (!_memory) return nil;
    if (sparse)
        for (NSUInteger tile = _size / bytesOf(_page); tile--;) _freeTiles.push_back(uint32_t(tile));
    return self;
}

- (id<MTLDevice>)device { return _device; }
- (NSUInteger)size { return _size; }
- (NSUInteger)currentAllocatedSize { return _memory->_allocation.bytes; }
- (NSUInteger)allocatedSize { return _memory->_allocation.bytes; }
- (uint64_t)gpuAddress { return _memory->_allocation.address; }
- (uint64_t)globalTraceObjectID { return _memory->_allocation.address; }
- (MTLHazardTrackingMode)hazardTrackingMode {
    return _memory->_tracked ? MTLHazardTrackingModeTracked : MTLHazardTrackingModeUntracked;
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return [_memory setPurgeableState:state]; }
- (NSUInteger)protectionOptions { return 0; }

- (NSUInteger)freeTileBytes {
    std::lock_guard lock(_device->_sparseLock);
    return _freeTiles.size() * bytesOf(_page);
}

- (NSUInteger)usedSize {
    if (_page) return _size - self.freeTileBytes;
    os_unfair_lock_lock(&_lock);
    NSUInteger used = 0;
    for (const auto &[resource, range] : _live) used += range.bytes;
    os_unfair_lock_unlock(&_lock);
    return used;
}

// The gaps between live resources, in order.
- (void)forEachGap:(void (^)(NSUInteger from, NSUInteger to, BOOL *stop))visit {
    std::vector<Range> ranges;
    for (const auto &[resource, range] : _live) ranges.push_back(range);
    std::ranges::sort(ranges, {}, &Range::offset);
    NSUInteger from = 0;
    BOOL stop = NO;
    for (const Range &range : ranges) {
        if (range.offset > from) visit(from, range.offset, &stop);
        if (stop) return;
        from = std::max(from, range.offset + range.bytes);
    }
    if (_size > from) visit(from, _size, &stop);
}

- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment {
    if (_page) return self.freeTileBytes;
    os_unfair_lock_lock(&_lock);
    __block NSUInteger most = 0;
    [self forEachGap:^(NSUInteger from, NSUInteger to, BOOL *stop) {
        from = alignUp(from, std::max<NSUInteger>(alignment, 1));
        if (to > from) most = std::max(most, to - from);
    }];
    os_unfair_lock_unlock(&_lock);
    return most;
}

// Finds room for a resource of an automatic heap, or takes the place a placement heap's client chose.
- (NSUInteger)place:(AdrenoResource *)resource size:(MTLSizeAndAlign)size at:(NSUInteger)offset {
    os_unfair_lock_lock(&_lock);
    __block NSUInteger found = offset;
    if (offset == nowhere) {
        [self forEachGap:^(NSUInteger from, NSUInteger to, BOOL *stop) {
            from = alignUp(from, size.align);
            if (from + size.size > to) return;
            found = from;
            *stop = YES;
        }];
    } else if (offset % size.align || offset + size.size > _size) {
        found = nowhere;
    }
    if (found != nowhere) _live[(__bridge const void *)resource] = {found, size.size};
    os_unfair_lock_unlock(&_lock);
    if (found == nowhere) {
        logRefusal(@"a resource that the room in its heap is too small for");
        return nowhere;
    }
    resource->_heap = self;
    resource->_heapOffset = found;
    resource->_heapBytes = size.size;
    return found;
}

- (bool)accepts:(MTLResourceOptions)options at:(NSUInteger)offset {
    const MTLResourceOptions storage = MTLResourceStorageModeMask;
    const bool accepted = (options & storage) == (self.resourceOptions & storage) &&
                          self.type == (offset == nowhere ? MTLHeapTypeAutomatic : MTLHeapTypePlacement);
    if (!accepted) logRefusal(@"a resource in a heap of another storage mode or type");
    return accepted;
}

- (id<MTLBuffer>)bufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options at:(NSUInteger)offset {
    if (![self accepts:options at:offset]) return nil;       // among them a sparse heap, whose tiles are for textures
    AdrenoBuffer *buffer = [[AdrenoBuffer alloc] initInHeapOf:_device memory:_memory length:length options:options];
    const MTLSizeAndAlign size = [_device heapBufferSizeAndAlignWithLength:length options:options];
    const NSUInteger place = [self place:buffer size:size at:offset];
    if (place == nowhere) return nil;
    [buffer bindAtOffset:place];
    return buffer;
}

// Over a buffer, which has the place in the heap: a texture buffer has no image.
- (id<MTLTexture>)textureBufferWithDescriptor:(MTLTextureDescriptor *)descriptor at:(NSUInteger)offset {
    const NSUInteger bytes = textureBufferBytes(descriptor);
    AdrenoBuffer *buffer = (AdrenoBuffer *)[self bufferWithLength:bytes options:descriptor.resourceOptions at:offset];
    AdrenoTexture *texture = (AdrenoTexture *)[buffer newTextureWithDescriptor:descriptor offset:0 bytesPerRow:bytes];
    if (!texture) return nil;
    texture->_heap = self;
    texture->_heapOffset = buffer->_heapOffset;
    texture->_heapBytes = buffer->_heapBytes;
    return texture;
}

- (id<MTLTexture>)textureWithDescriptor:(MTLTextureDescriptor *)descriptor at:(NSUInteger)offset {
    if (descriptor.textureType == MTLTextureTypeTextureBuffer) return [self textureBufferWithDescriptor:descriptor at:offset];
    if (![self accepts:descriptor.resourceOptions at:offset]) return nil;
    AdrenoTexture *texture = [[AdrenoTexture alloc] initInHeapOf:_device memory:_memory descriptor:descriptor];
    if (!texture) return nil;
    const NSUInteger place = [self place:texture size:texture.imageSize at:offset];
    if (place == nowhere) return nil;
    return [texture bindAtOffset:place] ? texture : nil;
}

- (id<MTLTexture>)sparseTextureWithDescriptor:(MTLTextureDescriptor *)descriptor {
    MTLTextureDescriptor *sparse = [descriptor copy];
    sparse.placementSparsePageSize = _page;
    sparse.storageMode = self.storageMode;
    if (sparse.hazardTrackingMode == MTLHazardTrackingModeDefault) sparse.hazardTrackingMode = self.hazardTrackingMode;
    AdrenoTexture *texture = [[AdrenoTexture alloc] initWithDevice:_device descriptor:sparse];
    if (texture) texture->_heap = self;
    return texture;
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    return [self bufferWithLength:length options:options at:nowhere];
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset {
    return [self bufferWithLength:length options:options at:offset];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor {
    if (_page) return [self sparseTextureWithDescriptor:descriptor];
    return [self textureWithDescriptor:descriptor at:nowhere];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset {
    return [self textureWithDescriptor:descriptor at:offset];
}

- (void)vacate:(AdrenoResource *)resource {
    os_unfair_lock_lock(&_lock);
    _live.erase((__bridge const void *)resource);
    os_unfair_lock_unlock(&_lock);
}

// ---- the tiles of a sparse heap

- (bool)map:(const adreno::Tile &)tile of:(SparseTiles &)tiles {
    if (tiles.placeOf(tile).memory) return true;
    if (_freeTiles.empty()) return false;
    tiles.put(tile, {_memory, _freeTiles.back()});
    _freeTiles.pop_back();
    return true;
}
- (void)unmap:(const adreno::Tile &)tile of:(SparseTiles &)tiles {
    const TilePlace place = tiles.placeOf(tile);
    if (!place.memory) return;
    _freeTiles.push_back(place.tile);
    tiles.put(tile, {});
}
- (void)takeBackTilesOf:(SparseTiles &)tiles {
    std::lock_guard lock(_device->_sparseLock);
    tiles.takeAll(&_freeTiles);
}

// ---- acceleration structures

- (id<MTLAccelerationStructure>)structureWithSize:(NSUInteger)bytes at:(NSUInteger)offset {
    const MTLResourceOptions options = self.resourceOptions;
    if (!bytes || ![self accepts:options at:offset]) return nil;
    AdrenoAccelerationStructure *structure = [[AdrenoAccelerationStructure alloc] initInHeapOf:_device memory:_memory size:bytes options:options];
    const NSUInteger place = [self place:structure size:[_device heapAccelerationStructureSizeAndAlignWithSize:bytes] at:offset];
    if (place == nowhere) return nil;
    [structure bindAtOffset:place];
    return structure;
}
- (NSUInteger)sizeOfStructure:(MTLAccelerationStructureDescriptor *)descriptor {
    return [_device accelerationStructureSizesWithDescriptor:descriptor].accelerationStructureSize;
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size { return [self structureWithSize:size at:nowhere]; }
- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size offset:(NSUInteger)offset {
    return [self structureWithSize:size at:offset];
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor {
    return [self structureWithSize:[self sizeOfStructure:descriptor] at:nowhere];
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor offset:(NSUInteger)offset {
    return [self structureWithSize:[self sizeOfStructure:descriptor] at:offset];
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size offset:(NSUInteger)offset resourceIndex:(NSUInteger)index {
    return [self structureWithSize:size at:offset];
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size resourceIndex:(NSUInteger)index {
    return [self structureWithSize:size at:nowhere];
}

@end
