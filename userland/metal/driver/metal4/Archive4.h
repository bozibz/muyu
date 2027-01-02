// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "../Device.h"

NS_ASSUME_NONNULL_BEGIN

// A file of compiled pipelines: Metal 3's archive, asked by a compiler that may not compile.
@interface AdrenoArchive4 : _MTLObjectWithLabel <MTL4Archive> {
@public
    id<MTLBinaryArchive> _binaries;
}
- (nullable instancetype)initWithDevice:(AdrenoDevice *)device url:(NSURL *)url error:(NSError **)error;
@end

NS_ASSUME_NONNULL_END
