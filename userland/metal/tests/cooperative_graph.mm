// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real Metal with a small analytical test provider. This is not a DSP measurement.
#import "../driver/MuyuMetalGraph.h"
#include <cassert>
#include <cstdio>
#include <cstring>

// Forward normal operations to a real device, but fail acquisition of
// the command buffer. This object is local to the negative test.
@interface NoCommandBuffer : NSObject
@property(nonatomic, strong) id<MTLDevice> device;
@end
@implementation NoCommandBuffer
- (id)newCommandQueue {
    return self;
}
- (id)commandBuffer {
    return nil;
}
- (id)forwardingTargetForSelector:(SEL)selector {
    return [_device respondsToSelector:selector] ? _device : [super forwardingTargetForSelector:selector];
}
@end

namespace {
NSArray<NSData *> *diagonal() {
    NSMutableArray *a = [NSMutableArray array];
    for (unsigned i = 0; i < 3; ++i) {
        unsigned n = i == 2 ? 128 : 256;
        NSMutableData *w = [NSMutableData dataWithLength:2 * 256 * n];
        for (unsigned j = 0; j < n; ++j)
            ((uint16_t *)w.mutableBytes)[257 * j] = 0x2800;
        [a addObject:w];
        [a addObject:[NSMutableData dataWithLength:2 * n]];
    }
    return a;
}

NSData *input(unsigned seed) {
    NSMutableData *d = [NSMutableData dataWithLength:32768];
    _Float16 *p = (_Float16 *)d.mutableBytes;
    for (unsigned i = 0; i < 16384; ++i)
        p[i] = ((int)((i * 5 + seed) % 41) - 20) / 4.0f;
    return d;
}

NSData *analytical(NSData *x) {
    NSMutableData *d = [NSMutableData dataWithLength:16384];
    auto *dst = (_Float16 *)d.mutableBytes;
    const auto *src = (const _Float16 *)x.bytes;
    for (unsigned i = 0; i < 64; i++)
        for (unsigned j = 0; j < 128; j++) {
            float a = src[i * 256 + j];
            dst[i * 128 + j] = a > 0 ? a / 32768.0f : 0;
        }
    return d;
}

MuyuGraphReport run(id<MuyuMetalGraph> graph, unsigned seed) {
    NSData *x = input(seed);
    MuyuGraphReport r{};
    NSError *error = nil;
    NSData *y = [graph predictHalfRows:x report:&r error:&error];
    assert(y && !error && [y isEqual:analytical(x)]);
    assert(r.selected != MuyuGraphNone && r.selected != MuyuGraphReference);
    return r;
}

// Keep a fast, exact comparison path until calibration selects it.
// Exercise same-frame recomputation and permanent precision quarantine.
void changeAfterSelection(id<MTLDevice> d) {
    __block bool corrupt = false;
    __block unsigned attempts = 0;
    id<MuyuMetalGraph> graph = MuyuCreateMetalGraph(
        d, diagonal(),
        ^NSData *(NSData *x) {
            ++attempts;
            NSMutableData *y = [analytical(x) mutableCopy];
            if (corrupt) ((uint16_t *)y.mutableBytes)[8191] ^= 1;
            return y;
        },
        nullptr);
    assert(graph);
    unsigned seed = 1;
    for (; seed < 150; ++seed) {
        MuyuGraphReport r = run(graph, seed);
        if (r.selected == MuyuGraphNeural) {
            assert(r.attempted == MuyuGraphNeuralBit && !r.gpuNs && r.decisions >= 1);
            if (r.next == MuyuPreferNeural) break;
        }
    }
    assert(seed < 150);
    corrupt = true;
    MuyuGraphReport r = run(graph, seed + 1);
    assert(r.selected == MuyuGraphGPU && r.attempted == 3 && r.mismatch == 2 && r.neuralUnequal == 1 &&
           r.next == MuyuNeuralDisabled);
    unsigned previous = attempts;
    for (unsigned i = 0; i < 36; ++i) {
        auto after = run(graph, seed + 2 + i);
        assert(after.selected == MuyuGraphGPU && after.attempted == 1);
    }
    assert(attempts == previous);
    puts("PASS Metal: selected analytical test provider, caught one bad halfword, recomputed and quarantined");
}

void rejection(id<MTLDevice> d) {
    NoCommandBuffer *broken = [NoCommandBuffer new];
    broken.device = d;
    id<MuyuMetalGraph> noBackend = MuyuCreateMetalGraph((id<MTLDevice>)broken, diagonal(),
                                                        ^NSData *(NSData *x) {
                                                            (void)x;
                                                            return nil;
                                                        },
                                                        nullptr);
    MuyuGraphReport both{};
    NSData *bytes = input(9);
    assert([[noBackend predictHalfRows:bytes report:&both error:nullptr] isEqual:analytical(bytes)]);
    assert(both.selected == MuyuGraphReference && both.failed == 3 && both.attempted == 3);
    for (unsigned mode = 0; mode < 4; ++mode) {
        id<MuyuMetalGraph> graph = MuyuCreateMetalGraph(
            d, diagonal(),
            ^NSData *(NSData *x) {
                if (mode == 0) return nil;
                if (mode == 1) return [NSMutableData dataWithLength:16];
                NSMutableData *bad = [analytical(x) mutableCopy];
                ((uint16_t *)bad.mutableBytes)[55] = mode == 2 ? 0x7e00 : 0x7c00;
                return bad;
            },
            nullptr);
        auto r = run(graph, mode);
        assert(r.selected == MuyuGraphGPU && r.attempted == 3);
        if (!mode)
            assert(r.failed == 2 && !r.mismatch);
        else
            assert(r.mismatch == 2 && r.next == MuyuNeuralDisabled);
        assert(run(graph, mode + 1).attempted == 1);
    }
    NSArray *weights = diagonal();
    auto graph = MuyuCreateMetalGraph(d, weights, nil, nullptr);
    assert(graph);
    ((uint16_t *)[(NSMutableData *)weights[0] mutableBytes])[0] = 0x2801;
    NSError *error = nil;
    assert(!MuyuCreateMetalGraph(d, weights, nil, &error) && error);
    assert(run(graph, 7).attempted == 1); // prepared weights are independent of mutable data
    for (unsigned kind = 0; kind < 3; ++kind) {
        NSMutableData *x = [input(kind) mutableCopy];
        if (kind == 0)
            x.length--;
        else
            ((uint16_t *)x.mutableBytes)[0] = kind == 1 ? 0x7c00 : 0x7e00;
        MuyuGraphReport r{};
        error = nil;
        assert(![graph predictHalfRows:x report:&r error:&error]);
        assert(error && !r.attempted && !r.selected);
    }
    puts("PASS Metal: nil, short, nonfinite, invalid input and frozen coefficient checks");
}

void lateAndBusy(id<MTLDevice> d) {
    dispatch_semaphore_t entered = dispatch_semaphore_create(0);
    dispatch_semaphore_t release = dispatch_semaphore_create(0);
    dispatch_semaphore_t returned = dispatch_semaphore_create(0);
    dispatch_semaphore_t finished = dispatch_semaphore_create(0);
    id<MuyuMetalGraph> graph = MuyuCreateMetalGraph(
        d, diagonal(),
        ^NSData *(NSData *x) {
            dispatch_semaphore_signal(entered);
            dispatch_semaphore_wait(release, DISPATCH_TIME_FOREVER);
            NSData *value = analytical(x);
            dispatch_semaphore_signal(returned);
            return value;
        },
        nullptr);
    assert(graph);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            auto r = run(graph, 3);
            assert(r.timedOut == 2 && r.selected == MuyuGraphGPU && r.next == MuyuNeuralDisabled);
            dispatch_semaphore_signal(finished);
        }
    });
    auto wait = [](dispatch_semaphore_t event) {
        assert(!dispatch_semaphore_wait(event, dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC)));
    };
    wait(entered);
    NSError *error = nil;
    MuyuGraphReport busy{};
    assert(![graph predictHalfRows:input(4) report:&busy error:&error] && error && !busy.attempted);
    wait(finished);
    assert(run(graph, 5).attempted == 1);
    dispatch_semaphore_signal(release);
    wait(returned);
    assert(run(graph, 6).attempted == 1);
    puts("PASS Metal: timeout, concurrent rejection, late reply and recovery");
}
} // namespace

int main() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        printf("Host Metal device %s\n", device.name.UTF8String);
        rejection(device);
        changeAfterSelection(device);
        lateAndBusy(device);
    }
}
