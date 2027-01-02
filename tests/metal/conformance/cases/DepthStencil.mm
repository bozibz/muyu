// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../Gpu.h"
#include "../expect/OutputMerger.h"

namespace {

NSString *const sheet = @R"metal(
vertex float4 v(uint id [[vertex_id]], constant float &depth [[buffer(0)]]) { return cover(id, depth); }
fragment float4 f() { return 1; }
)metal";

id<MTLRenderPipelineState> sheetPipeline(MTLPixelFormat depth, MTLPixelFormat stencil, NSString *source = sheet) {
    return pipeline(source, ^(MTLRenderPipelineDescriptor *descriptor) {
        descriptor.depthAttachmentPixelFormat = depth;
        descriptor.stencilAttachmentPixelFormat = stencil;
    });
}

// Every texel of a depth or stencil texture, as a shader reads it.
std::vector<uint32_t> sampled(id<MTLTexture> texture, bool stencil) {
    static id<MTLLibrary> readers = library(@R"metal(
kernel void readDepth(depth2d<float> image [[texture(0)]], device uint *out [[buffer(0)]], uint2 at [[thread_position_in_grid]]) {
    out[at.y * image.get_width() + at.x] = as_type<uint>(image.read(at));
}
kernel void readStencil(texture2d<uint> image [[texture(0)]], device uint *out [[buffer(0)]], uint2 at [[thread_position_in_grid]]) {
    out[at.y * image.get_width() + at.x] = image.read(at).x;
}
)metal");
    id<MTLBuffer> out = buffer(texture.width * texture.height * 4);
    dispatch(kernel(readers, stencil ? @"readStencil" : @"readDepth"), MTLSizeMake(texture.width, texture.height, 1),
             ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setTexture:texture atIndex:0];
        [encoder setBuffer:out offset:0 atIndex:0];
    });
    return {contents<uint32_t>(out), contents<uint32_t>(out) + texture.width * texture.height};
}

const expect::StencilState stencilStates[] = {
    {7, 0, 0, 2, 0xff, 0xff}, {3, 1, 3, 4, 0xff, 0xff}, {2, 5, 6, 7, 0x0f, 0xff}, {5, 6, 5, 3, 0xff, 0x3c},
    {0, 7, 0, 0, 0xff, 0xff}, {6, 4, 2, 1, 0xf0, 0xf0}, {1, 2, 7, 5, 0x3f, 0xff}, {4, 3, 4, 6, 0xff, 0x0f},
};

MTLStencilDescriptor *stencilDescriptor(const expect::StencilState &state) {
    MTLStencilDescriptor *descriptor = [MTLStencilDescriptor new];
    descriptor.stencilCompareFunction = MTLCompareFunction(state.function);
    descriptor.stencilFailureOperation = MTLStencilOperation(state.stencilFailure);
    descriptor.depthFailureOperation = MTLStencilOperation(state.depthFailure);
    descriptor.depthStencilPassOperation = MTLStencilOperation(state.pass);
    descriptor.readMask = state.readMask;
    descriptor.writeMask = state.writeMask;
    return descriptor;
}

// Of either plane of a format that has both.
std::vector<double> depthsOf(id<MTLTexture> texture) {
    const bool both = texture.pixelFormat == MTLPixelFormatDepth32Float_Stencil8;
    std::vector<float> texels = read<float>(texture, 0, 0, both ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone);
    return {texels.begin(), texels.end()};
}

std::vector<double> stencilsOf(id<MTLTexture> texture, NSUInteger level = 0) {
    const bool both = texture.pixelFormat == MTLPixelFormatDepth32Float_Stencil8;
    std::vector<uint8_t> texels = read<uint8_t>(texture, level, 0, both ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionNone);
    return {texels.begin(), texels.end()};
}

id<MTLTexture> attachment(MTLPixelFormat format, NSUInteger width, NSUInteger height, NSUInteger samples = 1, bool memoryless = false) {
    MTLTextureDescriptor *descriptor = textureDescriptor(format, width, height, MTLTextureUsageRenderTarget);
    if (samples > 1) descriptor.textureType = MTLTextureType2DMultisample;
    descriptor.sampleCount = samples;
    if (memoryless) descriptor.storageMode = MTLStorageModeMemoryless;
    return texture(descriptor);
}

MTLRenderPassDescriptor *withBoth(MTLRenderPassDescriptor *pass, id<MTLTexture> depth, id<MTLTexture> stencil, double clearDepth = 0.5,
                                  uint32_t clearStencil = 3) {
    withDepth(pass, depth, clearDepth);
    pass.stencilAttachment.texture = stencil;
    pass.stencilAttachment.loadAction = MTLLoadActionClear;
    pass.stencilAttachment.storeAction = MTLStoreActionStore;
    pass.stencilAttachment.clearStencil = clearStencil;
    return pass;
}

void clear(id<MTLTexture> depth, id<MTLTexture> stencil, double clearDepth, uint32_t clearStencil) {
    render(withBoth([MTLRenderPassDescriptor renderPassDescriptor], depth, stencil, clearDepth, clearStencil), ^(id<MTLRenderCommandEncoder>) {});
}

// Draws that make the quarters of a picture differ in depth, in stencil, or in both, so that neither can pass for the other. A pixel gets
// the depth of the draw as its colour.
using Four = std::array<double, 4>;                        // upper left, upper right, lower left, lower right

struct Quarters {
    static constexpr MTLPixelFormat colorFormat = MTLPixelFormatRGBA16Float;       // which every device takes several samples of
    NSUInteger width, height;
    id<MTLRenderPipelineState> state;

    Quarters(NSUInteger width, NSUInteger height, MTLPixelFormat depth, MTLPixelFormat stencil, NSUInteger samples = 1, bool color = true)
        : width(width), height(height), state(pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]], constant float &depth [[buffer(0)]]) { return cover(id, depth); }
fragment float4 f(float4 position [[position]]) { return position.z; }
)metal", ^(MTLRenderPipelineDescriptor *descriptor) {
              descriptor.depthAttachmentPixelFormat = depth;
              descriptor.stencilAttachmentPixelFormat = stencil;
              descriptor.rasterSampleCount = samples;
              descriptor.colorAttachments[0].pixelFormat = color ? colorFormat : MTLPixelFormatInvalid;
          })) {}

    void draw(id<MTLRenderCommandEncoder> encoder, float z, uint32_t reference, MTLScissorRect area, id<MTLDepthStencilState> tests) const {
        [encoder setRenderPipelineState:state];
        [encoder setDepthStencilState:tests];
        [encoder setStencilReferenceValue:reference];
        [encoder setScissorRect:area];
        [encoder setVertexBytes:&z length:4 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }

    // The left half gets a depth of 0.25, the upper half a stencil of 0x51.
    void make(id<MTLRenderCommandEncoder> encoder) const {
        MTLDepthStencilDescriptor *marks = [MTLDepthStencilDescriptor new];
        marks.frontFaceStencil = marks.backFaceStencil = stencilDescriptor({7, 0, 0, 2, 0xff, 0xff});
        draw(encoder, 0.25, 0, {0, 0, width / 2, height}, depthTest(MTLCompareFunctionAlways, true));
        draw(encoder, 0.75, 0x51, {0, 0, width, height / 2}, [device newDepthStencilStateWithDescriptor:marks]);
    }

    // A depth of 0.4 where it is less and the stencil is 0x51, which it adds one to; where only the stencil is, that becomes zero.
    void test(id<MTLRenderCommandEncoder> encoder) const {
        MTLDepthStencilDescriptor *tests = [MTLDepthStencilDescriptor new];
        tests.depthCompareFunction = MTLCompareFunctionLess;
        tests.depthWriteEnabled = YES;
        tests.frontFaceStencil = tests.backFaceStencil = stencilDescriptor({2, 0, 1, 3, 0xff, 0xff});
        draw(encoder, 0.4, 0x51, {0, 0, width, height}, [device newDepthStencilStateWithDescriptor:tests]);
    }

    void expectIn(const std::vector<double> &got, NSUInteger rowLength, NSString *what, Four want, double tolerance = 1 / 65535.) const {
        for (size_t y = 0; y < height; y++)
            for (size_t x = 0; x < width; x++) {
                const double is = got[y * rowLength + x], wanted = want[(y >= height / 2) * 2 + (x >= width / 2)];
                if (fabs(is - wanted) <= tolerance) continue;
                return mismatch(@"%@ at (%zu, %zu) of %lu x %lu is %g, not %g", what, x, y, width, height, is, wanted);
            }
    }
    void expectDepth(id<MTLTexture> depth, NSString *what, Four want) const {
        expectIn(depthsOf(depth), depth.width, [what stringByAppendingString:@": the depth"], want);
    }
    void expectStencil(id<MTLTexture> stencil, NSString *what, Four want) const {
        expectIn(stencilsOf(stencil), stencil.width, [what stringByAppendingString:@": the stencil"], want);
    }
    void expectColor(id<MTLTexture> color, NSString *what, Four want) const {
        std::vector<double> reds;
        for (const Color &pixel : colors(color)) reds.push_back(pixel[0]);
        expectIn(reds, color.width, [what stringByAppendingString:@": the colour"], want, 0.001);
    }
};

const Four madeDepth = {0.25, 0.5, 0.25, 0.5}, madeStencil = {0x51, 0x51, 3, 3};

}  // namespace

CASE("depth.compare-functions") {
    id<MTLRenderPipelineState> state = sheetPipeline(MTLPixelFormatDepth32Float, MTLPixelFormatInvalid);
    const float stored = 0.5, incoming[] = {0.25, 0.5, 0.75};
    for (unsigned function = 0; function < 8; function++)
        for (bool writes : {false, true}) {
            id<MTLDepthStencilState> test = depthTest(MTLCompareFunction(function), writes);
            for (float z : incoming) {
                id<MTLTexture> color = target(4, 4), depth = target(4, 4, MTLPixelFormatDepth32Float);
                render(withDepth(passTo(color), depth, stored), ^(id<MTLRenderCommandEncoder> encoder) {
                    [encoder setRenderPipelineState:state];
                    [encoder setDepthStencilState:test];
                    [encoder setVertexBytes:&z length:4 atIndex:0];
                    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                });
                bool passed = expect::passes(function, z, stored);
                float got = colors(color)[5][0], left = depths(depth)[5], want = passed && writes ? z : stored;
                expect(got == float(passed), @"function %u, %g against %g: the pixel is %s", function, z, stored, got ? "drawn" : "missing");
                expect(left == want, @"function %u, %g against %g, writes %d: the depth is %g, not %g", function, z, stored, writes, left, want);
            }
        }
}

CASE("depth.formats") {
    struct {
        MTLPixelFormat format;
        const char *name;
        double step;
    } formats[] = {{MTLPixelFormatDepth16Unorm, "Depth16Unorm", 1 / 65535.}, {MTLPixelFormatDepth32Float, "Depth32Float", 1e-6},
                   {MTLPixelFormatDepth32Float_Stencil8, "Depth32Float_Stencil8", 1e-6}};
    id<MTLDepthStencilState> greater = depthTest(MTLCompareFunctionGreater, true);
    for (auto &tested : formats) {
        bool stencil = tested.format == MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> state = sheetPipeline(tested.format, stencil ? tested.format : MTLPixelFormatInvalid);
        id<MTLTexture> depth = target(64, 32, tested.format);
        MTLRenderPassDescriptor *pass = withDepth(passTo(target(64, 32)), depth, 0.3);
        if (stencil) pass.stencilAttachment.texture = depth;
        render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
            const float z = 0.7f;
            [encoder setRenderPipelineState:state];
            [encoder setDepthStencilState:greater];
            [encoder setScissorRect:{0, 0, 40, 32}];
            [encoder setVertexBytes:&z length:4 atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        });
        std::vector<uint32_t> seen = sampled(depth, false);
        std::vector<double> copied(64 * 32);
        if (tested.format == MTLPixelFormatDepth16Unorm) {
            std::vector<uint16_t> texels = read<uint16_t>(depth);
            for (size_t i = 0; i < copied.size(); i++) copied[i] = texels[i] / 65535.;
        } else {
            std::vector<float> texels = read<float>(depth, 0, 0, stencil ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone);
            copied.assign(texels.begin(), texels.end());
        }
        for (size_t i = 0; i < copied.size(); i++) {
            double want = i % 64 < 40 ? 0.7 : 0.3;
            float shader;
            memcpy(&shader, &seen[i], 4);
            if (fabs(shader - want) <= tested.step && fabs(copied[i] - want) <= tested.step) continue;
            mismatch(@"%s at (%zu, %zu): a shader reads %g and a copy has %g, not %g", tested.name, i % 64, i / 64, shader, copied[i], want);
            break;
        }
    }
}

CASE("depth.fragment-depth") {
    // A depth the fragment function computes replaces the interpolated one, for the test and for the write.
    id<MTLRenderPipelineState> state = sheetPipeline(MTLPixelFormatDepth32Float, MTLPixelFormatInvalid, @R"metal(
vertex float4 v(uint id [[vertex_id]], constant float &depth [[buffer(0)]]) { return cover(id, depth); }
struct Out {
    float4 color [[color(0)]];
    float depth [[depth(any)]];
};
fragment Out f(float4 position [[position]]) { return {float4(1), position.x / 64}; }
)metal");
    id<MTLDepthStencilState> less = depthTest(MTLCompareFunctionLess, true);
    id<MTLTexture> color = target(64, 4), depth = target(64, 4, MTLPixelFormatDepth32Float);
    render(withDepth(passTo(color), depth, 0.5), ^(id<MTLRenderCommandEncoder> encoder) {
        const float z = 0.9f;                              // which alone would hide everything
        [encoder setRenderPipelineState:state];
        [encoder setDepthStencilState:less];
        [encoder setVertexBytes:&z length:4 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    expectPixels(color, @"colour", ^Color(int x, int) {
        float drawn = (x + 0.5f) / 64 < 0.5f;
        return {drawn, drawn, drawn, drawn};
    });
    std::vector<float> left = depths(depth);
    for (size_t x = 0; x < 64; x++) {
        float want = fminf((float(x) + 0.5f) / 64, 0.5f);
        expect(fabsf(left[x] - want) < 1e-6f, @"the depth at x %zu is %g, not %g", x, left[x], want);
    }
}

CASE("depth.early-tests") {
    // With [[early_fragment_tests]] a hidden fragment does not run, whatever it writes.
    id<MTLRenderPipelineState> state = sheetPipeline(MTLPixelFormatDepth32Float, MTLPixelFormatInvalid, @R"metal(
vertex float4 v(uint id [[vertex_id]], constant float &depth [[buffer(0)]]) { return cover(id, depth); }
[[early_fragment_tests]] fragment float4 f(device atomic_uint &count [[buffer(0)]]) {
    atomic_fetch_add_explicit(&count, 1, memory_order_relaxed);
    return 1;
}
)metal");
    id<MTLDepthStencilState> less = depthTest(MTLCompareFunctionLess, false);
    id<MTLBuffer> count = buffer(4);
    render(withDepth(passTo(target(16, 16)), target(16, 16, MTLPixelFormatDepth32Float), 0.5), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setDepthStencilState:less];
        [encoder setFragmentBuffer:count offset:0 atIndex:0];
        for (float z : {0.75f, 0.25f}) {
            [encoder setVertexBytes:&z length:4 atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
    });
    expect(contents<uint32_t>(count)[0] == 256, @"%u fragments ran, not the 256 visible ones", contents<uint32_t>(count)[0]);
}

CASE("stencil.operations", 60) {
    constexpr MTLPixelFormat format = MTLPixelFormatDepth32Float_Stencil8;
    id<MTLRenderPipelineState> state = sheetPipeline(format, format);
    const uint8_t references[] = {0, 1, 0x7f, 0x80, 0xc3, 0xff}, before[] = {0, 1, 0x80, 0xc3, 0xfe, 0xff};
    for (const expect::StencilState &tested : stencilStates)
        for (bool depthPasses : {true, false}) {
            MTLDepthStencilDescriptor *descriptor = [MTLDepthStencilDescriptor new];
            descriptor.depthCompareFunction = depthPasses ? MTLCompareFunctionAlways : MTLCompareFunctionNever;
            descriptor.frontFaceStencil = descriptor.backFaceStencil = stencilDescriptor(tested);
            id<MTLDepthStencilState> test = [device newDepthStencilStateWithDescriptor:descriptor];
            for (uint8_t stored : before) {
                id<MTLTexture> color = target(6, 1), stencil = target(6, 1, format);
                MTLRenderPassDescriptor *pass = withDepth(passTo(color), stencil, 0.5);
                pass.stencilAttachment.texture = stencil;
                pass.stencilAttachment.loadAction = MTLLoadActionClear;
                pass.stencilAttachment.storeAction = MTLStoreActionStore;
                pass.stencilAttachment.clearStencil = stored;
                const uint8_t *reference = references;
                render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
                    const float z = 0.5;
                    [encoder setRenderPipelineState:state];
                    [encoder setDepthStencilState:test];
                    [encoder setVertexBytes:&z length:4 atIndex:0];
                    for (NSUInteger x = 0; x < 6; x++) {
                        [encoder setStencilReferenceValue:reference[x]];
                        [encoder setScissorRect:{x, 0, 1, 1}];
                        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    }
                });
                std::vector<Color> drawn = colors(color);
                std::vector<uint8_t> left = read<uint8_t>(stencil, 0, 0, MTLBlitOptionStencilFromDepthStencil);
                for (size_t x = 0; x < 6; x++) {
                    bool written;
                    uint8_t want = expect::stencil(tested, stored, references[x], depthPasses, written);
                    expect(left[x] == want && drawn[x][0] == float(written),
                           @"function %u, operations %u %u %u, masks %#x %#x, stored %#x, reference %#x, depth %s: left %#x and %s, not %#x",
                           tested.function, tested.stencilFailure, tested.depthFailure, tested.pass, tested.readMask, tested.writeMask, stored,
                           references[x], depthPasses ? "passes" : "fails", left[x], drawn[x][0] ? "drawn" : "not drawn", want);
                }
            }
        }
}

CASE("stencil.two-sides-and-sampling") {
    constexpr MTLPixelFormat format = MTLPixelFormatDepth32Float_Stencil8;
    id<MTLRenderPipelineState> state = sheetPipeline(format, format, @R"metal(
vertex float4 v(uint id [[vertex_id]], constant float2 *points [[buffer(0)]]) { return place(points[id], 64); }
fragment float4 f() { return 1; }
)metal");
    MTLDepthStencilDescriptor *descriptor = [MTLDepthStencilDescriptor new];
    descriptor.frontFaceStencil = stencilDescriptor({7, 0, 0, 2, 0xff, 0xff});
    descriptor.backFaceStencil = stencilDescriptor({7, 0, 0, 2, 0xff, 0xff});
    id<MTLDepthStencilState> replace = [device newDepthStencilStateWithDescriptor:descriptor];
    // Clockwise, which is the front, on the left; the other way on the right.
    std::vector<Float2> points = {{0, 0}, {30, 0}, {0, 60}, {34, 0}, {34, 60}, {64, 0}};
    id<MTLBuffer> vertices = buffer(points);
    MTLTextureDescriptor *image = textureDescriptor(format, 64, 64, anyUse & ~MTLTextureUsageShaderWrite);
    image.usage |= MTLTextureUsagePixelFormatView;
    id<MTLTexture> stencil = texture(image);
    MTLRenderPassDescriptor *pass = withDepth(passTo(target(64, 64)), stencil, 1);
    pass.stencilAttachment.texture = stencil;
    pass.stencilAttachment.loadAction = MTLLoadActionClear;
    pass.stencilAttachment.storeAction = MTLStoreActionStore;
    pass.stencilAttachment.clearStencil = 3;
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setDepthStencilState:replace];
        [encoder setStencilFrontReferenceValue:0x51 backReferenceValue:0xa7];
        [encoder setVertexBuffer:vertices offset:0 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    });
    std::vector<uint8_t> copied = read<uint8_t>(stencil, 0, 0, MTLBlitOptionStencilFromDepthStencil);
    std::vector<uint32_t> seen = sampled([stencil newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8], true);
    struct {
        size_t x, y;
        uint32_t want;
        const char *where;
    } spots[] = {{2, 2, 0x51, "the front"}, {37, 2, 0xa7, "the back"}, {32, 30, 3, "between"}};
    for (auto &spot : spots) {
        size_t i = spot.y * 64 + spot.x;
        expect(copied[i] == spot.want && seen[i] == spot.want, @"%s: a copy has %#x and a shader reads %#x, not %#x", spot.where, copied[i],
               seen[i], spot.want);
    }
}

// ---- depth in one texture and stencil in another

CASE("depth-stencil.two-textures") {
    for (auto [width, height] : {std::pair<NSUInteger, NSUInteger>{20, 12}, {200, 136}, {1030, 770}}) {
        const Quarters quarters(width, height, MTLPixelFormatDepth32Float, MTLPixelFormatStencil8);
        id<MTLTexture> depth = target(width, height, MTLPixelFormatDepth32Float), stencil = target(width, height, MTLPixelFormatStencil8);
        id<MTLTexture> color = target(width, height, Quarters::colorFormat);
        render(withBoth(passTo(color), depth, stencil), ^(id<MTLRenderCommandEncoder> encoder) { quarters.make(encoder); });
        quarters.expectDepth(depth, @"cleared", madeDepth);
        quarters.expectStencil(stencil, @"cleared", madeStencil);

        MTLRenderPassDescriptor *pass = withBoth(passTo(color), depth, stencil);
        pass.depthAttachment.loadAction = pass.stencilAttachment.loadAction = MTLLoadActionLoad;
        render(pass, ^(id<MTLRenderCommandEncoder> encoder) { quarters.test(encoder); });
        quarters.expectColor(color, @"loaded", {0, 0.4, 0, 0});
        quarters.expectDepth(depth, @"loaded", {0.25, 0.4, 0.25, 0.5});
        quarters.expectStencil(stencil, @"loaded", {0, 0x52, 3, 3});
    }
}

CASE("depth-stencil.one-loaded-one-cleared") {
    const NSUInteger width = 400, height = 300;
    for (bool loadsDepth : {true, false}) {
        const Quarters quarters(width, height, MTLPixelFormatDepth32Float, MTLPixelFormatStencil8);
        id<MTLTexture> color = target(width, height, Quarters::colorFormat), depth = target(width, height, MTLPixelFormatDepth32Float);
        id<MTLTexture> stencil = target(width, height, MTLPixelFormatStencil8);
        render(withBoth(passTo(color), depth, stencil), ^(id<MTLRenderCommandEncoder> encoder) { quarters.make(encoder); });
        MTLRenderPassDescriptor *pass = withBoth(passTo(color), depth, stencil, 0.5, 0x51);
        if (loadsDepth) pass.depthAttachment.loadAction = MTLLoadActionLoad;
        else pass.stencilAttachment.loadAction = MTLLoadActionLoad;
        render(pass, ^(id<MTLRenderCommandEncoder> encoder) { quarters.test(encoder); });
        NSString *what = loadsDepth ? @"only depth loaded" : @"only stencil loaded";
        quarters.expectColor(color, what, loadsDepth ? Four{0, 0.4, 0, 0.4} : Four{0.4, 0.4, 0, 0});
        quarters.expectDepth(depth, what, loadsDepth ? Four{0.25, 0.4, 0.25, 0.4} : Four{0.4, 0.4, 0.5, 0.5});
        quarters.expectStencil(stencil, what, loadsDepth ? Four{0, 0x52, 0, 0x52} : Four{0x52, 0x52, 3, 3});
    }
}

CASE("depth-stencil.halves-of-two-textures") {
    // The depth of one texture that has both and the stencil of another. The other half of each has to stay as it was.
    constexpr MTLPixelFormat format = MTLPixelFormatDepth32Float_Stencil8;
    const NSUInteger width = 400, height = 300;
    const Quarters quarters(width, height, format, format);
    id<MTLTexture> color = target(width, height, Quarters::colorFormat);
    id<MTLTexture> depth = target(width, height, format), stencil = target(width, height, format);
    clear(depth, depth, 0.125, 9);
    clear(stencil, stencil, 0.875, 11);
    render(withBoth(passTo(color), depth, stencil), ^(id<MTLRenderCommandEncoder> encoder) { quarters.make(encoder); });
    MTLRenderPassDescriptor *pass = withBoth(passTo(color), depth, stencil);
    pass.depthAttachment.loadAction = pass.stencilAttachment.loadAction = MTLLoadActionLoad;
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) { quarters.test(encoder); });
    quarters.expectColor(color, @"drawn", {0, 0.4, 0, 0});
    quarters.expectDepth(depth, @"used", {0.25, 0.4, 0.25, 0.5});
    quarters.expectStencil(stencil, @"used", {0, 0x52, 3, 3});
    quarters.expectStencil(depth, @"not attached", {9, 9, 9, 9});
    quarters.expectDepth(stencil, @"not attached", {0.875, 0.875, 0.875, 0.875});
}

CASE("depth-stencil.resolves-apart") {
    // Both, only one, or only the other, out of two textures or one. What is not resolved stays as it was, in a texture that has both too.
    constexpr MTLPixelFormat both = MTLPixelFormatDepth32Float_Stencil8;
    const NSUInteger width = 400, height = 300;
    struct {
        MTLPixelFormat depth, stencil;
        NSString *name;
    } sources[] = {{MTLPixelFormatDepth32Float, MTLPixelFormatStencil8, @"two textures"}, {both, both, @"one texture"}};
    for (auto &[depthFormat, stencilFormat, name] : sources) {
        const Quarters quarters(width, height, depthFormat, stencilFormat, 4, false);
        id<MTLTexture> depth = attachment(depthFormat, width, height, 4);
        id<MTLTexture> stencil = stencilFormat == both ? depth : attachment(stencilFormat, width, height, 4);
        for (bool stores : {false, true})
            for (unsigned resolves : {1, 2, 3}) {
                id<MTLTexture> depthTo = target(width, height, depthFormat);
                id<MTLTexture> stencilTo = stencilFormat == both ? depthTo : target(width, height, stencilFormat);
                clear(depthTo, stencilTo, 0.125, 9);
                MTLRenderPassDescriptor *pass = withBoth([MTLRenderPassDescriptor renderPassDescriptor], depth, stencil);
                const MTLStoreAction kept = stores ? MTLStoreActionStore : MTLStoreActionDontCare;
                const MTLStoreAction resolved = stores ? MTLStoreActionStoreAndMultisampleResolve : MTLStoreActionMultisampleResolve;
                pass.depthAttachment.storeAction = resolves & 1 ? resolved : kept;
                pass.stencilAttachment.storeAction = resolves & 2 ? resolved : kept;
                if (resolves & 1) pass.depthAttachment.resolveTexture = depthTo;
                if (resolves & 2) pass.stencilAttachment.resolveTexture = stencilTo;
                render(pass, ^(id<MTLRenderCommandEncoder> encoder) { quarters.make(encoder); });
                NSString *what = [NSString stringWithFormat:@"%@, %@ resolved%@", name, @[@"depth", @"stencil", @"both"][resolves - 1],
                                                            stores ? @" and stored" : @""];
                quarters.expectDepth(depthTo, what, resolves & 1 ? madeDepth : Four{0.125, 0.125, 0.125, 0.125});
                quarters.expectStencil(stencilTo, what, resolves & 2 ? madeStencil : Four{9, 9, 9, 9});
            }
    }
}

CASE("depth-stencil.two-memoryless") {
    if (![device supportsFamily:MTLGPUFamilyApple1] && !device.hasUnifiedMemory) refused(@"the GPU has memory of its own");
    const NSUInteger width = 400, height = 300;
    for (NSUInteger samples : {1, 4}) {
        const Quarters quarters(width, height, MTLPixelFormatDepth32Float, MTLPixelFormatStencil8, samples);
        id<MTLTexture> color = target(width, height, Quarters::colorFormat);
        MTLRenderPassDescriptor *pass = withBoth(passTo(color), attachment(MTLPixelFormatDepth32Float, width, height, samples, true),
                                                 attachment(MTLPixelFormatStencil8, width, height, samples, true));
        pass.depthAttachment.storeAction = pass.stencilAttachment.storeAction = MTLStoreActionDontCare;
        if (samples > 1) {
            pass.colorAttachments[0].texture = attachment(Quarters::colorFormat, width, height, samples, true);
            pass.colorAttachments[0].resolveTexture = color;
            pass.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        }
        render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
            quarters.make(encoder);
            quarters.test(encoder);
        });
        quarters.expectColor(color, [NSString stringWithFormat:@"%lu samples", samples], {0.75, 0.4, 0.25, 0});
    }
}

CASE("depth-stencil.two-sizes") {
    // The stencil is a level of a larger texture. A pass ends where the smaller one does.
    const NSUInteger width = 250, height = 130, wide = 320, high = 200;
    MTLTextureDescriptor *levels = textureDescriptor(MTLPixelFormatStencil8, wide * 2, high * 2);
    levels.mipmapLevelCount = 2;
    id<MTLTexture> depth = target(width, height, MTLPixelFormatDepth32Float), stencil = texture(levels);
    MTLRenderPassDescriptor *all = [MTLRenderPassDescriptor renderPassDescriptor];
    all.stencilAttachment.texture = stencil;
    all.stencilAttachment.level = 1;
    all.stencilAttachment.loadAction = MTLLoadActionClear;
    all.stencilAttachment.storeAction = MTLStoreActionStore;
    all.stencilAttachment.clearStencil = 3;
    render(all, ^(id<MTLRenderCommandEncoder>) {});

    const Quarters quarters(width, height, MTLPixelFormatDepth32Float, MTLPixelFormatStencil8, 1, false);
    MTLRenderPassDescriptor *pass = withBoth([MTLRenderPassDescriptor renderPassDescriptor], depth, stencil);
    pass.stencilAttachment.level = 1;
    pass.stencilAttachment.loadAction = MTLLoadActionLoad;
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) { quarters.make(encoder); });
    quarters.expectDepth(depth, @"the smaller one", madeDepth);
    const std::vector<double> left = stencilsOf(stencil, 1);
    quarters.expectIn(left, wide, @"the larger one", madeStencil);
    for (size_t i = 0; i < left.size(); i++) {
        const size_t x = i % wide, y = i / wide;
        if (x >= width || y >= height) require(left[i] == 3, @"the stencil at (%zu, %zu), outside of the pass, is %g", x, y, left[i]);
    }
}
