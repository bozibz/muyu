// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "Buffer.h"

NS_ASSUME_NONNULL_BEGIN

class Transfers;

// An array with up to 16 dimensions in a buffer: the application's, or one that nobody else sees.
@interface AdrenoTensor : AdrenoResource <MTLTensorSPI>
- (nullable instancetype)initWithDevice:(AdrenoDevice *)device
                             descriptor:(MTLTensorDescriptor *)descriptor
                                 buffer:(nullable AdrenoBuffer *)buffer
                                 offset:(NSUInteger)offset
                                  error:(NSError **)error;
@end

@interface AdrenoDevice (Tensors)
- (nullable id<MTLTensor>)mtlTensorFromGpuResourceID:(MTLResourceID)name;
@end

// The elements of one slice into as many of another, in order. False for what no copy can do.
bool copyTensor(Transfers &transfers, id<MTLTensor> source, MTLTensorSlice from, id<MTLTensor> destination, MTLTensorSlice to);

NS_ASSUME_NONNULL_END
