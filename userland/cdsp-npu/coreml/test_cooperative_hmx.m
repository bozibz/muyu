// SPDX-License-Identifier: BSD-2-Clause-Patent
// Submit the same actual input to Metal and the host-only FastRPC
// adapter. No CDSP operations escape the in-memory transport.
#import "../../metal/driver/MuyuMetalGraph.h"
#import "MuyuMIL.h"
#include "dense3_mock.h"
#include <assert.h>
#include <stdio.h>

static NSData *readData(NSString *dir, NSString *name) {
    NSData *value = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:name]];
    assert(value.length);
    return value;
}

int main(int argc, char **argv) {
    if (argc < 4) return 64;
    @autoreleasepool {
        NSString *directory = @(argv[1]), *module = @(argv[2]);
        NSData *prog = readData(directory, @"model.mil"), *blob = readData(directory, @"weights/weight.bin");
        NSArray *weights = MuyuMILReadDense3(prog, blob, NULL, NULL);
        [MuyuDensePair configureModule:module];
        [MuyuDensePair configureDense3Module:module];
        MuyuDensePair *pair = MuyuLoadMILData(prog, blob, NULL);
        assert(pair.dense3Eligible);
        id<MTLDevice> gpu = MTLCreateSystemDefaultDevice();
        if (!gpu) return 77;
        dense3_mock_begin();
        for (unsigned attempt = 0; attempt < 2; ++attempt) {
            dense3_mock_fault(attempt ? 23 : 0);
            id<MuyuMetalGraph> graph = MuyuCreateMetalGraph(
                gpu, weights,
                ^NSData *(NSData *input) {
                    MuyuNpuBatch *session = NULL;
                    NSData *y = [pair evaluatePacked:input batch:&session error:NULL];
                    if (muyu_npu_end_batch(&session)) return nil;
                    return y;
                },
                NULL);
            assert(graph);
            for (int i = 3; i < argc && i < 11; ++i)
                @autoreleasepool {
                    NSData *x = readData(@(argv[i]), @"input.bin");
                    MuyuGraphReport r = {0};
                    unsigned pending = dense3_mock_invocations();
                    NSData *actual = [graph predictHalfRows:x report:&r error:NULL];
                    assert([actual isEqual:readData(@(argv[i]), @"expected.bin")]);
                    assert(r.selected == MuyuGraphGPU && !r.mismatch && !r.timedOut);
                    if (!attempt) {
                        assert(r.attempted == 3 && !r.failed && dense3_mock_invocations() == pending + 1);
                    } else if (i == 3) {
                        assert(r.attempted == 3 && r.failed == 2 && dense3_mock_invocations() == pending + 1);
                    } else {
                        assert(r.attempted == 1 && !r.failed && dense3_mock_invocations() == pending);
                    }
                }
        }
        assert(MuyuDensePair.dense3Rejected == 1);
        dense3_mock_end();
        puts("PASS real Metal and simulated HMX paired inputs, corrupted response and GPU fallback");
    }
}
