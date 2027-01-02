// SPDX-License-Identifier: BSD-2-Clause-Patent
// What a fragment function is given and what becomes of its results.
#import "../Gpu.h"
#include "../expect/Raster.h"
#include <limits>

using expect::centre;
using expect::Triangle;

CASE("fragment.interpolation") {
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
struct Out {
    float4 position [[position]];
    float perspective;
    float screen [[center_no_perspective]];
    float first [[flat]];
};
vertex Out v(uint id [[vertex_id]], constant float4 *corners [[buffer(0)]]) {
    float4 corner = corners[id];
    return {place(corner.xy, 64, 0.5, corner.z), corner.w, corner.w, corner.w};
}
fragment float4 f(Out in [[stage_in]]) { return float4(in.perspective, in.screen, in.first, in.position.w); }
)metal");
    Triangle triangle = {{{2, 3}, {60, 10}, {20, 62}}};
    std::array<double, 3> w = {1, 4, 2}, value = {10, 20, 50};
    std::vector<Color> corners;
    for (size_t i = 0; i < 3; i++) corners.push_back({float(triangle[i].x), float(triangle[i].y), float(w[i]), float(value[i])});
    id<MTLBuffer> vertices = buffer(corners);
    id<MTLTexture> image = target(64, 64);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setVertexBuffer:vertices offset:0 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    expectPixels(image, @"perspective, no perspective, flat, 1/w", ^Color(int x, int y) {
        expect::Position p = centre(x, y);
        if (!covers(triangle, p)) return {0, 0, 0, 0};
        std::array<double, 3> even = {1, 1, 1};
        double inverse = interpolate(triangle, even, {1 / w[0], 1 / w[1], 1 / w[2]}, p);
        return {float(interpolate(triangle, w, value, p)), float(interpolate(triangle, even, value, p)), 10, float(inverse)};
    }, 0.01f);
}

// Metal rounds the largest number to an infinite half. This GPU cuts it off as it interpolates, and to round costs an instruction for every
// half component of every shader.
constexpr float mostHalf = 65504;

CASE("fragment.infinite-varyings") {
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
struct Out {
    float4 position [[position]];
    float positive;
    float negative;
    half narrowed;
};
vertex Out v(uint id [[vertex_id]], constant float4 *corners [[buffer(0)]]) {
    float4 corner = corners[id];
    Out out;
    out.position = place(corner.xy, 64, 0.5, corner.z);
    out.positive = as_type<float>(0x7F800000u);
    out.negative = as_type<float>(0xFF800000u);
    out.narrowed = as_type<half>(ushort(0x7C00));
    return out;
}
fragment float4 f(Out in [[stage_in]]) { return float4(in.positive, in.negative, float(in.narrowed), 1); }
)metal");
    Triangle triangle = {{{2, 3}, {60, 10}, {20, 62}}};
    std::vector<Color> corners;
    for (size_t i = 0; i < 3; i++) corners.push_back({float(triangle[i].x), float(triangle[i].y), 1, 0});
    id<MTLBuffer> vertices = buffer(corners);
    id<MTLTexture> image = target(64, 64);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setVertexBuffer:vertices offset:0 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    const float most = std::numeric_limits<float>::max();
    expectPixels(image, @"positive, negative, half", ^Color(int x, int y) {
        if (!covers(triangle, centre(x, y))) return {0, 0, 0, 0};
        return {most, -most, mostHalf, 1};
    });
}

CASE("fragment.infinite-varyings-perspective") {
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
struct Out {
    float4 position [[position]];
    float positive;
    float negative;
    half narrowed;
};
vertex Out v(uint id [[vertex_id]], constant float4 *corners [[buffer(0)]]) {
    float4 corner = corners[id];
    Out out;
    out.position = place(corner.xy, 64, 0.5, corner.z);
    out.positive = as_type<float>(0x7F800000u);
    out.negative = as_type<float>(0xFF800000u);
    out.narrowed = as_type<half>(ushort(0x7C00));
    return out;
}
fragment float4 f(Out in [[stage_in]]) { return float4(in.positive, in.negative, float(in.narrowed), 1); }
)metal");
    Triangle triangle = {{{2, 3}, {60, 10}, {20, 62}}};
    std::array<double, 3> w = {1, 4, 2};
    std::vector<Color> corners;
    for (size_t i = 0; i < 3; i++) corners.push_back({float(triangle[i].x), float(triangle[i].y), float(w[i]), 0});
    id<MTLBuffer> vertices = buffer(corners);
    id<MTLTexture> image = target(64, 64);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setVertexBuffer:vertices offset:0 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    const float most = std::numeric_limits<float>::max();
    expectPixels(image, @"positive, negative, half", ^Color(int x, int y) {
        if (!covers(triangle, centre(x, y))) return {0, 0, 0, 0};
        return {most, -most, mostHalf, 1};
    });
}

CASE("fragment.position-and-derivatives") {
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id, 0.25); }
struct Out {
    float4 position [[color(0)]];
    float4 slopes [[color(1)]];
};
fragment Out f(float4 position [[position]]) {
    return {position, float4(dfdx(position.x * 3), dfdy(position.y * 5), dfdy(position.x), fwidth(position.x - position.y * 2))};
}
)metal", ^(MTLRenderPipelineDescriptor *descriptor) { descriptor.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA32Float; });
    id<MTLTexture> position = target(32, 32), slopes = target(32, 32);
    MTLRenderPassDescriptor *pass = passTo(position);
    pass.colorAttachments[1].texture = slopes;
    pass.colorAttachments[1].storeAction = MTLStoreActionStore;
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    expectPixels(position, @"position", ^Color(int x, int y) { return {x + 0.5f, y + 0.5f, 0.25, 1}; }, 1e-5f);
    expectPixels(slopes, @"dfdx, dfdy, fwidth", ^Color(int, int) { return {3, 5, 0, 3}; }, 1e-4f);
}

CASE("fragment.discard-and-writes") {
    // Each covered pixel runs once, and a write after the discard does not happen.
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) {
    float2 corner = float2(id == 1 || id == 3 || id == 5 ? 64 : 0, id == 2 || id == 4 || id == 5 ? 64 : 0);
    return place(corner, 64);
}
fragment float4 f(float4 position [[position]], device atomic_uint *counts [[buffer(0)]]) {
    uint2 pixel = uint2(position.xy);
    atomic_fetch_add_explicit(&counts[0], 1, memory_order_relaxed);
    if ((pixel.x ^ pixel.y) & 1) discard_fragment();
    atomic_fetch_add_explicit(&counts[1], 1, memory_order_relaxed);
    return 1;
}
)metal");
    id<MTLBuffer> counts = buffer(8);
    id<MTLTexture> image = target(64, 64);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setFragmentBuffer:counts offset:0 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    });
    expectPixels(image, @"checkerboard", ^Color(int x, int y) {
        float kept = !((x ^ y) & 1);
        return {kept, kept, kept, kept};
    });
    uint32_t before = contents<uint32_t>(counts)[0], after = contents<uint32_t>(counts)[1];
    expect(before == 4096, @"4096 pixels ran the function %u times", before);
    expect(after == 2048, @"%u of 2048 pixels wrote after the discard", after);
}

CASE("fragment.visibility-results") {
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]], constant float &depth [[buffer(0)]]) { return cover(id, depth); }
fragment float4 f() { return 1; }
)metal", ^(MTLRenderPipelineDescriptor *descriptor) { descriptor.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; });
    id<MTLDepthStencilState> less = depthTest(MTLCompareFunctionLess, false);
    id<MTLBuffer> results = buffer(64);
    memset(results.contents, 0xaa, 64);
    MTLRenderPassDescriptor *pass = withDepth(passTo(target(64, 64)), target(64, 64, MTLPixelFormatDepth32Float), 0.5);
    pass.visibilityResultBuffer = results;
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setDepthStencilState:less];
        void (^draw)(MTLScissorRect, float) = ^(MTLScissorRect area, float z) {
            [encoder setScissorRect:area];
            [encoder setVertexBytes:&z length:4 atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        };
        const MTLScissorRect all = {0, 0, 64, 64};
        const float seen = 0.25, hidden = 0.75;
        [encoder setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
        draw(all, seen);
        [encoder setVisibilityResultMode:MTLVisibilityResultModeCounting offset:16];
        draw({5, 5, 10, 3}, seen);
        draw({0, 0, 7, 1}, seen);
        [encoder setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
        draw(all, seen);
        [encoder setVisibilityResultMode:MTLVisibilityResultModeCounting offset:32];
        draw(all, hidden);
        [encoder setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:40];
        draw({63, 63, 1, 1}, seen);
        [encoder setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:48];
        draw(all, hidden);
    });
    const uint64_t *result = contents<uint64_t>(results);
    expect(result[0] == 4096, @"a full draw counts %llu", result[0]);
    expect(result[2] == 37, @"30 and 7 pixels count %llu", result[2]);
    expect(result[4] == 0, @"a hidden draw counts %llu", result[4]);
    expect(result[5] != 0, @"a visible pixel is not seen");
    expect(result[6] == 0, @"a hidden draw is seen: %llu", result[6]);
    expect(result[1] == 0xaaaaaaaaaaaaaaaa, @"a result nobody asked for is written");
}

CASE("fragment.visibility-results-add-up") {
    // From pass to pass, from one place to another in a pass, and with what the GPU has put there before.
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id, 0.5); }
fragment float4 f() { return 1; }
)metal");
    id<MTLBuffer> results = buffer(32), start = buffer(std::vector<uint64_t>{0xffffffff, 5, 0xaaaaaaaaaaaaaaaa, 0});
    MTLRenderPassDescriptor *pass = passTo(target(64, 64));
    pass.visibilityResultBuffer = results;
    pass.visibilityResultType = MTLVisibilityResultTypeAccumulate;
    const auto count = [&](id<MTLCommandBuffer> commands, std::vector<std::pair<NSUInteger, NSUInteger>> heights) {
        id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
        [encoder setRenderPipelineState:state];
        for (const auto &[offset, height] : heights) {
            [encoder setVisibilityResultMode:MTLVisibilityResultModeCounting offset:offset];
            [encoder setScissorRect:{0, 0, 64, height}];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [encoder endEncoding];
    };
    submit(^(id<MTLCommandBuffer> commands) {
        id<MTLBlitCommandEncoder> copying = [commands blitCommandEncoder];
        [copying copyFromBuffer:start sourceOffset:0 toBuffer:results destinationOffset:0 size:32];
        [copying endEncoding];
        count(commands, {{0, 64}, {8, 1}});
        count(commands, {{8, 3}, {24, 7}});
        pass.visibilityResultType = MTLVisibilityResultTypeReset;
        count(commands, {{24, 5}});
        pass.visibilityResultType = MTLVisibilityResultTypeAccumulate;
    });
    submit(^(id<MTLCommandBuffer> commands) { count(commands, {{24, 1}, {0, 2}}); });
    const uint64_t expected[] = {0xffffffff + 66 * 64ull, 5 + 4 * 64, 0xaaaaaaaaaaaaaaaa, 6 * 64}, *result = contents<uint64_t>(results);
    for (int i = 0; i < 4; i++) expect(result[i] == expected[i], @"result %d is %#llx, not %#llx", i, result[i], expected[i]);
}

CASE("fragment.primitive-id-and-barycentrics") {
    if (!device.supportsShaderBarycentricCoordinates) refused(@"supportsShaderBarycentricCoordinates is NO");
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]], constant float2 *points [[buffer(0)]]) { return place(points[id], 96); }
fragment float4 f(float3 weights [[barycentric_coord]], uint primitive [[primitive_id]]) { return float4(weights, primitive); }
)metal");
    // Both windings, and the first vertex in each place the rasterizer may start from.
    Triangle triangles[] = {{{{0, 0}, {30, 0}, {0, 30}}}, {{{34, 30}, {60, 2}, {62, 31}}}, {{{79, 1}, {94, 30}, {65, 20}}},
                            {{{0, 32}, {0, 62}, {30, 32}}}, {{{60, 34}, {34, 62}, {62, 63}}}, {{{65, 52}, {79, 33}, {94, 62}}}};
    std::vector<Float2> points;
    for (const Triangle &triangle : triangles)
        for (expect::Position point : triangle) points.push_back({float(point.x), float(point.y)});
    id<MTLBuffer> vertices = buffer(points);
    id<MTLTexture> image = target(96, 96);
    render(passTo(image, MTLClearColorMake(9, 9, 9, 9)), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setVertexBuffer:vertices offset:0 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:18];
    });
    const Triangle *drawn = triangles;
    expectPixels(image, @"weights and primitive", ^Color(int x, int y) {
        for (int i = 0; i < 6; i++) {
            if (!covers(drawn[i], centre(x, y))) continue;
            std::array<double, 3> weight = weights(drawn[i], centre(x, y));
            return {float(weight[0]), float(weight[1]), float(weight[2]), float(i)};
        }
        return {9, 9, 9, 9};
    }, 0.001f);
}

CASE("fragment.vertex-only") {
    // Without rasterization the vertex function still runs, once for each vertex, and its writes stay.
    MTLRenderPipelineDescriptor *descriptor = renderDescriptor(library(@R"metal(
vertex void v(uint id [[vertex_id]], uint instance [[instance_id]], device uint *seen [[buffer(0)]]) {
    seen[instance * 100 + id] = instance * 1000 + id + 1;
}
)metal"));
    descriptor.rasterizationEnabled = NO;
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatInvalid;
    id<MTLRenderPipelineState> state = pipeline(descriptor);
    id<MTLBuffer> seen = buffer(300 * 4);
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.renderTargetWidth = pass.renderTargetHeight = 16;
    pass.defaultRasterSampleCount = 1;
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setVertexBuffer:seen offset:0 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:100 instanceCount:3];
    });
    for (uint32_t i = 0; i < 300; i++)
        require(contents<uint32_t>(seen)[i] == i / 100 * 1000 + i % 100 + 1, @"vertex %u of instance %u wrote %u", i % 100, i / 100,
                contents<uint32_t>(seen)[i]);
}

CASE("fragment.without-attachments") {
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment void f(float4 position [[position]], device uint *seen [[buffer(0)]]) { seen[uint(position.y) * 20 + uint(position.x)] += 1; }
)metal", ^(MTLRenderPipelineDescriptor *descriptor) { descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatInvalid; });
    id<MTLBuffer> seen = buffer(20 * 12 * 4);
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.renderTargetWidth = 20;
    pass.renderTargetHeight = 12;
    pass.defaultRasterSampleCount = 1;
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setFragmentBuffer:seen offset:0 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    for (int i = 0; i < 20 * 12; i++)
        require(contents<uint32_t>(seen)[i] == 1, @"(%d, %d) ran %u times", i % 20, i / 20, contents<uint32_t>(seen)[i]);
}

CASE("fragment.bindings-outlive-the-pipeline") {
    // What is bound stays when the pipeline changes, and only an offset may move.
    NSString *source = @R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f(constant float *values [[buffer(1)]], constant float &scale [[buffer(4)]],
                  texture2d<float> image [[texture(2)]]) {
    return float4(values[0], scale, image.read(uint2(0)).x, KIND);
}
)metal";
    id<MTLRenderPipelineState> states[2];
    for (int i = 0; i < 2; i++)
        states[i] = pipeline([source stringByReplacingOccurrencesOfString:@"KIND" withString:i ? @"values[1]" : @"-1"]);
    id<MTLRenderPipelineState> first = states[0], second = states[1];
    std::vector<float> values(256);
    for (size_t i = 0; i < 256; i++) values[i] = float(i);
    id<MTLBuffer> bound = buffer(values);
    id<MTLTexture> sampled = target(1, 1);
    Color texel = {42, 0, 0, 0};
    fill(sampled, &texel, 16);
    id<MTLTexture> image = target(8, 4);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        float scale = 7;
        [encoder setFragmentBuffer:bound offset:0 atIndex:1];
        [encoder setFragmentBytes:&scale length:4 atIndex:4];
        [encoder setFragmentTexture:sampled atIndex:2];
        for (NSUInteger x = 0; x < 8; x++) {
            [encoder setRenderPipelineState:x % 2 ? second : first];
            [encoder setFragmentBufferOffset:x * 32 atIndex:1];
            [encoder setScissorRect:{x, 0, 1, 4}];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
    });
    expectPixels(image, @"bindings", ^Color(int x, int) { return {float(x * 8), 7, 42, x % 2 ? float(x * 8 + 1) : -1.f}; });
}
