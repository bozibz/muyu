// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compare trusted offline test snapshots only. Never follow embedded paths.
#import "MuyuMIL.h"
#include <assert.h>

static NSData *readFile(NSString *dir, NSString *name) {
    NSData *d = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:name]];
    assert(d.length);
    return d;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc < 4) return 64;
        NSString *dir = @(argv[1]);
        NSDictionary *net = [NSDictionary dictionaryWithContentsOfFile:
            [dir stringByAppendingPathComponent:@"net.plist"]][@"net"];
        NSData *compact = readFile(dir, @"net.additional.weights");
        NSData *hwx = readFile(dir, @"model.hwx");
        MuyuConvPlan plan;
        assert(MuyuConvChain(net, &plan));
        NSString *x = net[@"Inputs"][0], *y = [net[@"Units"] lastObject];
        MuyuAneNames names = {};
        assert(MuyuReadTensorLayout(hwx, plan.inputs, plan.filters[plan.depth-1].outputs,
                                    plan.input, plan.output, x, y, &names));
        assert([x isEqual:@(names.input)] && [net[@"Outputs"][0] isEqual:@(names.output)]);
        assert(MuyuConvData(MuyuTextConstants(hwx), compact, plan.inputs, plan.filters, plan.stages, plan.depth));
        for (int i = 2; i < argc; ++i) {
            NSData *mil = readFile(@(argv[i]), @"model.mil");
            NSData *weights = readFile(@(argv[i]), @"weights/weight.bin");
            BOOL matches = MuyuMILMatchesPlan(mil, weights, &plan, x, y, compact);
            if (matches != (i == 2)) {
                fprintf(stderr, "unexpected match=%d for %s against %s\n", matches, argv[i], argv[1]);
                return 1;
            }
            if (i != 2) continue;
            NSMutableData *bad = [compact mutableCopy];
            ((uint8_t *)bad.mutableBytes)[0] ^= 1;
            assert(!MuyuMILMatchesPlan(mil, weights, &plan, x, y, bad));
            assert(!MuyuMILMatchesPlan(mil, weights, &plan, y, x, compact));
            MuyuConvPlan altered = plan;
            altered.reluMask ^= 1;
            assert(!MuyuMILMatchesPlan(mil, weights, &altered, x, y, compact));
            altered = plan;
            altered.stages[plan.depth-1].skipRelu ^= 1;
            assert(!MuyuMILMatchesPlan(mil, weights, &altered, x, y, compact));
        }
        printf("%s matched compiler graph, layout and coefficients, rejected %d other models\n",
               argv[2], argc-3);
    }
}
