// SPDX-License-Identifier: BSD-2-Clause-Patent
// The methods that the render encoders of both Metals have alike. Each includes them, as a protocol's methods have to be in the class's own
// implementation; _draws is its Draws and _pass its RenderPass.

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline { _draws->setPipeline((AdrenoRenderPipeline *)pipeline); }
- (void)setDepthStencilState:(id<MTLDepthStencilState>)state { _draws->setDepthStencil((AdrenoDepthStencil *)state); }
- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count { _draws->setViewports(viewports, count); }
- (void)setViewport:(MTLViewport)viewport { _draws->setViewports(&viewport, 1); }
- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count { _draws->setScissors(rects, count); }
- (void)setScissorRect:(MTLScissorRect)rect { _draws->setScissors(&rect, 1); }
- (void)setCullMode:(MTLCullMode)mode { _draws->setCullMode(mode); }
- (void)setFrontFacingWinding:(MTLWinding)winding { _draws->setFrontFacing(winding); }
- (void)setTriangleFillMode:(MTLTriangleFillMode)mode { _draws->setFillMode(mode); }
- (void)setDepthClipMode:(MTLDepthClipMode)mode { _draws->setDepthClipMode(mode); }
- (void)setDepthClipModeSPI:(NSUInteger)mode { [self setDepthClipMode:MTLDepthClipMode(mode)]; }
- (void)setLineWidth:(float)width { _draws->setLineWidth(width); }
- (void)setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp { _draws->setDepthBias(bias, slope, clamp); }
- (void)setDepthTestMinBound:(float)min maxBound:(float)max { _draws->setDepthBounds(min, max); }
- (void)setBlendColorRed:(float)red green:(float)green blue:(float)blue alpha:(float)alpha { _draws->setBlendColor(red, green, blue, alpha); }
- (void)setStencilReferenceValue:(uint32_t)value { _draws->setStencilReferences(value, value); }
- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back { _draws->setStencilReferences(front, back); }
- (void)setVertexAmplificationCount:(NSUInteger)count viewMappings:(const MTLVertexAmplificationViewMapping *)mappings {
    if (count < 1 || count > 2) return [self refuse:_cmd];
    _draws->setViews(count, mappings);
}
- (void)setVertexAmplificationMode:(NSUInteger)mode value:(NSUInteger)value {
    if (value > 1) [self refuse:_cmd];
}
- (void)setColorAttachmentMap:(MTLLogicalToPhysicalColorAttachmentMap *)map { _draws->setColorMap(map); }
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset { _draws->setVisibilityResult(mode, offset); }

- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index { _pass->setStoreAction(action, unsigned(index)); }
- (void)setDepthStoreAction:(MTLStoreAction)action { _pass->setDepthStoreAction(action); }
- (void)setStencilStoreAction:(MTLStoreAction)action { _pass->setStencilStoreAction(action); }

- (void)drawPrimitives:(MTLPrimitiveType)type
           vertexStart:(NSUInteger)start
           vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instances
          baseInstance:(NSUInteger)base {
    _draws->draw(type, start, count, instances, base);
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances {
    _draws->draw(type, start, count, instances, 0);
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count {
    _draws->draw(type, start, count, 1, 0);
}
- (void)drawMeshThreadgroups:(MTLSize)groups threadsPerObjectThreadgroup:(MTLSize)object threadsPerMeshThreadgroup:(MTLSize)mesh {
    _draws->drawMeshThreadgroups(groups, object, mesh);
}
- (void)drawMeshThreads:(MTLSize)threads threadsPerObjectThreadgroup:(MTLSize)object threadsPerMeshThreadgroup:(MTLSize)mesh {
    _draws->drawMeshThreads(threads, object, mesh);
}
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    KernelStage &object = _draws->meshStages().object;
    object.threadgroupBytes[index] = uint32_t(length);
    object.bound.rewrite();
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    _draws->setThreadgroupMemory(length, offset, index);
}
- (void)dispatchThreadsPerTile:(MTLSize)threads { _draws->dispatchThreadsPerTile(threads); }
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)commands withRange:(NSRange)range {
    if (!_draws->execute((AdrenoIndirectCommands *)commands, range)) [self refuse:_cmd];
}

- (BOOL)isMemorylessRender { return NO; }
- (NSUInteger)tileWidth { return _pass->tile().width; }
- (NSUInteger)tileHeight { return _pass->tile().height; }

REFUSED(setToolsDispatchBufferSPI:(NSUInteger)buffer atIndex:(NSUInteger)index stages:(MTLRenderStages)stages)
