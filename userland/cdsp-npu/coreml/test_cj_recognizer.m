// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuCJRecognizer.h"
#include "muyu_npu_graph.h"

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 5 && argc != 6) return 64;
        NSData *net = [NSData dataWithContentsOfFile:@(argv[1])];
        NSData *blob = [NSData dataWithContentsOfFile:@(argv[2])];
        NSData *image = [NSData dataWithContentsOfFile:@(argv[3])];
        [MuyuDensePair configureModule:[NSFileManager.defaultManager.currentDirectoryPath
            stringByAppendingPathComponent:@"libmuyu_vector.so"]];
        NSError *error = nil;
#ifdef MUYU_CDSP_HOST_MOCK
        MuyuNpuBatch **slot = NULL;
#else
        MuyuNpuBatch *batch = NULL, **slot = &batch;
#endif
        if (MuyuCJRecognize(blob,net,image,slot,&error) ||
            MuyuCJRecognize(net,blob,[NSData data],slot,&error) || MuyuDensePair.hmxCalls) return 1;
        NSData *result = MuyuCJRecognize(net,blob,image,slot,&error);
#ifndef MUYU_CDSP_HOST_MOCK
        if (muyu_npu_end_batch(slot)) return 2;
#endif
        printf("products=%llu graphs=%llu rows=%lu\n",MuyuDensePair.hmxCalls,
               MuyuDensePair.completedEvaluations,result.length/sizeof(MuyuCJRow));
        if (!result || !MuyuDensePair.hmxCalls) {
            fprintf(stderr,"%s\n",error.description.UTF8String ?: "layout failure");
            return 3;
        }
        if (argc == 6) {
            NSData *codes = [NSData dataWithContentsOfFile:@(argv[5])];
            NSString *text = MuyuCJText(result,codes);
            if (!text || MuyuCJText(result,image)) return 5;
            printf("text=%s\n",text.UTF8String);
        }
        return [result writeToFile:@(argv[4]) atomically:YES] ? 0 : 4;
    }
}
