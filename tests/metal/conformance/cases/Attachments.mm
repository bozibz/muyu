// SPDX-License-Identifier: BSD-2-Clause-Patent
// What a render pass does to its attachments besides drawing.
#import "../Gpu.h"

namespace {

NSString *const sheet = @R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f(constant float4 &color [[buffer(0)]]) { return color; }
)metal";

void drawSheet(id<MTLRenderCommandEncoder> encoder, id<MTLRenderPipelineState> state, MTLScissorRect area, Color color) {
    [encoder setRenderPipelineState:state];
    [encoder setScissorRect:area];
    [encoder setFragmentBytes:&color length:16 atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
}

bool inside(MTLScissorRect area, int x, int y) {
    return NSUInteger(x) >= area.x && NSUInteger(x) < area.x + area.width && NSUInteger(y) >= area.y && NSUInteger(y) < area.y + area.height;
}

}  // namespace

CASE("pass.clear-without-drawing") {
    // Of every renderable format, at a size that is not whole tiles.
    for (const PixelFormat &tested : pixelFormats()) {
        if (!tested.has('R')) continue;
        expect::Kind kind = tested.format.kind;
        expect::Texel value = kind == expect::Kind::Uint    ? expect::Texel{3, 2, 1, 1}
                              : kind == expect::Kind::Sint  ? expect::Texel{-3, 2, -1, 1}
                              : kind == expect::Kind::Float ? expect::Texel{0.5, 0.25, 1, 1}
                                                            : expect::Texel{0.2, 0.6, 1, 1};   // halfway between no two steps
        std::array<uint8_t, 16> bytes;
        encode(tested.format, value, bytes.data());
        expect::Texel want = decode(tested.format, bytes.data());
        id<MTLTexture> image = target(37, 21, tested.metal);
        render(passTo(image, MTLClearColorMake(value[0], value[1], value[2], value[3])), ^(id<MTLRenderCommandEncoder>) {});
        expectPixels(image, @(tested.format.name), ^Color(int, int) {
            return {float(want[0]), float(want[1]), float(want[2]), float(want[3])};
        }, kind == expect::Kind::Srgb ? 0.005f : 1e-6f);
    }
}

CASE("pass.load-keeps-the-rest") {
    // A pass that draws a small part of a loaded image leaves everything else as it was, clears included.
    id<MTLRenderPipelineState> state = pipeline(sheet);
    const NSUInteger width = 500, height = 300;
    std::vector<Color> before(width * height);
    for (size_t i = 0; i < before.size(); i++) before[i] = {float(i), float(i % 13), -1, 5};
    for (MTLScissorRect area : {MTLScissorRect{0, 0, 1, 1}, {499, 299, 1, 1}, {130, 70, 33, 129}, {0, 298, 500, 2}}) {
        id<MTLTexture> image = target(width, height), cleared = target(width, height);
        fill(image, before.data(), 16);
        MTLRenderPassDescriptor *pass = passTo(image);
        pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
        render(pass, ^(id<MTLRenderCommandEncoder> encoder) { drawSheet(encoder, state, area, {7, 7, 7, 7}); });
        render(passTo(cleared, MTLClearColorMake(3, 2, 1, 0)), ^(id<MTLRenderCommandEncoder> encoder) {
            drawSheet(encoder, state, area, {7, 7, 7, 7});
        });
        NSString *where = [NSString stringWithFormat:@"%lux%lu at (%lu, %lu)", area.width, area.height, area.x, area.y];
        const std::vector<Color> *kept = &before;
        expectPixels(image, [@"loaded, " stringByAppendingString:where], ^Color(int x, int y) {
            return inside(area, x, y) ? Color{7, 7, 7, 7} : (*kept)[size_t(y) * width + size_t(x)];
        });
        expectPixels(cleared, [@"cleared, " stringByAppendingString:where], ^Color(int x, int y) {
            return inside(area, x, y) ? Color{7, 7, 7, 7} : Color{3, 2, 1, 0};
        });
    }
}

CASE("pass.levels-and-slices") {
    // Each level of each slice is an attachment by itself and touches no other.
    id<MTLRenderPipelineState> state = pipeline(sheet);
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatRGBA32Float, 40, 24);
    descriptor.textureType = MTLTextureType2DArray;
    descriptor.arrayLength = 3;
    descriptor.mipmapLevelCount = 4;
    id<MTLTexture> image = texture(descriptor);
    submit(^(id<MTLCommandBuffer> commands) {
        for (NSUInteger slice = 0; slice < 3; slice++)
            for (NSUInteger level = 0; level < 4; level++) {
                MTLRenderPassDescriptor *pass = passTo(image, MTLClearColorMake(double(slice), double(level), 0, 0));
                pass.colorAttachments[0].slice = slice;
                pass.colorAttachments[0].level = level;
                id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
                drawSheet(encoder, state, {1, 1, 2, 1}, {float(slice), float(level), 1, 1});
                [encoder endEncoding];
            }
    });
    for (NSUInteger slice = 0; slice < 3; slice++)
        for (NSUInteger level = 0; level < 4; level++)
            expectPixels(colors(image, level, slice), int(40 >> level), [NSString stringWithFormat:@"slice %lu, level %lu", slice, level],
                         ^Color(int x, int y) {
                float drawn = y == 1 && (x == 1 || x == 2);
                return {float(slice), float(level), drawn, drawn};
            });
}

CASE("pass.depth-planes") {
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatRGBA32Float, 16, 8);
    descriptor.textureType = MTLTextureType3D;
    descriptor.depth = 4;
    descriptor.mipmapLevelCount = 2;
    id<MTLTexture> image = texture(descriptor);
    for (NSUInteger level = 0; level < 2; level++)
        for (NSUInteger plane = 0; plane < 4u >> level; plane++) {
            MTLRenderPassDescriptor *pass = passTo(image, MTLClearColorMake(double(level), double(plane), 0, 1));
            pass.colorAttachments[0].level = level;
            pass.colorAttachments[0].depthPlane = plane;
            render(pass, ^(id<MTLRenderCommandEncoder>) {});
        }
    for (NSUInteger level = 0; level < 2; level++) {
        int area = int(16 >> level) * int(8 >> level);
        std::vector<Color> planes = colors(image, level);
        for (int i = 0; i < int(planes.size()); i++) {
            Color want = {float(level), float(i / area), 0, 1};
            require(planes[size_t(i)] == want, @"level %lu, plane %d is %@", level, i / area, text(planes[size_t(i)]));
        }
    }
}

CASE("pass.memoryless") {
    if (![device supportsFamily:MTLGPUFamilyApple1] && !device.hasUnifiedMemory) refused(@"the GPU has memory of its own");
    // The first draw writes a memoryless image, the second reads it in the same pass; a memoryless depth hides the third.
    id<MTLLibrary> functions = library(@R"metal(
vertex float4 v(uint id [[vertex_id]], constant float &depth [[buffer(0)]]) { return cover(id, depth); }
struct Scratch { float4 value [[color(1)]]; };
fragment Scratch write(float4 position [[position]]) { return {position}; }
struct Image { float4 value [[color(0)]]; };
fragment Image show(Scratch scratch) { return {scratch.value + 1}; }
fragment Image spoil() { return {float4(-1)}; }
)metal");
    auto drawing = [&](NSString *name) {
        MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
        descriptor.fragmentFunction = function(functions, name);
        descriptor.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA32Float;
        descriptor.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        return pipeline(descriptor);
    };
    NSArray<id<MTLRenderPipelineState>> *states = @[drawing(@"write"), drawing(@"show"), drawing(@"spoil")];
    id<MTLDepthStencilState> nearest = depthTest(MTLCompareFunctionLessEqual, true);
    auto memoryless = [](MTLPixelFormat format) {
        MTLTextureDescriptor *descriptor = textureDescriptor(format, 300, 200, MTLTextureUsageRenderTarget);
        descriptor.storageMode = MTLStorageModeMemoryless;
        return texture(descriptor);
    };
    id<MTLTexture> image = target(300, 200);
    MTLRenderPassDescriptor *pass = passTo(image);
    pass.colorAttachments[1].texture = memoryless(MTLPixelFormatRGBA32Float);
    pass.colorAttachments[1].loadAction = MTLLoadActionClear;
    pass.colorAttachments[1].storeAction = MTLStoreActionDontCare;
    pass.depthAttachment.texture = memoryless(MTLPixelFormatDepth32Float);
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = MTLStoreActionDontCare;
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
        const float depths[] = {0.5, 0.5, 0.75};
        [encoder setDepthStencilState:nearest];
        for (NSUInteger i = 0; i < 3; i++) {
            [encoder setRenderPipelineState:states[i]];
            [encoder setVertexBytes:&depths[i] length:4 atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
    });
    expectPixels(image, @"read back", ^Color(int x, int y) { return {x + 1.5f, y + 1.5f, 1.5, 2}; });
}

CASE("pass.feedback-chain") {
    // Each pass reads what the one before it drew, in one command buffer, with nothing but the resources to order them.
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f(float4 position [[position]], texture2d<float> last [[texture(0)]]) {
    uint2 at = uint2(position.xy);
    return last.read(uint2((at.x + 1) % last.get_width(), at.y)) * 1.5 + 1;
}
)metal");
    const NSUInteger width = 320, height = 200;
    id<MTLTexture> images[] = {target(width, height), target(width, height)};
    id<MTLTexture> first = images[0], second = images[1];
    std::vector<Color> start(width * height);
    for (size_t i = 0; i < start.size(); i++) start[i] = {float(i % width), float(i / width), 0, 1};
    fill(first, start.data(), 16);
    constexpr int steps = 12;
    submit(^(id<MTLCommandBuffer> commands) {
        for (int i = 0; i < steps; i++) {
            MTLRenderPassDescriptor *pass = passTo(i % 2 ? first : second);
            pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
            id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
            [encoder setRenderPipelineState:state];
            [encoder setFragmentTexture:i % 2 ? second : first atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
        }
    });
    expectPixels(first, @"after twelve passes", ^Color(int x, int y) {
        Color value = {float((x + steps) % int(width)), float(y), 0, 1};
        for (int i = 0; i < steps; i++)
            for (float &channel : value) channel = channel * 1.5f + 1;
        return value;
    }, 0.01f);
}

CASE("pass.store-action-given-late") {
    id<MTLRenderPipelineState> state = pipeline(sheet);
    id<MTLTexture> image = target(64, 64);
    MTLRenderPassDescriptor *pass = passTo(image);
    pass.colorAttachments[0].storeAction = MTLStoreActionUnknown;
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
        drawSheet(encoder, state, {0, 0, 64, 64}, {1, 2, 3, 4});
        [encoder setColorStoreAction:MTLStoreActionStore atIndex:0];
    });
    expectPixels(image, @"stored", ^Color(int, int) { return {1, 2, 3, 4}; });
}

CASE("pass.parallel-encoders") {
    // One pass from several threads: it draws in the order its encoders were made, not in the order they were filled.
    id<MTLRenderPipelineState> state = pipeline(sheet);
    constexpr NSUInteger count = 6;
    id<MTLTexture> image = target(64, 64);
    submit(^(id<MTLCommandBuffer> commands) {
        id<MTLParallelRenderCommandEncoder> parallel =
            [commands parallelRenderCommandEncoderWithDescriptor:passTo(image, MTLClearColorMake(9, 9, 9, 9))];
        require(parallel, @"no parallel encoder");
        NSMutableArray<id<MTLRenderCommandEncoder>> *encoders = [NSMutableArray array];
        for (NSUInteger i = 0; i < count; i++) [encoders addObject:[parallel renderCommandEncoder]];
        dispatch_group_t group = dispatch_group_create();
        for (NSUInteger i = 0; i < count; i++)
            dispatch_group_async(group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                usleep(useconds_t((count - i) * 2000));
                drawSheet(encoders[i], state, {i * 8, 0, 64 - i * 8, 64}, {float(i), 0, 0, 1});
                [encoders[i] endEncoding];
            });
        dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
        [parallel endEncoding];
    });
    expectPixels(image, @"overlapping draws", ^Color(int x, int) { return {fminf(float(x / 8), count - 1), 0, 0, 1}; });
}
