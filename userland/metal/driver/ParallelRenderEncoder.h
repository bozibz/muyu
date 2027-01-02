// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "RenderPass.h"

NS_ASSUME_NONNULL_BEGIN

// One render pass whose draws several threads encode, in the order they asked for their encoders.
@interface AdrenoParallelRenderEncoder : _MTLParallelRenderCommandEncoder
@end

NS_ASSUME_NONNULL_END
