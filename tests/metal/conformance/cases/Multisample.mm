// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../Gpu.h"
#include "../expect/Raster.h"

using expect::Triangle;

namespace {

std::vector<NSUInteger> sampleCounts() {
    std::vector<NSUInteger> counts;
    for (NSUInteger count : {2, 4, 8})
        if ([device supportsTextureSampleCount:count]) counts.push_back(count);
    return counts;
}

// Half floats, which every device takes several samples of; the values below are exact in them.
id<MTLTexture> multisampled(NSUInteger width, NSUInteger height, NSUInteger samples, MTLPixelFormat format = MTLPixelFormatRGBA16Float) {
    MTLTextureDescriptor *descriptor = textureDescriptor(format, width, height);
    descriptor.textureType = MTLTextureType2DMultisample;
    descriptor.sampleCount = samples;
    id<MTLTexture> made = texture(descriptor);
    require(made.sampleCount == samples, @"asked for %lu samples, got %lu", samples, made.sampleCount);
    return made;
}

std::vector<MTLSamplePosition> positions(NSUInteger samples) {
    std::vector<MTLSamplePosition> places(samples);
    [device getDefaultSamplePositions:places.data() count:samples];
    return places;
}

// Each sample of a texture, in rows of width * samples.
std::vector<Color> samplesOf(id<MTLTexture> texture) {
    id<MTLComputePipelineState> reader = kernel(@R"metal(
kernel void run(texture2d_ms<float> image [[texture(0)]], device float4 *out [[buffer(0)]], uint2 at [[thread_position_in_grid]]) {
    uint samples = image.get_num_samples();
    for (uint i = 0; i < samples; i++) out[(at.y * image.get_width() + at.x) * samples + i] = image.read(at, i);
}
)metal");
    size_t count = texture.width * texture.height * texture.sampleCount;
    id<MTLBuffer> out = buffer(count * 16);
    dispatch(reader, MTLSizeMake(texture.width, texture.height, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setTexture:texture atIndex:0];
        [encoder setBuffer:out offset:0 atIndex:0];
    });
    return {contents<Color>(out), contents<Color>(out) + count};
}

const Triangle shape = {{{3.25, 2.5}, {30, 7.75}, {9.5, 29.25}}};

NSString *const drawShape = @R"metal(
vertex float4 v(uint id [[vertex_id]], constant float2 *points [[buffer(0)]]) { return place(points[id], 32); }
fragment float4 f() { return 1; }
)metal";

void drawTriangle(id<MTLRenderCommandEncoder> encoder, id<MTLRenderPipelineState> state) {
    Float2 points[3];
    for (size_t i = 0; i < 3; i++) points[i] = {float(shape[i].x), float(shape[i].y)};
    [encoder setRenderPipelineState:state];
    [encoder setVertexBytes:points length:sizeof points atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
}

id<MTLRenderPipelineState> sampling(NSString *source, NSUInteger samples, void (^configure)(MTLRenderPipelineDescriptor *) = nil) {
    return pipeline(source, ^(MTLRenderPipelineDescriptor *descriptor) {
        descriptor.rasterSampleCount = samples;
        descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
        if (configure) configure(descriptor);
    });
}

}  // namespace

CASE("msaa.counts") {
    // The Metal feature set tables give every GPU 1 and 4 samples; what the device names, count or format, it draws with.
    expect([device supportsTextureSampleCount:1] && [device supportsTextureSampleCount:4], @"1 or 4 samples are not supported");
    std::vector<MTLPixelFormat> formats = {MTLPixelFormatRGBA16Float};
    if (device.supports32BitMSAA) formats.push_back(MTLPixelFormatRGBA32Float);
    for (NSUInteger samples : sampleCounts())
        for (MTLPixelFormat format : formats) {
            if (samples == 8 && format == MTLPixelFormatRGBA32Float) {             // whose samples may be too large, which it has to say then
                MTLTextureDescriptor *descriptor = textureDescriptor(format, 32, 32, MTLTextureUsageRenderTarget);
                descriptor.textureType = MTLTextureType2DMultisample;
                descriptor.sampleCount = samples;
                descriptor.storageMode = MTLStorageModePrivate;
                if (![device newTextureWithDescriptor:descriptor]) continue;
            }
            id<MTLRenderPipelineState> state = sampling(drawShape, samples, ^(MTLRenderPipelineDescriptor *descriptor) {
                descriptor.colorAttachments[0].pixelFormat = format;
            });
            id<MTLTexture> image = multisampled(32, 32, samples, format);
            render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) { drawTriangle(encoder, state); });
            std::vector<Color> stored = samplesOf(image);
            expect(stored[(10 * 32 + 10) * samples + samples - 1][0] == 1 && stored[samples - 1][0] == 0, @"%lu samples of %s are not drawn",
                   samples, formatOf(format).name);
        }
}

CASE("msaa.coverage-and-resolve") {
    for (NSUInteger samples : sampleCounts()) {
        id<MTLRenderPipelineState> state = sampling(drawShape, samples);
        id<MTLTexture> image = multisampled(32, 32, samples), resolved = target(32, 32, MTLPixelFormatRGBA16Float);
        MTLRenderPassDescriptor *pass = passTo(image);
        pass.colorAttachments[0].storeAction = MTLStoreActionStoreAndMultisampleResolve;
        pass.colorAttachments[0].resolveTexture = resolved;
        render(pass, ^(id<MTLRenderCommandEncoder> encoder) { drawTriangle(encoder, state); });

        std::vector<MTLSamplePosition> places = positions(samples);
        std::vector<Color> stored = samplesOf(image);
        std::vector<float> coverage(32 * 32);
        int wrong = 0;
        for (size_t i = 0; i < stored.size(); i++) {
            size_t pixel = i / samples, sample = i % samples;
            bool want = covers(shape, {double(pixel % 32) + places[sample].x, double(pixel / 32) + places[sample].y});
            coverage[pixel] += float(want) / float(samples);
            wrong += stored[i][0] != float(want);
        }
        expect(!wrong, @"%lux: %d samples differ from the ones the triangle covers", samples, wrong);
        const std::vector<float> *share = &coverage;
        expectPixels(resolved, [NSString stringWithFormat:@"%lux resolved", samples], ^Color(int x, int y) {
            float c = (*share)[size_t(y * 32 + x)];
            return {c, c, c, c};
        }, 0.002f);
    }
}

CASE("msaa.resolve-only-what-is-asked") {
    // Resolving to one level and slice, with the samples thrown away.
    id<MTLRenderPipelineState> state = sampling(drawShape, 4);
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatRGBA16Float, 64, 64);
    descriptor.textureType = MTLTextureType2DArray;
    descriptor.arrayLength = 2;
    descriptor.mipmapLevelCount = 2;
    id<MTLTexture> resolved = texture(descriptor);
    std::vector<std::array<__fp16, 4>> sevens(64 * 64, {7, 7, 7, 7});
    for (NSUInteger slice = 0; slice < 2; slice++)
        for (NSUInteger level = 0; level < 2; level++) fill(resolved, sevens.data(), 8, level, slice);
    MTLRenderPassDescriptor *pass = passTo(multisampled(32, 32, 4), MTLClearColorMake(2, 2, 2, 2));
    pass.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    pass.colorAttachments[0].resolveTexture = resolved;
    pass.colorAttachments[0].resolveSlice = pass.colorAttachments[0].resolveLevel = 1;
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setScissorRect:{0, 0, 16, 32}];           // the right half is resolved too, from the clear
        drawTriangle(encoder, state);
    });
    std::vector<MTLSamplePosition> places = positions(4);
    const std::vector<MTLSamplePosition> *at = &places;
    expectPixels(colors(resolved, 1, 1), 32, @"the level asked for", ^Color(int x, int y) {
        float share = 0;
        for (MTLSamplePosition place : *at) share += x < 16 && covers(shape, {x + place.x, y + place.y}) ? 0.25f : 0;
        float value = 2 - share;
        return {value, value, value, value};
    }, 0.002f);
    for (NSUInteger other = 0; other < 3; other++)
        expectPixels(colors(resolved, other % 2, other / 2), other % 2 ? 32 : 64, @"another level", ^Color(int, int) { return {7, 7, 7, 7}; });
}

CASE("msaa.a-later-pass-loads-the-samples") {
    id<MTLRenderPipelineState> state = sampling(drawShape, 4);
    id<MTLTexture> image = multisampled(32, 32, 4), resolved = target(32, 32, MTLPixelFormatRGBA16Float);
    submit(^(id<MTLCommandBuffer> commands) {
        MTLRenderPassDescriptor *pass = passTo(image, MTLClearColorMake(0, 0, 0, 0));
        id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
        drawTriangle(encoder, state);
        [encoder endEncoding];
        pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        pass.colorAttachments[0].resolveTexture = resolved;
        [[commands renderCommandEncoderWithDescriptor:pass] endEncoding];
    });
    std::vector<MTLSamplePosition> places = positions(4);
    const std::vector<MTLSamplePosition> *at = &places;
    expectPixels(resolved, @"resolved by the second pass", ^Color(int x, int y) {
        float share = 0;
        for (MTLSamplePosition place : *at) share += covers(shape, {x + place.x, y + place.y}) ? 0.25f : 0;
        return {share, share, share, share};
    }, 0.002f);
}

CASE("msaa.sample-id-and-masks") {
    for (NSUInteger samples : sampleCounts()) {
        // One pipeline runs for each sample; the other keeps the samples its mask names.
        id<MTLRenderPipelineState> each = sampling(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f(uint sample [[sample_id]]) { return float4(sample, 0, 0, 1); }
)metal", samples);
        id<MTLRenderPipelineState> masked = sampling(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
struct Out {
    float4 color [[color(0)]];
    uint mask [[sample_mask]];
};
fragment Out f(float4 position [[position]]) { return {float4(1), uint(position.x)}; }
)metal", samples, ^(MTLRenderPipelineDescriptor *descriptor) { descriptor.colorAttachments[0].writeMask = MTLColorWriteMaskGreen; });
        id<MTLTexture> image = multisampled(16, 2, samples);
        render(passTo(image, MTLClearColorMake(0, 0, 0, 0)), ^(id<MTLRenderCommandEncoder> encoder) {
            for (id<MTLRenderPipelineState> state in @[each, masked]) {
                [encoder setRenderPipelineState:state];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
        });
        std::vector<Color> stored = samplesOf(image);
        for (size_t i = 0; i < stored.size(); i++) {
            size_t x = i / samples % 16, sample = i % samples;
            Color want = {float(sample), float(x >> sample & 1), 0, 1};
            if (stored[i] == want) continue;
            mismatch(@"%lux, sample %zu at x %zu is %@, not %@", samples, sample, x, text(stored[i]), text(want));
            break;
        }
    }
}

CASE("msaa.alpha-to-coverage-and-one") {
    id<MTLRenderPipelineState> state = sampling(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f(float4 position [[position]]) { return float4(1, 1, 1, uint(position.x) / 8 / 16.0); }
)metal", 4, ^(MTLRenderPipelineDescriptor *descriptor) {
        descriptor.alphaToCoverageEnabled = YES;
        descriptor.alphaToOneEnabled = YES;
    });
    id<MTLTexture> image = multisampled(17 * 8, 8, 4);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    std::vector<Color> stored = samplesOf(image);
    // Which alpha covers how many samples is the device's choice, and may differ from pixel to pixel, as long as it grows from none to
    // all over a square of pixels.
    float last = 0;
    for (size_t alpha = 0; alpha < 17; alpha++) {
        float covered = 0;
        for (size_t pixel = 0; pixel < 64; pixel++)
            for (size_t sample = 0; sample < 4; sample++) {
                Color value = stored[(pixel / 8 * 17 * 8 + alpha * 8 + pixel % 8) * 4 + sample];
                expect(value[3] == value[0], @"a covered sample has the alpha %g, not one", value[3]);
                covered += value[0];
            }
        expect(covered >= last, @"alpha %zu/16 covers %g of 256 samples, less than a lower alpha", alpha, covered);
        last = covered;
        if (alpha == 0) expect(covered == 0, @"alpha 0 covers %g samples", covered);
    }
    expect(last == 256, @"alpha 1 covers %g of 256 samples", last);
}

@protocol DepthResolving                               // the system asks this of a driver; the public header only names families
- (BOOL)supportsMSAADepthResolveFilter;
- (BOOL)supportsMSAAStencilResolveFilter;
@end

CASE("msaa.depth-and-stencil-resolve") {
    // Each sample of a pixel has a depth of its own, in an order that differs from pixel to pixel, and a stencil that names the sample.
    const id<DepthResolving> asked = (id<DepthResolving>)device;
    if (!asked.supportsMSAADepthResolveFilter || !asked.supportsMSAAStencilResolveFilter) refused(@"the filters are not supported");
    const auto code = [](NSUInteger x, NSUInteger y, NSUInteger sample, NSUInteger layer) { return (5 * x + 3 * y + 7 * sample + 9 * layer) % 16; };
    id<MTLLibrary> functions = library(@R"metal(
struct Vertex { float4 position [[position]]; uint layer [[render_target_array_index]]; };
vertex Vertex v(uint id [[vertex_id]], uint layer [[instance_id]]) { return {cover(id), layer}; }
struct Out { float depth [[depth(any)]]; uint mask [[sample_mask]]; };
fragment Out f(Vertex in [[stage_in]], constant uint &sample [[buffer(0)]]) {
    uint2 at = uint2(in.position.xy);
    return {float((5 * at.x + 3 * at.y + 7 * sample + 9 * in.layer) % 16 + 1) / 32, 1u << sample};
}
)metal");
    MTLStencilDescriptor *replace = [MTLStencilDescriptor new];
    replace.depthStencilPassOperation = MTLStencilOperationReplace;
    MTLDepthStencilDescriptor *both = [MTLDepthStencilDescriptor new];
    both.depthWriteEnabled = YES;
    both.frontFaceStencil = both.backFaceStencil = replace;
    id<MTLDepthStencilState> writes = [device newDepthStencilStateWithDescriptor:both];

    const struct Kind {
        MTLPixelFormat depth, stencil;
        NSUInteger layers;
        bool memoryless;
    } kinds[] = {{MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatDepth32Float_Stencil8, 2, false},
                 {MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatDepth32Float_Stencil8, 1, true},
                 {MTLPixelFormatDepth32Float, MTLPixelFormatStencil8, 1, true},
                 {MTLPixelFormatDepth16Unorm, MTLPixelFormatInvalid, 1, false}};
    constexpr NSUInteger side = 24;
    for (NSUInteger samples : sampleCounts())
        for (const Kind &kind : kinds) {
            const bool combined = kind.stencil == kind.depth;
            MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
            descriptor.rasterSampleCount = samples;
            descriptor.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
            descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatInvalid;
            descriptor.depthAttachmentPixelFormat = kind.depth;
            descriptor.stencilAttachmentPixelFormat = kind.stencil;
            id<MTLRenderPipelineState> state = pipeline(descriptor);
            // To the second level of the last layers of a texture.
            const auto drawnTo = [&](MTLPixelFormat format) {
                MTLTextureDescriptor *image = textureDescriptor(format, side, side, MTLTextureUsageRenderTarget);
                image.textureType = kind.layers > 1 ? MTLTextureType2DMultisampleArray : MTLTextureType2DMultisample;
                image.arrayLength = kind.layers;
                image.sampleCount = samples;
                if (kind.memoryless) image.storageMode = MTLStorageModeMemoryless;
                return texture(image);
            };
            const auto resolvedTo = [&](MTLPixelFormat format) {
                MTLTextureDescriptor *image = textureDescriptor(format, 2 * side, 2 * side);
                image.textureType = MTLTextureType2DArray;
                image.arrayLength = kind.layers + 1;
                image.mipmapLevelCount = 2;
                return texture(image);
            };
            for (auto filter : {MTLMultisampleDepthResolveFilterSample0, MTLMultisampleDepthResolveFilterMin, MTLMultisampleDepthResolveFilterMax})
                for (auto stencilFilter : {MTLMultisampleStencilResolveFilterSample0, MTLMultisampleStencilResolveFilterDepthResolvedSample}) {
                    id<MTLTexture> depth = resolvedTo(kind.depth), stencil = combined ? depth : kind.stencil ? resolvedTo(kind.stencil) : nil;
                    MTLRenderPassDescriptor *pass = withDepth([MTLRenderPassDescriptor renderPassDescriptor], drawnTo(kind.depth), 1);
                    pass.depthAttachment.storeAction = MTLStoreActionMultisampleResolve;
                    pass.depthAttachment.depthResolveFilter = filter;
                    if (stencil) {
                        pass.stencilAttachment.texture = combined ? pass.depthAttachment.texture : drawnTo(kind.stencil);
                        pass.stencilAttachment.storeAction = MTLStoreActionMultisampleResolve;
                        pass.stencilAttachment.stencilResolveFilter = stencilFilter;
                    }
                    pass.depthAttachment.resolveTexture = depth;
                    pass.stencilAttachment.resolveTexture = stencil;
                    pass.depthAttachment.resolveLevel = pass.stencilAttachment.resolveLevel = 1;
                    pass.depthAttachment.resolveSlice = pass.stencilAttachment.resolveSlice = 1;
                    if (kind.layers > 1) pass.renderTargetArrayLength = kind.layers;
                    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
                        [encoder setRenderPipelineState:state];
                        [encoder setDepthStencilState:writes];
                        for (uint32_t sample = 0; sample < samples; sample++) {
                            [encoder setStencilReferenceValue:sample + 1];
                            [encoder setFragmentBytes:&sample length:4 atIndex:0];
                            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:kind.layers];
                        }
                    });
                    for (NSUInteger layer = 0; layer < kind.layers; layer++) {
                        const MTLBlitOption only = combined ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone;
                        std::vector<float> depths(side * side);
                        if (kind.depth == MTLPixelFormatDepth16Unorm)
                            std::ranges::transform(read<uint16_t>(depth, 1, layer + 1), depths.begin(), [](uint16_t value) { return value / 65535.f; });
                        else depths = read<float>(depth, 1, layer + 1, only);
                        const MTLBlitOption other = combined ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionNone;
                        const std::vector<uint8_t> stencils = stencil ? read<uint8_t>(stencil, 1, layer + 1, other) : std::vector<uint8_t>();
                        int wrongDepths = 0, wrongStencils = 0;
                        for (NSUInteger i = 0; i < side * side; i++) {
                            NSUInteger picked = 0;
                            const auto codeOf = [&](NSUInteger sample) { return code(i % side, i / side, sample, layer); };
                            for (NSUInteger sample = 1; sample < samples; sample++)
                                if ((filter == MTLMultisampleDepthResolveFilterMin && codeOf(sample) < codeOf(picked)) ||
                                    (filter == MTLMultisampleDepthResolveFilterMax && codeOf(sample) > codeOf(picked))) picked = sample;
                            wrongDepths += fabsf(depths[i] - float(codeOf(picked) + 1) / 32) > (kind.depth == MTLPixelFormatDepth16Unorm ? 1.5f / 65535 : 0);
                            const bool follows = stencilFilter == MTLMultisampleStencilResolveFilterDepthResolvedSample;
                            if (stencil) wrongStencils += stencils[i] != (follows ? picked : 0) + 1;
                        }
                        expect(!wrongDepths && !wrongStencils, @"%lux, formats %lu and %lu, layer %lu, filters %lu and %lu: %d depths and %d stencils are wrong",
                               samples, kind.depth, kind.stencil, layer, filter, stencilFilter, wrongDepths, wrongStencils);
                    }
                }
        }
}

CASE("msaa.positions-of-the-program") {
    if (!device.programmableSamplePositionsSupported) refused(@"programmableSamplePositionsSupported is NO");
    // On a grid of sixteenths, where every GPU can put a sample; and at their usual places again in the pass that follows.
    for (NSUInteger samples : sampleCounts()) {
        std::vector<MTLSamplePosition> places;
        for (NSUInteger i = 0; i < samples; i++) places.push_back(MTLSamplePositionMake(float((i * 5 + 1) % 16) / 16, float((i * 11 + 2) % 16) / 16));
        id<MTLRenderPipelineState> state = sampling(drawShape, samples);
        std::vector<id<MTLTexture>> images;
        for (int i = 0; i < 2; i++) images.push_back(multisampled(32, 32, samples));
        submit(^(id<MTLCommandBuffer> commands) {
            for (size_t usual = 0; usual < 2; usual++) {
                MTLRenderPassDescriptor *pass = passTo(images[usual]);
                if (!usual) [pass setSamplePositions:places.data() count:samples];
                id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
                drawTriangle(encoder, state);
                [encoder endEncoding];
            }
        });
        for (size_t usual = 0; usual < 2; usual++) {
            const std::vector<Color> stored = samplesOf(images[usual]);
            if (usual) places = positions(samples);
            int wrong = 0;
            for (size_t i = 0; i < stored.size(); i++) {
                const MTLSamplePosition place = places[i % samples];
                const size_t pixel = i / samples;
                wrong += stored[i][0] != float(covers(shape, {double(pixel % 32) + place.x, double(pixel / 32) + place.y}));
            }
            expect(!wrong, @"%lux: %d of %zu samples are not where %@", samples, wrong, stored.size(),
                   usual ? @"they usually are, after a pass that put them elsewhere" : @"the pass put them");
        }
    }
}

// A function that asks where in the pixel to interpolate, first with the samples where the pass puts them, then at their usual places.
CASE("msaa.interpolants") {
    if (!device.supportsPullModelInterpolation) refused(@"supportsPullModelInterpolation is NO");
    static constexpr std::array<double, 3> w = {1, 3, 2}, value = {10, 20, 50}, even = {1, 1, 1};
    for (NSUInteger samples : sampleCounts()) {
        id<MTLRenderPipelineState> state = sampling(@R"metal(
struct Out {
    float4 position [[position]];
    float curved, straight;
};
struct In {
    float4 position [[position]];
    interpolant<float, interpolation::perspective> curved;
    interpolant<float, interpolation::no_perspective> straight;
};
vertex Out v(uint id [[vertex_id]], constant float4 *corners [[buffer(0)]]) {
    float4 corner = corners[id];
    return {place(corner.xy, 32, 0.5, corner.z), corner.w, corner.w};
}
fragment float4 f(In in [[stage_in]], uint sample [[sample_id]]) {
    uint other = (sample + 1) % get_num_samples();
    float2 where = get_sample_position(other);
    float moved = 0;
    if (uint(in.position.x) % 2) moved = in.curved.interpolate_at_offset(where);     // where half of each quad does not come
    return float4(in.curved.interpolate_at_sample(other), in.straight.interpolate_at_sample(other), moved, where.x * 16 + where.y * 256);
}
)metal", samples);
        std::vector<Color> corners;
        for (size_t i = 0; i < 3; i++) corners.push_back({float(shape[i].x), float(shape[i].y), float(w[i]), float(value[i])});
        for (bool usual : {false, true}) {
            std::vector<MTLSamplePosition> places = positions(samples);
            id<MTLTexture> image = multisampled(32, 32, samples);
            MTLRenderPassDescriptor *pass = passTo(image);
            if (!usual) {
                if (!device.programmableSamplePositionsSupported) continue;
                for (NSUInteger i = 0; i < samples; i++) places[i] = MTLSamplePositionMake(float((i * 5 + 1) % 16) / 16, float((i * 11 + 2) % 16) / 16);
                [pass setSamplePositions:places.data() count:samples];
            }
            render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
                [encoder setRenderPipelineState:state];
                [encoder setVertexBytes:corners.data() length:corners.size() * sizeof(Color) atIndex:0];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            });
            const std::vector<Color> stored = samplesOf(image);
            int wrong = 0;
            NSString *first;
            for (size_t i = 0; i < stored.size(); i++) {
                const size_t sample = i % samples, x = i / samples % 32, y = i / samples / 32;
                const MTLSamplePosition here = places[sample], other = places[(sample + 1) % samples];
                Color want = {0, 0, 0, 0};
                if (covers(shape, {x + double(here.x), y + double(here.y)})) {
                    const expect::Position there = {x + double(other.x), y + double(other.y)};
                    const float curved = float(interpolate(shape, w, value, there));
                    want = {curved, float(interpolate(shape, even, value, there)), x % 2 ? curved : 0, other.x * 16 + other.y * 256};
                }
                if (!near(stored[i], want, 0.06f) && !wrong++)
                    first = [NSString stringWithFormat:@"sample %zu at %zu, %zu has %@, not %@", sample, x, y, text(stored[i]), text(want)];
            }
            expect(!wrong, @"%lux, %s positions: %d of %zu samples are wrong, %@", samples, usual ? "usual" : "the program's", wrong, stored.size(), first);
        }
    }
}
