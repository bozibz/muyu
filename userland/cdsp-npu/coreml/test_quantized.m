// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuQuantized.h"
#include "muyu_npu_graph.h"
#include <stdio.h>

// Isolated layer test, never publishes a program or submits to aned.
int main(int argc, char **argv) {
    if (argc != 3)
        return 64;
    @autoreleasepool {
        NSData *mil = [NSData dataWithContentsOfFile:@(argv[1])];
        NSData *weights = [NSData dataWithContentsOfFile:@(argv[2])];
        NSDictionary *d = MuyuDecodeBlockwise(mil, weights);
        if (!d)
            return 1;
        unsigned long count = 0;
        NSMutableData *all = [NSMutableData data];
        for (NSString *key in [d.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
            MuyuQuantizedTensor *tensor = d[key];
            count += tensor.values.length / 2;
            [all appendData:tensor.values];
        }
        printf("constants=%lu coefficients=%lu\n", d.count, count);
        if (![all writeToFile:@"decoded.bin" atomically:YES])
            return 2;
        NSData *input = [NSData dataWithContentsOfFile:@"input.bin"];
        if (!input)
            return 0;
        NSString *path = [NSFileManager.defaultManager.currentDirectoryPath
            stringByAppendingPathComponent:@"libmuyu_vector.so"];
        [MuyuDensePair configureModule:path];
#ifdef MUYU_CDSP_HOST_MOCK
        MuyuNpuBatch **slot = NULL;
#else
        MuyuNpuBatch *batch = NULL, **slot = &batch;
#endif
        NSError *error = nil;
        NSData *first = MuyuTiledConv(input, 480, 480, d[@"const_2_to_fp160"], d[@"const_3_to_fp160"], 2, 1, 1,
                                      YES, slot, &error);
        uint64_t calls = MuyuDensePair.hmxCalls;
        NSData *second = first ? MuyuTiledConv(first, 240, 240, d[@"const_4_to_fp160"], d[@"const_5_to_fp160"], 2,
                                               0, 1, NO, slot, &error)
                               : nil;
        uint64_t shortcut = MuyuDensePair.hmxCalls;
        NSData *branch = second ? MuyuTiledConv(first, 240, 240, d[@"const_6_to_fp160"], d[@"const_7_to_fp160"], 1,
                                                0, 1, YES, slot, &error)
                                : nil;
        uint64_t project = MuyuDensePair.hmxCalls;
        NSData *grouped = branch ? MuyuTiledConv(branch, 240, 240, d[@"const_8_to_fp160"], d[@"const_9_to_fp160"],
                                                 2, 1, 6, YES, slot, &error)
                                 : nil;
#ifndef MUYU_CDSP_HOST_MOCK
        if (muyu_npu_end_batch(slot))
            return 3;
#endif
        printf("products=%llu,%llu,%llu,%llu tiles=%llu\n", calls, shortcut - calls, project - shortcut,
               MuyuDensePair.hmxCalls - project, MuyuDensePair.completedEvaluations);
        if (!grouped || !calls || shortcut <= calls || project <= shortcut || MuyuDensePair.hmxCalls <= project) {
            fprintf(stderr, "%s\n", error.description.UTF8String ?: "invalid convolution");
            return 4;
        }
        if (![branch writeToFile:@"branch.bin" atomically:YES] ||
            ![grouped writeToFile:@"grouped.bin" atomically:YES] ||
            ![first writeToFile:@"first.bin" atomically:YES] || ![second writeToFile:@"second.bin" atomically:YES])
            return 5;
    }
    return 0;
}
