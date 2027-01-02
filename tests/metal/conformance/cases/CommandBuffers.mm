// SPDX-License-Identifier: BSD-2-Clause-Patent
// The life of a command buffer: its states, callbacks, order, and what it keeps alive.
#import "../Gpu.h"
#include <atomic>
#include <memory>
#include <mutex>
#include <time.h>

namespace {

// A kernel that keeps the GPU busy for a while; how long is measured, not assumed.
id<MTLComputePipelineState> spinning() {
    static id<MTLComputePipelineState> state = kernel(@R"metal(
kernel void run(device uint *words [[buffer(0)]], constant uint &rounds [[buffer(1)]], uint at [[thread_position_in_grid]]) {
    uint value = at;
    for (uint i = 0; i < rounds; i++) value = value * 1664525 + 1013904223;
    words[at % 4096] = value;
}
)metal");
    return state;
}

// Adds one dispatch of about this many times 10 ms.
void spin(id<MTLCommandBuffer> commands, NSUInteger times = 1) {
    static id<MTLBuffer> words = buffer(4096 * 4);
    static uint32_t rounds = 0;
    auto encode = [](id<MTLCommandBuffer> into, uint32_t count, NSUInteger threads) {
        id<MTLComputeCommandEncoder> encoder = [into computeCommandEncoder];
        [encoder setComputePipelineState:spinning()];
        [encoder setBuffer:words offset:0 atIndex:0];
        [encoder setBytes:&count length:4 atIndex:1];
        [encoder dispatchThreads:MTLSizeMake(threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [encoder endEncoding];
    };
    for (uint32_t trial = 1 << 14; !rounds; trial *= 4) {
        id<MTLCommandBuffer> measured = [queue commandBuffer];
        encode(measured, trial, 4096);
        finish(measured);
        double seconds = measured.GPUEndTime - measured.GPUStartTime;
        if (seconds > 0.05) rounds = uint32_t(MIN(trial * 0.01 / seconds, 1e9));   // the clock is up by then
        require(trial < 1u << 28, @"the GPU takes no time for %u rounds", trial);
    }
    encode(commands, rounds, 4096 * times);
}

}  // namespace

CASE("commands.handlers-want-the-committers-lock") {
    // A client may commit under a lock of its own that its handlers take: they run elsewhere, once it lets go, and completed after scheduled.
    std::mutex &lock = *new std::mutex;
    for (int i = 0; i < 50; i++) {
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        auto scheduled = std::make_shared<std::atomic<bool>>(false);
        auto early = std::make_shared<std::atomic<bool>>(false);
        [commands addScheduledHandler:^(id<MTLCommandBuffer>) {
            std::lock_guard held(lock);
            *scheduled = true;
        }];
        [commands addCompletedHandler:^(id<MTLCommandBuffer>) { *early = !*scheduled; }];
        {
            std::lock_guard held(lock);
            [commands commit];
            usleep(2000);                                  // for the GPU to be done
        }
        [commands waitUntilCompleted];
        require(*scheduled && !*early, @"round %d: the completed handler runs first", i);
    }
}

CASE("commands.callback-order") {
    // Scheduled, then completed, then the waiter; each handler once, in the order they were added.
    struct Steps {
        std::atomic<int> next{0};
        int at[4] = {-1, -1, -1, -1};
    };
    for (int i = 0; i < 50; i++) {
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        auto steps = std::make_shared<Steps>();
        [commands addScheduledHandler:^(id<MTLCommandBuffer> which) {
            steps->at[0] = steps->next++;
            if (which.status < MTLCommandBufferStatusScheduled) mismatch(@"the scheduled handler sees the status %lu", which.status);
        }];
        [commands addScheduledHandler:^(id<MTLCommandBuffer>) { steps->at[1] = steps->next++; }];
        [commands addCompletedHandler:^(id<MTLCommandBuffer> which) {
            steps->at[2] = steps->next++;
            if (which.status != MTLCommandBufferStatusCompleted) mismatch(@"the completed handler sees the status %lu", which.status);
        }];
        [commands addCompletedHandler:^(id<MTLCommandBuffer>) {
            usleep(200);
            steps->at[3] = steps->next++;
        }];
        expect(commands.status == MTLCommandBufferStatusNotEnqueued, @"a new buffer has the status %lu", commands.status);
        spin(commands);
        [commands commit];
        const int *at = steps->at;
        [commands waitUntilScheduled];
        require(at[0] == 0 && at[1] == 1, @"waitUntilScheduled returns before the handlers: %d %d", at[0], at[1]);
        [commands waitUntilCompleted];
        require(at[2] == 2 && at[3] == 3, @"waitUntilCompleted returns before the handlers, or they ran as %d %d %d %d", at[0], at[1], at[2],
                at[3]);
        require(commands.error == nil, @"an error: %@", commands.error);
    }
}

CASE("commands.times") {
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    CFTimeInterval before = double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) / 1e9;
    spin(commands);
    CFTimeInterval committed = double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) / 1e9;
    finish(commands);
    CFTimeInterval after = double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) / 1e9;
    double busy = commands.GPUEndTime - commands.GPUStartTime;
    expect(busy > 0.002 && busy < 0.1, @"about 10 ms of work took %g ms", busy * 1000);
    expect(commands.GPUStartTime >= committed - 0.001 && commands.GPUEndTime <= after + 0.001,
           @"it ran from %.6f to %.6f, between the commit at %.6f and the return at %.6f", commands.GPUStartTime, commands.GPUEndTime, committed, after);
    expect(commands.kernelStartTime <= commands.kernelEndTime && commands.kernelStartTime >= before, @"the kernel times are %.6f and %.6f",
           commands.kernelStartTime, commands.kernelEndTime);
}

CASE("commands.a-dispatch-of-two-seconds") {
    // Long work is not a hang.
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    spin(commands, 200);
    finish(commands);
    double busy = commands.GPUEndTime - commands.GPUStartTime;
    expect(busy > 0.4, @"it took only %g s", busy);
}

CASE("commands.order-of-enqueue") {
    // The queue runs buffers in the order they were enqueued, whatever the order of the commits.
    id<MTLBuffer> word = buffer(4);
    id<MTLCommandBuffer> first = [queue commandBuffer], second = [queue commandBuffer], third = [queue commandBuffer];
    [first enqueue];
    [second enqueue];
    multiplyAdd(third, word, 10, 3);
    multiplyAdd(second, word, 10, 2);
    [third commit];
    [second commit];
    usleep(20000);
    expect(contents<uint32_t>(word)[0] == 0, @"a buffer ran before one enqueued earlier");
    multiplyAdd(first, word, 10, 1);
    [first commit];
    [third waitUntilCompleted];
    expect(contents<uint32_t>(word)[0] == 123, @"they ran as %u, not 123", contents<uint32_t>(word)[0]);
}

CASE("commands.many-in-flight") {
    // More buffers than a queue holds, from handlers that commit further ones, all in order.
    id<MTLCommandQueue> small = [device newCommandQueueWithMaxCommandBufferCount:4];
    require(small, @"no queue of four");
    id<MTLBuffer> word = buffer(4);
    dispatch_group_t group = dispatch_group_create();
    for (uint32_t i = 0; i < 300; i++) {
        @autoreleasepool {
            id<MTLCommandBuffer> commands = [small commandBuffer];   // waits for room
            multiplyAdd(commands, word, 1, 1);
            dispatch_group_enter(group);
            [commands addCompletedHandler:^(id<MTLCommandBuffer>) {
                id<MTLCommandBuffer> next = [queue commandBuffer];
                [next addCompletedHandler:^(id<MTLCommandBuffer>) { dispatch_group_leave(group); }];
                [next commit];
            }];
            [commands commit];
        }
    }
    require(!dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)), @"some of 300 buffers never complete");
    expect(contents<uint32_t>(word)[0] == 300, @"%u of 300 took effect", contents<uint32_t>(word)[0]);
}

CASE("commands.keep-what-they-use") {
    // Everything is dropped by the program right after the commit; it lives until the GPU is done and no longer, even when the
    // command buffer itself is kept.
    id<MTLBuffer> out = buffer(64 * 64 * 16);
    id<MTLCommandBuffer> kept;
    __weak id<MTLTexture> image;
    __weak id<MTLBuffer> source;
    @autoreleasepool {
        id<MTLTexture> dropped = target(64, 64);
        id<MTLBuffer> bytes = buffer(std::vector<Color>(64 * 64, Color{1, 2, 3, 4}));
        image = dropped;
        source = bytes;
        kept = [queue commandBuffer];
        spin(kept);
        id<MTLBlitCommandEncoder> encoder = [kept blitCommandEncoder];
        [encoder copyFromBuffer:bytes sourceOffset:0 sourceBytesPerRow:1024 sourceBytesPerImage:65536 sourceSize:MTLSizeMake(64, 64, 1)
                      toTexture:dropped destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [encoder copyFromTexture:dropped sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(64, 64, 1)
                        toBuffer:out destinationOffset:0 destinationBytesPerRow:1024 destinationBytesPerImage:65536];
        [encoder endEncoding];
        [kept commit];
    }
    std::vector<id<MTLBuffer>> others;                     // which would take the memory over if it were free
    for (int i = 0; i < 8; i++) others.push_back(buffer(64 * 64 * 16));
    [kept waitUntilCompleted];
    expect(contents<Color>(out)[4095] == (Color{1, 2, 3, 4}), @"memory was reused under the GPU: %@", text(contents<Color>(out)[4095]));
    usleep(50000);
    expect(!image && !source, @"a finished command buffer still holds its %s", image ? "texture" : "buffer");
}

CASE("commands.labels-and-groups") {
    // Names and debug groups change nothing.
    queue.label = @"named";
    id<MTLBuffer> word = buffer(4);
    word.label = @"word";
    [word addDebugMarker:@"all of it" range:NSMakeRange(0, 4)];
    submit(^(id<MTLCommandBuffer> commands) {
        commands.label = @"commands";
        [commands pushDebugGroup:@"group"];
        multiplyAdd(commands, word, 0, 5);
        id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoder];
        encoder.label = @"copy";
        [encoder pushDebugGroup:@"inner"];
        [encoder insertDebugSignpost:@"here"];
        [encoder popDebugGroup];
        [encoder endEncoding];
        [commands popDebugGroup];
        expect([commands.label isEqualToString:@"commands"], @"the label is %@", commands.label);
    });
    [word removeAllDebugMarkers];
    expect([word.label isEqualToString:@"word"] && [queue.label isEqualToString:@"named"], @"a label is lost");
    expect(contents<uint32_t>(word)[0] == 5, @"the work was not done");
}

CASE("commands.threads") {
    // Several threads, each with a queue, making resources and pipelines and running them at once.
    constexpr uint32_t threads = 6, rounds = 60;
    id<MTLLibrary> functions = library(@R"metal(
constant uint which [[function_constant(0)]];
kernel void run(device uint *out [[buffer(0)]], constant uint &round [[buffer(1)]], uint at [[thread_position_in_grid]]) {
    out[at] = which * 1000 + round + at;
}
)metal");
    dispatch_group_t group = dispatch_group_create();
    for (uint32_t which = 0; which < threads; which++)
        dispatch_group_async(group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
            [values setConstantValue:&which type:MTLDataTypeUInt atIndex:0];
            id<MTLComputePipelineState> state = kernel(functions, @"run", values);
            id<MTLCommandQueue> own = [device newCommandQueue];
            for (uint32_t round = 0; round < rounds; round++) {
                @autoreleasepool {
                    id<MTLBuffer> out = buffer(1024);
                    id<MTLCommandBuffer> commands = [own commandBuffer];
                    id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
                    [encoder setComputePipelineState:state];
                    [encoder setBuffer:out offset:0 atIndex:0];
                    [encoder setBytes:&round length:4 atIndex:1];
                    [encoder dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                    [encoder endEncoding];
                    finish(commands);
                    uint32_t got = contents<uint32_t>(out)[255];
                    require(got == which * 1000 + round + 255, @"thread %u, round %u read %u", which, round, got);
                }
            }
        });
    dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
}
