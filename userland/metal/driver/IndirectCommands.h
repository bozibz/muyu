// SPDX-License-Identifier: BSD-2-Clause-Patent
// Indirect command buffers: the packets of a shader::Commands, which the CPU and shaders write alike and the GPU runs where they lie. Which
// pipeline a draw has is kept here if the CPU said it, and one that a shader chose is in its packets. A dispatch's is always there, and
// here for it to live.
#pragma once
#import "Buffer.h"
#import "Upkeep.h"

NS_ASSUME_NONNULL_BEGIN

@class AdrenoRenderPipeline;

@interface AdrenoIndirectCommands : AdrenoResource <MTLIndirectCommandBuffer> {
@public
    shader::Commands _layout;
    AdrenoBuffer *_buffer;                             // it and the commands
    bool _inheritsPipeline;
    std::atomic<bool> _known;                          // to shaders, by its ID
    NSString *_Nullable _refused;                      // a method that sets what a command cannot have
}
- (nullable instancetype)initWithDevice:(AdrenoDevice *)device
                             descriptor:(MTLIndirectCommandBufferDescriptor *)descriptor
                                  count:(NSUInteger)count
                                options:(MTLResourceOptions)options;
- (uint64_t)addressOfCommand:(NSUInteger)index;
- (bool)mayHaveChosenPipelines;                       // by a shader
// Calls DRAW for each part of RANGE whose draws have one PIPELINE, null for the encoder's; false when they cannot be executed. ANY stands
// for whichever pipelines the draws of a part bring themselves; without it none do.
- (bool)forEachPartOf:(NSRange)range any:(nullable AdrenoRenderPipeline *)any
                 draw:(NS_NOESCAPE void (^)(AdrenoRenderPipeline *_Nullable pipeline, NSRange part))draw;
- (bool)dispatches:(NSRange)range;                     // whether they can be executed, as dispatches

// What the CPU keeps of a copy or reset that the GPU makes of the rest.
- (void)forget:(NSRange)range;
- (void)recall:(NSRange)range of:(AdrenoIndirectCommands *)other at:(NSUInteger)index;
@end
// The first and the count are the two words at RANGE.
adreno::CommandRangeInMemory rangeFromGPU(AdrenoIndirectCommands *commands, uint64_t range, Upkeep &upkeep);

NS_ASSUME_NONNULL_END
