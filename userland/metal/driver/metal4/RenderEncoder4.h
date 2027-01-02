// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "CommandBuffer4.h"

NS_ASSUME_NONNULL_BEGIN

@interface AdrenoRenderEncoder4 : _MTL4RenderCommandEncoder <MTL4RenderCommandEncoderSPI>
- (instancetype)initWithCommandBuffer:(AdrenoCommandBuffer4 *)commandBuffer
                           descriptor:(MTL4RenderPassDescriptor *)descriptor
                              options:(MTL4RenderEncoderOptions)options;
@end

NS_ASSUME_NONNULL_END
