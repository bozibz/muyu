// SPDX-License-Identifier: BSD-2-Clause-Patent
// Argument buffers as the compiled functions read them: a structure with a GPU address for each buffer and a heap slot, widened to
// eight bytes, for each texture and sampler, all at the offsets Metal's reflection gives.
#pragma once
#import "Device.h"

NS_ASSUME_NONNULL_BEGIN

@interface AdrenoArgumentLayout : _MTLIndirectArgumentBufferLayout
- (instancetype)initWithDevice:(AdrenoDevice *)device structType:(MTLStructType *)type alignment:(NSUInteger)alignment;
@end

@interface AdrenoArgumentEncoder : _MTLIndirectArgumentEncoder
- (instancetype)initWithDevice:(AdrenoDevice *)device layout:(AdrenoArgumentLayout *)layout;
@end

NS_ASSUME_NONNULL_END
