// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "../Device.h"

NS_ASSUME_NONNULL_BEGIN

@interface AdrenoQueue4 : _MTL4CommandQueue <MTL4CommandQueueSPI>
- (nullable instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTL4CommandQueueDescriptor *)descriptor;
@end

NS_ASSUME_NONNULL_END
