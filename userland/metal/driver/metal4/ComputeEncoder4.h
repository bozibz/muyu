// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "CommandBuffer4.h"

NS_ASSUME_NONNULL_BEGIN

// Dispatches and copies, none of which waits for another unless a barrier says so.
@interface AdrenoComputeEncoder4 : _MTL4ComputeCommandEncoder <MTL4ComputeCommandEncoderSPI>
- (instancetype)initWithCommandBuffer:(AdrenoCommandBuffer4 *)commandBuffer;
@end

NS_ASSUME_NONNULL_END
