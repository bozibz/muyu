// SPDX-License-Identifier: BSD-2-Clause-Patent
// The few steps every case takes: make a pipeline from source, run commands, read memory back. All of them end the case on an error.
#pragma once
#import "Case.h"
#import <Metal/Metal.h>
#include "expect/Format.h"
#include <random>
#include <simd/simd.h>

extern id<MTLDevice> device;
extern id<MTLCommandQueue> queue;

struct PixelFormat {
    MTLPixelFormat metal;
    expect::Format format;
    const char *traits;                                    // as in expect/PixelFormats.def
    bool has(char trait) const { return strchr(traits, trait); }
};
const std::vector<PixelFormat> &pixelFormats();            // those this device has to have
const expect::Format &formatOf(MTLPixelFormat);

using Color = std::array<float, 4>;
using Float2 = std::array<float, 2>;
NSString *text(Color);
bool near(Color, Color, float tolerance);

// Source gets a prelude: metal_stdlib, place(pixel, extent, depth, w) from pixel coordinates to clip space, and cover(vertex_id,
// depth), a triangle over the whole viewport.
id<MTLLibrary> library(NSString *source, MTLCompileOptions *options = nil);
id<MTLLibrary> joined(std::initializer_list<NSString *> sources);           // one behind the other
id<MTLFunction> function(id<MTLLibrary>, NSString *name, MTLFunctionConstantValues *constants = nil);
id<MTLComputePipelineState> kernel(id<MTLLibrary>, NSString *name = @"run", MTLFunctionConstantValues *constants = nil);
id<MTLComputePipelineState> kernel(NSString *source);      // its function "run"

// The functions "v" and "f" (which may be missing), drawing to RGBA32Float unless configured otherwise.
MTLRenderPipelineDescriptor *renderDescriptor(id<MTLLibrary>);
id<MTLRenderPipelineState> pipeline(MTLRenderPipelineDescriptor *);
id<MTLRenderPipelineState> pipeline(NSString *source, void (^configure)(MTLRenderPipelineDescriptor *) = nil);

id<MTLBuffer> buffer(NSUInteger bytes, MTLResourceOptions = MTLResourceStorageModeShared);   // zeroed when the CPU can reach it
template <class T> id<MTLBuffer> buffer(const std::vector<T> &values) {
    id<MTLBuffer> made = buffer(values.size() * sizeof(T));
    memcpy(made.contents, values.data(), values.size() * sizeof(T));
    return made;
}
template <class T> T *contents(id<MTLBuffer> buffer) { return static_cast<T *>(buffer.contents); }

constexpr MTLTextureUsage anyUse = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
MTLTextureDescriptor *textureDescriptor(MTLPixelFormat, NSUInteger width, NSUInteger height,
                                        MTLTextureUsage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
id<MTLTexture> texture(MTLTextureDescriptor *);            // private memory unless the descriptor says otherwise
id<MTLTexture> target(NSUInteger width, NSUInteger height, MTLPixelFormat = MTLPixelFormatRGBA32Float);

MTLRenderPassDescriptor *passTo(id<MTLTexture>, MTLClearColor = MTLClearColorMake(0, 0, 0, 0));
MTLRenderPassDescriptor *withDepth(MTLRenderPassDescriptor *, id<MTLTexture>, double clear);    // the same pass
id<MTLDepthStencilState> depthTest(MTLCompareFunction, bool writes);

// Commits, waits and requires success.
void finish(id<MTLCommandBuffer>);
void submit(void (^)(id<MTLCommandBuffer>));
void render(MTLRenderPassDescriptor *, void (^)(id<MTLRenderCommandEncoder>));
// The same again, by a PARTNER that sends 1 at its end: with every pass in the memory for tiles, and with every pass in the images.
void again(const char *part);
void compute(void (^)(id<MTLComputeCommandEncoder>));
void blit(void (^)(id<MTLBlitCommandEncoder>));
// The kernel once for each of width x height x depth threads.
void dispatch(id<MTLComputePipelineState>, MTLSize threads, void (^bind)(id<MTLComputeCommandEncoder>));
// Adds a dispatch that makes the word word * factor + added, so that it tells afterwards in which order such dispatches ran.
void multiplyAdd(id<MTLCommandBuffer>, id<MTLBuffer> word, uint32_t factor, uint32_t added);

// One image of a texture, rows packed, copied out by the GPU.
NSData *bytesOf(id<MTLTexture>, NSUInteger bytesPerPixel, NSUInteger level = 0, NSUInteger slice = 0,
                MTLBlitOption = MTLBlitOptionNone);
template <class T> std::vector<T> read(id<MTLTexture> texture, NSUInteger level = 0, NSUInteger slice = 0,
                                       MTLBlitOption options = MTLBlitOptionNone) {
    NSData *bytes = bytesOf(texture, sizeof(T), level, slice, options);
    const T *first = static_cast<const T *>(bytes.bytes);
    return {first, first + bytes.length / sizeof(T)};
}
std::vector<float> depths(id<MTLTexture>, NSUInteger slice = 0);            // of a Depth32Float texture
std::vector<Color> colors(id<MTLTexture>, NSUInteger level = 0, NSUInteger slice = 0);   // decoded from any format of pixelFormats()
// Tightly packed pixels into one image of a texture, by the GPU.
void fill(id<MTLTexture>, const void *pixels, NSUInteger bytesPerPixel, NSUInteger level = 0, NSUInteger slice = 0);

// Compares every pixel of an image with what the function says it should be.
using Expected = Color (^)(int x, int y);
void expectPixels(const std::vector<Color> &, int width, NSString *what, Expected, float tolerance = 0);
void expectPixels(id<MTLTexture>, NSString *what, Expected, float tolerance = 0);
