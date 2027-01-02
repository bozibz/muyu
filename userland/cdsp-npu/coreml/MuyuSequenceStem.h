// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuQuantized.h"

// One grayscale HWC sample from a sequence batch. The caller supplies
// validated alternating weight and bias tensors for the five pooling stages.
NSData *MuyuSequenceStem(NSData *input, unsigned width, NSArray<MuyuQuantizedTensor *> *layers,
                         struct MuyuNpuBatch **batch, NSError **error);
NSData *MuyuCJStem(NSData *input, unsigned width, NSArray<MuyuQuantizedTensor *> *layers,
                   struct MuyuNpuBatch **batch, NSError **error);
