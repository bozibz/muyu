// SPDX-License-Identifier: BSD-2-Clause-Patent
// Independent public Core ML probes and a read-only process/model match.
// Neither identity calculation nor the direct cases call an offload API.
#import <CoreML/CoreML.h>
#import "MuyuMIL.h"
#import "MuyuMLPAsset.h"
#import "MuyuOrderedTag.h"
#include <libproc.h>
#include <stdio.h>
#include <unistd.h>

static NSData *readFile(NSString *dir, NSString *name, NSUInteger limit) {
    NSString *path = [dir stringByAppendingPathComponent:name];
    NSDictionary *attributes = [[NSFileManager defaultManager] attributesOfItemAtPath:path error:NULL];
    if (![attributes.fileType isEqual:NSFileTypeRegular] || !attributes.fileSize || attributes.fileSize > limit)
        return nil;
    NSData *bytes = [NSData dataWithContentsOfFile:path];
    return bytes.length == attributes.fileSize ? bytes : nil;
}

static MLModelAsset *memoryAsset(NSData *spec, NSData *blob) {
    if (!spec || !blob) return nil;
    NSURL *key = [NSURL URLWithString:@"weights/weight.bin"];
    return [MLModelAsset modelAssetWithSpecificationData:spec blobMapping:@{key : blob} error:NULL];
}

static MLModel *loadMemory(NSData *spec, NSData *blob) {
    MLModelAsset *asset = memoryAsset(spec, blob);
    if (!asset) return nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block MLModel *model = nil;
    [MLModel loadModelAsset:asset
              configuration:[MLModelConfiguration new]
          completionHandler:^(MLModel *result, NSError *error) {
              if (!error) model = result;
              dispatch_semaphore_signal(done);
          }];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC))) return nil;
    return model;
}

// Deliberately run in a separate process, never ahead of the cold URL
// prediction. A plan describes placement preferences, not execution.
static int inspectPlan(NSString *dir, MLModelAsset *memory) {
    __block MLComputePlan *plan = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    MLModelConfiguration *config = [MLModelConfiguration new];
    void (^ready)(MLComputePlan *, NSError *) = ^(MLComputePlan *p, NSError *e) {
        if (!e) plan = p;
        dispatch_semaphore_signal(done);
    };
    if (memory)
        [MLComputePlan loadModelAsset:memory configuration:config completionHandler:ready];
    else
        [MLComputePlan loadContentsOfURL:[NSURL fileURLWithPath:dir]
                           configuration:config
                       completionHandler:ready];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)) || !plan) return 2;
    unsigned count = 0, supported = 0;
    char preferred[6] = {};
    for (MLModelStructureProgramOperation *op in plan.modelStructure.program.functions[@"main"]
             .block.operations) {
        if ([op.operatorName isEqual:@"const"]) continue;
        if (count >= 5 || ![op.operatorName isEqual:count % 2 ? @"ios16.relu" : @"ios16.linear"]) return 66;
        MLComputePlanDeviceUsage *usage = [plan computeDeviceUsageForMLProgramOperation:op];
        for (id device in usage.supportedComputeDevices)
            if ([device isKindOfClass:MLNeuralEngineComputeDevice.class]) {
                ++supported;
                break;
            }
        id dev = usage.preferredComputeDevice;
        preferred[count++] = [dev isKindOfClass:MLNeuralEngineComputeDevice.class] ? 'A'
                             : [dev isKindOfClass:MLCPUComputeDevice.class]        ? 'C'
                             : [dev isKindOfClass:MLGPUComputeDevice.class]        ? 'G'
                                                                                   : '?';
    }
    if (count != 5) return 66;
    printf("plan_only=%s preferred=%s ane_supported=%u/5\n", memory ? "memory" : "url", preferred, supported);
    return 0;
}

static NSData *predict(MLModel *model, NSString *src, NSString *dst, NSData *data, BOOL async) {
    if (!model || data.length != 32768 || model.modelDescription.inputDescriptionsByName.count != 1 ||
        model.modelDescription.outputDescriptionsByName.count != 1)
        return nil;
    MLMultiArray *x = [[MLMultiArray alloc] initWithShape:@[ @64, @256 ]
                                                 dataType:MLMultiArrayDataTypeFloat16
                                                  strides:@[ @256, @1 ]];
    __block BOOL ready = NO;
    [x getMutableBytesWithHandler:^(void *ptr, NSInteger length, NSArray *strides) {
        if (ptr && length >= 32768 && [strides isEqual:@[ @256, @1 ]]) {
            memcpy(ptr, data.bytes, 32768);
            ready = YES;
        }
    }];
    if (!ready) return nil;
    MLDictionaryFeatureProvider *input = [[MLDictionaryFeatureProvider alloc] initWithDictionary:@{src : x}
                                                                                           error:NULL];
    if (!input) return nil;
    __block id<MLFeatureProvider> out = nil;
    if (async) {
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        [model predictionFromFeatures:input
                    completionHandler:^(id<MLFeatureProvider> result, NSError *error) {
                        if (!error) out = result;
                        dispatch_semaphore_signal(done);
                    }];
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC))) return nil;
    } else
        out = [model predictionFromFeatures:input error:NULL];
    MLMultiArray *y = [out featureValueForName:dst].multiArrayValue;
    if (y.dataType != MLMultiArrayDataTypeFloat16 || ![y.shape isEqual:@[ @64, @128 ]]) return nil;
    MLMultiArray *a = [[MLMultiArray alloc] initWithShape:y.shape dataType:y.dataType strides:@[ @128, @1 ]];
    if (!a || ![a.strides isEqual:@[ @128, @1 ]]) return nil;
    [y transferToMultiArray:a];
    __block NSData *output = nil;
    [a getBytesWithHandler:^(const void *ptr, NSInteger length) {
        if (ptr && length >= 16384) output = [NSData dataWithBytes:ptr length:16384];
    }];
    return output;
}

static int differences(NSData *a, NSData *b) {
    if (a.length != 16384 || b.length != 16384 || (((uintptr_t)a.bytes | (uintptr_t)b.bytes) & 1)) return -1;
    const uint16_t *x = a.bytes, *y = b.bytes;
    int count = 0;
    for (unsigned i = 0; i < 8192; ++i) {
        if ((x[i] & 0x7c00) == 0x7c00 || (y[i] & 0x7c00) == 0x7c00) return -1;
        count += x[i] != y[i];
    }
    return count;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 3) return 64;
        NSString *mode = @(argv[1]), *dir = @(argv[2]);
        BOOL inspect = [mode isEqual:@"plan-url"] || [mode isEqual:@"plan-memory"];
        if (inspect ? argc != 3
                    : (argc < 5 || strlen(argv[3]) != 16 || strspn(argv[3], "0123456789abcdef") != 16))
            return 64;
        uint64_t epoch = inspect ? 0 : strtoull(argv[3], NULL, 16);
        if (!inspect && !epoch) return 64;
        BOOL identity = [mode isEqual:@"identity"], memory = [mode isEqual:@"memory"];
        BOOL async = [mode isEqual:@"async"];
        if (!identity && !memory && !async && !inspect && ![mode isEqual:@"url"]) return 64;
        uint32_t pid = (uint32_t)getpid();
        struct proc_bsdinfo info = {};
        if (identity) {
            if (argc != 6 || !argv[4][0] || strlen(argv[4]) > 10 ||
                strspn(argv[4], "0123456789") != strlen(argv[4]))
                return 64;
            uint64_t value = strtoull(argv[4], NULL, 10);
            if (!value || value > INT32_MAX) return 64;
            pid = (uint32_t)value;
            char executable[PROC_PIDPATHINFO_MAXSIZE] = {};
            if (proc_pidpath(pid, executable, sizeof(executable)) <= 0 || strcmp(executable, argv[5]) ||
                proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) != sizeof(info) ||
                info.pbi_pid != pid || !info.pbi_start_tvsec)
                return 65;
        }
        NSData *blob = readFile(dir, @"weights/weight.bin", 8 * 1024 * 1024);
        NSString *src = nil, *dst = nil;
        NSArray *ops = nil;
        NSArray<NSData *> *params =
            MuyuMILReadDense3Graph(readFile(dir, @"model.mil", 65536), blob, &src, &dst, &ops);
        if (params.count != 6) return 66;
        MuyuDense3Layer layers[3];
        for (unsigned j = 0; j < 3; ++j) {
            NSData *w = params[j * 2], *b = params[j * 2 + 1];
            layers[j] = (MuyuDense3Layer){w.bytes, b.bytes, w.length / 2, b.length / 2};
        }
        MuyuDense3Plan *plan = dense3_prepare(layers);
        if (inspect) {
            if (!plan) return 66;
            free(plan);
            if ([mode isEqual:@"plan-url"]) return inspectPlan(dir, nil);
            MLModelAsset *asset = memoryAsset(MuyuMLProgramSpec(src, dst, ops), blob);
            return asset ? inspectPlan(dir, asset) : 2;
        }
        char tag[65] = {};
        BOOL ok = MuyuOrderedTag(plan, epoch, pid, tag);
        free(plan);
        if (!ok) return 66;
        if (identity) {
            printf("%s %llu.%06llu\n", tag, (unsigned long long)info.pbi_start_tvsec,
                   (unsigned long long)info.pbi_start_tvusec);
            return 0;
        }
        // No plan query, device hint, reference calculation or replacement
        // output. The URL and async controls use the URL exactly as received.
        MLModel *model = memory ? loadMemory(MuyuMLProgramSpec(src, dst, ops), blob)
                                : [MLModel modelWithContentsOfURL:[NSURL fileURLWithPath:dir] error:NULL];
        if (!model) return 2;
        int rc = 0;
        for (int i = 4; i < argc; ++i)
            @autoreleasepool {
                NSString *sample = @(argv[i]);
                NSData *actual = predict(model, src, dst, readFile(sample, @"input.bin", 32768), async);
                if (!actual) return 7;
                NSData *step = readFile(sample, @"step.bin", 16384),
                       *layer = readFile(sample, @"expected.bin", 16384);
                int a = differences(actual, layer), b = differences(actual, step), c = differences(step, layer);
                if (a < 0 || b < 0 || c < 0) return 4;
                printf("sample=%d mode=%s halfwords=8192 unequal_layer=%d unequal_step=%d references_differ=%d "
                       "tag=%s\n",
                       i - 4, argv[1], a, b, c, tag);
                if (b) rc = 8;
            }
        // A numerical match alone is not evidence of device execution.
        return rc;
    }
}
