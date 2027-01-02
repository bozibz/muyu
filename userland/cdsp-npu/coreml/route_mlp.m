// SPDX-License-Identifier: BSD-2-Clause-Patent
// Console verifier for opt-in MLModel clients. Expected bytes are read by
// this harness only, after the router has selected and returned a result.
#import "MuyuMLPRoute.h"
#include <stdio.h>
#include <time.h>

int main(int argc, char **argv) {
    if (argc < 4) return 64;
    @autoreleasepool {
        MLModelConfiguration *config = [MLModelConfiguration new];
#ifdef MUYU_METAL_ROUTING
        BOOL metal =
            !strcmp(argv[2], "metal") || !strcmp(argv[2], "adaptive") || !strcmp(argv[2], "adaptive_split");
        if (!metal)
#endif
        {
            if (!strcmp(argv[2], "cpu"))
                config.computeUnits = MLComputeUnitsCPUOnly;
            else if (!strcmp(argv[2], "cpu_ne"))
                config.computeUnits = MLComputeUnitsCPUAndNeuralEngine;
            else if (!strcmp(argv[2], "cpu_gpu"))
                config.computeUnits = MLComputeUnitsCPUAndGPU;
            else if (!strcmp(argv[2], "all_main"))
                config.functionName = @"main";
            else if (strcmp(argv[2], "all"))
                return 64;
        }
        NSError *e = nil;
        MuyuMLPRoute *route = [[MuyuMLPRoute alloc] initWithContentsOfURL:[NSURL fileURLWithPath:@(argv[1])]
                                                            configuration:config
                                                                    error:&e];
        if (!route) {
            fprintf(stderr, "route unavailable (%s)\n", e.localizedDescription.UTF8String);
            return 1;
        }
        int status = 0;
        static const char *labels[] = {"source", "dense", "split", "memory", "reference", "none", "gpu"};
#ifdef MUYU_METAL_ROUTING
        if (metal) {
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            MuyuMetalMode mode = !strcmp(argv[2], "metal")      ? MuyuGPUControl
                                 : !strcmp(argv[2], "adaptive") ? MuyuAdaptive
                                                                : MuyuSplitControl;
            if (![route enableMetalDevice:device mode:mode error:&e]) {
                fprintf(stderr, "Metal graph unavailable (%s)\n", e.localizedDescription.UTF8String);
                return 10;
            }
            printf("metal_device=%s driver_extension=%d\n", device.name.UTF8String,
                   [device respondsToSelector:@selector(newMuyuDense3GraphWithWeights:neuralCandidate:error:)]);
        }
#endif
        for (int i = 3; i < argc; ++i)
            @autoreleasepool {
                NSString *d = @(argv[i]);
                NSData *data = [NSData dataWithContentsOfFile:[d stringByAppendingPathComponent:@"input.bin"]];
                if (data.length != 32768) return 2;
                MLMultiArray *x = [[MLMultiArray alloc] initWithShape:@[ @64, @256 ]
                                                             dataType:MLMultiArrayDataTypeFloat16
                                                              strides:@[ @256, @1 ]];
                __block BOOL loaded = NO;
                [x getMutableBytesWithHandler:^(void *p, NSInteger len, NSArray *s) {
                    if (p && len >= 32768 && [s isEqual:@[ @256, @1 ]]) {
                        memcpy(p, data.bytes, 32768);
                        loaded = YES;
                    }
                }];
                if (!loaded) return 3;
                if (i % 2 == 0) {
                    MLMultiArray *padded = [[MLMultiArray alloc] initWithShape:x.shape
                                                                      dataType:x.dataType
                                                                       strides:@[ @261, @1 ]];
                    if (!padded) return 3;
                    [x transferToMultiArray:padded];
                    x = padded;
                }
                MuyuMLPDecision result;
                uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
                MLMultiArray *y = [route prediction:x decision:&result error:&e];
                uint64_t elapsed = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start;
                if (!y) {
                    fprintf(stderr, "prediction failed (%s)\n", e.localizedDescription.UTF8String);
                    return 4;
                }
                NSData *target =
                    [NSData dataWithContentsOfFile:[d stringByAppendingPathComponent:@"expected.bin"]];
                __block BOOL verified = NO;
                [y getBytesWithHandler:^(const void *p, NSInteger len) {
                    verified = p && len >= 16384 && target.length == 16384 && !memcmp(target.bytes, p, 16384);
                }];
                printf("sample=%d mode=%s original=%u/%u dense=%u/%u split=%u/%u attempted=%u failed=%u "
                       "mismatched=%u unequal=%u,%u,%u selected=%s exact=%d verify_ms=%.3f "
                       "coreml_ms=%.3f,%.3f,%.3f total_ms=%.3f memory=%u/%u memory_wrong=%u memory_ms=%.3f\n",
                       i - 3, argv[2], [route preferredANE:0], [route operations:0], [route preferredANE:1],
                       [route operations:1], [route preferredANE:2], [route operations:2], result.attempted,
                       result.failed, result.mismatched, result.unequal[0], result.unequal[1],
                       result.unequal[2], labels[result.selected], verified, result.referenceNs / 1e6,
                       result.predictionNs[0] / 1e6, result.predictionNs[1] / 1e6, result.predictionNs[2] / 1e6,
                       elapsed / 1e6, [route preferredANE:MuyuMLPMemory], [route operations:MuyuMLPMemory],
                       result.unequal[MuyuMLPMemory], result.predictionNs[MuyuMLPMemory] / 1e6);
                if (!verified) return 8;
#ifdef MUYU_METAL_ROUTING
                if (metal) {
                    MuyuGraphReport r = result.metal;
                    printf("frame=%llu candidate=%s candidate_plan=%u/%u attempted=%u mismatch=%u failed=%u "
                           "timeout=%u "
                           "selected=%s next=%u pairs=%u cycles=%u neural_first=%d gpu_ns=%llu neural_ns=%llu "
                           "median_gpu_ns=%llu median_neural_ns=%llu gpu_wrong=%u neural_wrong=%u\n",
                           r.frame, labels[result.neuralCandidate], result.candidatePreferred,
                           result.candidateOps, r.attempted, r.mismatch, r.failed, r.timedOut,
                           labels[result.selected], r.next, r.samples, r.decisions, r.neuralFirst, r.gpuNs,
                           r.neuralNs, r.medianGpuNs, r.medianNeuralNs, r.gpuUnequal, r.neuralUnequal);
                    if (result.selected == MuyuMLPCPU || result.selected == MuyuMLPNone) status = 9;
                    continue;
                }
#endif
                if (result.selected == MuyuMLPCPU ||
                    (config.computeUnits != MLComputeUnitsCPUOnly &&
                     config.computeUnits != MLComputeUnitsCPUAndGPU && ![route preferredANE:result.selected]))
                    status = 9;
            }
        return status;
    }
}
