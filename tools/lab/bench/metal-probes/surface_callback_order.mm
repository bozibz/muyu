// SPDX-License-Identifier: MIT
// Build with xcrun clang++ -O2 -std=c++17 -fobjc-arc -framework Foundation
// -framework Metal -framework IOSurface surface_callback_order.mm -o surface_order
// Use --require-visible to assert the additional ordering on this driver only.
// The scheduled read deliberately samples an unsynchronized pixel. It measures
// this driver's handoff timing, not a Metal guarantee about scheduled handlers.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    const bool requireVisible = argc == 2 && !strcmp(argv[1], "--require-visible");
    if (argc != 1 && !requireVisible) return 2;
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        if (!queue) return 2;

        const NSUInteger side = 1024;
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
            (id)kIOSurfaceWidth: @(side), (id)kIOSurfaceHeight: @(side),
            (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @(side * 4),
            (id)kIOSurfacePixelFormat: @(0x42475241)
        });
        if (!surface) return 2;
        MTLTextureDescriptor *desc = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                         width:side height:side mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
        const volatile uint32_t *pixels = (const volatile uint32_t *)IOSurfaceGetBaseAddress(surface);
        const size_t last = (side - 1) * (IOSurfaceGetBytesPerRow(surface) / 4) + side - 1;
        if (!tex || !pixels) {
            CFRelease(surface);
            return 2;
        }

        __block unsigned scheduled = 0, early = 0, completed = 0, stale = 0, outOfOrder = 0;
        const unsigned samples = 90;
        bool failed = false;
        for (unsigned n = 1; n <= samples; ++n) {
            @autoreleasepool {
                id<MTLCommandBuffer> writer = [queue commandBuffer];
                id<MTLCommandBuffer> marker = [queue commandBuffer];
                if (!writer || !marker) { failed = true; break; }
                for (int pass = 0; pass < 20; ++pass) {
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    MTLRenderPassColorAttachmentDescriptor *color = rp.colorAttachments[0];
                    color.texture = tex;
                    color.loadAction = MTLLoadActionClear;
                    color.storeAction = MTLStoreActionStore;
                    color.clearColor = MTLClearColorMake(pass == 19 ? n / 255.0 : 0, 0, 0, 1);
                    id<MTLRenderCommandEncoder> enc = [writer renderCommandEncoderWithDescriptor:rp];
                    if (!enc) { failed = true; break; }
                    [enc endEncoding];
                }
                if (failed) break;
                const uint32_t expected = 0xff000000u | (n << 16);
                [marker addScheduledHandler:^(id<MTLCommandBuffer>) {
                    if (pixels[last] != expected) ++early;
                    if (++scheduled != n || completed != n - 1) ++outOfOrder;
                }];
                [marker addCompletedHandler:^(id<MTLCommandBuffer>) {
                    if (pixels[last] != expected) ++stale;
                    if (++completed != n || scheduled != n) ++outOfOrder;
                }];
                if (n % 2) {
                    [writer commit];
                    [marker commit];
                } else {
                    // Enqueue order must win even when commits arrive in reverse.
                    [writer enqueue];
                    [marker enqueue];
                    [marker commit];
                    [writer commit];
                }
                [marker waitUntilCompleted];
                [writer waitUntilCompleted];
                if (writer.error || marker.error) { failed = true; break; }
            }
        }
        CFRelease(surface);
        printf("scheduled=%u early=%u completed=%u stale=%u order_errors=%u\n",
               scheduled, early, completed, stale, outOfOrder);
        return failed || scheduled != samples || completed != samples ||
               stale || outOfOrder || (requireVisible && early);
    }
}
