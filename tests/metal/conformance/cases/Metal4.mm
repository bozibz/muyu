// SPDX-License-Identifier: BSD-2-Clause-Patent
// Metal 4: argument tables, order that only the program gives, passes in parts, and the queue that says what became of a commit.
#import "../Metal4.h"
#import <QuartzCore/CAMetalLayer.h>
#include <mutex>

namespace {

// A dispatch that makes the word word * 10 + digit, late enough for whoever does not wait to see it as it was.
void append(id<MTL4ComputeCommandEncoder> encoder, id<MTLBuffer> word, uint32_t digit) {
    static id<MTLComputePipelineState> state = made(named(library(@R"metal(
kernel void run(device uint *word [[buffer(0)]], constant uint &digit [[buffer(1)]]) {
    uint spun = digit;
    for (uint i = 0; i < 20000; i++) spun = spun * 1664525 + 1013904223;
    if (spun != 1) *word = *word * 10 + digit;
}
)metal"), @"run"));
    static id<MTLBuffer> digits = usedBuffer(std::vector<uint32_t>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9});
    static id<MTL4ArgumentTable> arguments = table(2);
    [arguments setAddress:word.gpuAddress atIndex:0];
    [arguments setAddress:digits.gpuAddress + digit * 4 atIndex:1];
    [encoder setComputePipelineState:state];
    [encoder setArgumentTable:arguments];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
}
// The same, ordered after all that came before it.
void appendNext(id<MTL4CommandBuffer> commands, id<MTLBuffer> word, uint32_t digit) {
    id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    [encoder barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
    append(encoder, word, digit);
    [encoder endEncoding];
}

// Tile number i of 8 x 8 on an image of 64 x 64, in the colour values[i].
NSString *const tiles = @R"metal(
struct Out { float4 position [[position]]; float4 color [[flat]]; };
vertex Out v(uint id [[vertex_id]], uint tile [[instance_id]], const device float4 *values [[buffer(0)]]) {
    float2 corner = float2(tile % 8, tile / 8) + float2(id == 1 || id == 3, id >= 2);
    return {place(corner, 8, 0.5), values[tile]};
}
fragment float4 f(Out in [[stage_in]]) { return in.color; }
)metal";
std::vector<Color> tileColors() {
    std::vector<Color> colors(64);
    for (int i = 0; i < 64; i++) colors[size_t(i)] = {float(i), float(i * 3), 1, 1};
    return colors;
}
Color tileColor(int x, int y) {
    const float tile = float(y / 8 * 8 + x / 8);
    return {tile, tile * 3, 1, 1};
}

}  // namespace

CASE("metal4.tables-as-they-are-at-each-draw") {
    // One table serves both stages and changes after every draw; each draw has what was in it then.
    id<MTLRenderPipelineState> state = made(render4(library(@R"metal(
struct Out { float4 position [[position]]; };
vertex Out v(uint id [[vertex_id]], constant uint &tile [[buffer(0)]]) {
    return {place(float2(tile % 8, tile / 8) + float2(id == 1 || id == 3, id >= 2), 8)};
}
fragment float4 f(texture2d<float> image [[texture(3)]], sampler outside [[sampler(1)]], constant float4 &added [[buffer(2)]]) {
    return image.sample(outside, float2(1.5)) + added;
}
)metal")));
    std::vector<id<MTLTexture>> images;
    for (int i = 0; i < 8; i++) {
        images.push_back(used(target(1, 1)));
        const Color color = {float(i + 1), 0, 0, 0};
        fill(images.back(), &color, 16);
    }
    std::vector<id<MTLSamplerState>> samplers;
    for (auto mode : {MTLSamplerAddressModeRepeat, MTLSamplerAddressModeClampToZero}) {
        MTLSamplerDescriptor *descriptor = [MTLSamplerDescriptor new];
        descriptor.sAddressMode = descriptor.tAddressMode = mode;
        descriptor.supportArgumentBuffers = YES;
        samplers.push_back([device newSamplerStateWithDescriptor:descriptor]);
    }
    std::vector<uint32_t> numbers(64);
    for (uint32_t i = 0; i < 64; i++) numbers[i] = i;
    id<MTLBuffer> tile = usedBuffer(numbers), added = usedBuffer(tileColors());
    id<MTLTexture> image = used(target(64, 64));
    run(^(id<MTL4CommandBuffer> commands) {
        id<MTL4RenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:onto(image)];
        id<MTL4ArgumentTable> arguments = table(3, 4, 2);
        [encoder setRenderPipelineState:state];
        [encoder setArgumentTable:arguments atStages:MTLRenderStageVertex | MTLRenderStageFragment];
        for (NSUInteger i = 0; i < 64; i++) {
            [arguments setAddress:tile.gpuAddress + i * 4 atIndex:0];
            [arguments setAddress:added.gpuAddress + i * 16 atIndex:2];
            [arguments setTexture:images[i % 8].gpuResourceID atIndex:3];
            [arguments setSamplerState:samplers[i / 8 % 2].gpuResourceID atIndex:1];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        }
        [encoder endEncoding];
    });
    expectPixels(image, @"tiles", ^Color(int x, int y) {
        Color color = tileColor(x, y);
        if (y / 8 % 2 == 0) color[0] += float(x / 8 + 1);
        return color;
    });
}

CASE("metal4.order") {
    // Nothing waits unless it is told to, by each of the ways there are: within an encoder, before and after one, by a fence, between
    // commits, and between copies and dispatches.
    for (int round = 0; round < 20; round++) {
        id<MTLBuffer> word = used(buffer(4)), copy = used(buffer(4));
        id<MTLFence> fence = [device newFence];
        run(^(id<MTL4CommandBuffer> commands) {
            id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
            append(encoder, word, 1);
            [encoder barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
            append(encoder, word, 2);
            [encoder barrierAfterStages:MTLStageDispatch beforeQueueStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
            [encoder endEncoding];
            encoder = [commands computeCommandEncoder];
            append(encoder, word, 3);
            [encoder updateFence:fence afterEncoderStages:MTLStageDispatch];
            [encoder endEncoding];
            encoder = [commands computeCommandEncoder];
            [encoder waitForFence:fence beforeEncoderStages:MTLStageDispatch];
            append(encoder, word, 4);
            [encoder endEncoding];
            appendNext(commands, word, 5);
        });
        run(^(id<MTL4CommandBuffer> commands) {
            appendNext(commands, word, 6);
            id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
            [encoder barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
            [encoder copyFromBuffer:word sourceOffset:0 toBuffer:copy destinationOffset:0 size:4];
            [encoder barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
            append(encoder, copy, 7);
            [encoder endEncoding];
        });
        require(*contents<uint32_t>(word) == 123456 && *contents<uint32_t>(copy) == 1234567, @"round %d: they ran as %u and %u", round,
                *contents<uint32_t>(word), *contents<uint32_t>(copy));
    }
}

CASE("metal4.order-of-passes") {
    // A slow picture, read by the vertices of the next pass, whose picture is copied out.
    id<MTLRenderPipelineState> paint = made(render4(library(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f(float4 position [[position]], constant float &value [[buffer(0)]]) {
    float spun = position.x;
    for (uint i = 0; i < 300; i++) spun = fract(spun * 1.37 + 0.1);
    return float4(value, spun < 2, 0, 1);
}
)metal")));
    id<MTLRenderPipelineState> show = made(render4(library(@R"metal(
struct Out { float4 position [[position]]; float4 color [[flat]]; };
vertex Out v(uint id [[vertex_id]], texture2d<float> image [[texture(0)]]) { return {cover(id), image.read(uint2(255, 255))}; }
fragment float4 f(Out in [[stage_in]]) { return in.color; }
)metal")));
    id<MTLTexture> slow = used(target(256, 256)), next = used(target(64, 64));
    id<MTLBuffer> value = used(buffer(4)), out = used(buffer(64 * 64 * 16));
    for (int round = 0; round < 20; round++) {
        *contents<float>(value) = float(round + 1);
        run(^(id<MTL4CommandBuffer> commands) {
            id<MTL4ArgumentTable> arguments = table(1, 1);
            [arguments setAddress:value.gpuAddress atIndex:0];
            [arguments setTexture:slow.gpuResourceID atIndex:0];
            id<MTL4RenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:onto(slow)];
            [encoder setRenderPipelineState:paint];
            [encoder setArgumentTable:arguments atStages:MTLRenderStageFragment];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder barrierAfterStages:MTLStageFragment beforeQueueStages:MTLStageVertex visibilityOptions:MTL4VisibilityOptionDevice];
            [encoder endEncoding];
            encoder = [commands renderCommandEncoderWithDescriptor:onto(next)];
            [encoder setRenderPipelineState:show];
            [encoder setArgumentTable:arguments atStages:MTLRenderStageVertex];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
            id<MTL4ComputeCommandEncoder> copying = [commands computeCommandEncoder];
            [copying barrierAfterQueueStages:MTLStageFragment beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
            [copying copyFromTexture:next sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(64, 64, 1)
                            toBuffer:out destinationOffset:0 destinationBytesPerRow:1024 destinationBytesPerImage:65536];
            [copying endEncoding];
        });
        const Color last = contents<Color>(out)[4095];
        require(last == (Color{float(round + 1), 1, 0, 1}), @"round %d: the copy has %@", round, text(last));
    }
}

CASE("metal4.events") {
    // Queues of both kinds take turns on one word, told by an event alone, which the CPU holds back at first.
    id<MTL4CommandQueue> other = [device newMTL4CommandQueue];
    [other addResidencySet:metal4().resident];
    id<MTLSharedEvent> turn = [device newSharedEvent];
    id<MTLBuffer> word = used(buffer(4));
    id<MTL4CommandQueue> queues[] = {metal4().queue, other};
    for (uint64_t i = 0; i < 8; i++) {
        if (i % 3 == 2) {
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            [commands encodeWaitForEvent:turn value:i + 1];
            multiplyAdd(commands, word, 10, uint32_t(i + 1));
            [commands encodeSignalEvent:turn value:i + 2];
            [commands commit];
            continue;
        }
        id<MTL4CommandQueue> its = queues[i % 2];
        id<MTL4CommandBuffer> commands = recorded(^(id<MTL4CommandBuffer> into) { appendNext(into, word, uint32_t(i + 1)); });
        [its waitForEvent:turn value:i + 1];
        [its commit:&commands count:1];
        [its signalEvent:turn value:i + 2];
    }
    usleep(20000);
    expect(!*contents<uint32_t>(word), @"work ran before the event it waits for");
    turn.signaledValue = 1;
    require([turn waitUntilSignaledValue:9 timeoutMS:10000], @"the last turn never comes; the word is %u", *contents<uint32_t>(word));
    expect(*contents<uint32_t>(word) == 12345678, @"they took turns as %u", *contents<uint32_t>(word));
}

CASE("metal4.frames-in-flight") {
    // One command buffer for all frames, and three allocators, each reset once the GPU has done the frame before the last two.
    id<MTL4CommandAllocator> allocators[] = {[device newCommandAllocator], [device newCommandAllocator], [device newCommandAllocator]};
    id<MTL4CommandBuffer> commands = [device newCommandBuffer];
    id<MTLSharedEvent> frames = [device newSharedEvent];
    id<MTLComputePipelineState> state = made(named(library(@"kernel void run(device uint *word [[buffer(0)]]) { *word += 1; }"), @"run"));
    id<MTLBuffer> word = used(buffer(4));
    id<MTL4ArgumentTable> arguments = table(1);
    [arguments setAddress:word.gpuAddress atIndex:0];
    for (uint64_t frame = 1; frame <= 600; frame++) {
        if (frame > 3) require([frames waitUntilSignaledValue:frame - 3 timeoutMS:5000], @"frame %llu never ends", frame - 3);
        [allocators[frame % 3] reset];
        [commands beginCommandBufferWithAllocator:allocators[frame % 3]];
        id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
        [encoder setComputePipelineState:state];
        [encoder setArgumentTable:arguments];
        [encoder dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
        [commands endCommandBuffer];
        [metal4().queue commit:&commands count:1];
        [metal4().queue signalEvent:frames value:frame];
    }
    require([frames waitUntilSignaledValue:600 timeoutMS:5000], @"the last frame never ends");
    expect(*contents<uint32_t>(word) == 600, @"%u of 600 frames took effect", *contents<uint32_t>(word));
}

CASE("metal4.feedback") {
    // For a commit of several command buffers once to each handler, on the queue the program names, in the order of the commits.
    static char key;
    MTL4CommandQueueDescriptor *descriptor = [MTL4CommandQueueDescriptor new];
    descriptor.label = @"with feedback";
    dispatch_queue_t mine = dispatch_queue_create("feedback", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_set_specific(mine, &key, &key, nullptr);
    descriptor.feedbackQueue = mine;
    CFBridgingRetain(mine);                            // the descriptor releases it, but never retained it (27.3.1)
    NSError *error;
    id<MTL4CommandQueue> asked = [device newMTL4CommandQueueWithDescriptor:descriptor error:&error];
    require(asked, @"no queue: %@", error);
    expect([asked.label isEqualToString:@"with feedback"], @"the queue is called %@", asked.label);
    [asked addResidencySet:metal4().resident];
    id<MTLBuffer> word = used(buffer(4));
    dispatch_group_t group = dispatch_group_create();
    __block int calls = 0;
    __block double latest = 0;
    for (int i = 0; i < 50; i++) {
        std::vector<id<MTL4CommandBuffer>> three;
        for (uint32_t digit = 1; digit <= 3; digit++) three.push_back(recorded(^(id<MTL4CommandBuffer> commands) { appendNext(commands, word, digit); }));
        MTL4CommitOptions *options = [MTL4CommitOptions new];
        for (int handler = 0; handler < 2; handler++) {
            dispatch_group_enter(group);
            [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
                if (dispatch_get_specific(&key) != &key) mismatch(@"a handler is not on the program's queue");
                if (feedback.error) mismatch(@"the commit fails: %@", feedback.error);
                if (calls++ / 2 != i) mismatch(@"commit %d is told out of order", i);
                if (feedback.GPUStartTime < latest - 1e-3 * !handler || feedback.GPUEndTime <= feedback.GPUStartTime)
                    mismatch(@"commit %d ran from %f to %f, the one before until %f", i, feedback.GPUStartTime, feedback.GPUEndTime, latest);
                if (handler) latest = feedback.GPUEndTime - 1;
                dispatch_group_leave(group);
            }];
        }
        [asked commit:three.data() count:3 options:options];
    }
    dispatch_group_enter(group);
    MTL4CommitOptions *nothing = [MTL4CommitOptions new];
    [nothing addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
        if (feedback.error) mismatch(@"a commit of nothing fails: %@", feedback.error);
        if (calls++ != 100) mismatch(@"a commit of nothing is told out of order");
        dispatch_group_leave(group);
    }];
    const id<MTL4CommandBuffer> none[1] = {};
    [asked commit:none count:0 options:nothing];
    require(!dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)), @"only %d of 101 calls came", calls);
}

CASE("metal4.pass-in-parts") {
    // One pass of several encoders, in one command buffer and across three of a commit: cleared once, its samples never in memory, and
    // resolved at the end.
    id<MTLLibrary> functions = library(tiles);
    MTL4RenderPipelineDescriptor *descriptor = render4(functions);
    descriptor.rasterSampleCount = 4;
    id<MTLRenderPipelineState> state = made(descriptor);
    descriptor.vertexFunctionDescriptor = named(library(@"vertex float4 v(uint id [[vertex_id]]) { return cover(id, 0.7); }"), @"v");
    descriptor.fragmentFunctionDescriptor = named(library(@"fragment float4 f() { return float4(7, 8, 9, 10); }"), @"f");
    id<MTLRenderPipelineState> rest = made(descriptor);
    id<MTLComputePipelineState> produce = made(named(library(@R"metal(
kernel void run(device float4 *values [[buffer(0)]], uint at [[thread_position_in_grid]]) { values[at] = float4(at, at * 3, 1, 1); }
)metal"), @"run"));
    MTLTextureDescriptor *samples = textureDescriptor(MTLPixelFormatRGBA32Float, 64, 64, MTLTextureUsageRenderTarget);
    samples.textureType = MTLTextureType2DMultisample;
    samples.sampleCount = 4;
    samples.storageMode = MTLStorageModeMemoryless;
    id<MTLTexture> colors = texture(samples);
    samples.pixelFormat = MTLPixelFormatDepth32Float;
    id<MTLTexture> depth = texture(samples);
    id<MTLDepthStencilState> nearer = depthTest(MTLCompareFunctionLess, true);
    for (bool across : {false, true}) {
        id<MTLTexture> image = used(target(64, 64));
        id<MTLBuffer> values = used(buffer(64 * 16)), out = used(buffer(64 * 64 * 16));
        MTL4RenderPassDescriptor *pass = onto(colors);
        pass.colorAttachments[0].resolveTexture = image;
        pass.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        pass.depthAttachment.texture = depth;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTL4ArgumentTable> arguments = table(1);
        [arguments setAddress:values.gpuAddress atIndex:0];
        void (^before)(id<MTL4CommandBuffer>) = ^(id<MTL4CommandBuffer> commands) {
            id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
            [encoder setComputePipelineState:produce];
            [encoder setArgumentTable:arguments];
            [encoder dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [encoder endEncoding];
        };
        void (^part)(id<MTL4CommandBuffer>, int) = ^(id<MTL4CommandBuffer> commands, int which) {
            const MTL4RenderEncoderOptions options = (which ? MTL4RenderEncoderOptionResuming : 0) | (which < 2 ? MTL4RenderEncoderOptionSuspending : 0);
            id<MTL4RenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass options:options];
            if (!which) [encoder barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageVertex visibilityOptions:MTL4VisibilityOptionDevice];
            [encoder setDepthStencilState:nearer];
            [encoder setArgumentTable:arguments atStages:MTLRenderStageVertex];
            [encoder setRenderPipelineState:which < 2 ? state : rest];
            if (which < 2) [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:16 baseInstance:NSUInteger(which * 32)];
            else [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
        };
        void (^after)(id<MTL4CommandBuffer>) = ^(id<MTL4CommandBuffer> commands) {
            id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
            [encoder barrierAfterQueueStages:MTLStageFragment beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
            [encoder copyFromTexture:image sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(64, 64, 1)
                            toBuffer:out destinationOffset:0 destinationBytesPerRow:1024 destinationBytesPerImage:65536];
            [encoder endEncoding];
        };
        if (across)
            commit({recorded(^(id<MTL4CommandBuffer> commands) { before(commands); part(commands, 0); }),
                    recorded(^(id<MTL4CommandBuffer> commands) { part(commands, 1); }),
                    recorded(^(id<MTL4CommandBuffer> commands) { part(commands, 2); after(commands); })});
        else
            run(^(id<MTL4CommandBuffer> commands) {
                before(commands);
                for (int which = 0; which < 3; which++) part(commands, which);
                after(commands);
            });
        const Color *first = contents<Color>(out);
        expectPixels({first, first + 4096}, 64, across ? @"across command buffers" : @"in one command buffer", ^Color(int x, int y) {
            return y / 8 % 4 < 2 ? tileColor(x, y) : Color{7, 8, 9, 10};
        });
    }
}

CASE("metal4.timestamps") {
    MTL4CounterHeapDescriptor *descriptor = [MTL4CounterHeapDescriptor new];
    descriptor.type = MTL4CounterHeapTypeTimestamp;
    descriptor.count = 8;
    metal4();
    NSError *error;
    id<MTL4CounterHeap> heap = [device newCounterHeapWithDescriptor:descriptor error:&error];
    require(heap && heap.count == 8, @"no heap of eight: %@", error);
    expect([device sizeOfCounterHeapEntry:MTL4CounterHeapTypeTimestamp] == 8, @"an entry has %lu bytes",
           [device sizeOfCounterHeapEntry:MTL4CounterHeapTypeTimestamp]);
    const double frequency = double([device queryTimestampFrequency]);
    id<MTLBuffer> word = used(buffer(4)), out = used(buffer(64));
    id<MTLRenderPipelineState> state = made(render4(library(tiles)));
    id<MTLTexture> image = used(target(64, 64));
    id<MTLBuffer> values = usedBuffer(tileColors());
    id<MTL4ArgumentTable> arguments = table(1);
    [arguments setAddress:values.gpuAddress atIndex:0];
    [heap invalidateCounterRange:NSMakeRange(0, 8)];
    MTLTimestamp cpuBefore, gpuBefore, cpuAfter, gpuAfter;
    [device sampleTimestamps:&cpuBefore gpuTimestamp:&gpuBefore];
    run(^(id<MTL4CommandBuffer> commands) {
        [commands writeTimestampIntoHeap:heap atIndex:0];
        id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        append(encoder, word, 1);
        [encoder writeTimestampWithGranularity:MTL4TimestampGranularityPrecise intoHeap:heap atIndex:1];
        [encoder endEncoding];
        id<MTL4RenderCommandEncoder> drawing = [commands renderCommandEncoderWithDescriptor:onto(image)];
        [drawing barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageVertex visibilityOptions:MTL4VisibilityOptionNone];
        [drawing setRenderPipelineState:state];
        [drawing setArgumentTable:arguments atStages:MTLRenderStageVertex];
        [drawing drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:64];
        [drawing writeTimestampWithGranularity:MTL4TimestampGranularityPrecise afterStage:MTLRenderStageFragment intoHeap:heap atIndex:2];
        [drawing endEncoding];
        [commands writeTimestampIntoHeap:heap atIndex:3];
        [commands resolveCounterHeap:heap withRange:NSMakeRange(1, 4) intoBuffer:MTL4BufferRangeMake(out.gpuAddress + 8, 32) waitFence:nil
                         updateFence:nil];
    });
    [device sampleTimestamps:&cpuAfter gpuTimestamp:&gpuAfter];
    NSData *all = [heap resolveCounterRange:NSMakeRange(0, 8)];
    require(all.length == 64, @"the CPU gets %lu bytes", all.length);
    const uint64_t *times = static_cast<const uint64_t *>(all.bytes), *resolved = contents<uint64_t>(out);
    expect(gpuBefore <= times[0] && times[0] < times[1] && times[1] <= times[2] && times[2] <= times[3] && times[3] <= gpuAfter,
           @"between %llu and %llu came %llu, %llu, %llu, %llu", gpuBefore, gpuAfter, times[0], times[1], times[2], times[3]);
    expect(!times[4] && !times[7], @"entries nobody wrote are %llu and %llu", times[4], times[7]);
    expect(!resolved[0] && !memcmp(resolved + 1, times + 1, 32), @"the GPU copies %llu, %llu, %llu, %llu", resolved[1], resolved[2], resolved[3],
           resolved[4]);
    const double gpu = double(gpuAfter - gpuBefore) / frequency, cpu = double(cpuAfter - cpuBefore) / 1e9;
    expect(fabs(gpu - cpu) < 0.05 * cpu + 1e-4, @"%g s of the CPU are %g s of the GPU, at %g Hz", cpu, gpu, frequency);
}

CASE("metal4.arguments-from-the-gpu") {
    // Draws and dispatches whose counts a kernel has written, and commands kept in a buffer.
    id<MTLLibrary> functions = library(@R"metal(
kernel void run(device uint *out [[buffer(0)]]) {
    const uint draw[] = {4, 16, 0, 0}, indexed[] = {4, 16, 2, 0, 16}, groups[] = {2, 3, 1};
    for (uint i = 0; i < 4; i++) out[i] = draw[i];
    for (uint i = 0; i < 5; i++) out[4 + i] = indexed[i];
    for (uint i = 0; i < 3; i++) out[9 + i] = groups[i];
}
kernel void count(device atomic_uint *sum [[buffer(0)]]) { atomic_fetch_add_explicit(sum, 1, memory_order_relaxed); }
)metal");
    id<MTLComputePipelineState> write = made(named(functions, @"run")), count = made(named(functions, @"count"));
    MTL4RenderPipelineDescriptor *descriptor = render4(library(tiles));
    descriptor.supportIndirectCommandBuffers = MTL4IndirectCommandBufferSupportStateEnabled;
    id<MTLRenderPipelineState> state = made(descriptor);
    id<MTLBuffer> counts = used(buffer(48)), sum = used(buffer(4)), values = usedBuffer(tileColors());
    id<MTLBuffer> indices = usedBuffer(std::vector<uint16_t>{9, 9, 0, 1, 2, 3, 0, 0});
    MTLIndirectCommandBufferDescriptor *kept = [MTLIndirectCommandBufferDescriptor new];
    kept.commandTypes = MTLIndirectCommandTypeDraw;
    kept.maxVertexBufferBindCount = 1;
    id<MTLIndirectCommandBuffer> commandsKept = used([device newIndirectCommandBufferWithDescriptor:kept maxCommandCount:4 options:0]);
    for (NSUInteger i = 0; i < 4; i++) {
        id<MTLIndirectRenderCommand> command = [commandsKept indirectRenderCommandAtIndex:i];
        [command setRenderPipelineState:state];
        [command setVertexBuffer:values offset:0 atIndex:0];
        [command drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:8 baseInstance:32 + i * 8];
    }
    id<MTLBuffer> range = usedBuffer(std::vector<uint32_t>{2, 2});
    id<MTLTexture> image = used(target(64, 64));
    run(^(id<MTL4CommandBuffer> commands) {
        id<MTL4ArgumentTable> arguments = table(1);
        [arguments setAddress:counts.gpuAddress atIndex:0];
        id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setArgumentTable:arguments];
        [encoder setComputePipelineState:write];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
        [arguments setAddress:sum.gpuAddress atIndex:0];
        [encoder setComputePipelineState:count];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 2, 1)];      // the barrier is for the next as well
        [encoder dispatchThreadgroupsWithIndirectBuffer:counts.gpuAddress + 36 threadsPerThreadgroup:MTLSizeMake(4, 2, 1)];
        [encoder endEncoding];
        id<MTL4RenderCommandEncoder> drawing = [commands renderCommandEncoderWithDescriptor:onto(image)];
        [drawing barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageVertex visibilityOptions:MTL4VisibilityOptionDevice];
        [arguments setAddress:values.gpuAddress atIndex:0];
        [drawing setArgumentTable:arguments atStages:MTLRenderStageVertex];
        [drawing setRenderPipelineState:state];
        [drawing drawPrimitives:MTLPrimitiveTypeTriangleStrip indirectBuffer:counts.gpuAddress];
        [drawing drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexType:MTLIndexTypeUInt16 indexBuffer:indices.gpuAddress
                     indexBufferLength:indices.length indirectBuffer:counts.gpuAddress + 16];
        [drawing executeCommandsInBuffer:commandsKept withRange:NSMakeRange(0, 2)];
        [drawing executeCommandsInBuffer:commandsKept indirectBuffer:range.gpuAddress];
        [drawing endEncoding];
    });
    expect(*contents<uint32_t>(sum) == 56, @"%u threads ran, not 56", *contents<uint32_t>(sum));
    expectPixels(image, @"tiles", ^Color(int x, int y) { return tileColor(x, y); });
}

CASE("metal4.threads-from-the-gpu") {
    // Three grids, one of them empty, and the threadgroups they are cut into, as a kernel writes them. Pipelines are not asked for this ahead.
    id<MTLLibrary> functions = library(@R"metal(
struct Arguments { packed_uint3 threads, size; };
kernel void run(device Arguments *out [[buffer(0)]]) {
    out[1] = {packed_uint3(33, 5, 2), packed_uint3(8, 4, 1)};
    out[2] = {packed_uint3(0, 7, 1), packed_uint3(4, 1, 1)};
    out[3] = {packed_uint3(48, 1, 3), packed_uint3(16, 1, 3)};
}
struct Told { uint3 grid, groups, size, last; float4 color; atomic_uint threads, wrong; };
kernel void tell(device Told &out [[buffer(0)]], texture2d<float> image [[texture(0)]], threadgroup uint *numbers [[threadgroup(2)]],
                 uint3 at [[thread_position_in_grid]], uint3 grid [[threads_per_grid]], uint3 groups [[threadgroups_per_grid]],
                 uint3 size [[dispatch_threads_per_threadgroup]], uint3 group [[threadgroup_position_in_grid]],
                 uint local [[thread_index_in_threadgroup]], uint3 mine [[threads_per_threadgroup]]) {
    const uint count = mine.x * mine.y * mine.z;
    threadgroup uint own[48];
    own[local] = local + 7;
    numbers[local] = local * 3;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    const uint other = count - 1 - local;
    if (own[other] != other + 7 || numbers[other] != other * 3) atomic_fetch_add_explicit(&out.wrong, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&out.threads, 1, memory_order_relaxed);
    if (any(at != grid - 1)) return;
    out.grid = grid;
    out.groups = groups;
    out.size = size;
    out.last = group;
    out.color = image.read(uint2(0, 0));
}
)metal");
    id<MTLComputePipelineState> write = made(named(functions, @"run")), tell = made(named(functions, @"tell"));
    struct Told {
        simd_uint3 grid, groups, size, last;
        simd_float4 color;
        uint32_t threads, wrong;
    };
    id<MTLBuffer> grids = used(buffer(4 * 24, MTLResourceStorageModePrivate)), told = used(buffer(3 * 256));
    id<MTLTexture> image = used(texture(textureDescriptor(MTLPixelFormatRGBA32Float, 1, 1)));
    const Color color = {2, 3, 4, 5};
    fill(image, &color, sizeof color);
    run(^(id<MTL4CommandBuffer> commands) {
        id<MTL4ArgumentTable> arguments = table(1, 1);
        [arguments setAddress:grids.gpuAddress atIndex:0];
        [arguments setTexture:image.gpuResourceID atIndex:0];
        id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setArgumentTable:arguments];
        [encoder setComputePipelineState:write];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
        [encoder setComputePipelineState:tell];
        [encoder setThreadgroupMemoryLength:192 atIndex:2];
        for (NSUInteger i = 0; i < 3; i++) {
            [arguments setAddress:told.gpuAddress + i * 256 atIndex:0];
            [encoder dispatchThreadsWithIndirectBuffer:grids.gpuAddress + (i + 1) * 24];
        }
        [encoder endEncoding];
    });
    const Told wanted[] = {{{33, 5, 2}, {5, 2, 2}, {8, 4, 1}, {4, 1, 1}, {2, 3, 4, 5}, 330, 0}, {},
                           {{48, 1, 3}, {3, 1, 1}, {16, 1, 3}, {2, 0, 0}, {2, 3, 4, 5}, 144, 0}};
    for (NSUInteger i = 0; i < 3; i++) {
        const Told &got = *reinterpret_cast<const Told *>(contents<char>(told) + i * 256), &want = wanted[i];
        const auto same = [](simd_uint3 a, simd_uint3 b) { return simd_all(a == b); };
        expect(got.threads == want.threads && !got.wrong, @"grid %lu has %u threads, not %u, and %u found another's number in threadgroup memory", i,
               got.threads, want.threads, got.wrong);
        expect(same(got.grid, want.grid) && same(got.groups, want.groups) && same(got.size, want.size) && same(got.last, want.last),
               @"grid %lu is told as (%u %u %u) in (%u %u %u) groups of (%u %u %u), the last (%u %u %u)", i, got.grid.x, got.grid.y, got.grid.z,
               got.groups.x, got.groups.y, got.groups.z, got.size.x, got.size.y, got.size.z, got.last.x, got.last.y, got.last.z);
        expect(simd_all(got.color == want.color), @"grid %lu reads another texture", i);
    }
}

CASE("metal4.copies") {
    // Between buffers and textures, with levels made on the way, all in one encoder that also dispatches.
    constexpr NSUInteger row = 64 * 4;
    std::vector<uint32_t> pixels(64 * 64);
    for (size_t i = 0; i < pixels.size(); i++) pixels[i] = 0xff000000 | uint32_t(i / 64 / 2 * 16 + i % 64 / 2);     // the same in blocks of 2 x 2
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatRGBA8Unorm, 64, 64, anyUse);
    descriptor.mipmapLevelCount = 3;
    id<MTLTexture> leveled = used(texture(descriptor)), small = used(target(32, 32, MTLPixelFormatRGBA8Unorm));
    id<MTLBuffer> source = usedBuffer(pixels), middle = used(buffer(row * 32)), out = used(buffer(row * 32));
    id<MTLComputePipelineState> invert = made(named(library(@R"metal(
kernel void run(const device uint *from [[buffer(0)]], device uint *to [[buffer(1)]], uint at [[thread_position_in_grid]]) { to[at] = ~from[at]; }
)metal"), @"run"));
    id<MTL4ArgumentTable> arguments = table(2);
    [arguments setAddress:middle.gpuAddress atIndex:0];
    [arguments setAddress:out.gpuAddress atIndex:1];
    run(^(id<MTL4CommandBuffer> commands) {
        id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        void (^then)(MTLStages) = ^(MTLStages next) {
            [encoder barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:next visibilityOptions:MTL4VisibilityOptionDevice];
        };
        [encoder fillBuffer:middle range:NSMakeRange(0, middle.length) value:0x5a];
        [encoder copyFromBuffer:source sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:row * 64 sourceSize:MTLSizeMake(64, 64, 1)
                      toTexture:leveled destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        then(MTLStageBlit);
        [encoder generateMipmapsForTexture:leveled];
        then(MTLStageBlit);
        [encoder copyFromTexture:leveled sourceSlice:0 sourceLevel:1 toTexture:small destinationSlice:0 destinationLevel:0 sliceCount:1 levelCount:1];
        then(MTLStageBlit);
        [encoder copyFromTexture:small sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(32, 32, 1)
                        toBuffer:middle destinationOffset:0 destinationBytesPerRow:128 destinationBytesPerImage:128 * 32];
        then(MTLStageDispatch);
        [encoder setComputePipelineState:invert];
        [encoder setArgumentTable:arguments];
        [encoder dispatchThreads:MTLSizeMake(2048, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [encoder endEncoding];
    });
    for (uint32_t i = 0; i < 2048; i++) {
        const uint32_t want = i < 1024 ? ~(0xff000000 | (i / 32 * 16 + i % 32)) : ~0x5a5a5a5au, got = contents<uint32_t>(out)[i];
        require(got == want, @"word %u is %#x, not %#x", i, got, want);
    }
}

CASE("metal4.compiler") {
    // Functions named, specialized, stitched and linked; pipelines that say what they take; and the same made while the program goes on.
    id<MTL4Compiler> compiler = metal4().compiler;
    NSError *error;
    MTL4LibraryDescriptor *source = [MTL4LibraryDescriptor new];
    source.source = @R"metal(
#include <metal_stdlib>
using namespace metal;
constant uint factor [[function_constant(0)]];
[[visible]] uint shared(uint a, uint b);
[[stitchable]] uint plus(uint a, uint b) { return a + b; }
[[stitchable]] uint times(uint a, uint b) { return a * b; }
kernel void run(device uint *out [[buffer(1)]]) { *out = shared(2, 3) * factor; }
)metal";
    source.name = @"mine";
    id<MTLLibrary> functions = [compiler newLibraryWithDescriptor:source error:&error];
    require(functions, @"no library: %@", error);
    MTL4SpecializedFunctionDescriptor *special = [MTL4SpecializedFunctionDescriptor new];
    special.functionDescriptor = named(functions, @"run");
    special.constantValues = [MTLFunctionConstantValues new];
    const uint32_t factor = 100;
    [special.constantValues setConstantValue:&factor type:MTLDataTypeUInt atIndex:0];
    MTLFunctionStitchingInputNode *x = [[MTLFunctionStitchingInputNode alloc] initWithArgumentIndex:0];
    MTLFunctionStitchingInputNode *y = [[MTLFunctionStitchingInputNode alloc] initWithArgumentIndex:1];
    MTLFunctionStitchingFunctionNode *sum = [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"plus" arguments:@[x, y] controlDependencies:@[]];
    MTLFunctionStitchingFunctionNode *product = [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"times" arguments:@[sum, y]
                                                                                   controlDependencies:@[]];
    MTL4StitchedFunctionDescriptor *stitched = [MTL4StitchedFunctionDescriptor new];
    stitched.functionGraph = [[MTLFunctionStitchingGraph alloc] initWithFunctionName:@"shared" nodes:@[sum] outputNode:product attributes:@[]];
    stitched.functionDescriptors = @[named(functions, @"plus"), named(functions, @"times")];
    MTL4ComputePipelineDescriptor *descriptor = [MTL4ComputePipelineDescriptor new];
    descriptor.computeFunctionDescriptor = special;
    descriptor.staticLinkingDescriptor.privateFunctionDescriptors = @[stitched];
    if (!descriptor.staticLinkingDescriptor.privateFunctionDescriptors) {
        MTL4StaticLinkingDescriptor *links = [MTL4StaticLinkingDescriptor new];
        links.privateFunctionDescriptors = @[stitched];
        descriptor.staticLinkingDescriptor = links;
    }
    descriptor.options = [MTL4PipelineOptions new];
    descriptor.options.shaderReflection = MTL4ShaderReflectionBindingInfo;
    __block id<MTLComputePipelineState> later;
    __block NSError *why;
    id<MTL4CompilerTask> task = [compiler newComputePipelineStateWithDescriptor:descriptor compilerTaskOptions:nil
                                                              completionHandler:^(id<MTLComputePipelineState> state, NSError *problem) {
        later = state;
        why = problem;
    }];
    require(task && task.compiler == compiler, @"no task of the compiler");
    [task waitUntilCompleted];
    require(later, @"the task ends without a pipeline: %@", why);
    expect(task.status == MTL4CompilerTaskStatusFinished, @"a finished task has the status %ld", task.status);
    id<MTLComputePipelineState> now = [compiler newComputePipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:&error];
    require(now, @"no pipeline: %@", error);
    expect(now.reflection.bindings.count == 1 && now.reflection.bindings[0].index == 1 && [now.reflection.bindings[0].name isEqualToString:@"out"],
           @"it says it takes %@", now.reflection.bindings);
    id<MTLBuffer> out = used(buffer(8));
    run(^(id<MTL4CommandBuffer> commands) {
        id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        id<MTL4ArgumentTable> arguments = table(2);
        [encoder setArgumentTable:arguments];
        for (id<MTLComputePipelineState> state in @[now, later]) {
            [arguments setAddress:out.gpuAddress + (state == later) * 4 atIndex:1];
            [encoder setComputePipelineState:state];
            [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        }
        [encoder endEncoding];
    });
    expect(contents<uint32_t>(out)[0] == 1500 && contents<uint32_t>(out)[1] == 1500, @"they give %u and %u", contents<uint32_t>(out)[0],
           contents<uint32_t>(out)[1]);
    descriptor.computeFunctionDescriptor = named(functions, @"missing");
    expect(![compiler newComputePipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:&error] && error.localizedDescription.length,
           @"a pipeline of a function that is not there");
}

CASE("metal4.dynamic-libraries") {
    if (!device.supportsDynamicLibraries) refused(@"supportsDynamicLibraries is NO");
    MTLCompileOptions *options = [MTLCompileOptions new];
    options.libraryType = MTLLibraryTypeDynamic;
    options.installName = [NSTemporaryDirectory() stringByAppendingPathComponent:@"thirds.metallib"];
    NSError *error;
    id<MTLDynamicLibrary> thirds = [metal4().compiler newDynamicLibrary:library(@R"metal(
extern uint third(uint x);
uint third(uint x) { return x / 3; }
)metal", options) error:&error];
    require(thirds, @"no dynamic library: %@", error);
    require([thirds serializeToURL:[NSURL fileURLWithPath:options.installName] error:&error], @"it is not written: %@", error);
    MTLCompileOptions *importing = [MTLCompileOptions new];
    importing.libraries = @[thirds];
    id<MTLLibrary> functions = library(@R"metal(
extern uint third(uint x);
kernel void run(device uint *out [[buffer(0)]]) { *out = third(100); }
)metal", importing);
    options.installName = [NSTemporaryDirectory() stringByAppendingPathComponent:@"other-thirds.metallib"];
    __block id<MTLDynamicLibrary> other;
    id<MTL4CompilerTask> task = [metal4().compiler newDynamicLibrary:library(@R"metal(
extern uint third(uint x);
uint third(uint x) { return x * 3; }
)metal", options) completionHandler:^(id<MTLDynamicLibrary> made, NSError *) { other = made; }];
    [task waitUntilCompleted];
    require(other, @"the task ends without a dynamic library");
    MTL4ComputePipelineDescriptor *descriptor = [MTL4ComputePipelineDescriptor new];
    descriptor.computeFunctionDescriptor = named(functions, @"run");
    MTL4PipelineStageDynamicLinkingDescriptor *inFront = [MTL4PipelineStageDynamicLinkingDescriptor new];
    inFront.preloadedLibraries = @[other];
    id<MTLBuffer> out = used(buffer(8));
    std::array<id<MTLComputePipelineState>, 2> states;
    for (int i = 0; i < 2; i++) {
        states[i] = [metal4().compiler newComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:i ? inFront : nil
                                                         compilerTaskOptions:nil error:&error];
        require(states[i], @"no pipeline: %@", error);
    }
    run(^(id<MTL4CommandBuffer> commands) {
        id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        id<MTL4ArgumentTable> arguments = table(1);
        [encoder setArgumentTable:arguments];
        for (int i = 0; i < 2; i++) {
            [arguments setAddress:out.gpuAddress + i * 4 atIndex:0];
            [encoder setComputePipelineState:states[i]];
            [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        }
        [encoder endEncoding];
    });
    expect(contents<uint32_t>(out)[0] == 33 && contents<uint32_t>(out)[1] == 300, @"they give %u and %u", contents<uint32_t>(out)[0],
           contents<uint32_t>(out)[1]);
}

CASE("metal4.pipelines-finished-later") {
    // One pipeline without its attachment, and from it two with one: different formats, blending and masks.
    MTL4RenderPipelineDescriptor *descriptor = render4(library(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f() { return float4(0.5, 0.25, 1, 0.5); }
)metal"), MTLPixelFormatUnspecialized);
    descriptor.colorAttachments[0].blendingState = MTL4BlendStateUnspecialized;
    descriptor.colorAttachments[0].writeMask = MTLColorWriteMaskUnspecialized;
    id<MTLRenderPipelineState> open = made(descriptor);
    MTL4RenderPipelineDescriptor *rest = (MTL4RenderPipelineDescriptor *)[open newRenderPipelineDescriptorForSpecialization];
    require(rest, @"the pipeline has no descriptor to specialize it with");
    auto draw = [&](MTLPixelFormat format, NSString *what, Color want, void (^configure)(MTL4RenderPipelineColorAttachmentDescriptor *)) {
        rest.colorAttachments[0].pixelFormat = format;
        configure(rest.colorAttachments[0]);
        NSError *error;
        id<MTLRenderPipelineState> state = [metal4().compiler newRenderPipelineStateBySpecializationWithDescriptor:rest pipeline:open error:&error];
        require(state, @"%@: no pipeline: %@", what, error);
        id<MTLTexture> image = used(target(16, 16, format));
        run(^(id<MTL4CommandBuffer> commands) {
            id<MTL4RenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:onto(image, MTLClearColorMake(1, 1, 0, 1))];
            [encoder setRenderPipelineState:state];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
        });
        expectPixels(image, what, ^Color(int, int) { return want; }, 0.003f);
    };
    draw(MTLPixelFormatRGBA32Float, @"blended", {0.75f, 0.625f, 0.5f, 0.75f}, ^(MTL4RenderPipelineColorAttachmentDescriptor *one) {
        one.blendingState = MTL4BlendStateEnabled;
        one.sourceRGBBlendFactor = one.sourceAlphaBlendFactor = MTLBlendFactorSourceAlpha;
        one.destinationRGBBlendFactor = one.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        one.writeMask = MTLColorWriteMaskAll;
    });
    draw(MTLPixelFormatRGBA8Unorm, @"masked", {0.5f, 1, 0, 1}, ^(MTL4RenderPipelineColorAttachmentDescriptor *one) {
        one.blendingState = MTL4BlendStateDisabled;
        one.writeMask = MTLColorWriteMaskRed;
    });
    // Only the blending is open; what is said of the rest does not count, and what nobody says has its default.
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    descriptor.colorAttachments[0].writeMask = MTLColorWriteMaskRed;
    descriptor.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    descriptor.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorUnspecialized;
    open = made(descriptor);
    rest = [MTL4RenderPipelineDescriptor new];
    draw(MTLPixelFormatRGBA8Unorm, @"blended alone", {0.25f, 1, 0, 1}, ^(MTL4RenderPipelineColorAttachmentDescriptor *one) {
        one.blendingState = MTL4BlendStateEnabled;
        one.destinationRGBBlendFactor = MTLBlendFactorUnspecialized;
        one.writeMask = MTLColorWriteMaskAll;
    });
}

CASE("metal4.depth-alone") {
    // A pass without colours whose fragments decide what stays, and which counts the samples that pass.
    id<MTLLibrary> functions = library(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id, 0.25); }
fragment void f(float4 position [[position]]) { if (uint(position.x) % 4 == 0) discard_fragment(); }
)metal");
    id<MTLRenderPipelineState> state = made(render4(functions, MTLPixelFormatInvalid));
    id<MTLTexture> depth = used(target(64, 64, MTLPixelFormatDepth32Float));
    id<MTLBuffer> counted = used(buffer(16));
    MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
    pass.depthAttachment.texture = depth;
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = MTLStoreActionStore;
    pass.visibilityResultBuffer = counted;
    id<MTLDepthStencilState> nearer = depthTest(MTLCompareFunctionLess, true);
    run(^(id<MTL4CommandBuffer> commands) {
        id<MTL4RenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
        [encoder setRenderPipelineState:state];
        [encoder setDepthStencilState:nearer];
        [encoder setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
    });
    expect(contents<uint64_t>(counted)[1] == 64 * 48, @"%llu samples passed, not %d", contents<uint64_t>(counted)[1], 64 * 48);
    const std::vector<float> values = depths(depth);
    for (size_t i = 0; i < values.size(); i++)
        require(values[i] == (i % 4 ? 0.25f : 1.f), @"the depth at (%zu, %zu) is %g", i % 64, i / 64, values[i]);
}

CASE("metal4.visibility-results-add-up") {
    // Between copies which only the client's barriers keep apart from them.
    id<MTLRenderPipelineState> state = made(render4(library(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id, 0.5); }
fragment float4 f() { return 1; }
)metal")));
    id<MTLBuffer> results = used(buffer(16)), start = used(buffer(std::vector<uint64_t>{7, 0xffffffff})), copy = used(buffer(16));
    MTL4RenderPassDescriptor *pass = onto(used(target(64, 64)));
    pass.visibilityResultBuffer = results;
    pass.visibilityResultType = MTLVisibilityResultTypeAccumulate;
    run(^(id<MTL4CommandBuffer> commands) {
        id<MTL4ComputeCommandEncoder> copying = [commands computeCommandEncoder];
        [copying copyFromBuffer:start sourceOffset:0 toBuffer:results destinationOffset:0 size:16];
        [copying endEncoding];
        for (MTLStages before : {MTLStageBlit, MTLStageFragment}) {
            id<MTL4RenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
            [encoder barrierAfterQueueStages:before beforeStages:MTLStageFragment visibilityOptions:MTL4VisibilityOptionDevice];
            [encoder setRenderPipelineState:state];
            [encoder setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
        }
        copying = [commands computeCommandEncoder];
        [copying barrierAfterQueueStages:MTLStageFragment beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
        [copying copyFromBuffer:results sourceOffset:0 toBuffer:copy destinationOffset:0 size:16];
        [copying endEncoding];
    });
    const uint64_t *result = contents<uint64_t>(copy);
    expect(result[0] == 7, @"a result nobody asked for is %llu", result[0]);
    expect(result[1] == 0xffffffff + 2 * 4096ull, @"twice 4096 samples and what there was are %#llx", result[1]);
}

CASE("metal4.color-attachment-map") {
    // Pipelines whose colours the encoder's map places, among those that name the pass's attachments themselves. Each draw is nearer than
    // those before it, but takes nothing from the attachments it is not drawn to.
    struct Draw { Color a, b; float band, depth, unused[2]; };
    id<MTLLibrary> functions = library(@R"metal(
struct Draw { float4 a, b; float band, depth; };
struct Out { float4 position [[position]]; float4 a [[flat]], b [[flat]]; };
vertex Out v(uint id [[vertex_id]], uint number [[instance_id]], const device Draw *draws [[buffer(0)]]) {
    const Draw draw = draws[number];
    const float2 corner = float2(id == 1 || id == 3, id >= 2);
    return {place(draw.band < 0 ? corner * 8 : float2(draw.band + corner.x, corner.y * 8), 8, draw.depth), draw.a, draw.b};
}
struct Four { float4 zero [[color(0)]], one [[color(1)]], two [[color(2)]], three [[color(3)]]; };
fragment Four whole(Out in [[stage_in]]) { return {in.a, in.b, in.b, in.a}; }
struct Two { float4 zero [[color(0)]], one [[color(1)]]; };
fragment Two two(Out in [[stage_in]]) { return {in.a, in.b}; }
struct Second { float4 one [[color(1)]]; };
fragment Second added(Out in [[stage_in]]) { return {in.b}; }
fragment float4 twice(Out in [[stage_in]], float4 there [[color(0)]]) { return there * 2 + in.a; }
)metal");
    const MTLPixelFormat wide = MTLPixelFormatRGBA32Float, encoded = MTLPixelFormatRGBA8Unorm_sRGB, none = MTLPixelFormatInvalid;
    const auto drawing = [&](NSString *name, bool maps, const std::vector<MTLPixelFormat> &formats) {
        MTL4RenderPipelineDescriptor *descriptor = render4(functions, none);
        descriptor.fragmentFunctionDescriptor = named(functions, name);
        for (size_t i = 0; i < formats.size(); i++) descriptor.colorAttachments[i].pixelFormat = formats[i];
        if (maps) descriptor.colorAttachmentMappingState = MTL4LogicalToPhysicalColorAttachmentMappingStateInherited;
        if ([name isEqualToString:@"added"]) {
            descriptor.colorAttachments[1].blendingState = MTL4BlendStateEnabled;
            descriptor.colorAttachments[1].destinationRGBBlendFactor = descriptor.colorAttachments[1].destinationAlphaBlendFactor = MTLBlendFactorOne;
        }
        return made(descriptor);
    };
    id<MTLRenderPipelineState> whole = drawing(@"whole", false, {wide, encoded, encoded, wide}), two = drawing(@"two", true, {wide, encoded});
    id<MTLRenderPipelineState> added = drawing(@"added", true, {none, encoded}), twice = drawing(@"twice", true, {wide});

    struct Step { id<MTLRenderPipelineState> state; int band; int zero, one; };           // where the two colours go, when the map says so
    const std::vector<Step> steps = {{whole, -1, 0, 1}, {two, 0, 0, 1}, {two, 1, 3, 2}, {two, 2, 0, 2}, {twice, 3, 3, 1}, {added, 3, 0, 1},
                                     {added, 4, 0, 2}, {whole, 5, 3, 2}, {two, 6, 3, 1}, {twice, 7, 0, 1}, {two, 7, 0, 1}};
    std::vector<Draw> values;
    std::array<std::array<Color, 8>, 4> expected = {};
    for (size_t i = 0; i < steps.size(); i++) {
        const Step &step = steps[i];
        const float number = float(i);
        const Draw draw = {{number * 10 + 1, number, 0.5, 1}, {number / 16, 0.5, 0, 1}, float(step.band), 0.9f - number / 16, {}};
        values.push_back(draw);
        for (int band = 0; band < 8; band++) {
            if (step.band >= 0 && step.band != band) continue;
            const auto at = [&](int attachment) -> Color & { return expected[size_t(attachment)][size_t(band)]; };
            if (step.state == whole) at(0) = at(3) = draw.a, at(1) = at(2) = draw.b;
            if (step.state == two) at(step.zero) = draw.a, at(step.one) = draw.b;
            for (size_t c = 0; c < 4; c++) {
                if (step.state == twice) at(step.zero)[c] = at(step.zero)[c] * 2 + draw.a[c];
                if (step.state == added) at(step.one)[c] = std::min(at(step.one)[c] + draw.b[c], 1.f);
            }
        }
    }

    id<MTLBuffer> draws = usedBuffer(values);
    id<MTLDepthStencilState> nearer = depthTest(MTLCompareFunctionLess, true);
    const size_t half = 7;                             // where another encoder goes on, with a pipeline that does without the map
    const auto check = [&](NSString *what, auto pass, void (^encode)(decltype(pass), void (^)(id<MTLRenderCommandEncoder>, size_t, size_t))) {
        std::vector<id<MTLTexture>> images;
        for (NSUInteger i = 0; i < 4; i++) {
            images.push_back(used(target(64, 64, i % 3 ? encoded : wide)));
            pass.colorAttachments[i].texture = images[i];
            pass.colorAttachments[i].loadAction = MTLLoadActionClear;
            pass.colorAttachments[i].storeAction = MTLStoreActionStore;
        }
        pass.depthAttachment.texture = used(target(64, 64, MTLPixelFormatDepth32Float));
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        pass.supportColorAttachmentMapping = YES;
        // The encoder may be of the other Metal, which has all of these methods too.
        encode(pass, ^(id<MTLRenderCommandEncoder> encoder, size_t from, size_t to) {
            [encoder setDepthStencilState:nearer];
            for (size_t i = from; i < to; i++) {
                MTLLogicalToPhysicalColorAttachmentMap *map = i > 1 ? [MTLLogicalToPhysicalColorAttachmentMap new] : nil;
                [map setPhysicalIndex:NSUInteger(steps[i].zero) forLogicalIndex:0];
                [map setPhysicalIndex:NSUInteger(steps[i].one) forLogicalIndex:1];
                if (i + 1 == steps.size()) map = nil;                  // the colours' own places again
                [encoder setColorAttachmentMap:map];
                [encoder setRenderPipelineState:steps[i].state];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:1 baseInstance:i];
            }
        });
        for (size_t i = 0; i < 4; i++)
            expectPixels(images[i], [NSString stringWithFormat:@"attachment %zu of %@", i, what], ^Color(int x, int) {
                return expected[i][size_t(x / 8)];
            }, i % 3 ? 0.006f : 0);
    };
    check(@"a Metal 4 pass", [MTL4RenderPassDescriptor new], ^(MTL4RenderPassDescriptor *pass, void (^drawSome)(id<MTLRenderCommandEncoder>, size_t, size_t)) {
        run(^(id<MTL4CommandBuffer> commands) {
            id<MTL4ArgumentTable> arguments = table(1);
            [arguments setAddress:draws.gpuAddress atIndex:0];
            for (bool resuming : {false, true}) {
                id<MTL4RenderCommandEncoder> encoder =
                    [commands renderCommandEncoderWithDescriptor:pass
                                                         options:resuming ? MTL4RenderEncoderOptionResuming : MTL4RenderEncoderOptionSuspending];
                [encoder setArgumentTable:arguments atStages:MTLRenderStageVertex];
                drawSome((id)encoder, resuming ? half : 0, resuming ? steps.size() : half);
                [encoder endEncoding];
            }
        });
    });
    check(@"another pass", [MTLRenderPassDescriptor new], ^(MTLRenderPassDescriptor *pass, void (^drawSome)(id<MTLRenderCommandEncoder>, size_t, size_t)) {
        render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder setVertexBuffer:draws offset:0 atIndex:0];
            drawSome(encoder, 0, steps.size());
        });
    });
}

CASE("metal4.vertices-by-address") {
    // Fetched by the vertex descriptor from the last bytes of a buffer, with a stride given at the draw.
    MTL4RenderPipelineDescriptor *descriptor = render4(library(@R"metal(
struct In { float2 corner [[attribute(0)]]; float3 color [[attribute(1)]]; };
struct Out { float4 position [[position]]; float3 color; };
vertex Out v(In in [[stage_in]]) { return {float4(in.corner, 0, 1), in.color}; }
fragment float4 f(Out in [[stage_in]]) { return float4(in.color, 1); }
)metal"));
    MTLVertexDescriptor *vertices = [MTLVertexDescriptor vertexDescriptor];
    vertices.attributes[0].format = MTLVertexFormatFloat2;
    vertices.attributes[0].bufferIndex = 5;
    vertices.attributes[1].format = MTLVertexFormatFloat3;
    vertices.attributes[1].offset = 8;
    vertices.attributes[1].bufferIndex = 5;
    vertices.layouts[5].stride = MTLBufferLayoutStrideDynamic;
    descriptor.vertexDescriptor = vertices;
    id<MTLRenderPipelineState> state = made(descriptor);
    for (NSUInteger stride : {20, 32}) {
        id<MTLBuffer> bytes = used(buffer(16384));
        const NSUInteger start = 16384 - 3 * stride - 20;              // the last vertex ends the buffer
        for (NSUInteger i = 0; i < 4; i++) {
            const float vertex[] = {i & 1 ? 1.f : -1.f, i & 2 ? 1.f : -1.f, 4, 5, 6};
            memcpy(contents<char>(bytes) + start + i * stride, vertex, sizeof vertex);
        }
        id<MTLTexture> image = used(target(16, 16));
        id<MTL4ArgumentTable> arguments = table(6, 0, 0, true);
        [arguments setAddress:bytes.gpuAddress + start attributeStride:stride atIndex:5];
        run(^(id<MTL4CommandBuffer> commands) {
            id<MTL4RenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:onto(image)];
            [encoder setRenderPipelineState:state];
            [encoder setArgumentTable:arguments atStages:MTLRenderStageVertex];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            [encoder endEncoding];
        });
        expectPixels(image, [NSString stringWithFormat:@"a stride of %lu", stride], ^Color(int, int) { return {4, 5, 6, 1}; });
    }
}

CASE("metal4.pictures-in-a-table") {
    // Surfaces the GPU cannot simply read, by nothing but their resource IDs: rows it cannot reach where they are, and codes of an
    // extended range.
    metal4();
    constexpr NSUInteger width = 33, height = 40;
    id<MTLRenderPipelineState> state = made(render4(library(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f(float4 position [[position]], texture2d<float> image [[texture(0)]]) { return image.read(uint2(position.xy)); }
)metal")));
    const auto show = [&](uint32_t code, NSUInteger bytesPerPixel, MTLPixelFormat format, void (^write)(void *pixel, int x, int y), Expected want) {
        const NSUInteger row = (width * bytesPerPixel + 15) / 16 * 16;
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
            (id)kIOSurfaceWidth: @(width), (id)kIOSurfaceHeight: @(height), (id)kIOSurfacePixelFormat: @(code),
            (id)kIOSurfaceBytesPerElement: @(bytesPerPixel), (id)kIOSurfaceBytesPerRow: @(row),
        });
        require(surface, @"no surface of the format %#x", code);
        IOSurfaceLock(surface, 0, nullptr);
        char *base = static_cast<char *>(IOSurfaceGetBaseAddress(surface));
        for (NSUInteger y = 0; y < height; y++)
            for (NSUInteger x = 0; x < width; x++) write(base + y * row + x * bytesPerPixel, int(x), int(y));
        IOSurfaceUnlock(surface, 0, nullptr);
        MTLTextureDescriptor *descriptor = textureDescriptor(format, width, height, MTLTextureUsageShaderRead);
        descriptor.storageMode = MTLStorageModeShared;
        id<MTLTexture> picture = [device newTextureWithDescriptor:descriptor iosurface:surface plane:0], image = used(target(width, height));
        require(picture, @"no texture of the format %lu", format);
        id<MTL4ArgumentTable> arguments = table(0, 1);
        [arguments setTexture:picture.gpuResourceID atIndex:0];
        run(^(id<MTL4CommandBuffer> commands) {
            id<MTL4RenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:onto(image)];
            [encoder setRenderPipelineState:state];
            [encoder setArgumentTable:arguments atStages:MTLRenderStageFragment];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
        });
        expectPixels(image, [NSString stringWithFormat:@"the format %lu", format], want, 0.002f);
        CFRelease(surface);
    };
    show('BGRA', 4, MTLPixelFormatBGRA8Unorm, ^(void *pixel, int x, int y) {
        *static_cast<uint32_t *>(pixel) = 0xff000000 | uint32_t(x * 7) << 16 | uint32_t(y * 6) << 8;
    }, ^Color(int x, int y) { return {float(x * 7) / 255, float(y * 6) / 255, 0, 1}; });
    show('w40a', 8, MTLPixelFormatBGRA10_XR, ^(void *pixel, int x, int y) {
        const uint16_t codes[] = {uint16_t(384 << 6), uint16_t((384 + y * 10) << 6), uint16_t(x * 27 << 6), uint16_t(894 << 6)};
        memcpy(pixel, codes, sizeof codes);
    }, ^Color(int x, int y) { return {float(x * 27 - 384) / 510, float(y * 10) / 510, 0, 1}; });
}

CASE("metal4.drawables") {
    // The frames of a layer, from the queue that waits for each and hands it back.
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = NO;
    layer.drawableSize = CGSizeMake(64, 64);
    [metal4().queue addResidencySet:layer.residencySet];
    id<MTLRenderPipelineState> state = made(render4(library(tiles), MTLPixelFormatBGRA8Unorm));
    std::vector<Color> colors = tileColors();
    for (Color &one : colors) one = {one[0] / 255, one[1] / 255, 1, 1};
    id<MTLBuffer> values = usedBuffer(colors), out = used(buffer(64 * 64 * 4));
    id<MTL4ArgumentTable> arguments = table(1);
    [arguments setAddress:values.gpuAddress atIndex:0];
    for (int frame = 0; frame < 30; frame++) {
        @autoreleasepool {
            id<CAMetalDrawable> drawable = [layer nextDrawable];
            require(drawable, @"no drawable for frame %d", frame);
            memset(out.contents, 0, out.length);
            [metal4().queue waitForDrawable:drawable];
            run(^(id<MTL4CommandBuffer> commands) {
                id<MTL4RenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:onto(drawable.texture)];
                [encoder setRenderPipelineState:state];
                [encoder setArgumentTable:arguments atStages:MTLRenderStageVertex];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:64];
                [encoder endEncoding];
                id<MTL4ComputeCommandEncoder> copying = [commands computeCommandEncoder];
                [copying barrierAfterQueueStages:MTLStageFragment beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
                [copying copyFromTexture:drawable.texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                              sourceSize:MTLSizeMake(64, 64, 1) toBuffer:out destinationOffset:0 destinationBytesPerRow:256
                    destinationBytesPerImage:256 * 64];
                [copying endEncoding];
            });
            [metal4().queue signalDrawable:drawable];
            [drawable present];
            const uint32_t *pixels = contents<uint32_t>(out);
            require(pixels[0] == 0xff0000ff && pixels[4095] == 0xff3fbdff, @"frame %d has %#x and %#x", frame, pixels[0], pixels[4095]);
        }
    }
}

CASE("fault.metal4-feedback", 60) {
    // A kernel that never ends fails its commit and no other, and says so.
    id<MTLComputePipelineState> endless = made(named(library(@R"metal(
kernel void run(device atomic_uint *words [[buffer(0)]]) {
    while (atomic_load_explicit(&words[0], memory_order_relaxed) == 0) atomic_fetch_add_explicit(&words[1], 1, memory_order_relaxed);
}
)metal"), @"run"));
    id<MTLBuffer> words = used(buffer(8)), word = used(buffer(4));
    id<MTL4ArgumentTable> arguments = table(1);
    [arguments setAddress:words.gpuAddress atIndex:0];
    id<MTL4CommandBuffer> hung = recorded(^(id<MTL4CommandBuffer> commands) {
        id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:endless];
        [encoder setArgumentTable:arguments];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
    });
    __block NSError *error;
    dispatch_semaphore_t told = dispatch_semaphore_create(0);
    MTL4CommitOptions *options = [MTL4CommitOptions new];
    [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
        error = feedback.error;
        dispatch_semaphore_signal(told);
    }];
    [metal4().queue commit:&hung count:1 options:options];
    require(!dispatch_semaphore_wait(told, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)), @"an endless kernel has no feedback");
    require(error, @"an endless kernel succeeds");
    expect([error.domain isEqualToString:MTL4CommandQueueErrorDomain] && error.code == MTL4CommandQueueErrorTimeout, @"the error is %@", error);
    run(^(id<MTL4CommandBuffer> commands) { appendNext(commands, word, 7); });
    expect(*contents<uint32_t>(word) == 7, @"the next commit gives %u", *contents<uint32_t>(word));
}

CASE("metal4.linked-functions") {
    // One function linked from source, one compiled on its own, and one added later, whose handle is the same for every pipeline.
    if (!device.supportsFunctionPointers) refused(@"supportsFunctionPointers is NO");
    id<MTLLibrary> functions = library(@R"metal(
[[visible]] uint triple(uint x) { return x * 3; }
[[visible]] uint negate(uint x) { return 1000 - x; }
[[visible]] uint square(uint x) { return x * x; }
kernel void run(device uint *out [[buffer(0)]], visible_function_table<uint(uint)> table [[buffer(1)]], constant uint &count [[buffer(2)]]) {
    for (uint i = 0; i < count; i++) out[i] = table[i](i + 5);
}
)metal");
    NSError *error;
    auto binary = [&](NSString *name, MTL4BinaryFunctionOptions options) {
        MTL4BinaryFunctionDescriptor *descriptor = [MTL4BinaryFunctionDescriptor new];
        descriptor.name = name;
        descriptor.functionDescriptor = named(functions, name);
        descriptor.options = options;
        id<MTL4BinaryFunction> function = [metal4().compiler newBinaryFunctionWithDescriptor:descriptor compilerTaskOptions:nil error:&error];
        require(function, @"no binary function %@: %@", name, error);
        expect([function.name isEqualToString:name] && function.functionType == MTLFunctionTypeVisible, @"the binary function %@ is %@ of type %lu",
               name, function.name, function.functionType);
        return function;
    };
    id<MTL4BinaryFunction> negate = binary(@"negate", MTL4BinaryFunctionOptionNone);
    id<MTL4BinaryFunction> square = binary(@"square", MTL4BinaryFunctionOptionPipelineIndependent);
    MTL4ComputePipelineDescriptor *descriptor = [MTL4ComputePipelineDescriptor new];
    descriptor.computeFunctionDescriptor = named(functions, @"run");
    descriptor.staticLinkingDescriptor = [MTL4StaticLinkingDescriptor new];
    descriptor.staticLinkingDescriptor.functionDescriptors = @[named(functions, @"triple")];
    descriptor.supportBinaryLinking = YES;
    MTL4PipelineStageDynamicLinkingDescriptor *more = [MTL4PipelineStageDynamicLinkingDescriptor new];
    more.binaryLinkedFunctions = @[negate];
    id<MTLComputePipelineState> first = [metal4().compiler newComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:more
                                                                             compilerTaskOptions:nil error:&error];
    require(first, @"no pipeline: %@", error);
    MTLVisibleFunctionTableDescriptor *places = [MTLVisibleFunctionTableDescriptor visibleFunctionTableDescriptor];
    places.functionCount = 3;
    id<MTLVisibleFunctionTable> callable = used([first newVisibleFunctionTableWithDescriptor:places]);
    id<MTLFunctionHandle> handles[] = {[first functionHandleWithName:@"triple"], [first functionHandleWithBinaryFunction:negate],
                                       [device functionHandleWithBinaryFunction:square]};
    require(handles[0] && handles[1] && handles[2], @"handles are missing");
    expect(![device functionHandleWithBinaryFunction:negate], @"a function that is not independent of pipelines has a handle without one");
    [callable setFunctions:handles withRange:NSMakeRange(0, 3)];

    id<MTLComputePipelineState> second = [first newComputePipelineStateWithBinaryFunctions:@[square] error:&error];
    require(second, @"nothing can be added: %@", error);
    for (uint32_t count : {2u, 3u}) {
        id<MTLBuffer> out = usedBuffer(std::vector<uint32_t>(4)), size = usedBuffer(std::vector<uint32_t>{count});
        run(^(id<MTL4CommandBuffer> commands) {
            id<MTL4ArgumentTable> arguments = table(3);
            [arguments setAddress:out.gpuAddress atIndex:0];
            [arguments setResource:callable.gpuResourceID atBufferIndex:1];
            [arguments setAddress:size.gpuAddress atIndex:2];
            id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
            [encoder setComputePipelineState:count == 2 ? first : second];
            [encoder setArgumentTable:arguments];
            [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [encoder endEncoding];
        });
        const uint32_t *got = contents<uint32_t>(out);
        expect(got[0] == 15 && got[1] == 994 && got[2] == (count == 2 ? 0 : 49), @"%u functions give %u, %u, %u", count, got[0], got[1], got[2]);
    }
}

namespace {

// Triangles that a ray from the origin along z meets, one at each of these distances.
id<MTLBuffer> across(const std::vector<float> &distances) {
    std::vector<float> corners;
    for (float z : distances) corners.insert(corners.end(), {-1, -1, z, 0, 1, z, 1, -1, z});
    return usedBuffer(corners);
}
MTL4PrimitiveAccelerationStructureDescriptor *of(id<MTLBuffer> corners, bool opaque = true) {
    if (!device.supportsRaytracing) refused(@"supportsRaytracing is NO");
    MTL4AccelerationStructureTriangleGeometryDescriptor *geometry = [MTL4AccelerationStructureTriangleGeometryDescriptor new];
    geometry.vertexBuffer = MTL4BufferRangeMake(corners.gpuAddress, corners.length);
    geometry.vertexStride = 12;
    geometry.vertexFormat = MTLAttributeFormatFloat3;
    geometry.triangleCount = corners.length / 36;
    geometry.opaque = opaque;
    MTL4PrimitiveAccelerationStructureDescriptor *primitives = [MTL4PrimitiveAccelerationStructureDescriptor new];
    primitives.geometryDescriptors = @[geometry];
    return primitives;
}

}  // namespace

// Builds that follow one another by barriers, and a dispatch through both structures that an argument table knows by resource ID.
CASE("metal4.acceleration-structures") {
    metal4();
    // One triangle, and two instances of it: where it is, and moved by 10 to the right and 2 away.
    MTL4PrimitiveAccelerationStructureDescriptor *primitives = of(across({5}));
    const MTLAccelerationStructureSizes ofPrimitives = [device accelerationStructureSizesWithDescriptor:primitives];
    id<MTLAccelerationStructure> triangle = used([device newAccelerationStructureWithSize:ofPrimitives.accelerationStructureSize]);

    std::vector<MTLIndirectAccelerationStructureInstanceDescriptor> all(2);
    for (uint32_t i = 0; i < 2; i++) {
        for (int c = 0; c < 3; c++) all[i].transformationMatrix.columns[c].elements[c] = 1;
        all[i].transformationMatrix.columns[3] = MTLPackedFloat3Make(i * 10, 0, i * 2);
        all[i].mask = 1;
        all[i].userID = 70 + i;
        all[i].accelerationStructureID = triangle.gpuResourceID;
    }
    id<MTLBuffer> descriptors = usedBuffer(all);
    MTL4InstanceAccelerationStructureDescriptor *instances = [MTL4InstanceAccelerationStructureDescriptor new];
    instances.instanceDescriptorBuffer = MTL4BufferRangeMake(descriptors.gpuAddress, descriptors.length);
    instances.instanceDescriptorStride = sizeof all[0];
    instances.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirect;
    instances.instanceCount = 2;
    const MTLAccelerationStructureSizes ofInstances = [device accelerationStructureSizesWithDescriptor:instances];
    id<MTLAccelerationStructure> scene = used([device newAccelerationStructureWithSize:ofInstances.accelerationStructureSize]);
    id<MTLBuffer> scratch = used(buffer(std::max(ofPrimitives.buildScratchBufferSize, ofInstances.buildScratchBufferSize), MTLResourceStorageModePrivate));

    id<MTLComputePipelineState> state = made(named(library(@R"metal(
using namespace metal::raytracing;
kernel void run(primitive_acceleration_structure triangle [[buffer(0)]], instance_acceleration_structure scene [[buffer(1)]], device float4 *out [[buffer(2)]],
                uint at [[thread_position_in_grid]]) {
    ray along(float3(at * 10, 0, 0), float3(0, 0, 1));
    auto one = intersector<triangle_data>().intersect(along, triangle);
    auto two = intersector<triangle_data, instancing>().intersect(along, scene);
    out[at] = float4(one.type == intersection_type::none ? -1 : one.distance, two.type == intersection_type::none ? -1 : two.distance,
                     two.type == intersection_type::none ? -1 : float(two.user_instance_id), two.type == intersection_type::none ? -1 : two.triangle_barycentric_coord.x);
}
)metal"), @"run"));
    id<MTLBuffer> out = used(buffer(3 * 16));
    id<MTL4ArgumentTable> bound = table(3);
    [bound setResource:triangle.gpuResourceID atBufferIndex:0];
    [bound setResource:scene.gpuResourceID atBufferIndex:1];
    [bound setAddress:out.gpuAddress atIndex:2];
    run(^(id<MTL4CommandBuffer> commands) {
        id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        const MTL4BufferRange space = MTL4BufferRangeMake(scratch.gpuAddress, scratch.length);
        [encoder buildAccelerationStructure:triangle descriptor:primitives scratchBuffer:space];
        [encoder barrierAfterEncoderStages:MTLStageAccelerationStructure beforeEncoderStages:MTLStageAccelerationStructure visibilityOptions:MTL4VisibilityOptionDevice];
        [encoder buildAccelerationStructure:scene descriptor:instances scratchBuffer:space];
        [encoder barrierAfterEncoderStages:MTLStageAccelerationStructure beforeEncoderStages:MTLStageDispatch
                         visibilityOptions:MTL4VisibilityOptionDevice];
        [encoder setComputePipelineState:state];
        [encoder setArgumentTable:bound];
        [encoder dispatchThreads:MTLSizeMake(3, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
    });
    const simd_float4 want[] = {{5, 5, 70, 0.5f}, {-1, 7, 71, 0.5f}, {-1, -1, -1, -1}};
    for (int i = 0; i < 3; i++) {
        const simd_float4 got = contents<simd_float4>(out)[i];
        expect(simd_all(simd_abs(got - want[i]) < 1e-4), @"ray %d: (%g, %g, %g, %g), not (%g, %g, %g, %g)", i, got.x, got.y, got.z, got.w, want[i].x, want[i].y, want[i].z, want[i].w);
    }
}

CASE("metal4.refit-and-compaction") {
    metal4();
    id<MTLBuffer> corners = across({5}), later = across({8});
    MTL4PrimitiveAccelerationStructureDescriptor *still = of(across({5})), *moving = of(corners);
    moving.usage = MTLAccelerationStructureUsageRefit;
    const MTLAccelerationStructureSizes ofStill = [device accelerationStructureSizesWithDescriptor:still],
                                        ofMoving = [device accelerationStructureSizesWithDescriptor:moving];
    id<MTLBuffer> scratch = used(buffer(ofStill.buildScratchBufferSize, MTLResourceStorageModePrivate)),
                  more = used(buffer(std::max(ofMoving.buildScratchBufferSize, ofMoving.refitScratchBufferSize), MTLResourceStorageModePrivate)),
                  size = usedBuffer(std::vector<uint64_t>{~0ull, ~0ull});
    const auto structure = [](NSUInteger bytes) { return used([device newAccelerationStructureWithSize:bytes]); };
    std::vector<id<MTLAccelerationStructure>> all = {structure(ofStill.accelerationStructureSize), structure(ofMoving.accelerationStructureSize),
                                                     structure(ofMoving.accelerationStructureSize)};
    run(^(id<MTL4CommandBuffer> commands) {
        id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        const MTL4BufferRange space = MTL4BufferRangeMake(more.gpuAddress, more.length);
        [encoder buildAccelerationStructure:all[0] descriptor:still scratchBuffer:MTL4BufferRangeMake(scratch.gpuAddress, scratch.length)];
        [encoder buildAccelerationStructure:all[1] descriptor:moving scratchBuffer:space];
        [encoder barrierAfterEncoderStages:MTLStageAccelerationStructure beforeEncoderStages:MTLStageAccelerationStructure | MTLStageBlit
                         visibilityOptions:MTL4VisibilityOptionDevice];
        [encoder writeCompactedAccelerationStructureSize:all[0] toBuffer:MTL4BufferRangeMake(size.gpuAddress, 8)];
        [encoder copyFromBuffer:later sourceOffset:0 toBuffer:corners destinationOffset:0 size:corners.length];
        [encoder barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageAccelerationStructure
                         visibilityOptions:MTL4VisibilityOptionDevice];
        [encoder refitAccelerationStructure:all[1] descriptor:moving destination:all[2] scratchBuffer:space];
        [encoder endEncoding];
    });
    const uint64_t bytes = contents<uint64_t>(size)[0];
    require(bytes && bytes <= ofStill.accelerationStructureSize && contents<uint64_t>(size)[1] == ~0ull, @"%llu bytes are left of %lu", bytes,
            ofStill.accelerationStructureSize);
    all.push_back(structure(bytes));

    id<MTLComputePipelineState> state = made(named(library(@R"metal(
using namespace metal::raytracing;
kernel void run(primitive_acceleration_structure scene [[buffer(0)]], device float *out [[buffer(1)]]) {
    *out = intersector<triangle_data>().intersect(ray(float3(0), float3(0, 0, 1)), scene).distance;
}
)metal"), @"run"));
    id<MTLBuffer> out = used(buffer(16));
    run(^(id<MTL4CommandBuffer> commands) {
        id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder copyAndCompactAccelerationStructure:all[0] toAccelerationStructure:all[3]];
        [encoder barrierAfterEncoderStages:MTLStageAccelerationStructure beforeEncoderStages:MTLStageDispatch
                         visibilityOptions:MTL4VisibilityOptionDevice];
        [encoder setComputePipelineState:state];
        id<MTL4ArgumentTable> bound = table(2);
        [encoder setArgumentTable:bound];
        for (NSUInteger i = 0; i < 4; i++) {
            [bound setResource:all[i].gpuResourceID atBufferIndex:0];
            [bound setAddress:out.gpuAddress + 4 * i atIndex:1];
            [encoder dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        }
        [encoder endEncoding];
    });
    const simd_float4 got = *contents<simd_float4>(out);
    expect(simd_all(simd_abs(got - simd_make_float4(5, 5, 8, 5)) < 1e-4),
           @"built, built to move, moved and compacted, the triangle is at %g, %g, %g and %g, not at 5, 5, 8 and 5", got[0], got[1], got[2], got[3]);
}

// Intersection functions that an argument table leads to: by a table of them, and by a buffer of their handles.
CASE("metal4.intersection-functions") {
    metal4();
    MTL4PrimitiveAccelerationStructureDescriptor *primitives = of(across({5, 6, 7}), false);
    const MTLAccelerationStructureSizes sizes = [device accelerationStructureSizesWithDescriptor:primitives];
    id<MTLAccelerationStructure> scene = used([device newAccelerationStructureWithSize:sizes.accelerationStructureSize]);
    id<MTLBuffer> scratch = used(buffer(sizes.buildScratchBufferSize, MTLResourceStorageModePrivate));
    id<MTLLibrary> functions = library(@R"metal(
using namespace metal::raytracing;
[[intersection(triangle, triangle_data)]]
bool fromTable(uint number [[primitive_id]], constant uint &wanted [[buffer(0)]]) { return number == wanted; }
[[intersection(triangle, triangle_data, intersection_function_buffer, user_data)]]
bool fromBuffer(uint number [[primitive_id]], const device uint *wanted [[user_data_buffer]]) { return number == *wanted; }
kernel void run(primitive_acceleration_structure scene [[buffer(0)]], intersection_function_table<triangle_data> table [[buffer(1)]],
                const device void *handles [[buffer(2)]], const device uint *wanted [[buffer(3)]], device float *out [[buffer(4)]]) {
    ray along(float3(0), float3(0, 0, 1));
    intersection_function_buffer_arguments arguments;
    arguments.intersection_function_buffer = handles;
    arguments.intersection_function_buffer_size = 8;
    arguments.intersection_function_stride = 8;
    out[0] = intersector<triangle_data>().intersect(along, scene).distance;
    out[1] = intersector<triangle_data>().intersect(along, scene, table).distance;
    out[2] = intersector<triangle_data, intersection_function_buffer, user_data>().intersect(along, scene, arguments, wanted).distance;
}
)metal");
    MTL4ComputePipelineDescriptor *descriptor = [MTL4ComputePipelineDescriptor new];
    descriptor.computeFunctionDescriptor = named(functions, @"run");
    descriptor.staticLinkingDescriptor = [MTL4StaticLinkingDescriptor new];
    descriptor.staticLinkingDescriptor.functionDescriptors = @[named(functions, @"fromTable"), named(functions, @"fromBuffer")];
    NSError *error;
    id<MTLComputePipelineState> state = [metal4().compiler newComputePipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:&error];
    require(state, @"no pipeline: %@", error);
    MTLIntersectionFunctionTableDescriptor *places = [MTLIntersectionFunctionTableDescriptor intersectionFunctionTableDescriptor];
    places.functionCount = 1;
    id<MTLIntersectionFunctionTable> callable = used([state newIntersectionFunctionTableWithDescriptor:places]);
    id<MTLFunctionHandle> first = [state functionHandleWithName:@"fromTable"], second = [state functionHandleWithName:@"fromBuffer"];
    require(callable && first && second, @"no table or no handles");
    id<MTLBuffer> wanted = usedBuffer(std::vector<uint32_t>{1, 2}), handles = usedBuffer(std::vector<MTLResourceID>{second.gpuResourceID}),
                  out = used(buffer(16));
    [callable setFunction:first atIndex:0];
    [callable setBuffer:wanted offset:0 atIndex:0];
    id<MTL4ArgumentTable> bound = table(5);
    [bound setResource:scene.gpuResourceID atBufferIndex:0];
    [bound setResource:callable.gpuResourceID atBufferIndex:1];
    [bound setAddress:handles.gpuAddress atIndex:2];
    [bound setAddress:wanted.gpuAddress + 4 atIndex:3];
    [bound setAddress:out.gpuAddress atIndex:4];
    run(^(id<MTL4CommandBuffer> commands) {
        id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder buildAccelerationStructure:scene descriptor:primitives scratchBuffer:MTL4BufferRangeMake(scratch.gpuAddress, scratch.length)];
        [encoder barrierAfterEncoderStages:MTLStageAccelerationStructure beforeEncoderStages:MTLStageDispatch
                         visibilityOptions:MTL4VisibilityOptionDevice];
        [encoder setComputePipelineState:state];
        [encoder setArgumentTable:bound];
        [encoder dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
    });
    const simd_float3 got = *contents<simd_float3>(out);
    expect(simd_all(simd_abs(got - simd_make_float3(5, 6, 7)) < 1e-4),
           @"without a function, by a table and by a buffer the hits are at %g, %g and %g, not at 5, 6 and 7", got[0], got[1], got[2]);
}

CASE("metal4.meshes") {
    // A kernel writes how many object threadgroups there are and how many meshes each launches: one more for every row.
    id<MTLLibrary> functions = library(@R"metal(
kernel void run(device uint *numbers [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    uint spun = i;
    for (uint k = 0; k < 20000; k++) spun = spun * 1664525 + 1013904223;
    if (spun != 1) numbers[i] = i < 8 ? i + 1 : i == 8 ? 8 : 1;
}
struct Work { uint row; };
[[object]] void o(object_data Work &work [[payload]], mesh_grid_properties grid, uint row [[threadgroup_position_in_grid]],
                  const device uint *numbers [[buffer(0)]]) {
    work.row = row;
    grid.set_threadgroups_per_grid(uint3(numbers[row], 1, 1));
}
struct Corner { float4 position [[position]]; float4 color [[user(color)]]; };
[[mesh]] void m(mesh<Corner, void, 4, 2, topology::triangle> out, const object_data Work &work [[payload]],
                uint column [[threadgroup_position_in_grid]], const device float4 *values [[buffer(1)]]) {
    out.set_primitive_count(2);
    for (uint i = 0; i < 4; i++)
        out.set_vertex(i, Corner{place(float2(column, work.row) + float2(i & 1, i >> 1), 8), values[work.row * 8 + column]});
    for (uint i = 0; i < 6; i++) out.set_index(i, i < 3 ? i : i - 2);
}
fragment float4 f(Corner in [[stage_in]], const device float4 *added [[buffer(2)]]) { return in.color + *added; }
)metal");
    MTL4MeshRenderPipelineDescriptor *descriptor = [MTL4MeshRenderPipelineDescriptor new];
    descriptor.objectFunctionDescriptor = named(functions, @"o");
    descriptor.meshFunctionDescriptor = named(functions, @"m");
    descriptor.fragmentFunctionDescriptor = named(functions, @"f");
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    NSError *error;
    id<MTLRenderPipelineState> state = [metal4().compiler newRenderPipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:&error];
    require(state, @"no mesh pipeline: %@", error);
    id<MTLComputePipelineState> kernel = made(named(functions, @"run"));
    id<MTLBuffer> numbers = used(buffer(11 * 4)), values = usedBuffer(tileColors()), added = usedBuffer(std::vector<Color>{{0, 0, 0, 1}, {0, 0, 0, 2}});
    id<MTLTexture> image = used(target(64, 64));
    run(^(id<MTL4CommandBuffer> commands) {
        id<MTL4ArgumentTable> before = table(1), launch = table(2), shade = table(3);
        const MTLSize one = {1, 1, 1};
        [before setAddress:numbers.gpuAddress atIndex:0];
        [launch setAddress:numbers.gpuAddress atIndex:0];
        [launch setAddress:values.gpuAddress atIndex:1];
        id<MTL4ComputeCommandEncoder> first = [commands computeCommandEncoder];
        [first setComputePipelineState:kernel];
        [first setArgumentTable:before];
        [first dispatchThreads:MTLSizeMake(11, 1, 1) threadsPerThreadgroup:MTLSizeMake(11, 1, 1)];
        [first endEncoding];
        id<MTL4RenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:onto(image)];
        [encoder barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageObject visibilityOptions:MTL4VisibilityOptionDevice];
        [encoder setRenderPipelineState:state];
        [encoder setArgumentTable:launch atStages:MTLRenderStageObject | MTLRenderStageMesh];
        [encoder setArgumentTable:shade atStages:MTLRenderStageFragment];
        [encoder setScissorRect:{0, 0, 64, 32}];
        [shade setAddress:added.gpuAddress atIndex:2];
        [encoder drawMeshThreadgroups:MTLSizeMake(8, 1, 1) threadsPerObjectThreadgroup:one threadsPerMeshThreadgroup:one];
        [encoder setScissorRect:{0, 32, 64, 32}];
        [shade setAddress:added.gpuAddress + 16 atIndex:2];
        [encoder drawMeshThreadgroupsWithIndirectBuffer:numbers.gpuAddress + 32 threadsPerObjectThreadgroup:one threadsPerMeshThreadgroup:one];
        [encoder endEncoding];
    });
    expectPixels(image, @"rows", ^Color(int x, int y) {
        if (x / 8 > y / 8) return {-1, -1, -1, -1};
        Color color = tileColor(x, y);
        color[3] += y < 32 ? 1 : 2;
        return color;
    });
}
