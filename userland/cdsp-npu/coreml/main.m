// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuDensePair.h"
#include <stdio.h>

static int report(NSError *error) {
    fprintf(stderr, "Core ML error: %s\n", error.description.UTF8String ?: "missing feature or test data");
    return 1;
}

static int run(NSString *directory) {
    NSString *module = [directory stringByAppendingPathComponent:@"libmuyu_vector.so"];
    [MuyuDensePair configureModule:module];
    NSError *err = nil;
    NSString *json = [directory stringByAppendingPathComponent:@"digits.json"];
    NSData *data = [NSData dataWithContentsOfFile:json options:0 error:&err];
    if (!data)
        return report(err);
    NSArray *cases = [NSJSONSerialization JSONObjectWithData:data options:0 error:&err];
    if (![cases isKindOfClass:NSArray.class] || !cases.count)
        return report(err);
    NSURL *url = [NSURL fileURLWithPath:[directory stringByAppendingPathComponent:@"Digits.mlmodelc"]];
    MLModelConfiguration *config = [MLModelConfiguration new];
    // Core ML schedules the custom callback on the CPU. That callback submits
    // both dense layers to the local Hexagon module in a single graph.
    config.computeUnits = MLComputeUnitsCPUOnly;
    MLModel *model = [MLModel modelWithContentsOfURL:url configuration:config error:&err];
    if (!model)
        return report(err);
    unsigned correct = 0, matched = 0;
    uint64_t totalCalls = 0;
    for (NSDictionary *item in cases)
        @autoreleasepool {
            NSArray *pixels = item[@"pixels"], *scores = item[@"scores"];
            if (pixels.count != 64 || scores.count != 10 || !item[@"label"])
                return report(nil);
            MLMultiArray *input = [[MLMultiArray alloc] initWithShape:@[ @64 ]
                                                             dataType:MLMultiArrayDataTypeFloat32
                                                                error:&err];
            if (!input)
                return report(err);
            for (NSInteger i = 0; i < 64; i++)
                input[i] = pixels[i];
            id<MLFeatureProvider> request = [[MLDictionaryFeatureProvider alloc]
                initWithDictionary:@{@"pixels" : [MLFeatureValue featureValueWithMultiArray:input]}
                             error:&err];
            if (!request)
                return report(err);
            uint64_t before = MuyuDensePair.hmxCalls, runs = MuyuDensePair.completedEvaluations;
            id<MLFeatureProvider> pred = [model predictionFromFeatures:request error:&err];
            if (!pred)
                return report(err);
            MLMultiArray *result = [pred featureValueForName:@"scores"].multiArrayValue;
            uint64_t calls = MuyuDensePair.hmxCalls - before;
            if (!calls || MuyuDensePair.completedEvaluations != runs + 1 || result.count != 10)
                return report(nil);
            totalCalls += calls;
            int top = 0;
            for (NSInteger i = 0; i < 10; i++) {
                if (result[i].floatValue != [scores[i] floatValue]) {
                    fprintf(stderr, "score %ld got %g expected %g\n", (long)i, result[i].floatValue,
                            [scores[i] floatValue]);
                    return 1;
                }
                ++matched;
                if (result[i].floatValue > result[top].floatValue)
                    top = (int)i;
            }
            correct += top == [item[@"label"] intValue];
        }
    printf("Core ML MuyuDensePair evaluations=%llu HMX calls=%llu scores=%u/%lu labels=%u/%lu\n",
           (unsigned long long)MuyuDensePair.completedEvaluations, (unsigned long long)totalCalls, matched,
           (unsigned long)(cases.count * 10), correct, (unsigned long)cases.count);
    return 0;
}

int main(void) {
    @autoreleasepool {
        return run(NSFileManager.defaultManager.currentDirectoryPath);
    }
}
