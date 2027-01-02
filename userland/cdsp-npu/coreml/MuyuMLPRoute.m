// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuMLPRoute.h"
#import "MuyuMLPAsset.h"
#import "MuyuMIL.h"
#include "../src/muyu_dense3_reference.h"
#include <time.h>

static id failure(NSError **error, NSString *text) {
    if (error)
        *error = [NSError errorWithDomain:@"org.muyu.MLPRoute"
                                     code:1
                                 userInfo:@{NSLocalizedDescriptionKey : text}];
    return nil;
}

static NSData *snapshot(NSURL *dir, NSString *file, NSUInteger limit) {
    NSURL *url = [dir URLByAppendingPathComponent:file];
    NSNumber *bytes = nil;
    if (![url getResourceValue:&bytes forKey:NSURLFileSizeKey error:NULL] || !bytes.unsignedIntegerValue ||
        bytes.unsignedIntegerValue > limit)
        return nil;
    NSData *data = [NSData dataWithContentsOfURL:url];
    return data.length == bytes.unsignedIntegerValue ? data : nil;
}

static BOOL matches(MLFeatureDescription *feature, unsigned width) {
    MLMultiArrayConstraint *c = feature.multiArrayConstraint;
    return !feature.optional && c.dataType == MLMultiArrayDataTypeFloat16 &&
           [c.shape isEqual:@[ @64, @(width) ]];
}

// Keep the plan and the loaded instance bound to the very same asset.
static MLModel *load(MLModelAsset *asset, MLModelConfiguration *cfg, NSString *x, NSString *y, unsigned *ops,
                     unsigned *preferred, BOOL *ready) {
    *ready = NO;
    *preferred = *ops = 0;
    unsigned projections = 0, unassignedRelus = 0;
    if (!asset) return nil;
    __block MLComputePlan *plan = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [MLComputePlan loadModelAsset:asset
                    configuration:cfg
                completionHandler:^(MLComputePlan *p, NSError *e) {
                    if (!e) plan = p;
                    dispatch_semaphore_signal(done);
                }];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)) ||
        !plan.modelStructure)
        return nil;
    for (MLModelStructure *part in plan.modelStructure.pipeline.subModels ?: @[ plan.modelStructure ]) {
        for (MLModelStructureNeuralNetworkLayer *l in part.neuralNetwork.layers) {
            id dev = [plan computeDeviceUsageForNeuralNetworkLayer:l].preferredComputeDevice;
            ++*ops;
            if ([dev isKindOfClass:MLNeuralEngineComputeDevice.class]) ++*preferred;
        }
        for (MLModelStructureProgramOperation *op in part.program.functions[@"main"].block.operations) {
            if ([op.operatorName isEqual:@"const"]) continue;
            MLComputePlanDeviceUsage *usage = [plan computeDeviceUsageForMLProgramOperation:op];
            id dev = usage.preferredComputeDevice;
            if ([op.operatorName isEqual:@"ios16.linear"] &&
                [dev isKindOfClass:MLNeuralEngineComputeDevice.class])
                ++projections;
            if ([op.operatorName isEqual:@"ios16.relu"] && !usage) ++unassignedRelus;
            ++*ops;
            if ([dev isKindOfClass:MLNeuralEngineComputeDevice.class]) ++*preferred;
        }
    }
    __block MLModel *model = nil;
    [MLModel loadModelAsset:asset
              configuration:cfg
          completionHandler:^(MLModel *m, NSError *e) {
              if (!e) model = m;
              dispatch_semaphore_signal(done);
          }];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC))) return nil;
    MLModelDescription *description = model.modelDescription;
    if (description.inputDescriptionsByName.count != 1 || description.outputDescriptionsByName.count != 1 ||
        !matches(description.inputDescriptionsByName[x], 256) ||
        !matches(description.outputDescriptionsByName[y], 128))
        return nil;
    // Some in-memory plans expose the linear placements and leave the
    // two ReLUs unassigned. Do not count those as preferred operations.
    *ready =
        (*ops && *preferred == *ops) || (*ops == 5 && projections == 3 && *preferred + unassignedRelus == 5);
    return model;
}

static MLMultiArray *copyRows(MLMultiArray *source, unsigned width) {
    NSArray *shape = @[ @64, @(width) ], *strides = @[ @(width), @1 ];
    if (source.dataType != MLMultiArrayDataTypeFloat16 || ![source.shape isEqual:shape]) return nil;
    MLMultiArray *copy = [[MLMultiArray alloc] initWithShape:shape
                                                    dataType:MLMultiArrayDataTypeFloat16
                                                     strides:strides];
    if (!copy) return nil;
    [source transferToMultiArray:copy];
    return [copy.strides isEqual:strides] ? copy : nil;
}

static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }

@implementation MuyuMLPRoute {
    MLModelConfiguration *_config;
    MLModelAsset *_sourceAsset;
    id<MuyuMetalGraph> _metal;
    MuyuMLPPath _neuralPath;
    unsigned _candidatePreferred, _candidateOps;
    BOOL _started;
    MLModel *_models[4];
    NSData *_weightBlob, *_memorySpec;
    BOOL _eligible[4];
    NSArray<NSData *> *_weights;
    MuyuDense3Plan *_plan;
    unsigned _ops[4], _preferred[4], _disabled;
}

- (void)dealloc {
    free(_plan);
}

- (instancetype)initWithContentsOfURL:(NSURL *)url
                        configuration:(MLModelConfiguration *)cfg
                                error:(NSError **)error {
    if (!(self = [super init])) return nil;
    if (!url.isFileURL || !cfg || (cfg.functionName && ![cfg.functionName isEqual:@"main"]) ||
        cfg.parameters.count)
        return failure(error, @"Expected a local, unmodified main function.");
    NSString *source = nil, *target = nil;
    NSArray *operations = nil;
    _weightBlob = snapshot(url, @"weights/weight.bin", 8 * 1024 * 1024);
    _weights =
        MuyuMILReadDense3Graph(snapshot(url, @"model.mil", 65536), _weightBlob, &source, &target, &operations);
    _memorySpec = MuyuMLProgramSpec(source, target, operations);
    if (_weights.count != 6) return failure(error, @"Unsupported model graph.");
    _inputName = [source copy];
    _outputName = [target copy];
    MuyuDense3Layer layers[3];
    for (unsigned i = 0; i < 3; ++i) {
        NSData *w = _weights[2 * i], *b = _weights[2 * i + 1];
        layers[i] = (MuyuDense3Layer){w.bytes, b.bytes, w.length / 2, b.length / 2};
    }
    _plan = dense3_prepare(layers);
    if (!_plan) return failure(error, @"Unsupported dense coefficients.");
    _config = [cfg copy];
    _sourceAsset = [MLModelAsset modelAssetWithURL:url error:error];
    if (!_sourceAsset) return nil;
    _models[0] = load(_sourceAsset, _config, _inputName, _outputName, &_ops[0], &_preferred[0], &_eligible[0]);
    if (!_models[0] || _ops[0] != 5) return failure(error, @"Source plan or model interface did not match.");
    return self;
}

- (unsigned)preferredANE:(MuyuMLPPath)path {
    @synchronized(self) {
        return path < 4 ? _preferred[path] : 0;
    }
}
- (unsigned)operations:(MuyuMLPPath)path {
    @synchronized(self) {
        return path < 4 ? _ops[path] : 0;
    }
}

- (MLModelAsset *)asset:(unsigned)path {
    if (path == MuyuMLPSource) return _sourceAsset;
    if (path == MuyuMLPMemory) {
        if (!_memorySpec) return nil;
        // The program references @model_path/weights/weight.bin, but
        // MLModelAsset takes the relative URL without the prefix.
        NSURL *file = [NSURL URLWithString:@"weights/weight.bin"];
        return [MLModelAsset modelAssetWithSpecificationData:_memorySpec
                                                 blobMapping:@{file : _weightBlob}
                                                       error:NULL];
    }
    NSData *data = MuyuMLPAsset(_inputName, _outputName, _weights, path == MuyuMLPSplit);
    return data ? [MLModelAsset modelAssetWithSpecificationData:data error:NULL] : nil;
}

- (MLModel *)candidate:(unsigned)path {
    if (!_models[path] && path) {
        // The generated assets only have a default function. Core ML
        // rejects an explicit function selector on these single-function
        // assets, even when the original URL accepts "main".
        MLModelConfiguration *cfg = [_config copy];
        cfg.functionName = nil;
        _models[path] = load([self asset:path], cfg, _inputName, _outputName, &_ops[path], &_preferred[path],
                             &_eligible[path]);
    }
    return _models[path];
}

// Adapt only the packed FP16 tensors of the validated graph. Never
// return a software fallback to the driver as a neural measurement.
static NSData *runNeural(MLModel *model, NSString *src, NSString *dst, NSData *input) {
    if (input.length != 32768) return nil;
    MLMultiArray *x = [[MLMultiArray alloc] initWithShape:@[ @64, @256 ]
                                                 dataType:MLMultiArrayDataTypeFloat16
                                                  strides:@[ @256, @1 ]];
    __block BOOL ready = NO;
    [x getMutableBytesWithHandler:^(void *p, NSInteger size, NSArray *s) {
        if (p && size >= 32768 && [s isEqual:@[ @256, @1 ]]) {
            memcpy(p, input.bytes, 32768);
            ready = YES;
        }
    }];
    if (!ready) return nil;
    NSError *err = nil;
    MLDictionaryFeatureProvider *in = [[MLDictionaryFeatureProvider alloc] initWithDictionary:@{src : x}
                                                                                        error:&err];
    if (!in || err) return nil;
    id<MLFeatureProvider> out = [model predictionFromFeatures:in error:&err];
    if (!out || err) return nil;
    MLMultiArray *a = copyRows([out featureValueForName:dst].multiArrayValue, 128);
    __block NSData *bytes = nil;
    [a getBytesWithHandler:^(const void *p, NSInteger length) {
        if (p && length >= 16384) bytes = [NSData dataWithBytes:p length:16384];
    }];
    return bytes;
}

- (BOOL)enableMetalDevice:(id<MTLDevice>)device mode:(MuyuMetalMode)mode error:(NSError **)error {
    @synchronized(self) {
        if (_started || _metal || !device || mode > MuyuSplitControl ||
            (_config.computeUnits != MLComputeUnitsAll &&
             !(_config.computeUnits == MLComputeUnitsCPUAndGPU && mode == MuyuGPUControl))) {
            failure(error, @"Incompatible Metal routing configuration or active model.");
            return NO;
        }
        MuyuNeuralCandidate provider = nil;
        _neuralPath = MuyuMLPNone;
        _candidateOps = _candidatePreferred = 0;
        if (mode != MuyuGPUControl) {
            // Keep the competing model off this GPU. A CPU fallback inside
            // Core ML is possible. Require worker receipts to attribute HMX.
            MLModelConfiguration *cfg = [_config copy];
            cfg.computeUnits = MLComputeUnitsCPUAndNeuralEngine;
            NSString *src = _inputName, *dst = _outputName;
            const MuyuMLPPath choices[] = {MuyuMLPSource, MuyuMLPMemory, MuyuMLPDense, MuyuMLPSplit};
            for (unsigned i = 0; i < 4 && !provider; ++i) {
                MuyuMLPPath path = choices[i];
                if ((mode == MuyuSplitControl) != (path == MuyuMLPSplit)) continue;
                // The CPU+NE placement may differ from the unrestricted
                // plan. Measure the source under that configuration too.
                if (path != MuyuMLPSource) cfg.functionName = nil;
                unsigned ops = 0, preferred = 0;
                BOOL ready = NO;
                MLModel *candidate = load([self asset:path], cfg, src, dst, &ops, &preferred, &ready);
                if (path) {
                    _ops[path] = ops;
                    _preferred[path] = preferred;
                }
                unsigned expected = (path == MuyuMLPSource || path == MuyuMLPMemory) ? 5 : 3;
                if (candidate && ops == expected && ready) {
                    _neuralPath = path;
                    _candidateOps = ops;
                    _candidatePreferred = preferred;
                    provider = ^NSData *(NSData *x) {
                        return runNeural(candidate, src, dst, x);
                    };
                }
            }
        }
        if ([device respondsToSelector:@selector(newMuyuDense3GraphWithWeights:neuralCandidate:error:)]) {
            _metal = [(id<MuyuMetalGraphDevice>)device newMuyuDense3GraphWithWeights:_weights
                                                                     neuralCandidate:provider
                                                                               error:error];
        } else {
#ifdef MUYU_METAL_GRAPH_HOST
            _metal = MuyuCreateMetalGraph(device, _weights, provider, error);
#else
            failure(error, @"The selected driver does not provide Muyu Metal graphs.");
#endif
        }
        return _metal != nil;
    }
}

- (MLMultiArray *)metalPrediction:(MLMultiArray *)x
                         decision:(MuyuMLPDecision *)decision
                            error:(NSError **)error {
    __block NSData *data = nil;
    [x getBytesWithHandler:^(const void *p, NSInteger size) {
        if (p && size >= 32768) data = [NSData dataWithBytes:p length:32768];
    }];
    if (!data) return failure(error, @"Could not read Metal input.");
    MuyuGraphReport *r = &decision->metal;
    NSData *output = [_metal predictHalfRows:data report:r error:error];
    if (!output || output.length != 16384) return nil;
    decision->referenceNs = r->referenceNs;
    decision->neuralCandidate = _neuralPath;
    decision->candidatePreferred = _candidatePreferred;
    decision->candidateOps = _candidateOps;
    if (_neuralPath <= MuyuMLPMemory && (r->attempted & MuyuGraphNeuralBit)) {
        decision->attempted = 1u << _neuralPath;
        if (r->mismatch & MuyuGraphNeuralBit) decision->mismatched = decision->attempted;
        if ((r->failed | r->timedOut) & MuyuGraphNeuralBit) decision->failed = decision->attempted;
        decision->predictionNs[_neuralPath] = r->neuralNs;
        decision->unequal[_neuralPath] = r->neuralUnequal;
    }
    MLMultiArray *y = [[MLMultiArray alloc] initWithShape:@[ @64, @128 ]
                                                 dataType:MLMultiArrayDataTypeFloat16
                                                  strides:@[ @128, @1 ]];
    __block BOOL ok = NO;
    [y getMutableBytesWithHandler:^(void *p, NSInteger size, NSArray *s) {
        if (p && size >= 16384 && [s isEqual:@[ @128, @1 ]]) {
            memcpy(p, output.bytes, 16384);
            ok = YES;
        }
    }];
    if (!ok) return failure(error, @"Could not return Metal output.");
    decision->selected = r->selected == MuyuGraphGPU      ? MuyuMLPGPU
                         : r->selected == MuyuGraphNeural ? _neuralPath
                                                          : MuyuMLPCPU;
    return y;
}

- (MLMultiArray *)prediction:(MLMultiArray *)input
                    decision:(MuyuMLPDecision *)decision
                       error:(NSError **)error {
    @synchronized(self) {
        MuyuMLPDecision local = {.selected = MuyuMLPNone, .neuralCandidate = MuyuMLPNone};
        if (!decision) decision = &local;
        *decision = local;
        MLMultiArray *x = copyRows(input, 256);
        if (!x) return failure(error, @"Expected 64 by 256 FP16 inputs.");
        _started = YES;
        if (_metal) return [self metalPrediction:x decision:decision error:error];
        uint64_t t = now();
        MLMultiArray *reference = [[MLMultiArray alloc] initWithShape:@[ @64, @128 ]
                                                             dataType:MLMultiArrayDataTypeFloat16
                                                              strides:@[ @128, @1 ]];
        __block BOOL good = NO;
        [x getBytesWithHandler:^(const void *p, NSInteger length) {
            if (!p || length < 32768 || ((uintptr_t)p & 1)) return;
            [reference getMutableBytesWithHandler:^(void *dst, NSInteger bytes, NSArray *strides) {
                if (dst && bytes >= 16384 && !((uintptr_t)dst & 1) && [strides isEqual:@[ @128, @1 ]])
                    good = !dense3_reference(self->_plan, p, NULL, dst, NULL);
            }];
        }];
        decision->referenceNs = now() - t;
        if (!good) return failure(error, @"Reference failed or exceeded finite binary16.");
        MLDictionaryFeatureProvider *features =
            [[MLDictionaryFeatureProvider alloc] initWithDictionary:@{_inputName : x} error:error];
        if (!features) return nil;
        BOOL allowANE = _config.computeUnits == MLComputeUnitsAll ||
                        _config.computeUnits == MLComputeUnitsCPUAndNeuralEngine;
        const unsigned paths[] = {MuyuMLPSource, MuyuMLPMemory, MuyuMLPDense, MuyuMLPSplit};
        for (unsigned index = 0; index < (allowANE ? 4u : 1u); ++index) {
            unsigned path = paths[index];
            unsigned bit = 1u << path;
            if (_disabled & bit) continue;
            MLModel *model = [self candidate:path];
            unsigned expected = path == MuyuMLPSource || path == MuyuMLPMemory ? 5 : 3;
            if (!model || _ops[path] != expected) {
                decision->failed |= bit;
                _disabled |= bit;
                continue;
            }
            if (allowANE && !_eligible[path]) continue;
            decision->attempted |= bit;
            NSError *issue = nil;
            t = now();
            id<MLFeatureProvider> output = [model predictionFromFeatures:features error:&issue];
            decision->predictionNs[path] = now() - t;
            MLMultiArray *actual =
                issue ? nil : copyRows([output featureValueForName:_outputName].multiArrayValue, 128);
            __block BOOL compared = NO;
            [actual getBytesWithHandler:^(const void *ptr, NSInteger length) {
                if (!ptr || length < 16384 || ((uintptr_t)ptr & 1)) return;
                [reference getBytesWithHandler:^(const void *ref, NSInteger bytes) {
                    if (!ref || bytes < 16384 || ((uintptr_t)ref & 1)) return;
                    const uint16_t *a = ptr, *b = ref;
                    for (unsigned i = 0; i < MuyuDense3Outputs; ++i) {
                        if ((a[i] & 0x7c00) == 0x7c00) return;
                        if (a[i] != b[i]) {
                            _Float16 av, bv;
                            memcpy(&av, a + i, 2);
                            memcpy(&bv, b + i, 2);
                            ++decision->unequal[path];
                            decision->maxAbs[path] = fmax(decision->maxAbs[path], fabs((double)av - bv));
                        }
                    }
                    compared = YES;
                }];
            }];
            if (compared && !decision->unequal[path]) {
                decision->selected = path;
                return actual;
            }
            if (compared)
                decision->mismatched |= bit;
            else
                decision->failed |= bit;
            // A rejected candidate cannot be promoted by a later easy input.
            // A fresh instance probes again on a new model/OS/worker.
            _disabled |= bit;
        }
        decision->selected = MuyuMLPCPU;
        return reference;
    }
}
@end
