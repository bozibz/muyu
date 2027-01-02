// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Sparse.h"

#include <algorithm>
#include <map>

namespace {

uint64_t key(const adreno::Tile &tile) { return uint64_t(tile.level) << 56 | uint64_t(tile.slice) << 40 | uint64_t(tile.y) << 20 | tile.x; }

NSUInteger inTiles(NSUInteger texels, NSUInteger tile) { return (texels + tile - 1) / tile; }

}  // namespace

NSUInteger bytesOf(MTLSparsePageSize page) {
    return page < MTLSparsePageSize16 || page > MTLSparsePageSize256 ? 0 : NSUInteger(16384) << 2 * (page - MTLSparsePageSize16);
}

MTLSize sparseTileSize(MTLTextureType type, MTLPixelFormat format, NSUInteger samples, NSUInteger tileBytes) {
    const format::Info &info = format::info(format);
    const bool oneRow = type == MTLTextureType1D || type == MTLTextureType1DArray || type == MTLTextureTypeTextureBuffer;
    const bool pairs = info.blockWidth == 2 && info.blockHeight == 1;               // two texels that share their chroma, which lie in rows
    const bool twoPlanes = info.aspects == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    if (info.format == VK_FORMAT_UNDEFINED || format::coded(format) || oneRow || pairs || twoPlanes || !samples || !tileBytes) return {};
    const adreno::TileShape shape = adreno::tileShape(uint32_t(info.blockBytes * samples), uint32_t(tileBytes));
    return MTLSizeMake(shape.width * info.blockWidth, shape.height * info.blockHeight, 1);
}

SparseTiles::SparseTiles(AdrenoMemory *addresses, NSUInteger tileBytes) : tileBytes(tileBytes), tail{1, 0}, _addresses(addresses) {}

SparseTiles::SparseTiles(AdrenoMemory *addresses, VkImage image, const TextureShape &shape)
    : tileBytes(shape.tileBytes), tail(adreno::tailOf(image, uint32_t(shape.tileBytes))), _addresses(addresses), _image(image), _shape(shape),
      _tile(sparseTileSize(shape.type, shape.pixelFormat, shape.samples, shape.tileBytes)) {}

MTLSize SparseTiles::sizeInTiles(NSUInteger level) const {
    if (!_image) return MTLSizeMake(level ? 0 : _addresses->_allocation.bytes / tileBytes, 1, 1);
    if (level > tail.firstLevel || level >= _shape.levels) return {};
    if (level == tail.firstLevel) return MTLSizeMake(tail.tiles, 1, 1);
    const MTLSize size = _shape.sizeOfLevel(level);
    return MTLSizeMake(inTiles(size.width, _tile.width), inTiles(size.height, _tile.height), size.depth);
}

std::vector<adreno::Tile> SparseTiles::within(const MTLRegion &region, NSUInteger level, NSUInteger slice) const {
    const MTLSize whole = sizeInTiles(level);
    const auto fits = [](NSUInteger from, NSUInteger count, NSUInteger all) { return from <= all && count <= all - from; };
    if (!fits(region.origin.x, region.size.width, whole.width) || !fits(region.origin.y, region.size.height, whole.height) ||
        !fits(region.origin.z, region.size.depth, whole.depth) || slice >= std::max<NSUInteger>(_shape.slices(), 1)) {
        logRefusal([NSString stringWithFormat:@"tiles beyond the %lux%lux%lu of level %lu", whole.width, whole.height, whole.depth, level]);
        return {};
    }
    std::vector<adreno::Tile> tiles;
    for (NSUInteger z = region.origin.z; z < region.origin.z + region.size.depth; z++)
        for (NSUInteger y = region.origin.y; y < region.origin.y + region.size.height; y++)
            for (NSUInteger x = region.origin.x; x < region.origin.x + region.size.width; x++)
                tiles.push_back({uint32_t(level), uint32_t(slice + z), uint32_t(x), uint32_t(y)});         // one or the other is zero
    return tiles;
}

TilePlace SparseTiles::placeOf(const adreno::Tile &tile) const {
    const auto found = _places.find(key(tile));
    return found == _places.end() ? TilePlace{} : found->second;
}

void SparseTiles::put(const adreno::Tile &tile, TilePlace place) {
    if (place.memory) _places[key(tile)] = place;
    else _places.erase(key(tile));
    _changed.push_back(tile);
}

void SparseTiles::bind(adreno::Queue *queue) {
    const uint32_t pagesPerTile = uint32_t(tileBytes / adreno::pageBytes);
    adreno::Device *gpu = _addresses->_device->_gpu;
    std::ranges::sort(_changed, {}, key);
    _changed.erase(std::ranges::unique(_changed, {}, key).begin(), _changed.end());
    std::map<AdrenoMemory *, std::vector<adreno::PageBinding>> pages;               // by the memory they get
    for (const adreno::Tile &tile : _changed) {
        const TilePlace place = placeOf(tile);
        std::vector<adreno::PageBinding> &its = pages[place.memory];
        const uint32_t from = place.tile * pagesPerTile;
        if (_image) adreno::addPages(gpu, _image, uint32_t(tileBytes), tile, from, &its);
        else for (uint32_t i = 0; i < pagesPerTile; i++) its.push_back({tile.x * pagesPerTile + i, from + i});
    }
    _changed.clear();
    for (auto &[memory, its] : pages)
        if (!adreno::bindPages(gpu, queue, _addresses->_allocation, memory ? &memory->_allocation : nullptr, std::move(its)))
            logRefusal(@"memory for the tiles of a sparse resource");
}

void SparseTiles::takeAll(std::vector<uint32_t> *tiles) {
    for (const auto &[tile, place] : _places) tiles->push_back(place.tile);
    _places.clear();
}
