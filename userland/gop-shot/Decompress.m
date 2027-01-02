// SPDX-License-Identifier: BSD-2-Clause-Patent
// Decompress a UBWC scanout surface through a private placement-heap texture
// matching the GPU driver's layout (SurfacePixels.h).
#import <Metal/Metal.h>

#include <stdlib.h>
#include <string.h>

#include "GopShot.h"

int gop_shot_decompress(const GopShotHeader *raw, size_t bytes,
                        GopShotHeader **plain, size_t *plain_bytes)
{
    if (!raw || !plain || !plain_bytes || bytes <= sizeof *raw)
        return EPROTO;
    const size_t payload = bytes - sizeof *raw;
    const uint32_t width = raw->width;
    const uint32_t height = raw->height;
    if (gop_shot_frame_bytes(width, height, plain_bytes))
        return EPROTO;
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device)
            return ENODEV;
        MTLTextureDescriptor *image =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:width
                                                              height:height
                                                           mipmapped:NO];
        image.storageMode = MTLStorageModePrivate;
        image.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        if ([device heapTextureSizeAndAlignWithDescriptor:image].size != payload)
            return ENOTSUP;
        MTLHeapDescriptor *room = [MTLHeapDescriptor new];
        room.type = MTLHeapTypePlacement;
        room.storageMode = MTLStorageModePrivate;
        room.size = [device heapBufferSizeAndAlignWithLength:payload
                                                     options:MTLResourceStorageModePrivate].size;
        id<MTLHeap> heap = [device newHeapWithDescriptor:room];
        id<MTLBuffer> laid = [heap newBufferWithLength:payload
                                               options:MTLResourceStorageModePrivate
                                                offset:0];
        id<MTLTexture> texture = [heap newTextureWithDescriptor:image offset:0];
        id<MTLBuffer> in = [device newBufferWithBytes:raw + 1
                                               length:payload
                                              options:MTLResourceStorageModeShared];
        id<MTLBuffer> out = [device newBufferWithLength:*plain_bytes - sizeof *raw
                                                options:MTLResourceStorageModeShared];
        id<MTLFence> written = [device newFence];
        id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
        if (!laid || !texture || !in || !out || !written || !commands)
            return ENOMEM;
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit copyFromBuffer:in sourceOffset:0 toBuffer:laid destinationOffset:0 size:payload];
        [blit updateFence:written];
        [blit endEncoding];
        blit = [commands blitCommandEncoder];
        [blit waitForFence:written];
        [blit copyFromTexture:texture
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(width, height, 1)
                     toBuffer:out
            destinationOffset:0
       destinationBytesPerRow:width * 4u
     destinationBytesPerImage:out.length];
        [blit endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted)
            return EIO;
        GopShotHeader *frame = malloc(*plain_bytes);
        if (!frame)
            return ENOMEM;
        *frame = *raw;
        frame->format = GOP_SHOT_BGRA8;
        memcpy(frame + 1, out.contents, out.length);
        *plain = frame;
    }
    return 0;
}
