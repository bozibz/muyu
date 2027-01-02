// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuQuantized.h"

// One independent sequence. Matrices are [weight,bias] pairs ordered by
// projection, four blocks of K/Q/V/output/expand/contract, and classifier.
// Each block shares one depthwise kernel between its two local reductions.
NSData *MuyuSequenceEncode(NSData *stem, NSData *positions, NSArray<NSArray<MuyuQuantizedTensor *> *> *matrices,
                           NSArray<MuyuQuantizedTensor *> *filters, NSArray<NSArray<NSData *> *> *norms,
                           struct MuyuNpuBatch **batch, NSError **error);
