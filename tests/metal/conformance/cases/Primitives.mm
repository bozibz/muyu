// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../Gpu.h"
#include "../expect/Raster.h"

using expect::centre;
using expect::Position;

namespace {

NSString *const shapes = @R"metal(
vertex float4 v(uint id [[vertex_id]], constant float2 *points [[buffer(0)]]) { return place(points[id], 64); }
fragment float4 f() { return 1; }
)metal";

std::vector<Position> randomPoints(size_t count) {
    std::mt19937 random(7);
    std::vector<Position> points(count);
    for (Position &point : points) point = {double(random() % 1280) / 16 - 8, double(random() % 1280) / 16 - 8};
    return points;
}

// A 64x64 image that counts how often each pixel is drawn.
id<MTLTexture> count(const std::vector<Position> &points, void (^draw)(id<MTLRenderCommandEncoder>)) {
    std::vector<Float2> positions;
    for (Position point : points) positions.push_back({float(point.x), float(point.y)});
    id<MTLRenderPipelineState> counting = pipeline(shapes, ^(MTLRenderPipelineDescriptor *descriptor) {
        MTLRenderPipelineColorAttachmentDescriptor *color = descriptor.colorAttachments[0];
        color.pixelFormat = MTLPixelFormatRGBA16Float;
        color.blendingEnabled = YES;
        color.destinationRGBBlendFactor = color.destinationAlphaBlendFactor = MTLBlendFactorOne;
    });
    id<MTLTexture> image = target(64, 64, MTLPixelFormatRGBA16Float);
    id<MTLBuffer> vertices = buffer(positions);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:counting];
        [encoder setVertexBuffer:vertices offset:0 atIndex:0];
        draw(encoder);
    });
    return image;
}

void expectTriangles(id<MTLTexture> image, NSString *what, const std::vector<expect::Triangle> &triangles) {
    expectPixels(image, what, ^Color(int x, int y) {
        float hits = 0;
        for (const expect::Triangle &triangle : triangles) hits += covers(triangle, centre(x, y));
        return {hits, hits, hits, hits};
    });
}

std::vector<expect::Triangle> strip(const std::vector<Position> &points, const std::vector<uint32_t> &indices, uint32_t restart) {
    std::vector<expect::Triangle> triangles;
    for (size_t i = 0; i + 2 < indices.size(); i++)
        if (indices[i] != restart && indices[i + 1] != restart && indices[i + 2] != restart)
            triangles.push_back({points[indices[i]], points[indices[i + 1]], points[indices[i + 2]]});
    return triangles;
}

NSString *const identities = @R"metal(
struct Out {
    float4 position [[position]];
    float size [[point_size]];
    uint4 ids [[flat]];
};
vertex Out v(uint vertexID [[vertex_id]], uint instance [[instance_id]], uint baseVertex [[base_vertex]],
             uint baseInstance [[base_instance]]) {
    float2 pixel = float2(vertexID - baseVertex, instance - baseInstance) + 0.5;
    return {place(pixel, 16), 1, uint4(vertexID, instance, baseVertex, baseInstance)};
}
fragment uint4 f(Out in [[stage_in]]) { return in.ids; }
)metal";

using Ids = std::array<uint32_t, 4>;

// Draws points that say which vertex and instance they are; expects one at (index, instance) for each index.
void expectIdentities(NSString *what, const std::vector<uint32_t> &indices, uint32_t instances, int32_t baseVertex,
                      uint32_t baseInstance, void (^draw)(id<MTLRenderCommandEncoder>)) {
    static id<MTLRenderPipelineState> naming = pipeline(identities, ^(MTLRenderPipelineDescriptor *descriptor) {
        descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Uint;
    });
    id<MTLTexture> image = target(16, 16, MTLPixelFormatRGBA32Uint);
    render(passTo(image, MTLClearColorMake(77, 77, 77, 77)), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:naming];
        draw(encoder);
    });
    std::vector<Ids> drawn = read<Ids>(image), wanted(256, Ids{77, 77, 77, 77});
    for (uint32_t index : indices)
        for (uint32_t i = 0; i < instances; i++)
            wanted[i * 16 + index] = {index + uint32_t(baseVertex), baseInstance + i, uint32_t(baseVertex), baseInstance};
    for (size_t i = 0; i < 256; i++) {
        if (drawn[i] == wanted[i]) continue;
        return mismatch(@"%@: at (%zu, %zu) vertex %u, instance %u, bases %d and %u; not %u, %u, %d and %u", what, i % 16, i / 16,
                        drawn[i][0], drawn[i][1], int(drawn[i][2]), drawn[i][3], wanted[i][0], wanted[i][1], int(wanted[i][2]),
                        wanted[i][3]);
    }
}

}  // namespace

CASE("draw.triangles") {
    std::vector<Position> points = randomPoints(90);
    std::vector<expect::Triangle> triangles;
    for (size_t i = 0; i < points.size(); i += 3) triangles.push_back({points[i], points[i + 1], points[i + 2]});
    expectTriangles(count(points, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:90];
    }), @"triangles", triangles);
}

CASE("draw.shared-edges") {
    // A mesh over the whole image with inner corners moved about: no pixel is missed or drawn twice.
    std::mt19937 random(3);
    Position corners[9][9];
    for (int y = 0; y < 9; y++)
        for (int x = 0; x < 9; x++) {
            bool inner = x % 8 && y % 8;
            corners[y][x] = {x * 8 + (inner ? double(random() % 96) / 16 - 3 : 0), y * 8 + (inner ? double(random() % 96) / 16 - 3 : 0)};
        }
    std::vector<Position> points;
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++)
            points.insert(points.end(), {corners[y][x], corners[y][x + 1], corners[y + 1][x], corners[y + 1][x], corners[y][x + 1],
                                         corners[y + 1][x + 1]});
    id<MTLTexture> image = count(points, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:8 * 8 * 6];
    });
    expectPixels(image, @"mesh", ^Color(int, int) { return {1, 1, 1, 1}; });
}

CASE("draw.strips-and-restart") {
    std::vector<Position> points = randomPoints(24);
    std::vector<uint32_t> all(24);
    for (uint32_t i = 0; i < 24; i++) all[i] = i;
    expectTriangles(count(points, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:24];
    }), @"strip", strip(points, all, ~0u));

    std::vector<uint32_t> wide = {0, 1, 2, 3, ~0u, 9, 8, 7, 6, 5, ~0u, ~0u, 20, 21, ~0u, 22, 3, 4};
    std::vector<uint16_t> narrow(wide.begin(), wide.end());
    id<MTLBuffer> wideIndices = buffer(wide), narrowIndices = buffer(narrow);
    for (bool is32 : {false, true})
        expectTriangles(count(points, ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:wide.size()
                                 indexType:is32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16 indexBuffer:is32 ? wideIndices : narrowIndices
                         indexBufferOffset:0];
        }), is32 ? @"32-bit restart" : @"16-bit restart", strip(points, wide, ~0u));
}

CASE("draw.lines") {
    // How a line ends is the device's choice; that it is one pixel wide and unbroken in between is not.
    std::vector<Position> points = {{4.5, 10.5}, {40.5, 10.5}, {50.5, 4.5}, {50.5, 60.5}, {4.5, 20.5}, {30.5, 20.5}, {30.5, 50.5}};
    id<MTLTexture> image = count(points, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:4];
        [encoder drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:4 vertexCount:3];
    });
    std::vector<Color> drawn = colors(image);
    auto isEnd = [&](int x, int y) {
        for (Position point : points)
            if (int(point.x) == x && int(point.y) == y) return true;
        return false;
    };
    auto between = [](double value, double a, double b) { return value > a && value < b; };
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++) {
            if (isEnd(x, y)) continue;
            float want = (y == 10 && between(x, 4, 40)) || (x == 50 && between(y, 4, 60)) || (y == 20 && between(x, 4, 30)) ||
                         (x == 30 && between(y, 20, 50));
            float got = drawn[size_t(y * 64 + x)][0];
            require(got == want, @"(%d, %d) is drawn %g times, not %g", x, y, got, want);
        }
}

// The two types that OpenGL has beside Metal's, by the numbers the system's OpenGL ES passes.
constexpr MTLPrimitiveType lineLoop = MTLPrimitiveType(5), triangleFan = MTLPrimitiveType(6);

CASE("draw.fans-and-loops") {
    std::vector<Position> points = randomPoints(24);
    const auto fan = [&](const std::vector<uint32_t> &indices) {
        std::vector<expect::Triangle> triangles;
        for (size_t first = 0, i = 0; i <= indices.size(); i++) {
            if (i < indices.size() && indices[i] != ~0u) continue;
            for (size_t j = first + 2; j < i; j++) triangles.push_back({points[indices[first]], points[indices[j - 1]], points[indices[j]]});
            first = i + 1;
        }
        return triangles;
    };
    // Closed rectangles, whose corners are the device's choice as the ends of lines are.
    const std::vector<Position> corners = {{4.5, 4.5}, {20.5, 4.5}, {20.5, 30.5}, {4.5, 30.5}, {30.5, 10.5}, {60.5, 10.5}, {60.5, 50.5}, {30.5, 50.5}};
    const auto expectLoops = [&](id<MTLTexture> image, NSString *what, size_t loops) {
        const std::vector<Color> drawn = colors(image);
        for (int y = 0; y < 64; y++)
            for (int x = 0; x < 64; x++) {
                float want = 0;
                bool isCorner = false;
                for (size_t i = 0; i < loops; i++) {
                    const int left = int(corners[4 * i].x), top = int(corners[4 * i].y), right = int(corners[4 * i + 2].x), low = int(corners[4 * i + 2].y);
                    const bool side = x == left || x == right, end = y == top || y == low;
                    isCorner |= side && end;
                    want += (side && y > top && y < low) || (end && x > left && x < right);
                }
                const float got = drawn[size_t(y * 64 + x)][0];
                require(isCorner || got == want, @"%@: (%d, %d) is drawn %g times, not %g", what, x, y, got, want);
            }
    };

    const std::vector<uint32_t> fans = {0, 1, 2, 3, 4, ~0u, 9, 8, 7, ~0u, ~0u, 20, 21, ~0u, 5, 6, 11, 12}, loops = {0, 1, 2, 3, ~0u, 4, 5, 6, 7};
    std::vector<uint32_t> some(9);
    for (uint32_t i = 0; i < 9; i++) some[i] = i + 3;
    expectTriangles(count(points, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder drawPrimitives:triangleFan vertexStart:3 vertexCount:9];
    }), @"fan", fan(some));
    expectLoops(count(corners, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder drawPrimitives:lineLoop vertexStart:0 vertexCount:4];
    }), @"loop", 1);

    for (const bool is32 : {false, true}) {
        const auto indices = [&](const std::vector<uint32_t> &wide) { return is32 ? buffer(wide) : buffer(std::vector<uint16_t>(wide.begin(), wide.end())); };
        const MTLIndexType type = is32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16;
        id<MTLBuffer> fanned = indices(fans), looped = indices(loops);
        expectTriangles(count(points, ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder drawIndexedPrimitives:triangleFan indexCount:fans.size() indexType:type indexBuffer:fanned indexBufferOffset:0];
        }), is32 ? @"fans of 32-bit indices" : @"fans of 16-bit indices", fan(fans));
        expectLoops(count(corners, ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder drawIndexedPrimitives:lineLoop indexCount:loops.size() indexType:type indexBuffer:looped indexBufferOffset:0];
        }), is32 ? @"loops of 32-bit indices" : @"loops of 16-bit indices", 2);
    }

    const MTLDrawPrimitivesIndirectArguments plain = {9, 1, 3, 0};
    const MTLDrawIndexedPrimitivesIndirectArguments indexed = {uint32_t(loops.size()), 1, 0, 0, 0};
    id<MTLBuffer> plainArguments = buffer(std::vector{plain}), indexedArguments = buffer(std::vector{indexed}), looped = buffer(loops);
    expectTriangles(count(points, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder drawPrimitives:triangleFan indirectBuffer:plainArguments indirectBufferOffset:0];
    }), @"indirect fan", fan(some));
    expectLoops(count(corners, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder drawIndexedPrimitives:lineLoop indexType:MTLIndexTypeUInt32 indexBuffer:looped indexBufferOffset:0 indirectBuffer:indexedArguments
                  indirectBufferOffset:0];
    }), @"indirect loops", 2);
}

CASE("draw.points") {
    id<MTLRenderPipelineState> sprites = pipeline(@R"metal(
struct Out {
    float4 position [[position]];
    float size [[point_size]];
};
vertex Out v(uint id [[vertex_id]], constant float4 *points [[buffer(0)]]) { return {place(points[id].xy, 64), points[id].z}; }
fragment float4 f(float2 at [[point_coord]]) { return float4(at, 1, 1); }
)metal");
    std::vector<Color> points = {{8.5, 8.5, 1}, {20.5, 9.5, 7}, {40, 12, 4}, {30, 40, 32}};
    id<MTLTexture> image = target(64, 64);
    id<MTLBuffer> vertices = buffer(points);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:sprites];
        [encoder setVertexBuffer:vertices offset:0 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:4];
    });
    expectPixels(image, @"sprites", ^Color(int x, int y) {
        for (Color point : points) {
            float u = (x + 0.5f - point[0]) / point[2] + 0.5f, w = (y + 0.5f - point[1]) / point[2] + 0.5f;
            if (u > 0 && u < 1 && w > 0 && w < 1) return {u, w, 1, 1};
        }
        return {0, 0, 0, 0};
    }, 0.002f);
}

CASE("draw.vertex-start") {
    std::vector<uint32_t> indices = {0, 1, 2, 3, 4};
    // vertex_id counts from vertexStart, and base_vertex says it.
    expectIdentities(@"plain", indices, 1, 0, 0, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:5];
    });
    expectIdentities(@"instances", indices, 3, 0, 0, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:5 instanceCount:3];
    });
    expectIdentities(@"start and base instance", indices, 3, 11, 9, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:11 vertexCount:5 instanceCount:3 baseInstance:9];
    });
    expectIdentities(@"nothing", {}, 0, 0, 0, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:5 instanceCount:0];
    });
}

CASE("draw.indexed") {
    std::vector<uint32_t> indices = {5, 3, 9, 0, 15}, wide = {99, 99};
    wide.insert(wide.end(), indices.begin(), indices.end());
    std::vector<uint16_t> narrow(wide.begin(), wide.end());
    for (MTLIndexType type : {MTLIndexTypeUInt16, MTLIndexTypeUInt32}) {
        id<MTLBuffer> source = type == MTLIndexTypeUInt16 ? buffer(narrow) : buffer(wide);
        NSUInteger skipped = type == MTLIndexTypeUInt16 ? 4 : 8;
        NSString *width = type == MTLIndexTypeUInt16 ? @"16-bit" : @"32-bit";
        expectIdentities([width stringByAppendingString:@" indices"], indices, 1, 0, 0, ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder drawIndexedPrimitives:MTLPrimitiveTypePoint indexCount:5 indexType:type indexBuffer:source
                         indexBufferOffset:skipped];
        });
        for (int32_t base : {0, 1000})
            expectIdentities([width stringByAppendingFormat:@", base vertex %d", base], indices, 4, base, 6,
                             ^(id<MTLRenderCommandEncoder> encoder) {
                [encoder drawIndexedPrimitives:MTLPrimitiveTypePoint indexCount:5 indexType:type indexBuffer:source
                             indexBufferOffset:skipped instanceCount:4 baseVertex:base baseInstance:6];
            });
    }
}

CASE("draw.negative-base-vertex") {
    std::vector<uint16_t> narrow = {105, 103, 109};
    id<MTLBuffer> source = buffer(narrow);
    id<MTLTexture> image = target(16, 16, MTLPixelFormatRGBA32Uint);
    id<MTLRenderPipelineState> naming = pipeline(@R"metal(
struct Out {
    float4 position [[position]];
    float size [[point_size]];
};
vertex Out v(uint id [[vertex_id]]) { return {place(float2(id, 0) + 0.5, 16), 1}; }
fragment uint4 f() { return 1; }
)metal", ^(MTLRenderPipelineDescriptor *descriptor) { descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Uint; });
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:naming];
        [encoder drawIndexedPrimitives:MTLPrimitiveTypePoint indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:source
                     indexBufferOffset:0 instanceCount:1 baseVertex:-100 baseInstance:0];
    });
    std::vector<Ids> drawn = read<Ids>(image);
    for (uint32_t x = 0; x < 16; x++)
        expect(drawn[x][0] == (x == 5 || x == 3 || x == 9), @"vertex %u is %s", x, drawn[x][0] ? "drawn" : "missing");
}

CASE("draw.indirect") {
    std::vector<uint32_t> indices = {5, 3, 9, 0, 15};
    id<MTLBuffer> source = buffer(indices);
    MTLDrawPrimitivesIndirectArguments plain = {5, 3, 11, 9};
    MTLDrawIndexedPrimitivesIndirectArguments indexed = {3, 2, 2, 40, 7};
    id<MTLBuffer> arguments = buffer(256);
    memcpy(contents<char>(arguments) + 16, &plain, sizeof plain);
    memcpy(contents<char>(arguments) + 64, &indexed, sizeof indexed);
    // A private copy, so the driver cannot read the arguments on the CPU.
    id<MTLBuffer> hidden = buffer(256, MTLResourceStorageModePrivate);
    blit(^(id<MTLBlitCommandEncoder> encoder) {
        [encoder copyFromBuffer:arguments sourceOffset:0 toBuffer:hidden destinationOffset:0 size:256];
    });
    expectIdentities(@"indirect", {0, 1, 2, 3, 4}, 3, 11, 9, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder drawPrimitives:MTLPrimitiveTypePoint indirectBuffer:hidden indirectBufferOffset:16];
    });
    expectIdentities(@"indexed indirect", {9, 0, 15}, 2, 40, 7, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder drawIndexedPrimitives:MTLPrimitiveTypePoint indexType:MTLIndexTypeUInt32 indexBuffer:source indexBufferOffset:0
                        indirectBuffer:hidden indirectBufferOffset:64];
    });
}

CASE("draw.many") {
    // Each draw has its own bytes, enough of them to overrun any one block of a ring.
    id<MTLRenderPipelineState> dots = pipeline(@R"metal(
struct Out {
    float4 position [[position]];
    float size [[point_size]];
};
vertex Out v(constant uint &index [[buffer(0)]]) { return {place(float2(index % 128, index / 128) + 0.5, 128), 1}; }
fragment float4 f(constant float4 &color [[buffer(3)]]) { return color; }
)metal");
    id<MTLTexture> image = target(128, 128);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:dots];
        for (uint32_t i = 0; i < 128 * 128; i++) {
            Color color = {float(i), float(i % 7), 1, 2};
            [encoder setVertexBytes:&i length:4 atIndex:0];
            [encoder setFragmentBytes:&color length:16 atIndex:3];
            [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:1];
        }
    });
    expectPixels(image, @"16384 draws", ^Color(int x, int y) { return {float(y * 128 + x), float((y * 128 + x) % 7), 1, 2}; });
}
