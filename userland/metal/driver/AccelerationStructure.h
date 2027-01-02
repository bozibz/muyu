// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "Buffer.h"

#include <vector>

NS_ASSUME_NONNULL_BEGIN

// What of a structure is the driver's own: a record for each geometry, and behind those the data of the primitives, without gaps.
struct GeometryRecords {
    std::vector<shader::GeometryRecord> records;       // empty in a structure of instances
    std::vector<uint32_t> primitives;                  // of each geometry
    uint64_t bytes = 0;                                // of both
};

// One is the memory that Turnip builds in, and its resource ID is the address, which is what shaders and other structures take.
@interface AdrenoAccelerationStructure : AdrenoResource <MTLAccelerationStructure> {
@public
    uint64_t _address;
    NSUInteger _size;
    GeometryRecords _records;                          // once all is done that has been encoded
}
- (nullable instancetype)initWithDevice:(AdrenoDevice *)device size:(NSUInteger)size;
- (nullable instancetype)initWithBuffer:(AdrenoBuffer *)buffer offset:(NSUInteger)offset;

// One that gets its place in a heap from bindAtOffset:.
- (instancetype)initInHeapOf:(AdrenoDevice *)device memory:(AdrenoMemory *)memory size:(NSUInteger)size options:(MTLResourceOptions)options;
- (void)bindAtOffset:(NSUInteger)offset;
@end

NS_ASSUME_NONNULL_END
