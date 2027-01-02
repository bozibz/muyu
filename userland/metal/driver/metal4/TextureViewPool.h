// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "../Device.h"

NS_ASSUME_NONNULL_BEGIN

// Views in the heap whose resource IDs count up, see shader_abi.h. A shader that has one from memory finds its slots by the ID. A record of
// arguments has only a slot, which is as good to sample; one that is written through a record has slots of its own, side by side.
@interface AdrenoTextureViewPool : _MTLTextureViewPool
- (nullable instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTLResourceViewPoolDescriptor *)descriptor;
@end

uint32_t slotToWrite(uint32_t pooled);                 // for a record, of the view at that slot; the empty one when there is none

NS_ASSUME_NONNULL_END
