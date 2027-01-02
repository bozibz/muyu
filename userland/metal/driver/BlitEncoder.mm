// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "BlitEncoder.h"
#import "Events.h"
#import "IndirectCommands.h"
#import "Tensor.h"
#import "Transfers.h"

#include <memory>

namespace {

constexpr Units blitUnits = bit(UnitTransfer) | bit(UnitCompute);         // which some textures and indirect commands are copied by

}  // namespace

@implementation AdrenoBlitEncoder {
    Recording *_recording;
    PassSamples _samples;
    Copies _copies;                                    // up to date
    std::unique_ptr<Transfers> _transfers;
}

- (instancetype)initWithCommandBuffer:(AdrenoCommandBuffer *)commandBuffer samples:(PassSamples)samples {
    if (!(self = [super initWithCommandBuffer:commandBuffer])) return nil;
    _recording = commandBuffer->_recording.get();
    _samples = std::move(samples);
    _samples.start(*_recording);
    _transfers = std::make_unique<Transfers>(*_recording, _copies, true);
    _recording->hazards.beginEncoder();
    return self;
}

- (void)refuse:(SEL)method { _recording->refuse(method); }
- (NSUInteger)getType { return 2; }                    // blit, as the base class numbers its encoders

- (void)endEncoding {
    _copies.writeBack(*_recording);
    _samples.end(*_recording);
    [super endEncoding];
}

#include "TransferCommon.inc"

- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range pattern4:(uint32_t)pattern {
    if (range.location % 4 || range.length % 4) return [self refuse:_cmd];
    _transfers->fill((AdrenoBuffer *)buffer, range, pattern);
}
- (void)copyFromTexture:(id<MTLTexture>)source
              sourceSlice:(NSUInteger)sourceSlice
              sourceLevel:(NSUInteger)sourceLevel
             sourceOrigin:(MTLOrigin)sourceOrigin
               sourceSize:(MTLSize)size
                toTexture:(id<MTLTexture>)destination
         destinationSlice:(NSUInteger)destinationSlice
         destinationLevel:(NSUInteger)destinationLevel
        destinationOrigin:(MTLOrigin)destinationOrigin
                  options:(MTLBlitOption)options {
    if (options != MTLBlitOptionNone) return [self refuse:_cmd];
    [self copyFromTexture:source sourceSlice:sourceSlice sourceLevel:sourceLevel sourceOrigin:sourceOrigin sourceSize:size
                toTexture:destination destinationSlice:destinationSlice destinationLevel:destinationLevel destinationOrigin:destinationOrigin];
}

- (void)resolveCounters:(id<MTLCounterSampleBuffer>)buffer
                inRange:(NSRange)range
      destinationBuffer:(id<MTLBuffer>)destination
      destinationOffset:(NSUInteger)offset {
    if (!_transfers->resolve((AdrenoCounterSampleBuffer *)buffer, range, (AdrenoBuffer *)destination, offset)) [self refuse:_cmd];
}

// ---- order

- (void)waitForFence:(id<MTLFence>)fence { _recording->waitForFence((AdrenoFence *)fence, blitUnits); }
- (void)updateFence:(id<MTLFence>)fence { _recording->updateFence((AdrenoFence *)fence, blitUnits); }
- (void)barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before { _recording->hazards.wait(everyUnit, blitUnits); }
- (void)insertSplit {}

// The CPU sees the GPU's writes once the command buffer is done.
- (void)synchronizeResource:(id<MTLResource>)resource {}
- (void)synchronizeTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {}
- (void)optimizeContentsForTexture:(id<MTLTexture>)texture readAccessPattern:(NSInteger)pattern readAccessor:(NSInteger)accessor {}
- (void)optimizeContentsForTexture:(id<MTLTexture>)texture
                 readAccessPattern:(NSInteger)pattern
                      readAccessor:(NSInteger)accessor
                             slice:(NSUInteger)slice
                             level:(NSUInteger)level {}
- (void)invalidateCompressedTexture:(id<MTLTexture>)texture {}
- (void)invalidateCompressedTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {}

REFUSED(fillTexture:(id<MTLTexture>)texture level:(NSUInteger)level slice:(NSUInteger)slice region:(MTLRegion)region
              bytes:(const void *)bytes length:(NSUInteger)length)
REFUSED(fillTexture:(id<MTLTexture>)texture level:(NSUInteger)level slice:(NSUInteger)slice region:(MTLRegion)region color:(MTLClearColor)color)
REFUSED(fillTexture:(id<MTLTexture>)texture level:(NSUInteger)level slice:(NSUInteger)slice region:(MTLRegion)region color:(MTLClearColor)color
        pixelFormat:(MTLPixelFormat)format)
// The GPU does not count what is read of a sparse texture's tiles.
REFUSED(getTextureAccessCounters:(id<MTLTexture>)texture region:(MTLRegion)region mipLevel:(NSUInteger)level slice:(NSUInteger)slice
                   resetCounters:(BOOL)reset countersBuffer:(id<MTLBuffer>)buffer countersBufferOffset:(NSUInteger)offset)
REFUSED(resetTextureAccessCounters:(id<MTLTexture>)texture region:(MTLRegion)region mipLevel:(NSUInteger)level slice:(NSUInteger)slice)
REFUSED(sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)buffer atSampleIndex:(NSUInteger)index withBarrier:(BOOL)barrier)

@end
