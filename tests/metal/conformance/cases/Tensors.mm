// SPDX-License-Identifier: BSD-2-Clause-Patent
// Arrays with several dimensions, in a buffer of ours or in memory of their own.
#import "../Metal4.h"

namespace {

using Extents = std::vector<NSInteger>;                // the innermost dimension first, as Metal counts them
MTLTensorExtents *extents(const Extents &values) { return [[MTLTensorExtents alloc] initWithRank:values.size() values:values.data()]; }

MTLTensorDescriptor *describe(MTLTensorDataType type, const Extents &dimensions, const Extents &strides = {}) {
    MTLTensorDescriptor *descriptor = [MTLTensorDescriptor new];
    descriptor.dataType = type;
    descriptor.dimensions = extents(dimensions);
    if (!strides.empty()) descriptor.strides = extents(strides);
    descriptor.usage = MTLTensorUsageCompute;
    return descriptor;
}
id<MTLTensor> own(MTLTensorDescriptor *descriptor) {
    if (![device supportsFamily:MTLGPUFamilyMetal4]) refused(@"it is not of the family Metal4");
    NSError *error;
    id<MTLTensor> made = [device newTensorWithDescriptor:descriptor error:&error];
    require(made, @"no tensor: %@", error);
    require(!made.buffer && !made.strides, @"a tensor of its own has a buffer or strides");
    return used(made);
}
id<MTLTensor> within(id<MTLBuffer> buffer, NSUInteger offset, MTLTensorDescriptor *descriptor) {
    if (![device supportsFamily:MTLGPUFamilyMetal4]) refused(@"it is not of the family Metal4");
    NSError *error;
    id<MTLTensor> made = [buffer newTensorWithDescriptor:descriptor offset:offset error:&error];
    require(made, @"no tensor in a buffer: %@", error);
    require(made.buffer == buffer && made.bufferOffset == offset, @"the tensor forgets its buffer");
    return made;
}

template <class T> std::vector<T> counting(size_t count, T first = {}) {
    std::vector<T> values(count);
    for (T &value : values) value = first++;
    return values;
}
template <class T> std::vector<T> elements(id<MTLTensor> tensor, const Extents &origin, const Extents &size) {
    Extents strides;
    size_t count = 1;
    for (const NSInteger extent : size) strides.push_back(NSInteger(count)), count *= size_t(extent);
    std::vector<T> values(count);
    [tensor getBytes:values.data() strides:extents(strides) fromSliceOrigin:extents(origin) sliceDimensions:extents(size)];
    return values;
}

void dispatch(id<MTLComputePipelineState> state, MTLSize threads, id<MTL4ArgumentTable> arguments) {
    run(^(id<MTL4CommandBuffer> commands) {
        id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:state];
        [encoder setArgumentTable:arguments];
        [encoder dispatchThreads:threads threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [encoder endEncoding];
    });
}

}  // namespace

CASE("tensors.bytes") {
    // Two rows and two planes of 3 by 4 by 2, with room after each, to and from bytes with other strides.
    const std::vector<int16_t> before = counting<int16_t>(64, 1000), given = counting<int16_t>(32);
    id<MTLBuffer> memory = usedBuffer(before);
    id<MTLTensor> tensor = within(memory, 8, describe(MTLTensorDataTypeInt16, {3, 4, 2}, {1, 5, 22}));
    expect(tensor.dimensions.rank == 3 && [tensor.dimensions extentAtDimensionIndex:1] == 4 && [tensor.strides extentAtDimensionIndex:2] == 22 &&
           tensor.dataType == MTLTensorDataTypeInt16 && tensor.usage == MTLTensorUsageCompute, @"the tensor is not what was asked for");
    [tensor replaceSliceOrigin:extents({1, 2, 0}) sliceDimensions:extents({2, 2, 2}) withBytes:given.data() strides:extents({1, 3, 8})];
    std::vector<int16_t> after = before;
    for (size_t z = 0; z < 2; z++)
        for (size_t y = 0; y < 2; y++)
            for (size_t x = 0; x < 2; x++) after[4 + (1 + x) + 5 * (2 + y) + 22 * z] = given[x + 3 * y + 8 * z];
    for (size_t i = 0; i < after.size(); i++)
        expect(contents<int16_t>(memory)[i] == after[i], @"element %zu of the buffer is %d, not %d", i, contents<int16_t>(memory)[i], after[i]);
    const std::vector<int16_t> all = elements<int16_t>(tensor, {0, 0, 0}, {3, 4, 2});
    for (size_t i = 0; i < all.size(); i++) {
        const int16_t expected = after[4 + i % 3 + 5 * (i / 3 % 4) + 22 * (i / 12)];
        expect(all[i] == expected, @"element %zu is %d, not %d", i, all[i], expected);
    }
}

CASE("tensors.types") {
    // Every type, and from macOS 27 on two integers to a byte.
    const bool newest = [NSProcessInfo.processInfo isOperatingSystemAtLeastVersion:{27, 0, 0}];
    const struct {
        NSInteger type;
        size_t bits;
    } types[] = {{MTLTensorDataTypeFloat32, 32}, {MTLTensorDataTypeFloat16, 16}, {MTLTensorDataTypeBFloat16, 16}, {MTLTensorDataTypeInt8, 8},
                 {MTLTensorDataTypeUInt8, 8}, {MTLTensorDataTypeInt16, 16}, {MTLTensorDataTypeUInt16, 16}, {MTLTensorDataTypeInt32, 32},
                 {MTLTensorDataTypeUInt32, 32}, {143, 4}, {144, 4}};
    for (const auto &[type, bits] : types) {
        if (bits == 4 && !newest) continue;
        const NSInteger across = bits < 8 ? 32 : 6;        // which Metal wants of such types
        id<MTLTensor> tensor = own(describe(MTLTensorDataType(type), {across, 5}));
        const std::vector<uint8_t> given = counting<uint8_t>(size_t(across) * 5 * bits / 8, 3);
        std::vector<uint8_t> got(given.size());
        [tensor replaceSliceOrigin:extents({0, 0}) sliceDimensions:extents({across, 5}) withBytes:given.data() strides:extents({1, across})];
        [tensor getBytes:got.data() strides:extents({1, across}) fromSliceOrigin:extents({0, 0}) sliceDimensions:extents({across, 5})];
        expect(got == given, @"elements of type %ld come back as others", type);
    }
}

CASE("tensors.shader") {
    // One in a buffer read, one of its own written, both bound by their resource IDs, and one that is not there.
    id<MTLComputePipelineState> state = made(named(library(@R"metal(
#include <metal_tensor>
kernel void run(tensor<device const float, dextents<int, 2>, tensor_handle> from [[buffer(0)]],
                tensor<device float, dextents<int, 2>, tensor_handle> to [[buffer(1)]],
                tensor<device float, dextents<int, 2>, tensor_handle> none [[buffer(2)]],
                device uint *shape [[buffer(3)]], uint2 at [[thread_position_in_grid]]) {
    if (at.x + at.y == 0) {
        shape[0] = from.get_extent(0);
        shape[1] = from.get_extent(1);
        shape[2] = from.get_stride(0);
        shape[3] = from.get_stride(1);
        shape[4] = is_null_tensor(from);
        shape[5] = is_null_tensor(none);
    }
    to[at.x, at.y] = from[at.x, at.y] * 2;
}
)metal"), @"run"));
    id<MTLBuffer> memory = usedBuffer(counting<float>(64)), shape = used(buffer(6 * sizeof(uint32_t)));
    id<MTLTensor> from = within(memory, 12, describe(MTLTensorDataTypeFloat32, {5, 6}, {1, 9})), to = own(describe(MTLTensorDataTypeFloat32, {5, 6}));
    id<MTL4ArgumentTable> arguments = table(4);
    [arguments setResource:from.gpuResourceID atBufferIndex:0];
    [arguments setResource:to.gpuResourceID atBufferIndex:1];
    [arguments setAddress:shape.gpuAddress atIndex:3];
    dispatch(state, MTLSizeMake(5, 6, 1), arguments);
    const uint32_t expected[] = {5, 6, 1, 9, 0, 1}, *seen = contents<uint32_t>(shape);
    for (size_t i = 0; i < 6; i++) expect(seen[i] == expected[i], @"answer %zu is %u, not %u", i, seen[i], expected[i]);
    const std::vector<float> written = elements<float>(to, {0, 0}, {5, 6});
    for (size_t i = 0; i < written.size(); i++)
        expect(written[i] == float(2 * (3 + i % 5 + 9 * (i / 5))), @"element %zu is %g", i, written[i]);
}

CASE("tensors.sliced") {
    // By resource IDs in memory; every thread writes at the start of a part of its own.
    id<MTLComputePipelineState> state = made(named(library(@R"metal(
#include <metal_tensor>
struct Both {
    tensor<device const half, dextents<int, 3>, tensor_handle> from;
    tensor<device half, dextents<int, 3>, tensor_handle> to;
};
kernel void run(constant Both &both [[buffer(0)]], uint3 at [[thread_position_in_grid]]) {
    auto to = both.to.slice(int(at.x), int(at.y), 0);
    auto from = both.from.slice(1, 0, int(at.z));
    to[0, 0, int(at.z)] = from[int(at.x), int(at.y), 0] + half(to.get_extent(0));
}
)metal"), @"run"));
    std::vector<__fp16> values(200);
    for (size_t i = 0; i < values.size(); i++) values[i] = __fp16(i);
    id<MTLTensor> from = within(usedBuffer(values), 0, describe(MTLTensorDataTypeFloat16, {5, 4, 3}, {1, 7, 30}));
    id<MTLTensor> to = own(describe(MTLTensorDataTypeFloat16, {4, 4, 3}));
    id<MTLBuffer> both = usedBuffer(std::vector<uint64_t>{from.gpuResourceID._impl, to.gpuResourceID._impl});
    id<MTL4ArgumentTable> arguments = table(1);
    [arguments setAddress:both.gpuAddress atIndex:0];
    dispatch(state, MTLSizeMake(4, 4, 3), arguments);
    const std::vector<__fp16> written = elements<__fp16>(to, {0, 0, 0}, {4, 4, 3});
    for (size_t i = 0; i < written.size(); i++) {
        const size_t x = i % 4, y = i / 4 % 4, z = i / 16;
        const float expected = float(1 + x + 7 * y + 30 * z + (4 - x));
        expect(float(written[i]) == expected, @"element (%zu, %zu, %zu) is %g, not %g", x, y, z, double(written[i]), expected);
    }
}

// The function describes plain memory itself, and has to know how far apart elements of the type are.
template <class T> static void expectOfAPointer(NSString *type) {
    NSString *source = @R"metal(
#include <metal_tensor>
kernel void run(device ELEMENT *values [[buffer(0)]], constant int &row [[buffer(1)]], uint2 at [[thread_position_in_grid]]) {
    tensor<device ELEMENT, dextents<int, 2>, tensor_inline> all(values, dextents<int, 2>(6, 5), array<int, 2>{1, row});
    all[at.x, at.y] += ELEMENT(all.get_extent(1) * 10);
}
)metal";
    source = [source stringByReplacingOccurrencesOfString:@"ELEMENT" withString:type];
    id<MTLComputePipelineState> state = made(named(library(source), @"run"));
    id<MTLBuffer> values = usedBuffer(counting<T>(64)), row = usedBuffer(std::vector<int32_t>{11});
    id<MTL4ArgumentTable> arguments = table(2);
    [arguments setAddress:values.gpuAddress atIndex:0];
    [arguments setAddress:row.gpuAddress atIndex:1];
    dispatch(state, MTLSizeMake(6, 5, 1), arguments);
    for (int i = 0; i < 64; i++) {
        const int expected = i + (i % 11 < 6 && i / 11 < 5 ? 50 : 0), seen = int(contents<T>(values)[i]);
        if (seen != expected) return mismatch(@"%@ %d is %d, not %d", type, i, seen, expected);
    }
}
CASE("tensors.of-a-pointer") {
    expectOfAPointer<int32_t>(@"int");
    expectOfAPointer<uint32_t>(@"uint");
    expectOfAPointer<int16_t>(@"short");
    expectOfAPointer<uint16_t>(@"ushort");
    expectOfAPointer<int8_t>(@"char");
    expectOfAPointer<uint8_t>(@"uchar");
    expectOfAPointer<float>(@"float");
    expectOfAPointer<__fp16>(@"half");
}

CASE("tensors.copied") {
    // By both kinds of encoder: a part into a part of another shape, whose elements come in the same order.
    for (const bool newer : {true, false}) {
        id<MTLBuffer> memory = usedBuffer(counting<uint32_t>(200, 1));
        id<MTLTensor> from = within(memory, 16, describe(MTLTensorDataTypeUInt32, {7, 5, 3}, {1, 8, 48})), to = own(describe(MTLTensorDataTypeUInt32, {9, 6}));
        const std::vector<uint32_t> nothing(54);
        [to replaceSliceOrigin:extents({0, 0}) sliceDimensions:extents({9, 6}) withBytes:nothing.data() strides:extents({1, 9})];
        const auto copy = [&](auto encoder) {
            [encoder copyFromTensor:from sourceOrigin:extents({1, 2, 1}) sourceDimensions:extents({6, 2, 2})
                           toTensor:to destinationOrigin:extents({1, 2}) destinationDimensions:extents({8, 3})];
        };
        if (newer) {
            run(^(id<MTL4CommandBuffer> commands) {
                id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
                copy(encoder);
                [encoder endEncoding];
            });
        } else {
            blit(^(id<MTLBlitCommandEncoder> encoder) { copy(encoder); });
        }
        const std::vector<uint32_t> written = elements<uint32_t>(to, {0, 0}, {9, 6});
        for (size_t i = 0; i < written.size(); i++) {
            const size_t x = i % 9, y = i / 9, n = (x - 1) + 8 * (y - 2);
            const uint32_t expected = x && y >= 2 && y < 5 ? uint32_t(1 + 4 + (1 + n % 6) + 8 * (2 + n / 6 % 2) + 48 * (1 + n / 12)) : 0;
            expect(written[i] == expected, @"%s: element (%zu, %zu) is %u, not %u", newer ? "Metal 4" : "Metal 3", x, y, written[i], expected);
        }
    }
}

CASE("tensors.refused") {
    // One that reaches past the end of its buffer.
    if (![device supportsFamily:MTLGPUFamilyMetal4]) refused(@"it is not of the family Metal4");
    NSError *error;
    id<MTLTensor> made = [buffer(256) newTensorWithDescriptor:describe(MTLTensorDataTypeFloat32, {8, 2}, {1, 60}) offset:0 error:&error];
    expect(!made && error, @"rows of 8 elements that lie 60 apart fit into 64");
}
