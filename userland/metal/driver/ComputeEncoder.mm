// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "ComputeEncoder.h"
#import "Dispatches.h"
#import "Events.h"
#import "FunctionTables.h"
#import "Heap.h"
#import "IndirectCommands.h"
#import "States.h"

#include <memory>

@implementation AdrenoComputeEncoder {
    AdrenoCommandBuffer *__unsafe_unretained _owner;
    Recording *_recording;
    MTLDispatchType _type;
    PassSamples _samples;
    Copies _copies;                                    // up to date
    std::unique_ptr<Dispatches> _dispatches;
}

- (instancetype)initWithCommandBuffer:(AdrenoCommandBuffer *)commandBuffer dispatchType:(MTLDispatchType)type samples:(PassSamples)samples {
    if (!(self = [super initWithCommandBuffer:commandBuffer])) return nil;
    _owner = commandBuffer;
    _recording = commandBuffer->_recording.get();
    _samples = std::move(samples);
    _samples.start(*_recording);
    _type = type;
    if (commandBuffer->_pooledDispatches) {
        _dispatches = std::move(commandBuffer->_pooledDispatches);
        _dispatches->rebind(_copies, type == MTLDispatchTypeSerial);
    } else {
        _dispatches = std::make_unique<Dispatches>(*_recording, _copies, type == MTLDispatchTypeSerial);
    }
    _recording->hazards.beginEncoder();
    return self;
}

- (void)endEncoding {
    _copies.writeBack(*_recording);
    _samples.end(*_recording);
    _owner->_pooledDispatches = std::move(_dispatches);
    [super endEncoding];
}

- (void)refuse:(SEL)method { _recording->refuse(method); }
- (NSUInteger)getType { return 1; }                    // compute, as the base class numbers its encoders
- (MTLDispatchType)dispatchType { return _type; }

// ---- arguments

- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipeline { _dispatches->setPipeline((AdrenoComputePipeline *)pipeline); }
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    _dispatches->setBuffer((AdrenoBuffer *)buffer, offset, index);
}
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    _dispatches->setBuffer((AdrenoBuffer *)buffer, offset, index);
    _dispatches->arguments.setStride(stride, index);
}
- (void)setBufferOffset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    _dispatches->arguments.setBufferOffset(offset, index);
    _dispatches->arguments.setStride(stride, index);
}
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger[])offsets
    attributeStrides:(const NSUInteger[])strides withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setBuffer:buffers[i] offset:offsets[i] attributeStride:strides[i] atIndex:range.location + i];
}
- (void)setBytes:(const void *)bytes length:(NSUInteger)length attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    [self setBytes:bytes length:length atIndex:index];
    _dispatches->arguments.setStride(stride, index);
}
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index { _dispatches->arguments.setBufferOffset(offset, index); }
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger[])offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    _dispatches->arguments.setAddress(_recording->upkeep.copy(bytes, length).address, length, index);
}
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    AdrenoTexture *bound = (AdrenoTexture *)texture;
    _recording->upkeep.retain(bound);
    _dispatches->arguments.setTexture(bound, index);
}
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained [])textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setTexture:textures[i] atIndex:range.location + i];
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    AdrenoSampler *bound = (AdrenoSampler *)sampler;
    if (bound) _recording->upkeep.retain(bound);
    _dispatches->arguments.setSampler(bound ? bound->_slot : 0, index);
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)min lodMaxClamp:(float)max atIndex:(NSUInteger)index {
    AdrenoSampler *bound = (AdrenoSampler *)sampler;
    if (bound) _recording->upkeep.retain(bound);
    _dispatches->arguments.setSampler(bound ? [bound slotWithLodMin:min max:max] : 0, index);
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers
            lodMinClamps:(const float[])min
            lodMaxClamps:(const float[])max
               withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setSamplerState:samplers[i] lodMinClamp:min[i] lodMaxClamp:max[i] atIndex:range.location + i];
}
- (void)setAccelerationStructure:(id<MTLAccelerationStructure>)structure atBufferIndex:(NSUInteger)index {
    AdrenoAccelerationStructure *bound = (AdrenoAccelerationStructure *)structure;
    _recording->upkeep.retain(bound);
    _dispatches->arguments.setStructure(bound, index);
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index { _dispatches->setThreadgroupMemory(length, index); }
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height { _dispatches->setImageblock(width, height); }

- (void)setTable:(AdrenoFunctionTable *)table atIndex:(NSUInteger)index __attribute__((objc_direct)) {
    [self setBuffer:table offset:0 atIndex:index];
    if (table)
        for (AdrenoBuffer *one : table->_reached) [self useResource:one usage:MTLResourceUsageRead | MTLResourceUsageWrite];
}
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)table atBufferIndex:(NSUInteger)index {
    [self setTable:(AdrenoFunctionTable *)table atIndex:index];
}
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])tables withBufferRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setVisibleFunctionTable:tables[i] atBufferIndex:range.location + i];
}
- (void)setIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)table atBufferIndex:(NSUInteger)index {
    [self setTable:(AdrenoFunctionTable *)table atIndex:index];
}
- (void)setIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __unsafe_unretained [])tables withBufferRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setIntersectionFunctionTable:tables[i] atBufferIndex:range.location + i];
}

- (void)setStageInRegion:(MTLRegion)region { _dispatches->setStageInRegion(region); }
- (void)setStageInRegionWithIndirectBuffer:(id<MTLBuffer>)buffer indirectBufferOffset:(NSUInteger)offset {
    AdrenoBuffer *indirect = (AdrenoBuffer *)buffer;
    _recording->upkeep.retain(indirect);
    _dispatches->setStageInRegion(indirect->_address + offset, indirect->_memory);
}

// ---- dispatching

- (void)dispatchThreadgroups:(MTLSize)threadgroups threadsPerThreadgroup:(MTLSize)threads { _dispatches->dispatchThreadgroups(threadgroups, threads); }
- (void)dispatchThreads:(MTLSize)grid threadsPerThreadgroup:(MTLSize)threads { _dispatches->dispatchThreads(grid, threads); }
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)buffer
                          indirectBufferOffset:(NSUInteger)offset
                         threadsPerThreadgroup:(MTLSize)threads {
    AdrenoBuffer *indirect = (AdrenoBuffer *)buffer;
    _recording->upkeep.retain(indirect);
    _dispatches->dispatchIndirect(indirect->_address + offset, indirect->_memory, threads);
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)commands withRange:(NSRange)range {
    if (!_dispatches->execute((AdrenoIndirectCommands *)commands, range)) [self refuse:_cmd];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)commands indirectBuffer:(id<MTLBuffer>)buffer indirectBufferOffset:(NSUInteger)offset {
    AdrenoBuffer *range = (AdrenoBuffer *)buffer;
    _recording->upkeep.retain(range);
    if (!_dispatches->execute((AdrenoIndirectCommands *)commands, range->_address + offset, range->_memory)) [self refuse:_cmd];
}

// ---- what dispatches reach without being given it

- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage {
    if (!resource) return;
    AdrenoResource *used = (AdrenoResource *)resource;
    _recording->upkeep.retain(used);
    const bool written = (usage & MTLResourceUsageWrite) != 0;
    const bool read = (usage & ~MTLResourceUsageWrite) != 0 || !written;
    if ([(id)used isKindOfClass:AdrenoTexture.class] && ((AdrenoTexture *)used)->_copied)
        _dispatches->refresh((AdrenoTexture *)used, written);
    _dispatches->use(used->_memory, read, written);
    if (written) _recording->markIndirectWrites(bit(UnitCompute));
}
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count usage:(MTLResourceUsage)usage {
    for (NSUInteger i = 0; i < count; i++) [self useResource:resources[i] usage:usage];
}
- (void)useHeap:(id<MTLHeap>)heap {
    if (!heap) return;
    AdrenoHeap *used = (AdrenoHeap *)heap;
    _recording->upkeep.retain(used, used->_retainer);
    // Heap memory may be written through bindless argument buffers (written=true preserves intra-CB RAW/WAW barriers).
    _dispatches->use(used->_memory, true, true);
    _recording->markIndirectWrites(bit(UnitCompute));
}
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])heaps count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; i++) [self useHeap:heaps[i]];
}
- (void)useResidencySet:(id<MTLResidencySet>)set { _recording->use((AdrenoResidencySet *)set); }
- (void)useResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])sets count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; i++) [self useResidencySet:sets[i]];
}

// ---- order

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope { _dispatches->wait(bit(UnitCompute), bit(UnitCompute)); }
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count {
    _dispatches->wait(bit(UnitCompute), bit(UnitCompute));
}
- (void)barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before { _dispatches->wait(everyUnit); }
- (void)waitForFence:(id<MTLFence>)fence { _recording->waitForFence((AdrenoFence *)fence, bit(UnitCommand) | bit(UnitCompute)); }
- (void)updateFence:(id<MTLFence>)fence { _recording->updateFence((AdrenoFence *)fence, bit(UnitCompute)); }
- (void)insertSplit {}
- (void)setThreadgroupPackingDisabled:(BOOL)disabled {}

REFUSED(sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)buffer atSampleIndex:(NSUInteger)index withBarrier:(BOOL)barrier)

// Dispatches that run while, or if, a value in memory says so.
REFUSED(encodeStartWhile:(id<MTLBuffer>)buffer offset:(NSUInteger)offset comparison:(NSUInteger)comparison referenceValue:(uint32_t)value)
REFUSED(encodeStartIf:(id<MTLBuffer>)buffer offset:(NSUInteger)offset comparison:(NSUInteger)comparison referenceValue:(uint32_t)value)
- (BOOL)encodeEndWhile { return NO; }
- (BOOL)encodeEndIf { return NO; }

REFUSED(setToolsDispatchBufferSPI:(NSUInteger)buffer atIndex:(NSUInteger)index)
REFUSED_OBJECT(newKernelDebugInfo)

@end
