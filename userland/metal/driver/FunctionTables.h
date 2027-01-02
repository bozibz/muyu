// SPDX-License-Identifier: BSD-2-Clause-Patent
// Functions as values: their handles, and the tables through which shaders call them.
#pragma once
#import "Buffer.h"

NS_ASSUME_NONNULL_BEGIN

// ORIGIN is a number of the stage of a pipeline that a handle or table is made by, and of all stages that are made of that one by linking
// more functions in. What belongs to no pipeline has the origin zero and fits any other.
@interface AdrenoFunctionHandle : _MTLFunctionHandle <MTLFunctionHandleSPI> {
@public
    uint64_t _handle, _origin;                         // see shader::functionHandle
}
- (instancetype)initWithFunction:(id<MTLFunction>)function origin:(uint64_t)origin device:(AdrenoDevice *)device;
@end

// A shader::FunctionTable, of visible or of intersection functions.
@interface AdrenoFunctionTable : AdrenoBuffer <MTLVisibleFunctionTableSPI, MTLIntersectionFunctionTableSPI> {
@public
    AdrenoBuffer *_Nullable _reached[31];              // what the functions get along with the table
}
- (nullable instancetype)initWithDevice:(AdrenoDevice *)device count:(NSUInteger)count origin:(uint64_t)origin;
@end

NS_ASSUME_NONNULL_END
