// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "AccelerationStructure.h"
#import "Heap.h"

@implementation AdrenoAccelerationStructure {
    AdrenoBuffer *_buffer;                             // that it lies in, when the client gave one
}

- (instancetype)initWithDevice:(AdrenoDevice *)device size:(NSUInteger)size {
    if (!size) return nil;
    const MTLResourceOptions options = MTLResourceStorageModePrivate;
    AdrenoMemory *memory = [AdrenoMemory allocate:size alignment:adreno::structureAlignment options:options tracked:true device:device];
    if (!memory) return nil;
    self = [self initInHeapOf:device memory:memory size:size options:options];
    [self bindAtOffset:0];
    return self;
}
- (instancetype)initWithBuffer:(AdrenoBuffer *)buffer offset:(NSUInteger)offset {
    if ((buffer->_address + offset) % adreno::structureAlignment || offset >= buffer->_length) {
        logRefusal([NSString stringWithFormat:@"an acceleration structure at offset %lu of a buffer", offset]);
        return nil;
    }
    if (!(self = [self initInHeapOf:buffer->_device memory:buffer->_memory size:buffer->_length - offset options:buffer->_options])) return nil;
    _buffer = buffer;
    _address = buffer->_address + offset;
    return self;
}
- (instancetype)initInHeapOf:(AdrenoDevice *)device memory:(AdrenoMemory *)memory size:(NSUInteger)size options:(MTLResourceOptions)options {
    if ((self = [super initWithDevice:device memory:memory options:options])) _size = size;
    return self;
}
- (void)bindAtOffset:(NSUInteger)offset { _address = _memory->_allocation.address + offset; }
- (void)dealloc {
    [(AdrenoHeap *)_heap vacate:self];
}

- (NSUInteger)size { return _size; }
- (MTLResourceID)gpuResourceID { return {_address}; }
- (uint64_t)gpuHandle { return _address; }
- (uint64_t)uniqueIdentifier { return _address; }
- (uint64_t)resourceIndex { return _address; }
- (id<MTLBuffer>)buffer { return _buffer; }

@end
