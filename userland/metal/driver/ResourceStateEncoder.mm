// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "ResourceStateEncoder.h"
#import "Events.h"
#import "Heap.h"
#import "Sparse.h"
#import "Transfers.h"

#include <algorithm>

namespace {

void update(AdrenoTexture *texture, MTLSparseTextureMappingMode mode, MTLRegion region, NSUInteger level, NSUInteger slice) {
    SparseTiles &tiles = *texture->_sparse;
    AdrenoHeap *const heap = (AdrenoHeap *)texture->_heap;
    // The levels of the tail get their memory together, whichever of them is named.
    if (texture->_firstLevel + level >= tiles.tail.firstLevel) {
        level = tiles.tail.firstLevel - texture->_firstLevel;
        region = MTLRegionMake2D(0, 0, tiles.tail.tiles, 1);
    }
    for (const adreno::Tile &tile : [texture tilesOf:region level:level slice:slice]) {
        if (mode == MTLSparseTextureMappingModeUnmap) [heap unmap:tile of:tiles];
        else if (![heap map:tile of:tiles]) return logRefusal(@"a tile of a sparse heap that has none left");
    }
}

}  // namespace

// The GPU cannot change where a tile's memory is, nor take a tile from a heap, and what it wrote may say which: the changes are the
// driver's work between two parts of the command buffer.
@implementation AdrenoResourceStateEncoder {
    Recording *_recording;
    PassSamples _samples;
    std::vector<void (^)()> _changes;
    std::vector<AdrenoTexture *> _changed;
}

- (instancetype)initWithCommandBuffer:(AdrenoCommandBuffer *)commandBuffer samples:(PassSamples)samples {
    if (!(self = [super initWithCommandBuffer:commandBuffer])) return nil;
    _recording = commandBuffer->_recording.get();
    _samples = std::move(samples);
    _samples.start(*_recording);
    _recording->hazards.beginEncoder();
    return self;
}

- (void)refuse:(SEL)method { _recording->refuse(method); }
- (NSUInteger)getType { return 6; }                    // as IOGPU.framework's own encoder answers

- (void)endEncoding {
    if (!_changes.empty()) {
        AdrenoDevice *const device = _recording->device;
        const auto changes = std::move(_changes);
        const auto changed = std::move(_changed);
        _recording->call(^(adreno::Queue *queue) {
            std::lock_guard lock(device->_sparseLock);
            for (void (^change)() : changes) change();
            for (AdrenoTexture *texture : changed) texture->_sparse->bind(queue);
        });
    }
    _samples.end(*_recording);
    [super endEncoding];
}

// Only textures of a sparse heap get their tiles from the driver.
- (void)change:(std::initializer_list<AdrenoTexture *>)textures by:(void (^)())change for:(SEL)method __attribute__((objc_direct)) {
    for (AdrenoTexture *texture : textures) {
        if (!texture || !texture->_sparse || !texture->_heap) return [self refuse:method];
        if (std::ranges::find(_changed, texture) == _changed.end()) _changed.push_back(texture);
    }
    _changes.push_back([change copy]);
}

- (void)updateTextureMapping:(id<MTLTexture>)texture
                        mode:(const MTLSparseTextureMappingMode)mode
                      region:(const MTLRegion)region
                    mipLevel:(const NSUInteger)level
                       slice:(const NSUInteger)slice {
    AdrenoTexture *const one = (AdrenoTexture *)texture;
    [self change:{one} by:^{ update(one, mode, region, level, slice); } for:_cmd];
}
- (void)updateTextureMappings:(id<MTLTexture>)texture
                         mode:(const MTLSparseTextureMappingMode)mode
                      regions:(const MTLRegion [])regions
                    mipLevels:(const NSUInteger [])levels
                       slices:(const NSUInteger [])slices
                   numRegions:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; i++) [self updateTextureMapping:texture mode:mode region:regions[i] mipLevel:levels[i] slice:slices[i]];
}
- (void)updateTextureMapping:(id<MTLTexture>)texture
                        mode:(const MTLSparseTextureMappingMode)mode
              indirectBuffer:(id<MTLBuffer>)indirect
        indirectBufferOffset:(NSUInteger)offset {
    AdrenoTexture *const one = (AdrenoTexture *)texture;
    AdrenoBuffer *const buffer = (AdrenoBuffer *)indirect;
    if (!buffer || offset % 4 || offset + sizeof(uint32_t) > buffer->_length) return [self refuse:_cmd];
    // A count, then as many places. The driver reads them where the CPU can, as they are at this point of the command buffer.
    AdrenoBuffer *const read = [[AdrenoBuffer alloc] initWithDevice:_recording->device length:buffer->_length - offset
                                                            options:MTLResourceStorageModeShared];
    if (!read) return _recording->failWithoutMemoryFor(@"the arguments of a sparse mapping");
    Copies none;
    Transfers(*_recording, none, true).copy(buffer, offset, read, 0, read->_length);
    [self change:{one} by:^{
        const auto *words = static_cast<const uint32_t *>(read.contents);
        const auto *places = reinterpret_cast<const MTLMapIndirectArguments *>(words + 1);
        const NSUInteger most = (read->_length - sizeof *words) / sizeof *places;
        if (words[0] > most) logRefusal(@"more indirect mappings than their buffer holds");
        for (const MTLMapIndirectArguments &at : std::span(places, std::min<NSUInteger>(words[0], most)))
            update(one, mode, MTLRegionMake3D(at.regionOriginX, at.regionOriginY, at.regionOriginZ, at.regionSizeWidth, at.regionSizeHeight,
                                              at.regionSizeDepth), at.mipMapLevel, at.sliceId);
    } for:_cmd];
}
- (void)moveTextureMappingsFromTexture:(id<MTLTexture>)sourceTexture
                           sourceSlice:(NSUInteger)sourceSlice
                           sourceLevel:(NSUInteger)sourceLevel
                          sourceOrigin:(MTLOrigin)sourceOrigin
                            sourceSize:(MTLSize)size
                             toTexture:(id<MTLTexture>)destinationTexture
                      destinationSlice:(NSUInteger)destinationSlice
                      destinationLevel:(NSUInteger)destinationLevel
                     destinationOrigin:(MTLOrigin)destinationOrigin {
    AdrenoTexture *const source = (AdrenoTexture *)sourceTexture, *const destination = (AdrenoTexture *)destinationTexture;
    if (source && destination && source->_heap != destination->_heap) return [self refuse:_cmd];
    [self change:{source, destination} by:^{
        const auto from = [source tilesOf:{sourceOrigin, size} level:sourceLevel slice:sourceSlice];
        const auto to = [destination tilesOf:{destinationOrigin, size} level:destinationLevel slice:destinationSlice];
        for (size_t i = 0; i < std::min(from.size(), to.size()); i++) {
            const TilePlace place = source->_sparse->placeOf(from[i]);
            if (!place.memory || destination->_sparse->placeOf(to[i]).memory) continue;
            source->_sparse->put(from[i], {});
            destination->_sparse->put(to[i], place);
        }
    } for:_cmd];
}

// Changes and copies of arguments are all there is to order.
- (void)updateFence:(id<MTLFence>)fence { _recording->updateFence((AdrenoFence *)fence, bit(UnitTransfer)); }
- (void)waitForFence:(id<MTLFence>)fence { _recording->waitForFence((AdrenoFence *)fence, bit(UnitTransfer)); }
- (void)barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before { _recording->hazards.wait(everyUnit, bit(UnitTransfer)); }
- (void)insertSplit {}

@end
