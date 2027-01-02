// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuMetalGraph.h"
#include "MuyuGraphPolicy.h"
#include "MuyuProjectionShader.h"
#include "../../cdsp-npu/src/muyu_dense3_reference.h"
#include <atomic>
#include <time.h>

namespace {
using namespace muyu;
constexpr size_t sourceBytes = 2 * MuyuDense3Inputs, resultBytes = 2 * MuyuDense3Outputs;
constexpr uint64_t timeoutNs = 2 * NSEC_PER_SEC;
uint64_t clockNs() { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }

id failure(NSError **error, NSString *reason) {
    if (error)
        *error = [NSError errorWithDomain:@"org.muyu.MetalGraph"
                                     code:1
                                 userInfo:@{NSLocalizedDescriptionKey : reason}];
    return nil;
}

MuyuGraphPreference publicState(Route state) {
    switch (state) {
    case Route::GPU:
        return MuyuPreferGPU;
    case Route::Probe:
        return MuyuProbing;
    case Route::Neural:
        return MuyuPreferNeural;
    case Route::Disabled:
        return MuyuNeuralDisabled;
    }
}

Trial inspect(NSData *values, NSData *reference, bool timedOut, uint64_t start, MuyuGraphReport &report,
              bool neural) {
    const unsigned bit = neural ? MuyuGraphNeuralBit : MuyuGraphGPUBit;
    report.attempted |= bit;
    Observation result = Observation::Valid;
    if (timedOut) {
        report.timedOut |= bit;
        result = Observation::Timeout;
    } else if (!values) {
        report.failed |= bit;
        result = Observation::Failed;
    } else if (values.length != resultBytes || !values.bytes || ((uintptr_t)values.bytes & 1)) {
        report.mismatch |= bit;
        result = Observation::Mismatch;
    } else {
        const uint16_t *a = (const uint16_t *)values.bytes, *b = (const uint16_t *)reference.bytes;
        unsigned wrong = 0;
        for (unsigned i = 0; i < MuyuDense3Outputs; ++i)
            wrong += (a[i] != b[i] || (a[i] & 0x7c00) == 0x7c00);
        if (wrong) {
            report.mismatch |= bit;
            (neural ? report.neuralUnequal : report.gpuUnequal) = wrong;
            result = Observation::Mismatch;
        }
    }
    uint64_t elapsed = clockNs() - start;
    (neural ? report.neuralNs : report.gpuNs) = elapsed;
    return {result, elapsed};
}

// Keep traffic within a single independent queue. A timeout never returns
// an in-flight buffer to the reusable pool.
struct Running {
    std::atomic_flag &flag;
    ~Running() { flag.clear(std::memory_order_release); }
};
} // namespace

@interface AdrenoDenseGraph : NSObject <MuyuMetalGraph>
- (instancetype)initWithDevice:(id<MTLDevice>)device
                       weights:(NSArray<NSData *> *)weights
               neuralCandidate:(MuyuNeuralCandidate)candidate
                         error:(NSError **)error;
@end

@implementation AdrenoDenseGraph {
    id<MTLCommandQueue> _queue;
    id<MTLComputePipelineState> _pipeline;
    id<MTLBuffer> _weight[3], _activation[4];
    MuyuDense3Plan *_plan;
    MuyuNeuralCandidate _candidate;
    dispatch_queue_t _neuralQueue;
    GraphPolicy _policy;
    uint64_t _frame;
    std::atomic_flag _busy;
    bool _gpuRetired;
}

- (void)dealloc {
    free(_plan);
}

- (instancetype)initWithDevice:(id<MTLDevice>)device
                       weights:(NSArray<NSData *> *)weights
               neuralCandidate:(MuyuNeuralCandidate)candidate
                         error:(NSError **)error {
    if (!(self = [super init])) return nil;
    if (!device || weights.count != 6) return failure(error, @"Expected three matrix and bias pairs.");
    MuyuDense3Layer layers[3];
    for (unsigned i = 0; i < 3; ++i) {
        NSData *matrix = weights[2 * i], *bias = weights[2 * i + 1];
        if (![matrix isKindOfClass:NSData.class] || ![bias isKindOfClass:NSData.class] ||
            (matrix.length | bias.length) & 1)
            return failure(error, @"Invalid coefficient storage.");
        layers[i] = {(const uint16_t *)matrix.bytes, (const uint16_t *)bias.bytes, matrix.length / 2,
                     bias.length / 2};
    }
    _plan = dense3_prepare(layers);
    if (!_plan) return failure(error, @"Unsupported coefficients or matrix dimensions.");
    id<MTLLibrary> shader = [device newLibraryWithSource:[NSString stringWithUTF8String:kMuyuProjectionShader]
                                                 options:nil
                                                   error:error];
    if (!shader) return nil;
    id<MTLFunction> function = [shader newFunctionWithName:@"muyu_dense3_q29"];
    if (!function) return failure(error, @"Metal projection function unavailable.");
    _pipeline = [device newComputePipelineStateWithFunction:function error:error];
    if (!_pipeline) return nil;
    _queue = [device newCommandQueue];
    if (!_queue || _pipeline.maxTotalThreadsPerThreadgroup < 32)
        return failure(error, @"Metal compute queue unavailable.");
    size_t off = 0;
    for (unsigned i = 0; i < 3; ++i) {
        unsigned n = i == 2 ? MuyuDense3Last : MuyuDense3Width;
        _weight[i] = [device newBufferWithLength:256 * n options:MTLResourceStorageModeShared];
        int8_t *w = (int8_t *)_weight[i].contents;
        if (!w) return failure(error, @"Metal coefficient allocation failed.");
        for (unsigned j = 0; j < n; ++j)
            for (unsigned k = 0; k < 256; ++k)
                w[k * n + j] = _plan->logical[off + j * 256 + k];
        off += 256 * n;
    }
    for (unsigned i = 0; i < 4; ++i) {
        _activation[i] = [device newBufferWithLength:i == 3 ? resultBytes : sourceBytes
                                             options:MTLResourceStorageModeShared];
        if (!_activation[i].contents) return failure(error, @"Metal activation allocation failed.");
    }
    _candidate = [candidate copy];
    if (_candidate) _neuralQueue = dispatch_queue_create("org.muyu.metal.graph", DISPATCH_QUEUE_SERIAL);
    _policy = GraphPolicy(_candidate != nil);
    return self;
}

- (NSData *)gpu:(NSData *)input timedOut:(bool *)timedOut {
    if (_gpuRetired) return nil;
    memcpy(_activation[0].contents, input.bytes, sourceBytes);
    // A completion that never wrote its destination must not qualify
    // just because two successive inputs happened to have equal outputs.
    memset(_activation[3].contents, 0xff, resultBytes);
    id<MTLCommandBuffer> cb = [_queue commandBuffer];
    if (!cb) return nil;
    for (unsigned i = 0; i < 3; ++i) {
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        if (!enc) return nil;
        const uint32_t n = i == 2 ? MuyuDense3Last : MuyuDense3Width;
        [enc setComputePipelineState:_pipeline];
        [enc setBuffer:_activation[i] offset:0 atIndex:0];
        [enc setBuffer:_weight[i] offset:0 atIndex:1];
        [enc setBuffer:_activation[i + 1] offset:0 atIndex:2];
        [enc setBytes:&n length:sizeof(n) atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake(n / 128, 64, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
    }
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [cb addCompletedHandler:^(id<MTLCommandBuffer> completed) {
        (void)completed;
        dispatch_semaphore_signal(done);
    }];
    [cb commit];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, timeoutNs))) {
        *timedOut = true;
        _gpuRetired = true;
        return nil;
    }
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return nil;
    return [NSData dataWithBytes:_activation[3].contents length:resultBytes];
}

- (NSData *)neural:(NSData *)input timedOut:(bool *)timedOut {
    // The job holds only a provider and an immutable private input.
    // No late completion can observe the next request's input or output.
    MuyuNeuralCandidate call = _candidate;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block NSData *result = nil;
    dispatch_async(_neuralQueue, ^{
        @autoreleasepool {
            NSData *data = call(input);
            if ([data isKindOfClass:NSData.class] && data.length == resultBytes && data.bytes)
                result = [NSData dataWithBytes:data.bytes length:data.length];
            else if (data)
                result = NSData.data;
        }
        dispatch_semaphore_signal(done);
    });
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, timeoutNs))) {
        *timedOut = true;
        return nil;
    }
    return result;
}

- (NSData *)predictHalfRows:(NSData *)input report:(MuyuGraphReport *)report error:(NSError **)error {
    if (!report) return failure(error, @"A result report is required.");
    *report = {};
    if (_busy.test_and_set(std::memory_order_acquire)) return failure(error, @"Graph is already executing.");
    Running hold{_busy};
    uint64_t start = clockNs();
    if (![input isKindOfClass:NSData.class] || input.length != sourceBytes || !input.bytes)
        return failure(error, @"Expected 64 by 256 binary16 inputs.");
    NSData *x = [NSData dataWithBytes:input.bytes length:sourceBytes];
    NSMutableData *cpu = [NSMutableData dataWithLength:resultBytes];
    if (!x || !cpu ||
        dense3_reference(_plan, (const uint16_t *)x.bytes, nullptr, (uint16_t *)cpu.mutableBytes, nullptr))
        return failure(error, @"Invalid input or reference overflow.");
    report->referenceNs = clockNs() - start;
    report->frame = ++_frame;
    const Order plan = _policy.order();
    report->neuralFirst = plan.neuralFirst;
    Trial gpu, neural;
    NSData *g = nil, *n = nil;
    auto runGPU = [&] {
        uint64_t begin = clockNs();
        bool timeout = false;
        g = [self gpu:x timedOut:&timeout];
        gpu = inspect(g, cpu, timeout, begin, *report, false);
    };
    auto runNeural = [&] {
        uint64_t begin = clockNs();
        bool timeout = false;
        n = [self neural:x timedOut:&timeout];
        neural = inspect(n, cpu, timeout, begin, *report, true);
    };
    if (plan.neuralFirst) runNeural();
    // Recompute a failed neural frame with exactly the same input.
    if (plan.gpu || neural.outcome != Observation::Valid) runGPU();
    if (plan.neural && !plan.neuralFirst) runNeural();
    _policy.observe(gpu, neural);
    report->next = publicState(_policy.state());
    report->medianGpuNs = _policy.gpuMedian;
    report->medianNeuralNs = _policy.neuralMedian;
    report->samples = _policy.samples();
    report->decisions = _policy.decisions;
    NSData *chosen;
    if (!plan.gpu && neural.outcome == Observation::Valid) {
        report->selected = MuyuGraphNeural;
        chosen = n;
    } else if (gpu.outcome == Observation::Valid) {
        report->selected = MuyuGraphGPU;
        chosen = g;
    } else {
        report->selected = MuyuGraphReference;
        chosen = [cpu copy];
    }
    report->elapsedNs = clockNs() - start;
    return chosen;
}
@end

id<MuyuMetalGraph> MuyuCreateMetalGraph(id<MTLDevice> device, NSArray<NSData *> *weights,
                                        MuyuNeuralCandidate candidate, NSError **error) {
    return [[AdrenoDenseGraph alloc] initWithDevice:device
                                            weights:weights
                                    neuralCandidate:candidate
                                              error:error];
}
