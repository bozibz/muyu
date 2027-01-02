// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "../Device.h"

NS_ASSUME_NONNULL_BEGIN

// Metal 4's descriptors put into Metal 3's words, for the compiler that both have.
@interface AdrenoCompiler4 : _MTL4Compiler <MTL4CompilerSPI> {
@public
    id<MTLBinaryArchive> _only;                        // it compiles nothing, but takes what is in there
}
- (nullable instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTL4CompilerDescriptor *)descriptor;
@end

NS_ASSUME_NONNULL_END
