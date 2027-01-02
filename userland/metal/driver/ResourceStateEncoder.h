// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "CommandBuffer.h"
#import "CounterSamples.h"

NS_ASSUME_NONNULL_BEGIN

@interface AdrenoResourceStateEncoder : _MTLCommandEncoder <MTLResourceStateCommandEncoder>
- (instancetype)initWithCommandBuffer:(AdrenoCommandBuffer *)commandBuffer samples:(PassSamples)samples;
- (void)refuse:(SEL)method;
@end

NS_ASSUME_NONNULL_END
