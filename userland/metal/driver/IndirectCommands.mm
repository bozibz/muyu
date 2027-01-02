// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "IndirectCommands.h"
#import "Arguments.h"

#include <algorithm>

@interface AdrenoIndirectRenderCommand : _MTLIndirectRenderCommand
- (instancetype)initWithCommands:(AdrenoIndirectCommands *)commands index:(NSUInteger)index;
@end
@interface AdrenoIndirectComputeCommand : _MTLIndirectComputeCommand
- (instancetype)initWithCommands:(AdrenoIndirectCommands *)commands index:(NSUInteger)index;
@end

// Of what the families Apple9 and Apple10 add.
static NSString *_Nullable refusalOf(MTLIndirectCommandBufferDescriptor *descriptor) {
    if (descriptor.commandTypes & (MTLIndirectCommandTypeDrawMeshThreadgroups | MTLIndirectCommandTypeDrawMeshThreads)) return @"mesh draws";
    const bool inheritsState = descriptor.inheritDepthStencilState && descriptor.inheritDepthBias && descriptor.inheritDepthClipMode &&
                               descriptor.inheritCullMode && descriptor.inheritFrontFacingWinding && descriptor.inheritTriangleFillMode;
    return inheritsState ? nil : @"commands with depth, stencil or raster state of their own";
}

adreno::CommandRangeInMemory rangeFromGPU(AdrenoIndirectCommands *commands, uint64_t range, Upkeep &upkeep) {
    const uint32_t stride = commands->_layout.stride, count = commands->_layout.count;
    const size_t bytes = adreno::rangeScratchBytes(stride, count);
    const Slice scratch = upkeep.allocate(bytes);
    memset(scratch.contents, 0, bytes);
    return {commands->_buffer->_address, stride, range, {scratch.contents, scratch.address}, count};
}

@implementation AdrenoIndirectCommands {
@package
    std::vector<id> _pipelines;                        // of each command, unless they inherit the encoder's
}

- (instancetype)initWithDevice:(AdrenoDevice *)device
                    descriptor:(MTLIndirectCommandBufferDescriptor *)descriptor
                         count:(NSUInteger)count
                       options:(MTLResourceOptions)options {
    if (NSString *refusal = refusalOf(descriptor)) {
        logRefusal([@"an indirect command buffer for " stringByAppendingString:refusal]);
        return nil;
    }
    constexpr MTLIndirectCommandType dispatches = MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads;
    constexpr MTLIndirectCommandType patches = MTLIndirectCommandTypeDrawPatches | MTLIndirectCommandTypeDrawIndexedPatches;
    const bool inheritsBuffers = descriptor.inheritBuffers;
    const auto layout = descriptor.commandTypes & dispatches
        ? shader::DispatchCommand::layout(uint32_t(count), inheritsBuffers, uint32_t(descriptor.maxKernelBufferBindCount),
                                          uint32_t(descriptor.maxKernelThreadgroupMemoryBindCount))
        : shader::DrawCommand::layout(uint32_t(count), descriptor.inheritPipelineState, inheritsBuffers,
                                      uint32_t(descriptor.maxVertexBufferBindCount), uint32_t(descriptor.maxFragmentBufferBindCount),
                                      descriptor.supportDynamicAttributeStride, descriptor.commandTypes & patches);
    // Private ones are the client's CPU's no more, but still this driver's.
    const MTLResourceOptions onlyWritten = MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined;
    AdrenoBuffer *buffer = [[AdrenoBuffer alloc] initWithDevice:device
                                                         length:sizeof layout + NSUInteger(layout.count) * layout.stride
                                                        options:onlyWritten | (options & MTLResourceHazardTrackingModeMask)];
    if (!buffer || !(self = [super initWithDevice:device memory:buffer->_memory options:options])) return nil;
    _layout = layout;
    _buffer = buffer;
    adreno::clear(_layout, _buffer.contents, _buffer->_address);
    _inheritsPipeline = descriptor.inheritPipelineState;
    if (!_inheritsPipeline) _pipelines.resize(count);
    return self;
}

- (NSUInteger)size { return _layout.count; }
- (void *)commandAtIndex:(NSUInteger)index __attribute__((objc_direct)) {
    return static_cast<char *>(_buffer.contents) + sizeof _layout + index * _layout.stride;
}

- (uint64_t)addressOfCommand:(NSUInteger)index { return _buffer->_address + sizeof _layout + index * _layout.stride; }

- (id<MTLIndirectRenderCommand>)indirectRenderCommandAtIndex:(NSUInteger)index {
    return index < _layout.count && !_layout.grid ? [[AdrenoIndirectRenderCommand alloc] initWithCommands:self index:index] : nil;
}
- (id<MTLIndirectComputeCommand>)indirectComputeCommandAtIndex:(NSUInteger)index {
    return index < _layout.count && _layout.grid ? [[AdrenoIndirectComputeCommand alloc] initWithCommands:self index:index] : nil;
}

- (void)resetWithRange:(NSRange)range {
    [self forget:range];
    const NSUInteger end = std::min<NSUInteger>(NSMaxRange(range), _layout.count);
    for (NSUInteger i = range.location; i < end; i++) adreno::reset(_layout, [self commandAtIndex:i]);
}

- (void)forget:(NSRange)range {
    for (NSUInteger i = range.location; i < std::min(NSMaxRange(range), _pipelines.size()); i++) _pipelines[i] = nil;
}
- (void)recall:(NSRange)range of:(AdrenoIndirectCommands *)other at:(NSUInteger)index {
    if (NSMaxRange(range) <= other->_pipelines.size() && index + range.length <= _pipelines.size())
        std::copy_n(other->_pipelines.begin() + range.location, range.length, _pipelines.begin() + index);
    _refused = _refused ?: other->_refused;
    if (other->_known) _known = true;
    [other placePipelines:range];                      // for the GPU to copy, which comes after what is placed in the copy
}

- (void)refuse:(NSString *)what __attribute__((objc_direct)) {
    _refused = what;
    logRefusal([@"indirect command buffer: " stringByAppendingString:what]);
}

- (bool)dispatches:(NSRange)range { return _layout.grid && !_refused && NSMaxRange(range) <= _layout.count; }
- (bool)mayHaveChosenPipelines { return !_inheritsPipeline && _known; }
// Puts the pipelines that the CPU chose into the packets, where a shader has put none. They are not there before a shader may have put others
// beside them, for the GPU to have less to read.
- (void)placePipelines:(NSRange)range __attribute__((objc_direct)) {
    for (NSUInteger i = range.location; i < std::min(NSMaxRange(range), _pipelines.size()); i++) {
        AdrenoRenderPipeline *__unsafe_unretained pipeline = _pipelines[i];
        // Those of dispatches are there from the start.
        if (pipeline && !adreno::hasPipeline(_layout, [self commandAtIndex:i]) && !pipeline.refusalForCommands)
            adreno::setPipeline(_layout, [self commandAtIndex:i], *pipeline->_forCommands);
    }
}
- (bool)forEachPartOf:(NSRange)range any:(AdrenoRenderPipeline *)any draw:(NS_NOESCAPE void (^)(AdrenoRenderPipeline *, NSRange))draw {
    if (_layout.grid || _refused || NSMaxRange(range) > _layout.count) return false;
    if (_inheritsPipeline) {
        if (range.length) draw(nil, range);
        return true;
    }
    if (any) [self placePipelines:range];
    // One that a shader could not choose is bound for a part of its own. Without any a command does nothing, so it can be in any part.
    AdrenoRenderPipeline *__unsafe_unretained current = nil;
    NSUInteger start = range.location;
    for (NSUInteger i = range.location; i < NSMaxRange(range); i++) {
        AdrenoRenderPipeline *__unsafe_unretained next = _pipelines[i];
        if (any && (!next || !next.refusalForCommands)) next = any;
        if (!next || next == current) continue;
        if (current) draw(current, NSMakeRange(start, i - start));
        current = next;
        start = i;
    }
    if (current) draw(current, NSMakeRange(start, NSMaxRange(range) - start));
    return true;
}

- (MTLResourceID)gpuResourceID {
    _known = true;
    return {_buffer->_address};
}
- (uint64_t)gpuHandle { return self.gpuResourceID._impl; }
- (uint64_t)uniqueIdentifier { return self.gpuResourceID._impl; }
- (void)getHeader:(void **)header headerSize:(NSUInteger *)size {
    *header = nullptr;
    *size = 0;
}

@end

// ---- render commands

@implementation AdrenoIndirectRenderCommand {
    AdrenoIndirectCommands *_commands;
    NSUInteger _index;
    void *_packets;
}

- (instancetype)initWithCommands:(AdrenoIndirectCommands *)commands index:(NSUInteger)index {
    if ((self = [super init])) {
        _commands = commands;
        _index = index;
        _packets = [commands commandAtIndex:index];
    }
    return self;
}

- (void)refuse:(SEL)method { [_commands refuse:NSStringFromSelector(method)]; }

- (void)reset { [_commands resetWithRange:NSMakeRange(_index, 1)]; }
// Draws keep their order without them; they are for mesh draws.
- (void)setBarrier {}
- (void)clearBarrier {}

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline {
    if (_index >= _commands->_pipelines.size()) return [self refuse:_cmd];
    _commands->_pipelines[_index] = pipeline;
    adreno::offerPipeline(_commands->_layout, _packets, ((AdrenoRenderPipeline *)pipeline).addressForCommands);
}
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self setVertexBuffer:buffer offset:offset attributeStride:MTLAttributeStrideStatic atIndex:index];
}
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    static_assert(MTLAttributeStrideStatic == shader::DrawCommand::pipelineStride);
    const shader::Commands &layout = _commands->_layout;
    if (index >= layout.vertexBuffers || (stride != MTLAttributeStrideStatic && layout.strides == layout.draw)) return [self refuse:_cmd];
    adreno::setVertexBuffer(layout, _packets, uint32_t(index), buffer ? buffer.gpuAddress + offset : 0, stride);
}
- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= _commands->_layout.fragmentBuffers) return [self refuse:_cmd];
    adreno::setBuffer(_packets, _commands->_layout.fragmentTable, uint32_t(index), buffer ? buffer.gpuAddress + offset : 0);
}

- (void)drawPrimitives:(MTLPrimitiveType)type
           vertexStart:(NSUInteger)start
           vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instances
          baseInstance:(NSUInteger)base {
    const adreno::CommandDraw draw = {
        .type = uint32_t(type),
        .count = uint32_t(count),
        .instances = uint32_t(instances),
        .baseVertex = uint32_t(start),
        .baseInstance = uint32_t(base),
    };
    adreno::setDraw(_commands->_layout, _packets, draw);
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type
                   indexCount:(NSUInteger)count
                    indexType:(MTLIndexType)indices
                  indexBuffer:(id<MTLBuffer>)buffer
            indexBufferOffset:(NSUInteger)offset
                instanceCount:(NSUInteger)instances
                   baseVertex:(NSInteger)baseVertex
                 baseInstance:(NSUInteger)baseInstance {
    const adreno::CommandDraw draw = {
        .type = uint32_t(type),
        .count = uint32_t(count),
        .instances = uint32_t(instances),
        .baseVertex = uint32_t(baseVertex),
        .baseInstance = uint32_t(baseInstance),
        .indexBytes = indices == MTLIndexTypeUInt16 ? 2u : 4u,
        .indices = buffer.gpuAddress + offset,
    };
    adreno::setDraw(_commands->_layout, _packets, draw);
}

- (void)drawPatches:(NSUInteger)controlPoints
                                patchStart:(NSUInteger)start
                                patchCount:(NSUInteger)count
                          patchIndexBuffer:(id<MTLBuffer>)patches
                    patchIndexBufferOffset:(NSUInteger)patchOffset
                             instanceCount:(NSUInteger)instances
                              baseInstance:(NSUInteger)base
                  tessellationFactorBuffer:(id<MTLBuffer>)factors
            tessellationFactorBufferOffset:(NSUInteger)factorOffset
    tessellationFactorBufferInstanceStride:(NSUInteger)stride {
    id<MTLBuffer> none = nil;
    [self drawIndexedPatches:controlPoints patchStart:start patchCount:count patchIndexBuffer:patches patchIndexBufferOffset:patchOffset
        controlPointIndexBuffer:none controlPointIndexBufferOffset:0 instanceCount:instances baseInstance:base tessellationFactorBuffer:factors
        tessellationFactorBufferOffset:factorOffset tessellationFactorBufferInstanceStride:stride];
}
- (void)drawIndexedPatches:(NSUInteger)controlPoints
                                patchStart:(NSUInteger)start
                                patchCount:(NSUInteger)count
                          patchIndexBuffer:(id<MTLBuffer>)patches
                    patchIndexBufferOffset:(NSUInteger)patchOffset
                   controlPointIndexBuffer:(id<MTLBuffer>)indices
             controlPointIndexBufferOffset:(NSUInteger)indexOffset
                             instanceCount:(NSUInteger)instances
                              baseInstance:(NSUInteger)base
                  tessellationFactorBuffer:(id<MTLBuffer>)factors
            tessellationFactorBufferOffset:(NSUInteger)factorOffset
    tessellationFactorBufferInstanceStride:(NSUInteger)stride {
    if (!_commands->_layout.patches) return [self refuse:_cmd];
    const adreno::CommandDraw draw = {
        .count = uint32_t(count),
        .instances = uint32_t(instances),
        .baseVertex = patches ? 0 : uint32_t(start),
        .baseInstance = uint32_t(base),
        .indexBytes = patches ? 4u : 0u,
        .indices = patches ? patches.gpuAddress + patchOffset + 4 * start : 0,
    };
    const shader::PatchConstants constants = {
        .factors = factors.gpuAddress + factorOffset,
        .controlPointIndices = indices ? indices.gpuAddress + indexOffset : 0,
        .instanceStride = uint32_t(stride),
    };
    adreno::setPatches(_commands->_layout, _packets, draw, constants);
}

// No descriptor gets as far as to commands that could have these.
REFUSED(setDepthStencilState:(id<MTLDepthStencilState>)state)
REFUSED(setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp)
REFUSED(setDepthClipMode:(MTLDepthClipMode)mode)
REFUSED(setCullMode:(MTLCullMode)mode)
REFUSED(setFrontFacingWinding:(MTLWinding)winding)
REFUSED(setTriangleFillMode:(MTLTriangleFillMode)mode)

REFUSED(drawMeshThreadgroups:(MTLSize)groups threadsPerObjectThreadgroup:(MTLSize)object threadsPerMeshThreadgroup:(MTLSize)mesh)
REFUSED(drawMeshThreads:(MTLSize)threads threadsPerObjectThreadgroup:(MTLSize)object threadsPerMeshThreadgroup:(MTLSize)mesh)
REFUSED(setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index)
REFUSED(setObjectBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index)
REFUSED(setMeshBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index)

@end

// ---- compute commands

@implementation AdrenoIndirectComputeCommand {
    AdrenoIndirectCommands *_commands;
    NSUInteger _index;
    shader::DispatchCommand *_command;
}

- (instancetype)initWithCommands:(AdrenoIndirectCommands *)commands index:(NSUInteger)index {
    if ((self = [super init])) {
        _commands = commands;
        _index = index;
        _command = static_cast<shader::DispatchCommand *>([commands commandAtIndex:index]);
    }
    return self;
}

- (void)refuse:(SEL)method { [_commands refuse:NSStringFromSelector(method)]; }

- (void)reset { [_commands resetWithRange:NSMakeRange(_index, 1)]; }
- (void)setBarrier { adreno::setBarrier(*_command, true); }
- (void)clearBarrier { adreno::setBarrier(*_command, false); }

- (void)setComputePipelineState:(id<MTLComputePipelineState>)state {
    AdrenoComputePipeline *pipeline = (AdrenoComputePipeline *)state;
    if (_index >= _commands->_pipelines.size()) return [self refuse:_cmd];
    if (!pipeline->_forCommands) return [_commands refuse:@"a compute pipeline without supportIndirectCommandBuffers"];
    const shader::Arguments &arguments = pipeline->_kernel.arguments;
    if (arguments.textures[0] || arguments.textures[1] || uint16_t(arguments.samplers))
        return [_commands refuse:@"a compute function with textures or samplers that are not in an argument buffer"];
    _commands->_pipelines[_index] = pipeline;
    adreno::setPipeline(*_command, *pipeline->_forCommands);
}
- (void)setKernelBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self setKernelBuffer:buffer offset:offset attributeStride:MTLAttributeStrideStatic atIndex:index];
}
- (void)setKernelBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    if (index >= _commands->_layout.kernelBuffers) return [self refuse:_cmd];
    adreno::setBuffer(_command, _commands->_layout.kernelTable, uint32_t(index), buffer ? buffer.gpuAddress + offset : 0, uint32_t(stride));
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (index >= _commands->_layout.threadgroupBuffers) return [self refuse:_cmd];
    adreno::setThreadgroupMemory(*_command, uint32_t(index), uint32_t(length));
}
- (void)setStageInRegion:(MTLRegion)region { _command->grid.region = packed(region); }
- (void)concurrentDispatchThreadgroups:(MTLSize)threadgroups threadsPerThreadgroup:(MTLSize)threads {
    [self concurrentDispatchThreads:{threadgroups.width * threads.width, threadgroups.height * threads.height, threadgroups.depth * threads.depth}
              threadsPerThreadgroup:threads];
}
- (void)concurrentDispatchThreads:(MTLSize)grid threadsPerThreadgroup:(MTLSize)threads {
    if (!threads.width || !threads.height || !threads.depth) return [self refuse:_cmd];
    adreno::setDispatch(*_command, {uint32_t(grid.width), uint32_t(grid.height), uint32_t(grid.depth)},
                        {uint32_t(threads.width), uint32_t(threads.height), uint32_t(threads.depth)});
}

REFUSED(setImageblockWidth:(NSUInteger)width height:(NSUInteger)height)

@end
