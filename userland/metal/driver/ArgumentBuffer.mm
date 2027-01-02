// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "ArgumentBuffer.h"
#import "Buffer.h"
#import "RenderEncoder.h"

#include <algorithm>
#include <map>

namespace {

constexpr NSUInteger referenceBytes = 8;               // of a pointer, and of an MTLResourceID

struct Argument {
    NSUInteger offset;
    MTLDataType type;
    MTLStructType *nested;                             // what a pointer to another argument buffer points to
    NSUInteger nestedAlignment;
};
using ArgumentsByIndex = std::map<NSUInteger, Argument>;

struct SizeAndAlign {
    NSUInteger size, align;
};

// Of a value the CPU writes in place.
SizeAndAlign constant(MTLDataType type) {
    struct Scalar {
        MTLDataType first;
        NSUInteger bytes;
    };
    // Each is followed by its vectors of two, three and four.
    static constexpr Scalar scalars[] = {
        {MTLDataTypeFloat, 4}, {MTLDataTypeHalf, 2}, {MTLDataTypeInt, 4}, {MTLDataTypeUInt, 4}, {MTLDataTypeShort, 2}, {MTLDataTypeUShort, 2},
        {MTLDataTypeChar, 1}, {MTLDataTypeUChar, 1}, {MTLDataTypeBool, 1}, {MTLDataTypeLong, 8}, {MTLDataTypeULong, 8}, {MTLDataTypeBFloat, 2},
    };
    for (const Scalar &scalar : scalars) {
        if (type < scalar.first || type >= scalar.first + 4) continue;
        const NSUInteger width = type - scalar.first + 1, padded = width == 3 ? 4 : width;
        return {padded * scalar.bytes, padded * scalar.bytes};
    }
    const auto matrix = [&](MTLDataType first, NSUInteger bytes) -> SizeAndAlign {
        const NSUInteger place = type - first, columns = place / 3 + 2, rows = place % 3 + 2, column = (rows == 3 ? 4 : rows) * bytes;
        return {columns * column, column};
    };
    if (type >= MTLDataTypeFloat2x2 && type <= MTLDataTypeFloat4x4) return matrix(MTLDataTypeFloat2x2, 4);
    if (type >= MTLDataTypeHalf2x2 && type <= MTLDataTypeHalf4x4) return matrix(MTLDataTypeHalf2x2, 2);
    return {referenceBytes, referenceBytes};
}

constexpr NSUInteger alignUp(NSUInteger value, NSUInteger alignment) { return (value + alignment - 1) / alignment * alignment; }

// Lists the arguments of TYPE, which lies OFFSET bytes in and starts at argument INDEX, and returns its size and alignment.
// Sets HASWRITABLE when any member may be written by a shader (non-ReadOnly pointer/texture, ICB, function table, or writable nested argbuf).
SizeAndAlign list(MTLStructType *type, NSUInteger offset, NSUInteger index, ArgumentsByIndex &arguments, bool &hasWritable);

bool nestedHasWritable(MTLStructType *type);

bool valueHasWritable(MTLDataType type, MTLStructType *structure, MTLArrayType *array, MTLPointerType *pointer,
                      MTLTextureReferenceType *texture) {
    if (type == MTLDataTypeStruct) return nestedHasWritable(structure);
    if (type == MTLDataTypeArray)
        return valueHasWritable(array.elementType, array.elementStructType, array.elementArrayType,
                                array.elementPointerType, array.elementTextureReferenceType);
    if (type == MTLDataTypePointer) {
        if (!pointer) return true;
        if (pointer.elementIsArgumentBuffer) return nestedHasWritable(pointer.elementStructType);
        return pointer.access != MTLBindingAccessReadOnly;
    }
    if (type == MTLDataTypeTexture) return !texture || texture.access != MTLBindingAccessReadOnly;
    if (type == MTLDataTypeIndirectCommandBuffer || type == MTLDataTypeVisibleFunctionTable ||
        type == MTLDataTypeIntersectionFunctionTable)
        return true;
    return false;
}

bool nestedHasWritable(MTLStructType *type) {
    if (!type) return true;
    for (MTLStructMember *member in type.members)
        if (valueHasWritable(member.dataType, member.structType, member.arrayType, member.pointerType, member.textureReferenceType))
            return true;
    return false;
}

SizeAndAlign listValue(MTLDataType type, NSUInteger offset, NSUInteger index, MTLStructType *structure, MTLArrayType *array,
                       MTLPointerType *pointer, MTLTextureReferenceType *texture, ArgumentsByIndex &arguments, bool &hasWritable) {
    if (type == MTLDataTypeStruct) return list(structure, offset, index, arguments, hasWritable);
    if (type == MTLDataTypeArray) {
        SizeAndAlign element = {0, 1};
        // Metal leaves the index stride at 0 in the arrays of newArgumentEncoderWithArguments:, whose elements are one argument each.
        const NSUInteger indices = std::max<NSUInteger>(array.argumentIndexStride, 1);
        for (NSUInteger i = 0; i < array.arrayLength; i++)
            element = listValue(array.elementType, offset + i * array.stride, index + i * indices, array.elementStructType,
                                array.elementArrayType, array.elementPointerType, array.elementTextureReferenceType,
                                arguments, hasWritable);
        return {array.arrayLength * std::max(array.stride, element.size), element.align};
    }
    if (valueHasWritable(type, structure, array, pointer, texture)) hasWritable = true;
    MTLStructType *nested = pointer.elementIsArgumentBuffer ? pointer.elementStructType : nil;
    arguments[index] = {offset, type, nested, pointer.alignment};
    return constant(type);
}

SizeAndAlign list(MTLStructType *type, NSUInteger offset, NSUInteger index, ArgumentsByIndex &arguments, bool &hasWritable) {
    SizeAndAlign whole = {0, 1};
    for (MTLStructMember *member in type.members) {
        const SizeAndAlign one = listValue(member.dataType, offset + member.offset, index + member.argumentIndex, member.structType,
                                           member.arrayType, member.pointerType, member.textureReferenceType, arguments, hasWritable);
        whole.size = std::max(whole.size, member.offset + one.size);
        whole.align = std::max(whole.align, one.align);
    }
    whole.size = alignUp(whole.size, whole.align);
    return whole;
}

}  // namespace

@implementation AdrenoArgumentLayout {
@package
    AdrenoDevice *__unsafe_unretained _device;
    ArgumentsByIndex _arguments;
    NSUInteger _length, _alignment;
    bool _hasWritableResources;
}

- (instancetype)initWithDevice:(AdrenoDevice *)device structType:(MTLStructType *)type alignment:(NSUInteger)alignment {
    if (!(self = [super init])) return nil;
    _device = device;
    _hasWritableResources = false;
    const SizeAndAlign whole = list(type, 0, 0, _arguments, _hasWritableResources);
    _alignment = std::max(whole.align, alignment);
    _length = alignUp(whole.size, _alignment);
    return self;
}

- (id<MTLDevice>)device { return _device; }
- (NSUInteger)encodedLength { return _length; }
- (NSUInteger)alignment { return _alignment; }
- (BOOL)bufferLayoutMatchesFrontEndLayout { return YES; }

- (NSUInteger)constantOffsetAtIndex:(NSUInteger)index {
    auto found = _arguments.find(index);
    return found == _arguments.end() ? NSUIntegerMax : found->second.offset;
}

- (_MTLIndirectArgumentBufferLayout *)bufferLayoutForResourceAtIndex:(NSUInteger)index {
    auto found = _arguments.find(index);
    if (found == _arguments.end() || !found->second.nested) return nil;
    return [[AdrenoArgumentLayout alloc] initWithDevice:_device structType:found->second.nested alignment:found->second.nestedAlignment];
}

- (uint64_t)referenceAtIndex:(NSUInteger)index inIndirectArgumentBuffer:(id<MTLBuffer>)buffer atOffset:(NSUInteger)offset {
    const char *contents = static_cast<const char *>(buffer.contents);
    const NSUInteger at = [self constantOffsetAtIndex:index];
    if (!contents || at == NSUIntegerMax) return 0;
    uint64_t reference;
    memcpy(&reference, contents + offset + at, sizeof reference);
    return reference;
}
- (void *)virtualAddressForBufferAtIndex:(NSUInteger)index inIndirectArgumentBuffer:(id<MTLBuffer>)buffer atOffset:(NSUInteger)offset {
    return reinterpret_cast<void *>([self referenceAtIndex:index inIndirectArgumentBuffer:buffer atOffset:offset]);
}
- (uint64_t)uniqueIdentifierForTextureAtIndex:(NSUInteger)index inIndirectArgumentBuffer:(id<MTLBuffer>)buffer atOffset:(NSUInteger)offset {
    return [self referenceAtIndex:index inIndirectArgumentBuffer:buffer atOffset:offset];
}
- (uint64_t)uniqueIdentifierForSamplerAtIndex:(NSUInteger)index inIndirectArgumentBuffer:(id<MTLBuffer>)buffer atOffset:(NSUInteger)offset {
    return [self referenceAtIndex:index inIndirectArgumentBuffer:buffer atOffset:offset];
}

@end

@implementation AdrenoArgumentEncoder {
    AdrenoDevice *__unsafe_unretained _owner;
    AdrenoArgumentLayout *_arguments;
    AdrenoBuffer *_target;
    char *_contents;
}

- (instancetype)initWithDevice:(AdrenoDevice *)device layout:(AdrenoArgumentLayout *)layout {
    if (!(self = [super initWithLayout:layout device:device])) return nil;
    _owner = device;
    _arguments = layout;
    return self;
}

- (void)refuse:(SEL)method { logRefusal([@"argument encoder: " stringByAppendingString:NSStringFromSelector(method)]); }

- (NSUInteger)encodedLength { return _arguments.encodedLength; }
- (NSUInteger)alignment { return _arguments.alignment; }

- (void)setArgumentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset {
    _target = (AdrenoBuffer *)buffer;
    if (_target) {
        _target->_argumentBuffer = true;
        if (_arguments->_hasWritableResources) _target->_writableArgumentBuffer = true;
    }
    char *contents = static_cast<char *>(buffer.contents);
    _contents = contents ? contents + offset : nullptr;
}
- (void)setArgumentBuffer:(id<MTLBuffer>)buffer startOffset:(NSUInteger)start arrayElement:(NSUInteger)element {
    [self setArgumentBuffer:buffer offset:start + element * self.encodedLength];
}

- (void *)constantDataAtIndex:(NSUInteger)index {
    const NSUInteger offset = [_arguments constantOffsetAtIndex:index];
    return _contents && offset != NSUIntegerMax ? _contents + offset : nullptr;
}

- (void)write:(uint64_t)reference atIndex:(NSUInteger)index __attribute__((objc_direct)) {
    if (void *place = [self constantDataAtIndex:index]) memcpy(place, &reference, sizeof reference);
}
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self write:buffer ? buffer.gpuAddress + offset : 0 atIndex:index];
}
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger[])offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (texture && ((AdrenoTexture *)texture)->_codes)
        logRefusal([NSString stringWithFormat:@"pixel format %lu in an argument buffer", texture.pixelFormat]);
    [self write:texture.gpuResourceID._impl atIndex:index];
}
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained [])textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setTexture:textures[i] atIndex:range.location + i];
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index { [self write:sampler.gpuResourceID._impl atIndex:index]; }
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setAccelerationStructure:(id<MTLAccelerationStructure>)structure atIndex:(NSUInteger)index {
    [self write:structure.gpuResourceID._impl atIndex:index];
}
- (void)setIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)commands atIndex:(NSUInteger)index {
    [self write:commands.gpuResourceID._impl atIndex:index];
}
- (void)setIndirectCommandBuffers:(const id<MTLIndirectCommandBuffer> __unsafe_unretained [])commands withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setIndirectCommandBuffer:commands[i] atIndex:range.location + i];
}
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)table atIndex:(NSUInteger)index { [self write:table.gpuResourceID._impl atIndex:index]; }
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])tables withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setVisibleFunctionTable:tables[i] atIndex:range.location + i];
}
- (void)setIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)table atIndex:(NSUInteger)index {
    [self write:table.gpuResourceID._impl atIndex:index];
}
- (void)setIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __unsafe_unretained [])tables withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setIntersectionFunctionTable:tables[i] atIndex:range.location + i];
}
- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipeline atIndex:(NSUInteger)index {
    [self write:pipeline.gpuResourceID._impl atIndex:index];
}
- (void)setComputePipelineStates:(const id<MTLComputePipelineState> __unsafe_unretained [])pipelines withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setComputePipelineState:pipelines[i] atIndex:range.location + i];
}
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline atIndex:(NSUInteger)index {
    [self write:pipeline.gpuResourceID._impl atIndex:index];
}
- (void)setRenderPipelineStates:(const id<MTLRenderPipelineState> __unsafe_unretained [])pipelines withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setRenderPipelineState:pipelines[i] atIndex:range.location + i];
}

- (id<MTLArgumentEncoder>)newArgumentEncoderForBufferAtIndex:(NSUInteger)index {
    auto *layout = (AdrenoArgumentLayout *)[_arguments bufferLayoutForResourceAtIndex:index];
    return layout ? [[AdrenoArgumentEncoder alloc] initWithDevice:_owner layout:layout] : nil;
}

// Things that commands encoded on the GPU would name.
REFUSED(setDepthStencilState:(id<MTLDepthStencilState>)state atIndex:(NSUInteger)index)
REFUSED(setDepthStencilStates:(const id<MTLDepthStencilState> __unsafe_unretained [])states withRange:(NSRange)range)

@end
