// SPDX-License-Identifier: MIT
// 21-item Metal + CoreImage + CARenderer pixel regression suite for macOS 27 (arm64e).
// Compares target Adreno X1-85 (NativeAdrenoMetalV2) output against mac-builder golden reference.
#import <AppKit/AppKit.h>
#import <CoreImage/CoreImage.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t f32_to_f16(float f) {
    uint32_t x;
    memcpy(&x, &f, sizeof(x));
    uint32_t sign = (x >> 16) & 0x8000u;
    int exp = (int)((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = x & 0x7FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return (uint16_t)sign;
        mant |= 0x800000u;
        return (uint16_t)(sign | (mant >> (14 - exp)));
    }
    if (exp >= 31) return (uint16_t)(sign | 0x7C00u);
    return (uint16_t)(sign | ((uint32_t)exp << 10) | (mant >> 13));
}

static NSString *const kShaderSrc = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"\n"
"struct VOut { float4 pos [[position]]; float2 uv; };\n"
"\n"
"vertex VOut v_quad(uint vid [[vertex_id]]) {\n"
"    const float2 pos[6] = {\n"
"        float2(-1.0, -1.0), float2(1.0, -1.0), float2(-1.0, 1.0),\n"
"        float2(-1.0,  1.0), float2(1.0, -1.0), float2( 1.0, 1.0)\n"
"    };\n"
"    const float2 uv[6] = {\n"
"        float2(0.0, 1.0), float2(1.0, 1.0), float2(0.0, 0.0),\n"
"        float2(0.0, 0.0), float2(1.0, 1.0), float2(1.0, 0.0)\n"
"    };\n"
"    VOut o;\n"
"    o.pos = float4(pos[vid], 0.0, 1.0);\n"
"    o.uv = uv[vid];\n"
"    return o;\n"
"}\n"
"\n"
"fragment float4 f_grad(VOut in [[stage_in]]) {\n"
"    return float4(in.uv.x, in.uv.y, 0.5 * (1.0 - in.uv.x), 1.0);\n"
"}\n"
"\n"
"fragment float4 f_tex_rgba(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler s [[sampler(0)]]) {\n"
"    return tex.sample(s, in.uv);\n"
"}\n"
"\n"
"fragment float4 f_tex_r8(VOut in [[stage_in]], texture2d<float> mask [[texture(0)]], sampler s [[sampler(0)]]) {\n"
"    float m = mask.sample(s, in.uv, level(1.0)).r;\n"
"    return float4(0.15, 0.65 * m, 0.95 * m, 1.0);\n"
"}\n"
"\n"
"fragment float4 f_quad_4x(VOut in [[stage_in]],\n"
"                          texture2d<float> t0 [[texture(0)]],\n"
"                          texture2d<float> t1 [[texture(1)]],\n"
"                          texture2d<float> t2 [[texture(2)]],\n"
"                          texture2d<float> t3 [[texture(3)]],\n"
"                          sampler s [[sampler(0)]]) {\n"
"    float2 q = fract(in.uv * 2.0);\n"
"    if (in.uv.x < 0.5 && in.uv.y < 0.5) return t0.sample(s, q);\n"
"    if (in.uv.x >= 0.5 && in.uv.y < 0.5) return t1.sample(s, q);\n"
"    if (in.uv.x < 0.5 && in.uv.y >= 0.5) return t2.sample(s, q);\n"
"    return t3.sample(s, q);\n"
"}\n"
"\n"
"vertex float4 v_tri(uint vid [[vertex_id]]) {\n"
"    const float2 p[3] = { float2(0.0, 0.8), float2(-0.75, -0.65), float2(0.75, -0.65) };\n"
"    return float4(p[vid], 0.0, 1.0);\n"
"}\n"
"\n"
"fragment float4 f_tri_color() {\n"
"    return float4(0.92, 0.34, 0.18, 1.0);\n"
"}\n"
"\n"
"fragment float4 f_fbfetch_pass1(VOut in [[stage_in]]) {\n"
"    return float4(in.uv.x * 0.8, 0.25, 0.7 * (1.0 - in.uv.y), 1.0);\n"
"}\n"
"\n"
"fragment float4 f_fbfetch_pass2(VOut in [[stage_in]], float4 prev [[color(0)]]) {\n"
"    float ring = smoothstep(0.32, 0.34, length(in.uv - float2(0.5)));\n"
"    float4 overlay = float4(0.95, 0.85, 0.20, 1.0);\n"
"    return mix(overlay, prev * 0.75 + float4(0.1, 0.15, 0.2, 0.0), ring);\n"
"}\n"
"\n"
"kernel void k_tgmem(texture2d<float, access::write> outTex [[texture(0)]],\n"
"                    uint2 gid [[thread_position_in_grid]],\n"
"                    uint2 lid [[thread_position_in_threadgroup]],\n"
"                    uint2 tid [[threadgroup_position_in_grid]]) {\n"
"    threadgroup float tile[8][8];\n"
"    tile[lid.y][lid.x] = float((lid.x ^ lid.y) & 7) / 7.0;\n"
"    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
"    if (gid.x < outTex.get_width() && gid.y < outTex.get_height()) {\n"
"        float v = tile[lid.y][lid.x];\n"
"        float cx = float(tid.x) / 16.0;\n"
"        float cy = float(tid.y) / 16.0;\n"
"        outTex.write(float4(v, cx, cy, 1.0), gid);\n"
"    }\n"
"}\n";

static void saveBGRA8(const uint8_t *bgra, int w, int h, NSString *dir, NSString *name) {
    size_t n = (size_t)w * (size_t)h * 4;
    NSMutableData *rgba = [NSMutableData dataWithLength:n];
    uint8_t *dst = (uint8_t *)rgba.mutableBytes;
    for (size_t i = 0; i < (size_t)w * (size_t)h; i++) {
        dst[i * 4 + 0] = bgra[i * 4 + 2];
        dst[i * 4 + 1] = bgra[i * 4 + 1];
        dst[i * 4 + 2] = bgra[i * 4 + 0];
        dst[i * 4 + 3] = bgra[i * 4 + 3];
    }
    [rgba writeToFile:[NSString stringWithFormat:@"%@/%@.rgba8", dir, name] atomically:YES];

    NSBitmapImageRep *rep = [[NSBitmapImageRep alloc]
        initWithBitmapDataPlanes:&dst
                      pixelsWide:w
                      pixelsHigh:h
                   bitsPerSample:8
                 samplesPerPixel:4
                        hasAlpha:YES
                        isPlanar:NO
                  colorSpaceName:NSDeviceRGBColorSpace
                    bitmapFormat:0
                     bytesPerRow:w * 4
                    bitsPerPixel:32];
    NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
    [png writeToFile:[NSString stringWithFormat:@"%@/%@.png", dir, name] atomically:YES];
    printf("  [ok] %s (%dx%d)\n", name.UTF8String, w, h);
}

static id<MTLTexture> makeRT(id<MTLDevice> dev, int w, int h, MTLPixelFormat fmt, NSUInteger samples) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    d.storageMode = (samples > 1) ? MTLStorageModePrivate : MTLStorageModeShared;
    if (samples > 1) {
        d.textureType = MTLTextureType2DMultisample;
        d.sampleCount = samples;
    }
    return [dev newTextureWithDescriptor:d];
}

static id<MTLRenderPipelineState> makeRPS(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *vs, NSString *fs,
                                          MTLPixelFormat fmt, NSUInteger samples, NSError **err) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:vs];
    d.fragmentFunction = [lib newFunctionWithName:fs];
    d.colorAttachments[0].pixelFormat = fmt;
    d.rasterSampleCount = samples;
    return [dev newRenderPipelineStateWithDescriptor:d error:err];
}

static id<MTLTexture> makeSmallBgraPattern(id<MTLDevice> dev, int w, int h, uint8_t cr, uint8_t cg, uint8_t cb) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
    uint8_t *px = (uint8_t *)malloc((size_t)w * (size_t)h * 4);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            size_t i = ((size_t)y * w + x) * 4;
            bool border = (x == 0 || y == 0 || x == w - 1 || y == h - 1);
            bool checker = (((x / 4) + (y / 4)) & 1) != 0;
            px[i + 0] = border ? 255 : (checker ? cb : (uint8_t)(cb / 3));
            px[i + 1] = border ? 255 : (checker ? cg : (uint8_t)(cg / 3));
            px[i + 2] = border ? 255 : (checker ? cr : (uint8_t)(cr / 3));
            px[i + 3] = 255;
        }
    }
    [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:px bytesPerRow:w * 4];
    free(px);
    return tex;
}

// Capture source pixels before Metal touches them. System icons can vary by OS build.
static void captureIcons(uint8_t icons[16][24 * 24 * 4]) {
    NSArray<NSString *> *paths = @[
        @"/System/Library/CoreServices/Finder.app",
        @"/System/Applications/Utilities/Activity Monitor.app",
        @"/System/Applications/Safari.app",
        @"/System/Applications/System Settings.app",
        @"/bin/zsh",
        @"/System/Library/CoreServices/Dock.app",
        @"/System/Applications/Utilities/Terminal.app",
        @"/System/Applications/Preview.app",
        @"/System/Applications/Notes.app",
        @"/System/Applications/Mail.app",
        @"/System/Applications/Calendar.app",
        @"/System/Applications/Reminders.app",
        @"/System/Applications/Photos.app",
        @"/System/Applications/Messages.app",
        @"/System/Applications/Music.app",
        @"/System/Applications/Utilities/Console.app"
    ];
    for (NSUInteger i = 0; i < 16; i++) {
        uint8_t *iconBuf = icons[i];
        NSImage *img = [[NSWorkspace sharedWorkspace] iconForFile:paths[i]];
        NSBitmapImageRep *rep = [[NSBitmapImageRep alloc]
            initWithBitmapDataPlanes:NULL pixelsWide:24 pixelsHigh:24
                       bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO
                      colorSpaceName:NSDeviceRGBColorSpace bitmapFormat:0
                         bytesPerRow:24 * 4 bitsPerPixel:32];
        NSGraphicsContext *gc = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
        [NSGraphicsContext saveGraphicsState];
        [NSGraphicsContext setCurrentContext:gc];
        [[NSColor clearColor] set];
        NSRectFill(NSMakeRect(0, 0, 24, 24));
        [img drawInRect:NSMakeRect(0, 0, 24, 24) fromRect:NSZeroRect operation:NSCompositingOperationCopy fraction:1.0];
        [gc flushGraphics];
        [NSGraphicsContext restoreGraphicsState];
        const uint8_t *src = [rep bitmapData];
        for (int k = 0; k < 24 * 24; k++) {
            iconBuf[k * 4 + 0] = src[k * 4 + 2];
            iconBuf[k * 4 + 1] = src[k * 4 + 1];
            iconBuf[k * 4 + 2] = src[k * 4 + 0];
            iconBuf[k * 4 + 3] = src[k * 4 + 3];
        }
    }
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        if (argc > 3) {
            fprintf(stderr, "usage: pixels [output-directory [13-icon-input.bgra]]\n");
            return 2;
        }
        NSString *outDir = (argc > 1) ? [NSString stringWithUTF8String:argv[1]] : @"/tmp/pixel-reg";
        [[NSFileManager defaultManager] createDirectoryAtPath:outDir
                                  withIntermediateDirectories:YES attributes:nil error:nil];

        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "No Metal device\n"); return 1; }
        printf("Device: %s\n", dev.name.UTF8String);

        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kShaderSrc options:nil error:&err];
        if (!lib) { fprintf(stderr, "Shader compile err: %s\n", err.localizedDescription.UTF8String); return 1; }

        id<MTLCommandQueue> q = [dev newCommandQueue];
        const int W = 128, H = 128;
        NSMutableData *buf = [NSMutableData dataWithLength:W * H * 4];

        MTLSamplerDescriptor *nearSd = [MTLSamplerDescriptor new];
        nearSd.minFilter = MTLSamplerMinMagFilterNearest;
        nearSd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> nearSamp = [dev newSamplerStateWithDescriptor:nearSd];

        // 01_solid_gradient_bgra8
        {
            id<MTLTexture> rt = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLRenderPipelineState> pso = makeRPS(dev, lib, @"v_quad", @"f_grad", MTLPixelFormatBGRA8Unorm, 1, &err);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            [rt getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            saveBGRA8(buf.bytes, W, H, outDir, @"01_solid_gradient_bgra8");
        }

        // 02_small_iosurface_16b
        {
            const int SW = 32, SH = 32;
            NSDictionary *props = @{
                (id)kIOSurfaceWidth: @(SW),
                (id)kIOSurfaceHeight: @(SH),
                (id)kIOSurfaceBytesPerElement: @4,
                (id)kIOSurfaceBytesPerRow: @(SW * 4),
                (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')
            };
            IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
            IOSurfaceLock(surf, 0, NULL);
            uint8_t *p = (uint8_t *)IOSurfaceGetBaseAddress(surf);
            size_t bpr = IOSurfaceGetBytesPerRow(surf);
            for (int y = 0; y < SH; y++) {
                for (int x = 0; x < SW; x++) {
                    uint8_t *px = p + y * bpr + x * 4;
                    px[0] = (uint8_t)((x * 8) & 0xFF);
                    px[1] = (uint8_t)((y * 8) & 0xFF);
                    px[2] = (uint8_t)(((x ^ y) * 8) & 0xFF);
                    px[3] = 255;
                }
            }
            IOSurfaceUnlock(surf, 0, NULL);
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:SW height:SH mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> stex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
            CFRelease(surf);

            id<MTLTexture> rt = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLRenderPipelineState> pso = makeRPS(dev, lib, @"v_quad", @"f_tex_rgba", MTLPixelFormatBGRA8Unorm, 1, &err);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:stex atIndex:0];
            [enc setFragmentSamplerState:nearSamp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            [rt getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            saveBGRA8(buf.bytes, W, H, outDir, @"02_small_iosurface_16b");
        }

        // 03_sampler_r8_alpha
        {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:64 height:64 mipmapped:YES];
            td.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> r8 = [dev newTextureWithDescriptor:td];
            uint8_t maskData[64 * 64];
            for (int y = 0; y < 64; y++)
                for (int x = 0; x < 64; x++)
                    maskData[y * 64 + x] = ((x / 8 + y / 8) & 1) ? 240 : 40;
            [r8 replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:maskData bytesPerRow:64];

            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterLinear;
            sd.magFilter = MTLSamplerMinMagFilterLinear;
            sd.mipFilter = MTLSamplerMipFilterLinear;
            id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:sd];

            id<MTLTexture> rt = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLRenderPipelineState> pso = makeRPS(dev, lib, @"v_quad", @"f_tex_r8", MTLPixelFormatBGRA8Unorm, 1, &err);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit generateMipmapsForTexture:r8];
            [blit endEncoding];

            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:r8 atIndex:0];
            [enc setFragmentSamplerState:samp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            [rt getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            saveBGRA8(buf.bytes, W, H, outDir, @"03_sampler_r8_alpha");
        }

        // 04_msaa4_resolve
        {
            id<MTLTexture> msaa = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 4);
            id<MTLTexture> res = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLRenderPipelineState> pso = makeRPS(dev, lib, @"v_tri", @"f_tri_color", MTLPixelFormatBGRA8Unorm, 4, &err);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = msaa;
            rpd.colorAttachments[0].resolveTexture = res;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.12, 0.22, 1.0);
            rpd.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            [res getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            saveBGRA8(buf.bytes, W, H, outDir, @"04_msaa4_resolve");
        }

        // 05_fb_fetch_blend
        {
            id<MTLTexture> rt = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLRenderPipelineState> p1 = makeRPS(dev, lib, @"v_quad", @"f_fbfetch_pass1", MTLPixelFormatBGRA8Unorm, 1, &err);
            id<MTLRenderPipelineState> p2 = makeRPS(dev, lib, @"v_quad", @"f_fbfetch_pass2", MTLPixelFormatBGRA8Unorm, 1, &err);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:p1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setRenderPipelineState:p2];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            [rt getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            saveBGRA8(buf.bytes, W, H, outDir, @"05_fb_fetch_blend");
        }

        // 06_coreimage_blur_icon
        {
            CIContext *cictx = [CIContext contextWithMTLDevice:dev];
            CIColor *bgCol = [CIColor colorWithRed:0.12 green:0.48 blue:0.92 alpha:1.0];
            CIImage *bg = [[CIImage imageWithColor:bgCol] imageByCroppingToRect:CGRectMake(0, 0, W, H)];
            CIColor *fgCol = [CIColor colorWithRed:0.95 green:0.95 blue:0.98 alpha:1.0];
            CIImage *fg = [[CIImage imageWithColor:fgCol] imageByCroppingToRect:CGRectMake(28, 28, 72, 72)];
            CIFilter *blur = [CIFilter filterWithName:@"CIGaussianBlur" keysAndValues:kCIInputImageKey, fg, kCIInputRadiusKey, @6.0, nil];
            CIImage *comp = [[blur.outputImage imageByCompositingOverImage:bg] imageByCroppingToRect:CGRectMake(0, 0, W, H)];
            CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            [cictx render:comp toBitmap:buf.mutableBytes rowBytes:W * 4 bounds:CGRectMake(0, 0, W, H) format:kCIFormatBGRA8 colorSpace:cs];
            CGColorSpaceRelease(cs);
            saveBGRA8(buf.bytes, W, H, outDir, @"06_coreimage_blur_icon");
        }

        // 07_compute_rw_tgmem
        {
            id<MTLTexture> rt = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLFunction> kf = [lib newFunctionWithName:@"k_tgmem"];
            id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:kf error:&err];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setTexture:rt atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(W / 8, H / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            [rt getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            saveBGRA8(buf.bytes, W, H, outDir, @"07_compute_rw_tgmem");
        }

        // 08_blit_copy_readback
        {
            id<MTLTexture> src = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLTexture> dst = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            uint8_t *tmp = (uint8_t *)malloc(W * H * 4);
            for (int y = 0; y < H; y++) {
                for (int x = 0; x < W; x++) {
                    size_t i = ((size_t)y * W + x) * 4;
                    tmp[i + 0] = (uint8_t)((x * 2) & 0xFF);
                    tmp[i + 1] = (uint8_t)((y * 2) & 0xFF);
                    tmp[i + 2] = (uint8_t)(((x + y)) & 0xFF);
                    tmp[i + 3] = 255;
                }
            }
            [src replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:tmp bytesPerRow:W * 4];
            free(tmp);

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                        toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            [dst getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            saveBGRA8(buf.bytes, W, H, outDir, @"08_blit_copy_readback");
        }

        // 09_rgba16f_small_32x32 (replaceRegion + ShaderRead|RenderTarget -> sample to BGRA8)
        {
            const int SW = 32, SH = 32;
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:SW height:SH mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            id<MTLTexture> f16tex = [dev newTextureWithDescriptor:td];
            uint16_t f16px[32 * 32 * 4];
            for (int y = 0; y < SH; y++) {
                for (int x = 0; x < SW; x++) {
                    size_t i = ((size_t)y * SW + x) * 4;
                    bool ring = (abs(x - 16) + abs(y - 16)) < 11;
                    f16px[i + 0] = f32_to_f16(ring ? 0.90f : (float)x / 31.0f);
                    f16px[i + 1] = f32_to_f16(ring ? 0.25f : (float)y / 31.0f);
                    f16px[i + 2] = f32_to_f16(ring ? 0.15f : 0.60f);
                    f16px[i + 3] = f32_to_f16(1.0f);
                }
            }
            [f16tex replaceRegion:MTLRegionMake2D(0, 0, SW, SH) mipmapLevel:0 withBytes:f16px bytesPerRow:SW * 8];

            id<MTLTexture> rt = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLRenderPipelineState> pso = makeRPS(dev, lib, @"v_quad", @"f_tex_rgba", MTLPixelFormatBGRA8Unorm, 1, &err);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:f16tex atIndex:0];
            [enc setFragmentSamplerState:nearSamp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            [rt getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            saveBGRA8(buf.bytes, W, H, outDir, @"09_rgba16f_small_32x32");
        }

        // 10_rgba16f_rt_and_blit (32x32 RGBA16Float RT -> blit to 32x32 RGBA16Float -> sample to 128x128 BGRA8)
        {
            const int SW = 32, SH = 32;
            id<MTLTexture> rt16 = makeRT(dev, SW, SH, MTLPixelFormatRGBA16Float, 1);
            id<MTLTexture> dst16 = makeRT(dev, SW, SH, MTLPixelFormatRGBA16Float, 1);
            id<MTLRenderPipelineState> p16 = makeRPS(dev, lib, @"v_tri", @"f_tri_color", MTLPixelFormatRGBA16Float, 1, &err);

            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd16 = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd16.colorAttachments[0].texture = rt16;
            rpd16.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd16.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.35, 0.75, 1.0);
            rpd16.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc16 = [cb renderCommandEncoderWithDescriptor:rpd16];
            [enc16 setRenderPipelineState:p16];
            [enc16 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc16 endEncoding];

            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromTexture:rt16 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(SW, SH, 1)
                        toTexture:dst16 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];

            id<MTLTexture> rt = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLRenderPipelineState> pso = makeRPS(dev, lib, @"v_quad", @"f_tex_rgba", MTLPixelFormatBGRA8Unorm, 1, &err);
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:dst16 atIndex:0];
            [enc setFragmentSamplerState:nearSamp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            [rt getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            saveBGRA8(buf.bytes, W, H, outDir, @"10_rgba16f_rt_and_blit");
        }

        // 11_small_bgra8_16_24_32 (16x16, 24x24, 32x32, 20x20 non-64px aligned small textures)
        {
            id<MTLTexture> t0 = makeSmallBgraPattern(dev, 16, 16, 240, 80, 60);
            id<MTLTexture> t1 = makeSmallBgraPattern(dev, 24, 24, 60, 220, 90);
            id<MTLTexture> t2 = makeSmallBgraPattern(dev, 32, 32, 70, 140, 245);
            id<MTLTexture> t3 = makeSmallBgraPattern(dev, 20, 20, 230, 190, 50);

            id<MTLTexture> rt = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLRenderPipelineState> pso = makeRPS(dev, lib, @"v_quad", @"f_quad_4x", MTLPixelFormatBGRA8Unorm, 1, &err);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:t0 atIndex:0];
            [enc setFragmentTexture:t1 atIndex:1];
            [enc setFragmentTexture:t2 atIndex:2];
            [enc setFragmentTexture:t3 atIndex:3];
            [enc setFragmentSamplerState:nearSamp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            [rt getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            saveBGRA8(buf.bytes, W, H, outDir, @"11_small_bgra8_16_24_32");
        }

        // 12_rgba16f_iosurface_32x32
        {
            const int SW = 32, SH = 32;
            NSDictionary *props = @{
                (id)kIOSurfaceWidth: @(SW),
                (id)kIOSurfaceHeight: @(SH),
                (id)kIOSurfaceBytesPerElement: @8,
                (id)kIOSurfaceBytesPerRow: @(SW * 8),
                (id)kIOSurfacePixelFormat: @((uint32_t)'RGhA')
            };
            IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
            if (!surf) {
                fprintf(stderr, "IOSurface RGhA creation failed\n");
            } else {
                IOSurfaceLock(surf, 0, NULL);
                uint8_t *p = (uint8_t *)IOSurfaceGetBaseAddress(surf);
                size_t bpr = IOSurfaceGetBytesPerRow(surf);
                for (int y = 0; y < SH; y++) {
                    uint16_t *row = (uint16_t *)(p + y * bpr);
                    for (int x = 0; x < SW; x++) {
                        bool cross = (abs(x - 16) < 3) || (abs(y - 16) < 3);
                        row[x * 4 + 0] = f32_to_f16(cross ? 0.95f : (float)x / 31.0f);
                        row[x * 4 + 1] = f32_to_f16(cross ? 0.95f : 0.20f);
                        row[x * 4 + 2] = f32_to_f16(cross ? 0.10f : (float)y / 31.0f);
                        row[x * 4 + 3] = f32_to_f16(1.0f);
                    }
                }
                IOSurfaceUnlock(surf, 0, NULL);
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:SW height:SH mipmapped:NO];
                td.usage = MTLTextureUsageShaderRead;
                id<MTLTexture> stex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
                CFRelease(surf);

                id<MTLTexture> rt = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
                id<MTLRenderPipelineState> pso = makeRPS(dev, lib, @"v_quad", @"f_tex_rgba", MTLPixelFormatBGRA8Unorm, 1, &err);
                id<MTLCommandBuffer> cb = [q commandBuffer];
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = rt;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setRenderPipelineState:pso];
                [enc setFragmentTexture:stex atIndex:0];
                [enc setFragmentSamplerState:nearSamp atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                [rt getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
                saveBGRA8(buf.bytes, W, H, outDir, @"12_rgba16f_iosurface_32x32");
            }
        }

        // 13_small_system_icons_composite (AppKit -> Metal 24x24 textures -> 128x128)
        {
            uint8_t icons[16][24 * 24 * 4];
            if (argc == 3) {
                NSData *input = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:argv[2]]];
                if (input.length != sizeof(icons)) {
                    fprintf(stderr, "Missing or invalid 16-icon BGRA input\n");
                    return 1;
                }
                memcpy(icons, input.bytes, sizeof(icons));
            } else {
                captureIcons(icons);
            }
            NSString *fixture = [outDir stringByAppendingPathComponent:@"13-icon-input.bgra"];
            if (![[NSData dataWithBytes:icons length:sizeof(icons)] writeToFile:fixture atomically:YES]) {
                fprintf(stderr, "Cannot save icon input\n");
                return 1;
            }
            id<MTLTexture> rt = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLRenderPipelineState> pso = makeRPS(dev, lib, @"v_quad", @"f_tex_rgba", MTLPixelFormatBGRA8Unorm, 1, &err);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.12, 0.12, 0.14, 1.0);
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso];
            [enc setFragmentSamplerState:nearSamp atIndex:0];
            // Check the 1:1 nearest-sampled texels independently of the reference GPU.
            for (NSUInteger i = 0; i < 16; i++) {
                uint8_t *iconBuf = icons[i];
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:24 height:24 mipmapped:NO];
                td.usage = MTLTextureUsageShaderRead;
                id<MTLTexture> itex = [dev newTextureWithDescriptor:td];
                [itex replaceRegion:MTLRegionMake2D(0, 0, 24, 24) mipmapLevel:0 withBytes:iconBuf bytesPerRow:24 * 4];
                int col = (int)(i % 4), row = (int)(i / 4);
                MTLViewport vp = { (double)(col * 32 + 4), (double)(row * 32 + 4), 24.0, 24.0, 0.0, 1.0 };
                [enc setViewport:vp];
                [enc setFragmentTexture:itex atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            }
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            [rt getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            saveBGRA8(buf.bytes, W, H, outDir, @"13_small_system_icons_composite");
            const uint8_t *output = buf.bytes;
            for (int i = 0; i < 16; i++) {
                for (int y = 0; y < 24; y++) {
                    int offset = ((i / 4 * 32 + 4 + y) * W + i % 4 * 32 + 4) * 4;
                    if (memcmp(output + offset, icons[i] + y * 24 * 4, 24 * 4) != 0) {
                        fprintf(stderr, "Icon %d row %d differs from source input\n", i, y);
                        return 1;
                    }
                }
            }
            printf("  [pass] 16 icon interiors match source bytes\n");
        }

        // 14_ubwc_private_b2t_bgra8_32x32 (MTLStorageModePrivate UBWC 4.0 + copyFromBuffer:toTexture:)
        {
            const int SW = 32, SH = 32;
            id<MTLBuffer> sbuf = [dev newBufferWithLength:SW * SH * 4 options:MTLResourceStorageModeShared];
            uint8_t *sp = (uint8_t *)sbuf.contents;
            for (int y = 0; y < SH; y++) {
                for (int x = 0; x < SW; x++) {
                    size_t i = ((size_t)y * SW + x) * 4;
                    bool block = ((x >= 8 && x < 24 && y >= 8 && y < 24));
                    sp[i + 0] = block ? 235 : 40;
                    sp[i + 1] = block ? 235 : 40;
                    sp[i + 2] = block ? 235 : 40;
                    sp[i + 3] = 255;
                }
            }
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:SW height:SH mipmapped:NO];
            td.storageMode = MTLStorageModePrivate;
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            id<MTLTexture> ptex = [dev newTextureWithDescriptor:td];

            id<MTLTexture> rt = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLRenderPipelineState> pso = makeRPS(dev, lib, @"v_quad", @"f_tex_rgba", MTLPixelFormatBGRA8Unorm, 1, &err);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromBuffer:sbuf sourceOffset:0 sourceBytesPerRow:SW * 4 sourceBytesPerImage:SW * SH * 4
                      sourceSize:MTLSizeMake(SW, SH, 1) toTexture:ptex destinationSlice:0 destinationLevel:0
               destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:ptex atIndex:0];
            [enc setFragmentSamplerState:nearSamp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            [rt getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            saveBGRA8(buf.bytes, W, H, outDir, @"14_ubwc_private_b2t_bgra8_32x32");
        }

        // 15_ubwc_private_b2t_rgba16f_32x32 (MTLStorageModePrivate RGBA16Float UBWC 4.0 + copyFromBuffer:toTexture:)
        {
            const int SW = 32, SH = 32;
            id<MTLBuffer> sbuf = [dev newBufferWithLength:SW * SH * 8 options:MTLResourceStorageModeShared];
            uint16_t *sp = (uint16_t *)sbuf.contents;
            for (int y = 0; y < SH; y++) {
                for (int x = 0; x < SW; x++) {
                    size_t i = ((size_t)y * SW + x) * 4;
                    bool inner = (abs(x - 16) < 8 && abs(y - 16) < 8);
                    sp[i + 0] = f32_to_f16(inner ? 0.90f : 0.15f);
                    sp[i + 1] = f32_to_f16(inner ? 0.30f : 0.70f);
                    sp[i + 2] = f32_to_f16(inner ? 0.20f : 0.85f);
                    sp[i + 3] = f32_to_f16(1.0f);
                }
            }
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:SW height:SH mipmapped:NO];
            td.storageMode = MTLStorageModePrivate;
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            id<MTLTexture> ptex = [dev newTextureWithDescriptor:td];

            id<MTLTexture> rt = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLRenderPipelineState> pso = makeRPS(dev, lib, @"v_quad", @"f_tex_rgba", MTLPixelFormatBGRA8Unorm, 1, &err);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromBuffer:sbuf sourceOffset:0 sourceBytesPerRow:SW * 8 sourceBytesPerImage:SW * SH * 8
                      sourceSize:MTLSizeMake(SW, SH, 1) toTexture:ptex destinationSlice:0 destinationLevel:0
               destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:ptex atIndex:0];
            [enc setFragmentSamplerState:nearSamp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            [rt getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            saveBGRA8(buf.bytes, W, H, outDir, @"15_ubwc_private_b2t_rgba16f_32x32");
        }

        // 16_ubwc_private_atlas_subrects (256x256 Private UBWC atlas with 4x 32x32 subrect copyFromBuffer)
        {
            const int AW = 256, AH = 256;
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:AW height:AH mipmapped:NO];
            td.storageMode = MTLStorageModePrivate;
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            id<MTLTexture> atlas = [dev newTextureWithDescriptor:td];

            id<MTLBuffer> sbuf = [dev newBufferWithLength:32 * 32 * 4 * 4 options:MTLResourceStorageModeShared];
            uint8_t *base = (uint8_t *)sbuf.contents;
            const uint8_t cols[4][3] = {{230, 60, 60}, {60, 220, 80}, {70, 130, 245}, {240, 200, 40}};
            for (int t = 0; t < 4; t++) {
                uint8_t *tp = base + t * 32 * 32 * 4;
                for (int y = 0; y < 32; y++) {
                    for (int x = 0; x < 32; x++) {
                        size_t i = ((size_t)y * 32 + x) * 4;
                        bool edge = (x < 2 || y < 2 || x >= 30 || y >= 30);
                        tp[i + 0] = edge ? 255 : cols[t][2];
                        tp[i + 1] = edge ? 255 : cols[t][1];
                        tp[i + 2] = edge ? 255 : cols[t][0];
                        tp[i + 3] = 255;
                    }
                }
            }
            id<MTLCommandBuffer> cb = [q commandBuffer];
            // Clear atlas first to dark slate
            MTLRenderPassDescriptor *crpd = [MTLRenderPassDescriptor renderPassDescriptor];
            crpd.colorAttachments[0].texture = atlas;
            crpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            crpd.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.12, 0.16, 1.0);
            crpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> cenc = [cb renderCommandEncoderWithDescriptor:crpd];
            [cenc endEncoding];

            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            const MTLOrigin origs[4] = {{0, 0, 0}, {32, 0, 0}, {16, 16, 0}, {48, 32, 0}};
            for (int t = 0; t < 4; t++) {
                [blit copyFromBuffer:sbuf sourceOffset:(NSUInteger)t * 32 * 32 * 4 sourceBytesPerRow:32 * 4
                 sourceBytesPerImage:32 * 32 * 4 sourceSize:MTLSizeMake(32, 32, 1)
                           toTexture:atlas destinationSlice:0 destinationLevel:0 destinationOrigin:origs[t]];
            }
            [blit endEncoding];

            id<MTLTexture> rt = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLRenderPipelineState> pso = makeRPS(dev, lib, @"v_quad", @"f_tex_rgba", MTLPixelFormatBGRA8Unorm, 1, &err);
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:atlas atIndex:0];
            [enc setFragmentSamplerState:nearSamp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            [rt getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            saveBGRA8(buf.bytes, W, H, outDir, @"16_ubwc_private_atlas_subrects");
        }

        // 17_ubwc_private_pooled_reuse (alloc -> render -> release x12 to hit BO pool, then partial b2t)
        {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:128 height:128 mipmapped:NO];
            td.storageMode = MTLStorageModePrivate;
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            id<MTLRenderPipelineState> pgrad = makeRPS(dev, lib, @"v_quad", @"f_grad", MTLPixelFormatBGRA8Unorm, 1, &err);
            for (int round = 0; round < 12; round++) {
                @autoreleasepool {
                    id<MTLTexture> tmp = [dev newTextureWithDescriptor:td];
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = tmp;
                    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc setRenderPipelineState:pgrad];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                    [enc endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                }
            }
            id<MTLTexture> reused = [dev newTextureWithDescriptor:td];
            id<MTLBuffer> sbuf = [dev newBufferWithLength:64 * 128 * 4 options:MTLResourceStorageModeShared];
            uint8_t *sp = (uint8_t *)sbuf.contents;
            for (int i = 0; i < 64 * 128; i++) { sp[i*4+0] = 220; sp[i*4+1] = 160; sp[i*4+2] = 40; sp[i*4+3] = 255; }
            id<MTLCommandBuffer> cb = [q commandBuffer];
            // Only the left half is overwritten. A fresh private texture has no
            // defined contents, so make the untouched half a preservation check.
            MTLRenderPassDescriptor *init = [MTLRenderPassDescriptor renderPassDescriptor];
            init.colorAttachments[0].texture = reused;
            init.colorAttachments[0].loadAction = MTLLoadActionClear;
            init.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.5, 0.75, 1.0);
            init.colorAttachments[0].storeAction = MTLStoreActionStore;
            [[cb renderCommandEncoderWithDescriptor:init] endEncoding];
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromBuffer:sbuf sourceOffset:0 sourceBytesPerRow:64 * 4 sourceBytesPerImage:64 * 128 * 4
                      sourceSize:MTLSizeMake(64, 128, 1) toTexture:reused destinationSlice:0 destinationLevel:0
               destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
            id<MTLTexture> rt = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLRenderPipelineState> pso = makeRPS(dev, lib, @"v_quad", @"f_tex_rgba", MTLPixelFormatBGRA8Unorm, 1, &err);
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:reused atIndex:0];
            [enc setFragmentSamplerState:nearSamp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            [rt getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            saveBGRA8(buf.bytes, W, H, outDir, @"17_ubwc_private_pooled_reuse");
        }

        // 18_nocopy_buf_b2t_private_32x32 (newBufferWithBytesNoCopy non-page-aligned -> copyFromBuffer:toTexture:)
        {
            const int SW = 32, SH = 32;
            size_t pageSz = 16384;
            uint8_t *rawMem = (uint8_t *)valloc(pageSz * 2);
            memset(rawMem, 0xAA, pageSz * 2);
            uint8_t *subPtr = rawMem + 1024; // non-page-aligned offset
            for (int y = 0; y < SH; y++) {
                for (int x = 0; x < SW; x++) {
                    size_t i = ((size_t)y * SW + x) * 4;
                    bool box = (x >= 4 && x < 28 && y >= 4 && y < 28);
                    subPtr[i + 0] = box ? 240 : 30;
                    subPtr[i + 1] = box ? 110 : 30;
                    subPtr[i + 2] = box ? 30 : 200;
                    subPtr[i + 3] = 255;
                }
            }
            id<MTLBuffer> ncbuf = [dev newBufferWithBytesNoCopy:subPtr length:SW * SH * 4 options:MTLResourceStorageModeShared
                                                  deallocator:^(void *ptr, NSUInteger len) { (void)ptr; (void)len; free(rawMem); }];
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:SW height:SH mipmapped:NO];
            td.storageMode = MTLStorageModePrivate;
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            id<MTLTexture> ptex = [dev newTextureWithDescriptor:td];

            id<MTLTexture> rt = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLRenderPipelineState> pso = makeRPS(dev, lib, @"v_quad", @"f_tex_rgba", MTLPixelFormatBGRA8Unorm, 1, &err);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromBuffer:ncbuf sourceOffset:0 sourceBytesPerRow:SW * 4 sourceBytesPerImage:SW * SH * 4
                      sourceSize:MTLSizeMake(SW, SH, 1) toTexture:ptex destinationSlice:0 destinationLevel:0
               destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:ptex atIndex:0];
            [enc setFragmentSamplerState:nearSamp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            [rt getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            saveBGRA8(buf.bytes, W, H, outDir, @"18_nocopy_buf_b2t_private_32x32");
        }

        // 19_rgba16f_512_atlas_replace_region (exact Activity Monitor NSTableView icon atlas: 512x512 RGBA16Float Linear + replaceRegion 32x32 bpr=256)
        {
            const int AW = 512, AH = 512;
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:AW height:AH mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> atlas = [dev newTextureWithDescriptor:td];
            uint16_t tile[32 * 32 * 4];
            for (int k = 0; k < 4; k++) {
                for (int y = 0; y < 32; y++) {
                    for (int x = 0; x < 32; x++) {
                        size_t i = ((size_t)y * 32 + x) * 4;
                        bool edge = (x < 2 || y < 2 || x >= 30 || y >= 30);
                        tile[i + 0] = f32_to_f16(edge ? 0.9f : (k == 0 ? 0.9f : (k == 3 ? 0.9f : 0.2f)));
                        tile[i + 1] = f32_to_f16(edge ? 0.9f : (k == 1 ? 0.85f : (k == 3 ? 0.8f : 0.2f)));
                        tile[i + 2] = f32_to_f16(edge ? 0.9f : (k == 2 ? 0.95f : 0.2f));
                        tile[i + 3] = f32_to_f16(1.0f);
                    }
                }
                [atlas replaceRegion:MTLRegionMake2D((NSUInteger)(k * 32), 0, 32, 32) mipmapLevel:0 withBytes:tile bytesPerRow:256];
            }
            id<MTLTexture> rt = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLRenderPipelineState> pso = makeRPS(dev, lib, @"v_quad", @"f_tex_rgba", MTLPixelFormatBGRA8Unorm, 1, &err);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:atlas atIndex:0];
            [enc setFragmentSamplerState:nearSamp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            [rt getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            saveBGRA8(buf.bytes, W, H, outDir, @"19_rgba16f_512_atlas_replace_region");
        }

        // 20: 512x512 RGBA16Float Managed atlas reused across GPU submit #1 -> replaceRegion -> GPU submit #2
        {
            const NSUInteger W = 192, H = 64, AW = 512, AH = 512;
            MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                           width:AW
                                                                                          height:AH
                                                                                       mipmapped:NO];
            ad.usage = MTLTextureUsageShaderRead;
            ad.storageMode = MTLStorageModeManaged;
            id<MTLTexture> atlas = [dev newTextureWithDescriptor:ad];
            uint16_t zero[4] = {0, 0, 0, 0};
            NSMutableData *blank = [NSMutableData dataWithLength:AW * AH * 8];
            [atlas replaceRegion:MTLRegionMake2D(0, 0, AW, AH) mipmapLevel:0 withBytes:blank.bytes bytesPerRow:AW * 8];

            NSMutableData *(^makeTile)(float, float, float) = ^NSMutableData *(float r0, float g0, float b0) {
                NSMutableData *td = [NSMutableData dataWithLength:32 * 32 * 8];
                uint16_t *p = (uint16_t *)td.mutableBytes;
                for (int y = 0; y < 32; y++) {
                    for (int x = 0; x < 32; x++) {
                        int border = (x < 3 || x >= 29 || y < 3 || y >= 29);
                        float r = border ? 1.0f : (r0 * (0.4f + 0.6f * (float)x / 31.0f));
                        float g = border ? 0.9f : (g0 * (0.4f + 0.6f * (float)y / 31.0f));
                        float b = border ? 0.1f : b0;
                        *p++ = f32_to_f16(r);
                        *p++ = f32_to_f16(g);
                        *p++ = f32_to_f16(b);
                        *p++ = f32_to_f16(1.0f);
                    }
                }
                return td;
            };

            NSData *t0 = makeTile(0.95f, 0.25f, 0.20f);
            NSData *t1 = makeTile(0.20f, 0.85f, 0.30f);
            [atlas replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:t0.bytes bytesPerRow:32 * 8];
            [atlas replaceRegion:MTLRegionMake2D(32, 0, 32, 32) mipmapLevel:0 withBytes:t1.bytes bytesPerRow:32 * 8];

            id<MTLTexture> rt1 = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLTexture> rt2 = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLRenderPipelineState> rps = makeRPS(dev, lib, @"v_quad", @"f_tex_rgba", MTLPixelFormatBGRA8Unorm, 1, &err);

            void (^drawAtlasTiles)(id<MTLTexture>, int) = ^(id<MTLTexture> rt, int count) {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = rt;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.15, 1.0);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setRenderPipelineState:rps];
                [enc setFragmentTexture:atlas atIndex:0];
                [enc setFragmentSamplerState:nearSamp atIndex:0];
                for (int i = 0; i < count; i++) {
                    float x0 = -1.0f + (float)(i * 32) * (2.0f / (float)W);
                    float x1 = x0 + 32.0f * (2.0f / (float)W);
                    float y0 = -0.5f, y1 = 0.5f;
                    float u0 = (float)(i * 32) / (float)AW;
                    float u1 = (float)(i * 32 + 32) / (float)AW;
                    float v0 = 0.0f, v1 = 32.0f / (float)AH;
                    float verts[] = {
                        x0, y0, u0, v1,
                        x1, y0, u1, v1,
                        x0, y1, u0, v0,
                        x0, y1, u0, v0,
                        x1, y0, u1, v1,
                        x1, y1, u1, v0,
                    };
                    [enc setVertexBytes:verts length:sizeof(verts) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                }
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
            };

            drawAtlasTiles(rt1, 2);

            NSData *t2 = makeTile(0.20f, 0.45f, 0.95f);
            NSData *t3 = makeTile(0.90f, 0.70f, 0.15f);
            NSData *t4 = makeTile(0.85f, 0.25f, 0.85f);
            [atlas replaceRegion:MTLRegionMake2D(64, 0, 32, 32) mipmapLevel:0 withBytes:t2.bytes bytesPerRow:32 * 8];
            [atlas replaceRegion:MTLRegionMake2D(96, 0, 32, 32) mipmapLevel:0 withBytes:t3.bytes bytesPerRow:32 * 8];
            [atlas replaceRegion:MTLRegionMake2D(128, 0, 32, 32) mipmapLevel:0 withBytes:t4.bytes bytesPerRow:32 * 8];

            drawAtlasTiles(rt2, 5);

            NSMutableData *buf = [NSMutableData dataWithLength:W * H * 4];
            [rt2 getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            saveBGRA8(buf.bytes, W, H, outDir, @"20_atlas_reuse_after_gpu_read");
        }

        // 21: FS_PREFETCH invalidation across PSO_A (textured) -> PSO_B (untextured) -> PSO_A (same texture)
        {
            const NSUInteger W = 128, H = 128;
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                           width:32
                                                                                          height:32
                                                                                       mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModeManaged;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            uint8_t src[32 * 32 * 4];
            for (int y = 0; y < 32; y++) {
                for (int x = 0; x < 32; x++) {
                    int idx = (y * 32 + x) * 4;
                    src[idx + 0] = (uint8_t)(255 - x * 7);
                    src[idx + 1] = (uint8_t)(y * 8);
                    src[idx + 2] = (uint8_t)((x + y) * 4);
                    src[idx + 3] = 255;
                }
            }
            [tex replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:src bytesPerRow:32 * 4];

            id<MTLTexture> rt = makeRT(dev, W, H, MTLPixelFormatBGRA8Unorm, 1);
            id<MTLRenderPipelineState> psoTex = makeRPS(dev, lib, @"v_quad", @"f_tex_rgba", MTLPixelFormatBGRA8Unorm, 1, &err);
            id<MTLRenderPipelineState> psoGrad = makeRPS(dev, lib, @"v_quad", @"f_grad", MTLPixelFormatBGRA8Unorm, 1, &err);

            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setFragmentTexture:tex atIndex:0];
            [enc setFragmentSamplerState:nearSamp atIndex:0];

            for (int row = 0; row < 4; row++) {
                float y0 = -1.0f + (float)row * 0.5f;
                float y1 = y0 + 0.5f;
                // Left: textured PSO_A
                {
                    float verts[] = {
                        -1.0f, y0, 0.0f, 1.0f,  -0.33f, y0, 1.0f, 1.0f,  -1.0f, y1, 0.0f, 0.0f,
                        -1.0f, y1, 0.0f, 0.0f,  -0.33f, y0, 1.0f, 1.0f,  -0.33f, y1, 1.0f, 0.0f,
                    };
                    [enc setRenderPipelineState:psoTex];
                    [enc setVertexBytes:verts length:sizeof(verts) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                }
                // Middle: untextured PSO_B (resets sp_init_tex in hardware)
                {
                    float verts[] = {
                        -0.33f, y0, 0.0f, 1.0f,   0.33f, y0, 1.0f, 1.0f,  -0.33f, y1, 0.0f, 0.0f,
                        -0.33f, y1, 0.0f, 0.0f,   0.33f, y0, 1.0f, 1.0f,   0.33f, y1, 1.0f, 0.0f,
                    };
                    [enc setRenderPipelineState:psoGrad];
                    [enc setVertexBytes:verts length:sizeof(verts) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                }
                // Right: back to textured PSO_A (must re-emit FS_PREFETCH even with identical payload)
                {
                    float verts[] = {
                         0.33f, y0, 0.0f, 1.0f,   1.0f, y0, 1.0f, 1.0f,   0.33f, y1, 0.0f, 0.0f,
                         0.33f, y1, 0.0f, 0.0f,   1.0f, y0, 1.0f, 1.0f,   1.0f, y1, 1.0f, 0.0f,
                    };
                    [enc setRenderPipelineState:psoTex];
                    [enc setVertexBytes:verts length:sizeof(verts) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                }
            }
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];

            NSMutableData *buf = [NSMutableData dataWithLength:W * H * 4];
            [rt getBytes:buf.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            saveBGRA8(buf.bytes, W, H, outDir, @"21_fs_prefetch_after_pso_switch");
        }
    }
    return 0;
}
