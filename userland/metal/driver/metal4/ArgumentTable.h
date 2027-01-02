// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "../Arguments.h"

NS_ASSUME_NONNULL_BEGIN

// What an encoder reads when it draws or dispatches, so that a table can change right after. All that a client says of a resource is where it
// is: the texture itself is needed only for those that are more than a slot, see AdrenoDevice specialTextureAt:.
@interface AdrenoArgumentTable : _MTL4ArgumentTable <MTL4ArgumentTableSPI> {
@public
    StageArguments _arguments;
    std::atomic<uint64_t> _retainer;                   // the last command buffer to have retained it
}
- (nullable instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTL4ArgumentTableDescriptor *)descriptor;
@end

NS_ASSUME_NONNULL_END
