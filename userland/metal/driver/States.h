// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "Texture.h"

NS_ASSUME_NONNULL_BEGIN

@interface AdrenoSampler : _MTLSamplerState {
@public
    uint32_t _slot;
}
- (instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTLSamplerDescriptor *)descriptor;
- (uint32_t)slotWithLodMin:(float)min max:(float)max;  // for as long as this sampler exists
@end

@interface AdrenoDepthStencil : _MTLDepthStencilState
- (instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTLDepthStencilDescriptor *)descriptor;
- (void)setIn:(VkCommandBuffer)commands;
@end

// Metal lets a GPU round the quality that a map asks for up. This one has fragments of two or four pixels a side where half the quality or
// a quarter will do, in a picture that keeps the screen's size.
@interface AdrenoRateMap : _MTLRasterizationRateMap {
@public
    AdrenoTexture *_rates;                             // a texel for each 8 by 8 pixels, as Vulkan has them
}
- (nullable instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTLRasterizationRateMapDescriptor *)descriptor;
@end

VkCompareOp compareOp(MTLCompareFunction);

NS_ASSUME_NONNULL_END
