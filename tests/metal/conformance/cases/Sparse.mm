// SPDX-License-Identifier: BSD-2-Clause-Patent
// Memory that comes and goes tile by tile: where there is none, reads find zero and writes are lost.
#import "../Metal4.h"

namespace {

using Tiles = bool (^)(NSUInteger x, NSUInteger y);

void requireSparseSupport() {
    if (@available(macOS 26.4, *)) {
        if (!device.supportsPlacementSparse) refused(@"supportsPlacementSparse is NO");
    }
}

id<MTLHeap> sparseHeap(NSUInteger tiles, MTLSparsePageSize page = MTLSparsePageSize16) {
    requireSparseSupport();
    MTLHeapDescriptor *descriptor = [MTLHeapDescriptor new];
    descriptor.type = MTLHeapTypeSparse;
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.hazardTrackingMode = MTLHazardTrackingModeTracked;
    descriptor.sparsePageSize = page;
    descriptor.size = tiles * [device sparseTileSizeInBytesForSparsePageSize:page];
    id<MTLHeap> heap = [device newHeapWithDescriptor:descriptor];
    require(heap, @"no sparse heap of %lu tiles", tiles);
    return heap;
}
id<MTLTexture> sparse(id<MTLHeap> heap, MTLTextureDescriptor *descriptor) {
    descriptor.storageMode = MTLStorageModePrivate;
    id<MTLTexture> made = [heap newTextureWithDescriptor:descriptor];
    require(made, @"no sparse texture of pixel format %lu", descriptor.pixelFormat);
    require(made.isSparse, @"a texture of a sparse heap says it is not sparse");
    return made;
}
MTLSize tileOf(MTLTextureDescriptor *of, MTLSparsePageSize page = MTLSparsePageSize16) {
    const MTLSize tile = [device sparseTileSizeWithTextureType:of.textureType
                                                   pixelFormat:of.pixelFormat
                                                   sampleCount:of.sampleCount
                                                sparsePageSize:page];
    require(tile.width && tile.height && tile.depth, @"no tile size for pixel format %lu", of.pixelFormat);
    return tile;
}
// So many tiles, and levels until the last is one texel or LEVELS are there.
MTLTextureDescriptor *inTiles(NSUInteger across, NSUInteger down, NSUInteger levels = 1, MTLSparsePageSize page = MTLSparsePageSize16) {
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatR32Uint, 1, 1, anyUse);
    const MTLSize tile = tileOf(descriptor, page);
    descriptor.width = across * tile.width;
    descriptor.height = down * tile.height;
    descriptor.mipmapLevelCount = std::min<NSUInteger>(levels, NSUInteger(std::log2(std::max(descriptor.width, descriptor.height))) + 1);
    return descriptor;
}

void change(id<MTLCommandBuffer> commands, void (^with)(id<MTLResourceStateCommandEncoder>)) {
    id<MTLResourceStateCommandEncoder> encoder = [commands resourceStateCommandEncoder];
    require(encoder, @"no resource state encoder");
    with(encoder);
    [encoder endEncoding];
}
void change(void (^with)(id<MTLResourceStateCommandEncoder>)) {
    submit(^(id<MTLCommandBuffer> commands) { change(commands, with); });
}
void map(id<MTLTexture> image, MTLRegion region, NSUInteger level = 0, NSUInteger slice = 0) {
    change(^(id<MTLResourceStateCommandEncoder> encoder) {
        [encoder updateTextureMapping:image mode:MTLSparseTextureMappingModeMap region:region mipLevel:level slice:slice];
    });
}

// Every texel of R32Uint its own number, never zero.
uint32_t number(uint32_t seed, NSUInteger x, NSUInteger y) { return seed << 24 | uint32_t(y) << 12 | uint32_t(x) | 0x800000; }
std::vector<uint32_t> numbers(uint32_t seed, NSUInteger width, NSUInteger height) {
    std::vector<uint32_t> all;
    for (NSUInteger y = 0; y < height; y++)
        for (NSUInteger x = 0; x < width; x++) all.push_back(number(seed, x, y));
    return all;
}
NSUInteger at(NSUInteger size, NSUInteger level) { return std::max<NSUInteger>(size >> level, 1); }
void number(id<MTLTexture> image, uint32_t seed, NSUInteger level = 0, NSUInteger slice = 0) {
    fill(image, numbers(seed, at(image.width, level), at(image.height, level)).data(), 4, level, slice);
}
// The numbers of SEED in the tiles that have memory, and zero in the others.
void expectNumbers(const std::vector<uint32_t> &seen, NSUInteger width, MTLSize tile, uint32_t seed, NSString *what, Tiles there) {
    for (NSUInteger i = 0; i < seen.size(); i++) {
        const NSUInteger x = i % width, y = i / width;
        const uint32_t wanted = there(x / tile.width, y / tile.height) ? number(seed, x, y) : 0;
        if (seen[i] != wanted) return mismatch(@"%@: texel (%lu, %lu) is %#x, not %#x", what, x, y, seen[i], wanted);
    }
}
void expectNumbers(id<MTLTexture> image, MTLSize tile, uint32_t seed, NSString *what, Tiles there, NSUInteger level = 0) {
    expectNumbers(read<uint32_t>(image, level), at(image.width, level), tile, seed, what, there);
}

}  // namespace

CASE("sparse.sizes") {
    id<MTLHeap> heap = sparseHeap(8);
    const std::pair<MTLPixelFormat, NSUInteger> formats[] = {
        {MTLPixelFormatR8Unorm, 1},     {MTLPixelFormatRG8Unorm, 2},     {MTLPixelFormatRGBA8Unorm, 4},
        {MTLPixelFormatRGBA16Float, 8}, {MTLPixelFormatRGBA32Float, 16}, {MTLPixelFormatDepth32Float, 4},
    };
    const std::pair<MTLSparsePageSize, NSUInteger> pages[] = {
        {MTLSparsePageSize16, 16384}, {MTLSparsePageSize64, 65536}, {MTLSparsePageSize256, 262144}};
    for (const auto &[page, bytes] : pages) {
        expect([device sparseTileSizeInBytesForSparsePageSize:page] == bytes, @"a tile has %lu bytes, not %lu",
               [device sparseTileSizeInBytesForSparsePageSize:page], bytes);
        for (const auto &[format, texel] : formats) {
            const MTLSize tile = [device sparseTileSizeWithTextureType:MTLTextureType2D pixelFormat:format sampleCount:1 sparsePageSize:page];
            expect(tile.width * tile.height * tile.depth * texel == bytes, @"format %lu: %lux%lux%lu texels are not %lu bytes", format, tile.width,
                   tile.height, tile.depth, bytes);
        }
    }
    const MTLSize tile = MTLSizeMake(64, 32, 1);
    const MTLRegion pixels = MTLRegionMake2D(60, 32, 70, 33);
    MTLRegion outward, inward, back;
    const auto convert = [&](MTLRegion *tiles, MTLSparseTextureRegionAlignmentMode mode) {
        [device convertSparsePixelRegions:&pixels toTileRegions:tiles withTileSize:tile alignmentMode:mode numRegions:1];
    };
    convert(&outward, MTLSparseTextureRegionAlignmentModeOutward);
    convert(&inward, MTLSparseTextureRegionAlignmentModeInward);
    [device convertSparseTileRegions:&outward toPixelRegions:&back withTileSize:tile numRegions:1];
    const auto is = [](MTLRegion region, MTLRegion wanted) { return !memcmp(&region, &wanted, sizeof region); };
    expect(is(outward, MTLRegionMake2D(0, 1, 3, 2)), @"a region outward is not its tiles");
    expect(is(inward, MTLRegionMake2D(1, 1, 1, 1)), @"a region inward is not its tiles");
    expect(is(back, MTLRegionMake2D(0, 32, 192, 64)), @"tiles are not their pixels");

    id<MTLTexture> image = sparse(heap, inTiles(2, 2, 16)), plain = target(4, 4);
    expect(heap.type == MTLHeapTypeSparse && heap.size == 8 * 16384 && !heap.usedSize, @"a heap of %lu bytes uses %lu", heap.size, heap.usedSize);
    expect(image.heap == heap && image.sparseTextureTier == MTLTextureSparseTier1, @"not of its heap, or of tier %ld", image.sparseTextureTier);
    expect(image.firstMipmapInTail < image.mipmapLevelCount && image.tailSizeInBytes && image.tailSizeInBytes % 16384 == 0,
           @"the tail starts at level %lu and has %lu bytes", image.firstMipmapInTail, image.tailSizeInBytes);
    expect(!plain.isSparse && plain.sparseTextureTier == MTLTextureSparseTierNone, @"any texture is sparse");
}

CASE("sparse.mapped") {
    id<MTLHeap> heap = sparseHeap(16);
    MTLTextureDescriptor *descriptor = inTiles(5, 4);
    id<MTLTexture> image = sparse(heap, descriptor);
    const MTLSize tile = tileOf(descriptor);
    number(image, 1);
    expectNumbers(image, tile, 1, @"without memory", ^(NSUInteger, NSUInteger) { return false; });
    map(image, MTLRegionMake2D(1, 1, 3, 2));
    expect(heap.usedSize == 6 * 16384, @"six tiles are %lu bytes", heap.usedSize);
    number(image, 2);
    expectNumbers(image, tile, 2, @"six tiles", ^bool(NSUInteger x, NSUInteger y) { return x >= 1 && x < 4 && y >= 1 && y < 3; });
    // Memory for what has some keeps it, and what loses it leaves the others alone.
    change(^(id<MTLResourceStateCommandEncoder> encoder) {
        [encoder updateTextureMapping:image mode:MTLSparseTextureMappingModeMap region:MTLRegionMake2D(1, 1, 3, 2) mipLevel:0 slice:0];
        [encoder updateTextureMapping:image mode:MTLSparseTextureMappingModeUnmap region:MTLRegionMake2D(2, 0, 1, 4) mipLevel:0 slice:0];
    });
    expect(heap.usedSize == 4 * 16384, @"four tiles are %lu bytes", heap.usedSize);
    const Tiles four = ^bool(NSUInteger x, NSUInteger y) { return (x == 1 || x == 3) && y >= 1 && y < 3; };
    expectNumbers(image, tile, 2, @"four of them", four);
    number(image, 3);
    expectNumbers(image, tile, 3, @"written again", four);
    const std::array corners = {MTLRegionMake2D(0, 0, 1, 1), MTLRegionMake2D(4, 3, 1, 1)};
    const std::array<NSUInteger, 2> zeros = {};
    change(^(id<MTLResourceStateCommandEncoder> encoder) {
        [encoder updateTextureMappings:image mode:MTLSparseTextureMappingModeMap regions:corners.data() mipLevels:zeros.data() slices:zeros.data()
                            numRegions:corners.size()];
    });
    number(image, 4);
    expectNumbers(image, tile, 4, @"and two corners", ^bool(NSUInteger x, NSUInteger y) { return four(x, y) || (!x && !y) || (x == 4 && y == 3); });
}

// What every tile without memory shows, of any program: whether it is still all zeros after shaders, copies and draws have written to it.
CASE("sparse.lost") {
    MTLTextureDescriptor *descriptor = inTiles(8, 8);
    id<MTLHeap> heap = sparseHeap(1);
    id<MTLTexture> written = sparse(heap, descriptor), other = sparse(heap, descriptor);
    const std::vector<uint32_t> ones(written.width * written.height, ~0u);
    const auto nothing = [](id<MTLTexture> image) { return std::ranges::all_of(read<uint32_t>(image), [](uint32_t texel) { return !texel; }); };
    id<MTLComputePipelineState> state = kernel(@R"metal(
kernel void run(texture2d<uint, access::write> image [[texture(0)]], texture2d<uint, access::read> other [[texture(1)]],
                device atomic_uint &found [[buffer(0)]], uint2 at [[thread_position_in_grid]]) {
    image.write(~0u, at);
    if (other.read(at).x) atomic_fetch_add_explicit(&found, 1, memory_order_relaxed);
}
)metal");
    constexpr size_t rounds = 8;
    id<MTLBuffer> found = buffer(rounds * 4);
    compute(^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setComputePipelineState:state];
        for (size_t round = 0; round < rounds; round++) {  // each reads what the one before has written, while the caches still know it
            [encoder setBuffer:found offset:round * 4 atIndex:0];
            [encoder setTexture:round % 2 ? written : other atIndex:0];
            [encoder setTexture:round % 2 ? other : written atIndex:1];
            [encoder dispatchThreads:MTLSizeMake(written.width, written.height, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        }
    });
    for (size_t round = 0; round < rounds; round++) {
        const uint32_t texels = contents<uint32_t>(found)[round];
        expect(!texels, @"dispatch %zu finds something in %u texels without memory", round, texels);
    }
    expect(nothing(written) && nothing(other), @"what a shader writes to no memory stays somewhere");
    fill(written, ones.data(), 4);
    expect(nothing(written) && nothing(other), @"what is copied to no memory stays somewhere");
    render(passTo(written, MTLClearColorMake(~0u, 0, 0, 0)), ^(id<MTLRenderCommandEncoder>) {});
    expect(nothing(written) && nothing(other), @"what a pass clears without memory stays somewhere");
    // The same page is behind the tiles of every process.
    Partner partner("lookForWhatOthersWrote");
    partner.channel.send(1);
    expect(!partner.channel.receive(), @"another process sees what this one wrote to no memory");
    partner.finish();
}
PARTNER(lookForWhatOthersWrote) {
    channel.receive();
    id<MTLTexture> image = sparse(sparseHeap(1), inTiles(8, 8));
    const std::vector<uint32_t> seen = read<uint32_t>(image);
    channel.send(uint64_t(std::ranges::count_if(seen, [](uint32_t texel) { return texel != 0; })));
}

CASE("sparse.tail") {
    id<MTLHeap> heap = sparseHeap(64);
    MTLTextureDescriptor *descriptor = inTiles(4, 4, 16);
    id<MTLTexture> image = sparse(heap, descriptor);
    const NSUInteger tail = image.firstMipmapInTail, last = image.mipmapLevelCount - 1;
    const MTLSize tile = tileOf(descriptor);
    map(image, MTLRegionMake2D(0, 0, 1, 1), last);         // one of its levels brings them all
    expect(heap.usedSize == image.tailSizeInBytes, @"the tail has %lu bytes and takes %lu", image.tailSizeInBytes, heap.usedSize);
    for (NSUInteger level = 0; level <= last; level++) number(image, uint32_t(level + 1), level);
    for (NSUInteger level = 0; level <= last; level++)
        expectNumbers(image, tile, uint32_t(level + 1), [NSString stringWithFormat:@"level %lu", level],
                      ^bool(NSUInteger, NSUInteger) { return level >= tail; }, level);
}

CASE("sparse.indirect") {
    // A shader decides which tiles get memory, and the same command buffer writes them.
    id<MTLHeap> heap = sparseHeap(8);
    MTLTextureDescriptor *descriptor = inTiles(4, 2);
    id<MTLTexture> image = sparse(heap, descriptor);
    id<MTLComputePipelineState> state = kernel(@R"metal(
struct Mapping { uint x, y, z, width, height, depth, level, slice; };
kernel void run(device uint *count [[buffer(0)]], device Mapping *all [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    all[i] = Mapping{i * 2 + 1, i, 0, 1, 1, 1, 0, 0};
    if (i == 0) *count = 2;
}
)metal");
    const NSUInteger offset = 64;
    id<MTLBuffer> arguments = buffer(offset + 4 + 3 * sizeof(MTLMapIndirectArguments), MTLResourceStorageModePrivate);
    id<MTLBuffer> source = buffer(numbers(5, image.width, image.height));
    submit(^(id<MTLCommandBuffer> commands) {
        id<MTLComputeCommandEncoder> compute = [commands computeCommandEncoder];
        [compute setComputePipelineState:state];
        [compute setBuffer:arguments offset:offset atIndex:0];
        [compute setBuffer:arguments offset:offset + 4 atIndex:1];
        [compute dispatchThreads:MTLSizeMake(3, 1, 1) threadsPerThreadgroup:MTLSizeMake(3, 1, 1)];
        [compute endEncoding];
        change(commands, ^(id<MTLResourceStateCommandEncoder> encoder) {
            [encoder updateTextureMapping:image mode:MTLSparseTextureMappingModeMap indirectBuffer:arguments indirectBufferOffset:offset];
        });
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit copyFromBuffer:source sourceOffset:0 sourceBytesPerRow:image.width * 4 sourceBytesPerImage:source.length
                  sourceSize:MTLSizeMake(image.width, image.height, 1) toTexture:image destinationSlice:0 destinationLevel:0
           destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
    });
    expectNumbers(image, tileOf(descriptor), 5, @"two tiles", ^bool(NSUInteger x, NSUInteger y) { return x == y * 2 + 1; });
}

CASE("sparse.moved") {
    id<MTLHeap> heap = sparseHeap(8);
    MTLTextureDescriptor *descriptor = inTiles(4, 1);
    const MTLSize tile = tileOf(descriptor);
    id<MTLTexture> from = sparse(heap, descriptor), to = sparse(heap, descriptor);
    map(from, MTLRegionMake2D(0, 0, 3, 1));
    map(to, MTLRegionMake2D(1, 0, 1, 1));
    number(from, 6);
    number(to, 7);
    change(^(id<MTLResourceStateCommandEncoder> encoder) {
        [encoder moveTextureMappingsFromTexture:from sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(3, 1, 1)
                                      toTexture:to destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    });
    expect(heap.usedSize == 4 * 16384, @"a move changes what the heap has given to %lu bytes", heap.usedSize);
    expectNumbers(from, tile, 6, @"the tile whose place was taken", ^bool(NSUInteger x, NSUInteger) { return x == 1; });
    const std::vector<uint32_t> seen = read<uint32_t>(to);
    for (NSUInteger x = 0; x < to.width; x += tile.width / 2) {
        const NSUInteger at = x / tile.width;
        const uint32_t wanted = at == 1 ? number(7, x, 3) : at == 3 ? 0 : number(6, x, 3);
        expect(seen[3 * to.width + x] == wanted, @"texel (%lu, 3) is %#x, not %#x", x, seen[3 * to.width + x], wanted);
    }
}

CASE("sparse.kinds") {
    struct Kind {
        NSString *name;
        MTLTextureType type;
        MTLPixelFormat format;
        NSUInteger bytes, images;                          // slices or planes
        MTLSparsePageSize page;
    };
    const Kind kinds[] = {
        {@"an array", MTLTextureType2DArray, MTLPixelFormatR32Uint, 4, 5, MTLSparsePageSize16},
        {@"a cube", MTLTextureTypeCube, MTLPixelFormatRG32Uint, 8, 6, MTLSparsePageSize16},
        {@"a volume", MTLTextureType3D, MTLPixelFormatR32Uint, 4, 5, MTLSparsePageSize16},
        {@"small texels", MTLTextureType2DArray, MTLPixelFormatR8Uint, 1, 2, MTLSparsePageSize64},
        {@"large texels", MTLTextureType2DArray, MTLPixelFormatRGBA32Uint, 16, 2, MTLSparsePageSize64},
        {@"large pages", MTLTextureType2DArray, MTLPixelFormatRG16Uint, 4, 2, MTLSparsePageSize256},
    };
    for (const Kind &kind : kinds) {
        MTLTextureDescriptor *descriptor = [MTLTextureDescriptor new];
        descriptor.textureType = kind.type;
        descriptor.pixelFormat = kind.format;
        descriptor.usage = MTLTextureUsageShaderRead;
        const MTLSize tile = tileOf(descriptor, kind.page);
        const bool volume = kind.type == MTLTextureType3D;
        descriptor.width = tile.width * 2;
        descriptor.height = kind.type == MTLTextureTypeCube ? descriptor.width : tile.height * 2;
        if (volume) descriptor.depth = kind.images;
        if (kind.type == MTLTextureType2DArray) descriptor.arrayLength = kind.images;
        id<MTLTexture> image = sparse(sparseHeap(4, kind.page), descriptor);
        const NSUInteger one = kind.images - 2;            // the image that gets a tile
        MTLRegion region = MTLRegionMake2D(1, 1, 1, 1);
        if (volume) region.origin.z = one;
        map(image, region, 0, volume ? 0 : one);
        const NSUInteger row = image.width * kind.bytes, size = row * image.height * (volume ? kind.images : 1);
        std::vector<uint8_t> bytes(size);
        for (NSUInteger i = 0; i < size; i++) bytes[i] = uint8_t(i * 31 + i / row * 7) | 1;
        for (NSUInteger slice = 0; slice < (volume ? 1 : kind.images); slice++) fill(image, bytes.data(), kind.bytes, 0, slice);
        for (NSUInteger slice = 0; slice < (volume ? 1 : kind.images); slice++) {
            NSData *seen = bytesOf(image, kind.bytes, 0, slice);
            for (NSUInteger i = 0; i < size; i++) {
                const NSUInteger x = i % row / kind.bytes, y = i / row % image.height, plane = volume ? i / row / image.height : slice;
                const uint8_t wanted = plane == one && x / tile.width == 1 && y / tile.height == 1 ? bytes[i] : 0;
                const uint8_t found = static_cast<const uint8_t *>(seen.bytes)[i];
                if (found == wanted) continue;
                mismatch(@"%@: byte %lu of (%lu, %lu) of image %lu is %#x, not %#x", kind.name, i % kind.bytes, x, y, plane, found, wanted);
                break;
            }
        }
    }
}

CASE("sparse.drawn") {
    // Colour, depth and samples, each with memory for tiles of its own.
    id<MTLHeap> heap = sparseHeap(64);
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatRGBA8Unorm, 256, 256, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    MTLTextureDescriptor *deep = [descriptor copy], *many = [descriptor copy];
    deep.pixelFormat = MTLPixelFormatDepth32Float;
    many.textureType = MTLTextureType2DMultisample;
    many.sampleCount = 4;
    id<MTLTexture> color = sparse(heap, descriptor), depth = sparse(heap, deep), multisampled = sparse(heap, many);
    const MTLSize colorTile = tileOf(descriptor), depthTile = tileOf(deep), samplesTile = tileOf(many);
    map(color, MTLRegionMake2D(1, 0, 1, 2));
    map(depth, MTLRegionMake2D(0, 1, 2, 1));
    map(multisampled, MTLRegionMake2D(1, 1, 2, 1));
    NSString *source = @R"metal(
vertex float4 v(uint i [[vertex_id]]) { return cover(i, 0.25); }
fragment float4 f() { return float4(1, 0, 1, 1); }
)metal";
    id<MTLRenderPipelineState> plain = pipeline(source, ^(MTLRenderPipelineDescriptor *pipeline) {
        pipeline.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pipeline.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    });
    id<MTLRenderPipelineState> sampled = pipeline(source, ^(MTLRenderPipelineDescriptor *pipeline) {
        pipeline.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pipeline.rasterSampleCount = 4;
    });
    render(withDepth(passTo(color, MTLClearColorMake(0, 1, 0, 1)), depth, 1), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:plain];
        // Where depth has no memory, a test's outcome would depend on whether the pass keeps depth on the chip.
        [encoder setDepthStencilState:depthTest(MTLCompareFunctionAlways, true)];
        [encoder setScissorRect:{0, 0, 256, 200}];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    render(passTo(multisampled), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:sampled];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    const auto has = [](MTLSize tile, MTLRegion tiles, int x, int y) {
        const NSUInteger across = NSUInteger(x) / tile.width, down = NSUInteger(y) / tile.height;
        return across - tiles.origin.x < tiles.size.width && down - tiles.origin.y < tiles.size.height;            // of unsigned numbers
    };
    expectPixels(color, @"colour", ^Color(int x, int y) {
        if (!has(colorTile, MTLRegionMake2D(1, 0, 1, 2), x, y)) return {};
        return y < 200 ? Color{1, 0, 1, 1} : Color{0, 1, 0, 1};
    });
    const std::vector<float> deeps = depths(depth);
    for (int i = 0; i < 256 * 256; i++) {
        const float wanted = !has(depthTile, MTLRegionMake2D(0, 1, 2, 1), i % 256, i / 256) ? 0 : i / 256 < 200 ? 0.25f : 1;
        if (deeps[size_t(i)] != wanted) {
            mismatch(@"depth at (%d, %d) is %g, not %g", i % 256, i / 256, deeps[size_t(i)], wanted);
            break;
        }
    }
    id<MTLBuffer> out = buffer(256 * 256 * sizeof(Color));
    dispatch(kernel(@R"metal(
kernel void run(texture2d_ms<float> image [[texture(0)]], device float4 *out [[buffer(0)]], uint2 at [[thread_position_in_grid]]) {
    out[at.y * 256 + at.x] = min(image.read(at, 0), image.read(at, 3));
}
)metal"), MTLSizeMake(256, 256, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setTexture:multisampled atIndex:0];
        [encoder setBuffer:out offset:0 atIndex:0];
    });
    const Color *first = contents<Color>(out);
    expectPixels({first, first + 256 * 256}, 256, @"samples",
                 ^Color(int x, int y) { return has(samplesTile, MTLRegionMake2D(1, 1, 2, 1), x, y) ? Color{1, 0, 1, 1} : Color{}; });
}

CASE("sparse.asked") {
    // A shader learns whether all texels of a lookup have memory.
    id<MTLHeap> heap = sparseHeap(8);
    MTLTextureDescriptor *descriptor = inTiles(3, 1);
    descriptor.pixelFormat = MTLPixelFormatR32Float;
    id<MTLTexture> image = sparse(heap, descriptor);
    const NSUInteger tile = tileOf(descriptor).width;
    map(image, MTLRegionMake2D(0, 0, 1, 1));
    map(image, MTLRegionMake2D(2, 0, 1, 1));
    fill(image, std::vector<float>(image.width * image.height, 3).data(), 4);
    id<MTLComputePipelineState> state = kernel(@R"metal(
struct Answer { float value[5]; uint resident[5]; };
kernel void run(texture2d<float> sampled [[texture(0)]], texture2d<float, access::read_write> stored [[texture(1)]],
                constant uint *columns [[buffer(0)]], device Answer *out [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    constexpr sampler nearest(filter::nearest), linear(filter::linear);
    const uint2 texel = uint2(columns[i], 9);
    const float2 size = float2(sampled.get_width(), sampled.get_height());
    const float2 corner = float2(texel) / size;                    // between this texel and the one before
    const sparse_color<float4> all[5] = {sampled.sparse_read(texel), stored.sparse_read(texel),
                                         sampled.sparse_sample(nearest, (float2(texel) + 0.5) / size),
                                         sampled.sparse_sample(linear, corner, level(0)), sampled.sparse_gather(linear, corner)};
    for (uint k = 0; k < 5; k++) {
        out[i].value[k] = all[k].value().x;
        out[i].resident[k] = all[k].resident();
    }
}
)metal");
    const std::vector<uint32_t> columns = {uint32_t(tile / 2), uint32_t(tile), uint32_t(tile + tile / 2), uint32_t(2 * tile), uint32_t(2 * tile + 5)};
    struct Answer {
        float value[5];
        uint32_t resident[5];
    };
    id<MTLBuffer> out = buffer(columns.size() * sizeof(Answer));
    dispatch(state, MTLSizeMake(columns.size(), 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setTexture:image atIndex:0];
        [encoder setTexture:image atIndex:1];
        [encoder setBuffer:buffer(columns) offset:0 atIndex:0];
        [encoder setBuffer:out offset:0 atIndex:1];
    });
    NSString *const names[] = {@"read", @"read of read_write", @"nearest", @"linear", @"gather"};
    for (size_t i = 0; i < columns.size(); i++) {
        for (size_t k = 0; k < 5; k++) {
            const auto has = [&](NSUInteger x) { return x / tile != 1; };
            const bool texel = has(columns[i]), both = texel && has(columns[i] - 1), resident = k < 3 ? texel : both;
            const Answer &answer = contents<Answer>(out)[i];
            expect(answer.resident[k] == resident, @"%@ at column %u says %u", names[k], columns[i], answer.resident[k]);
            if (k < 3 || both) expect(answer.value[k] == (texel ? 3 : 0), @"%@ at column %u finds %g", names[k], columns[i], answer.value[k]);
        }
    }
}

CASE("sparse.streamed") {
    // Four tiles of memory travel over a texture of 64 while the GPU uses them, each round without waiting for the last.
    constexpr NSUInteger rounds = 200, side = 8, all = side * side, kept = 4;
    id<MTLHeap> heap = sparseHeap(kept);
    MTLTextureDescriptor *descriptor = inTiles(side, side);
    id<MTLTexture> image = sparse(heap, descriptor);
    const MTLSize tile = tileOf(descriptor);
    const NSUInteger row = tile.width * 4, bytes = row * tile.height;
    const auto place = [&](NSUInteger round) { return MTLRegionMake2D(round % all % side, round % all / side, 1, 1); };
    const auto texels = [&](NSUInteger round) {
        const MTLRegion at = place(round);
        return MTLOriginMake(at.origin.x * tile.width, at.origin.y * tile.height, 0);
    };
    std::vector<id<MTLBuffer>> sources;
    for (uint32_t i = 0; i < 16; i++) sources.push_back(buffer(numbers(i + 1, tile.width, tile.height)));
    id<MTLBuffer> out = buffer(rounds * (kept + 1) * row);
    std::vector<id<MTLCommandBuffer>> submitted;
    for (NSUInteger round = 0; round < rounds; round++) {
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        change(commands, ^(id<MTLResourceStateCommandEncoder> encoder) {
            if (round >= kept)
                [encoder updateTextureMapping:image mode:MTLSparseTextureMappingModeUnmap region:place(round - kept) mipLevel:0 slice:0];
            [encoder updateTextureMapping:image mode:MTLSparseTextureMappingModeMap region:place(round) mipLevel:0 slice:0];
        });
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit copyFromBuffer:sources[round % 16] sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:bytes sourceSize:tile toTexture:image
            destinationSlice:0 destinationLevel:0 destinationOrigin:texels(round)];
        for (NSUInteger back = 0; back <= std::min(kept, round); back++)              // one row of what is there, and of what no longer is
            [blit copyFromTexture:image sourceSlice:0 sourceLevel:0 sourceOrigin:texels(round - back) sourceSize:MTLSizeMake(tile.width, 1, 1)
                         toBuffer:out destinationOffset:(round * (kept + 1) + back) * row destinationBytesPerRow:row destinationBytesPerImage:row];
        [blit endEncoding];
        [commands commit];
        submitted.push_back(commands);
    }
    for (id<MTLCommandBuffer> commands : submitted) {
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusCompleted, @"a round fails: %@", commands.error);
    }
    for (NSUInteger round = 0; round < rounds; round++)
        for (NSUInteger back = 0; back <= std::min(kept, round); back++)
            for (NSUInteger x = 0; x < tile.width; x++) {
                const uint32_t seen = contents<uint32_t>(out)[(round * (kept + 1) + back) * tile.width + x];
                const uint32_t wanted = back == kept ? 0 : number(uint32_t((round - back) % 16 + 1), x, 0);
                require(seen == wanted, @"round %lu, %lu before: texel %lu is %#x, not %#x", round, back, x, seen, wanted);
            }
}

CASE("sparse.refused") {
    // Too few tiles leave some without memory, and no more than that; what is not sparse gets none, and says so.
    id<MTLHeap> heap = sparseHeap(2);
    MTLTextureDescriptor *descriptor = inTiles(4, 1);
    id<MTLTexture> image = sparse(heap, descriptor);
    map(image, MTLRegionMake2D(0, 0, 4, 1));
    expect(heap.usedSize == heap.size, @"a full heap uses %lu bytes of %lu", heap.usedSize, heap.size);
    number(image, 8);
    expectNumbers(image, tileOf(descriptor), 8, @"two tiles of four", ^bool(NSUInteger x, NSUInteger) { return x < 2; });
    expect(![heap newBufferWithLength:4096 options:MTLResourceStorageModePrivate], @"a sparse heap makes a buffer");
    descriptor.placementSparsePageSize = MTLSparsePageSize(0);
    id<MTLTexture> plain = texture(descriptor);
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    change(commands, ^(id<MTLResourceStateCommandEncoder> encoder) {
        [encoder updateTextureMapping:plain mode:MTLSparseTextureMappingModeMap region:MTLRegionMake2D(0, 0, 1, 1) mipLevel:0 slice:0];
    });
    [commands commit];
    [commands waitUntilCompleted];
    expect(commands.status == MTLCommandBufferStatusError && commands.error.localizedDescription.length, @"a mapping of no sparse texture succeeds");
}

// ---- Metal 4, where the program places the memory

namespace {

constexpr NSUInteger page4 = 65536;                        // of MTLSparsePageSize64

id<MTLHeap> placementHeap(NSUInteger tiles) {
    requireSparseSupport();
    MTLHeapDescriptor *descriptor = [MTLHeapDescriptor new];
    descriptor.type = MTLHeapTypePlacement;
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.maxCompatiblePlacementSparsePageSize = MTLSparsePageSize64;
    descriptor.size = tiles * page4;
    id<MTLHeap> heap = [device newHeapWithDescriptor:descriptor];
    require(heap, @"no placement heap of %lu tiles", tiles);
    return used(heap);
}
id<MTLBuffer> sparseBuffer(NSUInteger tiles) {
    requireSparseSupport();
    id<MTLBuffer> made = [device newBufferWithLength:tiles * page4 options:MTLResourceStorageModePrivate placementSparsePageSize:MTLSparsePageSize64];
    require(made && made.sparseBufferTier == MTLBufferSparseTier1, @"no sparse buffer of %lu tiles", tiles);
    return used(made);
}

struct Step {
    bool writes;                                           // SEED + index into the words of BUFFER, or its words to where OUT is
    id<MTLBuffer> buffer;
    uint32_t seed;
    id<MTLBuffer> out;
};
// One after the other in one command buffer, with a barrier for memory that has several addresses between two.
void perform(const std::vector<Step> &steps) {
    static id<MTLLibrary> functions = library(@R"metal(
kernel void put(device uint *words [[buffer(0)]], constant uint &seed [[buffer(1)]], uint i [[thread_position_in_grid]]) { words[i] = seed + i; }
kernel void get(const device uint *words [[buffer(0)]], device uint *out [[buffer(1)]], uint i [[thread_position_in_grid]]) { out[i] = words[i]; }
)metal");
    static id<MTLComputePipelineState> put = made(named(functions, @"put")), get = made(named(functions, @"get"));
    std::vector<uint32_t> seeds;
    for (const Step &step : steps) seeds.push_back(step.seed);
    id<MTLBuffer> constants = usedBuffer(seeds);
    id<MTL4ArgumentTable> arguments = table(2);
    run(^(id<MTL4CommandBuffer> commands) {
        id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder barrierAfterQueueStages:MTLStageResourceState beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
        [encoder setArgumentTable:arguments];
        for (size_t i = 0; i < steps.size(); i++) {
            [encoder setComputePipelineState:steps[i].writes ? put : get];
            [arguments setAddress:steps[i].buffer.gpuAddress atIndex:0];
            [arguments setAddress:steps[i].writes ? constants.gpuAddress + i * 4 : steps[i].out.gpuAddress atIndex:1];
            [encoder dispatchThreads:MTLSizeMake(steps[i].buffer.length / 4, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [encoder barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                             visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
        }
        [encoder endEncoding];
    });
}
// WANTED of a tile is what its first word is, the others counting on, or zero for no memory.
void expectWords(id<MTLBuffer> out, NSString *what, const std::vector<uint32_t> &wanted) {
    for (size_t i = 0; i < wanted.size() * page4 / 4; i++) {
        const uint32_t first = wanted[i / (page4 / 4)], word = first ? first + uint32_t(i % (page4 / 4)) : 0, seen = contents<uint32_t>(out)[i];
        if (seen != word) return mismatch(@"%@: word %zu of tile %zu is %#x, not %#x", what, i % (page4 / 4), i / (page4 / 4), seen, word);
    }
}

}  // namespace

CASE("sparse.metal4-buffer") {
    id<MTL4CommandQueue> queue = metal4().queue;
    id<MTLHeap> heap = placementHeap(6);
    id<MTLBuffer> one = sparseBuffer(4), two = sparseBuffer(4), out = used(buffer(4 * page4)), other = used(buffer(4 * page4));
    constexpr uint32_t words = page4 / 4;
    const auto tile = [](uint32_t seed, uint32_t index) { return seed + index * words; };
    const MTL4UpdateSparseBufferMappingOperation some[] = {{MTLSparseTextureMappingModeMap, NSMakeRange(0, 2), 3},
                                                           {MTLSparseTextureMappingModeMap, NSMakeRange(3, 1), 0}};
    [queue updateBufferMappings:one heap:heap operations:some count:2];
    perform({{true, one, 1 << 20, nil}, {false, one, 0, out}, {false, two, 0, other}});
    expectWords(out, @"three tiles", {tile(1 << 20, 0), tile(1 << 20, 1), 0, tile(1 << 20, 3)});
    expectWords(other, @"no tile", {0, 0, 0, 0});
    // The same memory at two addresses: what one writes the other reads.
    const MTL4CopySparseBufferMappingOperation copy = {NSMakeRange(0, 3), 1};
    [queue copyBufferMappingsFromBuffer:one toBuffer:two operations:&copy count:1];
    perform({{false, two, 0, other}, {true, two, 2 << 20, nil}, {false, one, 0, out}});
    expectWords(other, @"copied mappings", {0, tile(1 << 20, 0), tile(1 << 20, 1), 0});
    expectWords(out, @"written at the other address", {tile(2 << 20, 1), tile(2 << 20, 2), 0, tile(1 << 20, 3)});
    // Memory taken away stays where the copy put it, and other memory takes its place.
    const MTL4UpdateSparseBufferMappingOperation less[] = {{MTLSparseTextureMappingModeUnmap, NSMakeRange(1, 3), 0},
                                                           {MTLSparseTextureMappingModeMap, NSMakeRange(0, 1), 4}};
    [queue updateBufferMappings:one heap:heap operations:less count:2];
    perform({{false, one, 0, out}, {false, two, 0, other}});
    expectWords(out, @"another tile's memory", {tile(2 << 20, 2), 0, 0, 0});
    expectWords(other, @"the copy", {0, tile(2 << 20, 1), tile(2 << 20, 2), 0});
}

CASE("sparse.metal4-texture") {
    id<MTL4CommandQueue> queue = metal4().queue;
    id<MTLHeap> heap = placementHeap(16);
    MTLTextureDescriptor *descriptor = inTiles(3, 2, 16, MTLSparsePageSize64);
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.placementSparsePageSize = MTLSparsePageSize64;
    const MTLSize tile = tileOf(descriptor, MTLSparsePageSize64);
    id<MTLTexture> one = used([device newTextureWithDescriptor:descriptor]), two = used([device newTextureWithDescriptor:descriptor]);
    require(one.isSparse && two.isSparse, @"no placement sparse texture");
    const NSUInteger tail = one.firstMipmapInTail, tailTiles = one.tailSizeInBytes / page4;
    require(tail && tailTiles && tailTiles <= 8, @"the tail has %lu tiles from level %lu on", tailTiles, tail);
    const MTL4UpdateSparseTextureMappingOperation some[] = {{MTLSparseTextureMappingModeMap, MTLRegionMake2D(1, 0, 2, 2), 0, 0, 2},
                                                            {MTLSparseTextureMappingModeMap, MTLRegionMake2D(0, 0, tailTiles, 1), tail, 0, 8}};
    [queue updateTextureMappings:one heap:heap operations:some count:2];

    id<MTLLibrary> functions = library(@R"metal(
kernel void put(texture2d<uint, access::write> image [[texture(0)]], constant uint &level [[buffer(0)]], uint2 at [[thread_position_in_grid]]) {
    if (at.x < image.get_width(level) && at.y < image.get_height(level)) image.write((level + 1) << 24 | at.y << 12 | at.x | 0x800000, at, level);
}
kernel void get(texture2d<uint, access::read> image [[texture(0)]], constant uint &level [[buffer(0)]], device uint *out [[buffer(1)]],
                uint2 at [[thread_position_in_grid]]) {
    const uint width = image.get_width(level);
    if (at.x < width && at.y < image.get_height(level)) out[at.y * width + at.x] = image.read(at, level).x;
}
)metal");
    id<MTLComputePipelineState> put = made(named(functions, @"put")), get = made(named(functions, @"get"));
    const uint32_t levels[] = {0, uint32_t(tail), uint32_t(one.mipmapLevelCount - 1)};
    id<MTLBuffer> constants = usedBuffer(std::vector<uint32_t>(levels, levels + 3));
    const NSUInteger room = one.width * one.height * 4;
    id<MTLBuffer> out = used(buffer(3 * room));
    id<MTL4ArgumentTable> arguments = table(2, 1);
    const auto look = [&](id<MTLTexture> image, bool writes) {
        run(^(id<MTL4CommandBuffer> commands) {
            id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
            [encoder barrierAfterQueueStages:MTLStageResourceState beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
            [encoder setArgumentTable:arguments];
            [arguments setTexture:image.gpuResourceID atIndex:0];
            for (int pass = writes ? 0 : 1; pass < 2; pass++) {
                [encoder setComputePipelineState:pass ? get : put];
                for (NSUInteger i = 0; i < 3; i++) {
                    [arguments setAddress:constants.gpuAddress + i * 4 atIndex:0];
                    [arguments setAddress:out.gpuAddress + i * room atIndex:1];
                    [encoder dispatchThreads:MTLSizeMake(one.width, one.height, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                }
                [encoder barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                 visibilityOptions:MTL4VisibilityOptionDevice];
            }
            [encoder endEncoding];
        });
    };
    const auto check = [&](NSString *what, Tiles first, bool tailToo) {
        for (NSUInteger i = 0; i < 3; i++) {
            const NSUInteger width = at(one.width, levels[i]), height = at(one.height, levels[i]);
            const uint32_t *seen = contents<uint32_t>(out) + i * room / 4;
            expectNumbers({seen, seen + width * height}, width, tile, levels[i] + 1, [NSString stringWithFormat:@"%@, level %u", what, levels[i]],
                          i ? ^bool(NSUInteger, NSUInteger) { return tailToo; } : first);
        }
    };
    look(one, true);
    check(@"four tiles and the tail", ^bool(NSUInteger x, NSUInteger) { return x >= 1; }, true);
    const MTL4CopySparseTextureMappingOperation copies[] = {{MTLRegionMake2D(1, 0, 2, 1), 0, 0, MTLOriginMake(1, 0, 0), 0, 0},
                                                            {MTLRegionMake2D(0, 0, tailTiles, 1), tail, 0, MTLOriginMake(0, 0, 0), tail, 0}};
    [queue copyTextureMappingsFromTexture:one toTexture:two operations:copies count:2];
    look(two, false);
    check(@"copied mappings", ^bool(NSUInteger x, NSUInteger y) { return x >= 1 && !y; }, true);
    const MTL4UpdateSparseTextureMappingOperation none = {MTLSparseTextureMappingModeUnmap, MTLRegionMake2D(1, 0, 1, 2), 0, 0, 0};
    [queue updateTextureMappings:one heap:nil operations:&none count:1];
    look(one, false);
    check(@"two tiles less", ^bool(NSUInteger x, NSUInteger) { return x == 2; }, true);
}
