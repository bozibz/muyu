// SPDX-License-Identifier: BSD-2-Clause-Patent
// Replay the make_large_conv fixture through both padded FP32 boundaries.
#import "MuyuAneCache.h"
#include "MuyuAnePlanes.h"
#include <stdio.h>

static NSData *file(const char *path) {
    return [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:path]];
}

int main(int argc, char **argv) {
    if (argc != 5) return 64;
    @autoreleasepool {
        MuyuConvPlan plan;
        MuyuAneNames names;
        NSArray *weights = MuyuNativeConvData(file(argv[1]), file(argv[2]), file(argv[3]), &plan, &names);
        if (!weights || plan.inputs != 32 || plan.input.height != 64 || plan.input.width != 64 ||
            plan.filters[0].outputs != 64 || plan.output.height != 62 || plan.output.width != 62)
            return 1;
        [MuyuDensePair configureModule:[NSFileManager.defaultManager.currentDirectoryPath
                                        stringByAppendingPathComponent:@"libmuyu_vector.so"]];
        NSError *error = nil;
        MuyuDensePair *pair = [[MuyuDensePair alloc] initWithHeight:64 width:64 stages:plan.stages
                                  widths:@[@32,@64] reluMask:0 error:&error];
        if (![pair setWeightData:weights error:&error]) return 2;
        NSData *json = file(argv[4]);
        NSArray *cases = json ? [NSJSONSerialization JSONObjectWithData:json options:0 error:&error] : nil;
        if (![cases isKindOfClass:NSArray.class] || cases.count != 1) return 3;
        NSArray *pixels = cases[0][@"pixels"], *scores = cases[0][@"scores"];
        if (pixels.count != 131072 || scores.count != 246016) return 4;
        NSMutableData *input = [NSMutableData dataWithLength:524288];
        NSMutableData *packed = [NSMutableData dataWithLength:262144];
        NSMutableData *output = [NSMutableData dataWithLength:1015808];
        float *src = input.mutableBytes;
        for (unsigned i = 0; i < pixels.count; ++i) src[i] = [pixels[i] floatValue];
        if (!muyu_ane_copy_typed_planes(packed.mutableBytes, packed.length, src, input.length,
                                         32, plan.input, MuyuAneFP32, true)) return 5;
        NSData *result = [pair evaluatePacked:packed batch:NULL error:&error];
        if (!result) {
            fprintf(stderr, "%s\n", error.localizedDescription.UTF8String ?: "evaluation failed");
            return 6;
        }
        memset(output.mutableBytes, 0xa5, output.length);
        if (!muyu_ane_copy_typed_planes(output.mutableBytes, output.length, result.bytes, result.length,
                                         64, plan.output, MuyuAneFP32, false)) return 7;
        const float *dst = output.bytes;
        for (unsigned i = 0; i < scores.count; ++i)
            if (dst[(i/62)*64+i%62] != [scores[i] floatValue]) return 8;
        for (unsigned row = 0; row < 64*62; ++row)
            if (memcmp(dst+row*64+62, "\xa5\xa5\xa5\xa5\xa5\xa5\xa5\xa5", 8)) return 9;
#ifdef MUYU_CDSP_HOST_MOCK
        const char *backend = "simulated";
#else
        const char *backend = "HMX";
#endif
        printf("native FP32 replay scores=%lu/%lu padding=ok %s products=%llu\n",
               (unsigned long)scores.count, (unsigned long)scores.count, backend, MuyuDensePair.hmxCalls);
        // Two activation digits for 60 full groups, one packed tail.
        unsigned expected = [cases[0][@"midpoint"] boolValue] ? 2178 : 1098;
        return MuyuDensePair.hmxCalls == expected ? 0 : 10;
    }
}
