// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Queue.h"
#import "CommandBuffer.h"
#import "RenderPass.h"

#include <mach/mach_time.h>
#include <os/lock.h>
#include <vector>

@implementation AdrenoQueue {
    AdrenoDevice *__unsafe_unretained _device;
    std::shared_ptr<Submissions> _submissions;
    std::atomic<uint32_t> _submissionsWanted;
    dispatch_queue_t _handlers;                        // for scheduled handlers, once a client has some
    std::atomic<uint32_t> _handling;                   // command buffers that are there
    NSUInteger _priority, _backgroundPriority;
    os_unfair_lock _poolLock;
    std::vector<std::unique_ptr<RenderPass>> _freePasses;               // cross-frame pool (cap 8)
    std::vector<std::unique_ptr<PassPart>> _freeParts;                  // cross-frame pool (cap 16, keeps HazardTable warm)
}

- (instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTLCommandQueueDescriptor *)descriptor {
    if (!(self = [super initWithDevice:device descriptor:descriptor]) || !(_submissions = Submissions::make(device))) return nil;
    _device = device;
    _priority = 1;                                     // where the system's own queues start
    _backgroundPriority = 2;
    _poolLock = OS_UNFAIR_LOCK_INIT;
    return self;
}

- (id<MTLDevice>)device { return _device; }

- (id<MTLCommandBuffer>)commandBuffer {
    return [[AdrenoCommandBuffer alloc] initWithQueue:self device:_device retainedReferences:YES];
}
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences {
    return [[AdrenoCommandBuffer alloc] initWithQueue:self device:_device retainedReferences:NO];
}

// ---- submitting

// The base class gives a commit to a dispatch queue. Here the committing thread submits, together with whatever others commit while it
// does; one that commits from a handler this calls goes on at once.
- (void)submitCommitted {
    if (_submissionsWanted.fetch_add(1) != 0) return;
    for (uint32_t served = 1; served; served = _submissionsWanted.fetch_sub(served) - served) [self _submitAvailableCommandBuffers];
}

- (void)commitCommandBuffer:(id<MTLCommandBuffer>)commandBuffer wake:(BOOL)wake {
    [super commitCommandBuffer:commandBuffer wake:NO];
    if (wake) [self submitCommitted];
}

- (BOOL)submitCommandBuffer:(id<MTLCommandBuffer>)commandBuffer {
    ((AdrenoCommandBuffer *)commandBuffer)->_waiter = pthread_self();
    [self submitCommitted];
    [commandBuffer waitUntilScheduled];
    return YES;
}

- (void)submitCommandBuffers:(const id<MTLCommandBuffer> __unsafe_unretained *)commandBuffers count:(NSUInteger)count {
    _submissions->submit((const id<AdrenoWork> __unsafe_unretained *)commandBuffers, count);
}
- (void)waitForValue:(uint64_t)value { _submissions->wait(value); }
- (bool)hasResidencySets { return _submissions->hasResidencySets(); }

- (std::unique_ptr<RenderPass>)takePass {
    os_unfair_lock_lock(&_poolLock);
    std::unique_ptr<RenderPass> pass;
    if (!_freePasses.empty()) {
        pass = std::move(_freePasses.back());
        _freePasses.pop_back();
    }
    os_unfair_lock_unlock(&_poolLock);
    return pass ? std::move(pass) : std::make_unique<RenderPass>();
}

- (std::unique_ptr<PassPart>)takePart {
    os_unfair_lock_lock(&_poolLock);
    std::unique_ptr<PassPart> part;
    if (!_freeParts.empty()) {
        part = std::move(_freeParts.back());
        _freeParts.pop_back();
    }
    os_unfair_lock_unlock(&_poolLock);
    return part ? std::move(part) : std::make_unique<PassPart>();
}

- (void)returnPass:(std::unique_ptr<RenderPass>)pass {
    if (!pass) return;
    pass->reset();                                     // releases all strong ObjC attachment/rateMap/visibility refs
    os_unfair_lock_lock(&_poolLock);
    if (_freePasses.size() < 8) _freePasses.push_back(std::move(pass));
    os_unfair_lock_unlock(&_poolLock);
}

- (void)returnPart:(std::unique_ptr<PassPart>)part {
    if (!part) return;
    part->reset();                                     // releases all strong refs while keeping HazardTable capacity warm
    os_unfair_lock_lock(&_poolLock);
    if (_freeParts.size() < 16) _freeParts.push_back(std::move(part));
    os_unfair_lock_unlock(&_poolLock);
}

- (void)tellScheduled:(AdrenoCommandBuffer *)commandBuffer since:(uint64_t)start error:(NSError *)error {
    const uint64_t end = mach_absolute_time();
    // Frames are presented in order, so none goes past one whose handlers have yet to run.
    if (commandBuffer.mayHandleHere && !_handling) return [commandBuffer didScheduleWithStartTime:start endTime:end error:error];
    if (!_handlers) {
        dispatch_queue_attr_t serial = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        _handlers = dispatch_queue_create("Metal scheduled handlers", serial);
    }
    _handling++;
    dispatch_async(_handlers, ^{
        [commandBuffer didScheduleWithStartTime:start endTime:end error:error];
        self->_handling--;
    });
}

// ---- what a queue is asked besides

- (NSUInteger)getGPUPriority { return _priority; }
- (NSUInteger)getBackgroundGPUPriority { return _backgroundPriority; }
// Kept, and nothing more: the GPU runs one job after the other.
- (BOOL)setGPUPriority:(NSUInteger)priority {
    _priority = priority;
    return YES;
}
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(uint16_t)offset { return [self setGPUPriority:priority]; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority {
    _backgroundPriority = priority;
    return YES;
}
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(uint16_t)offset { return [self setBackgroundGPUPriority:priority]; }
- (BOOL)_setGPUPriority:(NSUInteger)priority backgroundPriority:(NSUInteger)background {
    return [self setGPUPriority:priority] && [self setBackgroundGPUPriority:background];
}
- (void)setCompletionQueue:(dispatch_queue_t)queue {}  // handlers run where a command buffer is found done, see Retirement

- (void)addResidencySet:(id<MTLResidencySet>)set { _submissions->add(&set, 1); }
- (void)addResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])sets count:(NSUInteger)count { _submissions->add(sets, count); }
- (void)removeResidencySet:(id<MTLResidencySet>)set { _submissions->remove(&set, 1); }
- (void)removeResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])sets count:(NSUInteger)count { _submissions->remove(sets, count); }

@end
