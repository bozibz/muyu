// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import <CoreML/CoreML.h>
#import "../../metal/driver/MuyuMetalGraph.h"

typedef NS_ENUM(unsigned, MuyuMLPPath) {
    MuyuMLPSource,
    MuyuMLPDense,
    MuyuMLPSplit,
    MuyuMLPMemory,
    MuyuMLPCPU,
    MuyuMLPNone,
    MuyuMLPGPU
};
typedef NS_ENUM(unsigned, MuyuMetalMode) { MuyuGPUControl, MuyuAdaptive, MuyuSplitControl };

typedef struct {
    unsigned attempted, failed, mismatched; // bit masks for the four MLModel paths
    unsigned unequal[4];
    double maxAbs[4];
    uint64_t predictionNs[4], referenceNs;
    MuyuMLPPath selected;
    MuyuMLPPath neuralCandidate;
    unsigned candidatePreferred, candidateOps;
    MuyuGraphReport metal;
} MuyuMLPDecision;

// Opt-in public Core ML client for the supported static FP16 row graph.
// Construct once off the main thread. A nil initializer leaves other
// models to the caller's original loader. Each instance serializes calls.
@interface MuyuMLPRoute : NSObject
@property(nonatomic, readonly) NSString *inputName, *outputName;
- (instancetype)initWithContentsOfURL:(NSURL *)url
                        configuration:(MLModelConfiguration *)cfg
                                error:(NSError **)error;
- (unsigned)preferredANE:(MuyuMLPPath)path;
- (unsigned)operations:(MuyuMLPPath)path;
// Opt in before the first prediction. The GPU control never submits an
// ANE candidate. The split control separately measures the strict pipeline.
- (BOOL)enableMetalDevice:(id<MTLDevice>)device mode:(MuyuMetalMode)mode error:(NSError **)error;
- (MLMultiArray *)prediction:(MLMultiArray *)input decision:(MuyuMLPDecision *)decision error:(NSError **)error;
@end
