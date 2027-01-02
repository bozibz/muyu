// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../Gpu.h"

namespace {

NSString *const patches = @R"metal(
struct Corner { float2 place [[attribute(0)]]; };
struct Patch {
    patch_control_point<Corner> corners;
    float tag [[attribute(1)]];
};
struct Out {
    float4 position [[position]];
    float2 place;
    float tag [[flat]];
};
[[patch(quad, 4)]] vertex Out quad_(Patch in [[stage_in]], float2 at [[position_in_patch]], uint id [[patch_id]]) {
    float2 top = mix(in.corners[0].place, in.corners[1].place, at.x), bottom = mix(in.corners[3].place, in.corners[2].place, at.x);
    float2 place_ = mix(top, bottom, at.y);
    return {place(place_, 64), place_, in.tag + id * 100};
}
[[patch(triangle, 3)]] vertex Out triangle_(Patch in [[stage_in]], float3 at [[position_in_patch]], uint id [[patch_id]]) {
    float2 place_ = in.corners[0].place * at.x + in.corners[1].place * at.y + in.corners[2].place * at.z;
    return {place(place_, 64), place_, in.tag + id * 100};
}
fragment float4 f(Out in [[stage_in]]) { return float4(in.place, in.tag, 1); }
)metal";

id<MTLBuffer> halves(const std::vector<__fp16> &values) { return buffer(values); }

struct Drawing {
    bool quads;
    MTLTessellationPartitionMode partition;
    std::vector<Float2> corners;                      // of all patches
    std::vector<uint16_t> indices;                         // into the corners, or none
    id<MTLBuffer> factors;                                 // six halves for a quad, four for a triangle
    float factorScale = 1;
};

// Draws patches with additive blending and returns place, tag and count of what each pixel got.
id<MTLTexture> draw(const Drawing &drawing) {
    static id<MTLLibrary> functions = library(patches);
    NSUInteger corners = drawing.quads ? 4 : 3, perPatch = drawing.quads ? 6 : 4, count = drawing.factors.length / 2 / perPatch;
    MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
    descriptor.vertexFunction = function(functions, drawing.quads ? @"quad_" : @"triangle_");
    descriptor.tessellationPartitionMode = drawing.partition;
    descriptor.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionPerPatch;
    descriptor.tessellationControlPointIndexType =
        drawing.indices.empty() ? MTLTessellationControlPointIndexTypeNone : MTLTessellationControlPointIndexTypeUInt16;
    descriptor.tessellationOutputWindingOrder = MTLWindingClockwise;
    descriptor.tessellationFactorScaleEnabled = drawing.factorScale != 1;
    MTLRenderPipelineColorAttachmentDescriptor *color = descriptor.colorAttachments[0];
    color.blendingEnabled = YES;
    color.destinationRGBBlendFactor = color.destinationAlphaBlendFactor = MTLBlendFactorOne;
    MTLVertexDescriptor *input = [MTLVertexDescriptor vertexDescriptor];
    input.attributes[0].format = MTLVertexFormatFloat2;
    input.attributes[1].format = MTLVertexFormatFloat;
    input.attributes[1].bufferIndex = 1;
    input.layouts[0].stride = 8;
    input.layouts[0].stepFunction = MTLVertexStepFunctionPerPatchControlPoint;
    input.layouts[1].stride = 4;
    input.layouts[1].stepFunction = MTLVertexStepFunctionPerPatch;
    descriptor.vertexDescriptor = input;
    id<MTLRenderPipelineState> state = pipeline(descriptor);
    std::vector<float> tags;
    for (NSUInteger i = 0; i < count; i++) tags.push_back(float(i + 1));
    id<MTLBuffer> places = buffer(drawing.corners), tagged = buffer(tags), factors = drawing.factors;
    id<MTLBuffer> indices = drawing.indices.empty() ? nil : buffer(drawing.indices);
    float scale = drawing.factorScale;
    id<MTLTexture> image = target(64, 64);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setVertexBuffer:places offset:0 atIndex:0];
        [encoder setVertexBuffer:tagged offset:0 atIndex:1];
        [encoder setTessellationFactorBuffer:factors offset:0 instanceStride:0];
        if (scale != 1) [encoder setTessellationFactorScale:scale];
        if (indices)
            [encoder drawIndexedPatches:corners patchStart:0 patchCount:count patchIndexBuffer:nil patchIndexBufferOffset:0
                controlPointIndexBuffer:indices controlPointIndexBufferOffset:0 instanceCount:1 baseInstance:0];
        else
            [encoder drawPatches:corners patchStart:0 patchCount:count patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
    });
    return image;
}

}  // namespace

CASE("tessellation.patches-without-holes") {
    // Two quads that share an edge, with other factors inside and on each edge: every pixel once, and the place interpolated.
    for (MTLTessellationPartitionMode partition : {MTLTessellationPartitionModeInteger, MTLTessellationPartitionModePow2,
                                                   MTLTessellationPartitionModeFractionalOdd, MTLTessellationPartitionModeFractionalEven}) {
        id<MTLTexture> image = draw({true, partition, {{0, 0}, {32, 0}, {32, 64}, {0, 64}, {32, 0}, {64, 0}, {64, 64}, {32, 64}}, {},
                                     halves({3, 5, 4, 7, 6, 2, 4, 1, 8, 3, 2.5, 5})});
        expectPixels(image, [NSString stringWithFormat:@"partition mode %lu", partition], ^Color(int x, int y) {
            return {x + 0.5f, y + 0.5f, x < 32 ? 1.f : 102, 1};
        }, 0.02f);
    }
}

CASE("tessellation.triangles-and-culling") {
    // A square of two triangles from indexed corners; a third patch has an edge factor of zero, so it is not there.
    id<MTLTexture> image = draw({false, MTLTessellationPartitionModeInteger, {{0, 0}, {64, 0}, {0, 64}, {64, 64}},
                                 {0, 1, 2, 1, 3, 2, 0, 1, 3}, halves({4, 4, 4, 5, 4, 4, 4, 1, 4, 0, 4, 4})});
    std::vector<Color> drawn = colors(image);
    for (int i = 0; i < 64 * 64; i++) {
        int x = i % 64, y = i / 64;
        Color got = drawn[size_t(i)];
        bool right = got[3] == 1 && fabsf(got[0] - x - 0.5f) < 0.02f && fabsf(got[1] - y - 0.5f) < 0.02f &&
                     (x + y == 63 ? got[2] == 1 || got[2] == 102 : got[2] == (x + y < 63 ? 1 : 102));
        require(right, @"(%d, %d) got %@", x, y, text(got));
    }
}

CASE("tessellation.factors-from-a-kernel") {
    // The usual way: a kernel computes the factors, which the CPU never sees, and they are scaled when they are used.
    id<MTLComputePipelineState> state = kernel(@R"metal(
kernel void run(device MTLQuadTessellationFactorsHalf &factors [[buffer(0)]]) {
    for (int i = 0; i < 4; i++) factors.edgeTessellationFactor[i] = 8;
    factors.insideTessellationFactor[0] = factors.insideTessellationFactor[1] = 8;
}
)metal");
    id<MTLBuffer> factors = buffer(sizeof(MTLQuadTessellationFactorsHalf), MTLResourceStorageModePrivate);
    dispatch(state, MTLSizeMake(1, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) { [encoder setBuffer:factors offset:0 atIndex:0]; });
    id<MTLTexture> image = draw({true, MTLTessellationPartitionModeInteger, {{0, 0}, {64, 0}, {64, 64}, {0, 64}}, {}, factors, 0.25});
    expectPixels(image, @"scaled by a quarter", ^Color(int x, int y) { return {x + 0.5f, y + 0.5f, 1, 1}; }, 0.02f);
}

CASE("tessellation.where-the-vertices-are") {
    // With integer partitioning a quad of factor five has its vertices at multiples of a fifth, and at every one of them.
    id<MTLLibrary> functions = library(@R"metal(
struct Out { float4 position [[position]]; };
[[patch(quad, 1)]] vertex Out v(float2 at [[position_in_patch]], device atomic_uint *seen [[buffer(0)]]) {
    uint2 step = uint2(rint(at * 60));
    atomic_fetch_or_explicit(&seen[0], step.x % 12 || step.y % 12 ? 1 : 0, memory_order_relaxed);
    atomic_fetch_or_explicit(&seen[1 + step.y / 12], 1u << (step.x / 12), memory_order_relaxed);
    return {place(at * 64, 64)};
}
fragment float4 f() { return 1; }
)metal");
    MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
    descriptor.tessellationPartitionMode = MTLTessellationPartitionModeInteger;
    id<MTLRenderPipelineState> state = pipeline(descriptor);
    id<MTLBuffer> seen = buffer(7 * 4), factors = halves({5, 5, 5, 5, 5, 5});
    render(passTo(target(64, 64)), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setVertexBuffer:seen offset:0 atIndex:0];
        [encoder setTessellationFactorBuffer:factors offset:0 instanceStride:0];
        [encoder drawPatches:1 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
    });
    const uint32_t *masks = contents<uint32_t>(seen);
    expect(!masks[0], @"a vertex is not at a multiple of a fifth");
    for (int row = 0; row < 6; row++) expect(masks[row + 1] == 0x3f, @"row %d of the mesh has the vertices %#x, not all six", row, masks[row + 1]);
}

CASE("tessellation.the-number-of-control-points") {
    // A function adds up what the control points of its patch hold, as many as it is told there are.
    id<MTLLibrary> functions = library(@R"metal(
struct Corner { float value [[attribute(0)]]; };
struct Patch { patch_control_point<Corner> corners; };
struct Out {
    float4 position [[position]];
    float2 found [[flat]];
};
[[patch(quad, 5)]] vertex Out v(Patch in [[stage_in]], float2 at [[position_in_patch]]) {
    float sum = 0;
    for (uint i = 0; i < in.corners.size(); i++) sum += in.corners[i].value;
    return {place(at * 64, 64), float2(in.corners.size(), sum)};
}
fragment float4 f(Out in [[stage_in]]) { return float4(in.found, 0, 1); }
)metal");
    MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
    MTLVertexDescriptor *input = [MTLVertexDescriptor vertexDescriptor];
    input.attributes[0].format = MTLVertexFormatFloat;
    input.layouts[0].stride = 4;
    input.layouts[0].stepFunction = MTLVertexStepFunctionPerPatchControlPoint;
    descriptor.vertexDescriptor = input;
    id<MTLRenderPipelineState> state = pipeline(descriptor);
    id<MTLBuffer> values = buffer(std::vector<float>{1, 2, 4, 8, 16}), factors = halves({1, 1, 1, 1, 1, 1});
    id<MTLTexture> image = target(8, 8);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setVertexBuffer:values offset:0 atIndex:0];
        [encoder setTessellationFactorBuffer:factors offset:0 instanceStride:0];
        [encoder drawPatches:5 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
    });
    expectPixels(image, @"the patch", ^Color(int, int) { return {5, 31, 0, 1}; });
}

CASE("tessellation.patches-counted-by-the-gpu") {
    // A kernel writes the arguments of three draws: patches 1 to 3 of the instances 4 and 5, two patches that an index buffer names, and none.
    id<MTLLibrary> functions = library(@R"metal(
struct Out {
    float4 position [[position]];
    float2 which [[flat]];
};
[[patch(quad, 1)]] vertex Out v(float2 at [[position_in_patch]], uint patch_ [[patch_id]], uint instance [[instance_id]]) {
    const float2 which = float2(patch_, instance);
    return {place((which + at) * 8, 64), which};
}
fragment float4 f(Out in [[stage_in]]) { return float4(in.which, 0, 1); }
kernel void run(device uint4 *arguments [[buffer(0)]]) {
    arguments[1] = uint4(3, 2, 1, 4);                  // patches, instances, the first patch, the first instance
    arguments[2] = uint4(2, 1, 3, 0);
    arguments[3] = uint4(0, 1, 0, 0);
}
)metal");
    MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
    descriptor.tessellationPartitionMode = MTLTessellationPartitionModeInteger;
    id<MTLRenderPipelineState> state = pipeline(descriptor);
    id<MTLComputePipelineState> writes = kernel(functions);
    id<MTLBuffer> arguments = buffer(64, MTLResourceStorageModePrivate), factors = halves({2, 1, 3, 1, 2, 2});
    id<MTLBuffer> named = buffer(std::vector<uint32_t>{9, 9, 7, 6, 0, 2});
    id<MTLTexture> image = target(64, 64);
    submit(^(id<MTLCommandBuffer> work) {
        id<MTLComputeCommandEncoder> writing = [work computeCommandEncoder];
        [writing setComputePipelineState:writes];
        [writing setBuffer:arguments offset:0 atIndex:0];
        [writing dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [writing endEncoding];
        id<MTLRenderCommandEncoder> encoder = [work renderCommandEncoderWithDescriptor:passTo(image)];
        [encoder setRenderPipelineState:state];
        [encoder setTessellationFactorBuffer:factors offset:0 instanceStride:0];
        [encoder drawPatches:1 patchIndexBuffer:nil patchIndexBufferOffset:0 indirectBuffer:arguments indirectBufferOffset:16];
        [encoder drawPatches:1 patchIndexBuffer:named patchIndexBufferOffset:4 indirectBuffer:arguments indirectBufferOffset:32];
        [encoder drawPatches:1 patchIndexBuffer:nil patchIndexBufferOffset:0 indirectBuffer:arguments indirectBufferOffset:48];
        [encoder endEncoding];
    });
    expectPixels(image, @"patches", ^Color(int x, int y) {
        x /= 8, y /= 8;
        const bool drawn = (y == 4 || y == 5) ? x >= 1 && x <= 3 : y == 0 && (x == 0 || x == 2);
        return drawn ? Color{float(x), float(y), 0, 1} : Color{};
    });
}
