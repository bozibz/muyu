// SPDX-License-Identifier: BSD-2-Clause-Patent
// Public Core ML client. Verify worker counters separately to detect CPU fallback.
#import <CoreML/CoreML.h>
#import <CoreVideo/CoreVideo.h>
#ifdef MUYU_IMAGE_VISION
#import <Vision/Vision.h>

// Vision may return features in any order. Preserve their names so the
// same shape and bitwise checks apply to both public inference APIs.
static id<MLFeatureProvider> predictVision(MLModel *model, CVPixelBufferRef pixels, NSError **error) {
    VNCoreMLModel *wrapped = [VNCoreMLModel modelForMLModel:model error:error];
    if (!wrapped) return nil;
    VNCoreMLRequest *request = [[VNCoreMLRequest alloc] initWithModel:wrapped];
    request.imageCropAndScaleOption = VNImageCropAndScaleOptionScaleFill;
    VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCVPixelBuffer:pixels options:@{}];
    if (![handler performRequests:@[request] error:error]) return nil;
    NSMutableDictionary *values = [NSMutableDictionary dictionary];
    for (VNObservation *item in request.results) {
        if (![item isKindOfClass:VNCoreMLFeatureValueObservation.class]) return nil;
        VNCoreMLFeatureValueObservation *feature = (VNCoreMLFeatureValueObservation *)item;
        if (!feature.featureName.length || !feature.featureValue || values[feature.featureName]) return nil;
        values[feature.featureName] = feature.featureValue;
    }
    return [[MLDictionaryFeatureProvider alloc] initWithDictionary:values error:error];
}
#endif
#include <stdio.h>
#include <time.h>

int main(int argc, char **argv) {
    @autoreleasepool {
#ifdef MUYU_IMAGE_APP
        if (argc != 2) return 64;
        NSBundle *app = NSBundle.mainBundle;
        NSString *suffix = [NSString stringWithFormat:@"/Library/Containers/%@/Data", app.bundleIdentifier];
        if (![NSHomeDirectory() hasSuffix:suffix] ||
            ![NSFileManager.defaultManager changeCurrentDirectoryPath:app.resourcePath]) return 65;
        printf("container=%s\n", app.bundleIdentifier.UTF8String);
        NSData *pixels = [NSData dataWithContentsOfFile:@"image.bin"];
        MLModelConfiguration *config = [MLModelConfiguration new];
#else
        if (argc != 3 && argc != 4) return 64;
        NSData *pixels = [NSData dataWithContentsOfFile:@(argv[2])];
        MLModelConfiguration *config = [MLModelConfiguration new];
        config.computeUnits = MLComputeUnitsCPUAndNeuralEngine;
        if (argc == 4) {
            if (!strcmp(argv[3], "--cpu")) config.computeUnits = MLComputeUnitsCPUOnly;
            else if (!strcmp(argv[3], "--all")) config.computeUnits = MLComputeUnitsAll;
            else if (!strcmp(argv[3], "--fast")) {
                MLOptimizationHints *hints = [MLOptimizationHints new];
                hints.specializationStrategy = MLSpecializationStrategyFastPrediction;
                config.optimizationHints = hints;
            } else if (!strcmp(argv[3], "--main")) config.functionName = @"main";
            else if (!strcmp(argv[3], "--plan")) {
                NSURL *url = [NSURL fileURLWithPath:@(argv[1])];
                dispatch_semaphore_t done = dispatch_semaphore_create(0);
                __block int status = 10;
                [MLComputePlan loadContentsOfURL:url configuration:config
                    completionHandler:^(MLComputePlan *plan, NSError *failure) {
                        if (failure) fprintf(stderr, "plan failed: %s\n", failure.description.UTF8String);
                        NSArray *ops = plan.modelStructure.program.functions[@"main"].block.operations;
                        unsigned ane = 0, conv = 0, aneConv = 0;
                        for (MLModelStructureProgramOperation *op in ops) {
                            MLComputePlanDeviceUsage *usage = [plan computeDeviceUsageForMLProgramOperation:op];
                            BOOL selected = [usage.preferredComputeDevice isKindOfClass:MLNeuralEngineComputeDevice.class];
                            ane += selected;
                            if ([op.operatorName isEqualToString:@"conv"]) {
                                conv++;
                                aneConv += selected;
                            }
                        }
                        printf("ANE preferred ops=%u/%lu conv=%u/%u\n", ane, (unsigned long)ops.count, aneConv, conv);
                        if (ops.count && !failure) status = 0;
                        dispatch_semaphore_signal(done);
                    }];
                if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC))) return 11;
                return status;
            } else return 64;
        }
#endif
        if (pixels.length != 480*480*4) return 1;
        NSError *error = nil;
        MLModel *model = [MLModel modelWithContentsOfURL:[NSURL fileURLWithPath:@(argv[1])]
                                          configuration:config error:&error];
        if (!model) {
            fprintf(stderr, "load failed: %s\n", error.description.UTF8String);
            return 2;
        }
        CVPixelBufferRef buffer = NULL;
        NSDictionary *attrs = @{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{}};
        if (CVPixelBufferCreate(NULL,480,480,kCVPixelFormatType_32BGRA,(__bridge CFDictionaryRef)attrs,&buffer))
            return 3;
        if (CVPixelBufferLockBaseAddress(buffer, 0)) {
            CVPixelBufferRelease(buffer);
            return 4;
        }
        uint8_t *base = CVPixelBufferGetBaseAddress(buffer);
        for (unsigned y = 0; y < 480; ++y)
            memcpy(base+y*CVPixelBufferGetBytesPerRow(buffer),(const uint8_t *)pixels.bytes+y*1920,1920);
        CVPixelBufferUnlockBaseAddress(buffer, 0);
#ifdef MUYU_IMAGE_VISION
        uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        id<MLFeatureProvider> out = predictVision(model, buffer, &error);
        CVPixelBufferRelease(buffer);
        printf("Vision prediction %.3f s\n", (clock_gettime_nsec_np(CLOCK_MONOTONIC)-start)/1e9);
#else
        MLFeatureValue *value = [MLFeatureValue featureValueWithPixelBuffer:buffer];
        CVPixelBufferRelease(buffer);
        MLDictionaryFeatureProvider *input =
            [[MLDictionaryFeatureProvider alloc] initWithDictionary:@{@"img_input":value} error:&error];
        if (!input) return 5;
        uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        id<MLFeatureProvider> out = [model predictionFromFeatures:input error:&error];
        printf("Core ML prediction %.3f s\n", (clock_gettime_nsec_np(CLOCK_MONOTONIC)-start)/1e9);
#endif
        if (!out) {
            fprintf(stderr, "prediction failed: %s\n", error.description.UTF8String ?: "unexpected observations");
            return 6;
        }
        NSArray *names = @[@"link_score_horizontal", @"link_score_vertical", @"orientation_score",
                           @"region_score", @"script_feature", @"table_score", @"text_type_score"];
        if (out.featureNames.count != names.count) return 7;
        for (unsigned i = 0; i < names.count; ++i) {
            MLMultiArray *a = [out featureValueForName:names[i]].multiArrayValue;
            unsigned c = i == 6 ? 3 : (i == 2 || i == 4 ? 9 : 1), h = c == 1 ? 240 : 120;
            if (a.dataType != MLMultiArrayDataTypeFloat16 || ![a.shape isEqual:@[@1,@(c),@(h),@(h)]]) return 8;
            NSMutableData *data = [NSMutableData dataWithLength:a.count*2];
            uint16_t *dst = data.mutableBytes;
            [a getBytesWithHandler:^(const void *bytes, NSInteger size) {
                unsigned sc = a.strides[1].unsignedIntValue, sy = a.strides[2].unsignedIntValue;
                unsigned sx = a.strides[3].unsignedIntValue;
                for (unsigned y = 0; y < h; ++y)
                    for (unsigned x = 0; x < h; ++x)
                        for (unsigned j = 0; j < c; ++j) {
                            NSUInteger pos = (NSUInteger)j*sc + (NSUInteger)y*sy + (NSUInteger)x*sx;
                            if (size < 2 || pos >= (NSUInteger)size/2) abort();
                            dst[(y*h+x)*c+j] = ((const uint16_t *)bytes)[pos];
                        }
            }];
#ifdef MUYU_IMAGE_APP
            NSData *ref = [NSData dataWithContentsOfFile:[NSString stringWithFormat:@"ref%u.bin", i]];
            if (![data isEqualToData:ref]) return 9;
#else
            if (![data writeToFile:[NSString stringWithFormat:@"coreml%u.bin",i] atomically:YES]) return 9;
#endif
            printf("%s %ld\n", [names[i] UTF8String], (long)a.count);
        }
        return 0;
    }
}
