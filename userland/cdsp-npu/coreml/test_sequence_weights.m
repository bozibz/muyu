// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuQuantized.h"

// Export constants in name order for an independent host comparison.
int main(int argc, char **argv) {
    if (argc != 3) return 64;
    @autoreleasepool {
        NSData *mil = [NSData dataWithContentsOfFile:@(argv[1])];
        NSData *blob = [NSData dataWithContentsOfFile:@(argv[2])];
        NSDictionary *norms = nil;
        NSDictionary *d = MuyuDecodeSequenceWeights(mil, blob, &norms);
        if (!d || !norms || MuyuDecodeBlockwise(mil, blob)) return 1;
        NSMutableData *all = [NSMutableData data];
        for (NSString *key in [d.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
            MuyuQuantizedTensor *tensor = d[key];
            [all appendData:tensor.values];
        }
        for (NSString *key in [norms.allKeys sortedArrayUsingSelector:@selector(compare:)])
            for (NSData *v in norms[key]) [all appendData:v];
        printf("quantized=%lu layer_norm=%lu elements=%lu\n", d.count, norms.count, all.length / 2);
        return [all writeToFile:@"sequence.bin" atomically:YES] ? 0 : 2;
    }
}
