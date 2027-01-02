// SPDX-License-Identifier: BSD-2-Clause-Patent
// The copies that a blit encoder of Metal 3 and a compute encoder of Metal 4 have alike. Each includes them, as a protocol's methods have to
// be in the class's own implementation; _transfers is its Transfers.

- (void)copyFromBuffer:(id<MTLBuffer>)source
          sourceOffset:(NSUInteger)sourceOffset
              toBuffer:(id<MTLBuffer>)destination
     destinationOffset:(NSUInteger)destinationOffset
                  size:(NSUInteger)size {
    _transfers->copy((AdrenoBuffer *)source, sourceOffset, (AdrenoBuffer *)destination, destinationOffset, size);
}
- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value {
    _transfers->fill((AdrenoBuffer *)buffer, range, value * 0x01010101u);
}

- (void)copyFromBuffer:(id<MTLBuffer>)buffer
           sourceOffset:(NSUInteger)offset
      sourceBytesPerRow:(NSUInteger)bytesPerRow
    sourceBytesPerImage:(NSUInteger)bytesPerImage
             sourceSize:(MTLSize)size
              toTexture:(id<MTLTexture>)texture
       destinationSlice:(NSUInteger)slice
       destinationLevel:(NSUInteger)level
      destinationOrigin:(MTLOrigin)origin
                options:(MTLBlitOption)options {
    const bool copied = _transfers->copy(Transfers::Rows{(AdrenoBuffer *)buffer, offset, bytesPerRow, bytesPerImage},
                                         Transfers::Place{(AdrenoTexture *)texture, slice, level, origin}, size, options);
    if (!copied) [self refuse:_cmd];
}
- (void)copyFromBuffer:(id<MTLBuffer>)buffer
           sourceOffset:(NSUInteger)offset
      sourceBytesPerRow:(NSUInteger)bytesPerRow
    sourceBytesPerImage:(NSUInteger)bytesPerImage
             sourceSize:(MTLSize)size
              toTexture:(id<MTLTexture>)texture
       destinationSlice:(NSUInteger)slice
       destinationLevel:(NSUInteger)level
      destinationOrigin:(MTLOrigin)origin {
    [self copyFromBuffer:buffer sourceOffset:offset sourceBytesPerRow:bytesPerRow sourceBytesPerImage:bytesPerImage sourceSize:size
               toTexture:texture destinationSlice:slice destinationLevel:level destinationOrigin:origin options:MTLBlitOptionNone];
}
- (void)copyFromTexture:(id<MTLTexture>)texture
                 sourceSlice:(NSUInteger)slice
                 sourceLevel:(NSUInteger)level
                sourceOrigin:(MTLOrigin)origin
                  sourceSize:(MTLSize)size
                    toBuffer:(id<MTLBuffer>)buffer
           destinationOffset:(NSUInteger)offset
      destinationBytesPerRow:(NSUInteger)bytesPerRow
    destinationBytesPerImage:(NSUInteger)bytesPerImage
                     options:(MTLBlitOption)options {
    const bool copied = _transfers->copy(Transfers::Place{(AdrenoTexture *)texture, slice, level, origin},
                                         Transfers::Rows{(AdrenoBuffer *)buffer, offset, bytesPerRow, bytesPerImage}, size, options);
    if (!copied) [self refuse:_cmd];
}
- (void)copyFromTexture:(id<MTLTexture>)texture
                 sourceSlice:(NSUInteger)slice
                 sourceLevel:(NSUInteger)level
                sourceOrigin:(MTLOrigin)origin
                  sourceSize:(MTLSize)size
                    toBuffer:(id<MTLBuffer>)buffer
           destinationOffset:(NSUInteger)offset
      destinationBytesPerRow:(NSUInteger)bytesPerRow
    destinationBytesPerImage:(NSUInteger)bytesPerImage {
    [self copyFromTexture:texture sourceSlice:slice sourceLevel:level sourceOrigin:origin sourceSize:size toBuffer:buffer
        destinationOffset:offset destinationBytesPerRow:bytesPerRow destinationBytesPerImage:bytesPerImage options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id<MTLTexture>)source
              sourceSlice:(NSUInteger)sourceSlice
              sourceLevel:(NSUInteger)sourceLevel
             sourceOrigin:(MTLOrigin)sourceOrigin
               sourceSize:(MTLSize)size
                toTexture:(id<MTLTexture>)destination
         destinationSlice:(NSUInteger)destinationSlice
         destinationLevel:(NSUInteger)destinationLevel
        destinationOrigin:(MTLOrigin)destinationOrigin {
    const bool copied = _transfers->copy(Transfers::Place{(AdrenoTexture *)source, sourceSlice, sourceLevel, sourceOrigin},
                                         Transfers::Place{(AdrenoTexture *)destination, destinationSlice, destinationLevel, destinationOrigin}, size);
    if (!copied) [self refuse:_cmd];
}
- (void)copyFromTexture:(id<MTLTexture>)source
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
              toTexture:(id<MTLTexture>)destination
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
             sliceCount:(NSUInteger)slices
             levelCount:(NSUInteger)levels {
    const bool copied = _transfers->copy(Transfers::Place{(AdrenoTexture *)source, sourceSlice, sourceLevel},
                                         Transfers::Place{(AdrenoTexture *)destination, destinationSlice, destinationLevel}, slices, levels);
    if (!copied) [self refuse:_cmd];
}
- (void)copyFromTexture:(id<MTLTexture>)source toTexture:(id<MTLTexture>)destination {
    if (!_transfers->copy((AdrenoTexture *)source, (AdrenoTexture *)destination)) [self refuse:_cmd];
}
- (void)generateMipmapsForTexture:(id<MTLTexture>)texture { _transfers->generateMipmaps((AdrenoTexture *)texture); }

- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)commands withRange:(NSRange)range {
    if (!_transfers->reset((AdrenoIndirectCommands *)commands, range)) [self refuse:_cmd];
}
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source
                      sourceRange:(NSRange)range
                      destination:(id<MTLIndirectCommandBuffer>)destination
                 destinationIndex:(NSUInteger)index {
    if (!_transfers->copy((AdrenoIndirectCommands *)source, range, (AdrenoIndirectCommands *)destination, index)) [self refuse:_cmd];
}
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)commands withRange:(NSRange)range {}

// Every reader finds the layout a texture has.
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture {}
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture {}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {}

- (void)copyFromTensor:(id<MTLTensor>)source
           sourceSlice:(MTLTensorSlice)sourceSlice
              toTensor:(id<MTLTensor>)destination
      destinationSlice:(MTLTensorSlice)destinationSlice {
    if (!copyTensor(*_transfers, source, sourceSlice, destination, destinationSlice)) [self refuse:_cmd];
}
- (void)copyFromTensor:(id<MTLTensor>)source
             sourceOrigin:(MTLTensorExtents *)sourceOrigin
         sourceDimensions:(MTLTensorExtents *)sourceDimensions
                 toTensor:(id<MTLTensor>)destination
        destinationOrigin:(MTLTensorExtents *)origin
    destinationDimensions:(MTLTensorExtents *)dimensions {
    [self copyFromTensor:source sourceSlice:{sourceOrigin, sourceDimensions} toTensor:destination destinationSlice:{origin, dimensions}];
}
- (void)copyFromTensor:(id<MTLTensor>)source
             sourceOrigin:(MTLTensorExtents *)sourceOrigin
         sourceDimensions:(MTLTensorExtents *)sourceDimensions
              sourcePlane:(NSInteger)sourcePlane
                 toTensor:(id<MTLTensor>)destination
        destinationOrigin:(MTLTensorExtents *)origin
    destinationDimensions:(MTLTensorExtents *)dimensions
         destinationPlane:(NSInteger)plane {
    if (sourcePlane || plane) return [self refuse:_cmd];           // only the first, the data, exists
    [self copyFromTensor:source sourceSlice:{sourceOrigin, sourceDimensions} toTensor:destination destinationSlice:{origin, dimensions}];
}
