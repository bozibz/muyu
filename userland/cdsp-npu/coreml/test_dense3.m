// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host replay of the real three-layer worker path. No Core ML hints,
// private framework calls, device connection or precomputed DSP reply.
#import "MuyuMIL.h"
#import "MuyuMLPAsset.h"
#import "MuyuObservation.h"
#import "dense3_mock.h"
#include <assert.h>
#include <stdio.h>

static NSData *readFile(NSString *directory, NSString *name) {
    NSData *data = [NSData dataWithContentsOfFile:[directory stringByAppendingPathComponent:name]];
    assert(data.length);
    return data;
}

static MuyuDensePair *load(NSString *dir, NSString *hwx) {
    if (hwx) {
        NSDictionary *net = [NSDictionary
            dictionaryWithContentsOfURL:[NSURL
                                            fileURLWithPath:[dir stringByAppendingPathComponent:@"net.plist"]]
                                  error:NULL];
        MuyuConvPlan plan;
        MuyuAneNames names;
        NSArray *params = MuyuRowProgram(net[@"net"], [NSData dataWithContentsOfFile:hwx],
                                         readFile(dir, @"net.additional.weights"), &plan, &names);
        assert(params && plan.depth == 3);
        NSMutableArray *widths = [NSMutableArray arrayWithObject:@(plan.inputs)];
        for (unsigned i = 0; i < plan.depth; ++i)
            [widths addObject:@(plan.filters[i].outputs)];
        MuyuDensePair *pair = [[MuyuDensePair alloc] initWithRows:plan.input.height
                                                           widths:widths
                                                         reluMask:plan.reluMask
                                                            error:NULL];
        assert([pair setWeightData:params error:NULL]);
        return pair;
    }
    if ([NSFileManager.defaultManager fileExistsAtPath:[dir stringByAppendingPathComponent:@"model.mil"]])
        return MuyuLoadMILData(readFile(dir, @"model.mil"), readFile(dir, @"weights/weight.bin"), NULL);
    return MuyuLoadEspresso(dir, NULL);
}

static void checkOrdered(NSString *module, NSString *dir, NSString *hwx, int argc, char **argv, BOOL compact) {
    [MuyuDensePair configureOrderedModule:module compact:compact];
    const char *kind=compact ? "compact" : "ordered";
    unsigned count=compact ? 48 : 3200;
    MuyuDensePair *pair = load(dir, hwx);
    assert(pair.dense3Eligible && pair.dense3Ordered && pair.dense3Compact==compact);
    pair.fp32Surfaces = YES;
    assert(!pair.dense3Ordered);
    pair.fp32Surfaces = NO;
    pair.useImageBatch = YES;
    assert(!pair.dense3Ordered);
    pair.useImageBatch = NO;
    char tag[65] = {}, changed[65] = {};
    assert([pair orderedReceiptTag:tag epoch:123 submitter:222]);
    assert([pair orderedReceiptTag:changed epoch:123 submitter:223] && strcmp(tag, changed));
    assert([pair orderedReceiptTag:changed epoch:124 submitter:222] && strcmp(tag, changed));
    assert(![pair orderedReceiptTag:changed epoch:123 submitter:0]);
    assert(![pair orderedReceiptTag:changed epoch:0 submitter:222]);
    MuyuObservation observed = {.compact=compact};
    dense3_mock_begin();
    MuyuNpuBatch *slot = NULL;
    puts("sample,outputs,ordered_products,ordered_rpc,layer_diff,test_tag,weight_bytes");
    for (int i = 4; i < argc; ++i)
        @autoreleasepool {
            NSString *sample = @(argv[i]);
            NSData *input = readFile(sample, @"input.bin");
            uint64_t calls = MuyuDensePair.hmxCalls, rpcs = muyu_npu_batch_rpcs();
            uint64_t verified = MuyuDensePair.dense3Verified;
            unsigned old = dense3_mock_invocations();
            NSData *result = [pair evaluatePacked:input batch:&slot error:NULL];
            assert(result.length == 16384 && [result isEqual:readFile(sample, @"step.bin")]);
            assert(MuyuDensePair.dense3Verified == verified + 1);
            assert(dense3_mock_invocations() == old + 1 && muyu_npu_batch_rpcs() == rpcs + 1);
            NSData *layer = readFile(sample, @"expected.bin");
            assert(layer.length == result.length);
            unsigned neq = 0;
            for (unsigned k = 0; k < 8192; ++k)
                neq += ((const uint16_t *)result.bytes)[k] != ((const uint16_t *)layer.bytes)[k];
            uint64_t work = MuyuDensePair.hmxCalls - calls;
            printf("%s/%s,8192,%llu,1,%u,%s,%u\n",
                   sample.stringByDeletingLastPathComponent.lastPathComponent.UTF8String,
                   sample.lastPathComponent.UTF8String, work, neq, tag,dense3_mock_weight_bytes());
            MuyuFrameReceipt receipt = {.sequence = i,
                                        .kind = kind,
                                        .write = MuyuWriteGranted,
                                        .products = work,
                                        .staged = work,
                                        .submitted = work,
                                        .rpcs = 1,
                                        .loadSequence = 2};
            MuyuAneOrigin origin = {(uint64_t)i, 222, (unsigned)i & 1};
            assert(MuyuObserveFinish(&observed, receipt, origin, tag));
            assert(observed.count == 1 && observed.run[0].frames == (uint64_t)i - 3 && !observed.dropped);
            receipt.kind=compact?"ordered":"compact";
            assert(!MuyuObserveFinish(&observed,receipt,origin,tag));
            receipt.kind=kind;
            receipt.receipt = 1;
            assert(!MuyuObserveFinish(&observed, receipt, origin, tag));
            assert(!observed.dropped);
        }
    MuyuExecutionStats stats = {.epoch = 123, .revision = 19, .attempts = observed.run[0].frames};
    NSString *records = MuyuObservationSnapshot(&observed, &stats, 501);
    assert([records hasPrefix:compact ? @"o2 " : @"o1 "]);
    if (compact) {
        MuyuAneTraffic traffic = {};
        muyu_ane_traffic_reset(&traffic);
        uint64_t generation=muyu_ane_traffic_start(&traffic,MuyuAneStageMap);
        assert(!MuyuTrafficSnapshot(&traffic,&stats,501));
        muyu_ane_traffic_end(&traffic,MuyuAneStageMap,generation,0xe00002c2u);
        NSString *trace=MuyuTrafficSnapshot(&traffic,&stats,501);
        assert([trace hasPrefix:@"t1 501 000000000000007b 19 "]);
        assert([trace containsString:@"s map 1 1 1 e00002c2\n"]);
        assert([trace containsString:@"s execute 0 0 0 00000000\n"]);
        assert(![trace containsString:@(tag)]);
    }
    assert([records containsString:@(tag)] && ![records containsString:@(changed)]);
    assert(!MuyuObserveFinish(&observed,
                              (MuyuFrameReceipt){.sequence = 9,
                                                 .kind = kind,
                                                 .write = MuyuWriteGranted,
                                                 .products = count,
                                                 .staged = count,
                                                 .submitted = count,
                                                 .rpcs = 1,
                                                 .loadSequence = 2},
                              (MuyuAneOrigin){8, 222, 0}, tag));
    assert(observed.dropped == 1);
    observed = (MuyuObservation){.compact=compact};
    for (unsigned j = 0; j < MuyuObservedLimit + 3; ++j) {
        uint64_t seq = 10 + j;
        MuyuFrameReceipt r = {.sequence = seq,
                              .kind = kind,
                              .write = MuyuWriteGranted,
                              .products = count,
                              .staged = count,
                              .submitted = count,
                              .rpcs = 1,
                              .loadSequence = 2};
        assert([pair orderedReceiptTag:tag epoch:123 submitter:222 + j]);
        assert(MuyuObserveFinish(&observed, r, (MuyuAneOrigin){seq, 222 + j, 0}, tag));
        assert(!observed.dropped && observed.latest == seq);
    }
    assert(observed.count == MuyuObservedLimit);
    for (unsigned j = 0; j < MuyuObservedLimit; ++j)
        assert(observed.run[j].frames == 1 && observed.run[j].sequence >= 13);
    NSData *input = readFile(@(argv[4]), @"input.bin");
    assert(![pair evaluatePacked:input batch:NULL error:NULL]);
    dense3_mock_fault(23);
    assert(![pair evaluatePacked:input batch:&slot error:NULL] && !slot && !pair.dense3Eligible);
    assert(![pair orderedReceiptTag:changed epoch:123 submitter:222]);
    dense3_mock_fault(0);
    // An ordered graph must not silently swap to a layer-rounded path.
    unsigned before = dense3_mock_invocations();
    assert(![pair evaluatePacked:input batch:&slot error:NULL] && !slot);
    pair = load(dir, hwx);
    dense3_mock_vtcm(65536);
    assert(![pair evaluatePacked:input batch:&slot error:NULL] && !slot);
    assert(!pair.dense3Eligible && dense3_mock_invocations() == before);
    dense3_mock_end();
}

static void checkEligibility(void) {
    MuyuSpatialStage stages[3] = {0};
    NSMutableArray *params = [NSMutableArray array];
    for (unsigned i = 0; i < 3; ++i) {
        unsigned n = i == 2 ? 128 : 256;
        [params addObject:[NSMutableData dataWithLength:2 * n * 256]];
        [params addObject:[NSMutableData dataWithLength:2 * n]];
    }
    for (unsigned mode = 0; mode < 6; ++mode) {
        stages[1].skip = mode == 1 ? 1 : 0;
        stages[0].gelu = mode == 2 ? MUYU_GELU_EXACT : 0;
        MuyuDensePair *pair = [[MuyuDensePair alloc] initWithRows:mode == 3 ? 63 : 64
                                                           widths:@[ @256, @256, @256, @128 ]
                                                         reluMask:mode == 2   ? 2
                                                                  : mode == 4 ? 1
                                                                              : 3
                                                        residuals:stages
                                                            error:NULL];
        assert([pair setWeightData:params error:NULL]);
        if (mode == 5) pair.softmaxInput = @"logits";
        assert(pair.dense3Eligible == (mode == 0));
        if (!mode) {
            pair.useImageBatch = YES;
            assert(!pair.dense3Eligible);
            pair.useImageBatch = NO;
            ((uint16_t *)[params[5] mutableBytes])[127] = 1;
            assert([pair setWeightData:params error:NULL] && !pair.dense3Eligible);
            ((uint16_t *)[params[5] mutableBytes])[127] = 0;
        }
    }
    // Espresso names even its sequential sources. An equal-sized
    // earlier value is not interchangeable with the preceding result.
    for (unsigned last = 1; last <= 3; ++last) {
        MuyuSpatialStage conv[] = {
            {.kernel = 1, .source = 1}, {.kernel = 1, .source = 2}, {.kernel = 1, .source = last}};
        MuyuDensePair *pair = [[MuyuDensePair alloc] initWithHeight:8
                                                              width:8
                                                             stages:conv
                                                             widths:@[ @256, @256, @256, @128 ]
                                                           reluMask:3
                                                              error:NULL];
        assert([pair setWeightData:params error:NULL] && pair.dense3Eligible == (last == 3));
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if ((argc == 5 || argc == 6) && !strcmp(argv[1], "--emit")) {
            NSString *dir = @(argv[2]), *source = nil, *target = nil;
            NSArray *ops=nil;
            NSArray *params = MuyuMILReadDense3Graph(readFile(dir, @"model.mil"),
                                                readFile(dir, @"weights/weight.bin"), &source, &target,&ops);
            if (!params) return 1;
            for (unsigned i = 0; i < 2; ++i) {
                NSData *asset = MuyuMLPAsset(source, target, params, i != 0);
                if (![asset writeToFile:@(argv[i + 3]) options:NSDataWritingWithoutOverwriting error:NULL])
                    return 2;
            }
            if (argc==6 && ![MuyuMLProgramSpec(source,target,ops) writeToFile:@(argv[5])
                            options:NSDataWritingWithoutOverwriting error:NULL]) return 2;
            return 0;
        }
        if (argc == 3 && !strcmp(argv[1], "--validate")) {
            [MuyuDensePair configureModule:@"/host/reference"];
            [MuyuDensePair configureDense3Module:@"/host/companion"];
            MuyuDensePair *pair = load(@(argv[2]), nil);
            return !pair ? 1 : !pair.dense3Eligible ? 2 : 0;
        }
        BOOL compact = argc>1 && !strcmp(argv[1],"--compact");
        BOOL ordered = compact || (argc>1 && !strcmp(argv[1],"--ordered"));
        if (ordered) { --argc; ++argv; }
        if (argc < 5) return 64;
        NSString *module = @(argv[1]), *dir = @(argv[2]);
        NSString *hwx = strcmp(argv[3], "-") ? @(argv[3]) : nil;
        [MuyuDensePair configureModule:module];
        MuyuDensePair *ordinary = load(dir, hwx);
        assert(ordinary && !ordinary.dense3Eligible);
        [MuyuDensePair configureDense3Module:module];
        if (ordered) {
            checkOrdered(module,dir,hwx,argc,argv,compact);
            return 0;
        }
        checkEligibility();
        MuyuDensePair *pair = load(dir, hwx);
        assert(pair.dense3Eligible);
        dense3_mock_begin();
        MuyuNpuBatch *slot = NULL;
        printf("sample,outputs,original_products,original_rpc,fused_products,fused_rpc\n");
        for (int i = 4; i < argc; ++i)
            @autoreleasepool {
                NSString *caseDir = @(argv[i]);
                NSData *x = readFile(caseDir, @"input.bin"), *ref = readFile(caseDir, @"expected.bin");
                assert(x.length == 32768 && ref.length == 16384);
                uint64_t calls = MuyuDensePair.hmxCalls, rpcs = muyu_npu_batch_rpcs(),
                         verified = MuyuDensePair.dense3Verified;
                unsigned before = dense3_mock_invocations();
                NSData *a = [ordinary evaluatePacked:x batch:&slot error:NULL];
                assert([a isEqual:ref] && dense3_mock_invocations() == before);
                uint64_t p = MuyuDensePair.hmxCalls, r = muyu_npu_batch_rpcs();
                assert(p > calls && r > rpcs);
                NSData *z = [pair evaluatePacked:x batch:&slot error:NULL];
                assert([z isEqual:ref] && MuyuDensePair.dense3Verified == verified + 1);
                assert(dense3_mock_invocations() == before + 1 && muyu_npu_batch_rpcs() == r + 1);
                printf("%s,%lu,%llu,%llu,%llu,1\n",
                       [[caseDir.stringByDeletingLastPathComponent.lastPathComponent
                           stringByAppendingPathComponent:caseDir.lastPathComponent] UTF8String],
                       ref.length / 2, p - calls, r - rpcs, MuyuDensePair.hmxCalls - p);
            }
        NSData *x = readFile(@(argv[4]), @"input.bin"), *ref = readFile(@(argv[4]), @"expected.bin");
        dense3_mock_fault(23);
        uint64_t calls = MuyuDensePair.hmxCalls;
        assert(![pair evaluatePacked:x batch:&slot error:NULL] && !slot);
        assert(!pair.dense3Eligible && MuyuDensePair.dense3Rejected == 1 && calls == MuyuDensePair.hmxCalls);
        dense3_mock_fault(0);
        unsigned before = dense3_mock_invocations();
        assert([[pair evaluatePacked:x batch:&slot error:NULL] isEqual:ref]);
        assert(dense3_mock_invocations() == before);
        pair = load(dir, hwx);
        assert(pair.dense3Eligible);
        dense3_mock_vtcm(65536);
        assert([[pair evaluatePacked:x batch:&slot error:NULL] isEqual:ref]);
        assert(!pair.dense3Eligible && dense3_mock_invocations() == before);
        assert(!muyu_npu_end_batch(&slot));
        dense3_mock_end();
    }
}
