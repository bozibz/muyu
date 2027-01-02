// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ordinary Core ML client. No Muyu graph, IOConnect or private framework calls.
#import <CoreML/CoreML.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#ifdef MUYU_EXACT_PROFILE
#include <sys/resource.h>
extern void MuyuExactProfile(uint64_t *, uint64_t *, uint64_t *);
static BOOL cpuOnly, padded;

static MLMultiArray *padRows(MLMultiArray *input) {
    NSMutableArray *strides = [NSMutableArray array];
    NSUInteger step = 1;
    for (NSNumber *axis in input.shape.reverseObjectEnumerator) {
        [strides insertObject:@(step) atIndex:0];
        step *= axis.unsignedIntegerValue;
        if (strides.count == 1) step += 5;
    }
    MLMultiArray *strided = [[MLMultiArray alloc] initWithShape:input.shape dataType:input.dataType strides:strides];
    if (!strided || ![strided.strides isEqual:strides] || [strided.strides isEqual:input.strides])
        return nil;
    [input transferToMultiArray:strided];
    return strided;
}
#endif

static int compareTime(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

// The optional direct probe classifies an unmodified MLModel result after
// inference. Agreement with an ordered half FMA is diagnostic only.
static BOOL compareFMA;
static int reportRounding(MLMultiArray *output) {
    if (output.dataType != MLMultiArrayDataTypeFloat16 || ![output.shape isEqual:@[@64, @128]]) return 4;
    NSData *layer = [NSData dataWithContentsOfFile:@"expected.bin"];
    NSData *step = [NSData dataWithContentsOfFile:@"step.bin"];
    if (layer.length != 16384 || step.length != 16384) return 4;
    MLMultiArray *packed = [[MLMultiArray alloc] initWithShape:output.shape dataType:output.dataType
                                                       strides:@[@128, @1]];
    if (!packed || ![packed.strides isEqual:@[@128, @1]]) return 4;
    [output transferToMultiArray:packed];
    __block int status = 4;
    [packed getBytesWithHandler:^(const void *p, NSInteger length) {
        if (!p || length < 16384 || (((uintptr_t)p | (uintptr_t)layer.bytes | (uintptr_t)step.bytes) & 1))
            return;
        const uint16_t *actual = p, *a = layer.bytes, *b = step.bytes;
        unsigned different = 0, layerErrors = 0, stepErrors = 0;
        for (unsigned i = 0; i < 8192; ++i) {
            if ((a[i] & 0x7c00) == 0x7c00 || (b[i] & 0x7c00) == 0x7c00) return;
            different += a[i] != b[i];
            layerErrors += actual[i] != a[i];
            stepErrors += actual[i] != b[i];
        }
        printf("halfwords=8192 unequal_layer=%u unequal_step=%u references_differ=%u\n",
               layerErrors, stepErrors, different);
        status = layerErrors ? 8 : 0;
    }];
    return status;
}

static NSUInteger elements(NSArray<NSNumber *> *shape) {
    if (shape.count < 1 || shape.count > 4 || (shape.count == 4 && shape.firstObject.unsignedIntegerValue != 1))
        return 0;
    NSUInteger count = 1;
    for (NSNumber *axis in shape) {
        NSUInteger dim = axis.unsignedIntegerValue;
        if (!dim || dim > 1048576 / count)
            return 0;
        count *= dim;
    }
    return count;
}

static int evaluate(NSURL *url, BOOL useDefault, BOOL direct);

static int run(NSString *filename, BOOL useDefault, BOOL direct) {
    NSURL *source = [NSURL fileURLWithPath:filename];
    if (![filename.pathExtension isEqualToString:@"mlpackage"] &&
        ![filename.pathExtension isEqualToString:@"mlmodel"])
        return evaluate(source, useDefault, direct);

    NSError *error = nil;
    NSURL *compiled = [MLModel compileModelAtURL:source error:&error];
    if (!compiled) {
        fprintf(stderr, "compile: %s\n", error.description.UTF8String);
        return 13;
    }
    printf("compiled=%s\n", filename.lastPathComponent.UTF8String);
    int status;
    @autoreleasepool {
        status = evaluate(compiled, useDefault, direct);
    }
    if (![NSFileManager.defaultManager removeItemAtURL:compiled error:&error]) {
        fprintf(stderr, "cleanup: %s\n", error.description.UTF8String);
        return status ? status : 14;
    }
    return status;
}

static int describePlan(NSURL *url, MLModelConfiguration *config, unsigned *selected, NSUInteger *total) {
    printf("available: %s\n", MLModel.availableComputeDevices.description.UTF8String);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block MLComputePlan *plan = nil;
    [MLComputePlan loadContentsOfURL:url
                       configuration:config
                   completionHandler:^(MLComputePlan *p, NSError *e) {
                       if (e)
                           fprintf(stderr, "plan: %s\n", e.description.UTF8String);
                       plan = p;
                       dispatch_semaphore_signal(done);
                   }];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)))
        return 1;
    if (!plan.modelStructure) return 1;
    unsigned preferred = 0;
    NSMutableArray *layers = [NSMutableArray array], *operations = [NSMutableArray array];
    NSArray *children = plan.modelStructure.pipeline.subModels;
    unsigned unassigned = 0;
    for (MLModelStructure *part in children ?: @[plan.modelStructure]) {
        if (part.neuralNetwork)
            [layers addObjectsFromArray:part.neuralNetwork.layers];
        else if (part.program.functions[@"main"])
            [operations addObjectsFromArray:part.program.functions[@"main"].block.operations];
        else
            ++unassigned;
    }
    // MLComputePlan does not give a device assignment for a custom
    // model. Report these separately from the native projections.
    if (children)
        printf("pipeline_submodels=%lu unassigned=%u\n", (unsigned long)children.count, unassigned);
    for (MLModelStructureNeuralNetworkLayer *layer in layers) {
        MLComputePlanDeviceUsage *usage = [plan computeDeviceUsageForNeuralNetworkLayer:layer];
        id device = usage.preferredComputeDevice;
        printf("%s preferred=%s supported=%s\n", layer.name.UTF8String,
               device ? NSStringFromClass([device class]).UTF8String : "unknown",
               usage.supportedComputeDevices.description.UTF8String ?: "unknown");
        if ([device isKindOfClass:MLNeuralEngineComputeDevice.class])
            preferred++;
    }
    unsigned linear = 0, linearANE = 0, relu = 0, reluANE = 0, reluUnassigned = 0;
    for (MLModelStructureProgramOperation *op in operations) {
        MLComputePlanDeviceUsage *usage = [plan computeDeviceUsageForMLProgramOperation:op];
        id device = usage.preferredComputeDevice;
        BOOL neural = [device isKindOfClass:MLNeuralEngineComputeDevice.class];
        if ([op.operatorName isEqual:@"ios16.linear"]) {
            ++linear;
            linearANE += neural;
        } else if ([op.operatorName isEqual:@"ios16.relu"]) {
            ++relu;
            reluANE += neural;
            reluUnassigned += !usage;
        }
        printf("%s preferred=%s supported=%s\n", op.operatorName.UTF8String,
               device ? NSStringFromClass([device class]).UTF8String : "unknown",
               usage.supportedComputeDevices.description.UTF8String ?: "unknown");
        if (neural) preferred++;
    }
    if (linear)
        printf("linear_ane=%u/%u relu_ane=%u/%u relu_unassigned=%u\n",
               linearANE, linear, reluANE, relu, reluUnassigned);
    *selected = preferred;
    *total = layers.count + operations.count;
    return 0;
}

static int evaluate(NSURL *url, BOOL useDefault, BOOL direct) {
    MLModelConfiguration *config = [MLModelConfiguration new];
    if (!useDefault)
        config.computeUnits = MLComputeUnitsCPUAndNeuralEngine;
#ifdef MUYU_EXACT_PROFILE
    if (cpuOnly) config.computeUnits = MLComputeUnitsCPUOnly;
#endif
    unsigned preferred = 0;
    NSUInteger operations = 0;
    if (!direct && describePlan(url, config, &preferred, &operations))
        return 1;
    NSError *error = nil;
    MLModel *model = [MLModel modelWithContentsOfURL:url configuration:config error:&error];
    if (!model) {
        fprintf(stderr, "load: %s\n", error.description.UTF8String);
        return 2;
    }
    NSData *data = [NSData dataWithContentsOfFile:@"digits.json"];
    NSArray *cases = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:&error] : nil;
    if (cases.count != 100 && cases.count != 1)
        return 3;
    if (model.modelDescription.inputDescriptionsByName.count != 1 ||
        model.modelDescription.outputDescriptionsByName.count != 1)
        return 4;
    NSString *source = model.modelDescription.inputDescriptionsByName.allKeys.firstObject;
    NSString *target = model.modelDescription.outputDescriptionsByName.allKeys.firstObject;
    MLMultiArrayConstraint *inputConstraint = model.modelDescription.inputDescriptionsByName[source].multiArrayConstraint;
    NSArray *inputShape = inputConstraint.shape;
    MLMultiArrayDataType inputType = inputConstraint.dataType == MLMultiArrayDataTypeFloat16 ?
        MLMultiArrayDataTypeFloat16 : MLMultiArrayDataTypeFloat32;
    NSArray *outputShape = model.modelDescription.outputDescriptionsByName[target].multiArrayConstraint.shape;
    NSUInteger width = elements(inputShape), count = elements(outputShape);
    if (!width || !count)
        return 4;
    uint64_t elapsed[100];
    double worst = 0;
    unsigned normalized = 0;
    NSUInteger normalizedRows = 0;
    unsigned sample = 0, labeled = 0, correct = 0;
    for (NSDictionary *item in cases)
        @autoreleasepool {
            NSArray *pixels = item[@"pixels"], *probabilities = item[@"probabilities"];
            NSArray *scores = probabilities ?: item[@"scores"];
            if (pixels.count != width || scores.count != count)
                return 4;
            MLMultiArray *x = [[MLMultiArray alloc] initWithShape:inputShape
                                                         dataType:inputType
                                                            error:&error];
            if (!x)
                return 5;
            for (NSUInteger j = 0; j < width; ++j)
                x[j] = pixels[j];
#ifdef MUYU_EXACT_PROFILE
            if (padded && !(x = padRows(x))) return 5;
#endif
            MLDictionaryFeatureProvider *input = [[MLDictionaryFeatureProvider alloc]
                initWithDictionary:@{source : [MLFeatureValue featureValueWithMultiArray:x]}
                             error:&error];
            if (!input)
                return 6;
#ifdef MUYU_EXACT_PROFILE
            uint64_t splits, joins, stageNs;
            MuyuExactProfile(&splits, &joins, &stageNs);
#endif
            uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
            id<MLFeatureProvider> output = [model predictionFromFeatures:input error:&error];
            elapsed[sample] = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start;
#ifdef MUYU_EXACT_PROFILE
            uint64_t afterSplits, afterJoins, afterNs;
            MuyuExactProfile(&afterSplits, &afterJoins, &afterNs);
            struct rusage usage = {};
            if (getrusage(RUSAGE_SELF, &usage)) return 15;
            printf("profile splits=%llu joins=%llu stage_ms=%.3f peak_rss_bytes=%ld padded=%d\n",
                   afterSplits-splits, afterJoins-joins, (afterNs-stageNs)/1e6, usage.ru_maxrss, padded);
            if (!output || afterSplits == splits || afterSplits-splits != afterJoins-joins) {
                fprintf(stderr, "expected a completed exact pipeline (%s)\n", error.localizedDescription.UTF8String ?: "");
                return 7;
            }
#endif
            MLMultiArray *y = [output featureValueForName:target].multiArrayValue;
            if (y.count != (NSInteger)count || ![y.shape isEqual:outputShape]) {
                fprintf(stderr, "prediction %u returned %ld values, expected %lu (%s)\n", sample,
                        (long)y.count, (unsigned long)count, error.localizedDescription.UTF8String ?: "no error");
                return 7;
            }
            NSUInteger rows = [item[@"probabilityRows"] unsignedIntegerValue];
            if (rows && (probabilities || outputShape.count != 2 ||
                         rows != [outputShape.firstObject unsignedIntegerValue] || count % rows))
                return 4;
            BOOL halfReference = rows || [item[@"halfReference"] boolValue];
            if (compareFMA) {
                if (!halfReference || cases.count != 1) return 4;
                int rc = reportRounding(y);
                if (rc) return rc;
            }
#ifdef MUYU_EXACT_PROFILE
            // Require equality at the declared precision on every fixture.
            halfReference = YES;
#endif
            double sum = 0;
            for (NSUInteger j = 0; j < count; ++j) {
                // Decode JSON references at the declared output precision.
                double expected = y.dataType == MLMultiArrayDataTypeFloat32 ?
                    [scores[j] floatValue] : [scores[j] doubleValue];
                if (halfReference && y.dataType == MLMultiArrayDataTypeFloat16)
                    expected = (_Float16)expected;
                double delta = fabs(y[j].doubleValue - expected);
                if (probabilities || rows) {
                    if (y[j].doubleValue < 0 || y[j].doubleValue > 1)
                        return 8;
                    sum += y[j].doubleValue;
                    if (rows && (j + 1) % (count / rows) == 0) {
                        // Each probability is rounded independently to half.
                        if (fabs(sum - 1) > 0.0005) return 8;
                        ++normalizedRows;
                        sum = 0;
                    }
                }
                if (!isfinite(delta) || (halfReference && delta != 0) || delta > (probabilities ? 1e-6 : 0.001)) {
                    fprintf(stderr, "prediction %u index %lu absolute error %g\n",
                            sample, (unsigned long)j, delta);
                    return 8;
                }
                worst = fmax(worst, delta);
            }
            if (probabilities) {
                if (fabs(sum - 1) > 1e-6)
                    return 8;
                ++normalized;
            }
            if (item[@"label"]) {
                NSUInteger best = 0;
                for (NSUInteger j = 1; j < count; ++j)
                    if (y[j].doubleValue > y[best].doubleValue)
                        best = j;
                ++labeled;
                correct += best == [item[@"label"] unsignedIntegerValue];
            }
            ++sample;
        }
    // Keep the first request separate from the 99 steady-state predictions.
    if (sample == 1) {
        printf("prediction_ms first=%.3f samples=1\n", elapsed[0] / 1e6);
    } else {
        qsort(elapsed + 1, sample - 1, sizeof(*elapsed), compareTime);
        printf("prediction_ms first=%.3f p50=%.3f p95=%.3f samples=%u\n",
               elapsed[0] / 1e6, elapsed[50] / 1e6, elapsed[95] / 1e6, sample - 1);
    }
    if (normalizedRows) printf("normalized_rows=%lu\n", (unsigned long)normalizedRows);
    if (normalized)
        printf("normalized=%u/%u\n", normalized, sample);
    if (labeled)
        printf("labels=%u/%u\n", correct, labeled);
    if (direct) {
        unsigned long values = count * cases.count;
        printf("scores=%lu/%lu max_delta=%g direct=1\n", values, values, worst);
        return 0; // Only the external worker counters can establish HMX execution.
    }
    printf("scores=%lu/%lu max_delta=%g ANE_preferred=%u/%lu\n",
           (unsigned long)(count * cases.count), (unsigned long)(count * cases.count), worst, preferred,
           (unsigned long)operations);
#ifdef MUYU_EXACT_PROFILE
    if (cpuOnly) return preferred ? 9 : 0;
    if (preferred != operations) return 9;
#endif
    return preferred ? 0 : 9;
}

int main(int argc, char **argv) {
    @autoreleasepool {
#ifdef MUYU_PLAN_APP
        (void)argv;
        if (argc != 1) return 64;
        NSBundle *app = NSBundle.mainBundle;
        NSString *suffix = [NSString stringWithFormat:@"/Library/Containers/%@/Data", app.bundleIdentifier];
        if (![NSHomeDirectory() hasSuffix:suffix] ||
            ![NSFileManager.defaultManager changeCurrentDirectoryPath:app.resourcePath]) {
            fprintf(stderr, "Missing app container or bundled resources.\n");
            return 65;
        }
        printf("container=%s\n", app.bundleIdentifier.UTF8String);
        return run(@"Standard.mlmodelc", YES, NO);
#else
        compareFMA = argc == 3 && !strcmp(argv[2], "--direct-half");
        BOOL direct = compareFMA || (argc == 3 && !strcmp(argv[2], "--direct"));
#ifdef MUYU_EXACT_PROFILE
        cpuOnly = argc == 3 && !strcmp(argv[2], "--cpu");
        padded = argc == 3 && !strcmp(argv[2], "--strided");
        if (cpuOnly || padded) return run(@(argv[1]), YES, NO);
#endif
        if (argc > 3 || (argc == 3 && !direct && strcmp(argv[2], "--default")))
            return 64;
        return run(argc >= 2 ? @(argv[1]) : @"Standard.mlmodelc", argc == 3, direct);
#endif
    }
}
