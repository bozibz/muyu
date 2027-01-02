// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "AccelerationEncoder.h"
#import "Builds.h"
#import "Events.h"
#import "Heap.h"

#include <memory>

@implementation AdrenoAccelerationEncoder {
    Recording *_recording;
    std::unique_ptr<Builds> _builds;
}

- (instancetype)initWithCommandBuffer:(AdrenoCommandBuffer *)commandBuffer {
    if (!(self = [super initWithCommandBuffer:commandBuffer])) return nil;
    _recording = commandBuffer->_recording.get();
    _builds = std::make_unique<Builds>(*_recording, true);
    _recording->hazards.beginEncoder();
    return self;
}

- (void)refuse:(SEL)method { _recording->refuse(method); }
- (NSUInteger)getType { return 1; }                    // compute, as the base class has no number for this one

- (void)buildAccelerationStructure:(id<MTLAccelerationStructure>)structure
                        descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                     scratchBuffer:(id<MTLBuffer>)scratch
               scratchBufferOffset:(NSUInteger)offset {
    _builds->build((AdrenoAccelerationStructure *)structure, descriptor, {scratch, offset});
}
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)source
                        descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                       destination:(id<MTLAccelerationStructure>)destination
                     scratchBuffer:(id<MTLBuffer>)scratch
               scratchBufferOffset:(NSUInteger)offset {
    [self refitAccelerationStructure:source descriptor:descriptor destination:destination scratchBuffer:scratch scratchBufferOffset:offset
                             options:refitsEverything];
}
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)source
                        descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                       destination:(id<MTLAccelerationStructure>)destination
                     scratchBuffer:(id<MTLBuffer>)scratch
               scratchBufferOffset:(NSUInteger)offset
                           options:(MTLAccelerationStructureRefitOptions)options {
    _builds->refit((AdrenoAccelerationStructure *)source, descriptor, (AdrenoAccelerationStructure *)destination, {scratch, offset}, options);
}
- (void)copyAccelerationStructure:(id<MTLAccelerationStructure>)source toAccelerationStructure:(id<MTLAccelerationStructure>)destination {
    _builds->copy((AdrenoAccelerationStructure *)source, (AdrenoAccelerationStructure *)destination);
}
- (void)copyAndCompactAccelerationStructure:(id<MTLAccelerationStructure>)source toAccelerationStructure:(id<MTLAccelerationStructure>)destination {
    [self copyAccelerationStructure:source toAccelerationStructure:destination];
}
- (void)writeCompactedAccelerationStructureSize:(id<MTLAccelerationStructure>)structure toBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset {
    [self writeCompactedAccelerationStructureSize:structure toBuffer:buffer offset:offset sizeDataType:MTLDataTypeUInt];
}
- (void)writeCompactedAccelerationStructureSize:(id<MTLAccelerationStructure>)structure
                                       toBuffer:(id<MTLBuffer>)buffer
                                         offset:(NSUInteger)offset
                                   sizeDataType:(MTLDataType)type {
    _builds->writeCompactedSize((AdrenoAccelerationStructure *)structure, {buffer, offset}, type == MTLDataTypeULong);
}

// ---- what builds reach without being given it, and their order

- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage { _builds->use((AdrenoResource *)resource, usage & MTLResourceUsageWrite); }
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count usage:(MTLResourceUsage)usage {
    for (NSUInteger i = 0; i < count; i++) [self useResource:resources[i] usage:usage];
}
- (void)useHeap:(id<MTLHeap>)heap { _builds->use((AdrenoHeap *)heap); }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])heaps count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; i++) [self useHeap:heaps[i]];
}

- (void)waitForFence:(id<MTLFence>)fence { _recording->waitForFence((AdrenoFence *)fence, buildUnits); }
- (void)updateFence:(id<MTLFence>)fence { _recording->updateFence((AdrenoFence *)fence, buildUnits); }
- (void)barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before { _recording->hazards.wait(everyUnit, buildUnits); }
- (void)insertSplit {}

REFUSED(sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)buffer atSampleIndex:(NSUInteger)index withBarrier:(BOOL)barrier)

// A structure outside of the memory it was built in, or in a form that others can read.
REFUSED(serializeAccelerationStructure:(id)structure toBuffer:(id<MTLBuffer>)buffer serializedBufferOffset:(NSUInteger)offset)
REFUSED(serializePrimitiveAccelerationStructure:(id)structure toBuffer:(id<MTLBuffer>)buffer serializedBufferOffset:(NSUInteger)offset)
REFUSED(serializeInstanceAccelerationStructure:(id)structure primitiveAccelerationStructures:(NSArray *)structures toBuffer:(id<MTLBuffer>)buffer
                        serializedBufferOffset:(NSUInteger)offset)
REFUSED(deserializeAccelerationStructure:(id)structure fromBuffer:(id<MTLBuffer>)buffer serializedBufferOffset:(NSUInteger)offset)
REFUSED(deserializeAccelerationStructure:(id)structure primitiveAccelerationStructures:(NSArray *)structures fromBuffer:(id<MTLBuffer>)buffer
                  serializedBufferOffset:(NSUInteger)offset)
REFUSED(deserializePrimitiveAccelerationStructure:(id)structure fromBuffer:(id<MTLBuffer>)buffer serializedBufferOffset:(NSUInteger)offset)
REFUSED(deserializePrimitiveAccelerationStructure:(id)structure fromBuffer:(id<MTLBuffer>)buffer serializedBufferOffset:(NSUInteger)offset
                                   withDescriptor:(id)descriptor)
REFUSED(deserializeInstanceAccelerationStructure:(id)structure primitiveAccelerationStructures:(NSArray *)structures fromBuffer:(id<MTLBuffer>)buffer
                          serializedBufferOffset:(NSUInteger)offset)
REFUSED(deserializeInstanceAccelerationStructure:(id)structure primitiveAccelerationStructures:(NSArray *)structures fromBuffer:(id<MTLBuffer>)buffer
                          serializedBufferOffset:(NSUInteger)offset withDescriptor:(id)descriptor)
REFUSED(writeSerializedAccelerationStructureSize:(id)structure toBuffer:(id<MTLBuffer>)buffer sizeBufferOffset:(NSUInteger)offset)
REFUSED(writeDeserializedAccelerationStructureSize:(id<MTLBuffer>)serialized serializedOffset:(NSUInteger)from toBuffer:(id<MTLBuffer>)buffer
                                  sizeBufferOffset:(NSUInteger)offset)
REFUSED(writeDeserializedPrimitiveAccelerationStructureSizes:(id<MTLBuffer>)serialized serializedOffset:(NSUInteger)from toBuffer:(id<MTLBuffer>)buffer
                                           sizesBufferOffset:(NSUInteger)offset)
REFUSED(writeAccelerationStructureSerializationData:(id)structure toBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset)
REFUSED(writeAccelerationStructureTraversalDepth:(id)structure toBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset)
REFUSED(writeGeometrySizeOfAccelerationStructure:(id)structure toBuffer:(id<MTLBuffer>)buffer sizeBufferOffset:(NSUInteger)offset)
REFUSED(writeGeometryOfAccelerationStructure:(id)structure toBuffer:(id<MTLBuffer>)buffer geometryBufferOffset:(NSUInteger)offset)
REFUSED(writeGenericBVHStructureSizesOfAccelerationStructure:(id)structure toBuffer:(id<MTLBuffer>)buffer sizesBufferOffset:(NSUInteger)offset)
REFUSED(writeGenericBVHStructureOfAccelerationStructure:(id)structure headerBuffer:(id<MTLBuffer>)header headerBufferOffset:(NSUInteger)headerOffset
                                        innerNodeBuffer:(id<MTLBuffer>)inner innerNodeBufferOffset:(NSUInteger)innerOffset
                                         leafNodeBuffer:(id<MTLBuffer>)leaf leafNodeBufferOffset:(NSUInteger)leafOffset
                                        primitiveBuffer:(id<MTLBuffer>)primitive primitiveBufferOffset:(NSUInteger)primitiveOffset
                                         geometryBuffer:(id<MTLBuffer>)geometry geometryOffset:(NSUInteger)geometryOffset
                                instanceTransformBuffer:(id<MTLBuffer>)transform instanceTransformOffset:(NSUInteger)transformOffset)
- (BOOL)writeGenericBVHStructureSizesOfAccelerationStructure:(id)structure into:(id)sizes { return NO; }
- (BOOL)writeGenericBVHStructureOfAccelerationStructure:(id)structure into:(id)buffers { return NO; }

@end
