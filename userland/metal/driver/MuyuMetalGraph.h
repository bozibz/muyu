// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import <Metal/Metal.h>

NS_ASSUME_NONNULL_BEGIN

// The provider is the app's authorized Core ML client. It must return the
// uncorrected FP16 result of the same graph, or nil on failure. A plan
// preference alone does not establish hardware execution.
typedef NSData *_Nullable (^MuyuNeuralCandidate)(NSData *input);
typedef NS_ENUM(uint32_t, MuyuGraphBackend) {
    MuyuGraphNone,
    MuyuGraphGPU,
    MuyuGraphNeural,
    MuyuGraphReference
};
typedef NS_ENUM(uint32_t, MuyuGraphPreference) {
    MuyuPreferGPU,
    MuyuProbing,
    MuyuPreferNeural,
    MuyuNeuralDisabled
};
enum { MuyuGraphGPUBit = 1, MuyuGraphNeuralBit = 2 };
typedef struct {
    uint64_t frame, gpuNs, neuralNs, referenceNs, elapsedNs, medianGpuNs, medianNeuralNs;
    uint32_t attempted, mismatch, failed, timedOut, gpuUnequal, neuralUnequal, samples, decisions;
    MuyuGraphBackend selected;
    MuyuGraphPreference next;
    bool neuralFirst;
} MuyuGraphReport;

@protocol MuyuMetalGraph <NSObject>
// One complete, isolated inference. The caller owns the input until
// return. Only the validated result is published. Concurrent calls fail.
- (nullable NSData *)predictHalfRows:(NSData *)input report:(MuyuGraphReport *)report error:(NSError **)error;
@end

@protocol MuyuMetalGraphDevice <NSObject>
// Three static 64-row projections, 256 -> 256 -> 256 -> 128. The two
// hidden ReLUs are part of this operation. Pass nil for a GPU-only control.
// The six buffers alternate an output-major matrix and a zero bias.
- (nullable id<MuyuMetalGraph>)newMuyuDense3GraphWithWeights:(NSArray<NSData *> *)weights
                                             neuralCandidate:(nullable MuyuNeuralCandidate)candidate
                                                       error:(NSError **)error;
@end

// The test harness builds the same implementation for a standard MTLDevice.
// Production clients obtain the graph through the Adreno device protocol.
#ifdef __cplusplus
extern "C"
#endif
    id<MuyuMetalGraph> _Nullable MuyuCreateMetalGraph(id<MTLDevice> device, NSArray<NSData *> *weights,
                                                      MuyuNeuralCandidate _Nullable candidate, NSError **error);
NS_ASSUME_NONNULL_END
