// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "../Buffer.h"
#import "../Recording.h"

NS_ASSUME_NONNULL_BEGIN

// Timestamps. The entries are as the GPU's counter had them, and what programs get of them are nanoseconds.
@interface AdrenoCounterHeap : NSObject <MTL4CounterHeap> {
@public
    AdrenoBuffer *_entries;
}
- (nullable instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTL4CounterHeapDescriptor *)descriptor;
- (BOOL)has:(NSRange)range;
- (uint64_t)addressOf:(NSUInteger)index;
- (void)resolve:(NSRange)range to:(uint64_t)address in:(Recording &)recording;           // by a dispatch
@end

NS_ASSUME_NONNULL_END
