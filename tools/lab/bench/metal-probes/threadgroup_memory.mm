// SPDX-License-Identifier: MIT
// xcrun clang++ -O2 -std=c++17 -fobjc-arc threadgroup_memory.mm -framework Metal -framework Foundation -o tg
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdio>
#include <cstring>
#include <cstdint>

static const char *shader = R"MSL(
#include <metal_stdlib>
using namespace metal;
kernel void testLayout(threadgroup uint *a [[threadgroup(0)]],
                       threadgroup uint *b [[threadgroup(1)]],
                       constant uint &base [[buffer(0)]],
                       device uint2 *out [[buffer(1)]],
                       uint lane [[thread_index_in_threadgroup]]) {
    a[base + lane] = 1000u + lane;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    b[lane] = 2000u + lane;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint next = (lane + 1u) & 15u;
    out[lane] = uint2(a[base + next], b[next]);
}
)MSL";

int main() {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        auto queue = [device newCommandQueue];
        NSError *err = nil;
        auto lib = [device newLibraryWithSource:[NSString stringWithUTF8String:shader] options:nil error:&err];
        auto fn = [lib newFunctionWithName:@"testLayout"];
        if (!fn || !queue) {
            std::fprintf(stderr, "setup failed %s\n", err.localizedDescription.UTF8String ?: "-");
            return 2;
        }
        auto pso = [device newComputePipelineStateWithFunction:fn error:&err];
        if (!pso) {
            std::fprintf(stderr, "pipeline failed %s\n", err.localizedDescription.UTF8String ?: "-");
            return 2;
        }
        // Identical totals with different offsets, followed by a legal 32 KiB
        // allocation that would exceed the limit with a 4096-byte placeholder.
        const uint32_t cases[][2] = {{4096,1024}, {6144,1024}, {5120,2048}, {64,32704}, {6144,1024}, {4096,1024}};
        constexpr unsigned count = sizeof(cases) / sizeof(cases[0]);
        auto result = [device newBufferWithLength:count * 256 options:MTLResourceStorageModeShared];
        if (!result || !result.contents) return 2;
        std::memset(result.contents, 0, result.length);
        auto cb = [queue commandBuffer];
        auto e = [cb computeCommandEncoder];
        if (!e) return 2;
        [e setComputePipelineState:pso];
        for (unsigned i = 0; i < count; ++i) {
            const uint32_t base = cases[i][0] / sizeof(uint32_t) - 16u;
            [e setThreadgroupMemoryLength:cases[i][0] atIndex:0];
            [e setThreadgroupMemoryLength:cases[i][1] atIndex:1];
            [e setBytes:&base length:sizeof(base) atIndex:0];
            [e setBuffer:result offset:256*i atIndex:1];
            [e dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        }
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            std::fprintf(stderr, "command failed %s\n", cb.error.localizedDescription.UTF8String ?: "-");
            return 1;
        }
        auto words = static_cast<const uint32_t *>(result.contents);
        for (unsigned i = 0; i < count; ++i) {
            for (unsigned lane = 0; lane < 16; ++lane) {
                unsigned next = (lane + 1) & 15u;
                const auto p = words + 64*i + 2*lane;
                if (p[0] != 1000u + next || p[1] != 2000u + next) {
                    std::fprintf(stderr, "mismatch dispatch=%u lane=%u got=%u,%u\n", i,lane,p[0],p[1]);
                    return 1;
                }
            }
        }
        std::puts("PASS six dispatches, including swapped layouts and the 32 KiB boundary");
        return 0;
    }
}
