// SPDX-License-Identifier: BSD-2-Clause-Patent
// What the device says about itself, tried out: each YES by a small program, each limit at its edge, each NO by asking anyway.
#import "../Gpu.h"

namespace {

// Ends the case: a feature the device does not claim has to be refused with a reason, not made and not dropped in silence.
[[noreturn]] void expectRefusal(NSString *query, id made, NSError *error) {
    require(!made, @"%@ is NO, yet the object is made", query);
    require(error.localizedDescription.length, @"%@ is NO, and the refusal has no reason", query);
    refused(@"%@", error.localizedDescription);
}

float oneValue(NSString *expression, NSString *arguments, void (^bind)(id<MTLComputeCommandEncoder>)) {
    id<MTLComputePipelineState> state =
        kernel([NSString stringWithFormat:@"kernel void run(device float *out [[buffer(0)]], %@) { *out = %@; }\n", arguments, expression]);
    id<MTLBuffer> out = buffer(4);
    dispatch(state, MTLSizeMake(1, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setBuffer:out offset:0 atIndex:0];
        bind(encoder);
    });
    return *contents<float>(out);
}

id<MTLSamplerState> linearSampler() {
    MTLSamplerDescriptor *descriptor = [MTLSamplerDescriptor new];
    descriptor.minFilter = descriptor.magFilter = MTLSamplerMinMagFilterLinear;
    descriptor.mipFilter = MTLSamplerMipFilterLinear;
    return [device newSamplerStateWithDescriptor:descriptor];
}

// The device's timestamps, or the end of the case.
id<MTLCounterSampleBuffer> samples(NSUInteger count, MTLStorageMode mode = MTLStorageModeShared) {
    id<MTLCounterSet> timestamps;
    for (id<MTLCounterSet> set in device.counterSets)
        if ([set.name isEqualToString:MTLCommonCounterSetTimestamp]) timestamps = set;
    bool atStages = [device supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary];
    if (!timestamps || !atStages) {
        require(!atStages || timestamps, @"samples at stages are supported, but there is no timestamp set");
        refused(@"supportsCounterSampling: is NO at stage boundaries");
    }
    MTLCounterSampleBufferDescriptor *descriptor = [MTLCounterSampleBufferDescriptor new];
    descriptor.counterSet = timestamps;
    descriptor.sampleCount = count;
    descriptor.storageMode = mode;
    NSError *error;
    id<MTLCounterSampleBuffer> made = [device newCounterSampleBufferWithDescriptor:descriptor error:&error];
    require(made && made.sampleCount == count, @"no buffer of %lu samples: %@", count, error.localizedDescription);
    return made;
}
std::vector<uint64_t> timesIn(id<MTLCounterSampleBuffer> samples) {
    NSData *resolved = [samples resolveCounterRange:NSMakeRange(0, samples.sampleCount)];
    require(resolved.length == samples.sampleCount * 8, @"%lu samples are %lu bytes", samples.sampleCount, resolved.length);
    const uint64_t *first = static_cast<const uint64_t *>(resolved.bytes);
    return {first, first + samples.sampleCount};
}

MTLBlitPassDescriptor *sampledBlit(id<MTLCounterSampleBuffer> samples, NSUInteger start, NSUInteger end) {
    MTLBlitPassDescriptor *pass = [MTLBlitPassDescriptor blitPassDescriptor];
    pass.sampleBufferAttachments[0].sampleBuffer = samples;
    pass.sampleBufferAttachments[0].startOfEncoderSampleIndex = start;
    pass.sampleBufferAttachments[0].endOfEncoderSampleIndex = end;
    return pass;
}
MTLComputePassDescriptor *sampledCompute(id<MTLCounterSampleBuffer> samples, NSUInteger start, NSUInteger end) {
    MTLComputePassDescriptor *pass = [MTLComputePassDescriptor computePassDescriptor];
    pass.sampleBufferAttachments[0].sampleBuffer = samples;
    pass.sampleBufferAttachments[0].startOfEncoderSampleIndex = start;
    pass.sampleBufferAttachments[0].endOfEncoderSampleIndex = end;
    return pass;
}
void fillIn(id<MTLCommandBuffer> commands, MTLBlitPassDescriptor *pass) {
    id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoderWithDescriptor:pass];
    [encoder fillBuffer:buffer(1 << 20) range:NSMakeRange(0, 1 << 20) value:1];
    [encoder endEncoding];
}

// Work whose length ROUNDS decides, in a compute pass.
void work(id<MTLCommandBuffer> commands, MTLComputePassDescriptor *pass, uint32_t rounds) {
    static id<MTLComputePipelineState> state = kernel(@R"metal(
kernel void run(device uint *words [[buffer(0)]], constant uint &rounds [[buffer(1)]], uint at [[thread_position_in_grid]]) {
    uint value = at;
    for (uint i = 0; i < rounds; i++) value = value * 1664525 + 1013904223;
    words[at] = value;
}
)metal");
    static id<MTLBuffer> words = buffer(4096 * 4);
    id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoderWithDescriptor:pass];
    [encoder setComputePipelineState:state];
    [encoder setBuffer:words offset:0 atIndex:0];
    [encoder setBytes:&rounds length:4 atIndex:1];
    [encoder dispatchThreads:MTLSizeMake(4096, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [encoder endEncoding];
}

// Makes ENCODE's work longer until the command buffer runs for 20 ms by its own times, and returns the seconds and the rounds that took.
struct Length {
    double seconds;
    uint32_t rounds;
};
Length longEnough(void (^encode)(id<MTLCommandBuffer>, uint32_t rounds)) {
    for (uint32_t rounds = 1 << 8; rounds < 1u << 28; rounds *= 2) {
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        encode(commands, rounds);
        finish(commands);
        const double busy = commands.GPUEndTime - commands.GPUStartTime;
        if (busy > 0.02) return {busy, rounds};
    }
    fail(@"the GPU takes no time");
}

void expectAsLong(id<MTLCounterSampleBuffer> samples, NSUInteger start, NSUInteger end, double busy, NSString *what) {
    const std::vector<uint64_t> times = timesIn(samples);
    const double sampled = double(times[end] - times[start]) / 1e9;
    expect(fabs(sampled - busy) < 0.05 * busy, @"%@: %g ms by the samples, %g ms by the command buffer", what, sampled * 1e3, busy * 1e3);
}

}  // namespace

CASE("capability.families") {
    // A family brings everything the ones below it have. What has a query of its own is tried by the case that asks it.
    const MTLGPUFamily apple[] = {MTLGPUFamilyApple1, MTLGPUFamilyApple2, MTLGPUFamilyApple3, MTLGPUFamilyApple4, MTLGPUFamilyApple5,
                                  MTLGPUFamilyApple6, MTLGPUFamilyApple7, MTLGPUFamilyApple8, MTLGPUFamilyApple9};
    const MTLGPUFamily common[] = {MTLGPUFamilyCommon1, MTLGPUFamilyCommon2, MTLGPUFamilyCommon3};
    for (size_t i = 1; i < std::size(apple); i++)
        expect(![device supportsFamily:apple[i]] || [device supportsFamily:apple[i - 1]], @"Apple%zu without Apple%zu", i + 1, i);
    for (MTLGPUFamily family : common) expect([device supportsFamily:family], @"not of the family Common%ld", long(family - 3000));
    require([device supportsFamily:MTLGPUFamilyMac2], @"not of the family Mac2, without which WebGPU and ANGLE do not start");
    expect(device.maxThreadsPerThreadgroup.width >= 1024, @"%lu threads in a group; Mac2 has 1024", device.maxThreadsPerThreadgroup.width);
    expect(device.maxBufferLength >= 256 << 20 && device.recommendedMaxWorkingSetSize >= 1ull << 30, @"buffers up to %lu bytes, a working set of %llu",
           device.maxBufferLength, device.recommendedMaxWorkingSetSize);
    expect(device.hasUnifiedMemory && !device.isRemovable && !device.isHeadless, @"the device does not say it is the built-in one");
    expect(device.name.length && device.registryID, @"the device has the name %@ and the registry ID %llu", device.name, device.registryID);
    id<MTLDevice> same = queue.device;
    expect(same.registryID == device.registryID, @"the queue is of another device");
}

CASE("capability.largest-textures") {
    // One texture at each limit of the Mac2 family, its last texel written and read.
    struct {
        MTLTextureType type;
        NSUInteger width, height, depth, layers;
        const char *name;
    } largest[] = {{MTLTextureType2D, 16384, 1, 1, 1, "16384 wide"}, {MTLTextureType2D, 1, 16384, 1, 1, "16384 high"},
                   {MTLTextureType2DArray, 4, 4, 1, 2048, "2048 layers"}, {MTLTextureType3D, 4, 4, 2048, 1, "2048 deep"},
                   {MTLTextureType3D, 2048, 4, 4, 1, "a volume 2048 wide"}, {MTLTextureType2D, 16384, 8192, 1, 1, "16384x8192"}};
    for (auto &one : largest) {
        MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatR8Uint, one.width, one.height);
        descriptor.textureType = one.type;
        descriptor.depth = one.depth;
        descriptor.arrayLength = one.layers;
        id<MTLTexture> image = texture(descriptor);
        id<MTLBuffer> bytes = buffer(512);
        *contents<uint8_t>(bytes) = 0xc5;
        MTLOrigin last = {one.width - 1, one.height - 1, one.depth - 1};
        NSUInteger layer = one.layers - 1;
        blit(^(id<MTLBlitCommandEncoder> encoder) {
            [encoder copyFromBuffer:bytes sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:256 sourceSize:MTLSizeMake(1, 1, 1) toTexture:image
                   destinationSlice:layer destinationLevel:0 destinationOrigin:last];
            [encoder copyFromTexture:image sourceSlice:layer sourceLevel:0 sourceOrigin:last sourceSize:MTLSizeMake(1, 1, 1) toBuffer:bytes
                   destinationOffset:256 destinationBytesPerRow:256 destinationBytesPerImage:256];
        });
        expect(contents<uint8_t>(bytes)[256] == 0xc5, @"%s: the last texel is %#x", one.name, contents<uint8_t>(bytes)[256]);
    }
}

CASE("capability.large-buffer") {
    // The device promises more; a gigabyte is what a test can take on a machine in use.
    NSUInteger bytes = MIN(device.maxBufferLength, NSUInteger(1) << 30);
    id<MTLBuffer> large = buffer(bytes, MTLResourceStorageModePrivate), out = buffer(16);
    blit(^(id<MTLBlitCommandEncoder> encoder) {
        [encoder fillBuffer:large range:NSMakeRange(bytes - 8, 8) value:0x3d];
        [encoder fillBuffer:large range:NSMakeRange(0, 8) value:0x1c];
        [encoder copyFromBuffer:large sourceOffset:bytes - 8 toBuffer:out destinationOffset:0 size:8];
        [encoder copyFromBuffer:large sourceOffset:0 toBuffer:out destinationOffset:8 size:8];
    });
    expect(contents<uint8_t>(out)[7] == 0x3d && contents<uint8_t>(out)[8] == 0x1c, @"its ends are %#x and %#x", contents<uint8_t>(out)[8],
           contents<uint8_t>(out)[7]);
}

CASE("capability.float-filtering") {
    if (!device.supports32BitFloatFiltering) refused(@"supports32BitFloatFiltering is NO");
    id<MTLTexture> image = target(2, 1, MTLPixelFormatR32Float);
    float ends[] = {100, 300};
    fill(image, ends, 4);
    float got = oneValue(@"image.sample(how, float2(0.375, 0.5), level(0)).x", @"texture2d<float> image [[texture(0)]], sampler how [[sampler(0)]]",
                         ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setTexture:image atIndex:0];
        [encoder setSamplerState:linearSampler() atIndex:0];
    });
    expect(fabsf(got - 150) < 1, @"a quarter of the way from 100 to 300 is %g", got);
}

CASE("capability.level-queries") {
    if (!device.supportsQueryTextureLOD) refused(@"supportsQueryTextureLOD is NO");
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f(float4 position [[position]], texture2d<float> image [[texture(0)]], sampler how [[sampler(0)]]) {
    float2 at = position.xy / 64 * 4;
    return float4(image.calculate_clamped_lod(how, at), image.calculate_unclamped_lod(how, at / 1024), image.get_num_mip_levels(), 1);
}
)metal");
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatR8Unorm, 64, 64);
    descriptor.mipmapLevelCount = 7;
    id<MTLTexture> image = texture(descriptor), drawn = target(16, 16);
    render(passTo(drawn), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setFragmentTexture:image atIndex:0];
        [encoder setFragmentSamplerState:linearSampler() atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    expectPixels(drawn, @"clamped, unclamped, levels", ^Color(int, int) { return {2, -8, 7, 1}; }, 0.05f);
}

CASE("capability.pull-model-interpolation") {
    if (!device.supportsPullModelInterpolation) refused(@"supportsPullModelInterpolation is NO");
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
struct Out {
    float4 position [[position]];
    float2 place;
};
struct In { interpolant<float2, interpolation::perspective> place; };
vertex Out v(uint id [[vertex_id]]) {
    float4 position = cover(id);
    return {position, (position.xy * float2(1, -1) + 1) * 8};
}
fragment float4 f(In in [[stage_in]]) { return float4(in.place.interpolate_at_center(), in.place.interpolate_at_offset(float2(0.25, 0.75))); }
)metal");
    id<MTLTexture> image = target(16, 16);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    // An offset is from the pixel's upper left corner.
    expectPixels(image, @"centre and offset", ^Color(int x, int y) { return {x + 0.5f, y + 0.5f, x + 0.25f, y + 0.75f}; }, 0.02f);
}

CASE("capability.counters") {
    // Either the device has timestamps and they run forwards, or it says it has none.
    id<MTLCounterSampleBuffer> taken = samples(4);
    submit(^(id<MTLCommandBuffer> commands) {
        for (NSUInteger i = 0; i < 2; i++) fillIn(commands, sampledBlit(taken, i * 2, i * 2 + 1));
    });
    const std::vector<uint64_t> times = timesIn(taken);
    expect(times[0] != MTLCounterErrorValue, @"sample 0 was not taken");
    for (int i = 1; i < 4; i++)
        expect(times[i] != MTLCounterErrorValue && (times[i] > times[i - 1] || (i == 2 && times[i] == times[1])),
               @"sample %d is at %llu, before %llu", i, times[i], times[i - 1]);
}

CASE("capability.counters-are-nanoseconds") {
    // A pass alone in its command buffer takes as long by its samples as by the command buffer's times.
    id<MTLCounterSampleBuffer> taken = samples(4);
    const Length computed = longEnough(^(id<MTLCommandBuffer> commands, uint32_t rounds) { work(commands, sampledCompute(taken, 0, 1), rounds); });
    expectAsLong(taken, 0, 1, computed.seconds, @"a compute pass");

    // Where the GPU draws it in tiles, each would take the samples again if they were a part of what it draws.
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id, 0); }
fragment float4 f(float4 at [[position]], constant uint &rounds [[buffer(0)]]) {
    uint value = uint(at.x);
    for (uint i = 0; i < rounds; i++) value = value * 1664525 + 1013904223;
    return float4(value & 255);
}
)metal");
    id<MTLTexture> image = target(2048, 2048);
    MTLRenderPassDescriptor *pass = passTo(image);
    pass.sampleBufferAttachments[0].sampleBuffer = taken;
    pass.sampleBufferAttachments[0].startOfVertexSampleIndex = 0;
    pass.sampleBufferAttachments[0].endOfVertexSampleIndex = 1;
    pass.sampleBufferAttachments[0].startOfFragmentSampleIndex = 2;
    pass.sampleBufferAttachments[0].endOfFragmentSampleIndex = 3;
    void (^draw)(id<MTLRenderCommandEncoder>, uint32_t) = ^(id<MTLRenderCommandEncoder> encoder, uint32_t rounds) {
        [encoder setRenderPipelineState:state];
        [encoder setFragmentBytes:&rounds length:4 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
    };
    auto checkRenderTimes = [&](double busy, NSString *what) {
        const std::vector<uint64_t> times = timesIn(taken);
        for (int i = 0; i < 4; i++) expect(times[i] != MTLCounterErrorValue, @"%@: sample %d was not taken", what, i);
        expect(times[0] <= times[1] && times[2] <= times[3], @"%@: stages ran backwards (%llu..%llu, %llu..%llu)", what, times[0], times[1],
               times[2], times[3]);
        expectAsLong(taken, 2, 3, busy, [what stringByAppendingString:@" (fragment)"]);
        expectAsLong(taken, 0, 3, busy, what);
    };
    const double drawn = longEnough(^(id<MTLCommandBuffer> commands, uint32_t rounds) {
        draw([commands renderCommandEncoderWithDescriptor:pass], rounds);
    }).seconds;
    checkRenderTimes(drawn, @"a render pass");
    const double together = longEnough(^(id<MTLCommandBuffer> commands, uint32_t rounds) {
        id<MTLParallelRenderCommandEncoder> parallel = [commands parallelRenderCommandEncoderWithDescriptor:pass];
        draw([parallel renderCommandEncoder], rounds);
        [parallel endEncoding];
    }).seconds;
    checkRenderTimes(together, @"a parallel render pass");

    // The time of a pass is not that of the work before it, which nobody sampled. The least of some, for another process's work in between.
    double sixteenth = INFINITY;
    for (int i = 0; i < 8; i++) {
        submit(^(id<MTLCommandBuffer> commands) {
            work(commands, [MTLComputePassDescriptor computePassDescriptor], computed.rounds);
            work(commands, sampledCompute(taken, 0, 1), computed.rounds / 16);
        });
        const std::vector<uint64_t> times = timesIn(taken);
        sixteenth = std::min(sixteenth, double(times[1] - times[0]) / 1e9);
    }
    expect(sixteenth < computed.seconds / 4, @"a sixteenth of %g ms of work takes %g ms after the whole", computed.seconds * 1e3, sixteenth * 1e3);
}

CASE("capability.counters-resolved-by-the-gpu") {
    id<MTLCounterSampleBuffer> taken = samples(4);
    id<MTLBuffer> out = buffer(48), copied = buffer(48);
    submit(^(id<MTLCommandBuffer> commands) {
        MTLBlitPassDescriptor *pass = sampledBlit(taken, 0, 2);
        id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoderWithDescriptor:pass];
        pass.sampleBufferAttachments[0].endOfEncoderSampleIndex = 1;       // too late for this encoder
        [encoder fillBuffer:out range:NSMakeRange(0, 48) value:7];
        [encoder endEncoding];
        fillIn(commands, sampledBlit(taken, MTLCounterDontSample, 3));
        encoder = [commands blitCommandEncoder];
        [encoder resolveCounters:taken inRange:NSMakeRange(0, 4) destinationBuffer:out destinationOffset:4];
        [encoder resolveCounters:taken inRange:NSMakeRange(4, 0) destinationBuffer:out destinationOffset:4];
        [encoder copyFromBuffer:out sourceOffset:0 toBuffer:copied destinationOffset:0 size:48];
        [encoder endEncoding];
    });
    NSData *empty = [taken resolveCounterRange:NSMakeRange(4, 0)];
    expect(empty && !empty.length, @"an empty range resolves to %lu bytes", empty.length);
    const std::vector<uint64_t> times = timesIn(taken);
    expect(times[0] < times[2] && times[2] < times[3] && times[3] != MTLCounterErrorValue, @"the samples are %llu, %llu and %llu", times[0], times[2],
           times[3]);
    expect(times[1] == MTLCounterErrorValue, @"a sample nobody took is %llu", times[1]);
    for (id<MTLBuffer> each : {out, copied}) {
        const char *bytes = contents<char>(each);
        expect(!memcmp(bytes + 4, times.data(), 32), @"%@ has other times than the CPU gets", each == out ? @"the GPU" : @"a copy");
        expect(bytes[3] == 7 && bytes[36] == 7, @"%@ is written outside of them", each == out ? @"the buffer" : @"the copy");
    }

    id<MTLCounterSampleBuffer> hidden = samples(3, MTLStorageModePrivate);
    expect(![hidden resolveCounterRange:NSMakeRange(0, 3)], @"the CPU resolves a private sample buffer");
    id<MTLBuffer> privateOut = buffer(24);
    submit(^(id<MTLCommandBuffer> commands) {
        fillIn(commands, sampledBlit(hidden, 0, 2));
        id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoder];
        [encoder resolveCounters:hidden inRange:NSMakeRange(0, 3) destinationBuffer:privateOut destinationOffset:0];
        [encoder endEncoding];
    });
    const uint64_t *hiddenTimes = contents<uint64_t>(privateOut);
    expect(hiddenTimes[0] < hiddenTimes[2] && hiddenTimes[2] != MTLCounterErrorValue && hiddenTimes[1] == MTLCounterErrorValue,
           @"private samples are %llu, %llu and %llu", hiddenTimes[0], hiddenTimes[1], hiddenTimes[2]);
}

CASE("capability.counters-out-of-range") {
    id<MTLCounterSampleBuffer> taken = samples(4);
    id<MTLCounterSet> timestamps;
    for (id<MTLCounterSet> set in device.counterSets)
        if ([set.name isEqualToString:MTLCommonCounterSetTimestamp]) timestamps = set;
    auto expectBadDescriptor = [&](NSString *what, void (^configure)(MTLCounterSampleBufferDescriptor *)) {
        MTLCounterSampleBufferDescriptor *descriptor = [MTLCounterSampleBufferDescriptor new];
        descriptor.counterSet = timestamps;
        descriptor.sampleCount = 4;
        descriptor.storageMode = MTLStorageModeShared;
        configure(descriptor);
        NSError *error = nil;
        expect(![device newCounterSampleBufferWithDescriptor:descriptor error:&error] && [error.domain isEqualToString:MTLCounterErrorDomain],
               @"%@ was accepted (%@)", what, error);
    };
    expectBadDescriptor(@"zero samples", ^(MTLCounterSampleBufferDescriptor *d) { d.sampleCount = 0; });
    expectBadDescriptor(@"no counter set", ^(MTLCounterSampleBufferDescriptor *d) { d.counterSet = nil; });
    expectBadDescriptor(@"a managed sample buffer", ^(MTLCounterSampleBufferDescriptor *d) { d.storageMode = MTLStorageModeManaged; });
    expectBadDescriptor(@"a wrapping sample count", ^(MTLCounterSampleBufferDescriptor *d) { d.sampleCount = (NSUInteger(1) << 61) + 1; });

    expect(![taken resolveCounterRange:NSMakeRange(2, 3)], @"the CPU gets samples beyond the end");
    void (^expectError)(NSString *, void (^)(id<MTLCommandBuffer>)) = ^(NSString *what, void (^encode)(id<MTLCommandBuffer>)) {
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        encode(commands);
        [commands commit];
        [commands waitUntilCompleted];
        expect(commands.status == MTLCommandBufferStatusError && commands.error.localizedDescription.length, @"%@ is no error", what);
    };
    expectError(@"a sample beyond the end", ^(id<MTLCommandBuffer> commands) { fillIn(commands, sampledBlit(taken, 0, 4)); });
    void (^resolve)(id<MTLCommandBuffer>, NSRange, NSUInteger) = ^(id<MTLCommandBuffer> commands, NSRange range, NSUInteger offset) {
        id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoder];
        [encoder resolveCounters:taken inRange:range destinationBuffer:buffer(32) destinationOffset:offset];
        [encoder endEncoding];
    };
    expectError(@"resolving beyond the samples", ^(id<MTLCommandBuffer> commands) { resolve(commands, NSMakeRange(1, 4), 0); });
    expectError(@"resolving beyond the buffer", ^(id<MTLCommandBuffer> commands) { resolve(commands, NSMakeRange(0, 4), 4); });
    expectError(@"resolving at an unaligned offset", ^(id<MTLCommandBuffer> commands) { resolve(commands, NSMakeRange(0, 1), 2); });
    if ([device supportsCounterSampling:MTLCounterSamplingPointAtBlitBoundary]) return;
    expectError(@"supportsCounterSampling: is NO between copies, which", ^(id<MTLCommandBuffer> commands) {
        id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoder];
        [encoder sampleCountersInBuffer:taken atSampleIndex:0 withBarrier:YES];
        [encoder endEncoding];
    });
}

CASE("capability.tile-pipelines") {
    id<MTLLibrary> functions = library(@R"metal(
struct Pixel { float4 color [[color(0)]]; };
kernel void run(imageblock<Pixel, imageblock_layout_implicit> pixels, ushort2 at [[thread_position_in_threadgroup]]) {
    Pixel pixel = pixels.read(at);
    pixel.color += 1;
    pixels.write(pixel, at);
}
)metal");
    MTLTileRenderPipelineDescriptor *descriptor = [MTLTileRenderPipelineDescriptor new];
    descriptor.tileFunction = function(functions, @"run");
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    descriptor.threadgroupSizeMatchesTileSize = YES;
    NSError *error;
    id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithTileDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil
                                                                                  error:&error];
    if (!state && ![device supportsFamily:MTLGPUFamilyApple4]) expectRefusal(@"the family Apple4", state, error);
    require(state, @"no tile pipeline: %@", error.localizedDescription);
    id<MTLTexture> image = target(32, 32, MTLPixelFormatRGBA16Float);
    render(passTo(image, MTLClearColorMake(1, 2, 3, 4)), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder dispatchThreadsPerTile:MTLSizeMake(encoder.tileWidth, encoder.tileHeight, 1)];
    });
    expectPixels(image, @"one more", ^Color(int, int) { return {2, 3, 4, 5}; });
}

CASE("capability.dynamic-libraries") {
    MTLCompileOptions *options = [MTLCompileOptions new];
    options.libraryType = MTLLibraryTypeDynamic;
    options.installName = @"@executable_path/shared.metallib";
    NSError *error;
    id<MTLLibrary> source = [device newLibraryWithSource:@"int shared(int x) { return x + 1; }" options:options error:&error];
    id<MTLDynamicLibrary> made = source ? [device newDynamicLibrary:source error:&error] : nil;
    if (!device.supportsDynamicLibraries) expectRefusal(@"supportsDynamicLibraries", made, error);
    expect(made, @"no dynamic library: %@", error.localizedDescription);
}

CASE("capability.metal-4") {
    // The cases of the group "metal4" try what the family stands for. What it leaves to a query of its own has to be refused.
    NSError *error;
    id<MTL4CommandQueue> made = [device newMTL4CommandQueueWithDescriptor:[MTL4CommandQueueDescriptor new] error:&error];
    if (![device supportsFamily:MTLGPUFamilyMetal4]) expectRefusal(@"the family Metal4", made, error);
    require(made, @"no Metal 4 queue: %@", error.localizedDescription);
    MTLTensorDescriptor *numbers = [MTLTensorDescriptor new];
    numbers.dimensions = [[MTLTensorExtents alloc] initWithRank:1 values:(const NSInteger[]){16}];
    numbers.dataType = MTLTensorDataTypeFloat32;
    numbers.usage = MTLTensorUsageCompute;
    error = nil;
    id<MTLTensor> tensor = [device newTensorWithDescriptor:numbers error:&error];
    expect(tensor || error.localizedDescription.length, @"no tensor, and no reason");
}
