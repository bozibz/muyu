// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "ResidencySet.h"

@implementation AdrenoResidencySet {
    AdrenoDevice *__unsafe_unretained _device;
    NSMutableSet<id<MTLAllocation>> *_wanted;
    NSSet<id<MTLAllocation>> *_committed;
    NSArray<AdrenoMemory *> *_surfaces;                // of the committed ones, as each submission asks for them
    NSArray<AdrenoMemory *> *_pendingZeroInit;         // recycled Private memories awaiting first-use GPU zero-init
    std::atomic<bool> _hasPendingZeroInit;
}

- (instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTLResidencySetDescriptor *)descriptor {
    if (!(self = [super init])) return nil;
    _device = device;
    _wanted = [NSMutableSet setWithCapacity:descriptor.initialCapacity];
    _committed = [NSSet set];
    self.label = descriptor.label;
    return self;
}

- (id<MTLDevice>)device { return _device; }

- (void)addAllocation:(id<MTLAllocation>)allocation {
    @synchronized(self) { [_wanted addObject:allocation]; }
}
- (void)addAllocations:(const id<MTLAllocation> __unsafe_unretained [])allocations count:(NSUInteger)count {
    @synchronized(self) {
        for (NSUInteger i = 0; i < count; i++) [_wanted addObject:allocations[i]];
    }
}
- (void)removeAllocation:(id<MTLAllocation>)allocation {
    @synchronized(self) { [_wanted removeObject:allocation]; }
}
- (void)removeAllocations:(const id<MTLAllocation> __unsafe_unretained [])allocations count:(NSUInteger)count {
    @synchronized(self) {
        for (NSUInteger i = 0; i < count; i++) [_wanted removeObject:allocations[i]];
    }
}
- (void)removeAllAllocations {
    @synchronized(self) { [_wanted removeAllObjects]; }
}
- (void)commit {
    @synchronized(self) {
        _committed = [_wanted copy];
        NSMutableArray<AdrenoMemory *> *surfaces = [NSMutableArray array];
        NSMutableArray<AdrenoMemory *> *pendingZero = nil;
        for (id allocation in _committed) {
            if (![allocation isKindOfClass:AdrenoResource.class]) continue;
            AdrenoResource *resource = (AdrenoResource *)allocation;
            if (resource.iosurface)
                [surfaces addObject:[_device memoryOfSurface:resource.iosurface]];
            if (resource->_memory && resource->_memory->_needsZeroInit.load(std::memory_order_acquire)) {
                if (!pendingZero) pendingZero = [NSMutableArray array];
                [pendingZero addObject:resource->_memory];
            }
        }
        _surfaces = surfaces;
        _pendingZeroInit = pendingZero;
        _hasPendingZeroInit.store(pendingZero.count != 0, std::memory_order_release);
    }
}
- (BOOL)containsAllocation:(id<MTLAllocation>)allocation {
    @synchronized(self) { return [_wanted containsObject:allocation]; }
}
- (NSArray<id<MTLAllocation>> *)allAllocations {
    @synchronized(self) { return _wanted.allObjects; }
}
- (NSArray<id<MTLAllocation>> *)allCommittedAllocations {
    @synchronized(self) { return _committed.allObjects; }
}
- (NSUInteger)allocationCount {
    @synchronized(self) { return _wanted.count; }
}
- (uint64_t)allocatedSize {
    @synchronized(self) {
        uint64_t bytes = 0;
        for (id<MTLAllocation> allocation in _committed) bytes += allocation.allocatedSize;
        return bytes;
    }
}

- (void)requestResidency {}
- (void)endResidency {}

- (void)forEachSurface:(NS_NOESCAPE void (^)(AdrenoMemory *memory))visit {
    @synchronized(self) {
        for (AdrenoMemory *surface in _surfaces) visit(surface);
    }
}

- (void)forEachPendingZeroInit:(NS_NOESCAPE void (^)(AdrenoMemory *memory))visit {
    if (!_hasPendingZeroInit.load(std::memory_order_acquire)) return;
    NSArray<AdrenoMemory *> *pending = nil;
    @synchronized(self) { pending = _pendingZeroInit; }
    bool anyLeft = false;
    for (AdrenoMemory *memory in pending) {
        if (!memory->_needsZeroInit.load(std::memory_order_acquire)) continue;
        visit(memory);
        if (memory->_needsZeroInit.load(std::memory_order_acquire)) anyLeft = true;
    }
    if (!anyLeft) {
        @synchronized(self) {
            if (_pendingZeroInit == pending) {
                _pendingZeroInit = nil;
                _hasPendingZeroInit.store(false, std::memory_order_release);
            }
        }
    }
}

@end
