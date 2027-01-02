// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "ArgumentTable.h"

@implementation AdrenoArgumentTable {
    AdrenoDevice *__unsafe_unretained _device;
    NSMutableDictionary<NSNumber *, AdrenoTexture *> *_special;         // that are bound
    NSUInteger _bufferCount;
}

- (instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTL4ArgumentTableDescriptor *)descriptor {
    if (!(self = [super initWithDescriptor:descriptor device:device])) return nil;
    _device = device;
    _bufferCount = descriptor.maxBufferBindCount;
    return self;
}

- (void)setAddress:(MTLGPUAddress)address atIndex:(NSUInteger)index { [self setAddress:address attributeStride:0 atIndex:index]; }
- (void)setAddress:(MTLGPUAddress)address attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    _arguments.setAddress(address, UINT32_MAX, index, stride);
}
- (void)setTexture:(MTLResourceID)texture atIndex:(NSUInteger)index {
    AdrenoTexture *special = [_device specialTextureAt:texture];
    if (special && !_special) _special = [NSMutableDictionary dictionary];
    if (_special) _special[@(index)] = special;
    if (special) _arguments.setTexture(special, index);
    else _arguments.setTextureID(texture, index);
}
- (void)setSamplerState:(MTLResourceID)sampler atIndex:(NSUInteger)index { _arguments.setSampler(uint32_t(sampler._impl), index); }
// The ID of what is bound as a buffer is its address.
- (void)setResource:(MTLResourceID)resource atBufferIndex:(NSUInteger)index { [self setAddress:resource._impl atIndex:index]; }

// A machine learning encoder's questions.
- (NSUInteger)bufferBindingCount { return _bufferCount; }
- (void)getBufferBindings:(MTLResourceID *)bindings bindingCount:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; i++) bindings[i] = {i < _bufferCount ? _arguments.buffer(unsigned(i)).address() : 0};
}

@end
