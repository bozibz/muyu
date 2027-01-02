// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "RenderEncoder.h"
#import "CounterSamples.h"
#import "Draws.h"
#import "Events.h"
#import "FunctionTables.h"
#import "Heap.h"
#import "IndirectCommands.h"
#import "States.h"

#include <memory>

namespace {

constexpr MTLRenderStages drawStages = MTLRenderStageVertex | MTLRenderStageFragment;

// From OFFSET on. The bytes beyond the buffer's end are none.
adreno::Memory memoryOf(AdrenoBuffer *buffer, NSUInteger offset) {
    return {buffer->_address + offset, buffer->_length > offset ? buffer->_length - offset : 0};
}

}  // namespace

@implementation AdrenoRenderEncoder {
    AdrenoCommandBuffer *__unsafe_unretained _owner;
    Recording *_recording;
    PassSamples _samples;                              // of its own pass
    std::unique_ptr<RenderPass> _ownPass;
    std::unique_ptr<PassPart> _ownPart;
    RenderPass *_pass;
    PassPart *_part;
    std::unique_ptr<Draws> _draws;
}

- (instancetype)initWithCommandBuffer:(AdrenoCommandBuffer *)commandBuffer descriptor:(MTLRenderPassDescriptor *)descriptor {
    if (!(self = [super initWithCommandBuffer:commandBuffer])) return nil;
    _owner = commandBuffer;
    _recording = commandBuffer->_recording.get();
    _samples = PassSamples(*_recording, descriptor);
    _ownPass = [commandBuffer takePass];
    _ownPart = [commandBuffer takePart];
    NSString *problem = nil;
    if (!_ownPass->make(descriptor, &problem)) _recording->fail([@"renderCommandEncoderWithDescriptor: " stringByAppendingString:problem]);
    _pass = _ownPass.get();
    _part = _ownPart.get();
    if (commandBuffer->_pooledDraws) {
        _draws = std::move(commandBuffer->_pooledDraws);
        _draws->rebind(*_pass, *_part);
    } else {
        _draws = std::make_unique<Draws>(*_recording, *_pass, *_part, _recording->upkeep);
    }
    return self;
}
- (instancetype)initWithCommandBuffer:(AdrenoCommandBuffer *)commandBuffer pass:(RenderPass *)pass part:(PassPart *)part {
    if (!(self = [super initWithCommandBuffer:commandBuffer])) return nil;
    _owner = commandBuffer;
    _recording = commandBuffer->_recording.get();
    _pass = pass;
    _part = part;
    _part->upkeep.begin(_recording->device);
    _draws = std::make_unique<Draws>(*_recording, *_pass, *_part, _part->upkeep);
    return self;
}

- (void)endEncoding {
    _draws->end();
    if (_ownPass) {
        _owner->_pooledDraws = std::move(_draws);
        if (_samples.empty()) {
            [_owner submitPass:std::move(_ownPass) part:std::move(_ownPart)];
        } else {
            [_owner flushPendingPass];
            PassPart *parts[] = {_part};
            _samples.start(*_recording);
            _pass->record(*_recording, parts);
            _samples.end(*_recording);
            [_owner returnPart:std::move(_ownPart)];
            [_owner returnPass:std::move(_ownPass)];   // which holds the attachments
        }
    } else {
        _draws.reset();
    }
    [super endEncoding];
}

- (void)refuse:(SEL)method { _recording->refuse(method); }
- (NSUInteger)getType { return 0; }                    // render, as the base class numbers its encoders

#include "RenderCommon.inc"

// The options are about custom sample positions, which there are none of.
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)options atIndex:(NSUInteger)index {}
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)options {}
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)options {}

// ---- arguments

#define STAGE(NAME, TABLE, STAGE_UNIT)                                                                                                \
    - (void)set##NAME##Buffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {                             \
        AdrenoBuffer *bound = (AdrenoBuffer *)buffer;                                                                                 \
        _draws->upkeep.retain(bound);                                                                                                 \
        _draws->TABLE.setBuffer(bound, offset, index);                                                                                \
        if (bound && bound->_writableArgumentBuffer) {                                                                                \
            _part->hasIndirectWrites = true;                                                                                          \
            _recording->markIndirectWrites(bit(STAGE_UNIT));                                                                          \
        }                                                                                                                             \
    }                                                                                                                                 \
    - (void)set##NAME##BufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index { _draws->TABLE.setBufferOffset(offset, index); }    \
    - (void)set##NAME##Buffers:(const id<MTLBuffer> __unsafe_unretained [])buffers                                                    \
                       offsets:(const NSUInteger[])offsets                                                                            \
                     withRange:(NSRange)range {                                                                                       \
        for (NSUInteger i = 0; i < range.length; i++) [self set##NAME##Buffer:buffers[i] offset:offsets[i] atIndex:range.location + i];\
    }                                                                                                                                 \
    - (void)set##NAME##Bytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {                                \
        _draws->TABLE.setAddress(_draws->upkeep.copy(bytes, length).address, length, index);                                          \
    }                                                                                                                                 \
    - (void)set##NAME##Texture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {                                                    \
        AdrenoTexture *bound = (AdrenoTexture *)texture;                                                                              \
        _draws->upkeep.retain(bound);                                                                                                 \
        _draws->TABLE.setTexture(bound, index);                                                                                       \
    }                                                                                                                                 \
    - (void)set##NAME##Textures:(const id<MTLTexture> __unsafe_unretained [])textures withRange:(NSRange)range {                      \
        for (NSUInteger i = 0; i < range.length; i++) [self set##NAME##Texture:textures[i] atIndex:range.location + i];               \
    }                                                                                                                                 \
    - (void)set##NAME##SamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {                                          \
        AdrenoSampler *bound = (AdrenoSampler *)sampler;                                                                              \
        if (bound) _draws->upkeep.retain(bound);                                                                                      \
        _draws->TABLE.setSampler(bound ? bound->_slot : 0, index);                                                                    \
    }                                                                                                                                 \
    - (void)set##NAME##SamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers withRange:(NSRange)range {            \
        for (NSUInteger i = 0; i < range.length; i++) [self set##NAME##SamplerState:samplers[i] atIndex:range.location + i];          \
    }                                                                                                                                 \
    - (void)set##NAME##SamplerState:(id<MTLSamplerState>)sampler                                                                      \
                        lodMinClamp:(float)min                                                                                        \
                        lodMaxClamp:(float)max                                                                                        \
                            atIndex:(NSUInteger)index {                                                                               \
        AdrenoSampler *bound = (AdrenoSampler *)sampler;                                                                              \
        if (bound) _draws->upkeep.retain(bound);                                                                                      \
        _draws->TABLE.setSampler(bound ? [bound slotWithLodMin:min max:max] : 0, index);                                              \
    }                                                                                                                                 \
    - (void)set##NAME##SamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers                                       \
                        lodMinClamps:(const float[])min                                                                               \
                        lodMaxClamps:(const float[])max                                                                               \
                           withRange:(NSRange)range {                                                                                 \
        for (NSUInteger i = 0; i < range.length; i++)                                                                                 \
            [self set##NAME##SamplerState:samplers[i] lodMinClamp:min[i] lodMaxClamp:max[i] atIndex:range.location + i];              \
    }                                                                                                                                 \
    - (void)set##NAME##VisibleFunctionTable:(id<MTLVisibleFunctionTable>)table atBufferIndex:(NSUInteger)index {                      \
        [self set##NAME##Buffer:(AdrenoFunctionTable *)table offset:0 atIndex:index];                                                 \
        [self reachThrough:(AdrenoFunctionTable *)table in:MTLRenderStage##NAME];                                                     \
    }                                                                                                                                 \
    - (void)set##NAME##VisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])tables                         \
                             withBufferRange:(NSRange)range {                                                                         \
        for (NSUInteger i = 0; i < range.length; i++)                                                                                 \
            [self set##NAME##VisibleFunctionTable:tables[i] atBufferIndex:range.location + i];                                        \
    }                                                                                                                                 \
    - (void)set##NAME##IntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)table atBufferIndex:(NSUInteger)index {            \
        [self set##NAME##Buffer:(AdrenoFunctionTable *)table offset:0 atIndex:index];                                                 \
        [self reachThrough:(AdrenoFunctionTable *)table in:MTLRenderStage##NAME];                                                     \
    }                                                                                                                                 \
    - (void)set##NAME##IntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __unsafe_unretained [])tables               \
                                  withBufferRange:(NSRange)range {                                                                    \
        for (NSUInteger i = 0; i < range.length; i++)                                                                                 \
            [self set##NAME##IntersectionFunctionTable:tables[i] atBufferIndex:range.location + i];                                   \
    }                                                                                                                                 \
    - (void)set##NAME##AccelerationStructure:(id<MTLAccelerationStructure>)structure atBufferIndex:(NSUInteger)index {                \
        AdrenoAccelerationStructure *bound = (AdrenoAccelerationStructure *)structure;                                                \
        _draws->upkeep.retain(bound);                                                                                                 \
        _draws->TABLE.setStructure(bound, index);                                                                                     \
    }
STAGE(Vertex, vertex, UnitVertex)
STAGE(Fragment, fragment, UnitFragment)
STAGE(Object, meshStages().object.arguments, UnitCompute)
STAGE(Mesh, meshStages().mesh.arguments, UnitCompute)
STAGE(Tile, tileStage().arguments, UnitCompute)
#undef STAGE

- (void)reachThrough:(AdrenoFunctionTable *)table in:(MTLRenderStages)stage __attribute__((objc_direct)) {
    if (table)
        for (AdrenoBuffer *one : table->_reached) [self useResource:one usage:MTLResourceUsageRead | MTLResourceUsageWrite stages:stage];
}

- (void)setFragmentTexture:(id<MTLTexture>)texture
            atTextureIndex:(NSUInteger)textureIndex
              samplerState:(id<MTLSamplerState>)sampler
            atSamplerIndex:(NSUInteger)samplerIndex {
    [self setFragmentTexture:texture atIndex:textureIndex];
    [self setFragmentSamplerState:sampler atIndex:samplerIndex];
}

- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    AdrenoBuffer *bound = (AdrenoBuffer *)buffer;
    _draws->upkeep.retain(bound);
    _draws->vertex.setBuffer(bound, offset, index, stride);
    if (bound && bound->_writableArgumentBuffer) {
        _part->hasIndirectWrites = true;
        _recording->markIndirectWrites(bit(UnitVertex));
    }
}
- (void)setVertexBufferOffset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    _draws->vertex.setBufferOffset(offset, index);
    _draws->vertex.setStride(stride, index);
}
- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers
                 offsets:(const NSUInteger[])offsets
        attributeStrides:(const NSUInteger[])strides
               withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setVertexBuffer:buffers[i] offset:offsets[i] attributeStride:strides[i] atIndex:range.location + i];
}
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    _draws->vertex.setAddress(_draws->upkeep.copy(bytes, length).address, length, index, stride);
}

- (void)setTessellationFactorBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset instanceStride:(NSUInteger)stride {
    AdrenoBuffer *bound = (AdrenoBuffer *)buffer;
    _draws->upkeep.retain(bound);
    _draws->setTessellationFactors(bound ? bound->_address + offset : 0, bound ? bound->_memory : nil, stride);
}
- (void)setTessellationFactorScale:(float)scale { _draws->setTessellationFactorScale(scale); }

// ---- drawing

- (void)readBuffer:(AdrenoBuffer *)buffer by:(Unit)unit __attribute__((objc_direct)) {
    _draws->upkeep.retain(buffer);
    _draws->use(buffer->_memory, bit(unit), false);
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type
                   indexCount:(NSUInteger)count
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)buffer
            indexBufferOffset:(NSUInteger)offset
                instanceCount:(NSUInteger)instances
                   baseVertex:(NSInteger)baseVertex
                 baseInstance:(NSUInteger)baseInstance {
    [self readBuffer:(AdrenoBuffer *)buffer by:UnitVertex];
    _draws->drawIndexed(type, memoryOf((AdrenoBuffer *)buffer, offset), indexType, count, instances, baseVertex, baseInstance);
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type
                   indexCount:(NSUInteger)count
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)buffer
            indexBufferOffset:(NSUInteger)offset
                instanceCount:(NSUInteger)instances {
    [self drawIndexedPrimitives:type indexCount:count indexType:indexType indexBuffer:buffer indexBufferOffset:offset
                  instanceCount:instances baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type
                   indexCount:(NSUInteger)count
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)buffer
            indexBufferOffset:(NSUInteger)offset {
    [self drawIndexedPrimitives:type indexCount:count indexType:indexType indexBuffer:buffer indexBufferOffset:offset
                  instanceCount:1 baseVertex:0 baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)type indirectBuffer:(id<MTLBuffer>)indirect indirectBufferOffset:(NSUInteger)offset {
    [self readBuffer:(AdrenoBuffer *)indirect by:UnitCommand];
    _draws->drawIndirect(type, indirect.gpuAddress + offset);
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)buffer
            indexBufferOffset:(NSUInteger)offset
               indirectBuffer:(id<MTLBuffer>)indirect
         indirectBufferOffset:(NSUInteger)indirectOffset {
    [self readBuffer:(AdrenoBuffer *)buffer by:UnitVertex];
    [self readBuffer:(AdrenoBuffer *)indirect by:UnitCommand];
    _draws->drawIndexedIndirect(type, memoryOf((AdrenoBuffer *)buffer, offset), indexType, indirect.gpuAddress + indirectOffset);
}

- (void)drawPatches:(NSUInteger)controlPoints
                patchStart:(NSUInteger)start
                patchCount:(NSUInteger)count
          patchIndexBuffer:(id<MTLBuffer>)buffer
    patchIndexBufferOffset:(NSUInteger)offset
             instanceCount:(NSUInteger)instances
              baseInstance:(NSUInteger)baseInstance {
    if (buffer) [self readBuffer:(AdrenoBuffer *)buffer by:UnitVertex];
    _draws->drawPatches(start, count, buffer ? memoryOf((AdrenoBuffer *)buffer, offset) : adreno::Memory{}, instances, baseInstance);
}
// The function itself reads the indices, which its pipeline knows the width of.
- (void)drawIndexedPatches:(NSUInteger)controlPoints
                       patchStart:(NSUInteger)start
                       patchCount:(NSUInteger)count
                 patchIndexBuffer:(id<MTLBuffer>)buffer
           patchIndexBufferOffset:(NSUInteger)offset
          controlPointIndexBuffer:(id<MTLBuffer>)points
    controlPointIndexBufferOffset:(NSUInteger)pointOffset
                    instanceCount:(NSUInteger)instances
                     baseInstance:(NSUInteger)baseInstance {
    _draws->setControlPointIndices(points.gpuAddress + pointOffset);
    [self readBuffer:(AdrenoBuffer *)points by:UnitVertex];
    [self drawPatches:controlPoints patchStart:start patchCount:count patchIndexBuffer:buffer patchIndexBufferOffset:offset
        instanceCount:instances baseInstance:baseInstance];
}
- (void)drawPatches:(NSUInteger)controlPoints
          patchIndexBuffer:(id<MTLBuffer>)buffer
    patchIndexBufferOffset:(NSUInteger)offset
            indirectBuffer:(id<MTLBuffer>)indirect
      indirectBufferOffset:(NSUInteger)indirectOffset {
    if (buffer) [self readBuffer:(AdrenoBuffer *)buffer by:UnitVertex];
    [self readBuffer:(AdrenoBuffer *)indirect by:UnitCommand];
    _draws->drawPatchesIndirect(buffer ? memoryOf((AdrenoBuffer *)buffer, offset) : adreno::Memory{}, indirect.gpuAddress + indirectOffset);
}
- (void)drawIndexedPatches:(NSUInteger)controlPoints
                 patchIndexBuffer:(id<MTLBuffer>)buffer
           patchIndexBufferOffset:(NSUInteger)offset
          controlPointIndexBuffer:(id<MTLBuffer>)points
    controlPointIndexBufferOffset:(NSUInteger)pointOffset
                   indirectBuffer:(id<MTLBuffer>)indirect
             indirectBufferOffset:(NSUInteger)indirectOffset {
    _draws->setControlPointIndices(points.gpuAddress + pointOffset);
    [self readBuffer:(AdrenoBuffer *)points by:UnitVertex];
    [self drawPatches:controlPoints patchIndexBuffer:buffer patchIndexBufferOffset:offset
        indirectBuffer:indirect indirectBufferOffset:indirectOffset];
}

- (void)drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)buffer
                          indirectBufferOffset:(NSUInteger)offset
                   threadsPerObjectThreadgroup:(MTLSize)object
                     threadsPerMeshThreadgroup:(MTLSize)mesh {
    [self readBuffer:(AdrenoBuffer *)buffer by:UnitCommand];
    _draws->drawMeshIndirect(buffer.gpuAddress + offset, object, mesh);
}

- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)commands
                 indirectBuffer:(id<MTLBuffer>)range
           indirectBufferOffset:(NSUInteger)offset {
    [self readBuffer:(AdrenoBuffer *)range by:UnitCommand];
    if (!_draws->execute((AdrenoIndirectCommands *)commands, range.gpuAddress + offset)) [self refuse:_cmd];
}

// OpenGL's next draw clears all of the attachment, so that what was in it need not be loaded.
- (void)setDepthCleared {}
- (void)setStencilCleared {}

// ---- what draws reach without being given it

- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages {
    if (!resource) return;
    AdrenoResource *used = (AdrenoResource *)resource;
    _draws->upkeep.retain(used);
    if ([(id)used isKindOfClass:AdrenoTexture.class] && ((AdrenoTexture *)used)->_copied)
        _part->copies.add((AdrenoTexture *)used, usage & MTLResourceUsageWrite);
    const bool written = (usage & MTLResourceUsageWrite) != 0;
    const bool read = (usage & ~MTLResourceUsageWrite) != 0 || !written;
    const Units stageUnits = unitsOf(stages);
    _draws->use(used->_memory, read ? stageUnits : Units(0), written ? stageUnits : Units(0));
    if (written) {
        _part->hasIndirectWrites = true;
        _recording->markIndirectWrites(stageUnits);
    }
}
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])resources
               count:(NSUInteger)count
               usage:(MTLResourceUsage)usage
              stages:(MTLRenderStages)stages {
    for (NSUInteger i = 0; i < count; i++) [self useResource:resources[i] usage:usage stages:stages];
}
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage { [self useResource:resource usage:usage stages:drawStages]; }
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count usage:(MTLResourceUsage)usage {
    [self useResources:resources count:count usage:usage stages:drawStages];
}
- (void)useHeap:(id<MTLHeap>)heap stages:(MTLRenderStages)stages {
    if (!heap) return;
    AdrenoHeap *used = (AdrenoHeap *)heap;
    _draws->upkeep.retain(used, used->_retainer);
    // Treat useHeap: as read+write so intra-CB RAW/WAW barriers and end-of-CB flushes cover bindless heap writes.
    _draws->use(used->_memory, unitsOf(stages), true);
    _part->hasIndirectWrites = true;
    _recording->markIndirectWrites(unitsOf(stages));
}
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])heaps count:(NSUInteger)count stages:(MTLRenderStages)stages {
    for (NSUInteger i = 0; i < count; i++) [self useHeap:heaps[i] stages:stages];
}
- (void)useHeap:(id<MTLHeap>)heap { [self useHeap:heap stages:drawStages]; }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])heaps count:(NSUInteger)count { [self useHeaps:heaps count:count stages:drawStages]; }
- (void)useResidencySet:(id<MTLResidencySet>)set { _recording->use((AdrenoResidencySet *)set); }
- (void)useResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])sets count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; i++) [self useResidencySet:sets[i]];
}

// ---- order

- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages {
    // Attachments are loaded before anything runs, so a wait of either stage is one of theirs too.
    _part->waits.push_back({(AdrenoFence *)fence, Units(bit(UnitCommand) | unitsOf(stages) | bit(UnitAttachment))});
}
- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages {
    _part->updates.push_back({(AdrenoFence *)fence, Units(unitsOf(stages) | bit(UnitAttachment))});
}
- (void)barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before { _part->before.add(everyUnit, everyUnit); }

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    _draws->barrier(after, before, scope & MTLBarrierScopeRenderTargets);
}
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained [])resources
                             count:(NSUInteger)count
                       afterStages:(MTLRenderStages)after
                      beforeStages:(MTLRenderStages)before {
    _draws->barrier(after, before, false);
}
- (void)textureBarrier { _draws->barrier(MTLRenderStageFragment, MTLRenderStageFragment, true); }
// There is nothing to split: a pass of any size goes to the GPU whole.
- (void)insertSplit {}
- (void)addSplitHandler:(void (^)(void))handler {}

REFUSED(sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)buffer atSampleIndex:(NSUInteger)index withBarrier:(BOOL)barrier)
REFUSED(dispatchThreadsPerTile:(MTLSize)threads inRegion:(MTLRegion)region)

@end
