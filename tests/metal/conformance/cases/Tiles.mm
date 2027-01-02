// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tile functions: kernels that run between the draws of a render pass, for every tile, on the pixels the pass has so far.
#include <cstdlib>
#import "../Gpu.h"
#import "../Metal4.h"

namespace {

NSString *const everywhere = @"vertex float4 v(uint id [[vertex_id]]) { return cover(id); }\n";

// A tile pipeline for these color attachments.
id<MTLRenderPipelineState> tilePipeline(id<MTLLibrary> functions, NSString *name, const std::vector<MTLPixelFormat> &formats, bool wholeTile = true) {
    MTLTileRenderPipelineDescriptor *descriptor = [MTLTileRenderPipelineDescriptor new];
    descriptor.tileFunction = function(functions, name);
    descriptor.threadgroupSizeMatchesTileSize = wholeTile;
    for (size_t i = 0; i < formats.size(); i++) descriptor.colorAttachments[i].pixelFormat = formats[i];
    NSError *error;
    id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithTileDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil
                                                                                  error:&error];
    if (!state && ![device supportsFamily:MTLGPUFamilyApple4] && error.localizedDescription.length) refused(@"%@", error.localizedDescription);
    require(state, @"no pipeline for %@: %@", name, error.localizedDescription);
    return state;
}

id<MTLRenderPipelineState> drawing(id<MTLLibrary> functions, NSString *fragment, const std::vector<MTLPixelFormat> &formats, bool adds = false) {
    MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
    descriptor.fragmentFunction = function(functions, fragment);
    for (size_t i = 0; i < formats.size(); i++) descriptor.colorAttachments[i].pixelFormat = formats[i];
    descriptor.colorAttachments[0].blendingEnabled = adds;
    descriptor.colorAttachments[0].destinationRGBBlendFactor = descriptor.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
    return pipeline(descriptor);
}

void draw(id<MTLRenderCommandEncoder> encoder, id<MTLRenderPipelineState> state) {
    [encoder setRenderPipelineState:state];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
}

void dispatchTiles(id<MTLRenderCommandEncoder> encoder, id<MTLRenderPipelineState> state) {
    [encoder setRenderPipelineState:state];
    [encoder dispatchThreadsPerTile:MTLSizeMake(encoder.tileWidth, encoder.tileHeight, 1)];
}

id<MTLTexture> memoryless(NSUInteger width, NSUInteger height, MTLPixelFormat format) {
    MTLTextureDescriptor *descriptor = textureDescriptor(format, width, height, MTLTextureUsageRenderTarget);
    descriptor.storageMode = MTLStorageModeMemoryless;
    return texture(descriptor);
}

// More than fits into the memory for tiles of any GPU at once, and no whole number of tiles.
constexpr int width = 1500, height = 1000;

// Draws, trades every pixel for the one across its tile, blends over a part, and changes every pixel by what it holds then.
void trade() {
    id<MTLLibrary> functions = library([everywhere stringByAppendingString:@R"metal(
struct Pixel {
    float4 color [[color(0)]];
    uint count [[color(1)]];
};
fragment float4 place(float4 position [[position]]) { return float4(floor(position.xy), 1, 0); }
fragment float4 more() { return float4(0, 0, 0.25, 0); }
kernel void trade(imageblock<Pixel, imageblock_layout_implicit> block, constant uint2 &size [[buffer(0)]], device atomic_uint *ran [[buffer(1)]],
                  ushort2 at [[thread_position_in_threadgroup]], uint2 tile [[threadgroup_position_in_grid]],
                  uint2 tiles [[threadgroups_per_grid]]) {
    ushort2 extent = ushort2(min(size - tile * uint2(block.get_width(), block.get_height()), uint2(block.get_width(), block.get_height())));
    bool drawn = all(at < extent);
    Pixel pixel = block.read(drawn ? ushort2(extent - 1 - at) : at);
    threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
    pixel.count += uint(pixel.color.x);
    if (drawn) block.write(pixel, at);
    atomic_fetch_add_explicit(&ran[tile.y * tiles.x + tile.x], 1, memory_order_relaxed);
}
kernel void raise(imageblock<Pixel, imageblock_layout_implicit> block, constant float &by [[buffer(0)]],
                  ushort2 at [[thread_position_in_threadgroup]]) {
    Pixel pixel = block.read(at);
    pixel.count += uint(pixel.color.z * 4);
    pixel.color.w = pixel.color.y + by;
    block.write(pixel, at);
}
)metal"]);
    const std::vector<MTLPixelFormat> formats{MTLPixelFormatRGBA32Float, MTLPixelFormatR32Uint};
    id<MTLRenderPipelineState> trades = tilePipeline(functions, @"trade", formats), raises = tilePipeline(functions, @"raise", formats);
    id<MTLRenderPipelineState> places = drawing(functions, @"place", formats), adds = drawing(functions, @"more", formats, true);
    id<MTLTexture> image = target(width, height), counts = target(width, height, MTLPixelFormatR32Uint);
    id<MTLBuffer> ran = buffer(sizeof(uint32_t) * 128 * 128);
    MTLRenderPassDescriptor *pass = passTo(image);
    pass.colorAttachments[1].texture = counts;
    pass.colorAttachments[1].loadAction = MTLLoadActionClear;
    pass.colorAttachments[1].storeAction = MTLStoreActionStore;
    pass.colorAttachments[1].clearColor = MTLClearColorMake(5, 0, 0, 0);
    __block int tileWidth, tileHeight;
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
        tileWidth = int(encoder.tileWidth);
        tileHeight = int(encoder.tileHeight);
        draw(encoder, places);
        [encoder setTileBytes:(const uint32_t[]){width, height} length:8 atIndex:0];
        [encoder setTileBuffer:ran offset:0 atIndex:1];
        dispatchTiles(encoder, trades);
        [encoder setScissorRect:{100, 100, 1000, 700}];
        draw(encoder, adds);
        [encoder setTileBytes:(const float[]){0.5} length:4 atIndex:0];
        dispatchTiles(encoder, raises);
    });
    require(tileWidth && tileHeight, @"the pass has tiles of %dx%d", tileWidth, tileHeight);
    auto across = [=](int at, int tile, int size) { return 2 * (at / tile * tile) + std::min(tile, size - at / tile * tile) - 1 - at; };
    auto blended = [](int x, int y) { return x >= 100 && x < 1100 && y >= 100 && y < 800; };
    expectPixels(image, @"color", ^Color(int x, int y) {
        float row = float(across(y, tileHeight, height));
        return {float(across(x, tileWidth, width)), row, blended(x, y) ? 1.25f : 1, row + 0.5f};
    });
    expectPixels(counts, @"count", ^Color(int x, int y) {
        return {float(5 + across(x, tileWidth, width) + 4 + blended(x, y)), 0, 0, 1};
    });
    int columns = (width + tileWidth - 1) / tileWidth, rows = (height + tileHeight - 1) / tileHeight;
    for (int i = 0; i < columns * rows; i++)
        if (contents<uint32_t>(ran)[i] != uint32_t(tileWidth * tileHeight))
            return mismatch(@"tile %d, %d runs %u threads of %d", i % columns, i / columns, contents<uint32_t>(ran)[i], tileWidth * tileHeight);
}

// Fragments and tile functions share a layout of their own: each surface that passes the depth test changes what the one before it left.
void defer() {
    id<MTLLibrary> functions = library([everywhere stringByAppendingString:@R"metal(
struct Surface {                                       // all that there is of a pixel
    half4 color [[raster_order_group(0)]];
    float depth [[raster_order_group(0)]];
    uint order [[raster_order_group(0)]];
};
struct Part {
    uint order;
    half4 color;
};
struct Changed { Part part [[imageblock_data(Surface)]]; };
struct Color { float4 value [[color(0)]]; };
vertex float4 at(uint id [[vertex_id]], constant float &depth [[buffer(0)]]) { return cover(id, depth); }
Changed next(Part old, float4 position, uint number) {
    return {{old.order * 5 + number, half4(uint(position.x) % 256, uint(position.y) % 256, number, 1)}};
}
fragment Changed change(Part old [[imageblock_data(Surface)]], float4 position [[position]], constant uint &number [[buffer(0)]]) {
    return next(old, position, number);
}
fragment Changed change_odd(Part old [[imageblock_data(Surface)]], float4 position [[position]], constant uint &number [[buffer(0)]]) {
    if (uint(position.x) + uint(position.y) & 1) discard_fragment();
    return next(old, position, number);
}
kernel void begin(imageblock<Surface, imageblock_layout_explicit> surfaces, ushort2 at [[thread_position_in_threadgroup]]) {
    threadgroup_imageblock Surface *surface = surfaces.data(at);
    surface->order = 1;
    surface->color = 0;
    surface->depth = 0.5;
}
kernel void finish(imageblock<Surface, imageblock_layout_explicit> surfaces, imageblock<Color, imageblock_layout_implicit> colors,
                   texture2d<uint, access::write> orders [[texture(0)]], ushort2 at [[thread_position_in_threadgroup]],
                   uint2 tile [[threadgroup_position_in_grid]]) {
    const ushort2 size = ushort2(surfaces.get_width(), surfaces.get_height()), corner = ushort2(tile) * size;
    threadgroup_imageblock Surface *surface = surfaces.data(at);
    colors.write({float4(float3(surface->color.xyz), surface->depth)}, at);
    surface->order += 1000000;
    threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
    if (all(at == 0))
        orders.write(surfaces.slice(surfaces.data(ushort2(0))->order, min(size, ushort2(orders.get_width(), orders.get_height()) - corner)), corner);
}
fragment float4 last(Part part [[imageblock_data(Surface)]]) { return float4(0, 0, 0, part.order); }
)metal"]);
    const std::vector<MTLPixelFormat> formats{MTLPixelFormatRGBA32Float};
    auto surfaces = [&](NSString *name, bool adds) {
        MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
        descriptor.vertexFunction = function(functions, @"at");
        descriptor.fragmentFunction = function(functions, name);
        descriptor.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        descriptor.colorAttachments[0].blendingEnabled = adds;
        descriptor.colorAttachments[0].destinationRGBBlendFactor = descriptor.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        return pipeline(descriptor);
    };
    id<MTLRenderPipelineState> begins = tilePipeline(functions, @"begin", formats), finishes = tilePipeline(functions, @"finish", formats);
    id<MTLRenderPipelineState> changes = surfaces(@"change", false), changesOdd = surfaces(@"change_odd", false), adds = surfaces(@"last", true);
    expect(begins.imageblockSampleLength >= 16, @"imageblockSampleLength is %lu, of a layout of 16 bytes", begins.imageblockSampleLength);
    struct Draw {
        float depth;
        int left, top, right, bottom;
        bool odd;                                      // discards every other pixel
    };
    static constexpr Draw draws[] = {{0.5, 0, 0, 700, height, false}, {0.75, 0, 0, width, height, false}, {0.25, 0, 0, width, 300, true},
                                     {0.4, 100, 100, width, 500, false}, {0.4, 0, 0, width, height, true}};
    id<MTLTexture> image = target(width, height), orders = texture(textureDescriptor(MTLPixelFormatR32Uint, width, height, anyUse));
    MTLRenderPassDescriptor *pass = withDepth(passTo(image), memoryless(width, height, MTLPixelFormatDepth32Float), 1);
    pass.depthAttachment.storeAction = MTLStoreActionDontCare;
    pass.imageblockSampleLength = std::max({begins.imageblockSampleLength, finishes.imageblockSampleLength, changes.imageblockSampleLength});
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
        dispatchTiles(encoder, begins);
        [encoder setDepthStencilState:depthTest(MTLCompareFunctionLess, true)];
        uint32_t number = 0;
        for (const Draw &one : draws) {
            number++;
            [encoder setVertexBytes:&one.depth length:4 atIndex:0];
            [encoder setFragmentBytes:&number length:4 atIndex:0];
            [encoder setScissorRect:{NSUInteger(one.left), NSUInteger(one.top), NSUInteger(one.right - one.left), NSUInteger(one.bottom - one.top)}];
            draw(encoder, one.odd ? changesOdd : changes);
        }
        [encoder setTileTexture:orders atIndex:0];
        dispatchTiles(encoder, finishes);
        [encoder setDepthStencilState:depthTest(MTLCompareFunctionAlways, false)];
        [encoder setScissorRect:{0, 0, width, height}];
        draw(encoder, adds);
    });
    struct Pixel { uint32_t order, number; };
    auto drawn = [](int x, int y) {
        Pixel pixel = {1, 0};
        float nearest = 1;
        for (uint32_t number = 1; const Draw &one : draws) {
            const bool there = x >= one.left && x < one.right && y >= one.top && y < one.bottom && !(one.odd && ((x + y) & 1));
            if (there && one.depth < nearest) {
                nearest = one.depth;
                pixel = {pixel.order * 5 + number, number};
            }
            number++;
        }
        return pixel;
    };
    expectPixels(image, @"color", ^Color(int x, int y) {
        const Pixel pixel = drawn(x, y);
        const bool any = pixel.number;
        return {float(any ? x % 256 : 0), float(any ? y % 256 : 0), float(pixel.number), 0.5f + float(pixel.order + 1000000)};
    });
    expectPixels(orders, @"order", ^Color(int x, int y) { return {float(drawn(x, y).order + 1000000), 0, 0, 1}; });
}

PARTNER(tradeAgain) {
    trade();
    channel.send(1);
}
PARTNER(deferAgain) {
    defer();
    channel.send(1);
}

}  // namespace

CASE("tile.imageblock", 60) {
    trade();
    again("tradeAgain");
}

CASE("tile.explicit-imageblock", 60) {
    defer();
    again("deferAgain");
}

CASE("tile.threadgroup-memory") {
    // What each tile keeps: one function empties it, a second fills it, and the fragments of two draws read other parts of it.
    id<MTLLibrary> functions = library([everywhere stringByAppendingString:@R"metal(
struct Pixel { float4 color [[color(0)]]; };
fragment float4 number(float4 position [[position]]) { return float4(uint(position.x) * 3 + uint(position.y) * 7, 0, 0, 0); }
kernel void empty(threadgroup uint *all [[threadgroup(1)]], uint index [[thread_index_in_threadgroup]]) {
    if (index < 12) all[index] = 0;
}
kernel void gather(imageblock<Pixel, imageblock_layout_implicit> block, threadgroup atomic_uint *sums [[threadgroup(0)]],
                   threadgroup atomic_uint *most [[threadgroup(2)]], ushort2 at [[thread_position_in_threadgroup]]) {
    threadgroup uint own[1024];                        // beside it
    const uint value = uint(block.read(at).color.x), index = at.y * 32 + at.x;
    own[index] = value;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    atomic_fetch_add_explicit(&sums[at.x & 1], own[index ^ 1], memory_order_relaxed);
    atomic_fetch_max_explicit(most, value, memory_order_relaxed);
}
fragment float4 show(const threadgroup uint *part [[threadgroup(3)]]) { return float4(0, part[0], part[1], 1); }
)metal"]);
    const std::vector<MTLPixelFormat> formats{MTLPixelFormatRGBA32Float};
    id<MTLRenderPipelineState> numbers = drawing(functions, @"number", formats), shows = drawing(functions, @"show", formats);
    id<MTLRenderPipelineState> empties = tilePipeline(functions, @"empty", formats), gathers = tilePipeline(functions, @"gather", formats);
    id<MTLTexture> image = target(640, 480);
    MTLRenderPassDescriptor *pass = passTo(image);
    pass.tileWidth = pass.tileHeight = 32;
    pass.threadgroupMemoryLength = 48;
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
        draw(encoder, numbers);
        [encoder setThreadgroupMemoryLength:48 offset:0 atIndex:1];
        dispatchTiles(encoder, empties);
        [encoder setThreadgroupMemoryLength:16 offset:16 atIndex:0];
        [encoder setThreadgroupMemoryLength:16 offset:32 atIndex:2];
        dispatchTiles(encoder, gathers);
        dispatchTiles(encoder, gathers);
        for (NSUInteger half = 0; half < 2; half++) {
            [encoder setScissorRect:{320 * half, 0, 320, 480}];
            [encoder setThreadgroupMemoryLength:16 offset:16 + 16 * half atIndex:3];
            draw(encoder, shows);
        }
    });
    expectPixels(image, @"sums on the left, the greatest on the right", ^Color(int x, int y) {
        const int left = x / 32 * 32, top = y / 32 * 32;
        if (x >= 320) return {0, float((left + 31) * 3 + (top + 31) * 7), 0, 1};
        int sums[2] = {};
        for (int j = 0; j < 32; j++)
            for (int i = 0; i < 32; i++) sums[~i & 1] += 2 * ((left + i) * 3 + (top + j) * 7);
        return {0, float(sums[0]), float(sums[1]), 1};
    });
}

CASE("tile.memoryless") {
    // What such functions are for: two images that never leave the pass, and a light over them. Tiles of 16x16.
    id<MTLLibrary> functions = library([everywhere stringByAppendingString:@R"metal(
struct Surface {
    half4 albedo [[color(1)]];
    float4 normal [[color(2)]];
};
struct Pixel {
    float4 color [[color(0)]];
    half4 albedo [[color(1)]];
    float4 normal [[color(2)]];
};
fragment Surface surface(float4 position [[position]]) { return {half4(1, 0.5, 0.25, 1), float4(position.xy, 2, 1)}; }
kernel void light(imageblock<Pixel, imageblock_layout_implicit> block, constant float4 &tint [[buffer(3)]],
                  ushort2 at [[thread_position_in_threadgroup]]) {
    Pixel pixel = block.read(at);
    pixel.color += float4(pixel.albedo) * pixel.normal * tint;
    block.write(pixel, at);
}
)metal"]);
    const std::vector<MTLPixelFormat> formats{MTLPixelFormatRGBA32Float, MTLPixelFormatRGBA16Float, MTLPixelFormatRGBA32Float};
    id<MTLRenderPipelineState> surfaces = drawing(functions, @"surface", formats), light = tilePipeline(functions, @"light", formats);
    id<MTLTexture> image = target(300, 200);
    MTLRenderPassDescriptor *pass = passTo(image, MTLClearColorMake(1, 1, 1, 1));
    pass.tileWidth = pass.tileHeight = 16;
    for (NSUInteger i = 1; i < 3; i++) {
        pass.colorAttachments[i].texture = memoryless(300, 200, formats[i]);
        pass.colorAttachments[i].loadAction = MTLLoadActionClear;
        pass.colorAttachments[i].storeAction = MTLStoreActionDontCare;
    }
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
        expect(encoder.tileWidth == 16 && encoder.tileHeight == 16, @"tiles of %lux%lu", encoder.tileWidth, encoder.tileHeight);
        draw(encoder, surfaces);
        const float tints[2][4] = {{1, 1, 1, 0}, {0, 2, 4, 1}};
        for (int i = 0; i < 2; i++) {
            [encoder setTileBytes:tints[i] length:16 atIndex:3];
            dispatchTiles(encoder, light);
        }
    });
    expectPixels(image, @"lit twice", ^Color(int x, int y) { return {1 + x + 0.5f, 1 + 1.5f * (y + 0.5f), 1 + 2.5f, 2}; });
}

CASE("tile.reduction") {
    // Fewer threads than pixels: each adds up a square of them, and the group its threads, in threadgroup memory.
    id<MTLLibrary> functions = library([everywhere stringByAppendingString:@R"metal(
struct Pixel { uint value [[color(0)]]; };
fragment uint number(float4 position [[position]]) { return uint(position.y) * 256 + uint(position.x); }
kernel void run(imageblock<Pixel, imageblock_layout_implicit> block, device uint *sums [[buffer(0)]],
                ushort2 at [[thread_position_in_threadgroup]], ushort2 threads [[threads_per_threadgroup]],
                uint index [[thread_index_in_threadgroup]], uint2 tile [[threadgroup_position_in_grid]],
                uint2 tiles [[threadgroups_per_grid]]) {
    threadgroup atomic_uint sum;
    if (!index) atomic_store_explicit(&sum, 0, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    ushort2 square = ushort2(block.get_width(), block.get_height()) / threads;
    uint own = 0;
    for (ushort y = 0; y < square.y; y++)
        for (ushort x = 0; x < square.x; x++) own += block.read(ushort2(at * square + ushort2(x, y))).value;
    atomic_fetch_add_explicit(&sum, own, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (!index) sums[tile.y * tiles.x + tile.x] = atomic_load_explicit(&sum, memory_order_relaxed);
}
)metal"]);
    id<MTLRenderPipelineState> numbers = drawing(functions, @"number", {MTLPixelFormatR32Uint});
    id<MTLRenderPipelineState> sums = tilePipeline(functions, @"run", {MTLPixelFormatR32Uint}, false);
    id<MTLTexture> image = target(256, 128, MTLPixelFormatR32Uint);
    id<MTLBuffer> out = buffer(sizeof(uint32_t) * 1024);
    __block uint32_t tileWidth, tileHeight;
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        tileWidth = uint32_t(encoder.tileWidth);
        tileHeight = uint32_t(encoder.tileHeight);
        draw(encoder, numbers);
        [encoder setTileBuffer:out offset:0 atIndex:0];
        [encoder setRenderPipelineState:sums];
        [encoder dispatchThreadsPerTile:MTLSizeMake(8, 8, 1)];
    });
    for (uint32_t i = 0; i < 256 / tileWidth * (128 / tileHeight); i++) {
        uint32_t want = 0, column = i % (256 / tileWidth) * tileWidth, row = i / (256 / tileWidth) * tileHeight;
        for (uint32_t y = row; y < row + tileHeight; y++)
            for (uint32_t x = column; x < column + tileWidth; x++) want += y * 256 + x;
        if (contents<uint32_t>(out)[i] != want) return mismatch(@"tile %u adds up to %u, not %u", i, contents<uint32_t>(out)[i], want);
    }
}

namespace {

NSString *const steps = @R"metal(
struct Pixel { float4 color [[color(0)]]; };
fragment float4 f() { return float4(1); }
kernel void run(imageblock<Pixel, imageblock_layout_implicit> block, constant float2 &step [[buffer(0)]],
                ushort2 at [[thread_position_in_threadgroup]]) {
    Pixel pixel = block.read(at);
    pixel.color = pixel.color * step.x + step.y;
    block.write(pixel, at);
}
)metal";

}  // namespace

CASE("tile.parallel-encoders") {
    // Every encoder of the pass has tile functions of its own, and they run in the encoders' order.
    id<MTLLibrary> functions = library([everywhere stringByAppendingString:steps]);
    id<MTLRenderPipelineState> adds = drawing(functions, @"f", {MTLPixelFormatRGBA32Float}, true);
    id<MTLRenderPipelineState> step = tilePipeline(functions, @"run", {MTLPixelFormatRGBA32Float});
    id<MTLTexture> image = target(width, height);
    submit(^(id<MTLCommandBuffer> commands) {
        id<MTLParallelRenderCommandEncoder> parallel = [commands parallelRenderCommandEncoderWithDescriptor:passTo(image)];
        id<MTLRenderCommandEncoder> encoders[3];
        for (auto &encoder : encoders) encoder = [parallel renderCommandEncoder];
        for (int i = 2; i >= 0; i--) {
            draw(encoders[i], adds);
            [encoders[i] setTileBytes:(const float[]){2, float(i)} length:8 atIndex:0];
            dispatchTiles(encoders[i], step);
            [encoders[i] endEncoding];
        }
        [parallel endEncoding];
    });
    // ((0 + 1) * 2 + 0 + 1) * 2 + 1 = 7, and (7 + 1) * 2 + 2
    expectPixels(image, @"three times", ^Color(int, int) { return {18, 18, 18, 18}; });
}

CASE("tile.metal-4") {
    // A pass in two command buffers, with a tile function in either.
    id<MTLLibrary> functions = library([everywhere stringByAppendingString:steps]);
    tilePipeline(functions, @"run", {MTLPixelFormatRGBA32Float});
    MTL4TileRenderPipelineDescriptor *descriptor = [MTL4TileRenderPipelineDescriptor new];
    descriptor.tileFunctionDescriptor = named(functions, @"run");
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    descriptor.threadgroupSizeMatchesTileSize = YES;
    NSError *error;
    id<MTLRenderPipelineState> step = [metal4().compiler newRenderPipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:&error];
    require(step, @"no pipeline: %@", error.localizedDescription);
    id<MTLRenderPipelineState> sheet = made(render4(functions));
    id<MTLTexture> image = used(target(width, height));
    std::vector<id<MTL4CommandBuffer>> both;
    for (int i = 0; i < 2; i++) {
        id<MTL4ArgumentTable> arguments = table(1);
        [arguments setAddress:usedBuffer(std::vector<float>{2, float(i)}).gpuAddress atIndex:0];
        both.push_back(recorded(^(id<MTL4CommandBuffer> commands) {
            MTL4RenderEncoderOptions half = i ? MTL4RenderEncoderOptionResuming : MTL4RenderEncoderOptionSuspending;
            id<MTL4RenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:onto(image) options:half];
            [encoder setRenderPipelineState:sheet];
            if (!i) [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder setArgumentTable:arguments atStages:MTLRenderStageTile];
            [encoder setRenderPipelineState:step];
            [encoder dispatchThreadsPerTile:MTLSizeMake(encoder.tileWidth, encoder.tileHeight, 1)];
            [encoder endEncoding];
        }));
    }
    commit(both);
    expectPixels(image, @"twice", ^Color(int, int) { return {5, 5, 5, 5}; });
}
