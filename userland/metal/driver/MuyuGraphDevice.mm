// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Device.h"
#import "MuyuMetalGraph.h"

// Accept a complete typed graph before any Metal commands are recorded.
// Never infer an operation from a shader label or rewrite an in-flight CB.
@interface AdrenoDevice (MuyuGraphs) <MuyuMetalGraphDevice>
@end

@implementation AdrenoDevice (MuyuGraphs)
- (id<MuyuMetalGraph>)newMuyuDense3GraphWithWeights:(NSArray<NSData *> *)weights
                                    neuralCandidate:(MuyuNeuralCandidate)candidate
                                              error:(NSError **)error {
    return MuyuCreateMetalGraph(self, weights, candidate, error);
}
@end
