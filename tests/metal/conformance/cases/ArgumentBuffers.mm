// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../Gpu.h"

namespace {

id<MTLTexture> solid(float value) {
    id<MTLTexture> image = target(2, 2, MTLPixelFormatR32Float);
    render(passTo(image, MTLClearColorMake(value, 0, 0, 0)), ^(id<MTLRenderCommandEncoder>) {});
    return image;
}

id<MTLSamplerState> argumentSampler(MTLSamplerAddressMode mode) {
    MTLSamplerDescriptor *descriptor = [MTLSamplerDescriptor new];
    descriptor.supportArgumentBuffers = YES;
    descriptor.sAddressMode = descriptor.tAddressMode = mode;
    return [device newSamplerStateWithDescriptor:descriptor];
}

}  // namespace

CASE("arguments.pointers") {
    // A structure the CPU fills with GPU addresses, pointing at others that point further.
    id<MTLComputePipelineState> state = kernel(@R"metal(
struct Leaf { uint value; device uint *sink; };
struct Branch { constant Leaf *leaves; uint count; };
struct Root { constant Branch *branches; uint count; uint added; };
kernel void run(constant Root &root [[buffer(5)]], uint at [[thread_position_in_grid]]) {
    constant Branch &branch = root.branches[at % root.count];
    constant Leaf &leaf = branch.leaves[at % branch.count];
    leaf.sink[at] = leaf.value + root.added;
}
)metal");
    struct Leaf {
        uint32_t value;
        uint64_t sink;
    };
    struct Branch {
        uint64_t leaves;
        uint32_t count;
    };
    struct Root {
        uint64_t branches;
        uint32_t count, added;
    };
    constexpr uint32_t threads = 60;
    id<MTLBuffer> even = buffer(threads * 4), odd = buffer(threads * 4);
    id<MTLBuffer> leaves = buffer(std::vector<Leaf>{{100, even.gpuAddress}, {200, odd.gpuAddress}, {300, even.gpuAddress},
                                                    {400, odd.gpuAddress}, {500, even.gpuAddress}});
    id<MTLBuffer> branches = buffer(std::vector<Branch>{{leaves.gpuAddress, 2}, {leaves.gpuAddress + 2 * sizeof(Leaf), 3}});
    id<MTLBuffer> root = buffer(std::vector<Root>{{branches.gpuAddress, 2, 7}});
    dispatch(state, MTLSizeMake(threads, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setBuffer:root offset:0 atIndex:5];
        id<MTLResource> read[] = {leaves, branches}, written[] = {even, odd};
        [encoder useResources:read count:2 usage:MTLResourceUsageRead];
        [encoder useResources:written count:2 usage:MTLResourceUsageWrite];
    });
    for (uint32_t i = 0; i < threads; i++) {
        uint32_t leaf = i % 2 ? 2 + i % 3 : i % 2, want = (leaf + 1) * 100 + 7;
        uint32_t inEven = contents<uint32_t>(even)[i], inOdd = contents<uint32_t>(odd)[i];
        require(leaf % 2 ? inOdd == want && !inEven : inEven == want && !inOdd, @"thread %u wrote %u and %u, not %u to the %s sink", i, inEven,
                inOdd, want, leaf % 2 ? "second" : "first");
    }
}

CASE("arguments.textures-and-samplers") {
    // Resource IDs written by the CPU, chosen by each thread, also for textures written to.
    if (device.argumentBuffersSupport != MTLArgumentBuffersTier2) refused(@"argumentBuffersSupport is not tier 2");
    id<MTLComputePipelineState> state = kernel(@R"metal(
struct Table {
    array<texture2d<float>, 40> images;
    array<sampler, 2> samplers;
    texture2d<float, access::write> out;
    float scale;
};
kernel void run(constant Table &table [[buffer(0)]], uint at [[thread_position_in_grid]]) {
    float value = table.images[at % 40].sample(table.samplers[at & 1], float2(at & 2 ? 1.5 : 0.5), level(0)).x;
    table.out.write(float4(value * table.scale), uint2(at % 16, at / 16));
}
)metal");
    struct Table {
        MTLResourceID images[40], samplers[2], out;
        float scale;
    };
    NSMutableArray<id<MTLTexture>> *images = [NSMutableArray array];
    id<MTLBuffer> table = buffer(sizeof(Table));
    Table *entries = contents<Table>(table);
    for (NSUInteger i = 0; i < 40; i++) {
        [images addObject:solid(float(i + 1))];
        entries->images[i] = images[i].gpuResourceID;
    }
    // Neither the memory nor the encoder keeps a sampler alive.
    NS_VALID_UNTIL_END_OF_SCOPE id<MTLSamplerState> edge = argumentSampler(MTLSamplerAddressModeClampToEdge);
    NS_VALID_UNTIL_END_OF_SCOPE id<MTLSamplerState> zero = argumentSampler(MTLSamplerAddressModeClampToZero);
    entries->samplers[0] = edge.gpuResourceID;
    entries->samplers[1] = zero.gpuResourceID;
    id<MTLTexture> out = texture(textureDescriptor(MTLPixelFormatRGBA32Float, 16, 16, anyUse));
    entries->out = out.gpuResourceID;
    entries->scale = 0.5;
    dispatch(state, MTLSizeMake(256, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setBuffer:table offset:0 atIndex:0];
        for (id<MTLTexture> image in images) [encoder useResource:image usage:MTLResourceUsageRead];
        [encoder useResource:out usage:MTLResourceUsageWrite];
    });
    expectPixels(out, @"looked up", ^Color(int x, int y) {
        int at = y * 16 + x;                               // outside the image an odd thread's sampler gives zero
        float value = at & 1 && at & 2 ? 0 : float(at % 40 + 1) / 2;
        return {value, value, value, value};
    });
}

CASE("arguments.encoder") {
    // The encoder made from a function lays its arguments out as that function reads them.
    NSString *source = @R"metal(
struct Arguments {
    float added [[id(0)]];
    constant float &scale [[id(1)]];
    device float *out [[id(3)]];
    array<texture2d<float>, 4> images [[id(10)]];
    sampler how [[id(20)]];
};
kernel void run(constant Arguments &given [[buffer(2)]], uint at [[thread_position_in_grid]]) {
    given.out[at] = given.images[at % 4].sample(given.how, float2(0.5), level(0)).x * given.scale + given.added;
}
struct Out { float4 position [[position]]; };
vertex Out v(uint id [[vertex_id]]) { return {cover(id)}; }
fragment float4 f(Out in [[stage_in]], constant Arguments &given [[buffer(4)]]) {
    return given.images[uint(in.position.x) % 4].read(uint2(0)).x * given.scale + given.added;
}
)metal";
    id<MTLLibrary> functions = library(source);
    id<MTLArgumentEncoder> arguments = [function(functions, @"run") newArgumentEncoderWithBufferIndex:2];
    require(arguments, @"no argument encoder");
    id<MTLBuffer> table = buffer(arguments.encodedLength * 2), out = buffer(64 * 4), scale = buffer(std::vector<float>{0, 0, 3});
    NSArray<id<MTLTexture>> *images = @[solid(1), solid(2), solid(3), solid(4)];
    [arguments setArgumentBuffer:table startOffset:0 arrayElement:1];
    [arguments setBuffer:out offset:16 atIndex:3];
    for (NSUInteger i = 0; i < 4; i++) [arguments setTexture:images[i] atIndex:10 + i];
    NS_VALID_UNTIL_END_OF_SCOPE id<MTLSamplerState> how = argumentSampler(MTLSamplerAddressModeClampToEdge);
    [arguments setSamplerState:how atIndex:20];
    [arguments setBuffer:scale offset:8 atIndex:1];
    *static_cast<float *>([arguments constantDataAtIndex:0]) = 0.25;
    NSUInteger second = arguments.encodedLength;
    dispatch(kernel(functions), MTLSizeMake(60, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setBuffer:table offset:second atIndex:2];
        [encoder useResource:out usage:MTLResourceUsageWrite];
        [encoder useResource:scale usage:MTLResourceUsageRead];
        for (id<MTLTexture> image in images) [encoder useResource:image usage:MTLResourceUsageRead];
    });
    for (uint32_t i = 0; i < 60; i++) {
        float want = float(i % 4 + 1) * 3 + 0.25f, got = contents<float>(out)[i + 4];
        require(got == want, @"thread %u: %g, not %g", i, got, want);
    }
    id<MTLRenderPipelineState> drawing = pipeline(renderDescriptor(functions));
    id<MTLTexture> image = target(16, 4);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:drawing];
        [encoder setFragmentBuffer:table offset:second atIndex:4];
        [encoder useResource:scale usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        for (id<MTLTexture> used in images) [encoder useResource:used usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    expectPixels(image, @"the same arguments in a fragment function", ^Color(int x, int) {
        float value = float(x % 4 + 1) * 3 + 0.25f;
        return {value, value, value, value};
    });
}

CASE("arguments.descriptors") {
    // An encoder made from descriptors: every element of an array has an index of its own.
    NSMutableArray<MTLArgumentDescriptor *> *arrays = [NSMutableArray array];
    for (NSUInteger i = 0; i < 2; i++) {
        MTLArgumentDescriptor *array = [MTLArgumentDescriptor argumentDescriptor];
        array.dataType = MTLDataTypePointer;
        array.index = i * 18;
        array.arrayLength = 18;
        [arrays addObject:array];
    }
    id<MTLArgumentEncoder> arguments = [device newArgumentEncoderWithArguments:arrays];
    require(arguments.encodedLength == 36 * 8, @"%lu bytes, not 288", (unsigned long)arguments.encodedLength);
    id<MTLBuffer> table = buffer(arguments.encodedLength), pointed = buffer(36 * 16);
    [arguments setArgumentBuffer:table offset:0];
    for (NSUInteger i = 0; i < 36; i++) [arguments setBuffer:pointed offset:i * 16 atIndex:i];
    for (NSUInteger i = 0; i < 36; i++) {
        uint64_t got = contents<uint64_t>(table)[i], want = pointed.gpuAddress + i * 16;
        require(got == want, @"argument %lu is %#llx, not %#llx", (unsigned long)i, got, want);
    }
}

CASE("arguments.every-slot") {
    // All buffers, textures and samplers a stage has, bound at once.
    NSMutableString *source = [NSMutableString stringWithString:@"kernel void run(device float *out [[buffer(0)]],\n"];
    for (int i = 1; i < 31; i++) [source appendFormat:@"constant float &b%d [[buffer(%d)]],\n", i, i];
    for (int i = 0; i < 16; i++) [source appendFormat:@"sampler s%d [[sampler(%d)]],\n", i, i];
    [source appendString:@"array<texture2d<float>, 128> images [[texture(0)]], uint at [[thread_position_in_grid]]) {\n"
                         @"float sum = images[at].read(uint2(1, 1)).x;\n"];
    for (int i = 1; i < 31; i++) [source appendFormat:@"sum += b%d * %d;\n", i, i];
    for (int i = 0; i < 16; i++) [source appendFormat:@"sum += images[0].sample(s%d, float2(1.5), level(0)).x * %d;\n", i, 1 << i];
    [source appendString:@"out[at] = sum;\n}\n"];
    id<MTLComputePipelineState> state = kernel(source);
    NSMutableArray<id<MTLTexture>> *images = [NSMutableArray array];
    for (int i = 0; i < 128; i++) [images addObject:solid(float(i + 1))];
    id<MTLBuffer> out = buffer(128 * 4);
    NSArray<id<MTLSamplerState>> *samplers = @[argumentSampler(MTLSamplerAddressModeClampToEdge), argumentSampler(MTLSamplerAddressModeClampToZero)];
    dispatch(state, MTLSizeMake(128, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setBuffer:out offset:0 atIndex:0];
        for (NSUInteger i = 1; i < 31; i++) {
            float value = float(i % 5);
            [encoder setBytes:&value length:4 atIndex:i];
        }
        for (NSUInteger i = 0; i < 16; i++) [encoder setSamplerState:samplers[i % 3 ? 1 : 0] atIndex:i];
        for (NSUInteger i = 0; i < 128; i++) [encoder setTexture:images[i] atIndex:i];
    });
    float constants = 0;
    for (int i = 1; i < 31; i++) constants += float(i % 5 * i);
    for (int i = 0; i < 16; i += 3) constants += float(1 << i);
    for (int i = 0; i < 128; i++) {
        float got = contents<float>(out)[i], want = constants + float(i + 1);
        require(got == want, @"with texture %d the sum is %g, not %g", i, got, want);
    }
}

CASE("arguments.pointers-to-an-array-of-textures") {
    // As WebGL's shaders are translated: sampler2D images[3], read in a loop.
    id<MTLComputePipelineState> state = kernel(@R"metal(
struct Image {
    thread texture2d<float> *image;
    thread sampler *reader;
};
struct Images {
    array<Image, 3> all;
};
float4 total(thread Images &images, int count) {
    float4 sum = 0;
    for (int i = 1; i <= count; ++i) {
        if (sum.x > 255) break;
        sum += images.all[i - 1].image->sample(*images.all[i - 1].reader, float2(1.5), level(0)) * i;
    }
    return sum;
}
kernel void run(array<texture2d<float>, 3> images [[texture(4)]], array<sampler, 3> readers [[sampler(2)]], device float4 *out [[buffer(0)]],
                uint at [[thread_position_in_grid]]) {
    Images pointers;
    pointers.all[0].image = &images[0];
    pointers.all[0].reader = &readers[0];
    pointers.all[1].image = &images[1];
    pointers.all[1].reader = &readers[1];
    pointers.all[2].image = &images[2];
    pointers.all[2].reader = &readers[2];
    out[at] = total(pointers, at);
}
)metal");
    NSArray<id<MTLTexture>> *images = @[solid(3), solid(5), solid(7)];
    id<MTLSamplerState> edge = argumentSampler(MTLSamplerAddressModeClampToEdge), zero = argumentSampler(MTLSamplerAddressModeClampToZero);
    id<MTLBuffer> out = buffer(4 * sizeof(Color));
    dispatch(state, MTLSizeMake(4, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setBuffer:out offset:0 atIndex:0];
        for (NSUInteger i = 0; i < 3; i++) [encoder setTexture:images[i] atIndex:4 + i];
        for (NSUInteger i = 0; i < 3; i++) [encoder setSamplerState:i == 1 ? zero : edge atIndex:2 + i];
    });
    const float want[] = {0, 3, 3, 3 + 7 * 3};             // outside the second image its sampler gives zero
    for (int i = 0; i < 4; i++) require(contents<Color>(out)[i][0] == want[i], @"%d images give %g, not %g", i, contents<Color>(out)[i][0], want[i]);
}

CASE("arguments.large-constants") {
    // setBytes up to its documented 4 KB, changed for every dispatch while the earlier ones still wait.
    id<MTLComputePipelineState> state = kernel(@R"metal(
kernel void run(constant uint *words [[buffer(0)]], device uint *out [[buffer(1)]], constant uint &which [[buffer(2)]]) {
    uint sum = 0;
    for (uint i = 0; i < 1024; i++) sum += words[i] * (i + 1);
    out[which] = sum;
}
)metal");
    constexpr uint32_t count = 600;
    id<MTLBuffer> out = buffer(count * 4);
    compute(^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setComputePipelineState:state];
        [encoder setBuffer:out offset:0 atIndex:1];
        std::vector<uint32_t> words(1024);
        for (uint32_t i = 0; i < count; i++) {
            std::fill(words.begin(), words.end(), i);
            [encoder setBytes:words.data() length:4096 atIndex:0];
            [encoder setBytes:&i length:4 atIndex:2];
            [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        }
    });
    for (uint32_t i = 0; i < count; i++)
        require(contents<uint32_t>(out)[i] == i * 1024 * 1025 / 2, @"dispatch %u read %u, not %u", i, contents<uint32_t>(out)[i], i * 524800);
}
