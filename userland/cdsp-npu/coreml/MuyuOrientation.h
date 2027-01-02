// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuSequenceEncoder.h"

@interface MuyuOrientation : NSObject
@property(nonatomic, readonly) unsigned classes;
@property(nonatomic, readonly) NSArray<NSNumber *> *widths;
+ (instancetype)modelWithAsset:(NSData *)asset mil:(NSData *)mil weights:(NSData *)weights;
- (NSData *)evaluateImages:(NSData *)images positions:(NSData *)positions procedure:(unsigned)procedure
                     batch:(struct MuyuNpuBatch **)batch error:(NSError **)error;
@end

#import "MuyuAneWire.h"
// Consumes all transferred send rights, including those in rejected jobs.
uint64_t MuyuConsumeSequenceJob(MuyuOrientation *model, MuyuAneImageJob *job, uint64_t program,
                                unsigned proc, struct MuyuNpuBatch **batch, BOOL (^beginWrite)(void));
