// SPDX-License-Identifier: BSD-2-Clause-Patent
// Buffers and textures that get their memory tile by tile while they are in use: Metal 3's from a sparse heap, Metal 4's from a placement heap.
#pragma once
#import "Texture.h"

#include <span>
#include <unordered_map>

NS_ASSUME_NONNULL_BEGIN

NSUInteger bytesOf(MTLSparsePageSize page);            // of a tile; zero for none

// In texels. Zero for textures that cannot be sparse: those that are not tiled, or have their texels in two planes.
MTLSize sparseTileSize(MTLTextureType type, MTLPixelFormat format, NSUInteger samples, NSUInteger tileBytes);

// A tile's place in some memory, counted in tiles. Without memory it has none.
struct TilePlace {
    AdrenoMemory *_Nullable memory;
    uint32_t tile;
};

// The tiles of one buffer or texture, as the queues' last jobs leave them. The caller has the device's _sparseLock.
class SparseTiles {
public:
    SparseTiles(AdrenoMemory *addresses, NSUInteger tileBytes);         // of a buffer
    SparseTiles(AdrenoMemory *addresses, VkImage image, const TextureShape &shape);

    // In the order in which Metal gives them memory. None if some are beyond the level; the tail is a row of them, at its first level.
    std::vector<adreno::Tile> within(const MTLRegion &region, NSUInteger level, NSUInteger slice) const;
    TilePlace placeOf(const adreno::Tile &tile) const;
    void put(const adreno::Tile &tile, TilePlace place);                // for the next bind
    void bind(adreno::Queue *queue);
    void takeAll(std::vector<uint32_t> *tiles);        // leaves none in place, and binds nothing

    NSUInteger bytes() const { return _places.size() * tileBytes; }
    const NSUInteger tileBytes;
    const adreno::Tail tail;

private:
    MTLSize sizeInTiles(NSUInteger level) const;

    AdrenoMemory *_addresses;
    VkImage _Nullable _image = VK_NULL_HANDLE;
    TextureShape _shape = {};
    MTLSize _tile = {};                                // in texels
    std::unordered_map<uint64_t, TilePlace> _places;   // of the tiles that have one
    std::vector<adreno::Tile> _changed;
};

NS_ASSUME_NONNULL_END
