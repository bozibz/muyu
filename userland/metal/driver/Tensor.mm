// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Tensor.h"
#import "Transfers.h"

#include <algorithm>
#include <mutex>
#include <vector>

namespace {

// Newer than the SDK.
constexpr MTLTensorDataType typeInt4 = MTLTensorDataType(143), typeUInt4 = MTLTensorDataType(144);

// Of an element; zero for a type that is not supported.
NSUInteger bitsOf(MTLTensorDataType type) {
    switch (type) {
    case MTLTensorDataTypeFloat32: case MTLTensorDataTypeInt32: case MTLTensorDataTypeUInt32: return 32;
    case MTLTensorDataTypeFloat16: case MTLTensorDataTypeBFloat16: case MTLTensorDataTypeInt16: case MTLTensorDataTypeUInt16: return 16;
    case MTLTensorDataTypeInt8: case MTLTensorDataTypeUInt8: return 8;
    case typeInt4: case typeUInt4: return 4;
    default: return 0;
    }
}

NSUInteger at(MTLTensorExtents *extents, NSUInteger dimension) { return NSUInteger([extents extentAtDimensionIndex:dimension]); }

// The bytes of a part of a tensor in the order of its elements: runs of them, and a loop for each dimension that a run does not span.
class Runs {
public:
    Runs(NSUInteger bits, MTLTensorExtents *size, MTLTensorExtents *strides, MTLTensorExtents *_Nullable origin, NSUInteger start) : _run(bits) {
        NSUInteger first = 0;
        for (NSUInteger d = 0; d < size.rank; d++) {
            const NSUInteger count = at(size, d), step = at(strides, d) * bits;
            if (origin) first += at(origin, d) * step;
            if (_loops.empty() && step == _run) _run *= count;
            else if (count != 1) _loops.push_back({count, step});
        }
        _whole = first % 8 == 0 && _run % 8 == 0 && std::ranges::none_of(_loops, [](const Loop &loop) { return loop.step % 8; });
        _start = start + first / 8;
        _run /= 8;
        bytes = _run;
        for (Loop &loop : _loops) bytes *= loop.count, loop.step /= 8;
    }

    // Whether TO has as much room, and neither cuts through a byte.
    bool fit(const Runs &to) const { return _whole && to._whole && bytes && bytes == to.bytes; }

    template <typename Copy>                           // (first byte here, first byte there, how many)
    void copyTo(const Runs &to, Copy copy) const {
        for (NSUInteger done = 0; done < bytes;) {
            const NSUInteger count = std::min(_run - done % _run, to._run - done % to._run);
            copy(place(done), to.place(done), count);
            done += count;
        }
    }

private:
    struct Loop {
        NSUInteger count, step;
    };
    NSUInteger place(NSUInteger n) const {
        NSUInteger offset = _start + n % _run;
        n /= _run;
        for (const Loop &loop : _loops) offset += n % loop.count * loop.step, n /= loop.count;
        return offset;
    }

    NSUInteger bytes, _start, _run;
    bool _whole;                                       // bytes
    std::vector<Loop> _loops;
};

// Dimension one of what the driver lays out begins at 64 bytes, or at 128 where elements share bytes, as machine learning asks.
MTLTensorExtents *stridesOf(MTLTensorExtents *dimensions, NSUInteger bits) {
    NSInteger strides[MTL_TENSOR_MAX_RANK];
    const NSUInteger aligned = (bits < 8 ? 128 : 64) * 8 / bits;
    NSUInteger next = 1;
    for (NSUInteger d = 0; d < dimensions.rank; d++) {
        if (d == 1) next = (next + aligned - 1) / aligned * aligned;
        strides[d] = NSInteger(next);
        next *= at(dimensions, d);
    }
    return [[MTLTensorExtents alloc] initWithRank:dimensions.rank values:strides];
}

NSUInteger bytesOf(MTLTensorExtents *dimensions, MTLTensorExtents *strides, NSUInteger bits) {
    NSUInteger last = 0;
    for (NSUInteger d = 0; d < dimensions.rank; d++) last += (at(dimensions, d) - 1) * at(strides, d);
    return ((last + 1) * bits + 7) / 8;
}

// By the address of its record: a machine learning encoder looks for what an argument table names.
std::mutex lock;
NSMapTable<NSNumber *, AdrenoTensor *> *tensors() {
    static NSMapTable *const all = [NSMapTable strongToWeakObjectsMapTable];
    return all;
}

id refuse(NSError **error, NSString *reason, MTLTensorError code = MTLTensorErrorInvalidDescriptor) {
    logRefusal(reason);
    if (error) *error = [NSError errorWithDomain:MTLTensorDomain code:code userInfo:@{NSLocalizedDescriptionKey: reason}];
    return nil;
}

}  // namespace

@implementation AdrenoTensor {
@public
    AdrenoBuffer *_elements, *_record;                 // that is a shader::Tensor
    bool _isView;                                      // _elements is the application's
    NSUInteger _offset, _bits;
    MTLTensorDescriptor *_descriptor;
    MTLTensorExtents *_strides;
}

- (instancetype)initWithDevice:(AdrenoDevice *)device
                    descriptor:(MTLTensorDescriptor *)descriptor
                        buffer:(AdrenoBuffer *)buffer
                        offset:(NSUInteger)offset
                         error:(NSError **)error {
    if (!(buffer ? [descriptor validateWithBuffer:buffer offset:offset error:error] : [descriptor validateWithDevice:device error:error])) return nil;
    MTLTensorExtents *const dimensions = descriptor.dimensions;
    const NSUInteger bits = bitsOf(descriptor.dataType);
    if (!bits) return refuse(error, [NSString stringWithFormat:@"tensors of data type %ld are not supported", descriptor.dataType]);
    if (descriptor.auxiliaryPlanes && !descriptor.auxiliaryPlanes.isEmpty) return refuse(error, @"tensors with a plane of scales are not supported");
    MTLTensorExtents *const strides = buffer ? descriptor.strides : stridesOf(dimensions, bits);
    const NSUInteger bytes = bytesOf(dimensions, strides, bits);
    if (buffer && (offset > buffer.length || bytes > buffer.length - offset)) return refuse(error, @"the tensor reaches past the end of its buffer");
    for (NSUInteger d = 0; d < dimensions.rank; d++)
        if (std::max(at(dimensions, d), at(strides, d) * std::max<NSUInteger>(bits / 8, 1)) > UINT32_MAX)
            return refuse(error, @"tensors of more than 4294967295 elements in a dimension are not supported");
    if (!buffer) buffer = [[AdrenoBuffer alloc] initWithDevice:device length:bytes options:descriptor.resourceOptions];
    AdrenoBuffer *record = [[AdrenoBuffer alloc] initWithDevice:device length:sizeof(shader::Tensor) options:MTLResourceHazardTrackingModeUntracked];
    if (!buffer || !record) return refuse(error, @"no memory for a tensor", MTLTensorErrorInternalError);
    if (!(self = [super initWithDevice:device memory:buffer->_memory options:buffer->_options])) return nil;
    _elements = buffer;
    _record = record;
    _isView = descriptor.strides != nil;
    _offset = offset;
    _bits = bits;
    _descriptor = [descriptor copy];
    _strides = strides;

    shader::Tensor layout = {.address = buffer->_address + offset, .groupBytes = uint32_t(std::max<NSUInteger>(bits / 8, 1)),
                             .groupLog2 = bits < 8 ? 1u : 0u};
    for (NSUInteger d = 0; d < dimensions.rank; d++) {
        layout.extent[d] = uint32_t(at(dimensions, d));
        layout.stride[d] = uint32_t(at(strides, d));
        layout.pitch[d] = uint32_t(at(strides, d) * bits / 8);
    }
    memcpy(record.contents, &layout, sizeof layout);
    std::lock_guard held(lock);
    [tensors() setObject:self forKey:@(record->_address)];
    return self;
}
- (void)dealloc {
    if (!_record) return;
    std::lock_guard held(lock);
    [tensors() removeObjectForKey:@(_record->_address)];
}

- (MTLResourceID)gpuResourceID { return {_record->_address}; }
- (NSUInteger)resourceIndex { return 0; }
- (id<MTLBuffer>)buffer { return _isView ? _elements : nil; }
- (id<MTLBuffer>)internalMTLBuffer { return _isView ? nil : _elements; }
- (NSUInteger)bufferOffset { return _offset; }
- (NSUInteger)offset { return _offset; }
- (MTLTensorExtents *)strides { return _isView ? _strides : nil; }
- (MTLTensorExtents *)dimensions { return _descriptor.dimensions; }
- (MTLTensorDataType)dataType { return _descriptor.dataType; }
- (MTLTensorUsage)usage { return _descriptor.usage; }
- (NSArray *)auxiliaryPlanes { return @[]; }
- (id<MTLTensor>)parentTensor { return nil; }
- (void)setShaderValidationDataBufferIndex:(NSUInteger)index {}
- (void)setShaderValidationScalesBufferIndex:(NSUInteger)index {}

// ---- the CPU's

- (std::optional<Runs>)runsOf:(MTLTensorSlice)slice __attribute__((objc_direct)) {
    MTLTensorExtents *const origin = slice.origin, *const size = slice.dimensions, *const all = _descriptor.dimensions;
    bool inside = origin.rank == all.rank && size.rank == all.rank;
    for (NSUInteger d = 0; inside && d < all.rank; d++) inside = at(size, d) <= at(all, d) && at(origin, d) <= at(all, d) - at(size, d);
    return inside ? std::optional(Runs(_bits, size, _strides, origin, _offset)) : std::nullopt;
}

- (void)move:(MTLTensorSlice)slice bytes:(char *)bytes strides:(MTLTensorExtents *)strides in:(bool)in __attribute__((objc_direct)) {
    const auto here = [self runsOf:slice];
    char *const contents = static_cast<char *>(_elements.contents);
    if (!here || strides.rank != slice.dimensions.rank || !contents) return logRefusal(@"a slice of a tensor that the CPU cannot reach");
    const Runs there(_bits, slice.dimensions, strides, nil, 0);
    if (!here->fit(there)) return logRefusal(@"a slice of a tensor that begins or ends inside of a byte");
    here->copyTo(there, [=](NSUInteger mine, NSUInteger other, NSUInteger count) {
        if (in) memcpy(contents + mine, bytes + other, count);
        else memcpy(bytes + other, contents + mine, count);
    });
}

- (void)replaceSlice:(MTLTensorSlice)slice withBytes:(const void *)bytes strides:(MTLTensorExtents *)strides {
    [self move:slice bytes:static_cast<char *>(const_cast<void *>(bytes)) strides:strides in:true];
}
- (void)replaceSliceOrigin:(MTLTensorExtents *)origin sliceDimensions:(MTLTensorExtents *)size withBytes:(const void *)bytes
                   strides:(MTLTensorExtents *)strides {
    [self replaceSlice:{origin, size} withBytes:bytes strides:strides];
}
- (void)replaceSliceOrigin:(MTLTensorExtents *)origin sliceDimensions:(MTLTensorExtents *)size plane:(NSInteger)plane
                 withBytes:(const void *)bytes strides:(MTLTensorExtents *)strides {
    if (plane) return logRefusal(@"a plane that the tensor does not have");
    [self replaceSlice:{origin, size} withBytes:bytes strides:strides];
}
- (void)getBytes:(void *)bytes strides:(MTLTensorExtents *)strides fromSlice:(MTLTensorSlice)slice {
    [self move:slice bytes:static_cast<char *>(bytes) strides:strides in:false];
}
- (void)getBytes:(void *)bytes strides:(MTLTensorExtents *)strides fromSliceOrigin:(MTLTensorExtents *)origin
    sliceDimensions:(MTLTensorExtents *)size {
    [self getBytes:bytes strides:strides fromSlice:{origin, size}];
}
- (void)getBytes:(void *)bytes strides:(MTLTensorExtents *)strides fromSliceOrigin:(MTLTensorExtents *)origin
    sliceDimensions:(MTLTensorExtents *)size plane:(NSInteger)plane {
    if (plane) return logRefusal(@"a plane that the tensor does not have");
    [self getBytes:bytes strides:strides fromSlice:{origin, size}];
}

- (BOOL)isTensorViewableWithReshapedDescriptor:(MTLTensorDescriptor *)descriptor { return NO; }
- (id<MTLTensor>)newTensorViewWithReshapedDescriptor:(MTLTensorDescriptor *)descriptor error:(NSError **)error {
    return refuse(error, @"views of tensors are not supported");
}
- (id<MTLTensor>)newTensorViewWithSlice:(MTLTensorSlice)slice error:(NSError **)error {
    return refuse(error, @"views of tensors are not supported");
}

@end

@implementation AdrenoDevice (Tensors)
- (id<MTLTensor>)mtlTensorFromGpuResourceID:(MTLResourceID)name {
    std::lock_guard held(lock);
    return [tensors() objectForKey:@(name._impl)];
}
- (MTLSizeAndAlign)tensorSizeAndAlignWithDescriptor:(MTLTensorDescriptor *)descriptor {
    const NSUInteger bits = bitsOf(descriptor.dataType);
    if (!bits) return {};
    MTLTensorExtents *const dimensions = descriptor.dimensions;
    return {bytesOf(dimensions, descriptor.strides ?: stridesOf(dimensions, bits), bits), bits < 8 ? 128 : bits / 8};
}
- (id<MTLTensor>)newTensorWithDescriptor:(MTLTensorDescriptor *)descriptor error:(NSError **)error {
    return [[AdrenoTensor alloc] initWithDevice:self descriptor:descriptor buffer:nil offset:0 error:error];
}
- (id<MTLTensor>)newTensorWithDescriptor:(MTLTensorDescriptor *)descriptor attachments:(id)attachments error:(NSError **)error {
    return refuse(error, @"tensors with several planes are not supported");
}
@end

bool copyTensor(Transfers &transfers, id<MTLTensor> source, MTLTensorSlice from, id<MTLTensor> destination, MTLTensorSlice to) {
    AdrenoTensor *const read = (AdrenoTensor *)source, *const written = (AdrenoTensor *)destination;
    const auto given = [read runsOf:from], taken = [written runsOf:to];
    if (read->_bits != written->_bits || !given || !taken || !given->fit(*taken)) return false;
    std::vector<VkBufferCopy> regions;
    given->copyTo(*taken, [&](NSUInteger here, NSUInteger there, NSUInteger count) { regions.push_back({here, there, count}); });
    transfers.copy(read->_elements, written->_elements, regions);
    return true;
}
