// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../Gpu.h"
#include "../expect/OutputMerger.h"
#include "../expect/Raster.h"

static_assert(MTLBlendFactorOneMinusSource1Alpha == expect::blendFactors - 1 && MTLBlendOperationMax == expect::blendOperations - 1);

namespace {

// One column of the image for each pair of source and destination.
const expect::BlendInput inputs[] = {
    {{0.2, 0.4, 0.6, 0.8}, {0.1, 0.9, 0.5, 0.3}, {0.4, 0.2, 1, 0.6}, {}},
    {{1, 0, 0.2, 0.4}, {1, 1, 0, 0.6}, {0, 1, 0.8, 0.2}, {}},
    {{0.6, 0.6, 0.6, 0}, {0.2, 0.4, 0.8, 1}, {0.2, 0.4, 0.6, 1}, {}},
    {{0.8, 1, 0, 1}, {0, 0.2, 0.4, 0}, {1, 0.8, 0.2, 0}, {}},
};
constexpr std::array<double, 4> constantColor = {0.4, 0.8, 0.2, 0.6};
constexpr NSUInteger columns = std::size(inputs);

NSString *const sources = @R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
struct Out {
    float4 color [[color(0), index(0)]];
    float4 second [[color(0), index(1)]];
};
fragment Out f(float4 position [[position]], constant float4 *colors [[buffer(0)]]) {
    uint column = position.x;
    return {colors[column * 2], colors[column * 2 + 1]};
}
)metal";

void apply(const expect::BlendState &state, MTLRenderPipelineColorAttachmentDescriptor *color) {
    color.blendingEnabled = YES;
    color.sourceRGBBlendFactor = MTLBlendFactor(state.sourceColor);
    color.destinationRGBBlendFactor = MTLBlendFactor(state.destinationColor);
    color.rgbBlendOperation = MTLBlendOperation(state.colorOperation);
    color.sourceAlphaBlendFactor = MTLBlendFactor(state.sourceAlpha);
    color.destinationAlphaBlendFactor = MTLBlendFactor(state.destinationAlpha);
    color.alphaBlendOperation = MTLBlendOperation(state.alphaOperation);
}

// Every factor on either side, every operation, and alpha apart from colour.
std::vector<expect::BlendState> sampledStates() {
    std::vector<expect::BlendState> states;
    for (unsigned factor = 0; factor < expect::blendFactors; factor++) {
        unsigned other = (factor * 7 + 3) % expect::blendFactors;
        states.push_back({factor, 1, 0, factor, 1, 0});
        states.push_back({0, factor, 0, 0, factor, 0});
        states.push_back({factor, other, factor % 3, other, factor, (factor + 1) % 3});
    }
    for (unsigned operation = 0; operation < expect::blendOperations; operation++) {
        states.push_back({4, 5, operation, 1, 5, operation});
        states.push_back({1, 1, operation, 1, 1, (operation + 1) % expect::blendOperations});
    }
    return states;
}

void expectBlending(MTLPixelFormat format, double tolerance) {
    std::vector<float> shaded;
    for (const expect::BlendInput &input : inputs) {
        shaded.insert(shaded.end(), input.source.begin(), input.source.end());
        shaded.insert(shaded.end(), input.source1.begin(), input.source1.end());
    }
    id<MTLBuffer> source = buffer(shaded);
    const expect::Format &layout = formatOf(format);
    std::vector<uint8_t> destination(columns * layout.bytes);
    for (size_t i = 0; i < columns; i++) {
        expect::Texel texel = inputs[i].destination;
        if (layout.kind == expect::Kind::Float)            // to values a half holds
            for (double &channel : texel) channel = std::round(channel * 1024) / 1024;
        encode(layout, texel, &destination[i * layout.bytes]);
    }
    id<MTLLibrary> functions = library(sources);
    for (const expect::BlendState &state : sampledStates()) {
        MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
        descriptor.colorAttachments[0].pixelFormat = format;
        apply(state, descriptor.colorAttachments[0]);
        id<MTLRenderPipelineState> blending = pipeline(descriptor);
        id<MTLTexture> image = target(columns, 1, format);
        fill(image, destination.data(), layout.bytes);
        MTLRenderPassDescriptor *pass = passTo(image);
        pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
        render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder setRenderPipelineState:blending];
            [encoder setBlendColorRed:float(constantColor[0]) green:float(constantColor[1]) blue:float(constantColor[2])
                                alpha:float(constantColor[3])];
            [encoder setFragmentBuffer:source offset:0 atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        });
        std::vector<Color> drawn = colors(image);
        for (size_t i = 0; i < columns; i++) {
            expect::BlendInput input = inputs[i];
            input.constant = constantColor;
            input.destination = decode(layout, &destination[i * layout.bytes]);
            std::array<double, 4> want = blend(state, input);
            Color expected;
            for (size_t c = 0; c < 4; c++)
                expected[c] = float(layout.kind == expect::Kind::Unorm ? std::clamp(want[c], 0., 1.) : want[c]);
            if (near(drawn[i], expected, float(tolerance))) continue;
            mismatch(@"%s, factors %u %u / %u %u, operations %u %u: %@, not %@", layout.name, state.sourceColor, state.destinationColor,
                     state.sourceAlpha, state.destinationAlpha, state.colorOperation, state.alphaOperation, text(drawn[i]), text(expected));
            break;
        }
    }
}

}  // namespace

CASE("blend.factors-unorm", 90) { expectBlending(MTLPixelFormatRGBA8Unorm, 1.51 / 255); }
CASE("blend.factors-float", 90) { expectBlending(MTLPixelFormatRGBA16Float, 0.003); }

CASE("blend.write-masks") {
    id<MTLLibrary> functions = library(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f() { return float4(1, 2, 3, 4); }
)metal");
    for (NSUInteger mask = 0; mask < 16; mask++) {
        MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
        descriptor.colorAttachments[0].writeMask = MTLColorWriteMask(mask);
        id<MTLRenderPipelineState> state = pipeline(descriptor);
        id<MTLTexture> image = target(2, 2);
        render(passTo(image, MTLClearColorMake(9, 9, 9, 9)), ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder setRenderPipelineState:state];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        });
        expectPixels(image, [NSString stringWithFormat:@"mask %#lx", mask], ^Color(int, int) {
            return {mask & MTLColorWriteMaskRed ? 1.f : 9, mask & MTLColorWriteMaskGreen ? 2.f : 9, mask & MTLColorWriteMaskBlue ? 3.f : 9,
                    mask & MTLColorWriteMaskAlpha ? 4.f : 9};
        });
    }
}

CASE("blend.srgb-is-linear") {
    // Blending into an sRGB image mixes the light, not the stored numbers.
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f() { return float4(1, 0, 0.5, 0.5); }
)metal", ^(MTLRenderPipelineDescriptor *descriptor) {
        descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm_sRGB;
        apply({4, 5, 0, 1, 0, 0}, descriptor.colorAttachments[0]);
    });
    id<MTLTexture> image = target(4, 4, MTLPixelFormatRGBA8Unorm_sRGB);
    render(passTo(image, MTLClearColorMake(0, 1, 0.25, 1)), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    expectPixels(image, @"half and half", ^Color(int, int) { return {0.5, 0.5, 0.375, 0.5}; }, 0.006f);
}

CASE("blend.eight-attachments") {
    struct {
        MTLPixelFormat format;
        expect::BlendState blend;
        MTLColorWriteMask mask;
        Color want;
    } targets[] = {
        {MTLPixelFormatRGBA8Unorm, {1, 1, 0, 1, 1, 0}, MTLColorWriteMaskAll, {0.6f, 0.6f, 0.6f, 0.6f}},
        {MTLPixelFormatBGRA8Unorm, {1, 0, 0, 1, 0, 0}, MTLColorWriteMaskAll, {0.4f, 0.4f, 0.4f, 0.4f}},
        {MTLPixelFormatRGBA16Float, {0, 1, 0, 0, 1, 0}, MTLColorWriteMaskAll, {0.2f, 0.2f, 0.2f, 0.2f}},
        {MTLPixelFormatR32Float, {1, 1, 2, 1, 1, 2}, MTLColorWriteMaskAll, {-0.2f, 0, 0, 1}},
        {MTLPixelFormatRG16Float, {1, 1, 0, 1, 1, 0}, MTLColorWriteMaskRed, {0.6f, 0.2f, 0, 1}},
        {MTLPixelFormatRGB10A2Unorm, {1, 1, 4, 1, 1, 3}, MTLColorWriteMaskAll, {0.4f, 0.4f, 0.4f, 1 / 3.f}},
        {MTLPixelFormatRGBA32Float, {1, 1, 0, 1, 1, 0}, MTLColorWriteMaskBlue, {0.2f, 0.2f, 0.6f, 0.2f}},
        {MTLPixelFormatR8Unorm, {1, 1, 0, 1, 1, 0}, MTLColorWriteMaskNone, {0.2f, 0, 0, 1}},
    };
    NSMutableString *source = [NSMutableString stringWithString:@"vertex float4 v(uint id [[vertex_id]]) { return cover(id); }\nstruct Out {\n"];
    for (int i = 0; i < 8; i++) [source appendFormat:@"float4 c%d [[color(%d)]];\n", i, i];
    [source appendString:@"};\nfragment Out f() { float4 c = 0.4; return {c, c, c, c, c, c, c, c}; }\n"];
    MTLRenderPipelineDescriptor *descriptor = renderDescriptor(library(source));
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    std::vector<id<MTLTexture>> images;
    for (NSUInteger i = 0; i < 8; i++) {
        descriptor.colorAttachments[i].pixelFormat = targets[i].format;
        descriptor.colorAttachments[i].writeMask = targets[i].mask;
        apply(targets[i].blend, descriptor.colorAttachments[i]);
        images.push_back(target(20, 12, targets[i].format));
        pass.colorAttachments[i].texture = images[i];
        pass.colorAttachments[i].loadAction = MTLLoadActionClear;
        pass.colorAttachments[i].storeAction = MTLStoreActionStore;
        pass.colorAttachments[i].clearColor = MTLClearColorMake(0.2, 0.2, 0.2, 0.2);
    }
    id<MTLRenderPipelineState> state = pipeline(descriptor);
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    for (size_t i = 0; i < 8; i++) {
        Color want = targets[i].want;
        expectPixels(images[i], [NSString stringWithFormat:@"attachment %zu, %s", i, formatOf(targets[i].format).name],
                     ^Color(int, int) { return want; }, 0.005f);
    }
}

CASE("blend.read-the-attachment") {
    // A fragment function that takes [[color(n)]] sees what earlier draws of the pass left, in order, also within one draw.
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id % 3); }
struct Pixel {
    float4 a [[color(0)]];
    float4 b [[color(1)]];
};
fragment Pixel f(Pixel old, constant float &added [[buffer(0)]]) { return {old.a * 2 + added, float4(old.a.x, old.b.xyz)}; }
)metal", ^(MTLRenderPipelineDescriptor *descriptor) { descriptor.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA32Float; });
    id<MTLTexture> a = target(33, 17), b = target(33, 17);
    MTLRenderPassDescriptor *pass = passTo(a, MTLClearColorMake(1, 2, 3, 4));
    pass.colorAttachments[1].texture = b;
    pass.colorAttachments[1].loadAction = MTLLoadActionClear;
    pass.colorAttachments[1].storeAction = MTLStoreActionStore;
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        for (float added : {1.f, 10.f}) {
            [encoder setFragmentBytes:&added length:4 atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
    });
    // Four layers: x -> 2x + 1, twice, then 2x + 10, twice.
    expectPixels(a, @"values", ^Color(int, int) { return {16 + 12 + 30, 32 + 12 + 30, 48 + 12 + 30, 64 + 12 + 30}; });
    expectPixels(b, @"history", ^Color(int, int) { return {24, 7, 3, 1}; });
}

CASE("blend.read-what-another-pipeline-drew") {
    // How paths are drawn: their triangles add up in one attachment, and a function that takes it as [[color(n)]] moves the sum on to
    // another and clears it for the next path.
    NSString *const triangles = @R"metal(
vertex float4 v(uint id [[vertex_id]], constant uint &first [[buffer(0)]]) {
    return float4(fract(float(first + id) * float2(0.7548777, 0.5698403)) * 3 - 1.5, 0, 1);   // spread evenly
}
fragment float4 f() { return 1; }
)metal";
    NSString *const collect = @R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
struct Pixel {
    float4 coverage [[color(0)]];
    float4 sum [[color(1)]];
};
fragment Pixel f(Pixel old) { return {float4(0), old.sum + old.coverage}; }
)metal";
    constexpr uint32_t size = 160, paths = 100, vertices = 20 * 3;   // no sum past 2000, where a half ends to count
    void (^configure)(MTLRenderPipelineDescriptor *, bool) = ^(MTLRenderPipelineDescriptor *descriptor, bool adds) {
        descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatR16Float;
        descriptor.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA32Float;
        if (!adds) return;
        descriptor.colorAttachments[0].blendingEnabled = YES;
        descriptor.colorAttachments[0].sourceRGBBlendFactor = descriptor.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        descriptor.colorAttachments[1].writeMask = MTLColorWriteMaskNone;
    };
    id<MTLRenderPipelineState> path = pipeline(triangles, ^(MTLRenderPipelineDescriptor *descriptor) { configure(descriptor, true); });
    id<MTLRenderPipelineState> next = pipeline(collect, ^(MTLRenderPipelineDescriptor *descriptor) { configure(descriptor, false); });
    // Moved on after every path, and once after all of them.
    std::vector<Color> sums[2];
    for (bool once : {false, true}) {
        id<MTLTexture> coverage = target(size, size, MTLPixelFormatR16Float), sum = target(size, size);
        MTLRenderPassDescriptor *pass = passTo(coverage);
        pass.colorAttachments[1].texture = sum;
        pass.colorAttachments[1].loadAction = MTLLoadActionClear;
        pass.colorAttachments[1].storeAction = MTLStoreActionStore;
        pass.colorAttachments[1].clearColor = MTLClearColorMake(0, 0, 0, 0);
        // Again and again, because a pass moves to tile memory once a few of its kind have shown how much they draw.
        for (int turn = 0; turn < 10; turn++) render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
            for (uint32_t i = 0; i < paths; i++) {
                const uint32_t first = i * vertices;
                [encoder setRenderPipelineState:path];
                [encoder setVertexBytes:&first length:4 atIndex:0];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:vertices];
                if (once && i + 1 < paths) continue;
                [encoder setRenderPipelineState:next];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
        });
        sums[once] = colors(sum);
    }
    size_t wrong = 0;
    for (size_t i = 0; i < sums[0].size(); i++) wrong += sums[0][i][0] != sums[1][i][0];
    require(!wrong, @"%zu of %zu pixels miss some of what was drawn before the function read them", wrong, sums[0].size());
    require(std::ranges::any_of(sums[1], [](const Color &color) { return color[0] > paths; }), @"nothing overlaps");
}

namespace {

// Draws TRIANGLES over WIDTH x HEIGHT pixels, each fragment of which reads a word of its pixel's and writes it back changed by the triangle's
// number: what is left in a buffer or a texture tells the order of all of them, and each read that misses a write loses one. With COLOR the
// pass has an attachment, that is drawn in tiles where it does not fit into one.
std::vector<uint32_t> historyOf(const std::vector<Float2> &corners, NSUInteger width, NSUInteger height, bool inTexture, bool color, bool ordered) {
    NSString *chosen = [NSString stringWithFormat:@"#define IN_TURN %s\n#define IN_TEXTURE %d\n", ordered ? "raster_order_group(0)" : "", inTexture];
    MTLRenderPipelineDescriptor *descriptor = renderDescriptor(library([chosen stringByAppendingString:@R"metal(
vertex float4 v(uint id [[vertex_id]], constant float2 *corners [[buffer(0)]], constant float2 &extent [[buffer(1)]]) { return place(corners[id], extent); }
#if IN_TEXTURE
fragment float4 f(float4 position [[position]], uint number [[primitive_id]], texture2d<uint, access::read_write> history [[texture(0), IN_TURN]]) {
    uint2 at = uint2(position.xy);
    history.write(uint4(history.read(at).x * 3 + number + 1), at);
    return float4(number);
}
#else
fragment float4 f(float4 position [[position]], uint number [[primitive_id]], device uint *history [[buffer(0), IN_TURN]],
                  constant float2 &extent [[buffer(1)]]) {
    device uint &one = history[uint(position.y) * uint(extent.x) + uint(position.x)];
    one = one * 3 + number + 1;
    return float4(number);
}
#endif
)metal"]));
    if (!color) descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatInvalid;
    id<MTLRenderPipelineState> state = pipeline(descriptor);
    id<MTLBuffer> words = buffer(width * height * 4);
    id<MTLTexture> image = texture(textureDescriptor(MTLPixelFormatR32Uint, width, height, anyUse));
    fill(image, words.contents, 4);
    MTLRenderPassDescriptor *pass = color ? passTo(target(width, height)) : [MTLRenderPassDescriptor renderPassDescriptor];
    pass.renderTargetWidth = width;
    pass.renderTargetHeight = height;
    pass.defaultRasterSampleCount = 1;
    const Float2 extent = {float(width), float(height)};
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setVertexBuffer:buffer(corners) offset:0 atIndex:0];
        [encoder setVertexBytes:&extent length:sizeof extent atIndex:1];
        [encoder setFragmentBytes:&extent length:sizeof extent atIndex:1];
        [encoder setFragmentBuffer:words offset:0 atIndex:0];
        [encoder setFragmentTexture:image atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:corners.size()];
    });
    if (inTexture) return read<uint32_t>(image);
    return {contents<uint32_t>(words), contents<uint32_t>(words) + width * height};
}

}  // namespace

CASE("blend.raster-order", 60) {
    if (!device.rasterOrderGroupsSupported) refused(@"rasterOrderGroupsSupported is NO");
    // Triangles of all sizes across a small picture; and large ones across one of several tiles, 32 MB of colour.
    std::mt19937 random(31);
    std::vector<Float2> scattered, whole;
    for (int i = 0; i < 400 * 3; i++) scattered.push_back({float(random() % 640) / 4 - 16, float(random() % 640) / 4 - 16});
    for (int i = 0; i < 24; i++) whole.insert(whole.end(), {{0, 0}, {4096, 0}, {0, 2048}});
    const struct Scene {
        const std::vector<Float2> &corners;
        NSUInteger width, height;
    } scenes[] = {{scattered, 128, 128}, {whole, 2048, 1024}};
    for (const Scene &scene : scenes) {
        std::vector<uint32_t> want(scene.width * scene.height);
        for (size_t number = 0; number < scene.corners.size() / 3; number++) {
            expect::Triangle triangle;
            for (size_t i = 0; i < 3; i++) triangle[i] = {scene.corners[number * 3 + i][0], scene.corners[number * 3 + i][1]};
            for (size_t i = 0; i < want.size(); i++)
                if (covers(triangle, {double(i % scene.width) + 0.5, double(i / scene.width) + 0.5})) want[i] = want[i] * 3 + uint32_t(number) + 1;
        }
        for (bool inTexture : {false, true})
            for (bool color : {false, true})
                for (bool ordered : {false, true}) {
                    const std::vector<uint32_t> got = historyOf(scene.corners, scene.width, scene.height, inTexture, color, ordered);
                    size_t wrong = 0;
                    for (size_t i = 0; i < want.size(); i++) wrong += got[i] != want[i];
                    NSString *what = [NSString stringWithFormat:@"%lux%lu, in a %@, with%@ an attachment", scene.width, scene.height,
                                                                inTexture ? @"texture" : @"buffer", color ? @"" : @"out"];
                    if (ordered) expect(!wrong, @"%@: %zu of %zu pixels ran out of order", what, wrong, want.size());
                    else NSLog(@"%@: %zu pixels go wrong without an order", what, wrong);          // none would mean that this shows nothing
                }
    }
}

CASE("blend.copied-while-drawn", 60) {
    // As Core Animation rounds corners: a fragment function that only reads its attachment writes that to a texture, the next draw covers
    // the place, and one that reads the attachment as well puts the corners back from the texture, each fragment from where the copy's at
    // its pixel wrote. The next pass reads the texture too.
    NSString *source = @R"metal(
vertex float4 v(uint id [[vertex_id]], constant float2 *corners [[buffer(0)]], constant float2 &extent [[buffer(1)]]) { return place(corners[id], extent); }
float4 painted(uint2 at) { return float4(at.x % 251, at.y % 241, (at.x + at.y) % 239, 255) / 255; }
fragment float4 paint(float4 position [[position]]) { return painted(uint2(position.xy)); }
fragment float4 cover(float4 position [[position]]) { return 1; }
fragment void copy(float4 position [[position]], float4 below [[color(0)]], texture2d<float, access::write> to [[texture(3), raster_order_group(0)]],
                   constant int2 &by [[buffer(0)]]) {
    to.write(below, uint2(int2(position.xy) + by));
}
fragment float4 back(float4 position [[position]], float4 below [[color(0)]], texture2d<float> from [[texture(3)]], constant int2 &by [[buffer(0)]]) {
    return mix(below, from.read(uint2(int2(position.xy) + by)), 0.5);
}
fragment float4 show(float4 position [[position]], texture2d<float> from [[texture(0)]]) { return from.read(uint2(position.xy)); }
)metal";
    id<MTLLibrary> functions = library(source);
    const auto drawing = [&](NSString *name, MTLPixelFormat format) {
        MTLRenderPipelineDescriptor *descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = function(functions, @"v");
        descriptor.fragmentFunction = function(functions, name);
        descriptor.colorAttachments[0].pixelFormat = format;
        return pipeline(descriptor);
    };
    const struct Scene {
        NSUInteger width, height;
        float left, top, right, bottom;                    // of what is copied
        int x, y;                                          // how far away it is written
    } scenes[] = {{256, 128, 5, 3, 151, 61, 0, 0}, {256, 128, 37, 18, 202, 111, -30, -11}, {2400, 1500, 33, 21, 2303, 1407, 0, 0},
                  {2400, 1500, 415, 301, 1933, 702, 7, 5}};
    for (MTLPixelFormat format : {MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGBA16Float})
        for (const Scene &scene : scenes)
            for (bool cleared : {false, true}) {
                id<MTLRenderPipelineState> paint = drawing(@"paint", format), copy = drawing(@"copy", format), cover = drawing(@"cover", format);
                id<MTLRenderPipelineState> back = drawing(@"back", format), show = drawing(@"show", MTLPixelFormatRGBA32Float);
                id<MTLTexture> picture = target(scene.width, scene.height, format), shown = target(scene.width, scene.height);
                id<MTLTexture> copied = texture(textureDescriptor(format, scene.width, scene.height, anyUse));
                const Float2 extent = {float(scene.width), float(scene.height)};
                const auto rectangle = [&](id<MTLRenderCommandEncoder> encoder, id<MTLRenderPipelineState> state, float x0, float y0, float x1, float y1) {
                    const Float2 corners[] = {{x0, y0}, {x1, y0}, {x0, y1}, {x1, y1}};
                    [encoder setRenderPipelineState:state];
                    [encoder setVertexBytes:corners length:sizeof corners atIndex:0];
                    [encoder setVertexBytes:&extent length:sizeof extent atIndex:1];
                    [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                };
                submit(^(id<MTLCommandBuffer> commands) {
                    if (cleared) [[commands renderCommandEncoderWithDescriptor:passTo(copied, MTLClearColorMake(0, 1, 0, 1))] endEncoding];
                    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:passTo(picture)];
                    rectangle(encoder, paint, 0, 0, extent[0], extent[1]);
                    const int by[] = {scene.x, scene.y};
                    [encoder setFragmentBytes:by length:sizeof by atIndex:0];
                    [encoder setFragmentTexture:copied atIndex:3];
                    rectangle(encoder, copy, scene.left, scene.top, scene.right, scene.bottom);
                    rectangle(encoder, cover, scene.left, scene.top, scene.right, scene.bottom);
                    rectangle(encoder, back, scene.left, scene.top, scene.right, scene.bottom);
                    [encoder endEncoding];
                    encoder = [commands renderCommandEncoderWithDescriptor:passTo(shown)];
                    [encoder setFragmentTexture:copied atIndex:0];
                    rectangle(encoder, show, 0, 0, extent[0], extent[1]);
                    [encoder endEncoding];
                });
                const std::vector<Color> kept = colors(shown), drawn = colors(picture);
                size_t lost = 0, wrong = 0;
                for (int y = 0; y < int(scene.height); y++)
                    for (int x = 0; x < int(scene.width); x++) {
                        const bool inside = x + 0.5 > scene.left && x + 0.5 < scene.right && y + 0.5 > scene.top && y + 0.5 < scene.bottom;
                        const Color painted = {x % 251 / 255.f, y % 241 / 255.f, (x + y) % 239 / 255.f, 1};
                        const Color want = inside ? Color{(1 + painted[0]) / 2, (1 + painted[1]) / 2, (1 + painted[2]) / 2, 1} : painted;
                        const Color &got = drawn[y * scene.width + x];
                        if (!near(got, want, 0.004) && !wrong++) mismatch(@"(%d, %d) is %@, not %@", x, y, text(got), text(want));
                        if (inside && !near(kept[(y + scene.y) * scene.width + x + scene.x], painted, 0.002)) lost++;
                    }
                expect(!wrong && !lost, @"%s %lux%lu, %@: %zu pixels are wrong, and %zu of the copy", formatOf(format).name, scene.width, scene.height,
                       cleared ? @"cleared" : @"new", wrong, lost);
            }
}
