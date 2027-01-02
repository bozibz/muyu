// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuCJRecognizer.h"
#include <math.h>

typedef _Float16 Half;
enum { Hidden = 128, Gates = 4 * Hidden, Groups = 3916, Keep = 32, Labels = 21677 };

static NSData *convert(NSData *data) {
    const float *src = data.bytes;
    NSMutableData *out = [NSMutableData dataWithLength:data.length / 2];
    Half *dst = out.mutableBytes;
    for (NSUInteger i = 0; i < data.length / 4; ++i) dst[i] = src[i];
    return out;
}

static MuyuDensePair *linear(unsigned rows, unsigned k, unsigned n, NSData *w, NSData *b,
                             NSError **error) {
    MuyuDensePair *plan = [[MuyuDensePair alloc] initWithRows:rows widths:@[@(k), @(n)]
                                                    reluMask:0 error:error];
    plan.useImageBatch = YES;
    return [plan setWeightData:@[w,b] error:error] ? plan : nil;
}

static double sigmoid(double x) { return 1 / (1 + exp(-x)); }

// Project all frames once per direction. The cell state stays in double
// precision. Only the hidden state re-enters the binary16 matrix engine.
static NSData *bidirectional(NSData *x, unsigned rows, unsigned k, NSArray<NSData *> *records,
                             unsigned base, struct MuyuNpuBatch **batch, NSError **error) {
    NSMutableData *output = [NSMutableData dataWithLength:2 * rows * Hidden];
    Half *dst = output.mutableBytes;
    for (unsigned d = 0; d <= 2; d += 2) {
        MuyuDensePair *input = linear(rows,k,Gates,convert(records[base+4+d]),
                                       convert(records[base+8+d]),error);
        MuyuDensePair *step = linear(1,Hidden,Gates,convert(records[base+d]),
                                      [NSMutableData dataWithLength:2*Gates],error);
        __attribute__((objc_precise_lifetime)) NSData *projection = [input evaluatePacked:x batch:batch error:error];
        if (!projection || !step) return nil;
        NSMutableData *state = [NSMutableData dataWithLength:2*Hidden];
        Half *h = state.mutableBytes;
        double c[Hidden] = {};
        for (unsigned t = 0; t < rows; ++t) @autoreleasepool {
            unsigned row = d ? rows-1-t : t;
            __attribute__((objc_precise_lifetime)) NSData *recurrent = [step evaluatePacked:state batch:batch error:error];
            if (!recurrent) return nil;
            const Half *a = (const Half *)projection.bytes + row*Gates, *b = recurrent.bytes;
            for (unsigned j = 0; j < Hidden; ++j) {
                double gate[4];
                for (unsigned g = 0; g < 4; ++g) {
                    unsigned i = g*Hidden+j;
                    gate[g] = (double)a[i]+b[i];
                    if (!isfinite(gate[g])) return nil;
                }
                // Input, forget, output, candidate. Sum aligned directions.
                double next = sigmoid(gate[1])*c[j] + sigmoid(gate[0])*tanh(gate[3]);
                c[j] = fmax(-500, fmin(500,next));
                h[j] = sigmoid(gate[2])*tanh(c[j]);
                dst[row*Hidden+j] += h[j];
            }
        }
    }
    return output;
}

// Partition the output dimension at the dense engine limit. Padding
// occupies the final tile only and never participates in ranking.
static NSData *classify(NSData *x, unsigned rows, NSData *weights, NSData *bias,
                        struct MuyuNpuBatch **batch, NSError **error) {
    unsigned n = (unsigned)bias.length/2;
    if (!n || n > Labels || weights.length != 2*n*Hidden) return nil;
    NSMutableData *result = [NSMutableData dataWithLength:2*rows*n];
    Half *dst = result.mutableBytes;
    for (unsigned off = 0; off < n; off += 1024) @autoreleasepool {
        unsigned count = MIN(n-off,1024u), width = (count+31)&~31u;
        NSMutableData *w = [NSMutableData dataWithLength:2*width*Hidden];
        NSMutableData *b = [NSMutableData dataWithLength:2*width];
        memcpy(w.mutableBytes,(const Half *)weights.bytes+off*Hidden,2*count*Hidden);
        memcpy(b.mutableBytes,(const Half *)bias.bytes+off,2*count);
        MuyuDensePair *plan = linear(rows,Hidden,width,w,b,error);
        NSData *tile = [plan evaluatePacked:x batch:batch error:error];
        if (!tile) return nil;
        for (unsigned r = 0; r < rows; ++r)
            memcpy(dst+r*n+off,(const Half *)tile.bytes+r*width,2*count);
    }
    return result;
}

static BOOL rankScores(const Half *scores, unsigned n, unsigned keep, const uint32_t *labels,
                       uint32_t *indices, float *values) {
    if (n < keep) return NO;
    for (unsigned i = 0; i < n; ++i) {
        float v = scores[i];
        if (!isfinite(v)) return NO;
        uint32_t label = labels ? labels[i] : i;
        unsigned pos = MIN(i,keep);
        while (pos && (values[pos-1] < v || (values[pos-1] == v && indices[pos-1] > label))) {
            if (pos < keep) {
                values[pos] = values[pos-1];
                indices[pos] = indices[pos-1];
            }
            --pos;
        }
        if (pos < keep) {
            values[pos] = v;
            indices[pos] = label;
        }
    }
    return YES;
}

// The reviewed table stores each group's matrix, bias and scatter indices
// consecutively in lexical name order. Resolve the numeric IDs from the net.
NSData *MuyuCJRecognize(NSData *net, NSData *blob, NSData *input,
                        struct MuyuNpuBatch **batch, NSError **error) {
    if (!input.length || input.length % 6400 || input.length > 64000) return nil;
    NSArray *layers = MuyuDecodeCJStem(net,blob);
    if (!layers) return nil;
    NSDictionary *graph = [NSJSONSerialization JSONObjectWithData:net options:0 error:error];
    NSDictionary *tree = [graph[@"layers"] lastObject][@"weights"];
    unsigned groupID[Groups] = {};
    for (NSString *key in tree) {
        if (![key hasSuffix:@"/W"]) continue;
        unsigned g = (unsigned)key.integerValue;
        if (g >= Groups || groupID[g]) return nil;
        groupID[g] = [tree[key] unsignedIntValue];
    }
    const uint8_t *bytes = blob.bytes;
    uint64_t count;
    memcpy(&count,bytes,8);
    if (count != 23592) return nil;
    NSMutableArray<NSData *> *records = [NSMutableArray arrayWithCapacity:count];
    size_t pos = 8+16*count;
    for (unsigned i = 0; i < count; ++i) {
        uint64_t h[2];
        memcpy(h,bytes+8+16*i,16);
        if (h[0] != i || h[1] > blob.length-pos) return nil;
        [records addObject:[blob subdataWithRange:NSMakeRange(pos,h[1])]];
        pos += h[1];
    }
    if (pos != blob.length) return nil;
    unsigned rows = (unsigned)input.length/256;
    NSData *stem = MuyuCJStem(input,4*rows,layers,batch,error);
    if (!stem) return nil;
    NSData *first = bidirectional(stem,rows,192,records,65,batch,error);
    if (!first) return nil;
    NSData *x = bidirectional(first,rows,Hidden,records,77,batch,error);
    if (!x) return nil;
    NSMutableData *weights = [NSMutableData dataWithLength:2*Groups*Hidden];
    Half *w = weights.mutableBytes;
    const uint8_t *codes = records[91].bytes;
    const float *zero = records[93].bytes, *scale = records[95].bytes;
    for (unsigned i = 0; i < Groups; ++i) {
        if (!groupID[i] || groupID[i]+4 >= count || zero[i] != -128*scale[i]) return nil;
        for (unsigned j = i*Hidden; j < (i+1)*Hidden; ++j)
            w[j] = (codes[j]-128)*scale[i];
    }
    NSData *coarse = classify(x,rows,weights,convert(records[89]),batch,error);
    if (!coarse) return nil;
    NSMutableData *out = [NSMutableData dataWithLength:rows*sizeof(MuyuCJRow)];
    MuyuCJRow *result = out.mutableBytes;
    for (unsigned t = 0; t < rows; ++t) @autoreleasepool {
        uint32_t ids[Keep];
        float values[Keep];
        if (!rankScores((const Half *)coarse.bytes+t*Groups,Groups,Keep,NULL,ids,values)) return nil;
        NSMutableData *matrix = [NSMutableData data], *bias = [NSMutableData data], *labels = [NSMutableData data];
        for (unsigned i = 0; i < Keep; ++i) {
            unsigned idx = groupID[ids[i]];
            [matrix appendData:convert(records[idx])];
            [bias appendData:convert(records[idx+2])];
            [labels appendData:records[idx+4]];
        }
        NSData *sample = [x subdataWithRange:NSMakeRange(2*t*Hidden,2*Hidden)];
        NSData *fine = classify(sample,1,matrix,bias,batch,error);
        if (!fine || labels.length != 2*fine.length ||
            !rankScores(fine.bytes,(unsigned)fine.length/2,MuyuCJTop,labels.bytes,
                        result[t].label,result[t].score)) return nil;
    }
    return out;
}

NSString *MuyuCJText(NSData *ranked, NSData *codemap) {
    if (!ranked.length || ranked.length % sizeof(MuyuCJRow) ||
        ranked.length > 250*sizeof(MuyuCJRow) ||
        !MuyuSequenceAssetMatches(codemap,"5a36ccf00974be35d8c59c8b2bafa94479205ca2bee2a85c0e3825afb9d264bf"))
        return nil;
    NSString *map = [[NSString alloc] initWithData:codemap encoding:NSASCIIStringEncoding];
    NSArray<NSString *> *codes = [map componentsSeparatedByString:@"\n"];
    if (codes.count != Labels+1) return nil;
    NSMutableData *text = [NSMutableData data];
    uint32_t previous = UINT32_MAX;
    for (size_t offset = 0; offset < ranked.length; offset += sizeof(MuyuCJRow)) {
        uint32_t label;
        memcpy(&label,(const uint8_t *)ranked.bytes+offset,sizeof(label));
        if (label >= Labels) return nil;
        uint32_t scalar = (uint32_t)codes[label].integerValue;
        if (label != previous && scalar != 0xfffe)
            [text appendBytes:&scalar length:sizeof(scalar)];
        previous = label;
    }
    return [[NSString alloc] initWithData:text encoding:NSUTF32LittleEndianStringEncoding];
}
