// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "ParallelRenderEncoder.h"
#import "CounterSamples.h"
#import "RenderEncoder.h"

#include <memory>

@implementation AdrenoParallelRenderEncoder {
    AdrenoCommandBuffer *__unsafe_unretained _owner;
    RenderPass _pass;
    PassSamples _samples;
    std::vector<std::unique_ptr<PassPart>> _parts;
}

- (instancetype)initWithCommandBuffer:(AdrenoCommandBuffer *)commandBuffer renderPassDescriptor:(MTLRenderPassDescriptor *)descriptor {
    if (!(self = [super initWithCommandBuffer:commandBuffer renderPassDescriptor:descriptor])) return nil;
    _owner = commandBuffer;
    _samples = PassSamples(*commandBuffer->_recording, descriptor);
    NSString *problem = nil;
    if (!_pass.make(descriptor, &problem))
        commandBuffer->_recording->fail([@"parallelRenderCommandEncoderWithDescriptor: " stringByAppendingString:problem]);
    return self;
}

- (id<MTLRenderCommandEncoder>)renderCommandEncoder {
    PassPart *part;
    @synchronized(self) { part = _parts.emplace_back(std::make_unique<PassPart>()).get(); }
    return [[AdrenoRenderEncoder alloc] initWithCommandBuffer:_owner pass:&_pass part:part];
}

- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index { _pass.setStoreAction(action, unsigned(index)); }
- (void)setDepthStoreAction:(MTLStoreAction)action { _pass.setDepthStoreAction(action); }
- (void)setStencilStoreAction:(MTLStoreAction)action { _pass.setStencilStoreAction(action); }
- (void)barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before { _owner->_recording->hazards.wait(everyUnit, everyUnit); }
- (void)insertSplit {}
- (BOOL)separateCommits { return NO; }
- (void)setSeparateCommits:(BOOL)separate {}

- (void)endEncoding {
    std::vector<PassPart *> parts;
    for (const auto &part : _parts) parts.push_back(part.get());
    _samples.start(*_owner->_recording);
    _pass.record(*_owner->_recording, parts);
    _samples.end(*_owner->_recording);
    _parts.clear();
    [super endEncoding];
}

@end
