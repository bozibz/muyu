// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Transfers.h"
#import "CounterSamples.h"
#import "IndirectCommands.h"

#include <algorithm>

namespace {

VkOffset3D offset(MTLOrigin origin) { return {int32_t(origin.x), int32_t(origin.y), int32_t(origin.z)}; }
VkExtent3D extent(MTLSize size) { return {uint32_t(size.width), uint32_t(size.height), uint32_t(size.depth)}; }

// Whether texels can be moved in and out as they are.
bool isPlain(AdrenoTexture *texture) { return texture->_image && texture->_format == format::info(texture->_shape.pixelFormat).format; }

// The part of a texture that a copy with OPTIONS moves, and the bytes of its texels or blocks.
struct Part {
    VkImageAspectFlags aspects;
    NSUInteger bytes;                                  // zero: they have no layout a buffer could hold
};
Part partOf(AdrenoTexture *texture, MTLBlitOption options) {
    const VkImageAspectFlags all = texture->_aspects;
    if (all == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
        if (options & MTLBlitOptionDepthFromDepthStencil) return {VK_IMAGE_ASPECT_DEPTH_BIT, sizeof(float)};
        if (options & MTLBlitOptionStencilFromDepthStencil) return {VK_IMAGE_ASPECT_STENCIL_BIT, 1};
        return {all, 0};
    }
    return {all, format::info(texture->_shape.pixelFormat).blockBytes};
}

// SIZE texels from PLACE on in the buffer that a texture buffer shows, or no buffer for a texture with an image.
struct Texels {
    AdrenoBuffer *buffer;
    NSUInteger offset, bytes;
};
Texels texelsOf(const Transfers::Place &place, MTLSize size) {
    AdrenoTexture *texture = place.texture;
    if (texture->_shape.type != MTLTextureTypeTextureBuffer) return {};
    const NSUInteger texelBytes = format::info(texture->_shape.pixelFormat).blockBytes;
    return {(AdrenoBuffer *)texture.buffer, texture.bufferOffset + place.origin.x * texelBytes, size.width * texelBytes};
}

// Describes a copy between PLACE and ROWS; false when rows have no such layout.
bool describe(const Transfers::Place &place, const Transfers::Rows &rows, MTLSize size, MTLBlitOption options, VkBufferImageCopy *region) {
    if (!isPlain(place.texture)) return false;
    const Part part = partOf(place.texture, options);
    const format::Info &info = format::info(place.texture->_shape.pixelFormat);
    const NSUInteger bytesPerImage = size.depth == 1 ? 0 : rows.bytesPerImage;             // for which clients then give any value
    if (!part.bytes || rows.bytesPerRow % part.bytes || (rows.bytesPerRow && bytesPerImage % rows.bytesPerRow)) return false;
    VkImageSubresourceLayers layers = [place.texture layersOfLevel:place.level slice:place.slice count:1];
    layers.aspectMask = part.aspects;
    *region = {
        .bufferRowLength = uint32_t(rows.bytesPerRow / part.bytes * info.blockWidth),
        .bufferImageHeight = rows.bytesPerRow ? uint32_t(bytesPerImage / rows.bytesPerRow * info.blockHeight) : 0,
        .imageSubresource = layers,
        .imageOffset = offset(place.origin),
        .imageExtent = extent(size),
    };
    return true;
}

}  // namespace

void Transfers::refresh(AdrenoResource *resource, bool written) {
    if (![resource isKindOfClass:AdrenoTexture.class] || !((AdrenoTexture *)resource)->_copied) return;
    if (!_copies.add((AdrenoTexture *)resource, written)) return;
    [(AdrenoTexture *)resource refreshIn:_recording];
    _recording.hazards.beginScope();
}

// Puts a copy from SOURCE to DESTINATION after everything it depends on.
void Transfers::order(AdrenoResource *source, AdrenoResource *destination) {
    _recording.invalidateComputePipeline();
    refresh(source, false);
    refresh(destination, true);
    if (source) _recording.noteZeroInitNeeded(source->_memory);
    if (destination) _recording.noteZeroInitNeeded(destination->_memory);
    if (_serial) _recording.hazards.beginScope();
    if (source) {
        _recording.upkeep.retain(source);
        _recording.hazards.access(source->_memory, bit(UnitTransfer), 0);
    }
    _recording.upkeep.retain(destination);
    _recording.hazards.access(destination->_memory, 0, bit(UnitTransfer));
    _recording.recordBarrier();
}

// ---- buffers

void Transfers::copy(AdrenoBuffer *source, NSUInteger sourceOffset, AdrenoBuffer *destination, NSUInteger destinationOffset, NSUInteger bytes) {
    const VkBufferCopy region = {sourceOffset, destinationOffset, bytes};
    if (bytes) copy(source, destination, {&region, 1});
}
void Transfers::copy(AdrenoBuffer *source, AdrenoBuffer *destination, std::span<const VkBufferCopy> regions) {
    order(source, destination);
    for (const auto &[from, to, bytes] : regions)
        adreno::copy(_recording.commands(), source->_address + from, destination->_address + to, bytes);
}

// Writes copies of PATTERN: the GPU fills whole words, and has the rest copied.
void Transfers::fill(AdrenoBuffer *buffer, NSRange range, uint32_t pattern) {
    if (!range.length) return;
    order(nil, buffer);
    VkCommandBuffer commands = _recording.commands();
    const NSUInteger begin = range.location, end = NSMaxRange(range);
    const NSUInteger firstWord = std::min((begin + 3) & ~NSUInteger(3), end), lastWord = std::max(end & ~NSUInteger(3), firstWord);
    if (lastWord > firstWord) adreno::fill(commands, {buffer->_address + firstWord, lastWord - firstWord}, pattern);
    for (const auto &[from, to] : {std::pair(begin, firstWord), std::pair(lastWord, end)})
        if (from != to) adreno::copy(commands, _recording.upkeep.copy(&pattern, sizeof pattern).address, buffer->_address + from, to - from);
}

// ---- textures

bool Transfers::copy(const Rows &source, const Place &destination, MTLSize size, MTLBlitOption options) {
    if (const Texels texels = texelsOf(destination, size); texels.buffer) {
        copy(source.buffer, source.offset, texels.buffer, texels.offset, texels.bytes);
        return true;
    }
    VkBufferImageCopy region;
    if (!describe(destination, source, size, options, &region)) return false;
    order(source.buffer, destination.texture);
    adreno::copy(_recording.commands(), source.buffer->_address + source.offset, destination.texture->_image, region);
    return true;
}
bool Transfers::copy(const Place &source, const Rows &destination, MTLSize size, MTLBlitOption options) {
    if (const Texels texels = texelsOf(source, size); texels.buffer) {
        copy(texels.buffer, texels.offset, destination.buffer, destination.offset, texels.bytes);
        return true;
    }
    VkBufferImageCopy region;
    if (!describe(source, destination, size, options, &region)) return false;
    order(source.texture, destination.buffer);
    adreno::copy(_recording.commands(), source.texture->_image, destination.buffer->_address + destination.offset, region);
    return true;
}

void Transfers::copy(AdrenoTexture *source, AdrenoTexture *destination, const VkImageCopy *regions, uint32_t count) {
    order(source, destination);
    vkCmdCopyImage(_recording.commands(), source->_image, VK_IMAGE_LAYOUT_GENERAL, destination->_image, VK_IMAGE_LAYOUT_GENERAL,
                   count, regions);
}
bool Transfers::copy(const Place &source, const Place &destination, MTLSize size) {
    if (!isPlain(source.texture) || !isPlain(destination.texture)) return false;
    const VkImageCopy region = {
        [source.texture layersOfLevel:source.level slice:source.slice count:1], offset(source.origin),
        [destination.texture layersOfLevel:destination.level slice:destination.slice count:1], offset(destination.origin), extent(size),
    };
    copy(source.texture, destination.texture, &region, 1);
    return true;
}
bool Transfers::copy(const Place &source, const Place &destination, NSUInteger slices, NSUInteger levels) {
    if (!isPlain(source.texture) || !isPlain(destination.texture)) return false;
    constexpr NSUInteger kStackRegions = 16;
    VkImageCopy stackRegions[kStackRegions];
    std::vector<VkImageCopy> heapRegions;
    VkImageCopy *dst = stackRegions;
    if (levels > kStackRegions) {
        heapRegions.resize(levels);
        dst = heapRegions.data();
    }
    for (NSUInteger i = 0; i < levels; i++)
        dst[i] = {
            [source.texture layersOfLevel:source.level + i slice:source.slice count:slices], {0, 0, 0},
            [destination.texture layersOfLevel:destination.level + i slice:destination.slice count:slices], {0, 0, 0},
            extent(source.texture->_shape.sizeOfLevel(source.level + i)),
        };
    copy(source.texture, destination.texture, dst, uint32_t(levels));
    return true;
}
// From the first level of each that has the size of the other's first.
bool Transfers::copy(AdrenoTexture *source, AdrenoTexture *destination) {
    const TextureShape &from = source->_shape, &to = destination->_shape;
    NSUInteger sourceLevel = 0, destinationLevel = 0;
    while (sourceLevel + 1 < from.levels && from.sizeOfLevel(sourceLevel).width > to.width) sourceLevel++;
    while (destinationLevel + 1 < to.levels && to.sizeOfLevel(destinationLevel).width > from.width) destinationLevel++;
    return copy({source, 0, sourceLevel, {}}, {destination, 0, destinationLevel, {}}, std::min(from.slices(), to.slices()),
                std::min(from.levels - sourceLevel, to.levels - destinationLevel));
}

void Transfers::generateMipmaps(AdrenoTexture *texture) {
    const NSUInteger slices = texture->_shape.slices();
    for (NSUInteger level = 1; level < texture->_shape.levels; level++) {
        const MTLSize from = texture->_shape.sizeOfLevel(level - 1), to = texture->_shape.sizeOfLevel(level);
        if (level > 1) _recording.hazards.beginScope();            // each is made from the one before
        order(texture, texture);
        const VkImageBlit region = {
            [texture layersOfLevel:level - 1 slice:0 count:slices],
            {{0, 0, 0}, {int32_t(from.width), int32_t(from.height), int32_t(from.depth)}},
            [texture layersOfLevel:level slice:0 count:slices],
            {{0, 0, 0}, {int32_t(to.width), int32_t(to.height), int32_t(to.depth)}},
        };
        vkCmdBlitImage(_recording.commands(), texture->_image, VK_IMAGE_LAYOUT_GENERAL, texture->_image, VK_IMAGE_LAYOUT_GENERAL, 1, &region,
                       VK_FILTER_LINEAR);
    }
}

// ---- indirect command buffers

// Copies ROWS, one to each of COUNT commands of DESTINATION.
void Transfers::copyRows(const adreno::CopiedRows &rows, uint32_t words, NSUInteger count, AdrenoIndirectCommands *source,
                         AdrenoIndirectCommands *destination) {
    if (_serial) _recording.hazards.beginScope();
    _recording.upkeep.retain(source);
    _recording.upkeep.retain(destination);
    const uint64_t record = _recording.upkeep.copy(&rows, sizeof rows).address;
    _recording.step(adreno::Step::Copy, record, words, uint32_t(count), {source ? source->_memory : nil}, destination->_memory);
}

bool Transfers::reset(AdrenoIndirectCommands *commands, NSRange range) {
    [commands forget:range];
    if (NSMaxRange(range) > commands.size) return false;
    const shader::Commands &layout = commands->_layout;
    if (!range.length) return true;
    const Slice nothing = _recording.upkeep.allocate(layout.workWords * sizeof(uint32_t));
    adreno::clearWork(layout, static_cast<uint32_t *>(nothing.contents));
    copyRows({
        .from = nothing.address,
        .to = [commands addressOfCommand:range.location] + layout.work,
        .bytesPerRowTo = layout.stride,
    }, layout.workWords, range.length, nil, commands);
    return true;
}
bool Transfers::copy(AdrenoIndirectCommands *source, NSRange range, AdrenoIndirectCommands *destination, NSUInteger index) {
    const shader::Commands &layout = source->_layout;
    if (NSMaxRange(range) > source.size || index + range.length > destination.size || !layout.isLike(destination->_layout)) return false;
    [destination recall:range of:source at:index];
    if (!range.length) return true;
    copyRows({
        .from = [source addressOfCommand:range.location] + layout.copied,
        .to = [destination addressOfCommand:index] + layout.copied,
        .bytesPerRowFrom = layout.stride,
        .bytesPerRowTo = layout.stride,
    }, (layout.stride - layout.copied) / sizeof(uint32_t), range.length, source, destination);
    return true;
}

// ---- counters

bool Transfers::resolve(AdrenoCounterSampleBuffer *samples, NSRange range, AdrenoBuffer *destination, NSUInteger offset) {
    if (!samples || !destination || ![samples->_heap has:range] || offset % _recording.device.limits->minConstantBufferAlignmentBytes) return false;
    if (offset > destination->_length || range.length > (destination->_length - offset) / sizeof(MTLCounterResultTimestamp)) return false;
    if (!range.length) return true;
    if (_serial) _recording.hazards.beginScope();
    _recording.upkeep.retain(destination);
    _recording.hazards.access(destination->_memory, 0, bit(UnitCompute));
    [samples->_heap resolve:range to:destination->_address + offset in:_recording];
    return true;
}
