// SPDX-License-Identifier: BSD-2-Clause-Patent
// What AdrenoComputeEncoder4 does with acceleration structures. ComputeEncoder4.mm includes it, as a protocol's methods have to be in the
// class's own implementation.

- (void)buildAccelerationStructure:(id<MTLAccelerationStructure>)structure
                        descriptor:(MTL4AccelerationStructureDescriptor *)descriptor
                     scratchBuffer:(MTL4BufferRange)scratch {
    _builds->build((AdrenoAccelerationStructure *)structure, descriptor, scratch);
}
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)source
                        descriptor:(MTL4AccelerationStructureDescriptor *)descriptor
                       destination:(id<MTLAccelerationStructure>)destination
                     scratchBuffer:(MTL4BufferRange)scratch {
    [self refitAccelerationStructure:source descriptor:descriptor destination:destination scratchBuffer:scratch options:refitsEverything];
}
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)source
                        descriptor:(MTL4AccelerationStructureDescriptor *)descriptor
                       destination:(id<MTLAccelerationStructure>)destination
                     scratchBuffer:(MTL4BufferRange)scratch
                           options:(MTLAccelerationStructureRefitOptions)options {
    _builds->refit((AdrenoAccelerationStructure *)source, descriptor, (AdrenoAccelerationStructure *)destination, scratch, options);
}
- (void)copyAccelerationStructure:(id<MTLAccelerationStructure>)source toAccelerationStructure:(id<MTLAccelerationStructure>)destination {
    _builds->copy((AdrenoAccelerationStructure *)source, (AdrenoAccelerationStructure *)destination);
}
- (void)copyAndCompactAccelerationStructure:(id<MTLAccelerationStructure>)source toAccelerationStructure:(id<MTLAccelerationStructure>)destination {
    [self copyAccelerationStructure:source toAccelerationStructure:destination];
}
- (void)writeCompactedAccelerationStructureSize:(id<MTLAccelerationStructure>)structure toBuffer:(MTL4BufferRange)buffer {
    _builds->writeCompactedSize((AdrenoAccelerationStructure *)structure, buffer, true);
}

// A structure outside of the memory it was built in, or in a form that others can read.
REFUSED(serializePrimitiveAccelerationStructure:(id)structure toBuffer:(MTL4BufferRange)buffer)
REFUSED(serializeInstanceAccelerationStructure:(id)structure referencedAccelerationStructures:(id)structures toBuffer:(MTL4BufferRange)buffer)
REFUSED(deserializePrimitiveAccelerationStructure:(id)structure fromBuffer:(MTL4BufferRange)buffer)
REFUSED(deserializeInstanceAccelerationStructure:(id)structure referencedAccelerationStructures:(id)structures fromBuffer:(MTL4BufferRange)buffer)
REFUSED(writeAccelerationStructureSerializationData:(id)structure toBuffer:(MTL4BufferRange)buffer)
REFUSED(writeAccelerationStructureTraversalDepth:(id)structure toBuffer:(MTL4BufferRange)buffer)
REFUSED(writeDeserializedAccelerationStructureSize:(MTL4BufferRange)serialized toBuffer:(MTL4BufferRange)buffer)
REFUSED(writeSerializedAccelerationStructureSize:(id)structure toBuffer:(MTL4BufferRange)buffer)
REFUSED(writeGenericBVHStructureSizesOfAccelerationStructure:(id)structure toBuffer:(MTL4BufferRange)buffer)
- (BOOL)writeGenericBVHStructureSizesOfAccelerationStructure:(id)structure into:(id)sizes { return NO; }
- (BOOL)writeGenericBVHStructureOfAccelerationStructure:(id)structure into:(id)buffers { return NO; }
