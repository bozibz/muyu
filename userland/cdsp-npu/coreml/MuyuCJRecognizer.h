// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuSequenceStem.h"

enum { MuyuCJTop = 20 };
typedef struct {
    uint32_t label[MuyuCJTop];
    float score[MuyuCJTop]; // Unnormalized logits in descending order.
} MuyuCJRow;

// One HWC sample. Returns one ranked row per four input columns.
NSData *MuyuCJRecognize(NSData *net, NSData *blob, NSData *input,
                        struct MuyuNpuBatch **batch, NSError **error);

// Greedy CTC decoding with the source model's Unicode scalar table.
NSString *MuyuCJText(NSData *ranked, NSData *codemap);
