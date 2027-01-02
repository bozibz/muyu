// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuQuantized.h"

// A validated MIL image graph. The caller supplies tightly packed BGRA8.
// Results are packed HWC binary16 tensors in the declared return order.
@interface MuyuImageGraph : NSObject
@property(nonatomic, readonly) unsigned width, height;
@property(nonatomic, readonly) NSString *inputName;
@property(nonatomic, readonly) NSArray<NSString *> *outputs;
@property(nonatomic, readonly) NSArray<NSArray<NSNumber *> *> *outputShapes;
@property(nonatomic, readonly) unsigned convolutions;
+ (instancetype)graphWithMIL:(NSData *)mil weights:(NSData *)weights error:(NSError **)error;
// Layout validation alone does not authenticate a graph or its coefficients.
- (BOOL)matchesHWXLayout:(NSData *)metadata;
// Checks the I/O layout and packed convolution records, not the executable's control flow.
- (BOOL)matchesHWXCoefficients:(NSData *)asset;
- (NSArray<NSData *> *)evaluateBGRA:(NSData *)image batch:(struct MuyuNpuBatch **)batch error:(NSError **)error;
@end
