// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../Gpu.h"

namespace {

NSString *const tiles = @R"metal(
struct Out {
    float4 position [[position]];
    float4 color [[flat]];
};
vertex Out v(uint id [[vertex_id]], uint instance [[instance_id]], constant uint &tile [[buffer(0)]], constant float *values [[buffer(1)]]) {
    float2 corner = float2(tile % 8, tile / 8) + float2(id == 1 || id == 3, id >= 2);
    return {place(corner, 8), float4(values[0], instance, tile, 1)};
}
fragment float4 f(Out in [[stage_in]]) { return in.color; }
)metal";

id<MTLRenderPipelineState> tilePipeline() {
    return pipeline(tiles, ^(MTLRenderPipelineDescriptor *descriptor) { descriptor.supportIndirectCommandBuffers = YES; });
}

id<MTLIndirectCommandBuffer> commandBuffer(MTLIndirectCommandType types, NSUInteger count, bool inherits, MTLStorageMode storage,
                                           bool inheritsBuffers = false, bool strides = false) {
    MTLIndirectCommandBufferDescriptor *descriptor = [MTLIndirectCommandBufferDescriptor new];
    descriptor.supportDynamicAttributeStride = strides;
    descriptor.commandTypes = types;
    descriptor.inheritPipelineState = inherits;
    descriptor.inheritBuffers = inheritsBuffers;
    descriptor.maxVertexBufferBindCount = 2;
    descriptor.maxFragmentBufferBindCount = 1;
    descriptor.maxKernelBufferBindCount = 3;
    id<MTLIndirectCommandBuffer> made = [device newIndirectCommandBufferWithDescriptor:descriptor maxCommandCount:count
                                                                               options:MTLResourceOptions(storage << MTLResourceStorageModeShift)];
    require(made, @"no indirect command buffer");
    expect(made.size == count, @"it holds %lu commands, not %lu", made.size, count);
    return made;
}

// Tile numbers and one value for each, as the commands' buffers.
id<MTLBuffer> tileNumbers() {
    std::vector<uint32_t> numbers(64);
    for (uint32_t i = 0; i < 64; i++) numbers[i] = i;
    return buffer(numbers);
}
id<MTLBuffer> tileValues() {
    std::vector<float> values(64);
    for (size_t i = 0; i < 64; i++) values[i] = float(i * 3);
    return buffer(values);
}

}  // namespace

CASE("indirect-commands.draws-from-the-cpu") {
    id<MTLRenderPipelineState> state = tilePipeline();
    id<MTLIndirectCommandBuffer> commands = commandBuffer(MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed, 64, false,
                                                          MTLStorageModeShared);
    id<MTLBuffer> numbers = tileNumbers(), values = tileValues(), indices = buffer(std::vector<uint16_t>{9, 9, 0, 1, 2, 3});
    for (NSUInteger i = 0; i < 64; i++) {
        id<MTLIndirectRenderCommand> command = [commands indirectRenderCommandAtIndex:i];
        [command setRenderPipelineState:state];
        [command setVertexBuffer:numbers offset:i * 4 atIndex:0];
        [command setVertexBuffer:values offset:i * 4 atIndex:1];
        if (i % 2) [command drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:1 baseInstance:i];
        else
            [command drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:4 indexType:MTLIndexTypeUInt16 indexBuffer:indices
                         indexBufferOffset:4 instanceCount:1 baseVertex:0 baseInstance:i];
    }
    [[commands indirectRenderCommandAtIndex:20] reset];
    [commands resetWithRange:NSMakeRange(40, 3)];
    id<MTLTexture> image = target(64, 64);
    render(passTo(image, MTLClearColorMake(-1, -1, -1, -1)), ^(id<MTLRenderCommandEncoder> encoder) {
        id<MTLResource> used[] = {numbers, values, indices};
        [encoder useResources:used count:3 usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [encoder executeCommandsInBuffer:commands withRange:NSMakeRange(0, 10)];
        [encoder executeCommandsInBuffer:commands withRange:NSMakeRange(12, 50)];
    });
    expectPixels(image, @"tiles", ^Color(int x, int y) {
        int tile = y / 8 * 8 + x / 8;
        bool missing = tile == 20 || (tile >= 40 && tile < 43) || tile == 10 || tile == 11 || tile >= 62;
        if (missing) return {-1, -1, -1, -1};
        return {float(tile * 3), float(tile), float(tile), 1};
    });
}

CASE("indirect-commands.draws-from-the-gpu") {
    // A kernel writes the last of as many commands as there may be, optimizing them comes after, and the range to run is in a buffer too.
    id<MTLLibrary> functions = library(@R"metal(
struct Commands { command_buffer list; };
kernel void run(device Commands &commands [[buffer(0)]], device uint *numbers [[buffer(1)]], device float *values [[buffer(2)]],
                device uint *range [[buffer(3)]], uint at [[thread_position_in_grid]]) {
    render_command command(commands.list, 16320 + at);
    command.reset();
    if (at % 5 == 0) return;
    command.set_vertex_buffer(numbers + at, 0);
    command.set_vertex_buffer(values + at, 1);
    command.draw_primitives(primitive_type::triangle_strip, 0, 4, 1, at * 2);
    if (at == 1) { range[2] = 16323; range[3] = 50; }
}
)metal");
    NSError *error;
    id<MTLComputePipelineState> encoding = [device newComputePipelineStateWithFunction:function(functions, @"run") error:&error];
    require(encoding, @"no compute pipeline: %@", error.localizedDescription);
    id<MTLRenderPipelineState> state = tilePipeline();
    id<MTLIndirectCommandBuffer> commands = commandBuffer(MTLIndirectCommandTypeDraw, 16384, true, MTLStorageModePrivate);
    id<MTLArgumentEncoder> arguments = [function(functions, @"run") newArgumentEncoderWithBufferIndex:0];
    id<MTLBuffer> table = buffer(arguments.encodedLength), numbers = tileNumbers(), values = tileValues();
    id<MTLBuffer> range = buffer(16, MTLResourceStorageModePrivate);
    [arguments setArgumentBuffer:table offset:0];
    [arguments setIndirectCommandBuffer:commands atIndex:0];
    id<MTLTexture> image = target(64, 64);
    submit(^(id<MTLCommandBuffer> work) {
        id<MTLComputeCommandEncoder> encoder = [work computeCommandEncoder];
        [encoder setComputePipelineState:encoding];
        [encoder setBuffer:table offset:0 atIndex:0];
        [encoder setBuffer:numbers offset:0 atIndex:1];
        [encoder setBuffer:values offset:0 atIndex:2];
        [encoder setBuffer:range offset:0 atIndex:3];
        [encoder useResource:commands usage:MTLResourceUsageWrite];
        [encoder dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [encoder endEncoding];
        id<MTLBlitCommandEncoder> optimizing = [work blitCommandEncoder];
        [optimizing optimizeIndirectCommandBuffer:commands withRange:NSMakeRange(16320, 64)];
        [optimizing endEncoding];
        id<MTLRenderCommandEncoder> drawing = [work renderCommandEncoderWithDescriptor:passTo(image, MTLClearColorMake(-1, -1, -1, -1))];
        [drawing setRenderPipelineState:state];
        [drawing useResource:numbers usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [drawing useResource:values usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [drawing executeCommandsInBuffer:commands indirectBuffer:range indirectBufferOffset:8];
        [drawing endEncoding];
    });
    expectPixels(image, @"tiles", ^Color(int x, int y) {
        int tile = y / 8 * 8 + x / 8;
        if (tile % 5 == 0 || tile < 3 || tile >= 53) return {-1, -1, -1, -1};
        return {float(tile * 3), float(tile * 2), float(tile), 1};
    });
}

CASE("indirect-commands.draws-from-the-pass") {
    // As WebKit draws a render bundle: the CPU has set the pipelines and buffers, and a vertex function of the same pass writes the draws.
    id<MTLLibrary> functions = library(@R"metal(
struct Commands { command_buffer list; };
vertex void encode(uint at [[vertex_id]], device Commands &commands [[buffer(0)]], const device ushort *narrow [[buffer(1)]],
                   const device uint *wide [[buffer(2)]]) {
    render_command command(commands.list, at);
    if (at % 5 == 0) command.reset();
    else if (at % 2) command.draw_indexed_primitives(primitive_type::triangle_strip, 4, narrow + 2, 1, 4, at);
    else command.draw_indexed_primitives(primitive_type::triangle_strip, 4, wide + 2, 1, 4, at);
}
struct Out {
    float4 position [[position]];
    float4 color [[flat]];
};
vertex Out v(uint id [[vertex_id]], uint instance [[instance_id]], constant uint &tile [[buffer(0)]]) {
    float2 corner = float2(tile % 8, tile / 8) + float2(id == 5 || id == 7, id == 6 || id == 7);
    return {place(corner, 8), float4(0, instance, tile, id >= 4)};
}
fragment float4 f(Out in [[stage_in]], constant float &value [[buffer(0)]]) { return in.color + float4(value, 0, 0, 0); }
fragment float4 g(Out in [[stage_in]], constant float &value [[buffer(0)]]) { return in.color - float4(value, 0, 0, 0); }
)metal");
    MTLRenderPipelineDescriptor *encodes = renderDescriptor(functions);
    encodes.vertexFunction = function(functions, @"encode");
    encodes.fragmentFunction = nil;
    encodes.rasterizationEnabled = NO;
    id<MTLRenderPipelineState> encoding = pipeline(encodes), states[2];
    for (int i = 0; i < 2; i++) {
        MTLRenderPipelineDescriptor *draws = renderDescriptor(functions);
        draws.fragmentFunction = function(functions, i ? @"g" : @"f");
        draws.supportIndirectCommandBuffers = YES;
        states[i] = pipeline(draws);
    }
    id<MTLIndirectCommandBuffer> commands = commandBuffer(MTLIndirectCommandTypeDrawIndexed, 64, false, MTLStorageModeShared);
    id<MTLArgumentEncoder> arguments = [encodes.vertexFunction newArgumentEncoderWithBufferIndex:0];
    id<MTLBuffer> table = buffer(arguments.encodedLength), numbers = tileNumbers(), values = tileValues();
    id<MTLBuffer> narrow = buffer(std::vector<uint16_t>{9, 9, 0, 1, 2, 3}), wide = buffer(std::vector<uint32_t>{9, 9, 0, 1, 2, 3});
    [arguments setArgumentBuffer:table offset:0];
    [arguments setIndirectCommandBuffer:commands atIndex:0];
    for (NSUInteger i = 0; i < 64; i++) {
        id<MTLIndirectRenderCommand> command = [commands indirectRenderCommandAtIndex:i];
        [command setRenderPipelineState:states[i / 3 % 2]];
        [command setVertexBuffer:numbers offset:i * 4 atIndex:0];
        [command setFragmentBuffer:values offset:i * 4 atIndex:0];
    }
    id<MTLTexture> image = target(64, 64);
    render(passTo(image, MTLClearColorMake(-1, -1, -1, -1)), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:encoding];
        [encoder setVertexBuffer:table offset:0 atIndex:0];
        [encoder setVertexBuffer:narrow offset:0 atIndex:1];
        [encoder setVertexBuffer:wide offset:0 atIndex:2];
        [encoder useResource:commands usage:MTLResourceUsageRead | MTLResourceUsageWrite stages:MTLRenderStageVertex];
        id<MTLResource> used[] = {numbers, values, narrow, wide};
        [encoder useResources:used count:4 usage:MTLResourceUsageRead stages:MTLRenderStageVertex | MTLRenderStageFragment];
        [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:64];
        [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers afterStages:MTLRenderStageVertex beforeStages:MTLRenderStageVertex];
        [encoder executeCommandsInBuffer:commands withRange:NSMakeRange(0, 64)];
    });
    expectPixels(image, @"tiles", ^Color(int x, int y) {
        int tile = y / 8 * 8 + x / 8;
        if (tile % 5 == 0) return {-1, -1, -1, -1};
        return {float(tile / 3 % 2 ? -tile * 3 : tile * 3), float(tile), float(tile), 1};
    });
}

CASE("indirect-commands.copies-and-resets") {
    // Commands with everything of their own, then ones that take the encoder's; and a draw of the encoder's own after them.
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
struct Out {
    float4 position [[position]];
    float4 color [[flat]];
};
vertex Out v(uint id [[vertex_id]], uint instance [[instance_id]], constant uint *tiles [[buffer(0)]]) {
    uint tile = tiles[instance];
    float2 corner = float2(tile % 8, tile / 8) + float2(id == 1 || id == 3, id >= 2);
    return {place(corner, 8), float4(0, instance, tile, 1)};
}
fragment float4 f(Out in [[stage_in]], constant float &value [[buffer(0)]]) { return in.color + float4(value, 0, 0, 0); }
)metal", ^(MTLRenderPipelineDescriptor *descriptor) { descriptor.supportIndirectCommandBuffers = YES; });
    id<MTLBuffer> numbers = tileNumbers(), values = tileValues();
    for (bool inherits : {false, true}) {
        const auto make = [&](NSUInteger count, MTLStorageMode storage) {
            return commandBuffer(MTLIndirectCommandTypeDraw, count, inherits, storage, inherits);
        };
        id<MTLIndirectCommandBuffer> written = make(64, MTLStorageModeShared), copied = make(70, MTLStorageModePrivate);
        for (NSUInteger i = 0; i < 64; i++) {
            id<MTLIndirectRenderCommand> command = [written indirectRenderCommandAtIndex:i];
            const NSUInteger skipped = inherits ? 0 : i / 2;
            if (!inherits) {
                [command setRenderPipelineState:state];
                [command setVertexBuffer:numbers offset:skipped * 4 atIndex:0];
                [command setFragmentBuffer:values offset:i * 4 atIndex:0];
            }
            [command drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:1 baseInstance:i - skipped];
        }
        id<MTLTexture> image = target(64, 64);
        submit(^(id<MTLCommandBuffer> work) {
            id<MTLBlitCommandEncoder> copying = [work blitCommandEncoder];
            [copying resetCommandsInBuffer:copied withRange:NSMakeRange(0, 70)];
            [copying resetCommandsInBuffer:written withRange:NSMakeRange(20, 3)];
            [copying copyIndirectCommandBuffer:written sourceRange:NSMakeRange(8, 56) destination:copied destinationIndex:3];
            [copying resetCommandsInBuffer:copied withRange:NSMakeRange(33, 2)];
            [copying endEncoding];
            id<MTLRenderCommandEncoder> encoder = [work renderCommandEncoderWithDescriptor:passTo(image, MTLClearColorMake(-1, -1, -1, -1))];
            [encoder setRenderPipelineState:state];
            [encoder setVertexBuffer:numbers offset:0 atIndex:0];
            [encoder setFragmentBuffer:values offset:8 atIndex:0];
            id<MTLResource> used[] = {numbers, values};
            [encoder useResources:used count:2 usage:MTLResourceUsageRead stages:MTLRenderStageVertex | MTLRenderStageFragment];
            [encoder executeCommandsInBuffer:copied withRange:NSMakeRange(0, 70)];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            [encoder endEncoding];
        });
        expectPixels(image, inherits ? @"tiles with the encoder's state" : @"tiles", ^Color(int x, int y) {
            int tile = y / 8 * 8 + x / 8;
            if (tile == 0) return {6, 0, 0, 1};
            if (tile < 8 || (tile >= 20 && tile < 23) || tile == 38 || tile == 39) return {-1, -1, -1, -1};
            return {float(inherits ? 6 : tile * 3), float(inherits ? tile : tile - tile / 2), float(tile), 1};
        });
    }
}

CASE("indirect-commands.pipelines-from-the-gpu") {
    // A kernel chooses among pipelines that differ in everything a pipeline has, next to commands for which the CPU chose. The commands are
    // copied and run, and then the encoder draws behind them with its own pipeline. First with their own buffers, then with the encoder's.
    id<MTLLibrary> functions = library(@R"metal(
struct Commands { command_buffer list [[id(0)]]; array<render_pipeline_state, 4> pipelines [[id(1)]]; };
kernel void run(device Commands &commands [[buffer(0)]], constant uint *tiles [[buffer(1)]], constant float *values [[buffer(2)]],
                constant ulong *look [[buffer(3)]], constant uint &inherits [[buffer(4)]], uint at [[thread_position_in_grid]]) {
    render_command command(commands.list, at);
    if (at % 9 != 4) command.set_render_pipeline_state(commands.pipelines[at < 32 ? at / 3 % 4 : at % 4]);
    if (!inherits) {
        command.set_vertex_buffer(tiles, 0);
        command.set_vertex_buffer(values, 1);
        command.set_fragment_buffer(look, 0);
    }
    if (at != 14) command.draw_primitives(primitive_type::triangle_strip, 0, 4, 1, at);
}
struct Out {
    float4 position [[position]];
    float4 color [[flat]];
};
Out draw(uint tile, uint id, float value) {
    float2 corner = float2(tile % 8, tile / 8) + float2(id == 1 || id == 3, id >= 2);
    return {place(corner, 8, 0.5f), float4(value, tile, 0, 1)};
}
vertex Out pulls(uint id [[vertex_id]], uint instance [[instance_id]], constant uint *tiles [[buffer(0)]], constant float *values [[buffer(1)]]) {
    return draw(tiles[instance], id, values[instance]);
}
struct Fetched { float value [[attribute(0)]]; };
vertex Out fetches(Fetched in [[stage_in]], uint id [[vertex_id]], uint instance [[instance_id]], constant uint *tiles [[buffer(0)]]) {
    return draw(tiles[instance], id, in.value);
}
fragment float4 plain(Out in [[stage_in]]) { return in.color + float4(0, 0, 1, 0); }
struct Look { texture2d<float> image [[id(0)]]; };
fragment float4 looks(Out in [[stage_in]], constant Look &look [[buffer(0)]]) {
    constexpr sampler halfway(filter::linear, coord::pixel);
    return in.color + float4(0, 0, look.image.sample(halfway, float2(1, 0.5f)).x, 0);
}
fragment float4 holes(Out in [[stage_in]]) {
    if (uint(in.position.x) % 2) discard_fragment();
    return in.color + float4(0, 0, 3, 0);
}
vertex float4 v(uint id [[vertex_id]]) { return cover(id, 0.75f); }
fragment float4 f(constant float4 &color [[buffer(1)]]) { return color; }
)metal");
    const auto make = [&](NSString *vertices, NSString *fragments, NSUInteger stride = 0, NSUInteger offset = 0, bool blends = false) {
        MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
        descriptor.vertexFunction = function(functions, vertices);
        descriptor.fragmentFunction = function(functions, fragments);
        descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
        descriptor.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        descriptor.supportIndirectCommandBuffers = YES;
        if (stride) {
            MTLVertexDescriptor *fetched = [MTLVertexDescriptor vertexDescriptor];
            fetched.attributes[0].format = MTLVertexFormatFloat;
            fetched.attributes[0].offset = offset;
            fetched.attributes[0].bufferIndex = 1;
            fetched.layouts[1].stride = stride;
            fetched.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
            descriptor.vertexDescriptor = fetched;     // which copies it
        }
        descriptor.colorAttachments[0].blendingEnabled = blends;
        descriptor.colorAttachments[0].destinationRGBBlendFactor = descriptor.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        return pipeline(descriptor);
    };
    id<MTLRenderPipelineState> chosen[] = {make(@"pulls", @"plain"), make(@"fetches", @"looks", 8, 4), make(@"pulls", @"holes"),
                                           make(@"fetches", @"plain", 4, 0, true)};
    id<MTLRenderPipelineState> behind = make(@"v", @"f");
    id<MTLTexture> looked = texture(textureDescriptor(MTLPixelFormatR16Float, 2, 1));
    const uint16_t zeroAndFour[] = {0, 0x4400};
    fill(looked, zeroAndFour, 2);
    std::vector<float> threes(128);
    for (size_t i = 0; i < 128; i++) threes[i] = float(i * 3);
    id<MTLBuffer> numbers = tileNumbers(), values = buffer(threes), look = buffer(std::vector<uint64_t>{looked.gpuResourceID._impl});
    id<MTLBuffer> range = buffer(std::vector<uint32_t>{30, 40});
    for (bool inherits : {false, true}) {
        id<MTLIndirectCommandBuffer> written = commandBuffer(MTLIndirectCommandTypeDraw, 64, false, MTLStorageModeShared, inherits);
        id<MTLIndirectCommandBuffer> copied = commandBuffer(MTLIndirectCommandTypeDraw, 70, false, MTLStorageModePrivate, inherits);
        for (NSUInteger i = 4; i < 64; i += 9) [[written indirectRenderCommandAtIndex:i] setRenderPipelineState:chosen[3]];
        id<MTLArgumentEncoder> arguments = [function(functions, @"run") newArgumentEncoderWithBufferIndex:0];
        id<MTLBuffer> table = buffer(arguments.encodedLength);
        [arguments setArgumentBuffer:table offset:0];
        [arguments setIndirectCommandBuffer:written atIndex:0];
        [arguments setRenderPipelineStates:chosen withRange:NSMakeRange(1, 4)];
        id<MTLTexture> image = target(64, 64, MTLPixelFormatRGBA16Float), depth = target(64, 64, MTLPixelFormatDepth32Float);
        submit(^(id<MTLCommandBuffer> work) {
            id<MTLComputeCommandEncoder> encoding = [work computeCommandEncoder];
            [encoding setComputePipelineState:kernel(functions)];
            id<MTLBuffer> bound[] = {table, numbers, values, look};
            const NSUInteger offsets[4] = {};
            [encoding setBuffers:bound offsets:offsets withRange:NSMakeRange(0, 4)];
            const uint32_t inherited = inherits;
            [encoding setBytes:&inherited length:4 atIndex:4];
            [encoding useResource:written usage:MTLResourceUsageWrite];
            [encoding dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [encoding endEncoding];
            id<MTLBlitCommandEncoder> copying = [work blitCommandEncoder];
            [copying resetCommandsInBuffer:copied withRange:NSMakeRange(0, 70)];
            [copying copyIndirectCommandBuffer:written sourceRange:NSMakeRange(0, 64) destination:copied destinationIndex:3];
            [copying resetCommandsInBuffer:copied withRange:NSMakeRange(20, 3)];
            [copying endEncoding];
            MTLRenderPassDescriptor *pass = withDepth(passTo(image, MTLClearColorMake(-1, -1, -1, -1)), depth, 1);
            id<MTLRenderCommandEncoder> encoder = [work renderCommandEncoderWithDescriptor:pass];
            [encoder setRenderPipelineState:behind];
            [encoder setDepthStencilState:depthTest(MTLCompareFunctionLess, true)];
            const simd_float4 color = {9, 8, 7, 6};
            [encoder setFragmentBytes:&color length:sizeof color atIndex:1];
            if (inherits) {
                [encoder setVertexBuffer:numbers offset:0 atIndex:0];
                [encoder setVertexBuffer:values offset:0 atIndex:1];
                [encoder setFragmentBuffer:look offset:0 atIndex:0];
            }
            id<MTLResource> used[] = {numbers, values, look, looked};
            [encoder useResources:used count:4 usage:MTLResourceUsageRead stages:MTLRenderStageVertex | MTLRenderStageFragment];
            [encoder executeCommandsInBuffer:copied withRange:NSMakeRange(0, 30)];
            [encoder executeCommandsInBuffer:copied indirectBuffer:range indirectBufferOffset:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
        });
        expectPixels(image, inherits ? @"tiles from the encoder's buffers" : @"tiles", ^Color(int x, int y) {
            const int tile = y / 8 * 8 + x / 8, which = tile % 9 == 4 ? 3 : tile < 32 ? tile / 3 % 4 : tile % 4;
            if (tile == 14 || (tile >= 17 && tile < 20) || (which == 2 && x % 2)) return {9, 8, 7, 6};
            if (which == 3) return {float(tile * 3 - 1), float(tile - 1), 0, 0};
            return {float(which == 1 ? tile * 6 + 3 : tile * 3), float(tile), float(which + 1), 1};
        });
    }
}

CASE("indirect-commands.copies-by-a-kernel") {
    // As a program culls: a kernel copies the commands that are wanted one behind the other, those that the CPU wrote and those that got their
    // pipeline from another kernel, and one that is copied over and then reset.
    id<MTLLibrary> functions = library(@R"metal(
struct Commands { command_buffer from [[id(0)]]; command_buffer to [[id(1)]]; render_pipeline_state pipeline [[id(2)]]; };
kernel void choose(device Commands &commands [[buffer(0)]], uint at [[thread_position_in_grid]]) {
    render_command(commands.from, 4 * at).set_render_pipeline_state(commands.pipeline);
}
kernel void run(device Commands &commands [[buffer(0)]], uint at [[thread_position_in_grid]]) {
    render_command to(commands.to, at);
    to.reset();
    if (at < 60) to.copy_command(render_command(commands.from, at + at / 15 + 1));                // none of the first column of four rows
    if (at == 30) to.reset();
}
struct Out {
    float4 position [[position]];
    float4 color [[flat]];
};
vertex Out v(uint id [[vertex_id]], uint instance [[instance_id]], constant uint &tile [[buffer(0)]], constant float *values [[buffer(1)]]) {
    float2 corner = float2(tile % 8, tile / 8) + float2(id == 1 || id == 3, id >= 2);
    return {place(corner, 8), float4(values[0], instance, tile, 1)};
}
fragment float4 f(Out in [[stage_in]]) { return in.color; }
fragment float4 doubles(Out in [[stage_in]]) { return in.color * 2; }
fragment float4 negates(Out in [[stage_in]]) { return -in.color; }
)metal");
    std::vector<id<MTLRenderPipelineState>> pipelines;
    for (NSString *name in @[@"f", @"doubles", @"negates"]) {
        MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
        descriptor.fragmentFunction = function(functions, name);
        descriptor.supportIndirectCommandBuffers = YES;
        pipelines.push_back(pipeline(descriptor));
    }
    id<MTLIndirectCommandBuffer> from = commandBuffer(MTLIndirectCommandTypeDraw, 64, false, MTLStorageModeShared);
    id<MTLIndirectCommandBuffer> to = commandBuffer(MTLIndirectCommandTypeDraw, 64, false, MTLStorageModePrivate);
    id<MTLBuffer> numbers = tileNumbers(), values = tileValues();
    for (NSUInteger i = 0; i < 64; i++) {
        id<MTLIndirectRenderCommand> command = [from indirectRenderCommandAtIndex:i];
        [command setRenderPipelineState:pipelines[i % 2]];
        [command setVertexBuffer:numbers offset:i * 4 atIndex:0];
        [command setVertexBuffer:values offset:i * 4 atIndex:1];
        [command drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:1 baseInstance:i];
    }
    id<MTLArgumentEncoder> arguments = [function(functions, @"run") newArgumentEncoderWithBufferIndex:0];
    id<MTLBuffer> table = buffer(arguments.encodedLength);
    [arguments setArgumentBuffer:table offset:0];
    [arguments setIndirectCommandBuffer:from atIndex:0];
    [arguments setIndirectCommandBuffer:to atIndex:1];
    [arguments setRenderPipelineState:pipelines[2] atIndex:2];
    id<MTLTexture> image = target(64, 64);
    submit(^(id<MTLCommandBuffer> work) {
        id<MTLComputeCommandEncoder> encoding = [work computeCommandEncoder];
        [encoding setBuffer:table offset:0 atIndex:0];
        [encoding useResource:from usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [encoding useResource:to usage:MTLResourceUsageWrite];
        [encoding setComputePipelineState:kernel(functions, @"choose")];
        [encoding dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [encoding setComputePipelineState:kernel(functions)];
        [encoding dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [encoding endEncoding];
        id<MTLRenderCommandEncoder> encoder = [work renderCommandEncoderWithDescriptor:passTo(image, MTLClearColorMake(7, 7, 7, 7))];
        id<MTLResource> used[] = {numbers, values};
        [encoder useResources:used count:2 usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [encoder executeCommandsInBuffer:to withRange:NSMakeRange(0, 64)];
        [encoder endEncoding];
    });
    expectPixels(image, @"tiles", ^Color(int x, int y) {
        const int tile = y / 8 * 8 + x / 8;
        if (tile % 16 == 0 || tile == 33) return {7, 7, 7, 7};
        const float scale = tile % 4 == 0 ? -1 : tile % 2 ? 2 : 1;
        return {scale * float(tile * 3), scale * float(tile), scale * float(tile), scale};
    });
}

CASE("indirect-commands.strides-of-their-buffers") {
    // Each command fetches one of the values, at its instance times a stride: a command's own, or every fourth time that of its pipeline. The
    // CPU writes the commands, and then a kernel does.
    id<MTLLibrary> functions = library(@R"metal(
struct Commands { command_buffer list [[id(0)]]; array<render_pipeline_state, 2> pipelines [[id(1)]]; };
kernel void run(device Commands &commands [[buffer(0)]], constant uint *tiles [[buffer(1)]], constant float *values [[buffer(2)]],
                uint at [[thread_position_in_grid]]) {
    render_command command(commands.list, at);
    const bool fixed = at % 4 == 3;
    command.set_render_pipeline_state(commands.pipelines[fixed]);
    command.set_vertex_buffer(tiles + at, 0);
    if (fixed) command.set_vertex_buffer(values, 1);
    else command.set_vertex_buffer(values, 4 * (at % 5), 1);
    command.draw_primitives(primitive_type::triangle_strip, 0, 4, 1, at);
}
struct Out {
    float4 position [[position]];
    float4 color [[flat]];
};
struct Fetched { float value [[attribute(0)]]; };
vertex Out fetches(Fetched in [[stage_in]], uint id [[vertex_id]], constant uint &tile [[buffer(0)]]) {
    float2 corner = float2(tile % 8, tile / 8) + float2(id == 1 || id == 3, id >= 2);
    return {place(corner, 8), float4(in.value, tile, 0, 1)};
}
fragment float4 plain(Out in [[stage_in]]) { return in.color; }
)metal");
    const auto make = [&](NSUInteger stride) {
        MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
        descriptor.vertexFunction = function(functions, @"fetches");
        descriptor.fragmentFunction = function(functions, @"plain");
        descriptor.supportIndirectCommandBuffers = YES;
        MTLVertexDescriptor *fetched = [MTLVertexDescriptor vertexDescriptor];
        fetched.attributes[0].format = MTLVertexFormatFloat;
        fetched.attributes[0].bufferIndex = 1;
        fetched.layouts[1].stride = stride;
        fetched.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        descriptor.vertexDescriptor = fetched;     // which copies it
        return pipeline(descriptor);
    };
    id<MTLRenderPipelineState> chosen[] = {make(MTLBufferLayoutStrideDynamic), make(28)};
    std::vector<float> counted(64 * 7);
    for (size_t i = 0; i < counted.size(); i++) counted[i] = float(i);
    id<MTLBuffer> numbers = tileNumbers(), values = buffer(counted);
    for (bool byShader : {false, true}) {
        id<MTLIndirectCommandBuffer> commands = commandBuffer(MTLIndirectCommandTypeDraw, 64, false, MTLStorageModeShared, false, true);
        id<MTLBuffer> table;
        for (NSUInteger i = 0; i < 64 && !byShader; i++) {
            id<MTLIndirectRenderCommand> command = [commands indirectRenderCommandAtIndex:i];
            [command setRenderPipelineState:chosen[i % 4 == 3]];
            [command setVertexBuffer:numbers offset:4 * i atIndex:0];
            // The second replaces what the first said, whatever it was.
            [command setVertexBuffer:values offset:0 attributeStride:100 atIndex:1];
            if (i % 4 == 3) [command setVertexBuffer:values offset:0 atIndex:1];
            else [command setVertexBuffer:values offset:0 attributeStride:4 * (i % 5) atIndex:1];
            [command drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:1 baseInstance:i];
        }
        if (byShader) {
            id<MTLArgumentEncoder> arguments = [function(functions, @"run") newArgumentEncoderWithBufferIndex:0];
            table = buffer(arguments.encodedLength);
            [arguments setArgumentBuffer:table offset:0];
            [arguments setIndirectCommandBuffer:commands atIndex:0];
            [arguments setRenderPipelineStates:chosen withRange:NSMakeRange(1, 2)];
        }
        id<MTLTexture> image = target(64, 64);
        submit(^(id<MTLCommandBuffer> work) {
            if (table) {
                id<MTLComputeCommandEncoder> encoding = [work computeCommandEncoder];
                [encoding setComputePipelineState:kernel(functions)];
                [encoding setBuffer:table offset:0 atIndex:0];
                [encoding setBuffer:numbers offset:0 atIndex:1];
                [encoding setBuffer:values offset:0 atIndex:2];
                [encoding useResource:commands usage:MTLResourceUsageWrite];
                [encoding dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                [encoding endEncoding];
            }
            id<MTLRenderCommandEncoder> encoder = [work renderCommandEncoderWithDescriptor:passTo(image)];
            id<MTLResource> used[] = {numbers, values};
            [encoder useResources:used count:2 usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
            [encoder executeCommandsInBuffer:commands withRange:NSMakeRange(0, 64)];
            [encoder endEncoding];
        });
        expectPixels(image, byShader ? @"a kernel's commands" : @"the CPU's commands", ^Color(int x, int y) {
            const int tile = y / 8 * 8 + x / 8;
            return {float(tile * (tile % 4 == 3 ? 7 : tile % 5)), float(tile), 0, 1};
        });
    }
}

CASE("indirect-commands.patches") {
    // A command for each row but the last, which the encoder draws behind them. They are of five kinds: quads, triangles that an index buffer
    // names, quads whose corners are indexed, quads whose factors differ by instance, and vertices in place of patches set before.
    id<MTLLibrary> functions = library(@R"metal(
struct Commands { command_buffer list; };
kernel void run(device Commands &commands [[buffer(0)]], device uint2 *where [[buffer(1)]], device float2 *corners [[buffer(2)]],
                device uint *names [[buffer(3)]], device ushort *points [[buffer(4)]], device half *factors [[buffer(5)]],
                constant uint *kinds [[buffer(6)]], uint row [[thread_position_in_grid]]) {
    render_command command(commands.list, row);
    command.set_vertex_buffer(where + row, 0);
    command.set_vertex_buffer(corners, 1);
    const device MTLQuadTessellationFactorsHalf *quads = (const device MTLQuadTessellationFactorsHalf *)factors;
    const device uint *unnamed = nullptr;
    switch (kinds[row]) {
    case 1:
        command.draw_patches(1, 1, 10, names + 1, 1, row, (const device MTLTriangleTessellationFactorsHalf *)(factors + 48));
        break;
    case 2: command.draw_indexed_patches(4, 0, 2, unnamed, points + 1, 1, row, quads); break;
    case 3: command.draw_patches(1, 0, 4, unnamed, 2, 0, (const device MTLQuadTessellationFactorsHalf *)(factors + 112), 48); break;
    default: command.draw_patches(1, 1, 6, unnamed, 1, row, quads);
    }
    if (kinds[row] == 4) command.draw_primitives(primitive_type::triangle_strip, 0, 4, 1, row);
}
struct Out {
    float4 position [[position]];
    float4 color [[flat]];
};
// WHERE is the row, and how many columns an instance has.
[[patch(quad, 1)]] vertex Out quads(float2 at [[position_in_patch]], uint n [[patch_id]], uint instance [[instance_id]],
                                    constant uint2 &where [[buffer(0)]]) {
    return {place(float2(n + where.y * instance, where.x) + at, 8), float4(n, instance, where.x, 1)};
}
[[patch(triangle, 1)]] vertex Out triangles(float3 at [[position_in_patch]], uint n [[patch_id]], uint instance [[instance_id]],
                                            constant uint2 &where [[buffer(0)]]) {
    return {place(float2(n / 2, where.x) + (n % 2 ? 1 - at.xy : at.xy), 8), float4(n / 2, instance, where.x, 1)};
}
struct Corner { float2 place [[attribute(0)]]; };
struct Patch { patch_control_point<Corner> corners; };
[[patch(quad, 4)]] vertex Out cornered(Patch in [[stage_in]], float2 at [[position_in_patch]], uint n [[patch_id]],
                                       uint instance [[instance_id]], constant uint2 &where [[buffer(0)]]) {
    const float2 top = mix(in.corners[0].place, in.corners[1].place, at.x), bottom = mix(in.corners[3].place, in.corners[2].place, at.x);
    return {place(mix(top, bottom, at.y) + float2(0, where.x), 8), float4(n, instance, where.x, 1)};
}
vertex Out plain(uint id [[vertex_id]], uint instance [[instance_id]], constant uint2 &where [[buffer(0)]]) {
    return {place(float2(id % 2 * 8, where.x + id / 2), 8), float4(50, instance, where.x, 1)};
}
fragment float4 f(Out in [[stage_in]]) { return in.color; }
)metal");
    const auto make = [&](NSString *vertices, bool cornered = false, bool perInstance = false) {
        MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
        descriptor.vertexFunction = function(functions, vertices);
        descriptor.supportIndirectCommandBuffers = YES;
        descriptor.tessellationPartitionMode = MTLTessellationPartitionModeInteger;
        descriptor.tessellationFactorStepFunction =
            perInstance ? MTLTessellationFactorStepFunctionPerPatchAndPerInstance : MTLTessellationFactorStepFunctionPerPatch;
        if (cornered) {
            descriptor.tessellationControlPointIndexType = MTLTessellationControlPointIndexTypeUInt16;
            MTLVertexDescriptor *input = [MTLVertexDescriptor vertexDescriptor];
            input.attributes[0].format = MTLVertexFormatFloat2;
            input.attributes[0].bufferIndex = 1;
            input.layouts[1].stride = 8;
            input.layouts[1].stepFunction = MTLVertexStepFunctionPerPatchControlPoint;
            descriptor.vertexDescriptor = input;           // which copies it
        }
        return pipeline(descriptor);
    };
    enum { Quads, Triangles, Cornered, PerInstance, Plain };
    const std::vector<id<MTLRenderPipelineState>> pipelines = {make(@"quads"), make(@"triangles"), make(@"cornered", true),
                                                               make(@"quads", false, true), make(@"plain")};
    require(pipelines[Plain].gpuResourceID._impl, @"a pipeline without an ID");         // a shader could choose it, but none of patches

    // An edge factor of zero leaves out the third quad, the triangles of the third tile, and a quad of either instance.
    std::vector<__fp16> halves;
    for (int n = 0; n < 8; n++) halves.insert(halves.end(), {2, 3, __fp16(n == 3 ? 0 : 1), 2, 2, 1});
    for (int n = 0; n < 16; n++) halves.insert(halves.end(), {1, __fp16(n / 2 == 3 ? 0 : 2), 3, 2});
    for (int n = 0; n < 8; n++) halves.insert(halves.end(), {__fp16(n == 1 || n == 6 ? 0 : 3), 1, 2, 1, 1, 3});
    constexpr NSUInteger triangleFactors = 8 * 12, instanceFactors = triangleFactors + 16 * 8;
    id<MTLBuffer> factors = buffer(halves), names = buffer(std::vector<uint32_t>{9, 9, 0, 1, 4, 5, 10, 11, 6, 7, 14, 15});
    id<MTLBuffer> corners = buffer(std::vector<Float2>{{5, 1}, {8, 1}, {8, 0}, {5, 0}, {1, 1}, {3, 1}, {3, 0}, {1, 0}});
    id<MTLBuffer> points = buffer(std::vector<uint16_t>{9, 7, 6, 5, 4, 3, 2, 1, 0});

    const struct { bool byShader, inherits; std::vector<uint32_t> kinds; } ways[] = {
        {false, false, {Quads, Triangles, Cornered, PerInstance, Triangles, Quads, Plain}},
        {true, false, {Quads, Triangles, Cornered, PerInstance, Triangles, Quads, Plain}},
        {false, true, std::vector<uint32_t>(7, Triangles)},
        {true, true, std::vector<uint32_t>(7, Quads)},
        {true, true, std::vector<uint32_t>(7, Cornered)},
    };
    for (const auto &way : ways) {
        std::vector<uint32_t> rows;
        for (uint32_t row = 0; row < 8; row++) rows.insert(rows.end(), {row, row < 7 && way.kinds[row] == PerInstance ? 4u : 0u});
        id<MTLBuffer> where = buffer(rows);
        constexpr auto types = MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawPatches | MTLIndirectCommandTypeDrawIndexedPatches;
        id<MTLIndirectCommandBuffer> commands = commandBuffer(types, 7, way.inherits, MTLStorageModeShared);
        for (NSUInteger row = 0; row < 7; row++) {
            id<MTLIndirectRenderCommand> command = [commands indirectRenderCommandAtIndex:row];
            const uint32_t kind = way.kinds[row];
            if (!way.inherits) [command setRenderPipelineState:pipelines[kind]];
            if (way.byShader) continue;
            [command setVertexBuffer:where offset:8 * row atIndex:0];
            [command setVertexBuffer:corners offset:0 atIndex:1];
            if (kind == Triangles)
                [command drawPatches:1 patchStart:1 patchCount:10 patchIndexBuffer:names patchIndexBufferOffset:4 instanceCount:1 baseInstance:row
                    tessellationFactorBuffer:factors tessellationFactorBufferOffset:triangleFactors tessellationFactorBufferInstanceStride:0];
            else if (kind == Cornered)
                [command drawIndexedPatches:4 patchStart:0 patchCount:2 patchIndexBuffer:nil patchIndexBufferOffset:0
                    controlPointIndexBuffer:points controlPointIndexBufferOffset:2 instanceCount:1 baseInstance:row
                    tessellationFactorBuffer:factors tessellationFactorBufferOffset:0 tessellationFactorBufferInstanceStride:0];
            else if (kind == PerInstance)
                [command drawPatches:1 patchStart:0 patchCount:4 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:2 baseInstance:0
                    tessellationFactorBuffer:factors tessellationFactorBufferOffset:instanceFactors tessellationFactorBufferInstanceStride:48];
            else
                [command drawPatches:1 patchStart:1 patchCount:6 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:row
                    tessellationFactorBuffer:factors tessellationFactorBufferOffset:0 tessellationFactorBufferInstanceStride:0];
            if (kind == Plain)
                [command drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:1 baseInstance:row];
        }
        id<MTLArgumentEncoder> arguments = [function(functions, @"run") newArgumentEncoderWithBufferIndex:0];
        id<MTLBuffer> table = buffer(arguments.encodedLength), kinds = buffer(way.kinds);
        [arguments setArgumentBuffer:table offset:0];
        [arguments setIndirectCommandBuffer:commands atIndex:0];
        id<MTLTexture> image = target(64, 64);
        submit(^(id<MTLCommandBuffer> work) {
            if (way.byShader) {
                id<MTLComputeCommandEncoder> encoding = [work computeCommandEncoder];
                [encoding setComputePipelineState:kernel(functions)];
                id<MTLBuffer> bound[] = {table, where, corners, names, points, factors, kinds};
                const NSUInteger offsets[7] = {};
                [encoding setBuffers:bound offsets:offsets withRange:NSMakeRange(0, 7)];
                [encoding useResource:commands usage:MTLResourceUsageWrite];
                [encoding dispatchThreads:MTLSizeMake(7, 1, 1) threadsPerThreadgroup:MTLSizeMake(7, 1, 1)];
                [encoding endEncoding];
            }
            id<MTLRenderCommandEncoder> encoder = [work renderCommandEncoderWithDescriptor:passTo(image)];
            id<MTLResource> used[] = {where, corners, names, points, factors};
            [encoder useResources:used count:5 usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
            if (way.inherits) [encoder setRenderPipelineState:pipelines[way.kinds[0]]];
            [encoder executeCommandsInBuffer:commands withRange:NSMakeRange(0, 7)];
            [encoder setRenderPipelineState:pipelines[Quads]];
            [encoder setVertexBuffer:where offset:7 * 8 atIndex:0];
            [encoder setTessellationFactorBuffer:factors offset:0 instanceStride:0];
            [encoder drawPatches:1 patchStart:1 patchCount:6 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:7];
            [encoder endEncoding];
        });
        const std::vector<uint32_t> &wanted = way.kinds;
        expectPixels(image, [NSString stringWithFormat:@"%@ commands with %@ pipeline", way.byShader ? @"a kernel's" : @"the CPU's",
                                                       way.inherits ? @"the encoder's" : @"their own"], ^Color(int x, int y) {
            const int column = x / 8, row = y / 8;
            const Color own = {float(column), float(row), float(row), 1};
            switch (row < 7 ? wanted[size_t(row)] : Quads) {
            case Triangles: return column == 0 || column == 2 || column == 5 || column == 7 ? own : Color{};
            case Cornered: return column == 0 || column == 3 || column == 4 ? Color{} : Color{column > 4 ? 1.f : 0, float(row), float(row), 1};
            case PerInstance: return column == 1 || column == 6 ? Color{} : Color{float(column % 4), float(column / 4), float(row), 1};
            case Plain: return {50, float(row), float(row), 1};
            default: return column >= 1 && column <= 6 && column != 3 ? own : Color{};
            }
        });
    }
}

CASE("indirect-commands.long-ranges-from-the-gpu") {
    // Commands of many megabytes, with as many buffers as they may have. Each that draws puts its number into a pixel of its own, and each
    // that dispatches adds one to a word. What the range leaves out stays as it was.
    constexpr NSUInteger side = 128, count = side * side;
    MTLRenderPipelineDescriptor *descriptor = renderDescriptor(library(@R"metal(
struct Out { float4 position [[position]]; float4 color [[flat]]; };
vertex Out v(uint id [[vertex_id]], uint at [[instance_id]]) {
    return {place(float2(at % 128, at / 128) + float2(id == 1 || id == 3, id >= 2), 128), float4(at, 1, 0, 0)};
}
fragment float4 f(Out in [[stage_in]]) { return in.color; }
)metal"));
    descriptor.supportIndirectCommandBuffers = YES;
    id<MTLRenderPipelineState> drawing = pipeline(descriptor);
    MTLComputePipelineDescriptor *adding = [MTLComputePipelineDescriptor new];
    adding.computeFunction = function(library(@"kernel void run(device uint &word [[buffer(30)]]) { word += 1; }"), @"run");
    adding.supportIndirectCommandBuffers = YES;
    NSError *error;
    id<MTLComputePipelineState> dispatching = [device newComputePipelineStateWithDescriptor:adding options:0 reflection:nil error:&error];
    require(dispatching, @"no compute pipeline: %@", error.localizedDescription);

    MTLIndirectCommandBufferDescriptor *large = [MTLIndirectCommandBufferDescriptor new];
    large.commandTypes = MTLIndirectCommandTypeDraw;
    large.inheritPipelineState = YES;
    large.maxVertexBufferBindCount = large.maxFragmentBufferBindCount = large.maxKernelBufferBindCount = 31;
    id<MTLIndirectCommandBuffer> draws = [device newIndirectCommandBufferWithDescriptor:large maxCommandCount:count options:0];
    large.commandTypes = MTLIndirectCommandTypeConcurrentDispatchThreads;
    id<MTLIndirectCommandBuffer> dispatches = [device newIndirectCommandBufferWithDescriptor:large maxCommandCount:count options:0];
    require(draws && dispatches, @"no indirect command buffers");
    id<MTLBuffer> words = buffer(count * 4);
    for (NSUInteger i = 0; i < count; i++) {
        [[draws indirectRenderCommandAtIndex:i] drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:1
                                                  baseInstance:i];
        id<MTLIndirectComputeCommand> command = [dispatches indirectComputeCommandAtIndex:i];
        [command setKernelBuffer:words offset:i * 4 atIndex:30];
        [command concurrentDispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    }
    const NSRange ranges[] = {{0, count}, {301, 15000}, {6000, 3000}, {count - 1, 1}, {9, 0}};
    for (const NSRange range : ranges) {
        id<MTLBuffer> given = buffer(std::vector<uint32_t>{uint32_t(range.location), uint32_t(range.length)});
        memset(words.contents, 0, words.length);
        id<MTLTexture> image = target(side, side);
        submit(^(id<MTLCommandBuffer> work) {
            id<MTLRenderCommandEncoder> encoder = [work renderCommandEncoderWithDescriptor:passTo(image)];
            [encoder setRenderPipelineState:drawing];
            [encoder executeCommandsInBuffer:draws indirectBuffer:given indirectBufferOffset:0];
            [encoder endEncoding];
            id<MTLComputeCommandEncoder> computing = [work computeCommandEncoder];
            [computing setComputePipelineState:dispatching];
            [computing useResource:words usage:MTLResourceUsageRead | MTLResourceUsageWrite];
            [computing executeCommandsInBuffer:dispatches indirectBuffer:given indirectBufferOffset:0];
            [computing endEncoding];
        });
        expectPixels(image, [NSString stringWithFormat:@"%lu commands from %lu on", range.length, range.location], ^Color(int x, int y) {
            const NSUInteger at = NSUInteger(y) * side + NSUInteger(x);
            return NSLocationInRange(at, range) ? Color{float(at), 1, 0, 0} : Color{};
        });
        const uint32_t *ran = contents<uint32_t>(words);
        NSUInteger i = 0;
        while (i < count && ran[i] == NSLocationInRange(i, range)) i++;
        expect(i == count, @"of %lu commands from %lu on, dispatch %lu ran %u times", range.length, range.location, i, ran[i % count]);
    }
}

CASE("indirect-commands.pipelines-in-a-range-from-the-gpu") {
    // The CPU says the pipelines, of which there are three in turn, and the GPU which commands to run.
    id<MTLLibrary> functions = joined({tiles, @R"metal(
fragment float4 doubles(Out in [[stage_in]]) { return in.color * 2; }
fragment float4 negates(Out in [[stage_in]]) { return -in.color; }
)metal"});
    std::vector<id<MTLRenderPipelineState>> pipelines;
    for (NSString *name in @[@"f", @"doubles", @"negates"]) {
        MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
        descriptor.fragmentFunction = function(functions, name);
        descriptor.supportIndirectCommandBuffers = YES;
        pipelines.push_back(pipeline(descriptor));
    }
    id<MTLIndirectCommandBuffer> commands = commandBuffer(MTLIndirectCommandTypeDraw, 64, false, MTLStorageModeShared);
    id<MTLBuffer> numbers = tileNumbers(), values = tileValues(), range = buffer(std::vector<uint32_t>{5, 50});
    for (NSUInteger i = 0; i < 64; i++) {
        id<MTLIndirectRenderCommand> command = [commands indirectRenderCommandAtIndex:i];
        [command setRenderPipelineState:pipelines[i % 3]];
        [command setVertexBuffer:numbers offset:i * 4 atIndex:0];
        [command setVertexBuffer:values offset:i * 4 atIndex:1];
        [command drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:1 baseInstance:i];
    }
    id<MTLTexture> image = target(64, 64);
    render(passTo(image, MTLClearColorMake(7, 7, 7, 7)), ^(id<MTLRenderCommandEncoder> encoder) {
        id<MTLResource> used[] = {numbers, values};
        [encoder useResources:used count:2 usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [encoder executeCommandsInBuffer:commands indirectBuffer:range indirectBufferOffset:0];
    });
    expectPixels(image, @"tiles", ^Color(int x, int y) {
        const int tile = y / 8 * 8 + x / 8;
        if (tile < 5 || tile >= 55) return {7, 7, 7, 7};
        const float scale = std::array{1.f, 2.f, -1.f}[size_t(tile % 3)];
        return {scale * float(tile * 3), scale * float(tile), scale * float(tile), scale};
    });
}

CASE("indirect-commands.no-more-than-the-family-has") {
    // Mesh draws in commands come with the family Apple9, and depth, stencil and raster state of their own with Apple10. A device of neither
    // makes no buffer for them, rather than one whose commands draw something else.
    const auto expectMade = [](NSString *what, MTLGPUFamily family, void (^ask)(MTLIndirectCommandBufferDescriptor *)) {
        MTLIndirectCommandBufferDescriptor *descriptor = [MTLIndirectCommandBufferDescriptor new];
        descriptor.commandTypes = MTLIndirectCommandTypeDraw;
        descriptor.maxVertexBufferBindCount = descriptor.maxFragmentBufferBindCount = 1;
        ask(descriptor);
        const bool made = [device newIndirectCommandBufferWithDescriptor:descriptor maxCommandCount:1 options:0] != nil;
        expect(made == [device supportsFamily:family], @"an indirect command buffer %@ is %@", what, made ? @"made" : @"not made");
    };
    expectMade(@"of nothing special", MTLGPUFamilyApple3, ^(MTLIndirectCommandBufferDescriptor *) {});
    expectMade(@"with mesh draws", MTLGPUFamilyApple9, ^(MTLIndirectCommandBufferDescriptor *descriptor) {
        descriptor.commandTypes |= MTLIndirectCommandTypeDrawMeshThreadgroups;
        descriptor.maxMeshBufferBindCount = 1;
    });
    for (NSString *state in @[@"DepthStencilState", @"DepthBias", @"DepthClipMode", @"CullMode", @"FrontFacingWinding", @"TriangleFillMode"])
        expectMade([@"with its own " stringByAppendingString:state], MTLGPUFamilyApple10, ^(MTLIndirectCommandBufferDescriptor *descriptor) {
            [descriptor setValue:@NO forKey:[@"inherit" stringByAppendingString:state]];
        });
}

CASE("indirect-commands.dispatches") {
    // A chain of dispatches in which each needs the one before it, kept in order by barriers in the commands.
    MTLComputePipelineDescriptor *descriptor = [MTLComputePipelineDescriptor new];
    descriptor.computeFunction = function(library(@R"metal(
kernel void run(device uint *words [[buffer(0)]], constant uint &factor [[buffer(1)]], uint at [[thread_position_in_grid]]) {
    words[at] = words[at] * factor + 1;
}
)metal"), @"run");
    descriptor.supportIndirectCommandBuffers = YES;
    NSError *error;
    id<MTLComputePipelineState> state = [device newComputePipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil
                                                                                error:&error];
    require(state, @"no pipeline: %@", error.localizedDescription);
    id<MTLIndirectCommandBuffer> commands = commandBuffer(MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads,
                                                          6, false, MTLStorageModeShared);
    id<MTLBuffer> words = buffer(1000 * 4), factors = buffer(std::vector<uint32_t>{2, 3, 4, 5, 6, 7});
    for (NSUInteger i = 0; i < 6; i++) {
        id<MTLIndirectComputeCommand> command = [commands indirectComputeCommandAtIndex:i];
        [command setComputePipelineState:state];
        [command setKernelBuffer:words offset:0 atIndex:0];
        [command setKernelBuffer:factors offset:i * 4 atIndex:1];
        [command setBarrier];
        if (i % 2) [command concurrentDispatchThreads:MTLSizeMake(1000, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        else [command concurrentDispatchThreadgroups:MTLSizeMake(20, 1, 1) threadsPerThreadgroup:MTLSizeMake(50, 1, 1)];
    }
    compute(^(id<MTLComputeCommandEncoder> encoder) {
        [encoder useResource:words usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [encoder useResource:factors usage:MTLResourceUsageRead];
        [encoder executeCommandsInBuffer:commands withRange:NSMakeRange(0, 6)];
    });
    uint32_t want = 0;
    for (uint32_t factor = 2; factor < 8; factor++) want = want * factor + 1;
    for (int i = 0; i < 1000; i++) require(contents<uint32_t>(words)[i] == want, @"word %d is %u, not %u", i, contents<uint32_t>(words)[i], want);
}

namespace {

constexpr NSUInteger answerWords = 64;

// What a dispatch is told, by the last of its threads; and the sum of numbers that its threads leave in the function's own threadgroup memory
// and in what is bound, in which each must have found its own again.
NSString *const asking = @R"metal(
struct Answer { uint3 grid, groups, size, group; atomic_uint threads, wrong; uint total; };
kernel void tell(device Answer &out [[buffer(0)]], uint3 at [[thread_position_in_grid]], uint3 grid [[threads_per_grid]],
                 uint3 groups [[threadgroups_per_grid]], uint3 size [[dispatch_threads_per_threadgroup]],
                 uint3 group [[threadgroup_position_in_grid]]) {
    atomic_fetch_add_explicit(&out.threads, 1, memory_order_relaxed);
    if (any(at != grid - 1)) return;
    out.grid = grid;
    out.groups = groups;
    out.size = size;
    out.group = group;
}
kernel void meet(device Answer &out [[buffer(0)]], constant uint *numbers [[buffer(2)]], threadgroup uint *first [[threadgroup(0)]],
                 threadgroup uint *second [[threadgroup(1)]], uint3 grid [[threads_per_grid]], uint3 groups [[threadgroups_per_grid]],
                 uint3 size [[dispatch_threads_per_threadgroup]], uint3 group [[threadgroup_position_in_grid]],
                 uint local [[thread_index_in_threadgroup]], uint3 mine [[threads_per_threadgroup]]) {
    const uint count = mine.x * mine.y * mine.z;
    threadgroup uint own[64];
    own[local] = numbers[local];
    first[local] = numbers[local] * 3;
    second[local] = numbers[local] * 5;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    const uint other = count - 1 - local, number = numbers[other];
    const bool found = own[other] == number && first[other] == number * 3 && second[other] == number * 5;
    if (!found) atomic_fetch_add_explicit(&out.wrong, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&out.threads, 1, memory_order_relaxed);
    if (local || any(group != groups - 1)) return;
    out.total = first[count - 1];
    out.grid = grid;
    out.groups = groups;
    out.size = size;
    out.group = group;
}
)metal";

id<MTLComputePipelineState> commanded(id<MTLLibrary> functions, NSString *name, MTLStageInputOutputDescriptor *input = nil) {
    MTLComputePipelineDescriptor *descriptor = [MTLComputePipelineDescriptor new];
    descriptor.computeFunction = function(functions, name);
    descriptor.supportIndirectCommandBuffers = YES;
    descriptor.stageInputDescriptor = input;
    NSError *error;
    id<MTLComputePipelineState> state = [device newComputePipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil
                                                                                error:&error];
    require(state, @"no pipeline: %@", error.localizedDescription);
    return state;
}

struct Answer {
    simd_uint3 grid, groups, size, group;
    uint32_t threads, wrong, total;
};

// Checks what dispatch INDEX has said of threads GRID in threadgroups of SIZE.
void expectAnswer(id<MTLBuffer> answers, NSUInteger index, simd_uint3 grid, simd_uint3 size, bool meets) {
    const Answer &got = *reinterpret_cast<const Answer *>(contents<uint32_t>(answers) + index * answerWords);
    const simd_uint3 groups = (grid + size - 1) / size;
    const auto same = [](simd_uint3 a, simd_uint3 b) { return a.x == b.x && a.y == b.y && a.z == b.z; };
    expect(got.threads == grid.x * grid.y * grid.z, @"command %lu: %u threads, not %u", index, got.threads, grid.x * grid.y * grid.z);
    expect(same(got.grid, grid) && same(got.groups, groups) && same(got.size, size) && same(got.group, groups - 1),
           @"command %lu: told a grid of (%u %u %u) in (%u %u %u) groups of (%u %u %u), the last (%u %u %u)", index,
           got.grid.x, got.grid.y, got.grid.z, got.groups.x, got.groups.y, got.groups.z,
           got.size.x, got.size.y, got.size.z, got.group.x, got.group.y, got.group.z);
    expect(!got.wrong, @"command %lu: %u threads found another's number in threadgroup memory", index, got.wrong);
    if (!meets) return;
    const simd_uint3 last = grid - (groups - 1) * size;
    const uint32_t count = last.x * last.y * last.z;
    expect(got.total == (1000 + count - 1) * 3, @"command %lu: a sum of %u", index, got.total);
}

struct Grid {
    simd_uint3 threads, size;
    bool whole;                                        // asked for as threadgroups
};
Grid gridOf(NSUInteger index) {
    static constexpr simd_uint3 sizes[] = {{8, 4, 1}, {64, 1, 1}, {4, 4, 4}, {5, 3, 2}, {1, 1, 1}};
    const simd_uint3 size = sizes[index % 5];
    if (index % 2) return {size * simd_uint3{uint32_t(1 + index % 4), uint32_t(1 + index % 3), 2}, size, true};
    return {{uint32_t(1 + index * 7), uint32_t(1 + index % 9), uint32_t(1 + index % 3)}, size, false};
}

id<MTLBuffer> threadNumbers() {
    std::vector<uint32_t> numbers(64);
    for (uint32_t i = 0; i < 64; i++) numbers[i] = 1000 + i;
    return buffer(numbers);
}

}  // namespace

CASE("indirect-commands.dispatches-from-the-gpu") {
    // A kernel writes all of the commands: their pipelines, buffers, threadgroup memory and grids; and the range to run.
    id<MTLLibrary> functions = library([asking stringByAppendingString:@R"metal(
struct Commands { command_buffer list [[id(0)]]; array<compute_pipeline_state, 2> pipelines [[id(1)]]; };
struct Grid { uint3 threads, size; uint whole; };
kernel void run(device Commands &commands [[buffer(0)]], device uint *answers [[buffer(1)]], constant uint *numbers [[buffer(2)]],
                constant Grid *grids [[buffer(3)]], device uint *range [[buffer(4)]], uint at [[thread_position_in_grid]]) {
    compute_command command(commands.list, at + 100);
    command.reset();
    if (at % 6 == 5) return;
    constant Grid &grid = grids[at];
    if (at % 2) command.set_threadgroup_memory_length(256, 1);
    command.set_compute_pipeline_state(commands.pipelines[at % 3 == 0]);
    command.set_threadgroup_memory_length(256 + 16 * (at % 7), 0);
    if (at % 2 == 0) command.set_threadgroup_memory_length((4 * grid.size.x * grid.size.y * grid.size.z + 15) & ~15, 1);
    command.set_kernel_buffer(answers + at * 64, 0);
    command.set_kernel_buffer(numbers, 2);
    if (grid.whole) command.concurrent_dispatch_threadgroups(grid.threads / grid.size, grid.size);
    else command.concurrent_dispatch_threads(grid.threads, grid.size);
    if (at == 0) { range[2] = 102; range[3] = 40; }
}
)metal"]);
    id<MTLComputePipelineState> chosen[] = {commanded(functions, @"tell"), commanded(functions, @"meet")};
    id<MTLIndirectCommandBuffer> commands = commandBuffer(MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads,
                                                          200, false, MTLStorageModePrivate);
    id<MTLArgumentEncoder> arguments = [function(functions, @"run") newArgumentEncoderWithBufferIndex:0];
    id<MTLBuffer> table = buffer(arguments.encodedLength), numbers = threadNumbers(), range = buffer(16, MTLResourceStorageModePrivate);
    [arguments setArgumentBuffer:table offset:0];
    [arguments setIndirectCommandBuffer:commands atIndex:0];
    [arguments setComputePipelineStates:chosen withRange:NSMakeRange(1, 2)];
    struct Asked {
        simd_uint3 threads, size;
        uint32_t whole;
    };
    std::vector<Asked> asked;
    for (NSUInteger i = 0; i < 48; i++) asked.push_back({gridOf(i).threads, gridOf(i).size, gridOf(i).whole});
    id<MTLBuffer> grids = buffer(asked), answers = buffer(48 * answerWords * 4);
    submit(^(id<MTLCommandBuffer> work) {
        id<MTLComputeCommandEncoder> encoder = [work computeCommandEncoder];
        [encoder setComputePipelineState:kernel(functions)];
        id<MTLBuffer> bound[] = {table, answers, numbers, grids, range};
        const NSUInteger offsets[5] = {};
        [encoder setBuffers:bound offsets:offsets withRange:NSMakeRange(0, 5)];
        [encoder useResource:commands usage:MTLResourceUsageWrite];
        [encoder dispatchThreads:MTLSizeMake(48, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [encoder useResource:answers usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [encoder useResource:numbers usage:MTLResourceUsageRead];
        [encoder executeCommandsInBuffer:commands indirectBuffer:range indirectBufferOffset:8];
        [encoder endEncoding];
    });
    for (NSUInteger i = 0; i < 48; i++) {
        if (i >= 2 && i < 42 && i % 6 != 5) expectAnswer(answers, i, gridOf(i).threads, gridOf(i).size, i % 3 == 0);
        else expect(!contents<uint32_t>(answers)[i * answerWords + offsetof(Answer, threads) / 4], @"command %lu ran", i);
    }
}

CASE("indirect-commands.dispatch-copies-and-resets") {
    // Commands with everything of their own, then ones that take the encoder's; and a dispatch of the encoder's own after them.
    id<MTLLibrary> functions = library(asking);
    id<MTLComputePipelineState> state = commanded(functions, @"meet"), other = commanded(functions, @"tell");
    id<MTLBuffer> numbers = threadNumbers();
    constexpr MTLIndirectCommandType types = MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads;
    for (bool inherits : {false, true}) {
        id<MTLIndirectCommandBuffer> written = commandBuffer(types, 24, inherits, MTLStorageModeShared, inherits);
        id<MTLIndirectCommandBuffer> copied = commandBuffer(types, 30, inherits, MTLStorageModePrivate, inherits);
        id<MTLBuffer> answers = buffer(32 * answerWords * 4);
        for (NSUInteger i = 0; i < 24; i++) {
            id<MTLIndirectComputeCommand> command = [written indirectComputeCommandAtIndex:i];
            const Grid grid = inherits ? Grid{{40, 3, 1}, {8, 2, 1}, false} : gridOf(i);
            const MTLSize size = {grid.size.x, grid.size.y, grid.size.z}, threads = {grid.threads.x, grid.threads.y, grid.threads.z};
            [command setThreadgroupMemoryLength:256 atIndex:0];
            if (!inherits) {
                [command setKernelBuffer:answers offset:i * answerWords * 4 atIndex:0];
                [command setKernelBuffer:numbers offset:0 atIndex:2];
                [command setComputePipelineState:i % 2 ? state : other];
            }
            [command setThreadgroupMemoryLength:304 atIndex:1];
            if (inherits) [command setBarrier];
            if (grid.whole)
                [command concurrentDispatchThreadgroups:{threads.width / size.width, threads.height / size.height, threads.depth / size.depth}
                                  threadsPerThreadgroup:size];
            else [command concurrentDispatchThreads:threads threadsPerThreadgroup:size];
        }
        [[written indirectComputeCommandAtIndex:7] reset];
        submit(^(id<MTLCommandBuffer> work) {
            id<MTLBlitCommandEncoder> copying = [work blitCommandEncoder];
            [copying resetCommandsInBuffer:written withRange:NSMakeRange(10, 2)];
            [copying copyIndirectCommandBuffer:written sourceRange:NSMakeRange(4, 20) destination:copied destinationIndex:9];
            [copying resetCommandsInBuffer:copied withRange:NSMakeRange(20, 1)];                 // which was 15
            [copying endEncoding];
            id<MTLComputeCommandEncoder> encoder = [work computeCommandEncoder];
            [encoder setComputePipelineState:state];
            [encoder setBuffer:answers offset:30 * answerWords * 4 atIndex:0];
            [encoder setBuffer:numbers offset:0 atIndex:2];
            [encoder setThreadgroupMemoryLength:256 atIndex:0];
            [encoder setThreadgroupMemoryLength:256 atIndex:1];
            [encoder useResource:answers usage:MTLResourceUsageRead | MTLResourceUsageWrite];
            [encoder useResource:numbers usage:MTLResourceUsageRead];
            [encoder executeCommandsInBuffer:copied withRange:NSMakeRange(0, 30)];
            [encoder setBuffer:answers offset:31 * answerWords * 4 atIndex:0];
            [encoder dispatchThreads:MTLSizeMake(33, 5, 1) threadsPerThreadgroup:MTLSizeMake(16, 4, 1)];
            [encoder endEncoding];
        });
        expectAnswer(answers, 31, simd_make_uint3(33, 5, 1), simd_make_uint3(16, 4, 1), true);
        for (NSUInteger i = 0; i < 24; i++) {
            const auto *seen = reinterpret_cast<const Answer *>(contents<uint32_t>(answers) + (inherits ? 30 : i) * answerWords);
            const bool missing = i < 4 || i == 7 || i == 10 || i == 11 || i == 15;
            if (inherits) {
                expect(seen->threads == 16 * 120, @"%u threads, not those of 16 commands", seen->threads);
                expect(!seen->wrong, @"%u threads found another's number in threadgroup memory", seen->wrong);
                break;
            }
            if (missing) expect(!seen->threads, @"command %lu ran", i);
            else expectAnswer(answers, i, gridOf(i).threads, gridOf(i).size, i % 2);
        }
    }
}

CASE("indirect-commands.dispatch-copies-by-a-kernel") {
    // The odd commands, copied one behind the other over commands that were of other kernels and sizes.
    id<MTLLibrary> functions = joined({asking, @R"metal(
struct Commands { command_buffer from [[id(0)]]; command_buffer to [[id(1)]]; };
kernel void run(device Commands &commands [[buffer(0)]], uint at [[thread_position_in_grid]]) {
    compute_command to(commands.to, at);
    to.copy_command(compute_command(commands.from, 2 * at + 1));
}
)metal"});
    id<MTLComputePipelineState> state = commanded(functions, @"meet"), other = commanded(functions, @"tell");
    id<MTLBuffer> numbers = threadNumbers(), answers = buffer(24 * answerWords * 4);
    constexpr MTLIndirectCommandType types = MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads;
    id<MTLIndirectCommandBuffer> from = commandBuffer(types, 24, false, MTLStorageModeShared);
    id<MTLIndirectCommandBuffer> to = commandBuffer(types, 12, false, MTLStorageModeShared);
    const auto fill = [&](id<MTLIndirectCommandBuffer> commands, NSUInteger i, NSUInteger as) {
        id<MTLIndirectComputeCommand> command = [commands indirectComputeCommandAtIndex:i];
        const Grid grid = gridOf(as);
        [command setComputePipelineState:as % 3 ? state : other];
        [command setKernelBuffer:answers offset:as * answerWords * 4 atIndex:0];
        [command setKernelBuffer:numbers offset:0 atIndex:2];
        [command setThreadgroupMemoryLength:256 atIndex:0];
        [command setThreadgroupMemoryLength:304 atIndex:1];
        [command concurrentDispatchThreads:MTLSizeMake(grid.threads.x, grid.threads.y, grid.threads.z)
                     threadsPerThreadgroup:MTLSizeMake(grid.size.x, grid.size.y, grid.size.z)];
    };
    for (NSUInteger i = 0; i < 24; i++) fill(from, i, i);
    for (NSUInteger i = 0; i < 12; i++) fill(to, i, 2 * i);
    id<MTLArgumentEncoder> arguments = [function(functions, @"run") newArgumentEncoderWithBufferIndex:0];
    id<MTLBuffer> table = buffer(arguments.encodedLength);
    [arguments setArgumentBuffer:table offset:0];
    [arguments setIndirectCommandBuffer:from atIndex:0];
    [arguments setIndirectCommandBuffer:to atIndex:1];
    submit(^(id<MTLCommandBuffer> work) {
        id<MTLComputeCommandEncoder> encoder = [work computeCommandEncoder];
        [encoder setComputePipelineState:kernel(functions)];
        [encoder setBuffer:table offset:0 atIndex:0];
        [encoder useResource:from usage:MTLResourceUsageRead];
        [encoder useResource:to usage:MTLResourceUsageWrite];
        [encoder dispatchThreads:MTLSizeMake(12, 1, 1) threadsPerThreadgroup:MTLSizeMake(12, 1, 1)];
        [encoder endEncoding];
        encoder = [work computeCommandEncoder];
        [encoder useResource:answers usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [encoder useResource:numbers usage:MTLResourceUsageRead];
        [encoder executeCommandsInBuffer:to withRange:NSMakeRange(0, 12)];
        [encoder endEncoding];
    });
    for (NSUInteger i = 0; i < 24; i++) {
        const uint32_t threads = reinterpret_cast<const Answer *>(contents<uint32_t>(answers) + i * answerWords)->threads;
        if (i % 2 == 0) expect(!threads, @"command %lu ran, which was copied over", i);
        else expectAnswer(answers, i, gridOf(i).threads, gridOf(i).size, i % 3);
    }
}

CASE("indirect-commands.dispatches-over-regions") {
    // Commands that take their stage-in over a part of the grid, said by the CPU and by the GPU; one after the other with barriers.
    id<MTLLibrary> functions = library(@R"metal(
struct In { uint across [[attribute(0)]]; };
kernel void fetch(In in [[stage_in]], device uint *out [[buffer(1)]], uint2 at [[thread_position_in_grid]]) {
    out[at.y * 8 + at.x] = out[at.y * 8 + at.x] * 3 + in.across;
}
struct Commands { command_buffer list; };
kernel void run(device Commands &commands [[buffer(0)]], uint at [[thread_position_in_grid]]) {
    compute_command command(commands.list, at + 1);
    command.set_stage_in_region(uint3(at + 2, 0, 0), uint3(3, 8, 1));
    command.set_barrier();
    command.concurrent_dispatch_threads(uint3(8, 8, 1), uint3(4, 4, 1));
}
)metal");
    MTLStageInputOutputDescriptor *input = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
    input.attributes[0].format = MTLAttributeFormatUInt;
    input.layouts[0].stride = 4;
    input.layouts[0].stepFunction = MTLStepFunctionThreadPositionInGridX;
    id<MTLComputePipelineState> state = commanded(functions, @"fetch", input);
    id<MTLIndirectCommandBuffer> commands = commandBuffer(MTLIndirectCommandTypeConcurrentDispatchThreads, 4, false, MTLStorageModeShared);
    std::vector<uint32_t> values(16);
    for (uint32_t i = 0; i < 16; i++) values[i] = 100 + i * i;
    id<MTLBuffer> across = buffer(values), out = buffer(64 * 4);
    for (NSUInteger i = 0; i < 4; i++) {
        id<MTLIndirectComputeCommand> command = [commands indirectComputeCommandAtIndex:i];
        [command setComputePipelineState:state];
        [command setKernelBuffer:across offset:0 atIndex:0];
        [command setKernelBuffer:out offset:0 atIndex:1];
    }
    id<MTLIndirectComputeCommand> first = [commands indirectComputeCommandAtIndex:0];
    [first setStageInRegion:MTLRegionMake2D(5, 0, 8, 8)];
    [first concurrentDispatchThreads:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
    id<MTLArgumentEncoder> arguments = [function(functions, @"run") newArgumentEncoderWithBufferIndex:0];
    id<MTLBuffer> table = buffer(arguments.encodedLength);
    [arguments setArgumentBuffer:table offset:0];
    [arguments setIndirectCommandBuffer:commands atIndex:0];
    compute(^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setComputePipelineState:kernel(functions)];
        [encoder setBuffer:table offset:0 atIndex:0];
        [encoder useResource:commands usage:MTLResourceUsageWrite];
        [encoder dispatchThreads:MTLSizeMake(3, 1, 1) threadsPerThreadgroup:MTLSizeMake(3, 1, 1)];
        [encoder useResource:across usage:MTLResourceUsageRead];
        [encoder useResource:out usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [encoder executeCommandsInBuffer:commands withRange:NSMakeRange(0, 4)];
    });
    for (uint32_t i = 0; i < 64; i++) {
        const uint32_t x = i % 8;
        uint32_t want = values[5 + x];
        for (uint32_t command = 0; command < 3; command++) want = want * 3 + values[command + 2 + std::min(x, 2u)];
        const uint32_t got = contents<uint32_t>(out)[i];
        require(got == want, @"thread (%u, %u) has %u, not %u", x, i / 8, got, want);
    }
}
