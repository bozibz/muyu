// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Gpu.h"
#include <cmath>

id<MTLDevice> device;
id<MTLCommandQueue> queue;

static NSString *const prelude = @R"metal(
#include <metal_stdlib>
using namespace metal;
inline float4 place(float2 pixel, float2 extent, float depth = 0, float w = 1) {
    return float4(pixel.x / extent.x * 2 - 1, 1 - pixel.y / extent.y * 2, depth, 1) * w;
}
inline float4 cover(uint corner, float depth = 0) {
    return float4(corner == 1 ? 3 : -1, corner == 2 ? 3 : -1, depth, 1);
}
#line 1
)metal";

const std::vector<PixelFormat> &pixelFormats() {
    static const std::vector<PixelFormat> all = [] {
        std::vector<PixelFormat> formats = {
#define PIXEL_FORMAT(name, bytes, kind, traits, ...) {MTLPixelFormat##name, {#name, bytes, expect::Kind::kind, {__VA_ARGS__}}, traits},
#include "expect/PixelFormats.def"
        };
        for (auto [family, trait] : {std::pair{MTLGPUFamilyApple2, '2'}, {MTLGPUFamilyApple3, '3'}})
            if (![device supportsFamily:family]) std::erase_if(formats, [=](const PixelFormat &format) { return format.has(trait); });
        return formats;
    }();
    return all;
}

const expect::Format &formatOf(MTLPixelFormat metal) {
    for (const PixelFormat &format : pixelFormats())
        if (format.metal == metal) return format.format;
    fail(@"the case uses pixel format %lu, which has no decoder", metal);
}

NSString *text(Color color) {
    return [NSString stringWithFormat:@"(%g, %g, %g, %g)", color[0], color[1], color[2], color[3]];
}

bool near(Color a, Color b, float tolerance) {
    for (int i = 0; i < 4; i++)
        if (!(fabsf(a[i] - b[i]) <= tolerance) && !(a[i] == b[i]) && !(isnan(a[i]) && isnan(b[i]))) return false;
    return true;
}

id<MTLLibrary> library(NSString *source, MTLCompileOptions *options) {
    NSError *error;
    id<MTLLibrary> made = [device newLibraryWithSource:[prelude stringByAppendingString:source] options:options error:&error];
    require(made, @"the source does not compile: %@", error.localizedDescription);
    return made;
}

id<MTLLibrary> joined(std::initializer_list<NSString *> sources) {
    NSString *all = @"";
    for (NSString *one : sources) all = [all stringByAppendingString:one];
    return library(all);
}

id<MTLFunction> function(id<MTLLibrary> library, NSString *name, MTLFunctionConstantValues *constants) {
    NSError *error;
    id<MTLFunction> made = constants ? [library newFunctionWithName:name constantValues:constants error:&error]
                                     : [library newFunctionWithName:name];
    require(made, @"no function %@: %@", name, error.localizedDescription);
    return made;
}

id<MTLComputePipelineState> kernel(id<MTLLibrary> library, NSString *name, MTLFunctionConstantValues *constants) {
    NSError *error;
    id<MTLComputePipelineState> made = [device newComputePipelineStateWithFunction:function(library, name, constants) error:&error];
    require(made, @"no compute pipeline for %@: %@", name, error.localizedDescription);
    return made;
}

id<MTLComputePipelineState> kernel(NSString *source) { return kernel(library(source)); }

MTLRenderPipelineDescriptor *renderDescriptor(id<MTLLibrary> library) {
    MTLRenderPipelineDescriptor *descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = [library newFunctionWithName:@"v"];
    descriptor.fragmentFunction = [library newFunctionWithName:@"f"];
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    return descriptor;
}

id<MTLRenderPipelineState> pipeline(MTLRenderPipelineDescriptor *descriptor) {
    NSError *error;
    id<MTLRenderPipelineState> made = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    require(made, @"no render pipeline: %@", error.localizedDescription);
    return made;
}

id<MTLRenderPipelineState> pipeline(NSString *source, void (^configure)(MTLRenderPipelineDescriptor *)) {
    MTLRenderPipelineDescriptor *descriptor = renderDescriptor(library(source));
    if (configure) configure(descriptor);
    return pipeline(descriptor);
}

id<MTLBuffer> buffer(NSUInteger bytes, MTLResourceOptions options) {
    id<MTLBuffer> made = [device newBufferWithLength:bytes options:options];
    require(made, @"no buffer of %lu bytes", bytes);
    if (made.contents) memset(made.contents, 0, bytes);
    return made;
}

MTLTextureDescriptor *textureDescriptor(MTLPixelFormat format, NSUInteger width, NSUInteger height, MTLTextureUsage usage) {
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:width height:height
                                                                                      mipmapped:NO];
    descriptor.usage = usage;
    descriptor.storageMode = MTLStorageModePrivate;
    return descriptor;
}

id<MTLTexture> texture(MTLTextureDescriptor *descriptor) {
    id<MTLTexture> made = [device newTextureWithDescriptor:descriptor];
    require(made, @"no texture for %@", descriptor);
    return made;
}

id<MTLTexture> target(NSUInteger width, NSUInteger height, MTLPixelFormat format) {
    return texture(textureDescriptor(format, width, height));
}

MTLRenderPassDescriptor *passTo(id<MTLTexture> texture, MTLClearColor clear) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = clear;
    return pass;
}

MTLRenderPassDescriptor *withDepth(MTLRenderPassDescriptor *pass, id<MTLTexture> depth, double clear) {
    pass.depthAttachment.texture = depth;
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = MTLStoreActionStore;
    pass.depthAttachment.clearDepth = clear;
    return pass;
}

id<MTLDepthStencilState> depthTest(MTLCompareFunction compare, bool writes) {
    MTLDepthStencilDescriptor *descriptor = [MTLDepthStencilDescriptor new];
    descriptor.depthCompareFunction = compare;
    descriptor.depthWriteEnabled = writes;
    return [device newDepthStencilStateWithDescriptor:descriptor];
}

void finish(id<MTLCommandBuffer> commands) {
    [commands commit];
    [commands waitUntilCompleted];
    require(commands.status == MTLCommandBufferStatusCompleted, @"the command buffer failed: %@", commands.error);
}

void submit(void (^record)(id<MTLCommandBuffer>)) {
    @autoreleasepool {
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        record(commands);
        finish(commands);
    }
}

void render(MTLRenderPassDescriptor *pass, void (^record)(id<MTLRenderCommandEncoder>)) {
    submit(^(id<MTLCommandBuffer> commands) {
        id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
        record(encoder);
        [encoder endEncoding];
    });
}

// Turnip looks at this variable; another driver does twice what it did before.
void again(const char *part) {
    for (const char *where : {"gmem", "sysmem"}) {
        setenv("TU_DEBUG", where, 1);
        Partner partner(part);
        expect(partner.channel.receive() == 1, @"with TU_DEBUG=%s", where);
        partner.finish();
    }
}

void compute(void (^record)(id<MTLComputeCommandEncoder>)) {
    submit(^(id<MTLCommandBuffer> commands) {
        id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        record(encoder);
        [encoder endEncoding];
    });
}

void blit(void (^record)(id<MTLBlitCommandEncoder>)) {
    submit(^(id<MTLCommandBuffer> commands) {
        id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoder];
        record(encoder);
        [encoder endEncoding];
    });
}

void dispatch(id<MTLComputePipelineState> pipeline, MTLSize threads, void (^bind)(id<MTLComputeCommandEncoder>)) {
    compute(^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setComputePipelineState:pipeline];
        bind(encoder);
        MTLSize group = threads.height * threads.depth > 1 ? MTLSizeMake(8, 4, 1)
                                                           : MTLSizeMake(MIN(pipeline.maxTotalThreadsPerThreadgroup, 64), 1, 1);
        [encoder dispatchThreads:threads threadsPerThreadgroup:group];
    });
}

void multiplyAdd(id<MTLCommandBuffer> commands, id<MTLBuffer> word, uint32_t factor, uint32_t added) {
    static id<MTLComputePipelineState> state = kernel(@R"metal(
kernel void run(device uint &word [[buffer(0)]], constant uint2 &by [[buffer(1)]]) { word = word * by.x + by.y; }
)metal");
    id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    uint32_t by[] = {factor, added};
    [encoder setComputePipelineState:state];
    [encoder setBuffer:word offset:0 atIndex:0];
    [encoder setBytes:by length:8 atIndex:1];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [encoder endEncoding];
}

static MTLSize levelSize(id<MTLTexture> texture, NSUInteger level) {
    return MTLSizeMake(MAX(texture.width >> level, 1), MAX(texture.height >> level, 1), MAX(texture.depth >> level, 1));
}

NSData *bytesOf(id<MTLTexture> texture, NSUInteger bytesPerPixel, NSUInteger level, NSUInteger slice, MTLBlitOption options) {
    MTLSize size = levelSize(texture, level);
    NSUInteger row = size.width * bytesPerPixel, image = row * size.height;
    id<MTLBuffer> copy = buffer(image * size.depth);
    blit(^(id<MTLBlitCommandEncoder> encoder) {
        [encoder copyFromTexture:texture sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:size
                        toBuffer:copy destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:image options:options];
    });
    return [NSData dataWithBytes:copy.contents length:copy.length];
}

void fill(id<MTLTexture> texture, const void *pixels, NSUInteger bytesPerPixel, NSUInteger level, NSUInteger slice) {
    MTLSize size = levelSize(texture, level);
    NSUInteger row = size.width * bytesPerPixel, image = row * size.height;
    id<MTLBuffer> source = [device newBufferWithBytes:pixels length:image * size.depth options:MTLResourceStorageModeShared];
    blit(^(id<MTLBlitCommandEncoder> encoder) {
        [encoder copyFromBuffer:source sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:image sourceSize:size
                      toTexture:texture destinationSlice:slice destinationLevel:level destinationOrigin:MTLOriginMake(0, 0, 0)];
    });
}

std::vector<float> depths(id<MTLTexture> texture, NSUInteger slice) { return read<float>(texture, 0, slice); }

std::vector<Color> colors(id<MTLTexture> texture, NSUInteger level, NSUInteger slice) {
    const expect::Format &format = formatOf(texture.pixelFormat);
    NSData *bytes = bytesOf(texture, format.bytes, level, slice);
    std::vector<Color> decoded(bytes.length / format.bytes);
    for (size_t i = 0; i < decoded.size(); i++) {
        expect::Texel texel = expect::decode(format, static_cast<const uint8_t *>(bytes.bytes) + i * format.bytes);
        std::copy(texel.begin(), texel.end(), decoded[i].begin());
    }
    return decoded;
}

void expectPixels(const std::vector<Color> &pixels, int width, NSString *what, Expected expected, float tolerance) {
    int wrong = 0;
    NSString *first;
    for (int i = 0; i < int(pixels.size()); i++) {
        Color want = expected(i % width, i / width);
        if (near(pixels[size_t(i)], want, tolerance)) continue;
        if (!wrong++)
            first = [NSString stringWithFormat:@"(%d, %d) is %@, not %@", i % width, i / width, text(pixels[size_t(i)]), text(want)];
    }
    expect(!wrong, @"%@: %d of %zu pixels are wrong; %@", what, wrong, pixels.size(), first);
}

void expectPixels(id<MTLTexture> texture, NSString *what, Expected expected, float tolerance) {
    expectPixels(colors(texture), int(texture.width), what, expected, tolerance);
}
