// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic compiler records only. No aned cache or hardware required.
#import "MuyuAneCache.h"
#include "MuyuAnePlanes.h"
#include "muyu_npu_graph.h"
#include <assert.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

enum { words = 48, commands = 3 };
static void tensor(uint32_t *t, unsigned role, unsigned channels, const char *feature) {
    t[0] = 4;
    t[1] = words * 4;
    t[2] = role ? 3 : 1;
    if (!role)
        return;
    t[5] = role;
    t[6] = 136;
    t[8] = 144;
    t[9] = 5;
    t[10] = t[12] = t[13] = t[14] = t[30] = 1;
    t[11] = channels;
    t[20] = t[28] = t[32] = channels * 64;
    t[22] = t[24] = 64;
    t[26] = 2;
    t[31] = 168;
    strcpy((char *)t + t[6], "net");
    strcpy((char *)t + t[8], role == 1 ? "features" : "logits@output");
    strcpy((char *)t + t[31], feature);
}

static NSDictionary *unit(NSString *name, NSString *type, id inputs, NSDictionary *params) {
    NSMutableDictionary *op = [@{@"Type":type, @"Name":name, @"UnescapedName":name, @"Bottom":inputs,
        @"UnescapedBottom":inputs, @"EspressoLayerName":@"projection", @"OutputType":@"Float16",
        @"Params":params} mutableCopy];
    if ([type isEqual:@"Concat"] || [type isEqual:@"MatrixMultiplication"]) op[@"OutputChannels"] = @1;
    return op;
}

static NSDictionary *spec(NSString *name, unsigned rows, unsigned cols, unsigned start) {
    return @{@"ConstantName":name, @"ConstantByteOffset":@(start), @"ConstantIndex":@1, @"ConstantHeight":@1,
        @"ConstantType":@"Float16", @"ConstantChannels":@(rows), @"ConstantInterleave":@1,
        @"ConstantWidth":@(cols), @"ConstantPlaneStride":@(2*cols), @"ConstantRowStride":@(2*cols)};
}

static NSMutableDictionary *linearNet(unsigned k, unsigned n) {
    NSNumber *stride = k > 32 ? @128 : @64;
    return [@{@"Inputs":@[@"x"], @"Outputs":@[@"y"], @"Units":@[@"cat",@"mul"],
        @"Constants":@[@"w",@"one"], @"Weights":@[@"unused",@"net.additional.weights"],
        @"x":@{@"BatchSize":@1, @"InputChannels":@1, @"InputHeight":@1, @"InputInterleave":@1,
               @"InputType":@"Float16", @"InputWidth":@(k), @"InputPlaneStride":stride, @"InputRowStride":stride},
        @"y":@{@"Bottom":@"mul", @"OutputInterleave":@1, @"OutputType":@"Float16",
               @"OutputPlaneStride":@(n > 32 ? 128 : 64), @"OutputRowStride":@(n > 32 ? 128 : 64)},
        @"cat":unit(@"cat",@"Concat",@[@"x",@"one"],@{@"Dimension":@"Width"}),
        @"mul":unit(@"mul",@"MatrixMultiplication",@[@"cat",@"w"],@{}),
        @"w":spec(@"w",k+1,n,0), @"one":spec(@"one",1,1,2*(k+1)*n)} mutableCopy];
}

static BOOL matches(NSData *hwx, NSData *weights, unsigned k, unsigned n) {
    @autoreleasepool {
        return MuyuLinearChain(linearNet(k,n), hwx, weights, [NSMutableArray array]) != nil;
    }
}

// Build a second linear layer using separate bias addition. Its constants
// precede the first layer in the directory but follow it in the HWX.
static void checkChain(NSMutableData *hwx, NSMutableData *weights) {
    NSMutableDictionary *net = linearNet(32,16);
    net[@"Units"] = @[@"cat",@"mul",@"relu",@"second",@"sum"];
    net[@"Constants"] = @[@"w2",@"bias",@"w",@"one"];
    net[@"relu"] = unit(@"relu",@"Neuron",@"mul",@{@"Type":@"ReLU"});
    net[@"second"] = unit(@"second",@"MatrixMultiplication",@[@"relu",@"w2"],@{});
    net[@"sum"] = unit(@"sum",@"ElementWise",@[@"second",@"bias"],@{@"Type":@"Add"});
    net[@"w2"] = spec(@"w2",16,32,1060);
    net[@"bias"] = spec(@"bias",1,32,2084);
    net[@"y"] = @{@"Bottom":@"sum", @"OutputInterleave":@1, @"OutputType":@"Float16",
                 @"OutputPlaneStride":@64, @"OutputRowStride":@64};
    hwx.length = 2560;
    weights.length = 2148;
    uint16_t *a = hwx.mutableBytes, *b = weights.mutableBytes;
    for (unsigned i = 0; i < 512; ++i)
        a[736 + (i/256)*256 + (i%32)*8 + i/32%8] = b[530+i] = 0x3400 + i;
    for (unsigned i = 0; i < 32; ++i)
        a[1248+i] = b[1042+i] = 0x3800 + i;
    NSMutableArray *dims = [NSMutableArray array];
    NSArray<NSData *> *data = MuyuLinearChain(net,hwx,weights,dims);
    assert(([dims isEqual:@[@32,@16,@32]] && data.count == 4));
    assert(((const uint16_t *)data[2].bytes)[3*16+7] == b[530+7*32+3]);
    assert(!memcmp(data[3].bytes, b+1042, 64));
    [dims removeAllObjects];
    b[1073] ^= 1;
    assert(!MuyuLinearChain(net,hwx,weights,dims) && !dims.count);
    b[1073] ^= 1;
    for (NSDictionary *mutation in @[
        @{@"w2":spec(@"w2",16,32,0)}, @{@"bias":spec(@"bias",1,32,UINT_MAX)},
        @{@"relu":unit(@"relu",@"Neuron",@"x",@{@"Type":@"ReLU"})},
        @{@"sum":unit(@"sum",@"ElementWise",@[@"second",@"bias"],@{@"Type":@"Multiply"})},
        @{@"Constants":@[@"w",@"one",@"w",@"bias"]}, @{@"Units":@[@"cat",@"mul"]},
        @{@"extra":@{}}, @{@"second":@{@"Bottom":@[]}}]) {
        NSMutableDictionary *bad = [net mutableCopy];
        [bad addEntriesFromDictionary:mutation];
        assert(!MuyuLinearChain(bad,hwx,weights,dims) && !dims.count);
    }
}

// Build independent row-major and channel-interleaved compiler constants.
static void checkLinear(unsigned k, unsigned n) {
    unsigned lanes = k <= 32 ? 3 : 1;
    unsigned bytes = 64 * ((n * lanes + 31) / 32);
    NSMutableData *hwx = [NSMutableData dataWithLength:64 + bytes * ((k + lanes) / lanes)];
    NSMutableData *compact = [NSMutableData dataWithLength:2 * ((k + 1) * n + 1)];
    uint16_t *a = hwx.mutableBytes, *b = compact.mutableBytes;
    a[0] = b[(k + 1)*n] = 0x3c00;
    unsigned index = 0;
    for (unsigned start = 0; start <= k; start += lanes) {
        uint16_t *block = a + 32 + index++ * bytes / 2;
        for (unsigned col = 0; col < n; ++col)
            for (unsigned j = 0; j < lanes; ++j) {
                if (start + j > k) {
                    ++block;
                    continue;
                }
                unsigned pos = (start + j)*n + col;
                *block++ = b[pos] = 0x3000 + pos;
            }
    }
    assert(matches(hwx, compact, k, n));
    assert(!matches(hwx, compact, k + 1, n));
    assert(!matches(hwx, compact, k, 0));
    assert(!matches(hwx, compact, UINT_MAX, n));
    for (unsigned i = 0; i <= (k + 1)*n; ++i) {
        b[i] ^= 1;
        assert(!matches(hwx, compact, k, n));
        b[i] ^= 1;
    }
    a[32] = b[0] = 0x7c00;
    assert(!matches(hwx, compact, k, n));
    a[32] = b[0] = 0x3000;
    if (k == 32 && n == 16) checkChain([hwx mutableCopy], [compact mutableCopy]);
    hwx.length--;
    assert(!matches(hwx, compact, k, n));
}

static NSArray *projectionData(NSData *hw, NSData *w, unsigned inputs, unsigned outputs,
                               unsigned groups, unsigned projection) {
    MuyuConvFilter filters[] = {{3, outputs, groups, YES}, {1, projection, 1, NO}};
    return MuyuConvData(hw, w, inputs, filters, NULL, projection ? 2 : 1);
}

static void testConvConstants(void) {
    for (unsigned n = 8; n <= 16; n += 8) {
        uint16_t src[160], packed[256] = {};
        unsigned lanes = n / 8;
        for (unsigned i = 0; i < 10*n; i++) src[i] = 0x3000 + i;
        for (unsigned c = 0; c < n; c++) {
            uint16_t *lane = packed + (c / lanes) * 32 + c % lanes;
            lane[0] = src[9*n + c];
            for (unsigned j = 0; j < 9; j++) lane[lanes*(j+1)] = src[9*c+j];
        }
        NSData *hw = [NSData dataWithBytesNoCopy:packed length:sizeof(packed) freeWhenDone:NO];
        NSData *w = [NSData dataWithBytesNoCopy:src length:20*n freeWhenDone:NO];
        assert(projectionData(hw, w, 1, n, 1, 0));
        for (unsigned i = 0; i < 10*n; ++i) {
            src[i] ^= 1;
            assert(!projectionData(hw, w, 1, n, 1, 0));
            src[i] ^= 1;
        }
        assert(!projectionData(hw, w, 1, 3, 1, 0));
        assert(!projectionData([hw subdataWithRange:NSMakeRange(0,hw.length-1)], w, 1, n, 1, 0));
        assert(!projectionData(hw, [w subdataWithRange:NSMakeRange(0,w.length-1)], 1, n, 1, 0));
        packed[0] = src[9*n] = 0x7c00;
        assert(!projectionData(hw, w, 1, n, 1, 0));
    }
}

static void testStrideConstants(void) {
    // Source positions in each parity block, with -1 for padded taps.
    const int order[] = {0,2,6,8, 1,-1,7,-1, 3,5,-1,-1, 4,-1,-1,-1};
    for (unsigned kernel = 1; kernel <= 3; kernel += 2) {
        MuyuConvFilter filter = {kernel, 16, 1, YES};
        MuyuSpatialStage stage = {.kernel=kernel, .patchFlags=MUYU_PATCH_STRIDE2};
        uint16_t src[16*73], packed[8*288] = {};
        unsigned pitch = kernel == 1 ? 96 : 288;
        unsigned taps = kernel == 1 ? 4 : 16, k = 8*kernel*kernel;
        for (unsigned i = 0; i < 16*(k+1); ++i) src[i] = 0x3000+i;
        for (unsigned c = 0; c < 16; ++c) {
            uint16_t *lane = packed + c/2*pitch + c%2;
            lane[0] = src[k*16+c];
            for (unsigned j = 0; j < 8*taps; ++j) {
                int tap = kernel == 1 ? (j%4 ? -1 : 0) : order[j%16];
                if (tap >= 0) lane[2*(1+j)] = src[c*k + j/taps*kernel*kernel + tap];
            }
        }
        NSData *hw = [NSData dataWithBytesNoCopy:packed length:16*pitch freeWhenDone:NO];
        NSData *w = [NSData dataWithBytesNoCopy:src length:32*(k+1) freeWhenDone:NO];
        NSArray<NSData *> *data = MuyuConvData(hw,w,8,&filter,&stage,1);
        assert(data.count == 2 && data[0].length == 32*k && !memcmp(data[0].bytes,src,32*k));
        assert(!MuyuConvData(hw,w,8,&filter,NULL,1));
        for (unsigned i = 0; i < 2*(1+8*taps); ++i) {
            packed[i] ^= 1;
            assert(!MuyuConvData(hw,w,8,&filter,&stage,1));
            packed[i] ^= 1;
        }
    }
}

static void testStrideGroups(void) {
    MuyuSpatialStage stage = {.kernel=3, .patchFlags=MUYU_PATCH_STRIDE2};
    MuyuConvFilter filter = {3, 8, 8, YES};
    // Captured sparse parity masks for [0,2,-2,1,1,-2,0,-1,-2].
    const uint8_t row[64] = {0,60,0,0,18,0,68,0,192,0,192,17,0,64,0,188,5,0,60,0,192,1,0,60};
    const uint16_t taps[9] = {0,0x4000,0xc000,0x3c00,0x3c00,0xc000,0,0xbc00,0xc000};
    uint16_t weights[80];
    uint8_t records[512];
    for (unsigned c=0; c<8; ++c) {
        memcpy(weights+c*9, taps, sizeof(taps));
        weights[72+c] = 0x3c00;
        memcpy(records+c*64, row, 64);
    }
    NSData *hw = [NSData dataWithBytesNoCopy:records length:sizeof(records) freeWhenDone:NO];
    NSData *w = [NSData dataWithBytesNoCopy:weights length:sizeof(weights) freeWhenDone:NO];
    NSArray<NSData *> *data = MuyuConvData(hw,w,8,&filter,&stage,1);
    assert(data.count == 2);
    const uint16_t *matrix = data[0].bytes;
    for (unsigned c=0; c<8; ++c)
        for (unsigned i=0; i<72; ++i)
            assert(matrix[c*72+i] == (i/9 == c ? taps[i%9] : 0));
    for (unsigned i=0; i<sizeof(records); ++i) {
        records[i] ^= 1;
        assert(!MuyuConvData(hw,w,8,&filter,&stage,1));
        records[i] ^= 1;
    }
    filter = (MuyuConvFilter){3,16,4,YES};
    const int order[] = {0,2,6,8,1,-1,7,-1,3,5,-1,-1,4,-1,-1,-1};
    uint16_t src[16*19], packed[16*48] = {};
    for (unsigned i=0; i<16*19; ++i) src[i] = 0x3000+i;
    for (unsigned c=0; c<16; ++c) {
        uint16_t *record = packed + (c%4*4+c/4)*48;
        record[0] = src[288+c];
        for (unsigned i=0; i<32; ++i)
            if (order[i%16]>=0) record[1+i] = src[c*18+i/16*9+order[i%16]];
    }
    hw = [NSData dataWithBytesNoCopy:packed length:sizeof(packed) freeWhenDone:NO];
    w = [NSData dataWithBytesNoCopy:src length:sizeof(src) freeWhenDone:NO];
    data = MuyuConvData(hw,w,8,&filter,&stage,1);
    assert(data.count == 2);
    matrix = data[0].bytes;
    for (unsigned c=0; c<16; ++c)
        for (unsigned i=0; i<72; ++i)
            assert(matrix[c*72+i] == (i/18 == c/4 ? src[c*18+i%18] : 0));
    for (unsigned i=0; i<33; ++i) {
        packed[48+i] ^= 1;
        assert(!MuyuConvData(hw,w,8,&filter,&stage,1));
        packed[48+i] ^= 1;
    }
}

static void testGroupedProjection(void) {
    // 8 input channels, four groups, 16 filters and 12 pointwise outputs.
    uint16_t src[16*19 + 12*16], packed[16*32 + 8*32] = {};
    for (unsigned i = 0; i < sizeof(src)/2; ++i) src[i] = 0x3000 + i;
    for (unsigned group = 0; group < 4; ++group)
        for (unsigned j = 0; j < 4; ++j) {
            unsigned row = group*4+j;
            uint16_t *record = packed + (j*4+group)*32;
            record[0] = src[16*18+row];
            memcpy(record+1, src+row*18, 36);
        }
    for (unsigned j = 0; j < 12; ++j)
        for (unsigned i = 0; i < 16; ++i) {
            unsigned pos = j < 8 ? j/2*32 + 2*i + j%2 : (j-4)*32+i;
            packed[16*32 + pos] = src[16*19 + 16*j + i];
        }
    NSData *hw = [NSData dataWithBytesNoCopy:packed length:sizeof(packed) freeWhenDone:NO];
    NSData *w = [NSData dataWithBytesNoCopy:src length:sizeof(src) freeWhenDone:NO];
    NSArray<NSData *> *data = projectionData(hw, w, 8, 16, 4, 12);
    assert(data.count == 4 && data[0].length == 16*72*2);
    const uint16_t *matrix = data[0].bytes;
    for (unsigned j = 0; j < 16; ++j)
        for (unsigned i = 0; i < 72; ++i)
            assert(matrix[72*j+i] == (j/4 == i/18 ? src[18*j+i%18] : 0));
    assert(data[1].length == 32 && !memcmp(data[1].bytes, src+288, 32));
    assert(data[2].length == 384 && !memcmp(data[2].bytes, src+304, 384));
    assert([data[3] isEqual:[NSMutableData dataWithLength:24]]);
    for (unsigned i = 0; i < sizeof(src)/2; ++i) {
        src[i] ^= 1;
        assert(!projectionData(hw, w, 8, 16, 4, 12));
        src[i] ^= 1;
    }
    assert(!projectionData(hw, w, 8, 16, 0, 12));
    assert(!projectionData(hw, w, 8, 16, 3, 12));
    assert(!projectionData(hw, w, 8, 16, 4, 17));
    assert(!projectionData(hw, w, 8, 16, 4, 0));
    src[495] = packed[16*32+7*32+15] = 0x7e00;
    assert(!projectionData(hw, w, 8, 16, 4, 12));
}

static NSMutableDictionary *spatialUnit(NSString *name, id bottom, NSString *type, NSDictionary *params) {
    return [@{@"Name":name, @"UnescapedName":name, @"Type":type, @"Bottom":bottom,
              @"UnescapedBottom":bottom, @"OutputType":@"Float16", @"Params":params,
              @"EspressoLayerName":name} mutableCopy];
}

static void testConvChain(void) {
    NSMutableDictionary *kernel = [@{@"KernelGroupReuse":@NO, @"KernelHeight":@3, @"KernelIndex":@1,
        @"KernelMode":@"Dense", @"KernelOffset":@0, @"KernelType":@"Float16", @"KernelWidth":@3,
        @"Step":@[@1,@1], @"Type":@"Conv", @"PaddingMode":@"Zero", @"PadTop":@1, @"PadBot":@1,
        @"PadLeft":@1, @"PadRight":@1} mutableCopy];
    NSMutableDictionary *pool = [@{@"Type":@"Max", @"KernelHeight":@2, @"KernelWidth":@2,
                                   @"Step":@[@2,@2]} mutableCopy];
    NSMutableDictionary *avg = [@{@"Type":@"Avg", @"KernelHeight":@4, @"KernelWidth":@4,
                                  @"Step":@[@1,@1], @"AverageCountExcludePadding":@NO} mutableCopy];
    NSMutableDictionary *next = [kernel mutableCopy];
    next[@"KernelOffset"] = @144;
    NSMutableDictionary *first = spatialUnit(@"c1", @"x", @"Conv", kernel);
    first[@"OutputChannels"] = @8;
    NSMutableDictionary *second = spatialUnit(@"c2", @"pool", @"Conv", next);
    second[@"OutputChannels"] = @64;
    NSDictionary *net = @{
        @"Inputs":@[@"x"], @"Outputs":@[@"y"], @"Weights":@[@"unused",@"net.additional.weights"],
        @"Units":@[@"c1",@"act",@"pool",@"c2",@"avg"],
        @"x":@{@"BatchSize":@1, @"InputChannels":@1, @"InputHeight":@8, @"InputInterleave":@1,
               @"InputType":@"Float16", @"InputWidth":@8, @"InputPlaneStride":@512, @"InputRowStride":@64},
        @"c1":first, @"act":spatialUnit(@"act", @"c1", @"Neuron", @{@"Type":@"ReLU"}),
        @"pool":spatialUnit(@"pool", @"act", @"Pooling", pool), @"c2":second,
        @"avg":spatialUnit(@"avg", @"c2", @"Pooling", avg),
        @"y":@{@"Bottom":@"avg", @"OutputInterleave":@1, @"OutputType":@"Float16",
               @"OutputPlaneStride":@64, @"OutputRowStride":@64}};
    MuyuConvPlan plan = {};
    assert(MuyuConvChain(net, &plan) && plan.depth == 2 && plan.reluMask == 1);
    assert(plan.input.height == 8 && plan.output.height == 1 && plan.output.width == 1);
    assert(plan.stages[0].patchFlags == MUYU_PATCH_MATCH_SIZE && plan.stages[0].poolAfter == MUYU_POOL_MAX);
    assert(plan.stages[1].globalPool == MUYU_POOL_GLOBAL_AVG && !plan.filters[1].bias && plan.filters[1].outputs == 64);
    NSMutableDictionary *maxNet = [net mutableCopy];
    NSMutableDictionary *maxParams = [avg mutableCopy];
    maxParams[@"Type"] = @"Max";
    [maxParams removeObjectForKey:@"AverageCountExcludePadding"];
    maxNet[@"avg"] = spatialUnit(@"avg", @"c2", @"Pooling", maxParams);
    assert(MuyuConvChain(maxNet, &plan) && plan.stages[1].globalPool == MUYU_POOL_GLOBAL_MAX);
    maxParams[@"KernelWidth"] = @1;
    maxNet[@"avg"] = spatialUnit(@"avg", @"c2", @"Pooling", maxParams);
    assert(!MuyuConvChain(maxNet, &plan));
    NSMutableDictionary *down = [net mutableCopy];
    [down removeObjectsForKeys:@[@"act",@"pool",@"c2",@"avg"]];
    down[@"Units"] = @[@"c1"];
    down[@"y"] = @{@"Bottom":@"c1", @"OutputInterleave":@1, @"OutputType":@"Float16",
                   @"OutputPlaneStride":@192, @"OutputRowStride":@64};
    NSMutableDictionary *valid = [kernel mutableCopy];
    [valid removeObjectsForKeys:@[@"PaddingMode",@"PadTop",@"PadBot",@"PadLeft",@"PadRight"]];
    first[@"Params"] = valid;
    valid[@"Step"] = @[@2,@2];
    assert(MuyuConvChain(down, &plan) && plan.depth == 1);
    assert(plan.output.width == 3 && plan.output.height == 3 &&
           plan.stages[0].patchFlags == MUYU_PATCH_STRIDE2);
    NSMutableDictionary *input = [net[@"x"] mutableCopy];
    input[@"InputWidth"] = @10;
    input[@"InputHeight"] = @7;
    input[@"InputPlaneStride"] = @448;
    down[@"x"] = input;
    assert(MuyuConvChain(down, &plan) && plan.output.width == 4 && plan.output.height == 3);
    valid[@"KernelWidth"] = valid[@"KernelHeight"] = @1;
    NSMutableDictionary *pointOut = [down[@"y"] mutableCopy];
    pointOut[@"OutputPlaneStride"] = @256;
    NSDictionary *oldOut = down[@"y"];
    down[@"y"] = pointOut;
    assert(MuyuConvChain(down, &plan) && plan.output.width == 5 && plan.output.height == 4);
    assert(plan.stages[0].kernel == 1 && plan.stages[0].patchFlags == MUYU_PATCH_STRIDE2);
    valid[@"KernelWidth"] = valid[@"KernelHeight"] = @3;
    down[@"y"] = oldOut;
    input[@"InputHeight"] = @2;
    input[@"InputPlaneStride"] = @128;
    assert(!MuyuConvChain(down, &plan));
    down[@"x"] = net[@"x"];
    for (NSArray *step in @[@[@1,@2],@[@2,@1],@[@3,@3],@[@2],@[@1,@1]]) {
        valid[@"Step"] = step;
        assert(!MuyuConvChain(down, &plan));
    }
    first[@"Params"] = kernel;
    kernel[@"Step"] = @[@2,@2];
    assert(!MuyuConvChain(down, &plan));
    down[@"y"] = pointOut;
    assert(!MuyuConvChain(down, &plan)); // Even dimensions require trailing padding only.
    kernel[@"PadTop"] = kernel[@"PadLeft"] = @0;
    assert(MuyuConvChain(down, &plan) && plan.output.height == 4 && plan.output.width == 4);
    assert(plan.stages[0].patchFlags == (MUYU_PATCH_MATCH_SIZE | MUYU_PATCH_STRIDE2));
    input[@"InputHeight"] = @8;
    input[@"InputPlaneStride"] = @512;
    input[@"InputWidth"] = @9;
    down[@"x"] = input;
    assert(!MuyuConvChain(down, &plan));
    kernel[@"PadLeft"] = @1;
    assert(MuyuConvChain(down, &plan) && plan.output.width == 5);
    kernel[@"PadTop"] = @1;
    assert(!MuyuConvChain(down, &plan));
    kernel[@"Step"] = @[@1,@1];
    next[@"KernelOffset"] = @142;
    assert(!MuyuConvChain(net, &plan));
    next[@"KernelOffset"] = @144;
    kernel[@"PadLeft"] = @0;
    assert(!MuyuConvChain(net, &plan));
    kernel[@"PadLeft"] = @1;
    pool[@"Step"] = @[@1,@2];
    assert(!MuyuConvChain(net, &plan));
    pool[@"Step"] = @[@2,@2];
    avg[@"KernelWidth"] = @3;
    assert(!MuyuConvChain(net, &plan));
    avg[@"KernelWidth"] = @4;
    second[@"Bottom"] = second[@"UnescapedBottom"] = @"act";
    assert(!MuyuConvChain(net, &plan));
    second[@"Bottom"] = second[@"UnescapedBottom"] = @"pool";
    assert(MuyuConvChain(net, &plan));

    NSMutableDictionary *res = [net mutableCopy];
    [res removeObjectForKey:@"avg"];
    res[@"Units"] = @[@"c1",@"act",@"pool",@"c2",@"sum",@"post"];
    res[@"y"] = @{@"Bottom":@"post", @"OutputInterleave":@1, @"OutputType":@"Float16",
                  @"OutputPlaneStride":@256, @"OutputRowStride":@64};
    res[@"post"] = spatialUnit(@"post", @"sum", @"Neuron", @{@"Type":@"ReLU"});
    NSMutableDictionary *sum = spatialUnit(@"sum", @[@"c2",@"pool"], @"ElementWise", @{@"Type":@"Add"});
    res[@"sum"] = sum;
    assert(!MuyuConvChain(res, &plan)); // Channel mismatch.
    second[@"OutputChannels"] = @8;
    assert(MuyuConvChain(res, &plan) && plan.stages[1].skip == 2 && plan.stages[1].skipRelu);
    NSMutableDictionary *reduced = [res mutableCopy];
    reduced[@"Units"] = [res[@"Units"] arrayByAddingObject:@"avg"];
    reduced[@"y"] = net[@"y"];
    reduced[@"avg"] = spatialUnit(@"avg", @"post", @"Pooling", avg);
    assert(MuyuConvChain(reduced, &plan) && plan.stages[1].globalPool == MUYU_POOL_GLOBAL_AVG);
    assert(plan.stages[1].skipRelu && plan.output.height == 1 && plan.output.width == 1);
    reduced[@"avg"] = spatialUnit(@"avg", @"sum", @"Pooling", avg);
    assert(!MuyuConvChain(reduced, &plan));
    reduced[@"avg"] = spatialUnit(@"avg", @"post", @"Pooling", pool);
    reduced[@"y"] = @{@"Bottom":@"avg", @"OutputInterleave":@1, @"OutputType":@"Float16",
                      @"OutputPlaneStride":@128, @"OutputRowStride":@64};
    assert(!MuyuConvChain(reduced, &plan));
    sum[@"Bottom"] = @[@"pool",@"c2"];
    assert(!MuyuConvChain(res, &plan));
    sum[@"UnescapedBottom"] = sum[@"Bottom"];
    assert(MuyuConvChain(res, &plan) && plan.stages[1].skip == 2);
    sum[@"Params"] = @{@"Type":@"Mul"};
    assert(!MuyuConvChain(res, &plan));
    sum[@"Params"] = @{@"Type":@"Add"};
    for (id edges in @[@[@"c2"], @[@"c2",@"sum"], @[@"c2",@"act"], @[@"c2",@"c2"],
                       @[@"x",@"pool"], @[@"c2",@1], @"c2"]) {
        sum[@"Bottom"] = sum[@"UnescapedBottom"] = edges;
        assert(!MuyuConvChain(res, &plan));
    }
    // A second branch projects the pooled tensor independently of c2.
    second[@"OutputChannels"] = @16;
    res[@"Units"] = @[@"c1",@"act",@"pool",@"c2",@"project",@"sum",@"post"];
    NSMutableDictionary *projectParams = [next mutableCopy];
    projectParams[@"KernelOffset"] = @(144 + 2*8*9*16);
    NSMutableDictionary *project = spatialUnit(@"project", @"pool", @"Conv", projectParams);
    project[@"OutputChannels"] = @16;
    res[@"project"] = project;
    sum[@"Bottom"] = sum[@"UnescapedBottom"] = @[@"project",@"c2"];
    assert(MuyuConvChain(res, &plan) && plan.depth == 3);
    assert(MuyuStageInput(plan.stages, 2) == 1 && plan.stages[2].skip == 3);
    for (NSString *name in @[@"act", @"sum", @"project", @"unknown"]) {
        project[@"Bottom"] = project[@"UnescapedBottom"] = name;
        assert(!MuyuConvChain(res, &plan));
    }
    project[@"Bottom"] = project[@"UnescapedBottom"] = @"pool";
    // A matching shape alone must not allow a disconnected convolution.
    second[@"OutputChannels"] = project[@"OutputChannels"] = @8;
    projectParams[@"KernelOffset"] = @(144 + 2*8*9*8);
    assert(MuyuConvChain(res, &plan));
    sum[@"Bottom"] = sum[@"UnescapedBottom"] = @[@"project",@"pool"];
    assert(!MuyuConvChain(res, &plan));
    second[@"OutputChannels"] = @64;
    assert(MuyuConvChain(net, &plan));

    // A 64-channel stage uses eight interleaved lanes in every record.
    uint16_t src[72+64*72], packed[8*32+64*72] = {};
    for (unsigned i = 0; i < 72; ++i)
        packed[i/9*32+i%9] = src[i] = 0x3000+i;
    for (unsigned c = 0; c < 64; ++c)
        for (unsigned k = 0; k < 72; ++k)
            packed[256+c/8*576+8*k+c%8] = src[72+72*c+k] = 0x3000+72*c+k;
    NSData *hw = [NSData dataWithBytesNoCopy:packed length:sizeof(packed) freeWhenDone:NO];
    NSData *w = [NSData dataWithBytesNoCopy:src length:sizeof(src) freeWhenDone:NO];
    NSArray<NSData *> *data = MuyuConvData(hw, w, plan.inputs, plan.filters, plan.stages, plan.depth);
    assert(data.count == 4 && data[2].length == 9216 && !memcmp(data[2].bytes, src+72, 9216));
    assert([data[3] isEqual:[NSMutableData dataWithLength:128]]);
    src[72+64*72-1] ^= 1;
    assert(!MuyuConvData(hw, w, plan.inputs, plan.filters, plan.stages, plan.depth));
}

static void testBranchWeights(void) {
    // Two pointwise projections of a four-channel input, with different
    // output widths. The second matrix must have four columns, not eight.
    MuyuConvFilter filters[] = {{1,8,1,NO}, {1,16,1,NO}};
    MuyuSpatialStage stages[] = {{.kernel=1}, {.kernel=1,.source=1}};
    uint16_t src[96], packed[512] = {};
    for (unsigned i = 0; i < 96; ++i) src[i] = 0x3000+i;
    for (unsigned c = 0; c < 8; ++c)
        for (unsigned k = 0; k < 4; ++k) {
            packed[c*32+k] = src[4*c+k];
            for (unsigned j = 0; j < 2; ++j)
                packed[256+c*32+2*k+j] = src[32+4*(2*c+j)+k];
        }
    NSData *hw = [NSData dataWithBytesNoCopy:packed length:sizeof(packed) freeWhenDone:NO];
    NSData *w = [NSData dataWithBytesNoCopy:src length:sizeof(src) freeWhenDone:NO];
    NSArray<NSData *> *data = MuyuConvData(hw, w, 4, filters, stages, 2);
    assert(data.count == 4 && data[2].length == 128 && !memcmp(data[2].bytes, src+32, 128));
    stages[1].source = 0;
    assert(!MuyuConvData(hw, w, 4, filters, stages, 2));
    stages[1].source = 3;
    assert(!MuyuConvData(hw, w, 4, filters, stages, 2));
}

static void testPlaneCopies(void) {
    {
        uint16_t live[3*784], padded[3*800], copy[3*784];
        MuyuAneSpatial shape={3,784};
        for (unsigned i=0; i<3*784; ++i) live[i]=i+1;
        memset(padded,0xa5,sizeof(padded));
        assert(muyu_ane_copy_planes(padded,sizeof(padded),live,sizeof(live),1,shape,false));
        for (unsigned r=0; r<3; ++r) {
            assert(!memcmp(padded+r*800,live+r*784,2*784));
            for (unsigned j=784; j<800; ++j) assert(padded[r*800+j]==0xa5a5);
        }
        assert(!muyu_ane_copy_planes(copy,sizeof(copy),padded,sizeof(live),1,shape,true));
        assert(muyu_ane_copy_planes(copy,sizeof(copy),padded,sizeof(padded),1,shape,true));
        assert(!memcmp(live,copy,sizeof(live)));
    }
    uint16_t packed[3*4*64], surface[3*4*64], output[3*4*64];
    for (unsigned w = 1; w <= 64; ++w) {
        MuyuAneSpatial shape = {4,w};
        unsigned stride = w <= 32 ? 32 : 64;
        size_t live = 2*3*4*w, bytes = 2*3*4*stride;
        memset(surface, 0xa5, sizeof(surface));
        memset(output, 0, sizeof(output));
        for (unsigned i = 0; i < live/2; ++i)
            packed[i] = (uint16_t)(i*8191 + 0x8000);
        assert(!muyu_ane_copy_planes(surface, bytes-1, packed, live, 3, shape, false));
        assert(!muyu_ane_copy_planes(surface, bytes, packed, live-1, 3, shape, false));
        assert(muyu_ane_copy_planes(surface, bytes, packed, live, 3, shape, false));
        for (unsigned c = 0; c < 3; ++c)
            for (unsigned y = 0; y < 4; ++y)
                for (unsigned x = 0; x < stride; ++x)
                    assert(surface[(c*4+y)*stride+x] == (x < w ? packed[(y*w+x)*3+c] : 0xa5a5));
        assert(!muyu_ane_copy_planes(output, live, surface, bytes-1, 3, shape, true));
        assert(!muyu_ane_copy_planes(output, live+1, surface, bytes, 3, shape, true));
        assert(muyu_ane_copy_planes(output, live, surface, bytes, 3, shape, true));
        assert(!memcmp(packed, output, live));
    }
    assert(!muyu_ane_copy_planes(output, 2, surface, 64, 1, (MuyuAneSpatial){1,65}, true));
    assert(!muyu_ane_copy_planes(NULL, 2, surface, 64, 1, (MuyuAneSpatial){1,1}, true));
    float wide[3*4*64];
    _Float16 halves[3*4*64];
    for (unsigned w = 1; w <= 64; ++w) {
        MuyuAneSpatial shape = {4,w};
        unsigned stride = (w+15)&~15u;
        size_t live = 2*3*4*w, bytes = 4*3*4*stride;
        for (unsigned i=0; i<bytes/4; ++i) wide[i] = ((int)i-300)/7.0f;
        assert(!muyu_ane_copy_typed_planes(halves,live,wide,bytes-1,3,shape,6,true));
        assert(muyu_ane_copy_typed_planes(halves,live,wide,bytes,3,shape,6,true));
        for (unsigned c=0; c<3; ++c)
            for (unsigned y=0; y<4; ++y)
                for (unsigned x=0; x<w; ++x)
                    assert(halves[(y*w+x)*3+c] == (_Float16)wide[(c*4+y)*stride+x]);
        for (unsigned i=0; i<bytes/4; ++i) wide[i] = -999;
        assert(!muyu_ane_copy_typed_planes(wide,bytes-1,halves,live,3,shape,6,false));
        assert(muyu_ane_copy_typed_planes(wide,bytes,halves,live,3,shape,6,false));
        for (unsigned i=0; i<bytes/4; ++i)
            assert(wide[i] == (i%stride<w ? (float)(_Float16)(((int)i-300)/7.0f) : -999));
    }
    float invalid[] = {NAN, INFINITY, 1e9f};
    for (unsigned j=0; j<3; ++j) {
        wide[0] = invalid[j];
        assert(!muyu_ane_copy_typed_planes(halves,2,wide,64,1,(MuyuAneSpatial){1,1},6,true));
    }
    puts("ANE planar FP16/FP32 copies, padding and capacity checks passed");
}

static void testLargeCache(void) {
    NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
    assert(mkdir(path.fileSystemRepresentation, 0700) == 0);
    int parent = open(path.fileSystemRepresentation, O_RDONLY | O_DIRECTORY);
    assert(parent >= 0);
    char name[65];
    for (unsigned i = 0; i < 520; ++i) {
        snprintf(name, sizeof(name), "%064X", i);
        assert(!mkdirat(parent, name, 0700));
    }
    uid_t uid = getuid();
    int fd = MuyuOpenKeyDirectory(parent, name, uid);
    assert(fd >= 0);
    close(fd);
    assert(MuyuOpenKeyDirectory(parent, name, uid + 1) < 0);
    assert(!fchmodat(parent, name, 0777, 0));
    assert(MuyuOpenKeyDirectory(parent, name, uid) < 0);
    memset(name, 'A', 64);
    assert(!mkdirat(parent, name, 0700));
    fd = MuyuOpenKeyDirectory(parent, name, uid);
    assert(fd >= 0);
    close(fd);
    char target[65];
    memcpy(target, name, sizeof(target));
    memset(name, 'B', 64);
    assert(!symlinkat(target, parent, name));
    assert(MuyuOpenKeyDirectory(parent, name, uid) < 0);
    memset(name, 'c', 64);
    assert(!mkdirat(parent, name, 0700));
    assert(MuyuOpenKeyDirectory(parent, name, uid) < 0);
    memset(name, 'C', 64);
    assert(MuyuOpenKeyDirectory(parent, name, uid) < 0);
    assert(MuyuOpenKeyDirectory(parent, "..", uid) < 0);
    close(parent);
    assert([NSFileManager.defaultManager removeItemAtPath:path error:NULL]);
    puts("ANE exact cache lookup with 520 entries and ownership checks passed");
}

static void testEspressoClone(void) {
    NSString *key = [@"A" stringByPaddingToLength:64 withString:@"A" startingAtIndex:0];
    NSString *path = [NSString stringWithFormat:
        @"/Library/Caches/com.apple.aned/clones/%@/Fresh.mlmodelc/model.espresso.weights", key];
    NSData *(^record)(id,id) = ^NSData *(id module, id weights) {
        NSDictionary *doc = @{@"Version":@"1.0.9",
            @"ModelDebugInformation":@{@"ModuleInformation":@[module]},
            @"net":@{@"Weights":weights}};
        return [NSPropertyListSerialization dataWithPropertyList:doc format:NSPropertyListBinaryFormat_v1_0
                                                         options:0 error:NULL];
    };
    NSDictionary *module = @{@"ModuleBundleName":@"com.apple.EspressoFramework"};
    NSData *good = record(module, @[path, @"net.additional.weights"]);
    const char *name = "Fresh.mlmodelc";
    assert(MuyuEspressoCloneMatches(good, key.UTF8String, name));
    assert(MuyuEspressoCloneMatches(record(module, @[path]), key.UTF8String, name));
    assert(!MuyuEspressoCloneMatches(good, key.UTF8String, "Other.mlmodelc"));
    assert(!MuyuEspressoCloneMatches(good, key.UTF8String, "../Fresh.mlmodelc"));
    char other[64];
    memset(other, 'B', sizeof(other));
    assert(!MuyuEspressoCloneMatches(good, other, name));
    for (id bad in @[@[], @1, @[path, path], @[path, @"net.additional.weights", path],
                     @[[path stringByAppendingString:@".extra"]], @[@1]])
        assert(!MuyuEspressoCloneMatches(record(module, bad), key.UTF8String, name));
    assert(!MuyuEspressoCloneMatches(record(@1, @[path]), key.UTF8String, name));
    assert(!MuyuEspressoCloneMatches(record(@{}, @[path]), key.UTF8String, name));
    puts("ANE Espresso clone key, module and weight path checks passed");
}

static void testProgramSource(void) {
    NSString *a = [@"A" stringByPaddingToLength:64 withString:@"A" startingAtIndex:0];
    NSString *b = [@"B" stringByPaddingToLength:64 withString:@"B" startingAtIndex:0];
    NSString *line = [NSString stringWithFormat:@"\n\t-i /Library/Caches/com.apple.aned/tmp/app/%@/%@/net.plist\n\t-o ", a, b];
    NSData *record = [line dataUsingEncoding:NSUTF8StringEncoding];
    char key[MuyuAneKeyBytes];
    assert(MuyuProgramSourceKey(record, "app", b.UTF8String, key));
    assert(!memcmp(key, a.UTF8String, sizeof(key)));
    assert(!MuyuProgramSourceKey(record, "app2", b.UTF8String, key));
    assert(!MuyuProgramSourceKey(record, "app", a.UTF8String, key));
    for (NSUInteger n = 0; n < record.length; n++)
        assert(!MuyuProgramSourceKey([record subdataWithRange:NSMakeRange(0,n)], "app", b.UTF8String, key));
    NSMutableData *bad = [record mutableCopy];
    [bad appendData:record];
    assert(!MuyuProgramSourceKey(bad, "app", b.UTF8String, key));
    bad = [record mutableCopy];
    ((char *)bad.mutableBytes)[[line rangeOfString:a].location] = '/';
    assert(!MuyuProgramSourceKey(bad, "app", b.UTF8String, key));
}

// One 32 -> 128 linear layer. Each eight-lane block has eight biases,
// 32 interleaved columns and 24 trailing zero halves.
static void testLinearBias(void) {
    enum { headerSize = 32 + 3*words*4 + 152, pitch = 288, length = 16*pitch*2 };
    NSMutableData *hwx = [NSMutableData dataWithLength:headerSize+length];
    uint32_t *h = hwx.mutableBytes;
    uint32_t prefix[] = {0xbeefface,0x80,9,2,4,headerSize-32};
    memcpy(h,prefix,sizeof(prefix));
    uint32_t *proc=h+8, *in=proc+words, *out=in+words, *segment=out+words;
    tensor(proc,0,0,"");
    proc[2]=4; proc[3]=546;
    tensor(in,1,1,"x");
    tensor(out,2,1,"y_4D454D5F4F5054");
    for (uint32_t *t=in; t<=out; t+=words) {
        t[8]=148;
        strcpy((char *)t+t[6],"main_ane");
        strcpy((char *)t+t[8],t==in ? "x" : "y@output");
        t[13]=t==in ? 32 : 128;
        t[20]=t[22]=t[24]=t[28]=t[32]=2*t[13];
    }
    segment[0]=25; segment[1]=152; segment[16]=1;
    uint32_t *section=segment+18;
    strcpy((char *)section,"__kern_0");
    strcpy((char *)section+16,"__KERN_0");
    section[10]=length; section[12]=headerSize;
    NSMutableData *blob=[NSMutableData dataWithLength:448+8192];
    uint64_t *records=blob.mutableBytes;
    records[0]=0x200000002ULL;
    records[8]=records[48]=0x1deadbeefULL;
    records[9]=256; records[10]=128;
    records[49]=8192; records[50]=448;
    uint16_t *packed=(uint16_t *)(segment+38), *bias=(uint16_t *)(records+16);
    uint16_t *matrix=(uint16_t *)(records+56);
    for (unsigned r=0; r<128; ++r) {
        unsigned lane=(r/8)*pitch+r%8;
        packed[lane]=bias[r]=0x3000+r;
        for (unsigned c=0; c<32; ++c)
            packed[lane+8*(c+1)]=matrix[32*r+c]=0x4000+32*r+c;
    }
    NSString *source=@"program(1.3)\n[buildInfo = dict<string, string>({})]\n{\n"
        @"    func main_ane<ios16>(tensor_buffer<fp16, shape=[1, 32], strides=[32, 1], interleave_factors=[1, 1]> x) {\n"
        @"            tensor<fp16, [1, 32]> x_4D454D5F4F5054 = tensor_buffer_to_tensor<ios17>(input = x)[milId = uint64(0)];\n"
        @"            tensor<fp16, [1, 128]> y_4D454D5F4F5054 = linear(bias = tensor<fp16, [128]>(BLOBFILE(path = "
        @"string(\"@model_path/weights1.bin\"), offset = uint64(64))), weight = tensor<fp16, [128, 32]>(BLOBFILE(path = "
        @"string(\"@model_path/weights1.bin\"), offset = uint64(384))), x = x_4D454D5F4F5054)[milId = uint64(1), name = string(\"y\")];\n"
        @"            tensor_buffer<fp16, shape=[1, 128], strides=[128, 1], interleave_factors=[1, 1]> y = "
        @"tensor_to_tensor_buffer<ios17>(input = y_4D454D5F4F5054, interleave_factors = tensor<uint8, [2]>([1, 1]), "
        @"strides = tensor<int64, [2]>([128, 1]))[milId = uint64(2)];\n        } -> (y);\n}";
    NSData *mil=[source dataUsingEncoding:NSASCIIStringEncoding];
    MuyuConvPlan plan;
    MuyuAneNames names;
    NSArray *params=MuyuNativeLinearData(hwx,mil,blob,&plan,&names);
    assert(params.count==2 && [params[1] isEqual:[blob subdataWithRange:NSMakeRange(128,256)]]);
    unsigned edits[]={0,7,8,263,264,287,288,16*pitch-1};
    for (unsigned i=0; i<sizeof(edits)/sizeof(*edits); ++i) {
        packed[edits[i]]^=1;
        assert(!MuyuNativeLinearData(hwx,mil,blob,&plan,&names));
        packed[edits[i]]^=1;
    }
    // A ten-class output has ten single-lane groups, a padded
    // 32-element FP16 row and 44 zero bytes after the bias record.
    {
        enum { stride=64, bytes=10*stride*2 };
        NSMutableData *asset=[[hwx subdataWithRange:NSMakeRange(0,headerSize)] mutableCopy];
        asset.length=headerSize+bytes;
        uint32_t *output=(uint32_t *)asset.mutableBytes+8+2*words;
        output[13]=10;
        output[20]=output[22]=output[24]=output[28]=output[32]=64;
        output[words+18+10]=bytes;
        uint16_t *dst=(uint16_t *)((uint8_t *)asset.mutableBytes+headerSize);
        NSMutableData *constants=[NSMutableData dataWithLength:256+10*32*2];
        uint64_t *record=constants.mutableBytes;
        record[0]=0x200000002ULL;
        record[8]=record[24]=0x1deadbeefULL;
        record[9]=20; record[10]=128;
        record[25]=640; record[26]=256;
        uint16_t *v=(uint16_t *)(record+16), *w=(uint16_t *)(record+32);
        for (unsigned r=0; r<10; ++r) {
            dst[stride*r]=v[r]=0x3000+r;
            for (unsigned c=0; c<32; ++c)
                dst[stride*r+c+1]=w[32*r+c]=0x4000+32*r+c;
        }
        NSString *shape=[source stringByReplacingOccurrencesOfString:@"uint64(384)" withString:@"uint64(192)"];
        shape=[shape stringByReplacingOccurrencesOfString:@"128" withString:@"10"];
        NSData *model=[[shape stringByReplacingOccurrencesOfString:@"[10, 1]" withString:@"[32, 1]"]
            dataUsingEncoding:NSASCIIStringEncoding];
        MuyuConvPlan result;
        assert(MuyuNativeLinearData(asset,model,constants,&result,&names).count==2);
        assert(result.output.width==10);
        assert(!MuyuNativeLinearData(asset,[shape dataUsingEncoding:NSASCIIStringEncoding],constants,&result,&names));
        dst[stride-1]=1;
        assert(!MuyuNativeLinearData(asset,model,constants,&result,&names));
        dst[stride-1]=0;
        v[10]=1;
        assert(!MuyuNativeLinearData(asset,model,constants,&result,&names));
    }
    // Build the packed section from output rows, independently of the
    // loader. Exercise short last banks and every supported aligned width.
    for (unsigned n=32; n<=1024; n+=32) @autoreleasepool {
        unsigned bank=n==1024 ? 32 : 16, lanes=n/16;
        unsigned payload=lanes*33, stride=(payload+31)&~31u, bytes=16*stride*2;
        NSMutableData *asset=[[hwx subdataWithRange:NSMakeRange(0,headerSize)] mutableCopy];
        asset.length=headerSize+bytes;
        uint32_t *output=(uint32_t *)asset.mutableBytes+8+2*words;
        output[13]=n;
        output[20]=output[22]=output[24]=output[28]=output[32]=2*n;
        output[words+18+10]=bytes;
        uint16_t *dst=(uint16_t *)((uint8_t *)asset.mutableBytes+headerSize);
        unsigned offset=128+2*n;
        NSMutableData *constants=[NSMutableData dataWithLength:offset+64+n*32*2];
        uint64_t *record=constants.mutableBytes, *matrixRecord=record+offset/8;
        record[0]=0x200000002ULL;
        record[8]=matrixRecord[0]=0x1deadbeefULL;
        record[9]=2*n; record[10]=128;
        matrixRecord[1]=n*32*2; matrixRecord[2]=offset+64;
        uint16_t *v=(uint16_t *)(record+16), *w=(uint16_t *)(matrixRecord+8);
        for (unsigned r=0; r<n; ++r) {
            unsigned block=r/(16*bank), within=r%(16*bank);
            unsigned step=MIN(bank,lanes-block*bank);
            unsigned pos=within/step*stride+block*bank*33+within%step;
            dst[pos]=v[r]=n==32 ? 0x3c00 : 0x3000+r;
            for (unsigned c=0; c<32; ++c)
                dst[pos+(c+1)*step]=w[32*r+c]=n==32 ? (c==(r+1)%32 ? 0x3c00 : 0) : 1+(32*r+c)%0x7bff;
        }
        NSString *shape=[source stringByReplacingOccurrencesOfString:@"128" withString:@(n).stringValue];
        NSData *model=[[shape stringByReplacingOccurrencesOfString:@"uint64(384)"
            withString:[NSString stringWithFormat:@"uint64(%u)",offset]] dataUsingEncoding:NSASCIIStringEncoding];
        MuyuConvPlan result;
        assert(MuyuNativeLinearData(asset,model,constants,&result,&names).count==2);
        assert(result.output.width==n);
        if (n==32) {
            // Two projections share the bias and matrix BLOBFILE records.
            // Each projection still has an independent packed kernel.
            NSMutableArray *lines=[[[[NSString alloc] initWithData:model encoding:NSASCIIStringEncoding]
                componentsSeparatedByString:@"\n"] mutableCopy];
            NSString *first=[lines[5] stringByReplacingOccurrencesOfString:@"y_4D454D5F4F5054" withString:@"hidden"];
            first=[first stringByReplacingOccurrencesOfString:@"string(\"y\")" withString:@"string(\"hidden\")"];
            NSString *second=[lines[5] stringByReplacingOccurrencesOfString:@"x = x_4D454D5F4F5054" withString:@"x = hidden"];
            lines[5]=[second stringByReplacingOccurrencesOfString:@"milId = uint64(1)" withString:@"milId = uint64(2)"];
            lines[6]=[lines[6] stringByReplacingOccurrencesOfString:@"milId = uint64(2)" withString:@"milId = uint64(3)"];
            [lines insertObject:first atIndex:5];
            NSString *text=[lines componentsJoinedByString:@"\n"];
            NSData *shared=[text dataUsingEncoding:NSASCIIStringEncoding];
            NSMutableData *twice=[asset mutableCopy];
            [twice appendData:[asset subdataWithRange:NSMakeRange(headerSize,bytes)]];
            ((uint32_t *)twice.mutableBytes)[8+3*words+18+10]=2*bytes;
            NSArray<NSData *> *bindings=MuyuNativeLinearData(twice,shared,constants,&result,&names);
            assert(bindings.count==4 && result.depth==2);
            for (unsigned t=0; t<2; ++t) {
                assert([bindings[t] isEqual:bindings[t+2]]);
                assert(bindings[t].bytes!=bindings[t+2].bytes);
            }
            [MuyuDensePair configureModule:@"/host/reference"];
            MuyuDensePair *pair=[[MuyuDensePair alloc] initWithRows:result.input.height
                widths:@[@(result.inputs),@(result.filters[0].outputs),@(result.filters[1].outputs)]
                reluMask:result.reluMask residuals:result.stages error:NULL];
            assert([pair setWeightData:bindings error:NULL]);
            _Float16 x[32];
            for (int i=0; i<32; ++i) x[i]=i-16;
            NSData *y=[pair evaluatePacked:[NSData dataWithBytes:x length:sizeof(x)] batch:NULL error:NULL];
            assert(y.length==sizeof(x));
            for (int i=0; i<32; ++i)
                assert(((const _Float16 *)y.bytes)[i]==x[(i+2)%32]+2);
            puts("ANE tied MIL matrix and bias executed with distinct bindings");
            for (NSString *bad in @[@"64",@"128",@"193",@"256",@"2304"]) {
                NSMutableArray *broken=[lines mutableCopy];
                broken[6]=[lines[6] stringByReplacingOccurrencesOfString:@"uint64(192)"
                    withString:[NSString stringWithFormat:@"uint64(%@)",bad]];
                NSData *invalid=[[broken componentsJoinedByString:@"\n"] dataUsingEncoding:NSASCIIStringEncoding];
                assert(!MuyuNativeLinearData(twice,invalid,constants,&result,&names));
            }
            record[0]++;
            assert(!MuyuNativeLinearData(twice,shared,constants,&result,&names));
            record[0]--;
            ((uint8_t *)twice.mutableBytes)[headerSize+bytes+8]^=1;
            assert(!MuyuNativeLinearData(twice,shared,constants,&result,&names));
        }
        unsigned stripe=MIN(lanes,bank)*33;
        unsigned changes[]={stripe-1,stripe,stripe+MIN(lanes,bank),payload-1,payload,stride-1,15*stride+payload-1};
        for (unsigned i=0; i<sizeof(changes)/sizeof(*changes); ++i) {
            dst[changes[i]]^=1;
            assert(!MuyuNativeLinearData(asset,model,constants,&result,&names));
            dst[changes[i]]^=1;
        }
    }
    // Same constants behind a pair of explicit casts. Both surface
    // descriptors must switch together and retain the expected row pitch.
    assert(!plan.fp32Surfaces);
    NSString *wide=@"program(1.3)\n[buildInfo = dict<string, string>({})]\n{\n"
        @"    func main_ane<ios16>(tensor_buffer<fp32, shape=[1, 32], strides=[32, 1], interleave_factors=[1, 1]> x) {\n"
        @"            tensor<fp32, [1, 32]> x_4D454D5F4F5054 = tensor_buffer_to_tensor<ios17>(input = x)[milId = uint64(0)];\n"
        @"            tensor<fp16, [1, 32]> x_to_fp16 = cast(dtype = string(\"fp16\"), x = x_4D454D5F4F5054)[milId = uint64(1), name = string(\"cast_1\")];\n"
        @"            tensor<fp16, [1, 128]> z = linear(bias = tensor<fp16, [128]>(BLOBFILE(path = "
        @"string(\"@model_path/weights1.bin\"), offset = uint64(64))), weight = tensor<fp16, [128, 32]>(BLOBFILE(path = "
        @"string(\"@model_path/weights1.bin\"), offset = uint64(384))), x = x_to_fp16)[milId = uint64(2), name = string(\"z\")];\n"
        @"            tensor<fp32, [1, 128]> y_4D454D5F4F5054 = cast(dtype = string(\"fp32\"), x = z)[milId = uint64(3), name = string(\"cast_0\")];\n"
        @"            tensor_buffer<fp32, shape=[1, 128], strides=[128, 1], interleave_factors=[1, 1]> y = "
        @"tensor_to_tensor_buffer<ios17>(input = y_4D454D5F4F5054, interleave_factors = tensor<uint8, [2]>([1, 1]), "
        @"strides = tensor<int64, [2]>([128, 1]))[milId = uint64(4)];\n        } -> (y);\n}";
    NSData *floatMil=[wide dataUsingEncoding:NSASCIIStringEncoding];
    for (uint32_t *t=in; t<=out; t+=words) {
        assert(!MuyuNativeLinearData(hwx,floatMil,blob,&plan,&names));
        t[9]=MuyuAneFP32;
        t[20]=t[22]=t[24]=t[28]=t[32]=4*t[13];
        t[26]=4;
    }
    assert([MuyuNativeLinearData(hwx,floatMil,blob,&plan,&names) isEqual:params] && plan.fp32Surfaces);
    assert(!MuyuNativeLinearData(hwx,mil,blob,&plan,&names));
    for (NSString *token in @[@"x = z)",@"cast_1",@"cast_0",@"uint64(3)",@"strides=[128, 1]"]) {
        NSString *bad=[wide stringByReplacingOccurrencesOfString:token withString:@"invalid"];
        assert(!MuyuNativeLinearData(hwx,[bad dataUsingEncoding:NSASCIIStringEncoding],blob,&plan,&names));
    }
    bias[0]=packed[0]=0x7c00;
    assert(!MuyuNativeLinearData(hwx,floatMil,blob,&plan,&names));
}

// A synthetic 8-channel 3x3 -> ReLU -> 1x1 graph. Construct the two
// weight records independently of the parser, including the second offset.
static void testNativeChain(void) {
    enum { headerSize=32+3*words*4+152, length=2*8*(72+8) };
    NSMutableData *hwx=[NSMutableData dataWithLength:headerSize+length];
    uint32_t *h=hwx.mutableBytes;
    uint32_t prefix[]={0xbeefface,0x80,9,2,4,headerSize-32};
    memcpy(h,prefix,sizeof(prefix));
    uint32_t *proc=h+8, *in=proc+words, *out=in+words, *segment=out+words;
    tensor(proc,0,0,"");
    proc[2]=4; proc[3]=546;
    tensor(in,1,8,"x");
    tensor(out,2,8,"y_4D454D5F4F5054");
    for (uint32_t *t=in; t<=out; t+=words) {
        t[8]=148;
        strcpy((char *)t+t[6],"main_ane");
        strcpy((char *)t+t[8],t==in ? "x" : "y@output");
        t[9]=MuyuAneFP32;
        t[12]=t[13]=t==in ? 4 : 2;
        t[20]=t[28]=t[32]=8*t[12]*64;
        t[22]=t[12]*64;
        t[26]=4;
    }
    segment[0]=25; segment[1]=152; segment[16]=1;
    uint32_t *section=segment+18;
    strcpy((char *)section,"__kern_0");
    strcpy((char *)section+16,"__KERN_0");
    section[10]=length; section[12]=headerSize;
    NSMutableData *blob=[NSMutableData dataWithLength:192+length];
    uint64_t *records=blob.mutableBytes;
    records[0]=0x200000002ULL;
    uint16_t *packed=(uint16_t *)(segment+38);
    for (unsigned layer=0; layer<2; ++layer) {
        unsigned cols=layer ? 8 : 72, pos=layer ? 1280 : 64;
        uint64_t *record=records+pos/8;
        record[0]=0x1deadbeefULL; record[1]=16*cols; record[2]=pos+64;
        uint16_t *matrix=(uint16_t *)(record+8);
        for (unsigned r=0; r<8; ++r)
            for (unsigned c=0; c<cols; ++c)
                packed[(r/4*cols+c)*4+r%4]=matrix[r*cols+c]=0x2000+layer*1024+r*cols+c;
        packed+=8*cols;
    }
    NSString *source=@"program(1.3)\n[buildInfo = dict<string, string>({})]\n{\n"
        @"    func main_ane<ios16>(tensor_buffer<fp32, shape=[1, 8, 4, 4], strides=[512, 64, 16, 1], interleave_factors=[1, 1, 1, 1]> x) {\n"
        @"            tensor<fp32, [1, 8, 4, 4]> a = tensor_buffer_to_tensor<ios17>(input = x)[milId = uint64(0)];\n"
        @"            tensor<fp16, [1, 8, 4, 4]> b = cast(dtype = string(\"fp16\"), x = a)[milId = uint64(1), name = string(\"cast_1\")];\n"
        @"            tensor<fp16, [1, 8, 2, 2]> c = conv(dilations = tensor<int32, [2]>([1, 1]), groups = int32(1), "
        @"pad = tensor<int32, [4]>([0, 0, 0, 0]), pad_type = string(\"valid\"), strides = tensor<int32, [2]>([1, 1]), "
        @"weight = tensor<fp16, [8, 8, 3, 3]>(BLOBFILE(path = string(\"@model_path/weights1.bin\"), offset = uint64(64))), x = b)[milId = uint64(2), name = string(\"c\")];\n"
        @"            tensor<fp16, [1, 8, 2, 2]> d = relu(x = c)[milId = uint64(3), name = string(\"d\")];\n"
        @"            tensor<fp16, [1, 8, 2, 2]> e = conv(dilations = tensor<int32, [2]>([1, 1]), groups = int32(1), "
        @"pad = tensor<int32, [4]>([0, 0, 0, 0]), pad_type = string(\"valid\"), strides = tensor<int32, [2]>([1, 1]), "
        @"weight = tensor<fp16, [8, 8, 1, 1]>(BLOBFILE(path = string(\"@model_path/weights1.bin\"), offset = uint64(1280))), x = d)[milId = uint64(4), name = string(\"e\")];\n"
        @"            tensor<fp32, [1, 8, 2, 2]> y_4D454D5F4F5054 = cast(dtype = string(\"fp32\"), x = e)[milId = uint64(5), name = string(\"cast_0\")];\n"
        @"            tensor_buffer<fp32, shape=[1, 8, 2, 2], strides=[256, 32, 16, 1], interleave_factors=[1, 1, 1, 1]> y = "
        @"tensor_to_tensor_buffer<ios17>(input = y_4D454D5F4F5054, interleave_factors = tensor<uint8, [4]>([1, 1, 1, 1]), "
        @"strides = tensor<int64, [4]>([256, 32, 16, 1]))[milId = uint64(6)];\n        } -> (y);\n}";
    MuyuConvPlan plan;
    MuyuAneNames names;
    NSData *mil=[source dataUsingEncoding:NSASCIIStringEncoding];
    NSArray *params=MuyuNativeConvData(hwx,mil,blob,&plan,&names);
    assert(params.count==4 && plan.depth==2 && plan.reluMask==1);
    assert(plan.stages[0].kernel==3 && plan.stages[1].kernel==1 && plan.output.width==2);
    assert([params[2] isEqual:[blob subdataWithRange:NSMakeRange(1344,128)]]);
    for (NSString *token in @[@"x = d)",@"1280",@"relu(",@"uint64(5)",@"[8, 8, 1, 1]",@"valid"]) {
        NSString *bad=[source stringByReplacingOccurrencesOfString:token withString:@"bad"];
        assert(!MuyuNativeConvData(hwx,[bad dataUsingEncoding:NSASCIIStringEncoding],blob,&plan,&names));
    }
    packed[-1]^=1;
    assert(!MuyuNativeConvData(hwx,mil,blob,&plan,&names));
}

static void checkNative(NSString *root, NSString *path) {
    NSData *header=[NSData dataWithContentsOfFile:path];
    NSString *asset=[@"/Library/Caches/com.apple.aned/" stringByAppendingString:
        [[path componentsSeparatedByString:@"/cache/"] lastObject]];
    char key[MuyuAneKeyBytes+1]={};
    assert(MuyuNativeSourceKey(header,asset.UTF8String,key));
    assert(!MuyuNativeSourceKey(header,[asset stringByAppendingString:@"x"].UTF8String,key));
    NSString *folder=[root stringByAppendingPathComponent:[NSString stringWithUTF8String:key]];
    if (![[NSFileManager defaultManager] fileExistsAtPath:[folder stringByAppendingPathComponent:@"model.mil"]])
        folder = [folder stringByAppendingPathComponent:@"ane_mil_model"];
    NSData *mil=[NSData dataWithContentsOfFile:[folder stringByAppendingPathComponent:@"model.mil"]];
    NSMutableData *blob=[NSMutableData dataWithContentsOfFile:[folder stringByAppendingPathComponent:@"weights1.bin"]];
    assert(mil && blob);
    MuyuConvPlan plan;
    MuyuAneNames names;
    NSString *source=[[NSString alloc] initWithData:mil encoding:NSASCIIStringEncoding];
    if ([source containsString:@" = linear("]) {
        assert(MuyuNativeLinearData(header,mil,blob,&plan,&names).count==6);
        BOOL inputSkip=[source containsString:@" = add(x = fc_1"];
        BOOL hiddenSkip=[source containsString:@" = add(x = activation_0"];
        BOOL gelu=[source containsString:@" = gelu("];
        assert(plan.depth==3 && plan.reluMask==(gelu ? 0u : inputSkip ? 1u : 3u) && plan.input.height==plan.output.height);
        assert(plan.stages[1].skip==(inputSkip ? 1u : hiddenSkip ? 2u : 0u));
        assert(plan.stages[1].skipRelu==(unsigned)inputSkip);
        if (gelu) {
            unsigned mode=[source containsString:@"SIGMOID_APPROXIMATION"] ? MUYU_GELU_SIGMOID :
                          [source containsString:@"TANH_APPROXIMATION"] ? MUYU_GELU_TANH : MUYU_GELU_EXACT;
            assert(plan.stages[0].gelu==mode && plan.stages[1].gelu==mode && !plan.stages[2].gelu);
            NSString *bad=[source stringByReplacingOccurrencesOfString:@"mode = string(" withString:@"unknown = string("];
            assert(!MuyuNativeLinearData(header,[bad dataUsingEncoding:NSASCIIStringEncoding],blob,&plan,&names));
            uint16_t prefix[]={mode==MUYU_GELU_SIGMOID ? 0xc500 : 0xc466,0x7c00,0,0x7c00};
            NSData *needle=[NSData dataWithBytes:prefix length:sizeof(prefix)];
            NSRange found=[header rangeOfData:needle options:NSDataSearchBackwards range:NSMakeRange(0,header.length)];
            assert(found.length && found.location+128<=header.length);
            for (unsigned i=0;i<=127;i+=127) {
                NSMutableData *wrong=[header mutableCopy];
                ((uint8_t *)wrong.mutableBytes)[found.location+i]^=1;
                assert(!MuyuNativeLinearData(wrong,mil,blob,&plan,&names));
            }
        }
        if (inputSkip || hiddenSkip) {
            NSString *edge=inputSkip ? @"y = image" : @"add(x = activation_0";
            for (NSString *replacement in inputSkip ? @[@"y = unknown", @"y = features"] :
                                                       @[@"add(x = fc_0", @"add(x = activation_1"]) {
                NSString *bad=[source stringByReplacingOccurrencesOfString:edge withString:replacement];
                assert(![bad isEqual:source]);
                assert(!MuyuNativeLinearData(header,[bad dataUsingEncoding:NSASCIIStringEncoding],blob,&plan,&names));
            }
            const uint32_t command[]={4,2248,4,554};
            NSData *marker=[NSData dataWithBytes:command length:sizeof(command)];
            NSRange found=[header rangeOfData:marker options:0 range:NSMakeRange(0,header.length)];
            if (found.length) {
                assert(!plan.fp32Surfaces && found.location+2248<=header.length);
                NSMutableData *bad=[header mutableCopy];
                ((uint8_t *)bad.mutableBytes)[found.location+2248-16]^=1;
                assert(!MuyuNativeLinearData(bad,mil,blob,&plan,&names));
            }
        }
        assert(plan.fp32Surfaces == [source containsString:@"tensor_buffer<fp32,"]);
        if ([source containsString:@" = softmax("]) {
            assert(!strcmp(plan.softmaxInput,plan.fp32Surfaces ? "features_cast_fp16" : "features"));
            const uint16_t magic[]={0xce40,0x4c00,0,0x7c00,0x3c00,0x3c16};
            NSData *needle=[NSData dataWithBytes:magic length:sizeof(magic)];
            NSRange table=[header rangeOfData:needle options:0 range:NSMakeRange(0,header.length)];
            assert(table.length && table.location+128<=header.length);
            NSMutableData *corrupt=[header mutableCopy];
            uint8_t *record=(uint8_t *)corrupt.mutableBytes+table.location;
            for (unsigned offset=0;offset<128;offset+=127) {
                record[offset]^=1;
                assert(!MuyuNativeLinearData(corrupt,mil,blob,&plan,&names));
                record[offset]^=1;
            }
            for (NSString *replacement in @[@"axis = int32(0), x = features",
                                              @"axis = int32(-1), x = activation_1"]) {
                NSString *bad=[source stringByReplacingOccurrencesOfString:@"axis = int32(-1), x = features"
                                                               withString:replacement];
                assert(![bad isEqual:source]);
                assert(!MuyuNativeLinearData(header,[bad dataUsingEncoding:NSASCIIStringEncoding],blob,&plan,&names));
            }
        } else assert(!plan.softmaxInput[0]);
        if (plan.fp32Surfaces) {
            for (NSString *token in @[@"cast_0",@"cast_1",@"image_to_fp16",@"fp32",@"uint64(7)"]) {
                assert([source containsString:token]);
                NSString *bad=[source stringByReplacingOccurrencesOfString:token withString:@"invalid"];
                assert(!MuyuNativeLinearData(header,[bad dataUsingEncoding:NSASCIIStringEncoding],blob,&plan,&names));
            }
        }
        assert(plan.input.width==plan.inputs && (plan.output.width==plan.inputs/2 ||
               ((plan.inputs==512 || plan.inputs==784) && [@[@256,@10,@16,@24,@32,@48,@64,@96,@128,@192,@384,@768] containsObject:@(plan.output.width)])));
        NSString *text=[[NSString alloc] initWithData:mil encoding:NSASCIIStringEncoding];
        for (NSString *token in @[@"fp16",@"linear(",gelu ? @"gelu(" : @"relu(",@"weights1.bin",@"strides = tensor<int64"]) {
            NSString *invalid=[text stringByReplacingOccurrencesOfString:token withString:@"x"];
            assert(!MuyuNativeLinearData(header,[invalid dataUsingEncoding:NSASCIIStringEncoding],blob,&plan,&names));
        }
        uint8_t *bytes=blob.mutableBytes;
        if (plan.inputs==784) {
            NSString *pitch=plan.fp32Surfaces ? @"strides=[784, 1]" : @"strides=[800, 1]";
            NSString *wrong=plan.fp32Surfaces ? @"strides=[800, 1]" : @"strides=[784, 1]";
            assert([text containsString:pitch]);
            NSString *bad=[text stringByReplacingOccurrencesOfString:pitch withString:wrong];
            assert(!MuyuNativeLinearData(header,[bad dataUsingEncoding:NSASCIIStringEncoding],blob,&plan,&names));
        }
        unsigned n=plan.output.width;
        if (n%32) {
            // The last matrix follows a padded bias. Neither the gap nor
            // either declaration of the output stride can be ignored.
            NSUInteger gapEnd=blob.length-2ull*n*512-64;
            assert(gapEnd>=64 && !(gapEnd%64));
            bytes[gapEnd-1]^=1;
            assert(!MuyuNativeLinearData(header,mil,blob,&plan,&names));
            bytes[gapEnd-1]^=1;
            unsigned align=plan.fp32Surfaces ? 16 : 32;
            unsigned pitch=(n+align-1)/align*align;
            for (NSString *prefix in @[@"strides=[", @"strides = tensor<int64, [2]>(["]) {
                NSString *field=[NSString stringWithFormat:@"%@%u, 1]",prefix,pitch];
                assert([text containsString:field]);
                NSString *bad=[text stringByReplacingOccurrencesOfString:field
                    withString:[NSString stringWithFormat:@"%@%u, 1]",prefix,pitch+1]];
                assert(!MuyuNativeLinearData(header,[bad dataUsingEncoding:NSASCIIStringEncoding],blob,&plan,&names));
            }
        }
        NSUInteger offsets[]={0,64,128,4096,blob.length/2,blob.length-1};
        for (unsigned i=0; i<sizeof(offsets)/sizeof(*offsets); ++i) {
            bytes[offsets[i]]^=1;
            assert(!MuyuNativeLinearData(header,mil,blob,&plan,&names));
            bytes[offsets[i]]^=1;
        }
        printf("ANE MIL 1.3 FP%d linear validated %s\n",plan.fp32Surfaces ? 32 : 16,key);
        return;
    }
    BOOL chain=[source containsString:@" = relu("];
    assert(MuyuNativeConvData(header,mil,blob,&plan,&names).count==(chain ? 4 : 2));
    if (chain) {
        assert(plan.depth==2 && plan.reluMask==1 && plan.inputs==32 && plan.filters[0].outputs==64);
        assert(plan.filters[1].outputs==32 && plan.output.width==plan.output.height);
        for (NSString *token in @[@"relu(",@"x = activation_cast_fp16",@"pad_type = string",@"milId = uint64(4)"]) {
            assert([source containsString:token]);
            NSString *invalid=[source stringByReplacingOccurrencesOfString:token withString:@"x"];
            assert(!MuyuNativeConvData(header,[invalid dataUsingEncoding:NSASCIIStringEncoding],blob,&plan,&names));
        }
    }
    assert(!MuyuReadTensorLayout(header,plan.inputs,plan.filters[0].outputs,plan.input,plan.output,
                                 @"image",@"result_4D454D5F4F5054",&names));
    NSString *text=[[NSString alloc] initWithData:mil encoding:NSASCIIStringEncoding];
    for (NSString *token in @[@"fp16",@"fp32",@"weights1.bin",@"groups = int32(1)",@"strides = tensor<int64"]) {
        NSString *invalid=[text stringByReplacingOccurrencesOfString:token withString:@"x"];
        assert(!MuyuNativeConvData(header,[invalid dataUsingEncoding:NSASCIIStringEncoding],blob,&plan,&names));
    }
    uint8_t *bytes=blob.mutableBytes;
    for (unsigned i=0;i<blob.length;i+=127) {
        bytes[i]^=1;
        assert(!MuyuNativeConvData(header,mil,blob,&plan,&names));
        bytes[i]^=1;
    }
    printf("ANE MIL 1.3 FP32 validated %s\n",key);
}

// Two compiler invocations can differ in the ANEC command length. All
// following symbols and relocations must move by exactly the same delta.
static NSMutableData *imageFixture(unsigned noteBytes) {
    NSMutableData *data = [NSMutableData dataWithLength:1024];
    uint32_t *h = data.mutableBytes;
    h[0] = 0xbeefface;
    h[1] = 128;
    h[2] = 9;
    h[3] = 2;
    h[4] = 3;
    h[5] = 152 + noteBytes + 24;
    uint32_t end = 32 + h[5];
    uint32_t *text = h + 8;
    text[0] = 25;
    text[1] = 152;
    memcpy(text+2, "__TEXT", 7);
    memcpy(text+18, "__text", 7);
    text[30] = 512;
    text[32] = end + 32;
    text[33] = 1;
    uint32_t *note = text + 38;
    note[0] = 8;
    note[1] = noteBytes;
    memcpy(note+2, "ANEC v1\n", 8);
    uint32_t *symbols = note + noteBytes/4;
    symbols[0] = 2;
    symbols[1] = 24;
    symbols[2] = end;
    symbols[3] = 1;
    symbols[4] = end+16;
    symbols[5] = 16;
    memset(symbols+6, 0xa5, 40);
    h[128] = 42;
    return data;
}

static void testSharedImage(void) {
    NSData *a = imageFixture(24);
    NSMutableData *b = imageFixture(64);
    uint8_t *bytes = b.mutableBytes;
    bytes[204] = 17;
    assert(MuyuSameImageProgram(a,b) && MuyuSameImageProgram(b,a));
    // Mutate every byte except the variable compiler command contents.
    for (unsigned i = 0; i < b.length; ++i) {
        if (i >= 200 && i < 248) continue;
        bytes[i] ^= 0x80;
        assert(!MuyuSameImageProgram(a,b));
        bytes[i] ^= 0x80;
    }
    for (unsigned i = 0; i < 512; ++i) {
        NSData *shortened = [b subdataWithRange:NSMakeRange(0,i)];
        assert(!MuyuSameImageProgram(shortened,shortened));
    }
    assert(!MuyuSameImageProgram(a, [b subdataWithRange:NSMakeRange(0,1023)]));
    puts("ANE shared image identity, relocation, padding and truncation checks passed");
}

static void checkRowProgram(NSString *directory, NSString *path) {
    NSDictionary *root=[NSDictionary dictionaryWithContentsOfURL:
        [NSURL fileURLWithPath:[directory stringByAppendingPathComponent:@"net.plist"]] error:NULL];
    NSDictionary *net=root[@"net"];
    NSData *header=[NSData dataWithContentsOfFile:path];
    NSMutableData *weights=[NSMutableData dataWithContentsOfFile:
        [directory stringByAppendingPathComponent:@"net.additional.weights"]];
    MuyuConvPlan plan;
    MuyuAneNames names;
    NSArray *data=MuyuRowProgram(net,header,weights,&plan,&names);
    assert(data.count==6 && plan.depth==3 && plan.reluMask==3);
    assert(plan.input.height==64 && plan.input.width==256 && plan.output.width==128);
    assert([data[1] isEqual:data[3]] && data[1]!=data[3]);
    for (NSNumber *index in @[@0,@1,@2,@3,@4]) {
        NSString *name=net[@"Units"][index.integerValue];
        NSMutableDictionary *bad=[net mutableCopy], *unit=[net[name] mutableCopy];
        unit[@"Params"]=@{};
        bad[name]=unit;
        assert(!MuyuRowProgram(bad,header,weights,&plan,&names));
    }
    for (NSNumber *pos in @[@0,@131072,@131584,@(weights.length-1)]) {
        uint8_t *byte=(uint8_t *)weights.mutableBytes+pos.unsignedIntegerValue;
        *byte^=1;
        assert(!MuyuRowProgram(net,header,weights,&plan,&names));
        *byte^=1;
    }
    puts("ANE transposed linear program and shared bias checks passed");
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc==4 && !strcmp(argv[1],"--row"))
            checkRowProgram(@(argv[2]),@(argv[3]));
        else for (int i=2;i<argc;++i)
            checkNative([NSString stringWithUTF8String:argv[1]],[NSString stringWithUTF8String:argv[i]]);
        NSString *base = @"/System/Library/PrivateFrameworks/Example.framework/Resources/";
        NSString *validPath = [base stringByAppendingString:@"model_v2.mlmodelc.bundle"];
        assert(MuyuImageSourceComponents([validPath dataUsingEncoding:NSASCIIStringEncoding]).count == 2);
        for (NSString *path in @[[validPath stringByAppendingString:@"\n"], [validPath stringByAppendingString:@"/extra"],
            [base stringByAppendingString:@"../model.mlmodelc.bundle"],
            [base stringByAppendingString:@".hidden.mlmodelc.bundle"],
            [validPath stringByReplacingOccurrencesOfString:@"/System" withString:@"/tmp"]])
            assert(!MuyuImageSourceComponents([path dataUsingEncoding:NSASCIIStringEncoding]));
        NSMutableData *nul = [[validPath dataUsingEncoding:NSASCIIStringEncoding] mutableCopy];
        [nul increaseLengthBy:1];
        assert(!MuyuImageSourceComponents(nul));
        testSharedImage();
        testNativeChain();
        testLinearBias();
        testLargeCache();
        testEspressoClone();
        testProgramSource();
        testPlaneCopies();
        testConvChain();
        testBranchWeights();
        testConvConstants();
        MuyuConvPlan h17 = {.inputs=2, .depth=1, .filters={{3,8,1,NO}}};
        uint16_t src17[144], dst17[144];
        for (unsigned i=0; i<144; ++i) {
            src17[i] = 0x3000+i;
            dst17[i/72*72+i%18*4+i/18%4] = src17[i];
        }
        NSData *raw = [NSData dataWithBytesNoCopy:src17 length:sizeof(src17) freeWhenDone:NO];
        NSData *packed = [NSData dataWithBytesNoCopy:dst17 length:sizeof(dst17) freeWhenDone:NO];
        assert(MuyuH17ConvData(packed,raw,&h17).count == 2);
        for (unsigned i=0; i<144; ++i) {
            dst17[i] ^= 1;
            assert(!MuyuH17ConvData(packed,raw,&h17));
            dst17[i] ^= 1;
        }
        h17.filters[0].bias = YES;
        assert(!MuyuH17ConvData(packed,raw,&h17));
        testStrideConstants();
        testStrideGroups();
        testGroupedProjection();
        uint32_t data[8 + commands * words] = {0xbeefface, 0x80, 0, 0, commands, commands * words * 4};
        uint32_t *in = data + 8 + words, *out = in + words;
        tensor(data + 8, 0, 0, "");
        tensor(in, 1, 128, "features");
        tensor(out, 2, 10, "logits");
        NSData *blob = [NSData dataWithBytesNoCopy:data length:sizeof(data) freeWhenDone:NO];
        MuyuAneNames names = {};
        MuyuAneSpatial vector = {1, 1};
        BOOL (^valid)(NSData *) = ^BOOL(NSData *bytes) {
            MuyuAneNames result = {};
            return MuyuReadTensorLayout(bytes, 128, 10, vector, vector, @"features", @"logits", &result);
        };
        assert(MuyuReadTensorLayout(blob, 128, 10, vector, vector, @"features", @"logits", &names));
        data[10] = 4;
        data[11] = 546;
        assert(!valid(blob));
        data[2] = 9;
        data[3] = 2;
        assert(valid(blob));
        in[9] = 6;
        assert(!valid(blob));
        in[9] = 5;
        data[2] = data[3] = data[11] = 0;
        data[10] = 1;
        assert(!strcmp(names.input, "features") && !strcmp(names.output, "logits@output"));
        assert(!MuyuReadTensorLayout(blob, 128, 10, vector, vector, @"pixels", @"logits", &names));
        for (NSUInteger n = 0; n < blob.length; ++n)
            assert(!valid([blob subdataWithRange:NSMakeRange(0, n)]));
        for (NSNumber *index in @[@1, @2, @5, @6, @8, @9, @11, @20, @22, @26, @30, @31, @32, @33]) {
            unsigned i = index.unsignedIntValue;
            uint32_t saved = out[i];
            out[i] = UINT32_MAX;
            assert(!valid(blob));
            out[i] = saved;
        }
        out[5] = 1;
        assert(!valid(blob));
        out[5] = 2;
        assert(valid(blob));
        memset((char *)out + out[31], 'a', words * 4 - out[31]);
        assert(!valid(blob));
        tensor(out, 2, 10, "logits");
        MuyuAneSpatial spatial = {4, 7};
        out[12] = 4;
        out[13] = 7;
        out[20] = out[28] = out[32] = 2560;
        out[22] = 256;
        assert(!valid(blob));
        assert(MuyuReadTensorLayout(blob, 128, 10, vector, spatial, @"features", @"logits", &names));
        out[22] = 64;
        assert(!MuyuReadTensorLayout(blob, 128, 10, vector, spatial, @"features", @"logits", &names));
        spatial.width = out[13] = 33;
        out[20] = out[28] = out[32] = 5120;
        out[22] = 512;
        assert(!MuyuReadTensorLayout(blob, 128, 10, vector, spatial, @"features", @"logits", &names));
        out[24] = 128;
        assert(MuyuReadTensorLayout(blob, 128, 10, vector, spatial, @"features", @"logits", &names));
        // Rank two is one channel of 64 rows, not 256 channel planes.
        [MuyuDensePair configureModule:@"/host/reference"];
        MuyuDensePair *matrix=[[MuyuDensePair alloc] initWithRows:64 widths:@[@256,@256,@256,@128]
                                                         reluMask:3 error:NULL];
        MuyuAneLoadedInfo reply={};
        tensor(in,1,1,"features");
        tensor(out,2,1,"logits");
        in[12]=out[12]=64;
        in[13]=256;
        out[13]=128;
        in[24]=512;
        out[24]=256;
        in[20]=in[22]=in[28]=in[32]=32768;
        out[20]=out[22]=out[28]=out[32]=16384;
        assert(MuyuBindEspressoLayout(matrix,blob,@"features",@"logits",&reply));
        assert(reply.model.inputChannels==1 && reply.model.outputChannels==1);
        for (unsigned i=0;i<2;++i) {
            uint32_t *record=i ? in : out;
            for (unsigned j=0;j<8;++j) {
                unsigned field=(unsigned[]){9,11,12,13,20,22,24,32}[j];
                record[field]++;
                assert(!MuyuBindEspressoLayout(matrix,blob,@"features",@"logits",&reply));
                record[field]--;
            }
        }
        puts("ANE rank-two Espresso FP16 binding and malformed surface rejection passed");
        checkLinear(64, 64);
        checkLinear(64, 10);
        checkLinear(64, 32);
        checkLinear(32, 16);
        checkLinear(31, 16);
        puts("ANE vector, spatial layout and ML Program constant checks passed");
    }
}
