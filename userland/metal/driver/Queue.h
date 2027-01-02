// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "Device.h"

#include <memory>

NS_ASSUME_NONNULL_BEGIN

@class AdrenoCommandBuffer;
class RenderPass;
struct PassPart;

@interface AdrenoQueue : _MTLCommandQueue <MTLCommandQueueSPI>
- (nullable instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTLCommandQueueDescriptor *)descriptor;
- (void)waitForValue:(uint64_t)value;                  // and finishes the command buffers up to it, unless another thread does
- (void)tellScheduled:(AdrenoCommandBuffer *)commandBuffer since:(uint64_t)start error:(nullable NSError *)error;
- (bool)hasResidencySets;
- (std::unique_ptr<RenderPass>)takePass;
- (std::unique_ptr<PassPart>)takePart;
- (void)returnPass:(std::unique_ptr<RenderPass>)pass;
- (void)returnPart:(std::unique_ptr<PassPart>)part;
@end

NS_ASSUME_NONNULL_END
