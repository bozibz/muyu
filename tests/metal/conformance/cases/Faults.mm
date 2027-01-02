// SPDX-License-Identifier: BSD-2-Clause-Patent
// Work that goes wrong. The group "fault" hangs and faults the GPU, so it runs only when named.
#import "../Gpu.h"
#include <time.h>

namespace {

id<MTLComputePipelineState> endless() {
    return kernel(@R"metal(
kernel void run(device atomic_uint *words [[buffer(0)]]) {
    while (atomic_load_explicit(&words[0], memory_order_relaxed) == 0) atomic_fetch_add_explicit(&words[1], 1, memory_order_relaxed);
}
)metal");
}

void encode(id<MTLCommandBuffer> commands, id<MTLComputePipelineState> state, id<MTLBuffer> words) {
    id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:state];
    [encoder setBuffer:words offset:0 atIndex:0];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [encoder endEncoding];
}

// Whether the device does a small piece of work now, on a new queue.
bool works() {
    @autoreleasepool {
        id<MTLBuffer> word = buffer(4);
        id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
        id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoder];
        [encoder fillBuffer:word range:NSMakeRange(0, 4) value:0x42];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        return commands.status == MTLCommandBufferStatusCompleted && *contents<uint32_t>(word) == 0x42424242;
    }
}

}  // namespace

CASE("failure.pipelines-that-cannot-be") {
    // Mistakes in a descriptor come back as errors with a text, not as pipelines and not as crashes.
    id<MTLLibrary> functions = library(@R"metal(
struct Out { float4 position [[position]]; float2 given; };
struct In { float4 position [[position]]; float3 missing [[user(missing)]]; };
vertex Out v(uint id [[vertex_id]]) { return {cover(id), float2(0)}; }
fragment float4 f(In in [[stage_in]]) { return in.missing.xyzz; }
fragment float4 fine() { return 1; }
)metal");
    NSError *error;
    expect(![device newRenderPipelineStateWithDescriptor:renderDescriptor(functions) error:&error] && error.localizedDescription.length,
           @"a fragment input no vertex output matches is accepted");
    MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
    descriptor.fragmentFunction = function(functions, @"fine");
    expect(pipeline(descriptor), @"the pipeline without the mistake fails too");
}

CASE("failure.too-large") {
    expect(![device newBufferWithLength:device.maxBufferLength + 1 options:MTLResourceStorageModePrivate], @"a buffer over maxBufferLength is made");
    expect(works(), @"the device does not work after a refusal");
}

CASE("fault.endless-kernel", 60) {
    // Only the buffer that hangs fails. It says so to everyone who waits, and still signals the events it promised.
    id<MTLSharedEvent> event = [device newSharedEvent];
    id<MTLBuffer> words = buffer(8);
    id<MTLCommandBuffer> hung = [queue commandBuffer];
    __block bool scheduled = false, completed = false;
    [hung addScheduledHandler:^(id<MTLCommandBuffer>) { scheduled = true; }];
    [hung addCompletedHandler:^(id<MTLCommandBuffer> which) {
        completed = true;
        if (!scheduled) mismatch(@"it completes without having been scheduled");
        if (which.status != MTLCommandBufferStatusError) mismatch(@"the completed handler sees the status %lu", which.status);
    }];
    encode(hung, endless(), words);
    [hung encodeSignalEvent:event value:9];
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    [hung commit];
    [hung waitUntilCompleted];
    double seconds = double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1e9;
    expect(hung.status == MTLCommandBufferStatusError && hung.error, @"an endless kernel ends with the status %lu and the error %@", hung.status,
           hung.error);
    expect([hung.error.domain isEqualToString:MTLCommandBufferErrorDomain], @"the error is of the domain %@", hung.error.domain);
    expect(completed, @"the handler did not run");
    expect(seconds < 20, @"it took %.1f s", seconds);
    expect([event waitUntilSignaledValue:9 timeoutMS:2000], @"its event is never signalled");
    expect(works(), @"the device does not work afterwards");
}

PARTNER(bystander) {
    // Small jobs all along, each of which has to succeed.
    channel.send(1);
    uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + channel.receive() * NSEC_PER_SEC, slowest = 0;
    int jobs = 0;
    while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < end) {
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        require(works(), @"after %d jobs another process's work fails", jobs);
        slowest = MAX(slowest, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start);
        jobs++;
        usleep(2000);
    }
    channel.send(slowest / NSEC_PER_MSEC);
}

CASE("fault.bystanders-live-on", 90) {
    Partner partner("bystander");
    partner.channel.receive();
    partner.channel.send(20);
    id<MTLBuffer> words = buffer(8);
    id<MTLComputePipelineState> state = endless();
    id<MTLCommandBuffer> hung = [queue commandBuffer];
    encode(hung, state, words);
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    [hung commit];
    [hung waitUntilCompleted];
    uint64_t hang = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / NSEC_PER_MSEC, longest = partner.channel.receive();
    partner.finish();
    expect(hung.status == MTLCommandBufferStatusError, @"the endless kernel ends with the status %lu", hung.status);
    expect(longest < hang + 1000, @"another process waited %llu ms, more than a second longer than the hang of %llu ms", longest, hang);
}

CASE("fault.wild-pointer", 60) {
    // A write to an address nobody has fails, or is dropped; it does not reach anyone's memory, and the device goes on.
    id<MTLComputePipelineState> state = kernel(@R"metal(
struct Target { device uint *place; };
kernel void run(constant Target &target [[buffer(0)]], uint at [[thread_position_in_grid]]) { target.place[at * 1024] = at; }
)metal");
    uint64_t address = 0x123456789000;
    id<MTLCommandBuffer> wild = [queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [wild computeCommandEncoder];
    [encoder setComputePipelineState:state];
    [encoder setBytes:&address length:8 atIndex:0];
    [encoder dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [encoder endEncoding];
    [wild commit];
    [wild waitUntilCompleted];
    expect(wild.status == MTLCommandBufferStatusCompleted || wild.error, @"it fails without an error");
    expect(works(), @"the device does not work afterwards");
}
