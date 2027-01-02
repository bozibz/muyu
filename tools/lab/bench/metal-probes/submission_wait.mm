// SPDX-License-Identifier: MIT
// Build with clang++ -O2 -std=c++17 -fobjc-arc -framework Foundation -framework Metal
// Test the NativeMetal submission SPI without assuming a device-specific GPU speed.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <atomic>
#include <cstdio>
#include <cstring>

@protocol SubmitSPI <MTLCommandBuffer>
- (BOOL)commitAndWaitUntilSubmitted;
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        const bool requireEarly = argc == 2 && !strcmp(argv[1], "--require-submit");
        if (argc != 1 && !requireEarly) return 2;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLBuffer> dst = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        if (!queue || !dst) return 2;
        int timeouts = 0, errors = 0;
        double total = 0;
        constexpr int rounds = 8;
        for (int n = 0; n < rounds; ++n) {
            @autoreleasepool {
                id<SubmitSPI> cb = (id<SubmitSPI>)[queue commandBuffer];
                if (![cb respondsToSelector:@selector(commitAndWaitUntilSubmitted)]) return 2;
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                [blit fillBuffer:dst range:NSMakeRange(0, dst.length) value:n+1];
                [blit endEncoding];
                dispatch_semaphore_t gate = dispatch_semaphore_create(0);
                std::atomic<int> stage{0};
                std::atomic<int> failed{0};
                std::atomic<int> timedOut{0};
                auto state = &stage, fail = &failed, expired = &timedOut;
                [cb addScheduledHandler:^(id<MTLCommandBuffer>) {
                    if (state->exchange(1) != 0) ++*fail;
                    if (dispatch_semaphore_wait(gate, dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC)))
                        ++*expired;
                    state->store(2);
                }];
                [cb addCompletedHandler:^(id<MTLCommandBuffer>) {
                    if (state->exchange(3) != 2) ++*fail;
                }];
                CFAbsoluteTime start = CFAbsoluteTimeGetCurrent();
                BOOL ok = [cb commitAndWaitUntilSubmitted];
                total += CFAbsoluteTimeGetCurrent() - start;
                dispatch_semaphore_signal(gate);
                [cb waitUntilScheduled];
                if (stage.load() < 2) ++errors;
                [cb waitUntilCompleted];
                if (!ok || cb.error || stage.load() != 3 ||
                    static_cast<unsigned char *>(dst.contents)[4095] != n+1) ++errors;
                errors += failed.load();
                timeouts += timedOut.load();
            }
        }
        printf("rounds=%d gate_timeouts=%d errors=%d submit_ms=%.3f\n",
               rounds, timeouts, errors, 1000 * total);
        return errors || (requireEarly && timeouts);
    }
}
