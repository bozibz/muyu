// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "CommandBuffer.h"
#import "AccelerationEncoder.h"
#import "BlitEncoder.h"
#import "ComputeEncoder.h"
#import "Dispatches.h"
#import "Draws.h"
#import "Events.h"
#import "ParallelRenderEncoder.h"
#import "RenderEncoder.h"
#import "RenderPass.h"
#include "RenderPassMerge.h"
#import "ResourceStateEncoder.h"

@implementation AdrenoCommandBuffer {
    AdrenoDevice *__unsafe_unretained _device;
    AdrenoQueue *__unsafe_unretained _queuePtr;        // avoids self.commandQueue ObjC dispatch on hot paths
    uint64_t _value;                                   // of the queue, once this is done; zero until it is submitted
    bool _clientHandles;                               // it has scheduled handlers of the client's
}

- (instancetype)initWithQueue:(AdrenoQueue *)queue device:(AdrenoDevice *)device retainedReferences:(BOOL)retained {
    if (!(self = [super initWithQueue:queue retainedReferences:retained])) return nil;
    _device = device;
    _queuePtr = queue;
    _recording = std::make_unique<Recording>(device);
    return self;
}

- (id<MTLDevice>)device { return _device; }
- (void)refuse:(SEL)method { _recording->refuse(method); }

// Nothing here is protected content's own, so what asks for its protection is drawn like the rest.
- (NSUInteger)protectionOptions { return 0; }
- (void)setProtectionOptions:(NSUInteger)options {}

// ---- intra-CB render pass merging & cross-frame RenderPass/PassPart pooling on AdrenoQueue

- (std::unique_ptr<RenderPass>)takePass { return [_queuePtr takePass]; }
- (std::unique_ptr<PassPart>)takePart { return [_queuePtr takePart]; }
- (void)returnPass:(std::unique_ptr<RenderPass>)pass { [_queuePtr returnPass:std::move(pass)]; }
- (void)returnPart:(std::unique_ptr<PassPart>)part { [_queuePtr returnPart:std::move(part)]; }

- (void)submitPass:(std::unique_ptr<RenderPass>)pass part:(std::unique_ptr<PassPart>)part {
    if (_recording->failure() || !pass || !part) {
        [self returnPart:std::move(part)];
        [self returnPass:std::move(pass)];
        for (auto &p : _pendingParts) [self returnPart:std::move(p)];
        _pendingParts.clear();
        [self returnPass:std::move(_pendingPass)];
        return;
    }
    // Decouple CB-end flush from pass-merge disable: in default aggressive mode, only real per-pass
    // writable argbuf/ICB/Metal-4/useResource:Write/useHeap writes (part->hasIndirectWrites) block merging.
    // Rollback with TURNIP_METAL_AGGRESSIVE_MERGE=0.
    const bool hasIndirect = renderpass::aggressiveMergeEnabled()
        ? false
        : (_recording->hasIndirectWrites || [_queuePtr hasResidencySets] || _recording->hasResidencySets());
    const std::span<const std::unique_ptr<PassPart>> nextSpan(&part, 1);
    if (_pendingPass && _pendingPass->canMergeWith(*pass, _pendingParts, nextSpan, hasIndirect)) {
        _pendingPass->mergeWith(*pass);
        _pendingParts.push_back(std::move(part));
        [self returnPass:std::move(pass)];
        return;
    }
    [self flushPendingPass];
    _pendingPass = std::move(pass);
    _pendingParts.push_back(std::move(part));
}

- (void)flushPendingPass {
    if (!_pendingPass) return;
    auto pass = std::move(_pendingPass);
    const size_t n = _pendingParts.size();
    if (!_recording->failure()) {
        PassPart *stackParts[8];
        std::vector<PassPart *> heapParts;
        PassPart **rawParts = stackParts;
        if (n > std::size(stackParts)) {
            heapParts.resize(n);
            rawParts = heapParts.data();
        }
        for (size_t i = 0; i < n; i++) rawParts[i] = _pendingParts[i].get();
        pass->record(*_recording, {rawParts, n});
    }
    for (auto &p : _pendingParts) [self returnPart:std::move(p)];
    _pendingParts.clear();
    [self returnPass:std::move(pass)];
}

// ---- handlers of the client's that run once it is scheduled

- (void)addScheduledHandler:(MTLCommandBufferHandler)handler {
    _clientHandles = true;
    [super addScheduledHandler:handler];
}
// The base class presents in such a handler too, but one that wants nothing of the client's.
#define PRESENT(...) { const bool clientHandles = _clientHandles; [super __VA_ARGS__]; _clientHandles = clientHandles; }
- (void)presentDrawable:(id<MTLDrawable>)drawable PRESENT(presentDrawable:drawable)
- (void)presentDrawable:(id<MTLDrawable>)drawable options:(NSDictionary *)options PRESENT(presentDrawable:drawable options:options)
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)time PRESENT(presentDrawable:drawable atTime:time)
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration
    PRESENT(presentDrawable:drawable afterMinimumDuration:duration)

- (bool)mayHandleHere { return !_clientHandles || _waiter == pthread_self(); }

// ---- the work of the queue

- (void)closeForSubmission { [self flushPendingPass]; }
- (void)forEachRecording:(NS_NOESCAPE void (^)(Recording &))visit { visit(*_recording); }
- (void)wasSubmittedAs:(uint64_t)value since:(uint64_t)start error:(NSError *)refusal {
    _value = value;
    [(AdrenoQueue *)self.commandQueue tellScheduled:self since:start error:refusal ?: _recording->failure()];
}
- (void)finishWithError:(NSError *)error {
    [self waitUntilScheduled];                         // whose handlers may be running elsewhere
    for (auto &p : _pendingParts) [_queuePtr returnPart:std::move(p)];
    _pendingParts.clear();
    [_queuePtr returnPass:std::move(_pendingPass)];
    _pooledDraws.reset();
    _pooledDispatches.reset();
    const auto [start, end] = _recording->finish(!error);
    [(AdrenoQueue *)self.commandQueue commandBufferDidComplete:self startTime:start completionTime:end error:_recording->failure() ?: error];
}

- (void)waitUntilCompleted {
    [self waitUntilScheduled];
    if (_value) [(AdrenoQueue *)self.commandQueue waitForValue:_value];
    [super waitUntilCompleted];
}

// ---- encoders

- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    [self flushPendingPass];
    return [[AdrenoBlitEncoder alloc] initWithCommandBuffer:self samples:PassSamples()];
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)descriptor {
    [self flushPendingPass];
    return [[AdrenoBlitEncoder alloc] initWithCommandBuffer:self samples:PassSamples(*_recording, descriptor)];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)type {
    [self flushPendingPass];
    return [[AdrenoComputeEncoder alloc] initWithCommandBuffer:self dispatchType:type samples:PassSamples()];
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoder { return [self computeCommandEncoderWithDispatchType:MTLDispatchTypeSerial]; }
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)descriptor {
    [self flushPendingPass];
    return [[AdrenoComputeEncoder alloc] initWithCommandBuffer:self
                                                  dispatchType:descriptor.dispatchType
                                                       samples:PassSamples(*_recording, descriptor)];
}

- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)descriptor {
    return [[AdrenoRenderEncoder alloc] initWithCommandBuffer:self descriptor:descriptor];
}
- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)descriptor {
    [self flushPendingPass];
    return [[AdrenoParallelRenderEncoder alloc] initWithCommandBuffer:self renderPassDescriptor:descriptor];
}

- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoder {
    [self flushPendingPass];
    return [[AdrenoResourceStateEncoder alloc] initWithCommandBuffer:self samples:PassSamples()];
}
- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoderWithDescriptor:(MTLResourceStatePassDescriptor *)descriptor {
    [self flushPendingPass];
    return [[AdrenoResourceStateEncoder alloc] initWithCommandBuffer:self samples:PassSamples(*_recording, descriptor)];
}
- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoder {
    [self flushPendingPass];
    return [[AdrenoAccelerationEncoder alloc] initWithCommandBuffer:self];
}
- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoderWithDescriptor:
    (MTLAccelerationStructurePassDescriptor *)descriptor {
    return self.accelerationStructureCommandEncoder;
}

// ---- events

- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    [self flushPendingPass];
    _recording->waitForEvent((AdrenoEvent *)event, value);
}
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    [self flushPendingPass];
    _recording->signalEvent((AdrenoEvent *)event, value);
}
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value agentMask:(uint64_t)agents {
    [self encodeSignalEvent:event value:value];
}
- (void)encodeSignalEventScheduled:(id<MTLSharedEvent>)event value:(uint64_t)value {
    [super addScheduledHandler:^(id<MTLCommandBuffer>) { event.signaledValue = value; }];
}
REFUSED_OBJECT(debugCommandEncoder)
REFUSED(encodeConditionalAbortEvent:(id<MTLEvent>)event)
// The HUD, which gives up after a moment on a Mac. It always signals what it waits for.
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value timeout:(uint32_t)timeout {
    [self encodeWaitForEvent:event value:value];
}

// ---- what a command buffer is asked besides

- (void)useResidencySet:(id<MTLResidencySet>)set { _recording->use((AdrenoResidencySet *)set); }
- (void)useResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])sets count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; i++) [self useResidencySet:sets[i]];
}

- (void)commitWithDeadline:(uint64_t)deadline { [self commit]; }
- (void)setResponsibleTaskIDs:(const uint32_t *)tasks count:(uint32_t)count {}
- (void)addPurgedHeap:(id<MTLHeap>)heap {}
- (void)addPurgedResource:(id<MTLResource>)resource {}

@end
