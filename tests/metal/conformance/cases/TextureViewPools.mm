// SPDX-License-Identifier: BSD-2-Clause-Patent
// Views without texture objects, which a shader finds by counting up from the pool's first resource ID.
#import "../Metal4.h"

namespace {

id<MTLTextureViewPool> pool(NSUInteger count) {
    if (![device supportsFamily:MTLGPUFamilyMetal4]) refused(@"it is not of the family Metal4");
    MTLResourceViewPoolDescriptor *descriptor = [MTLResourceViewPoolDescriptor new];
    descriptor.resourceViewCount = count;
    NSError *error;
    id<MTLTextureViewPool> made = [device newTextureViewPoolWithDescriptor:descriptor error:&error];
    require(made, @"no view pool: %@", error);
    require(made.resourceViewCount == count, @"%lu views, not %lu", made.resourceViewCount, count);
    return made;
}
uint64_t idOf(id<MTLTextureViewPool> pool, NSUInteger index) { return pool.baseResourceID._impl + index; }

// COUNT texels of one level, whose first component is FIRST and counts up.
std::vector<Color> counting(int count, float first) {
    std::vector<Color> colors(size_t(count), Color{0, 0, 0, 1});
    for (Color &color : colors) color[0] = first++;
    return colors;
}
id<MTLTexture> pyramid(NSUInteger size, NSUInteger levels) {
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatRGBA32Float, size, size, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    descriptor.mipmapLevelCount = levels;
    return used(texture(descriptor));
}

// What texel (1, 2) of every one of those textures is.
std::vector<Color> look(const std::vector<uint64_t> &ids) {
    static id<MTLComputePipelineState> state = made(named(library(@R"metal(
struct Image { texture2d<float, access::read> image; };
kernel void run(constant Image *images [[buffer(0)]], device float4 *out [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    out[i] = images[i].image.read(uint2(1, 2));
}
)metal"), @"run"));
    id<MTLBuffer> images = usedBuffer(ids), out = used(buffer(ids.size() * sizeof(Color)));
    id<MTL4ArgumentTable> arguments = table(2);
    [arguments setAddress:images.gpuAddress atIndex:0];
    [arguments setAddress:out.gpuAddress atIndex:1];
    run(^(id<MTL4CommandBuffer> commands) {
        id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:state];
        [encoder setArgumentTable:arguments];
        [encoder dispatchThreads:MTLSizeMake(ids.size(), 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [encoder endEncoding];
    });
    const Color *first = contents<Color>(out);
    return {first, first + ids.size()};
}

}  // namespace

CASE("view-pools.read") {
    // A whole texture, two of its levels with components changed, and texels of a buffer.
    id<MTLTexture> whole = pyramid(16, 3);
    for (int level = 0, size = 16; level < 3; level++, size /= 2) fill(whole, counting(size * size, float(1000 * level)).data(), 16, NSUInteger(level));
    id<MTLBuffer> texels = usedBuffer(counting(64, 5000));
    id<MTLTextureViewPool> views = pool(7);
    MTLTextureViewDescriptor *part = [MTLTextureViewDescriptor new];
    part.pixelFormat = MTLPixelFormatRGBA32Float;
    part.textureType = MTLTextureType2D;
    part.levelRange = NSMakeRange(1, 2);
    part.sliceRange = NSMakeRange(0, 1);
    part.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleZero, MTLTextureSwizzleRed, MTLTextureSwizzleOne, MTLTextureSwizzleAlpha);
    MTLTextureDescriptor *linear = textureDescriptor(MTLPixelFormatRGBA32Float, 8, 4, MTLTextureUsageShaderRead);
    linear.storageMode = MTLStorageModeShared;
    const MTLResourceID ids[] = {[views setTextureView:whole atIndex:0], [views setTextureView:whole descriptor:part atIndex:3],
                                 [views setTextureViewFromBuffer:texels descriptor:linear offset:256 bytesPerRow:128 atIndex:6]};
    for (int i = 0; i < 3; i++)
        expect(ids[i]._impl == idOf(views, NSUInteger(3 * i)), @"view %d is %#llx, the first %#llx", 3 * i, ids[i]._impl, views.baseResourceID._impl);
    const std::vector<Color> seen = look({idOf(views, 0), idOf(views, 3), idOf(views, 6), whole.gpuResourceID._impl});
    const Color expected[] = {{33, 0, 0, 1}, {0, 1017, 1, 1}, {5033, 0, 0, 1}, {33, 0, 0, 1}};
    for (size_t i = 0; i < 4; i++) expect(seen[i] == expected[i], @"view %zu shows %@, not %@", i, text(seen[i]), text(expected[i]));
}

CASE("view-pools.written") {
    // Every level, by an ID from memory and by one in an argument table; that table then has the view that comes to the same place.
    id<MTLComputePipelineState> state = made(named(library(@R"metal(
struct Image { texture2d<float, access::write> image; };
kernel void run(constant Image *images [[buffer(0)]], texture2d<float, access::write> bound [[texture(1)]], uint i [[thread_position_in_grid]]) {
    const uint level = i % 3, view = i / 3;
    images[view].image.write(float4(10 * view + level, 1, 0, 0), uint2(1, 0), level);
    if (view == 0) bound.write(float4(100 + level, 2, 0, 0), uint2(0, 0), level);
}
)metal"), @"run"));
    std::vector<id<MTLTexture>> images;
    const std::vector<Color> nothing(64);
    for (int i = 0; i < 6; i++) {
        images.push_back(pyramid(8, 3));
        for (NSUInteger level = 0; level < 3; level++) fill(images.back(), nothing.data(), 16, level);
    }
    id<MTLTextureViewPool> views = pool(5);
    std::vector<uint64_t> ids;
    for (NSUInteger i = 0; i < 5; i++) ids.push_back([views setTextureView:images[i] atIndex:i]._impl);
    id<MTLBuffer> handles = usedBuffer(ids);
    id<MTL4ArgumentTable> arguments = table(1, 2);
    [arguments setAddress:handles.gpuAddress atIndex:0];
    [arguments setTexture:MTLResourceID{idOf(views, 4)} atIndex:1];
    const auto dispatch = [&] {
        run(^(id<MTL4CommandBuffer> commands) {
            id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
            [encoder setComputePipelineState:state];
            [encoder setArgumentTable:arguments];
            [encoder dispatchThreads:MTLSizeMake(12, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
            [encoder endEncoding];
        });
    };
    dispatch();
    [views setTextureView:images[5] atIndex:4];
    fill(images[4], nothing.data(), 16);
    [arguments setTexture:MTLResourceID{idOf(views, 4)} atIndex:1];
    dispatch();
    for (size_t i = 0; i < 6; i++) {
        for (NSUInteger level = 0; level < 3; level++) {
            const bool bound = i == 5 || (i == 4 && level);                // the first level of 4 was cleared before the second time
            const Color first = bound ? Color{float(100 + level), 2, 0, 0} : Color{}, second = i < 4 ? Color{float(10 * i + level), 1, 0, 0} : Color{};
            const std::vector<Color> seen = colors(images[i], level);
            expect(seen[0] == first && seen[1] == second, @"level %lu of image %zu has %@ and %@, not %@ and %@", level, i, text(seen[0]), text(seen[1]),
                   text(first), text(second));
        }
    }
}

CASE("view-pools.copied") {
    // A pool into itself, over what it copies from, and into another.
    id<MTLTextureViewPool> one = pool(5), other = pool(300);
    for (NSUInteger i = 0; i < 5; i++) {
        id<MTLTexture> image = pyramid(4, 1);
        fill(image, counting(16, float(100 * i)).data(), 16);
        [one setTextureView:image atIndex:i];
    }
    const auto expectViews = [&](id<MTLTextureViewPool> views, NSUInteger first, std::vector<int> images, NSString *what) {
        std::vector<uint64_t> ids;
        for (size_t i = 0; i < images.size(); i++) ids.push_back(idOf(views, first + i));
        const std::vector<Color> seen = look(ids);
        for (size_t i = 0; i < images.size(); i++) expect(seen[i][0] == float(100 * images[i] + 9), @"%@: view %zu shows %@", what, i, text(seen[i]));
    };
    MTLResourceID copy = [other copyResourceViewsFromPool:one sourceRange:NSMakeRange(1, 4) destinationIndex:296];
    expect(copy._impl == idOf(other, 296), @"the copy is %#llx", copy._impl);
    expectViews(other, 296, {1, 2, 3, 4}, @"to the end of another");
    [one copyResourceViewsFromPool:one sourceRange:NSMakeRange(0, 4) destinationIndex:1];
    expectViews(one, 0, {0, 0, 1, 2, 3}, @"upwards");
    [one copyResourceViewsFromPool:one sourceRange:NSMakeRange(2, 3) destinationIndex:0];
    expectViews(one, 0, {1, 2, 3, 2, 3}, @"downwards");
}
