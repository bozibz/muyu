// SPDX-License-Identifier: BSD-2-Clause-Patent
// Hold public MLModel instances concurrently and alternate predictions.
// Read the independent worker counters separately to detect CPU fallback.
#import <CoreML/CoreML.h>

int main(int argc, char **argv) {
    @autoreleasepool {
        BOOL parallel = argc > 1 && !strcmp(argv[1],"--parallel");
        if (parallel) { ++argv; --argc; }
        if (argc < 3 || argc > 17) return 64;
        NSMutableArray<MLModel *> *models = [NSMutableArray array];
        NSMutableArray *inputs = [NSMutableArray array], *references = [NSMutableArray array];
        MLModelConfiguration *config = [MLModelConfiguration new];
        config.computeUnits = MLComputeUnitsCPUAndNeuralEngine;
        NSError *error = nil;
        unsigned failures = 0;
        for (int i=1; i<argc; ++i) {
            NSURL *dir = [NSURL fileURLWithPath:@(argv[i]) isDirectory:YES];
            NSData *data = [NSData dataWithContentsOfURL:[dir URLByAppendingPathComponent:@"digits.json"]];
            if (!data) return 2;
            NSDictionary *item = [[NSJSONSerialization JSONObjectWithData:data options:0 error:&error] firstObject];
            MLModel *model = [MLModel modelWithContentsOfURL:[dir URLByAppendingPathComponent:@"Standard.mlmodelc"]
                                              configuration:config error:&error];
            if (!model) { NSLog(@"load %d: %@",i,error); return 3; }
            NSString *key = model.modelDescription.inputDescriptionsByName.allKeys.firstObject;
            MLMultiArrayConstraint *spec = model.modelDescription.inputDescriptionsByName[key].multiArrayConstraint;
            MLMultiArray *x = [[MLMultiArray alloc] initWithShape:spec.shape dataType:spec.dataType error:&error];
            NSArray *pixels = item[@"pixels"], *scores = item[@"scores"];
            if (!x || x.count!=(NSInteger)pixels.count || !scores.count) return 4;
            for (NSInteger j=0; j<x.count; ++j) x[j]=pixels[j];
            id input = [[MLDictionaryFeatureProvider alloc] initWithDictionary:
                @{key:[MLFeatureValue featureValueWithMultiArray:x]} error:&error];
            if (!input) return 5;
            [models addObject:model];
            [inputs addObject:input];
            [references addObject:scores];
        }
        for (unsigned round=0; round<3; ++round) {
            // Separate model, provider and result slot per concurrent call.
            unsigned status[16] = {};
            unsigned *failed = status;
            void (^predict)(size_t) = ^(size_t i) {
                @autoreleasepool {
                    NSError *error = nil;
                    MLModel *model = models[i];
                    id<MLFeatureProvider> result = [model predictionFromFeatures:inputs[i] error:&error];
                    NSString *key = model.modelDescription.outputDescriptionsByName.allKeys.firstObject;
                    MLMultiArray *y = [result featureValueForName:key].multiArrayValue;
                    NSArray *ref = references[i];
                    if (!y || y.count!=(NSInteger)ref.count) {
                        NSLog(@"prediction %lu: %@",i,error);
                        failed[i] = 1;
                        return;
                    }
                    unsigned mismatches=0;
                    for (NSInteger j=0; j<y.count; ++j)
                        mismatches += y[j].doubleValue != (double)(_Float16)[ref[j] doubleValue];
                    printf("round=%u model=%lu count=%ld mismatches=%u\n",round,i,(long)y.count,mismatches);
                    fflush(stdout);
                    failed[i] = mismatches!=0;
                }
            };
            if (parallel) dispatch_apply(models.count, DISPATCH_APPLY_AUTO, predict);
            else for (NSUInteger i=0; i<models.count; ++i) predict(i);
            for (NSUInteger i=0; i<models.count; ++i) failures += status[i];
        }
        return failures ? 6 : 0;
    }
}
