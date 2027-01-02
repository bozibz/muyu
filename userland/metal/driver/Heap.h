// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "Memory.h"

NS_ASSUME_NONNULL_BEGIN

class SparseTiles;

// One allocation that buffers and textures are placed in, by the heap or by its client, or that sparse textures get their tiles from.
@interface AdrenoHeap : _MTLHeap <MTLHeapSPI> {
@public
    AdrenoMemory *_memory;
    std::atomic<uint64_t> _retainer;                   // as in AdrenoResource
}
- (nullable instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTLHeapDescriptor *)descriptor;

- (void)vacate:(AdrenoResource *)resource;             // others may have its place from here on

// Of a sparse heap. For the first two the caller has the device's _sparseLock, and binds the tiles.
- (bool)map:(const adreno::Tile &)tile of:(SparseTiles &)tiles;        // unless it is: false when the heap has none left
- (void)unmap:(const adreno::Tile &)tile of:(SparseTiles &)tiles;
- (void)takeBackTilesOf:(SparseTiles &)tiles;          // whose texture is gone
@end

NS_ASSUME_NONNULL_END
