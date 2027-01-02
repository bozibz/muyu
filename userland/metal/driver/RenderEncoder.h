// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "CommandBuffer.h"
#import "RenderPass.h"

NS_ASSUME_NONNULL_BEGIN

@interface AdrenoRenderEncoder : _MTLCommandEncoder <MTLRenderCommandEncoder>
- (instancetype)initWithCommandBuffer:(AdrenoCommandBuffer *)commandBuffer descriptor:(MTLRenderPassDescriptor *)descriptor;
// An encoder for a part of a pass, with an upkeep of its own, that a parallel encoder records.
- (instancetype)initWithCommandBuffer:(AdrenoCommandBuffer *)commandBuffer pass:(RenderPass *)pass part:(PassPart *)part;
- (void)refuse:(SEL)method;
@end

NS_ASSUME_NONNULL_END
