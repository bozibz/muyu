// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "CommandBuffer4.h"
#import "../Events.h"
#import "ComputeEncoder4.h"
#import "CounterHeap.h"
#import "RenderEncoder4.h"

#include <iterator>

void OpenPass::join(OpenPass &&next) {
    pass->storeAs(*next.pass);
    std::ranges::move(next.parts, std::back_inserter(parts));
    next = {};
}

void OpenPass::record(Recording &recording) {
    std::vector<PassPart *> all;
    for (const auto &part : parts) all.push_back(part.get());
    pass->record(recording, all);
    *this = {};
}

void Recorded::add(OpenPass &&encoded, MTL4RenderEncoderOptions options) {
    const bool suspends = options & MTL4RenderEncoderOptionSuspending;
    if (options & MTL4RenderEncoderOptionResuming) {
        OpenPass &resumed = tail.pass ? tail : head;
        if (!resumed.pass) resumed = std::move(encoded);           // the head begins
        else if (&resumed == &tail || headSuspends) resumed.join(std::move(encoded));
        else return recording->fail(@"a render encoder that resumes none");
        if (&resumed == &head) headSuspends = suspends;
    } else {
        if (tail.pass) tail.record(*recording);        // that nothing resumed
        tail = std::move(encoded);
    }
    if (tail.pass && !suspends) tail.record(*recording);
}

// Metal has a queue of its own run the networks, once this queue has done all that is before them; what comes after waits for the last. So
// nothing is left to wait for in here.
@interface AdrenoNetworkEncoder4 : _MTL4MachineLearningCommandEncoder
@end

@implementation AdrenoNetworkEncoder4
- (void)endEncoding {
    [(AdrenoCommandBuffer4 *)self.commandBuffer encodeWaitForEvent:self.event value:self.endEventValue];
    [super endEncoding];
}
- (void)barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before options:(NSUInteger)options {}
- (void)barrierAfterEncoderStages:(MTLStages)after beforeEncoderStages:(MTLStages)before options:(NSUInteger)options {}
- (void)barrierAfterStages:(MTLStages)after beforeQueueStages:(MTLStages)before options:(NSUInteger)options {}
- (void)waitForFence:(id<MTLFence>)fence beforeEncoderStages:(MTLStages)stages {}
- (void)updateFence:(id<MTLFence>)fence afterEncoderStages:(MTLStages)stages {}
@end

@implementation AdrenoCommandBuffer4 {
    AdrenoDevice *__unsafe_unretained _device;
}

- (instancetype)initWithDevice:(AdrenoDevice *)device {
    if ((self = [super initWithDevice:device])) _device = device;
    return self;
}
- (void)refuse:(SEL)method { _recorded->recording->refuse(method); }

- (void)beginCommandBufferWithAllocator:(id<MTL4CommandAllocator>)allocator {
    [super beginCommandBufferWithAllocator:allocator];
    [self clearMLCommandEncoderList];                  // of the last commit
    _recorded = std::make_unique<Recorded>(_device);
}
- (void)beginCommandBufferWithAllocator:(id<MTL4CommandAllocator>)allocator options:(MTL4CommandBufferOptions *)options {
    [super beginCommandBufferWithAllocator:allocator options:options];
    [self clearMLCommandEncoderList];
    _recorded = std::make_unique<Recorded>(_device);
}
- (void)endCommandBuffer {}

// ---- encoders

- (id<MTL4RenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)descriptor {
    return [self renderCommandEncoderWithDescriptor:descriptor options:MTL4RenderEncoderOptionNone];
}
- (id<MTL4RenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)descriptor options:(MTL4RenderEncoderOptions)options {
    return [[AdrenoRenderEncoder4 alloc] initWithCommandBuffer:self descriptor:descriptor options:options];
}
- (id<MTL4ComputeCommandEncoder>)computeCommandEncoder { return [[AdrenoComputeEncoder4 alloc] initWithCommandBuffer:self]; }
- (id<MTL4MachineLearningCommandEncoder>)machineLearningCommandEncoder {
    AdrenoNetworkEncoder4 *encoder = [[AdrenoNetworkEncoder4 alloc] initWithCommandBuffer:self allocator:self.commandAllocator];
    [encoder setCommandBuffer:self];
    [self encodeSignalEvent:encoder.event value:encoder.startEventValue];
    return encoder;
}

// ---- events, which system frameworks order command buffers by as in Metal 3

- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value { _recorded->recording->signalEvent((AdrenoEvent *)event, value); }
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value { _recorded->recording->waitForEvent((AdrenoEvent *)event, value); }
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value timeout:(uint32_t)timeout { [self encodeWaitForEvent:event value:value]; }

// ---- timestamps

- (void)writeTimestampIntoHeap:(id<MTL4CounterHeap>)counterHeap atIndex:(NSUInteger)index {
    AdrenoCounterHeap *heap = (AdrenoCounterHeap *)counterHeap;
    _recorded->recording->upkeep.retain(heap->_entries);
    adreno::writeTimestamp(_recorded->recording->commands(), [heap addressOf:index], true);
    _recorded->recording->hazards.markIndirectWrites(bit(UnitTransfer));
}
- (void)resolveCounterHeap:(id<MTL4CounterHeap>)counterHeap
                 withRange:(NSRange)range
                intoBuffer:(MTL4BufferRange)buffer
                 waitFence:(id<MTLFence>)waited
               updateFence:(id<MTLFence>)updated {
    AdrenoCounterHeap *heap = (AdrenoCounterHeap *)counterHeap;
    Recording &recording = *_recorded->recording;
    if (!heap || ![heap has:range] || buffer.bufferAddress % _device.limits->minConstantBufferAlignmentBytes ||
        range.length > buffer.length / sizeof(MTL4TimestampHeapEntry))
        return [self refuse:_cmd];
    recording.hazards.beginEncoder();
    if (waited) recording.waitForFence((AdrenoFence *)waited, bit(UnitCompute));
    [heap resolve:range to:buffer.bufferAddress in:recording];
    recording.markIndirectWrites(bit(UnitCompute));
    if (updated) recording.updateFence((AdrenoFence *)updated, bit(UnitCompute));
}
- (void)resolveCounterHeap:(id<MTL4CounterHeap>)counterHeap
                 withRange:(NSRange)range
                intoBuffer:(id<MTLBuffer>)buffer
                  atOffset:(NSUInteger)offset
                 waitFence:(id<MTLFence>)waited
               updateFence:(id<MTLFence>)updated {
    if (!buffer || offset > buffer.length) return [self refuse:_cmd];
    const MTL4BufferRange destination = {buffer.gpuAddress + offset, buffer.length - offset};
    [self resolveCounterHeap:counterHeap withRange:range intoBuffer:destination waitFence:waited updateFence:updated];
}

REFUSED_OBJECT(sampledComputeCommandEncoder:(MTL4SampledProgram *)programs capacity:(NSUInteger)capacity)
REFUSED_OBJECT(sampledRenderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)descriptor programInfoBuffer:(MTL4SampledProgram *)programs
                                                capacity:(NSUInteger)capacity)

- (void)useResidencySet:(id<MTLResidencySet>)set { _recorded->recording->use((AdrenoResidencySet *)set); }
- (void)useResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])sets count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; i++) [self useResidencySet:sets[i]];
}

@end

// Each recording has its own memory, which goes back when the GPU is done with it.
@implementation AdrenoCommandAllocator
- (uint64_t)allocatedSize { return 0; }
@end
