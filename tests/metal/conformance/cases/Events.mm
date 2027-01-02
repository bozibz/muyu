// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../Gpu.h"
#import "../SharedEventPort.h"

CASE("event.between-queues") {
    // Two queues take turns through one event; each waits for a value nobody has signalled when it is committed.
    id<MTLEvent> event = [device newEvent];
    require(event, @"no event");
    id<MTLCommandQueue> other = [device newCommandQueue];
    id<MTLBuffer> word = [device newBufferWithLength:4 options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    std::vector<id<MTLCommandBuffer>> all;
    constexpr uint64_t turns = 40;
    for (int side = 1; side >= 0; side--)
        for (uint64_t turn = uint64_t(side); turn < turns; turn += 2) {
            id<MTLCommandBuffer> commands = [side ? other : queue commandBuffer];
            if (turn) [commands encodeWaitForEvent:event value:turn];
            multiplyAdd(commands, word, 3, uint32_t(turn + 1));
            [commands encodeSignalEvent:event value:turn + 1];
            [commands commit];
            all.push_back(commands);
        }
    for (id<MTLCommandBuffer> commands : all) {
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusCompleted, @"%@", commands.error);
    }
    uint32_t want = 0;
    for (uint32_t turn = 0; turn < turns; turn++) want = want * 3 + turn + 1;
    expect(*contents<uint32_t>(word) == want, @"the turns gave %u, not %u", *contents<uint32_t>(word), want);
}

CASE("event.shared-with-the-cpu") {
    id<MTLSharedEvent> event = [device newSharedEvent];
    require(event && event.signaledValue == 0, @"a new event has the value %llu", event.signaledValue);
    id<MTLBuffer> word = buffer(4);
    __block uint64_t told = 0;
    dispatch_semaphore_t called = dispatch_semaphore_create(0);
    MTLSharedEventListener *listener = [[MTLSharedEventListener alloc] initWithDispatchQueue:dispatch_queue_create("listener", nullptr)];
    [event notifyListener:listener atValue:6 block:^(id<MTLSharedEvent>, uint64_t value) {
        told = value;
        dispatch_semaphore_signal(called);
    }];
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    [commands encodeWaitForEvent:event value:5];
    multiplyAdd(commands, word, 0, 77);
    [commands encodeSignalEvent:event value:6];
    [commands commit];
    usleep(20000);
    expect(*contents<uint32_t>(word) == 0 && event.signaledValue == 0, @"the GPU did not wait for the CPU");
    event.signaledValue = 5;
    expect([event waitUntilSignaledValue:6 timeoutMS:5000], @"the GPU's signal does not reach waitUntilSignaledValue");
    expect(*contents<uint32_t>(word) == 77, @"the signal comes before the work: %u", *contents<uint32_t>(word));
    expect(event.signaledValue == 6, @"the value is %llu, not 6", event.signaledValue);
    require(!dispatch_semaphore_wait(called, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)), @"the listener is never told");
    expect(told == 6, @"the listener is told %llu", told);
    expect(![event waitUntilSignaledValue:7 timeoutMS:20], @"a wait for a value that never comes succeeds");
    // A value already reached is reported at once.
    [event notifyListener:listener atValue:3 block:^(id<MTLSharedEvent>, uint64_t) { dispatch_semaphore_signal(called); }];
    expect(!dispatch_semaphore_wait(called, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)), @"a value in the past is not reported");
    // The listener of QuartzCore, which presents what a Metal 4 queue drew when the drawable's event gets there.
    MTLSharedEventListener *surfaces = [[NSClassFromString(@"IOSurfaceSharedEventListener") alloc] initWithDispatchQueue:dispatch_get_global_queue(0, 0)];
    require(surfaces, @"IOSurface has no listener");
    [event notifyListener:surfaces atValue:6 block:^(id<MTLSharedEvent>, uint64_t) { dispatch_semaphore_signal(called); }];
    expect(!dispatch_semaphore_wait(called, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)), @"IOSurface's listener is not told");
}

CASE("event.many-listeners") {
    // More events than there are threads to wait for each: the process's own work goes on, and everyone hears once.
    constexpr NSUInteger count = 600;
    auto told = std::make_shared<std::atomic<NSUInteger>>(0);
    MTLSharedEventListener *listener = [[MTLSharedEventListener alloc] initWithDispatchQueue:dispatch_queue_create("listener", nullptr)];
    NSMutableArray<id<MTLSharedEvent>> *events = [NSMutableArray array];
    for (NSUInteger i = 0; i < count; i++) {
        id<MTLSharedEvent> event = [device newSharedEvent];
        require(event, @"no event after %lu", i);
        [event notifyListener:listener atValue:2 block:^(id<MTLSharedEvent>, uint64_t) { ++*told; }];
        [event notifyListener:listener atValue:1 block:^(id<MTLSharedEvent>, uint64_t) { ++*told; }];
        [events addObject:event];
    }
    dispatch_semaphore_t ran = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ dispatch_semaphore_signal(ran); });
    expect(!dispatch_semaphore_wait(ran, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)), @"the waits take all threads of the process");
    expect(!*told, @"%lu listeners heard of nothing", told->load());
    for (uint64_t value = 1; value <= 2; value++) {
        for (NSUInteger i = 0; i < count; i += 50)
            submit(^(id<MTLCommandBuffer> commands) {
                for (NSUInteger j = i; j < i + 50; j++) [commands encodeSignalEvent:events[j] value:value];
            });
        for (int wait = 0; wait < 500 && *told < count * value; wait++) usleep(10000);
        expect(*told == count * value, @"at the value %llu, %lu of %llu heard", value, told->load(), count * value);
    }
}

CASE("event.several-in-one-buffer") {
    // Work before a signal is done when the signal is seen, though the same buffer goes on.
    id<MTLSharedEvent> event = [device newSharedEvent];
    id<MTLBuffer> word = buffer(4);
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    for (uint32_t i = 1; i <= 5; i++) {
        multiplyAdd(commands, word, 10, i);
        [commands encodeSignalEvent:event value:i * 2];
        [commands encodeWaitForEvent:event value:i * 2 + 1];
    }
    [commands commit];
    uint32_t want = 0;
    for (uint32_t i = 1; i <= 5; i++) {
        require([event waitUntilSignaledValue:i * 2 timeoutMS:5000], @"signal %u never comes", i);
        want = want * 10 + i;
        require(*contents<uint32_t>(word) == want, @"at signal %u the word is %u, not %u", i, *contents<uint32_t>(word), want);
        event.signaledValue = i * 2 + 1;
    }
    [commands waitUntilCompleted];
}

PARTNER(eventPartner) {
    // Answers each odd value with the next even one, from its own GPU work.
    id<MTLSharedEvent> event = [device newSharedEventWithHandle:sharedEventHandle(ports[0])];
    require(event, @"the other process cannot open the event");
    uint64_t rounds = channel.receive();
    channel.send(event.signaledValue);
    for (uint64_t i = 0; i < rounds; i++) {
        @autoreleasepool {
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            [commands encodeWaitForEvent:event value:i * 2 + 1];
            [commands encodeSignalEvent:event value:i * 2 + 2];
            [commands commit];
            if (i + 1 == rounds) [commands waitUntilCompleted];
        }
    }
}

CASE("event.between-processes") {
    id<MTLSharedEvent> event = [device newSharedEvent];
    Partner partner("eventPartner", {sharedEventPort([event newSharedEventHandle])});
    constexpr uint64_t rounds = 500;
    partner.channel.send(rounds);
    expect(partner.channel.receive() == 0, @"the other process starts from another value");
    for (uint64_t i = 0; i < rounds; i++) {
        event.signaledValue = i * 2 + 1;
        require([event waitUntilSignaledValue:i * 2 + 2 timeoutMS:5000], @"the answer to %llu never comes; the value is %llu", i * 2 + 1,
                event.signaledValue);
    }
    partner.finish();
}
