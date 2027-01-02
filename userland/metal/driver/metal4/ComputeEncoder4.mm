// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "ComputeEncoder4.h"
#import "../Builds.h"
#import "../Dispatches.h"
#import "../Events.h"
#import "../Tensor.h"
#import "../Transfers.h"
#import "ArgumentTable.h"
#import "CounterHeap.h"

@implementation AdrenoComputeEncoder4 {
    Recording *_recording;
    Copies _copies;                                    // up to date
    std::unique_ptr<Dispatches> _dispatches;
    std::unique_ptr<Transfers> _transfers;
    std::unique_ptr<Builds> _builds;
    Barrier _after;                                    // between this encoder and all that comes after it
}

- (instancetype)initWithCommandBuffer:(AdrenoCommandBuffer4 *)commandBuffer {
    if (!(self = [super initWithCommandAllocator:commandBuffer.commandAllocator])) return nil;
    [self setCommandBuffer:commandBuffer];
    _recording = commandBuffer->_recorded->recording.get();
    _dispatches = std::make_unique<Dispatches>(*_recording, _copies, false);
    _transfers = std::make_unique<Transfers>(*_recording, _copies, false);
    _builds = std::make_unique<Builds>(*_recording, false);
    _recording->hazards.beginEncoder();
    return self;
}

- (void)endEncoding {
    _copies.writeBack(*_recording);
    _recording->hazards.wait(_after);
    [super endEncoding];
}

- (void)refuse:(SEL)method { _recording->refuse(method); }
- (MTLStages)stages { return MTLStageDispatch | MTLStageBlit | MTLStageAccelerationStructure; }

#include "../TransferCommon.inc"

- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range pattern4:(uint32_t)pattern {
    if (range.location % 4 || range.length % 4) return [self refuse:_cmd];
    _transfers->fill((AdrenoBuffer *)buffer, range, pattern);
}

// ---- dispatching

- (void)setArgumentTable:(id<MTL4ArgumentTable>)argumentTable {
    AdrenoArgumentTable *table = (AdrenoArgumentTable *)argumentTable;
    if (table) _recording->upkeep.retain(table, table->_retainer);
    _dispatches->setTable(table ? table->_arguments : _dispatches->arguments);     // which is empty
}
- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipeline { _dispatches->setPipeline((AdrenoComputePipeline *)pipeline); }
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index { _dispatches->setThreadgroupMemory(length, index); }
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height { _dispatches->setImageblock(width, height); }

- (void)dispatchThreadgroups:(MTLSize)threadgroups threadsPerThreadgroup:(MTLSize)threads { _dispatches->dispatchThreadgroups(threadgroups, threads); }
- (void)dispatchThreads:(MTLSize)grid threadsPerThreadgroup:(MTLSize)threads { _dispatches->dispatchThreads(grid, threads); }
- (void)dispatchThreadgroupsWithIndirectBuffer:(MTLGPUAddress)arguments threadsPerThreadgroup:(MTLSize)threads {
    _dispatches->dispatchIndirect(arguments, nil, threads);
}
- (void)dispatchThreadsWithIndirectBuffer:(MTLGPUAddress)arguments { _dispatches->dispatchThreadsIndirect(arguments); }
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)commands withRange:(NSRange)range {
    if (!_dispatches->execute((AdrenoIndirectCommands *)commands, range)) [self refuse:_cmd];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)commands indirectBuffer:(MTLGPUAddress)range {
    if (!_dispatches->execute((AdrenoIndirectCommands *)commands, range, nil)) [self refuse:_cmd];
}

- (void)writeTimestampWithGranularity:(MTL4TimestampGranularity)granularity
                             intoHeap:(id<MTL4CounterHeap>)counterHeap
                              atIndex:(NSUInteger)index {
    AdrenoCounterHeap *heap = (AdrenoCounterHeap *)counterHeap;
    _recording->upkeep.retain(heap->_entries);
    adreno::writeTimestamp(_recording->commands(), [heap addressOf:index], true);
    _recording->hazards.markIndirectWrites(bit(UnitTransfer));
}

// ---- order

- (void)barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before options:(NSUInteger)options {
    _dispatches->wait(everyUnitOf(after) | aliasUnitOf(options), everyUnitOf(before) | aliasUnitOf(options));
}
- (void)barrierAfterEncoderStages:(MTLStages)after beforeEncoderStages:(MTLStages)before options:(NSUInteger)options {
    _dispatches->wait(everyUnitOf(after) | aliasUnitOf(options), everyUnitOf(before) | aliasUnitOf(options));
}
- (void)barrierAfterStages:(MTLStages)after beforeQueueStages:(MTLStages)before options:(NSUInteger)options {
    _after.add(everyUnitOf(after) | aliasUnitOf(options), everyUnitOf(before) | aliasUnitOf(options));
}
- (void)waitForFence:(id<MTLFence>)fence beforeEncoderStages:(MTLStages)stages {
    _recording->waitForFence((AdrenoFence *)fence, everyUnitOf(stages));
}
- (void)updateFence:(id<MTLFence>)fence afterEncoderStages:(MTLStages)stages {
    _recording->updateFence((AdrenoFence *)fence, everyUnitOf(stages));
}

REFUSED(setToolsDispatchBufferSPI:(NSUInteger)buffer atIndex:(NSUInteger)index)
REFUSED(fillTexture:(id<MTLTexture>)texture level:(NSUInteger)level slice:(NSUInteger)slice region:(MTLRegion)region
              bytes:(const void *)bytes length:(NSUInteger)length)

#include "EncoderCommon4.inc"
#include "AccelerationCommands4.inc"

@end
