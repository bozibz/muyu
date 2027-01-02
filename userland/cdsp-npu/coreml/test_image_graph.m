// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuImageGraph.h"
#include "muyu_npu_graph.h"
#include <stdio.h>

int main(int argc, char **argv) {
    if (argc != 3 && argc != 4)
        return 64;
    @autoreleasepool {
        NSError *error = nil;
        MuyuImageGraph *graph = [MuyuImageGraph graphWithMIL:[NSData dataWithContentsOfFile:@(argv[1])]
                                                     weights:[NSData dataWithContentsOfFile:@(argv[2])]
                                                       error:&error];
        if (!graph) {
            fprintf(stderr, "parse failed: %s\n", error.description.UTF8String ?: "unsupported");
            return 1;
        }
        printf("input=%ux%u convolutions=%u outputs=%lu\n", graph.width, graph.height, graph.convolutions,
               graph.outputs.count);
        fflush(stdout);
        if (argc == 3)
            return 0;
        if (!strcmp(argv[3], "--coefficients")) {
            NSData *asset = [NSData dataWithContentsOfFile:@"model.hwx"];
            if (![graph matchesHWXCoefficients:asset]) return 7;
#ifdef MUYU_CDSP_HOST_MOCK
            // Byte positions in the v9 TextRecognition test fixture only.
            // Cover the scalar immediates, zero points, masks, codes, grouped
            // convolution, second bank of a wide layer and the last scalar row.
            NSUInteger offsets[] = {261296, 261300, 327680+128, 327680+132, 327680+136,
                327680+141, 327680+143, 327680+7305, 327680+2275792, 327680+1376321};
            NSMutableData *bad = [asset mutableCopy];
            for (unsigned i = 0; i < sizeof(offsets)/sizeof(offsets[0]); ++i) {
                if (offsets[i] >= bad.length) return 8;
                ((uint8_t *)bad.mutableBytes)[offsets[i]] ^= 1;
                if ([graph matchesHWXCoefficients:bad]) return 9;
                ((uint8_t *)bad.mutableBytes)[offsets[i]] ^= 1;
            }
            if ([graph matchesHWXCoefficients:[asset subdataWithRange:NSMakeRange(0, 131072)]]) return 10;
            puts("Rejected altered HWX coefficients and truncated asset");
#endif
            puts("HWX convolution records verified");
            return 0;
        }
        if (!strcmp(argv[3], "--layout")) {
            if (![graph matchesHWXLayout:[NSData dataWithContentsOfFile:@"metadata"]])
                return 6;
            puts("HWX layout verified");
            return 0;
        }
        [MuyuDensePair configureModule:[NSFileManager.defaultManager.currentDirectoryPath
                                           stringByAppendingPathComponent:@"libmuyu_vector.so"]];
#ifdef MUYU_CDSP_HOST_MOCK
        MuyuNpuBatch **slot = NULL;
#else
        MuyuNpuBatch *batch = NULL, **slot = &batch;
#endif
        NSArray *outputs = [graph evaluateBGRA:[NSData dataWithContentsOfFile:@(argv[3])] batch:slot error:&error];
#ifndef MUYU_CDSP_HOST_MOCK
        if (muyu_npu_end_batch(slot))
            return 3;
        printf("computeRPCs=%llu\n", muyu_npu_batch_rpcs());
#endif
        printf("products=%llu tiles=%llu\n", MuyuDensePair.hmxCalls, MuyuDensePair.completedEvaluations);
        if (!outputs || !MuyuDensePair.hmxCalls) {
            fprintf(stderr, "evaluation failed: %s\n", error.description.UTF8String ?: "invalid output");
            return 4;
        }
        for (NSUInteger i = 0; i < outputs.count; ++i) {
            NSString *path = [NSString stringWithFormat:@"result%lu.bin", (unsigned long)i];
            if (![outputs[i] writeToFile:path atomically:YES])
                return 5;
            printf("%s %s\n", graph.outputs[i].UTF8String,
                   [graph.outputShapes[i] componentsJoinedByString:@"x"].UTF8String);
        }
    }
    return 0;
}
