// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "FunctionTables.h"

@implementation AdrenoFunctionHandle

- (instancetype)initWithFunction:(id<MTLFunction>)function origin:(uint64_t)origin device:(AdrenoDevice *)device {
    if (!(self = [super initWithFunctionType:function.functionType name:function.name device:device])) return nil;
    _handle = shader::functionHandle(function.name.UTF8String);
    _origin = function.options & MTLFunctionOptionPipelineIndependent ? 0 : origin;
    return self;
}

- (MTLResourceID)gpuResourceID { return {_handle}; }
- (NSUInteger)resourceIndex { return _handle; }

@end

@implementation AdrenoFunctionTable {
    uint64_t _origin;
}

- (instancetype)initWithDevice:(AdrenoDevice *)device count:(NSUInteger)count origin:(uint64_t)origin {
    const NSUInteger bytes = sizeof(shader::FunctionTable) + count * sizeof(uint64_t);
    if (!(self = [super initWithDevice:device length:bytes options:MTLResourceStorageModeShared])) return nil;
    _origin = origin;
    memset(self.contents, 0, bytes);
    self.table->count = count;
    return self;
}

- (shader::FunctionTable *)table __attribute__((objc_direct)) { return static_cast<shader::FunctionTable *>(self.contents); }

- (MTLResourceID)gpuResourceID { return {_address}; }
- (uint64_t)gpuHandle { return _address; }

// ---- functions

- (void)setValue:(uint64_t)value atIndex:(NSUInteger)index {
    shader::FunctionTable *table = self.table;
    if (index >= table->count) return logRefusal([NSString stringWithFormat:@"function %lu of a table of %llu", index, table->count]);
    reinterpret_cast<uint64_t *>(table + 1)[index] = value;
}
- (void)setValue:(uint64_t)value withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setValue:value atIndex:range.location + i];
}
- (void)setFunction:(id<MTLFunctionHandle>)function atIndex:(NSUInteger)index {
    auto *handle = (AdrenoFunctionHandle *)function;
    const bool fits = !handle || !handle->_origin || !_origin || handle->_origin == _origin;
    if (!fits) logRefusal([NSString stringWithFormat:@"function %@ of one pipeline or stage in a table of another", handle.name]);
    [self setValue:handle && fits ? handle->_handle : 0 atIndex:index];
}
- (void)setFunctions:(const id<MTLFunctionHandle> __unsafe_unretained [])functions withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setFunction:functions[i] atIndex:range.location + i];
}

- (void)setOpaqueTriangleIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)signature atIndex:(NSUInteger)index {
    [self setValue:shader::opaqueTriangle atIndex:index];
}
- (void)setOpaqueTriangleIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)signature withRange:(NSRange)range {
    [self setValue:shader::opaqueTriangle withRange:range];
}
- (void)setOpaqueCurveIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)signature atIndex:(NSUInteger)index {
    [self setValue:shader::opaqueCurve atIndex:index];
}
- (void)setOpaqueCurveIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)signature withRange:(NSRange)range {
    [self setValue:shader::opaqueCurve withRange:range];
}

// ---- buffers

- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= std::size(_reached)) return logRefusal([NSString stringWithFormat:@"buffer %lu of a table of functions", index]);
    AdrenoBuffer *reached = (AdrenoBuffer *)buffer;
    _reached[index] = reached;
    self.table->buffers[index] = reached ? reached->_address + offset : 0;
}
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger[])offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)table atBufferIndex:(NSUInteger)index {
    [self setBuffer:(AdrenoFunctionTable *)table offset:0 atIndex:index];
}
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])tables withBufferRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setVisibleFunctionTable:tables[i] atBufferIndex:range.location + i];
}
- (uint64_t)bufferAddressAtIndex:(NSUInteger)index { return index < std::size(_reached) ? self.table->buffers[index] : 0; }

@end
