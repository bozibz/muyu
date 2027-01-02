// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "Memory.h"

NS_ASSUME_NONNULL_BEGIN

class SparseTiles;

constexpr NSUInteger bufferAlignment = 256;            // any texel buffer or linear texture fits at offset zero

@interface AdrenoBuffer : AdrenoResource <MTLBufferSPI> {
@public
    uint64_t _address;
    NSUInteger _length;
    VkDeviceSize _memoryOffset;                        // of its first byte in the VkDeviceMemory
    std::unique_ptr<SparseTiles> _sparse;              // null for a buffer with memory of its own
    bool _argumentBuffer;                              // encoded by AdrenoArgumentEncoder
    bool _writableArgumentBuffer;                      // argument buffer whose layout contains writable resources/ICBs/tables
}
- (nullable instancetype)initWithDevice:(AdrenoDevice *)device length:(NSUInteger)length options:(MTLResourceOptions)options;
- (nullable instancetype)initWithDevice:(AdrenoDevice *)device
                                  bytes:(void *)bytes
                                 length:(NSUInteger)length
                                options:(MTLResourceOptions)options
                            deallocator:(nullable void (^)(void *, NSUInteger))deallocator;
- (nullable instancetype)initWithDevice:(AdrenoDevice *)device
                                 length:(NSUInteger)length
                                options:(MTLResourceOptions)options
                            sparseTiles:(NSUInteger)tileBytes;
- (nullable instancetype)initWithSurface:(AdrenoMemory *)surface;

// A buffer that gets its place in a heap from bindAtOffset:.
- (instancetype)initInHeapOf:(AdrenoDevice *)device memory:(AdrenoMemory *)memory length:(NSUInteger)length options:(MTLResourceOptions)options;
- (void)bindAtOffset:(NSUInteger)offset;
@end

NS_ASSUME_NONNULL_END
