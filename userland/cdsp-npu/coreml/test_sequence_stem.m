// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuSequenceStem.h"
#include "muyu_npu_graph.h"

// Isolated orientation stem fixture. No system model registration.
int main(int argc, char **argv) {
    BOOL cj = argc == 5 && !strcmp(argv[1],"--cj");
    if (cj) ++argv;
    else if (argc != 4) return 64;
    @autoreleasepool {
        NSData *program = [NSData dataWithContentsOfFile:@(argv[1])];
        NSData *blob = [NSData dataWithContentsOfFile:@(argv[2])];
        NSArray *layers;
        if (cj) {
            layers = MuyuDecodeCJStem(program,blob);
            if (!layers || MuyuDecodeCJStem(blob,program)) return 1;
        } else {
            NSDictionary *norms = nil;
            NSDictionary *weights = MuyuDecodeSequenceWeights(program,blob,&norms);
            NSMutableArray *values = [NSMutableArray array];
            for (unsigned i = 0; i < 22; ++i) {
                id t = weights[[NSString stringWithFormat:@"const_%u_to_fp160", i]];
                if (!t) return 1;
                [values addObject:t];
            }
            layers = values;
        }
        __typeof__(&MuyuSequenceStem) evaluate = cj ? MuyuCJStem : MuyuSequenceStem;
        NSData *input = [NSData dataWithContentsOfFile:@(argv[3])];
        if (!input.length || input.length > 64 * 3000 || input.length % 64) return 2;
        [MuyuDensePair configureModule:[NSFileManager.defaultManager.currentDirectoryPath
            stringByAppendingPathComponent:@"libmuyu_vector.so"]];
        NSError *error = nil;
#ifdef MUYU_CDSP_HOST_MOCK
        MuyuNpuBatch **slot = NULL;
#else
        MuyuNpuBatch *batch = NULL, **slot = &batch;
#endif
#ifdef MUYU_CDSP_HOST_MOCK
        // Reject malformed layouts before any hardware submission.
        NSMutableArray *wrong = [layers mutableCopy];
        [wrong exchangeObjectAtIndex:20 withObjectAtIndex:21];
        if (evaluate(input, (unsigned)(input.length / 64), wrong, slot, &error) ||
            evaluate([NSMutableData dataWithLength:64 * 1088], 1088, layers, slot, &error) ||
            evaluate(input, 0, layers, slot, &error) || MuyuDensePair.hmxCalls) return 6;
#endif
        NSData *out = evaluate(input, (unsigned)(input.length / 64), layers, slot, &error);
#ifndef MUYU_CDSP_HOST_MOCK
        if (muyu_npu_end_batch(slot)) return 3;
#endif
        if (!out || !MuyuDensePair.hmxCalls) {
            fprintf(stderr, "stem failed: %s\n", error.description.UTF8String ?: "layout");
            return 4;
        }
        printf("products=%llu elements=%lu\n", MuyuDensePair.hmxCalls, out.length / 2);
        return [out writeToFile:@"stem.bin" atomically:YES] ? 0 : 5;
    }
}
