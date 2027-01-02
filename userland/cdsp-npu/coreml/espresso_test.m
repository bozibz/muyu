// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifdef MUYU_MIL_TEST
#import "MuyuMIL.h"
#define MODEL_FORMAT "MIL"
#else
#import "MuyuEspresso.h"
#define MODEL_FORMAT "Espresso"
#endif
#include <stdio.h>
#include <string.h>

static int run(NSString *dir, BOOL first, BOOL validate, NSError **error) {
    [MuyuDensePair configureModule:[dir stringByAppendingPathComponent:@"libmuyu_vector.so"]];
#ifdef MUYU_MIL_TEST
    MuyuDensePair *pair = MuyuLoadMILData([NSData dataWithContentsOfFile:@"Standard.mlmodelc/model.mil"],
        [NSData dataWithContentsOfFile:@"Standard.mlmodelc/weights/weight.bin"], error);
#else
    MuyuDensePair *pair = MuyuLoadEspresso([dir stringByAppendingPathComponent:@"Standard.mlmodelc"], error);
#endif
    if (!pair)
        return 1;
    if (validate) {
        printf(MODEL_FORMAT " input=%u output=%u\n", pair.inputCount, pair.outputCount);
        return 0;
    }
    NSData *data = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:@"digits.json"]
                                          options:0
                                            error:error];
    NSArray *cases = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:error] : nil;
    if (![cases isKindOfClass:NSArray.class] || (cases.count != 100 && !(first && cases.count == 1)))
        return 2;
    if (first)
        cases = @[ cases.firstObject ];
    NSArray *inShape = @[ @1, @1, @(pair.inputCount), @(pair.inputHeight), @(pair.inputWidth) ];
    NSArray *outShape = @[ @1, @1, @(pair.outputCount), @(pair.outputHeight), @(pair.outputWidth) ];
    if (pair.rowVector) {
        inShape = @[@(pair.inputHeight), @(pair.inputCount)];
        outShape = @[@(pair.outputHeight), @(pair.outputCount)];
    }
    unsigned inputs = pair.inputCount * pair.inputHeight * pair.inputWidth;
    unsigned outputs = pair.outputCount * pair.outputHeight * pair.outputWidth;
    unsigned matched = 0;
    for (NSDictionary *item in cases) {
        NSArray *pixels = item[@"pixels"], *scores = item[@"scores"];
        if (pixels.count != inputs || scores.count != outputs)
            return 3;
        MLMultiArray *input = [[MLMultiArray alloc] initWithShape:inShape
                                                         dataType:MLMultiArrayDataTypeFloat32
                                                            error:error];
        MLMultiArray *output = [[MLMultiArray alloc] initWithShape:outShape
                                                          dataType:MLMultiArrayDataTypeFloat32
                                                             error:error];
        if (!input || !output)
            return 4;
        for (unsigned i = 0; i < inputs; i++)
            input[i] = pixels[i];
        uint64_t before = MuyuDensePair.hmxCalls;
#if defined(MUYU_CDSP_HOST_MOCK) && defined(MUYU_IMAGE_MAPPED_BATCH)
        struct MuyuNpuBatch *batch = NULL;
        BOOL evaluated = [pair evaluateInputs:@[ input ] outputs:@[ output ] batch:&batch error:error];
#else
        BOOL evaluated = [pair evaluateOnCPUWithInputs:@[ input ] outputs:@[ output ] error:error];
#endif
        if (!evaluated || MuyuDensePair.hmxCalls <= before)
            return 5;
        for (unsigned i = 0; i < outputs; i++) {
            if (output[i].floatValue != [scores[i] floatValue]) {
                fprintf(stderr, "score %u got %g expected %g\n", matched, output[i].floatValue,
                        [scores[i] floatValue]);
                return 6;
            }
            matched++;
        }
    }
    printf(MODEL_FORMAT " evaluations=%llu HMX calls=%llu scores=%u/%lu\n",
           (unsigned long long)MuyuDensePair.completedEvaluations, (unsigned long long)MuyuDensePair.hmxCalls,
           matched, (unsigned long)(cases.count * outputs));
#if defined(MUYU_CDSP_HOST_MOCK) && defined(MUYU_IMAGE_MAPPED_BATCH)
    extern unsigned host_mapped_graphs, host_mapped_rpcs;
    printf("simulated mapped graphs=%u RPCs=%u\n", host_mapped_graphs, host_mapped_rpcs);
#endif
    return 0;
}

int main(int argc, char **argv) {
    BOOL validate = argc == 2 && !strcmp(argv[1], "--validate");
    if (argc > 2 || (argc == 2 && !validate && strcmp(argv[1], "--first")))
        return 64;
    @autoreleasepool {
        NSError *error = nil;
        int rc = run(NSFileManager.defaultManager.currentDirectoryPath, argc == 2, validate, &error);
        if (rc)
            fprintf(stderr, MODEL_FORMAT " failure %d: %s\n", rc, error.description.UTF8String ?: "check failed");
        return rc;
    }
}
