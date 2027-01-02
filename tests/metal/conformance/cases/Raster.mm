// SPDX-License-Identifier: BSD-2-Clause-Patent
// The fixed steps between the vertex and the fragment function.
#import "../Gpu.h"
#include "../expect/Raster.h"

using expect::centre;
using expect::Triangle;

namespace {

NSString *const plain = @R"metal(
vertex float4 v(uint id [[vertex_id]], constant float2 *points [[buffer(0)]]) { return place(points[id], 64); }
fragment float4 f(bool front [[front_facing]]) { return front ? float4(1, 0, 0, 1) : float4(0, 1, 0, 1); }
)metal";

NSString *const sheet = @R"metal(
vertex float4 v(uint id [[vertex_id]], constant float &depth [[buffer(0)]]) { return cover(id, depth); }
fragment float4 f(constant float4 &color [[buffer(0)]]) { return color; }
)metal";

MTLRenderPassDescriptor *depthPass(id<MTLTexture> depth, double clear) {
    return withDepth([MTLRenderPassDescriptor renderPassDescriptor], depth, clear);
}

id<MTLRenderPipelineState> depthOnly(NSString *source) {
    return pipeline(source, ^(MTLRenderPipelineDescriptor *descriptor) {
        descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatInvalid;
        descriptor.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        descriptor.fragmentFunction = nil;
    });
}

}  // namespace

CASE("raster.cull-and-winding") {
    id<MTLRenderPipelineState> state = pipeline(plain);
    // The left triangle turns clockwise on the screen, the right one the other way.
    std::vector<Float2> points = {{4, 4}, {28, 4}, {4, 60}, {36, 4}, {36, 60}, {60, 4}};
    id<MTLBuffer> vertices = buffer(points);
    for (MTLWinding front : {MTLWindingClockwise, MTLWindingCounterClockwise})
        for (MTLCullMode cull : {MTLCullModeNone, MTLCullModeFront, MTLCullModeBack}) {
            id<MTLTexture> image = target(64, 64);
            render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
                [encoder setRenderPipelineState:state];
                [encoder setFrontFacingWinding:front];
                [encoder setCullMode:cull];
                [encoder setVertexBuffer:vertices offset:0 atIndex:0];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            });
            std::vector<Color> drawn = colors(image);
            for (bool left : {true, false}) {
                bool isFront = left == (front == MTLWindingClockwise);
                bool isGone = cull != MTLCullModeNone && isFront == (cull == MTLCullModeFront);
                Color want = isGone ? Color{0, 0, 0, 0} : isFront ? Color{1, 0, 0, 1} : Color{0, 1, 0, 1};
                Color got = drawn[left ? 64 * 10 + 8 : 64 * 10 + 40];
                expect(got == want, @"winding %lu, cull mode %lu, %s triangle: %@, not %@", front, cull,
                       left ? "clockwise" : "counterclockwise", text(got), text(want));
            }
        }
}

CASE("raster.fill-lines") {
    id<MTLRenderPipelineState> state = pipeline(plain);
    std::vector<Float2> points = {{4.5, 4.5}, {58.5, 4.5}, {4.5, 58.5}};
    id<MTLBuffer> vertices = buffer(points);
    id<MTLTexture> image = target(64, 64);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setTriangleFillMode:MTLTriangleFillModeLines];
        [encoder setVertexBuffer:vertices offset:0 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    std::vector<Color> drawn = colors(image);
    for (int i = 8; i < 50; i++) {
        expect(drawn[size_t(4 * 64 + i)][3] == 1, @"the top edge is broken at x %d", i);
        expect(drawn[size_t(i * 64 + 4)][3] == 1, @"the left edge is broken at y %d", i);
    }
    expect(drawn[20 * 64 + 20][3] == 0, @"the inside is filled");
}

CASE("raster.scissor") {
    id<MTLRenderPipelineState> state = pipeline(sheet);
    MTLScissorRect rects[] = {{0, 0, 64, 64}, {3, 5, 40, 30}, {63, 63, 1, 1}, {10, 60, 54, 4}};
    __block std::vector<MTLScissorRect> used(rects, rects + 4);
    id<MTLTexture> image = target(64, 64);
    render(passTo(image, MTLClearColorMake(9, 9, 9, 9)), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        float depth = 0;
        [encoder setVertexBytes:&depth length:4 atIndex:0];
        for (size_t i = 0; i < used.size(); i++) {
            Color color = {float(i), 0, 0, 1};
            [encoder setScissorRect:used[i]];
            [encoder setFragmentBytes:&color length:16 atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
    });
    expectPixels(image, @"scissors", ^Color(int x, int y) {
        Color color{};
        for (size_t i = 0; i < used.size(); i++) {
            const MTLScissorRect &r = used[i];
            if (NSUInteger(x) >= r.x && NSUInteger(x) < r.x + r.width && NSUInteger(y) >= r.y && NSUInteger(y) < r.y + r.height)
                color = {float(i), 0, 0, 1};
        }
        return color;
    });
}

CASE("raster.viewport-and-depth-range") {
    id<MTLRenderPipelineState> state = depthOnly(sheet);
    id<MTLDepthStencilState> always = depthTest(MTLCompareFunctionAlways, true);
    MTLViewport viewports[] = {{0, 0, 32, 64, 0, 1}, {32, 0, 32, 32, 0.25, 0.75}, {32, 32, 16, 32, 1, 0}, {50, 40, 5, 7, 0.5, 0.5}};
    __block std::vector<MTLViewport> used(viewports, viewports + 4);
    id<MTLTexture> depth = target(64, 64, MTLPixelFormatDepth32Float);
    const float z = 0.25;
    render(depthPass(depth, 0.875), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setDepthStencilState:always];
        [encoder setVertexBytes:&z length:4 atIndex:0];
        for (const MTLViewport &viewport : used) {
            [encoder setViewport:viewport];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
    });
    std::vector<float> drawn = depths(depth);
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++) {
            double want = 0.875;
            for (const MTLViewport &v : used)
                if (x >= v.originX && x < v.originX + v.width && y >= v.originY && y < v.originY + v.height)
                    want = v.znear + (v.zfar - v.znear) * z;
            float got = drawn[size_t(y * 64 + x)];
            require(fabs(got - want) < 1e-6, @"the depth at (%d, %d) is %g, not %g", x, y, got, want);
        }
}

CASE("raster.viewport-array") {
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
struct Out {
    float4 position [[position]];
    uint viewport [[viewport_array_index]];
    float which [[flat]];
};
vertex Out v(uint id [[vertex_id]], uint instance [[instance_id]]) { return {cover(id), instance, float(instance)}; }
fragment float4 f(Out in [[stage_in]]) { return float4(in.which, in.viewport, 0, 1); }
)metal", ^(MTLRenderPipelineDescriptor *descriptor) { descriptor.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle; });
    __block std::vector<MTLViewport> viewports;
    __block std::vector<MTLScissorRect> scissors;
    for (NSUInteger i = 0; i < 16; i++) {
        viewports.push_back({double(i % 4 * 16), double(i / 4 * 16), 16, 16, 0, 1});
        scissors.push_back({i % 4 * 16 + 1, i / 4 * 16, 15, 16 - i});
    }
    id<MTLTexture> image = target(64, 64);
    render(passTo(image, MTLClearColorMake(99, 0, 0, 0)), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setViewports:viewports.data() count:16];
        [encoder setScissorRects:scissors.data() count:16];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:16];
    });
    expectPixels(image, @"sixteen viewports", ^Color(int x, int y) {
        int i = y / 16 * 4 + x / 16;
        if (x % 16 == 0 || y % 16 >= 16 - i) return {99, 0, 0, 0};
        return {float(i), float(i), 0, 1};
    });
}

namespace {

NSString *const layered = @R"metal(
struct Out {
    float4 position [[position]];
    uint layer [[render_target_array_index]];
    float which [[flat]];
};
vertex Out v(uint id [[vertex_id]], uint instance [[instance_id]]) { return {cover(id), instance, float(instance + 1)}; }
fragment float4 f(Out in [[stage_in]]) { return float4(in.which, in.layer, 0, 1); }
)metal";

}  // namespace

CASE("raster.layers") {
    id<MTLRenderPipelineState> state = pipeline(layered, ^(MTLRenderPipelineDescriptor *descriptor) {
        descriptor.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
    });
    struct {
        MTLTextureType type;
        NSUInteger layers;
        const char *name;
    } kinds[] = {{MTLTextureType2DArray, 5, "2D array"}, {MTLTextureTypeCube, 6, "cube"}, {MTLTextureType3D, 7, "3D"}};
    for (auto &kind : kinds) {
        MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatRGBA32Float, 16, 16);
        descriptor.textureType = kind.type;
        if (kind.type == MTLTextureType2DArray) descriptor.arrayLength = kind.layers;
        if (kind.type == MTLTextureType3D) descriptor.depth = kind.layers;
        id<MTLTexture> image = texture(descriptor);
        MTLRenderPassDescriptor *pass = passTo(image, MTLClearColorMake(50, 0, 0, 0));
        pass.renderTargetArrayLength = kind.layers;
        NSUInteger drawn = kind.layers - 1;                // the last layer is only cleared
        render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder setRenderPipelineState:state];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:drawn];
        });
        bool volume = kind.type == MTLTextureType3D;
        std::vector<Color> planes = volume ? colors(image) : std::vector<Color>();
        for (NSUInteger layer = 0; layer < kind.layers; layer++) {
            std::vector<Color> pixels = volume ? std::vector<Color>(planes.begin() + layer * 256, planes.begin() + (layer + 1) * 256)
                                               : colors(image, 0, layer);
            expectPixels(pixels, 16, [NSString stringWithFormat:@"%s, layer %lu", kind.name, layer], ^Color(int, int) {
                if (layer == drawn) return {50, 0, 0, 0};
                return {float(layer + 1), float(layer), 0, 1};
            });
        }
    }
}

CASE("raster.vertex-amplification") {
    if (![device supportsVertexAmplificationCount:2]) refused(@"supportsVertexAmplificationCount:2 is NO");
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
struct Out {
    float4 position [[position]];
    uint layer [[render_target_array_index]];
    float view [[flat]];
    float shared [[flat]];
};
vertex Out v(uint id [[vertex_id]], ushort view [[amplification_id]], ushort views [[amplification_count]]) {
    float4 position = cover(id);
    return {position, 0, float(view), float(views)};
}
fragment float4 f(Out in [[stage_in]]) { return float4(in.view, in.layer, in.shared, 1); }
)metal", ^(MTLRenderPipelineDescriptor *descriptor) {
        descriptor.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        descriptor.maxVertexAmplificationCount = 2;
    });
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatRGBA32Float, 16, 16);
    descriptor.textureType = MTLTextureType2DArray;
    descriptor.arrayLength = 3;
    id<MTLTexture> image = texture(descriptor);
    MTLRenderPassDescriptor *pass = passTo(image, MTLClearColorMake(50, 50, 50, 50));
    pass.renderTargetArrayLength = 3;
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
        MTLVertexAmplificationViewMapping mappings[] = {{0, 2}, {0, 0}};
        [encoder setRenderPipelineState:state];
        [encoder setVertexAmplificationCount:2 viewMappings:mappings];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    Color wanted[] = {{1, 0, 2, 1}, {50, 50, 50, 50}, {0, 2, 2, 1}};
    for (NSUInteger layer = 0; layer < 3; layer++) {
        Color want = wanted[layer];
        expectPixels(colors(image, 0, layer), 16, [NSString stringWithFormat:@"layer %lu", layer], ^Color(int, int) { return want; });
    }
}

CASE("raster.amplified-views") {
    // Where two views go, with a position of their own each: past the first 100 columns the second. An instance fills half the height.
    if (![device supportsVertexAmplificationCount:2]) refused(@"supportsVertexAmplificationCount:2 is NO");
    id<MTLLibrary> functions = library(@R"metal(
struct Out {
    float4 position [[position]];
    float3 told [[flat]];
};
struct Placed {
    float4 position [[position]];
    float3 told [[flat]];
    uint layer [[render_target_array_index]];
};
float4 corner(uint id, uint instance, uint view) {
    return place(float2(id & 1 ? 600 : view * 100, (instance + (id >> 1)) * 400), float2(600, 800));
}
vertex Out v(uint id [[vertex_id]], uint instance [[instance_id]], ushort view [[amplification_id]], ushort views [[amplification_count]]) {
    return {corner(id, instance, view), float3(view, views, instance)};
}
vertex Placed placed(uint id [[vertex_id]], uint instance [[instance_id]], ushort view [[amplification_id]],
                     ushort views [[amplification_count]], constant uint &layer [[buffer(0)]]) {
    return {corner(id, instance, view), float3(view, views, instance), layer};
}
fragment float4 f(Out in [[stage_in]], ushort view [[amplification_id]]) { return float4(in.told, view); }
)metal");
    static constexpr MTLVertexAmplificationViewMapping apart[] = {{0, 0}, {1, 1}}, beside[] = {{0, 1}, {1, 1}}, crossed[] = {{1, 1}, {0, 0}};
    const struct {
        NSString *name;
        NSUInteger count;
        const MTLVertexAmplificationViewMapping *mappings;
        uint32_t base;                                     // the layer that the vertex function says
        int layer[2], viewport[2];                         // where each view ends up
    } ways[] = {
        {@"a layer and a viewport for each", 2, apart, 0, {0, 1}, {0, 1}},
        {@"in the second layer", 2, beside, 0, {1, 1}, {0, 1}},
        {@"crossed", 2, crossed, 0, {1, 0}, {1, 0}},
        {@"one layer further", 2, apart, 1, {1, 2}, {0, 1}},
        {@"one of the two", 1, crossed, 0, {1}, {1}},
        {@"one, by default", 0, nullptr, 0, {0}, {0}},
    };
    auto drawing = [&](NSString *vertex) {
        MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
        descriptor.vertexFunction = function(functions, vertex);
        descriptor.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        descriptor.maxVertexAmplificationCount = 2;
        return pipeline(descriptor);
    };
    id<MTLRenderPipelineState> plain = drawing(@"v"), placed = drawing(@"placed");
    id<MTLBuffer> arguments = buffer(std::vector<uint32_t>{4, 2, 0, 0});
    MTLTextureDescriptor *layered = textureDescriptor(MTLPixelFormatRGBA32Float, 1200, 800);     // more than one part of it for a tiling GPU
    layered.textureType = MTLTextureType2DArray;
    layered.arrayLength = 3;
    id<MTLTexture> image = texture(layered);
    for (const auto &way : ways) {
        MTLRenderPassDescriptor *pass = passTo(image, MTLClearColorMake(-1, -1, -1, -1));
        pass.renderTargetArrayLength = 3;
        render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
            const MTLViewport viewports[] = {{0, 0, 600, 800, 0, 1}, {600, 0, 600, 800, 0, 1}};
            [encoder setViewports:viewports count:2];
            [encoder setRenderPipelineState:way.base ? placed : plain];
            [encoder setVertexBytes:&way.base length:4 atIndex:0];
            if (way.count) [encoder setVertexAmplificationCount:way.count viewMappings:way.mappings];
            if (way.base) [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip indirectBuffer:arguments indirectBufferOffset:0];
            else [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:2];
        });
        const int count = std::max<int>(int(way.count), 1);
        for (int layer = 0; layer < 3; layer++)
            expectPixels(colors(image, 0, NSUInteger(layer)), 1200, [NSString stringWithFormat:@"%@, %d", way.name, layer], ^Color(int x, int y) {
                for (int view = 0; view < count; view++)
                    if (way.layer[view] == layer && x / 600 == way.viewport[view] && x % 600 >= 100 * view)
                        return {float(view), float(count), float(y / 400), float(view)};
                return {-1, -1, -1, -1};
            });
    }
}

CASE("raster.amplified-patches-and-meshes") {
    // It works or is refused, and that when the pipeline is made.
    if (![device supportsVertexAmplificationCount:2]) refused(@"supportsVertexAmplificationCount:2 is NO");
    id<MTLLibrary> functions = library(@R"metal(
struct Vertex { float4 position [[position]]; };
[[patch(quad, 4)]] vertex Vertex patch(float2 at [[position_in_patch]], ushort view [[amplification_id]]) { return {float4(at, view, 1)}; }
[[mesh]] void meshes(mesh<Vertex, void, 3, 1, topology::triangle> out, ushort view [[amplification_id]]) {
    out.set_primitive_count(1);
    for (uint i = 0; i < 3; i++) {
        out.set_vertex(i, {cover(i, view)});
        out.set_index(i, i);
    }
}
fragment float4 f() { return 1; }
)metal");
    NSError *error;
    MTLRenderPipelineDescriptor *patches = renderDescriptor(functions);
    patches.vertexFunction = function(functions, @"patch");
    patches.maxVertexAmplificationCount = 2;
    if (![device newRenderPipelineStateWithDescriptor:patches error:&error])
        expect(error.localizedDescription.length, @"patches are refused without a reason");
    error = nil;
    MTLMeshRenderPipelineDescriptor *meshes = [MTLMeshRenderPipelineDescriptor new];
    meshes.meshFunction = function(functions, @"meshes");
    meshes.fragmentFunction = function(functions, @"f");
    meshes.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    meshes.maxVertexAmplificationCount = 2;
    if (![device newRenderPipelineStateWithMeshDescriptor:meshes options:MTLPipelineOptionNone reflection:nil error:&error])
        expect(error.localizedDescription.length, @"meshes are refused without a reason");
}

CASE("raster.clip-distances") {
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
struct Out {
    float4 position [[position]];
    float distances [[clip_distance]][3];
};
vertex Out v(uint id [[vertex_id]]) {
    float2 pixel = float2(id == 1 ? 128 : 0, id == 2 ? 128 : 0);
    return {place(pixel, 64), {pixel.x - 10.25f, 50.25f - pixel.y, 90.25f - pixel.x - pixel.y}};
}
fragment float4 f() { return 1; }
)metal");
    id<MTLTexture> image = target(64, 64);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    expectPixels(image, @"three planes", ^Color(int x, int y) {
        double cx = x + 0.5, cy = y + 0.5;
        float kept = cx >= 10.25 && cy <= 50.25 && cx + cy <= 90.25;
        return {kept, kept, kept, kept};
    });
}

namespace {

// Depth runs from -0.5 at the left edge of the image to 1.5 at the right.
NSString *const ramp = @R"metal(
vertex float4 v(uint id [[vertex_id]]) {
    float2 pixel = float2(id == 1 ? 128 : 0, id == 2 ? 128 : 0);
    return place(pixel, 64, pixel.x / 32 - 0.5);
}
)metal";

}  // namespace

CASE("raster.depth-clip-and-clamp") {
    id<MTLRenderPipelineState> state = depthOnly(ramp);
    id<MTLDepthStencilState> always = depthTest(MTLCompareFunctionAlways, true);
    for (MTLDepthClipMode mode : {MTLDepthClipModeClip, MTLDepthClipModeClamp}) {
        id<MTLTexture> depth = target(64, 64, MTLPixelFormatDepth32Float);
        render(depthPass(depth, 0.5), ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder setRenderPipelineState:state];
            [encoder setDepthStencilState:always];
            [encoder setDepthClipMode:mode];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        });
        std::vector<float> drawn = depths(depth);
        for (int x = 0; x < 64; x++) {
            double z = (x + 0.5) / 32 - 0.5;
            double want = z >= 0 && z <= 1 ? z : mode == MTLDepthClipModeClamp ? fmin(fmax(z, 0), 1) : 0.5;
            float got = drawn[size_t(20 * 64 + x)];
            expect(fabs(got - want) < 1e-5, @"%s: the depth at x %d is %g, not %g", mode == MTLDepthClipModeClip ? "clip" : "clamp", x, got,
                   want);
        }
    }
}

CASE("raster.depth-bias") {
    id<MTLRenderPipelineState> level = depthOnly(sheet), slope = depthOnly(ramp);
    id<MTLDepthStencilState> always = depthTest(MTLCompareFunctionAlways, true);
    struct {
        bool sloped;
        float constant, slope, clamp;
        double added;
    } biases[] = {
        {false, 4096, 0, 0, 4096 * 0x1p-25},               // a unit is the last place of the depth 0.25
        {false, -4096, 0, 0, -4096 * 0x1p-25},
        {true, 0, 2, 0, 2 / 32.},
        {true, 0, 2, 0.01f, 0.01},
        {true, 0, -2, -0.01f, -0.01},
    };
    for (auto &bias : biases) {
        id<MTLTexture> depth = target(64, 64, MTLPixelFormatDepth32Float);
        id<MTLRenderPipelineState> state = bias.sloped ? slope : level;
        float constant = bias.constant, scale = bias.slope, clamp = bias.clamp, z = 0.25;
        render(depthPass(depth, 0), ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder setRenderPipelineState:state];
            [encoder setDepthStencilState:always];
            [encoder setVertexBytes:&z length:4 atIndex:0];
            [encoder setDepthBias:constant slopeScale:scale clamp:clamp];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        });
        int x = 24;                                        // where the ramp is at 0.265625
        double want = (bias.sloped ? (x + 0.5) / 32 - 0.5 : z) + bias.added;
        float got = depths(depth)[size_t(10 * 64 + x)];
        expect(fabs(got - want) < 2e-6, @"bias %g, slope scale %g, clamp %g: the depth is %.7g, not %.7g", constant, scale, clamp, got, want);
    }
}

CASE("raster.guard-band") {
    // Triangles that reach far outside the image, by an amount that still has exact edges in it.
    id<MTLRenderPipelineState> state = pipeline(plain);
    for (double reach : {1024., 8192., 32768.}) {
        Triangle triangle = {{{-reach, 32.25}, {reach, 32.25}, {32.25, -reach}}};
        std::vector<Float2> points;
        for (expect::Position point : triangle) points.push_back({float(point.x), float(point.y)});
        id<MTLBuffer> vertices = buffer(points);
        id<MTLTexture> image = target(64, 64);
        render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder setRenderPipelineState:state];
            [encoder setVertexBuffer:vertices offset:0 atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        });
        std::vector<Color> drawn = colors(image);
        for (int i = 0; i < 64 * 64; i++) {
            bool want = covers(triangle, centre(i % 64, i / 64)), got = drawn[size_t(i)][3] == 1;
            if (want == got) continue;
            mismatch(@"corners %g away: (%d, %d) is %s", reach, i % 64, i / 64, got ? "drawn" : "missing");
            break;
        }
    }
}

// All of the quality on the left, a quarter of it on the right, and half from the top to the bottom.
static void rate() {
    constexpr int side = 256;
    const float across[] = {1, 1, 0.25, 0.25}, down[] = {0.5, 0.5};
    const MTLSize samples = MTLSizeMake(4, 2, 0);
    MTLRasterizationRateLayerDescriptor *layer = [[MTLRasterizationRateLayerDescriptor alloc] initWithSampleCount:samples horizontal:across vertical:down];
    id<MTLRasterizationRateMap> map = [device newRasterizationRateMapWithDescriptor:
        [MTLRasterizationRateMapDescriptor rasterizationRateMapDescriptorWithScreenSize:MTLSizeMake(side, side, 0) layer:layer]];
    require(map, @"no rate map");
    const MTLSize physical = [map physicalSizeForLayer:0];
    require(physical.width >= 160 && physical.width <= side && physical.height >= side / 2 && physical.height <= side,
            @"%d pixels of these qualities are %lu by %lu", side, physical.width, physical.height);

    std::vector<Float2> places;                            // on the screen
    for (int y = 6; y < side; y += 20)
        for (int x = 6; x < side; x += 20) places.push_back({float(x), float(y)});
    id<MTLBuffer> screen = buffer(places), there = buffer(places.size() * sizeof(Float2)), back = buffer(places.size() * sizeof(Float2));
    const MTLSizeAndAlign size = map.parameterBufferSizeAndAlign;
    id<MTLBuffer> data = buffer(size.align + size.size);
    [map copyParameterDataToBuffer:data offset:size.align];
    id<MTLComputePipelineState> maps = kernel(@R"metal(
kernel void run(constant rasterization_rate_map_data &data [[buffer(0)]], device const float2 *screen [[buffer(1)]],
                device float2 *there [[buffer(2)]], device float2 *back [[buffer(3)]], uint i [[thread_position_in_grid]]) {
    rasterization_rate_map_decoder map(data);
    there[i] = map.map_screen_to_physical_coordinates(screen[i]);
    back[i] = map.map_physical_to_screen_coordinates(there[i]);
}
)metal");
    dispatch(maps, MTLSizeMake(places.size(), 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setBuffer:data offset:size.align atIndex:0];
        [encoder setBuffer:screen offset:0 atIndex:1];
        [encoder setBuffer:there offset:0 atIndex:2];
        [encoder setBuffer:back offset:0 atIndex:3];
    });

    // The first draw leaves where on the screen each fragment is and counts them, the second adds one to each pixel, which it reads.
    id<MTLLibrary> functions = library(@R"metal(
struct Out {
    float4 position [[position]];
    float2 screen;
};
vertex Out v(uint id [[vertex_id]]) {
    float4 position = cover(id);
    return {position, (position.xy * float2(1, -1) + 1) * 128};
}
fragment float4 f(Out in [[stage_in]], device atomic_uint *counts [[buffer(0)]]) {
    if (in.screen.x < 80 || in.screen.x > 176) atomic_fetch_add_explicit(&counts[in.screen.x > 176], 1, memory_order_relaxed);
    return float4(in.screen, 0, 1);
}
fragment float4 add(float4 color [[color(0)]]) { return color + float4(0, 0, 1, 0); }
)metal");
    MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
    id<MTLRenderPipelineState> state = pipeline(descriptor);
    descriptor.fragmentFunction = function(functions, @"add");
    id<MTLRenderPipelineState> adds = pipeline(descriptor);
    id<MTLTexture> image = target(physical.width, physical.height);
    id<MTLBuffer> counts = buffer(8);
    MTLRenderPassDescriptor *pass = passTo(image);
    pass.rasterizationRateMap = map;
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setViewport:{0, 0, side, side, 0, 1}];
        [encoder setFragmentBuffer:counts offset:0 atIndex:0];
        for (id<MTLRenderPipelineState> one : {state, adds}) {
            [encoder setRenderPipelineState:one];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
    });

    const std::vector<Color> drawn = colors(image);
    for (size_t i = 0; i < places.size(); i++) {
        const auto [x, y] = places[i];
        const MTLCoordinate2D at = [map mapScreenToPhysicalCoordinates:MTLCoordinate2DMake(x, y) forLayer:0];
        const MTLCoordinate2D again = [map mapPhysicalToScreenCoordinates:at forLayer:0];
        const Float2 mapped = contents<Float2>(there)[i], unmapped = contents<Float2>(back)[i];
        expect(at.x <= x && at.y <= y && fabsf(again.x - x) < 0.1f && fabsf(again.y - y) < 0.1f,
               @"(%g, %g) is mapped to (%g, %g) and back to (%g, %g)", x, y, at.x, at.y, again.x, again.y);
        expect(fabsf(mapped[0] - at.x) < 0.1f && fabsf(mapped[1] - at.y) < 0.1f && fabsf(unmapped[0] - x) < 0.1f && fabsf(unmapped[1] - y) < 0.1f,
               @"in a kernel (%g, %g) is mapped to (%g, %g), not (%g, %g), and back to (%g, %g)", x, y, mapped[0], mapped[1], at.x, at.y, unmapped[0],
               unmapped[1]);
        const Color pixel = drawn[size_t(at.y) * physical.width + size_t(at.x)];
        expect(fabsf(pixel[0] - x) <= 4 && fabsf(pixel[1] - y) <= 2 && pixel[2] == 1 && pixel[3] == 1, @"the pixel for (%g, %g) is %@", x, y,
               text(pixel));
    }
    const uint32_t *fragments = contents<uint32_t>(counts), all = 80 * side;
    expect(fragments[0] >= all / 2 && fragments[0] <= all, @"%u fragments for %u pixels of half the quality", fragments[0], all);
    expect(fragments[1] >= all / 8 && fragments[1] <= all / 2, @"%u fragments for %u pixels of an eighth of the quality", fragments[1], all);
}
PARTNER(rateAgain) {
    rate();
    channel.send(1);
}

CASE("raster.rate-map", 60) {
    expect([device supportsRasterizationRateMapWithLayerCount:1], @"supportsRasterizationRateMapWithLayerCount: is NO for one layer");
    expect(![device supportsRasterizationRateMapWithLayerCount:0], @"supportsRasterizationRateMapWithLayerCount: is YES for none");
    rate();
    again("rateAgain");
}
