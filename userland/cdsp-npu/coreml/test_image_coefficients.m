// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuQuantized.h"
#include <assert.h>
#include <stdio.h>

int main(int argc, char **argv) {
    if (argc != 5) return 64;
    @autoreleasepool {
        NSData *source = [NSData dataWithContentsOfFile:@(argv[1])];
        NSData *original = [NSData dataWithContentsOfFile:@(argv[2])];
        NSData *mil = [NSData dataWithContentsOfFile:@(argv[3])];
        NSData *blob = [NSData dataWithContentsOfFile:@(argv[4])];
        assert(MuyuImageCoefficientsMatch(source, original, mil, blob));
        assert(MuyuImageOperationsMatch(source, mil));
        for (NSNumber *pos in @[@128, @256, @384, @(blob.length-1)]) {
            NSMutableData *bad = [blob mutableCopy];
            ((uint8_t *)bad.mutableBytes)[pos.unsignedIntegerValue] ^= 1;
            assert(!MuyuImageCoefficientsMatch(source, original, mil, bad));
        }
        NSMutableData *changed = [original mutableCopy];
        ((uint8_t *)changed.mutableBytes)[128] ^= 1;
        assert(!MuyuImageCoefficientsMatch(source, changed, mil, blob));
        assert(!MuyuImageCoefficientsMatch(source, [original subdataWithRange:NSMakeRange(0, original.length-1)], mil, blob));
        assert(!MuyuImageCoefficientsMatch(source, original, mil, [blob subdataWithRange:NSMakeRange(0, blob.length-1)]));
        NSString *src = [[NSString alloc] initWithData:source encoding:NSASCIIStringEncoding];
        for (NSString *key in @[@"0.00424194336", @"offset = tensor<uint64, []>(64)"]) {
            NSString *bad = [src stringByReplacingOccurrencesOfString:key withString:
                [key hasPrefix:@"0"] ? @"0.5" : @"offset = tensor<uint64, []>(128)"];
            assert(!MuyuImageCoefficientsMatch([bad dataUsingEncoding:NSASCIIStringEncoding], original, mil, blob));
        }
        NSString *text = [[NSString alloc] initWithData:mil encoding:NSASCIIStringEncoding];
        for (NSString *key in @[@"bias = const_3_to_fp160", @"weight = const_2_to_fp160", @"x = _inversed_138_cast_fp16"]) {
            NSString *bad = [text stringByReplacingOccurrencesOfString:key withString:[key stringByAppendingString:@"x"]];
            assert(!MuyuImageCoefficientsMatch(source, original, [bad dataUsingEncoding:NSASCIIStringEncoding], blob));
        }
        NSString *swap = [text stringByReplacingOccurrencesOfString:@"bias = const_3_to_fp160" withString:@"bias = const_2_to_fp160"];
        swap = [swap stringByReplacingOccurrencesOfString:@"weight = const_2_to_fp160" withString:@"weight = const_3_to_fp160"];
        assert(!MuyuImageCoefficientsMatch(source, original, [swap dataUsingEncoding:NSASCIIStringEncoding], blob));
        NSString *scale = [text stringByReplacingOccurrencesOfString:@"0x1.43p-14" withString:@"0x1.44p-14"];
        assert(!MuyuImageCoefficientsMatch(source, original, [scale dataUsingEncoding:NSASCIIStringEncoding], blob));
        for (NSArray *edit in @[
            @[@"strides = tensor<int32, [2]>([2, 2])", @"strides = tensor<int32, [2]>([1, 1])"],
            @[@"0x1.01p-8", @"0x1.02p-8"],
            @[@"link_score_horizontal_ane, link_score_vertical_ane", @"link_score_vertical_ane, link_score_horizontal_ane"],
            @[@"align_corners = bool(false)", @"align_corners = bool(true)"],
            @[@"relu(", @"sigmoid("]
        ]) {
            NSString *bad = [text stringByReplacingOccurrencesOfString:edit[0] withString:edit[1]];
            NSData *candidate = [bad dataUsingEncoding:NSASCIIStringEncoding];
            assert(MuyuImageCoefficientsMatch(source, original, candidate, blob));
            assert(!MuyuImageOperationsMatch(source, candidate));
        }
        NSString *modified = [src stringByReplacingOccurrencesOfString:@"0.485107422" withString:@"0.5"];
        assert(!MuyuImageOperationsMatch([modified dataUsingEncoding:NSASCIIStringEncoding], mil));
        puts("[PASS] lowered operations, preprocessing, strides and output order checked");
        puts("[PASS] source and clone quantized operands match, changed data and bindings rejected");
    }
}
