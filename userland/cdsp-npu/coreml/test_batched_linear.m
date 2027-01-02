// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuDensePair.h"
#include <assert.h>
#include "muyu_npu_graph.h"

extern unsigned host_mapped_graphs, host_inline_sessions, host_mapped_rpcs;

int main(void) {
    @autoreleasepool {
        [MuyuDensePair configureModule:@"/host/reference"];
        NSArray *dims = @[@512, @512, @512, @256];
        for (NSNumber *bad in @[@0, @257])
            assert(![[MuyuDensePair alloc] initWithRows:bad.unsignedIntValue widths:dims reluMask:3 error:NULL]);
        NSArray *odd = @[@512, @511];
        assert(![[MuyuDensePair alloc] initWithRows:64 widths:odd reluMask:0 error:NULL]);
        MuyuSpatialStage stages[3] = {{.kernel=1}, {.kernel=1}, {.kernel=1}};
        assert(![[MuyuDensePair alloc] initWithHeight:256 width:1 stages:stages widths:dims reluMask:3 error:NULL]);
        MuyuDensePair *pair = [[MuyuDensePair alloc] initWithRows:256 widths:dims reluMask:3 error:NULL];
        assert(pair.rowVector && pair.inputHeight == 256 && pair.outputHeight == 256);
        NSMutableData *identity = [NSMutableData dataWithLength:512*512*2];
        for (unsigned i=0; i<512; ++i)
            ((_Float16 *)identity.mutableBytes)[i*513] = 1;
        NSData *projection = [identity subdataWithRange:NSMakeRange(0,256*512*2)];
        NSData *zero = [NSMutableData dataWithLength:1024];
        NSArray *params = @[identity, zero, [identity mutableCopy], [zero mutableCopy], projection, [NSMutableData dataWithLength:512]];
        assert([pair setWeightData:params error:NULL]);
        NSMutableData *input = [NSMutableData dataWithLength:256*512*2];
        for (int i=0; i<256*512; ++i)
            ((_Float16 *)input.mutableBytes)[i] = i%13-6;
        NSError *error = nil;
        NSData *output = [pair evaluatePacked:input batch:NULL error:&error];
        if (!output) NSLog(@"%@",error);
        assert(output.length == 256*256*2);
        for (int r=0; r<256; ++r)
            for (int c=0; c<256; ++c)
                assert(((const _Float16 *)output.bytes)[r*256+c] == MAX(0,(r*512+c)%13-6));
        assert(host_mapped_graphs == 0);
        struct MuyuNpuBatch *batch = NULL;
        NSData *mapped = [pair evaluatePacked:input batch:&batch error:&error];
        assert(host_mapped_graphs == 1 && [output isEqualToData:mapped]);
        MuyuDensePair *vector = [[MuyuDensePair alloc] initWithRows:1 widths:dims reluMask:3 error:NULL];
        assert([vector setWeightData:params error:NULL]);
        NSData *first = [input subdataWithRange:NSMakeRange(0,512*2)];
        NSData *expected = [output subdataWithRange:NSMakeRange(0,256*2)];
        assert([[vector evaluatePacked:first batch:&batch error:&error] isEqualToData:expected]);
        assert(host_mapped_graphs == 1 && host_inline_sessions == 1);
        vector.useImageBatch = YES;
        assert([[vector evaluatePacked:first batch:&batch error:&error] isEqualToData:expected]);
        assert(host_mapped_graphs == 2 && host_inline_sessions == 1);
        puts("host transport selection for resident matrix, single vector and image tile passed");
        // The transport crossover is independent of the DMA bank capacity.
        NSArray *channels = @[@128, @32];
        NSMutableData *filter = [NSMutableData dataWithLength:2*128*32];
        for (unsigned i=0; i<32; ++i) ((_Float16 *)filter.mutableBytes)[129*i]=1;
        NSArray *weights = @[filter, [NSMutableData dataWithLength:64]];
        for (unsigned w=31; w<=32; ++w) {
            MuyuDensePair *conv = [[MuyuDensePair alloc] initWithHeight:64 width:w stages:stages
                                                    widths:channels reluMask:0 error:NULL];
            assert([conv setWeightData:weights error:NULL]);
            NSMutableData *x = [NSMutableData dataWithLength:2*64*w*128];
            for (unsigned j=0; j<64*w*128; ++j)
                ((_Float16 *)x.mutableBytes)[j]=(int)(j%17)-8;
            NSData *result = [conv evaluatePacked:x batch:&batch error:&error];
            assert(result.length==2*64*w*32);
            for (unsigned j=0; j<64*w; ++j)
                assert(!memcmp((const uint8_t *)result.bytes+64*j,(const uint8_t *)x.bytes+256*j,64));
            assert(host_inline_sessions==2 && host_mapped_graphs==(w==31 ? 2 : 3));
        }
        puts("host spatial transport selection at 124 and 128 tiles passed");
        // Each stage is below the crossover. Only the 64 + 64 case
        // should use the mapped session, retaining the same HWC order.
        for (unsigned n=224; n<=256; n+=32) @autoreleasepool {
            MuyuDensePair *chain = [[MuyuDensePair alloc] initWithHeight:8 width:8 stages:stages
                                                            widths:@[@256,@256,@(n)] reluMask:0 error:&error];
            NSMutableData *eye = [NSMutableData dataWithLength:2*256*256];
            for (unsigned i=0; i<256; ++i) ((_Float16 *)eye.mutableBytes)[257*i]=1;
            NSArray *coeff = @[eye,[NSMutableData dataWithLength:512],
                              [eye subdataWithRange:NSMakeRange(0,2*n*256)],
                              [NSMutableData dataWithLength:2*n]];
            assert([chain setWeightData:coeff error:&error]);
            NSData *x = [input subdataWithRange:NSMakeRange(0,64*256*2)];
            unsigned inlineBefore=host_inline_sessions, mappedBefore=host_mapped_graphs;
            unsigned rpcBefore=host_mapped_rpcs;
            NSData *y = [chain evaluatePacked:x batch:&batch error:&error];
            assert(y.length==64*n*2 && host_inline_sessions-inlineBefore==(n==224) &&
                   host_mapped_graphs-mappedBefore==(n==256));
            assert(host_mapped_rpcs-rpcBefore==(n==256 ? 2u : 0u));
            for (unsigned i=0; i<64; ++i)
                assert(!memcmp((const char *)x.bytes+512*i,(const char *)y.bytes+2*n*i,2*n));
        }
        puts("host cumulative 120/128-tile transport and per-layer output order passed");
        // Select the last 32 columns after expanding the first 32
        // cyclically. This reads the tail of every aligned hidden width.
        for (unsigned n=32; n<=1024; n+=32) @autoreleasepool {
            MuyuDensePair *wide = [[MuyuDensePair alloc] initWithRows:3 widths:@[@32,@(n),@32]
                                                            reluMask:0 error:NULL];
            NSMutableData *up = [NSMutableData dataWithLength:2*32*n];
            NSMutableData *down = [NSMutableData dataWithLength:2*32*n];
            for (unsigned c=0; c<n; ++c)
                ((_Float16 *)up.mutableBytes)[32*c+c%32]=1;
            for (unsigned c=0; c<32; ++c)
                ((_Float16 *)down.mutableBytes)[n*c+n-32+c]=1;
            assert(([wide setWeightData:@[up, [NSMutableData dataWithLength:2*n], down,
                [NSMutableData dataWithLength:64]] error:NULL]));
            NSData *sample = [input subdataWithRange:NSMakeRange(0,3*32*2)];
            assert([[wide evaluatePacked:sample batch:NULL error:&error] isEqualToData:sample]);
        }
        puts("host aligned hidden widths 32 through 1024 passed");
        NSArray *internal = @[@512, @10, @32];
        assert(![[MuyuDensePair alloc] initWithRows:32 widths:internal reluMask:0 error:NULL]);
        for (unsigned n=1; n<=64; ++n) {
            MuyuDensePair *head = [[MuyuDensePair alloc] initWithRows:3 widths:@[@512,@(n)]
                                                            reluMask:0 error:NULL];
            NSArray *params = @[[identity subdataWithRange:NSMakeRange(0,2*n*512)],
                                [NSMutableData dataWithLength:2*n]];
            assert([head setWeightData:params error:NULL]);
            NSData *sample = [input subdataWithRange:NSMakeRange(0,3*512*2)];
            NSData *scores = [head evaluatePacked:sample batch:NULL error:&error];
            assert(scores.length == 3*n*2);
            for (unsigned r=0; r<3; ++r)
                assert(!memcmp((const uint8_t *)scores.bytes+2*r*n,
                               (const uint8_t *)sample.bytes+2*r*512, 2*n));
        }
        MuyuSpatialStage residual[3] = {};
        NSMutableArray *shifted=[params mutableCopy];
        NSMutableData *bias=[zero mutableCopy];
        for (int j=0;j<512;++j) ((_Float16 *)bias.mutableBytes)[j]=-3;
        shifted[3]=bias;
        for (unsigned mode=0; mode<2; ++mode) {
            residual[1].skip=mode ? 2 : 1;
            residual[1].skipRelu=!mode;
            MuyuDensePair *sum=[[MuyuDensePair alloc] initWithRows:3 widths:dims reluMask:mode ? 3 : 1
                                                       residuals:residual error:NULL];
            assert([sum setWeightData:shifted error:NULL]);
            NSData *sample=[input subdataWithRange:NSMakeRange(0,3*512*2)];
            NSData *result=[sum evaluatePacked:sample batch:&batch error:&error];
            assert(result.length==3*256*2);
            for (int r=0;r<3;++r)
                for (int c=0;c<256;++c) {
                    int x=(r*512+c)%13-6, hidden=MAX(0,x);
                    int expected=mode ? hidden+MAX(0,hidden-3) : MAX(0,hidden-3+x);
                    assert(((const _Float16 *)result.bytes)[r*256+c]==expected);
                }
        }
        for (unsigned i=0;i<3;++i) {
            MuyuSpatialStage bad[3]={};
            if (i==0) bad[0].skip=2;
            if (i==1) bad[2].skip=1;
            if (i==2) bad[1].skipRelu=1;
            assert(![[MuyuDensePair alloc] initWithRows:3 widths:dims reluMask:1 residuals:bad error:NULL]);
        }
        puts("host row residual sources, shape limits and ReLU order passed");
        // A signed identity projection distinguishes GELU from ReLU.
        MuyuSpatialStage activation={.gelu=MUYU_GELU_EXACT};
        NSArray *shape=@[@512,@512];
        MuyuDensePair *gaussian=[[MuyuDensePair alloc] initWithRows:1 widths:shape reluMask:0
                                                          residuals:&activation error:NULL];
        assert(([gaussian setWeightData:@[identity,zero] error:NULL]));
        NSData *result=[gaussian evaluatePacked:first batch:&batch error:&error];
        assert(result.length==1024 && ((const uint16_t *)result.bytes)[5]==0xb114);
        assert(![[MuyuDensePair alloc] initWithRows:1 widths:shape reluMask:1 residuals:&activation error:NULL]);
        activation.gelu=UINT_MAX;
        assert(![[MuyuDensePair alloc] initWithRows:1 widths:shape reluMask:0 residuals:&activation error:NULL]);
        puts("host GELU projection and activation validation passed");
        puts("host packed FP16 linear 256x512 -> 512 -> 512 -> 256 passed");
    }
}
