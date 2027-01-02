// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuSequenceEncoder.h"
#include <math.h>

typedef _Float16 Half;

static BOOL valid(NSData *data, unsigned count) {
    if (data.length != 2ull * count || ((uintptr_t)data.bytes & 1)) return NO;
    const Half *x = data.bytes;
    for (unsigned i = 0; i < count; ++i)
        if (!isfinite((float)x[i])) return NO;
    return YES;
}

static NSData *project(NSData *x, NSArray<MuyuQuantizedTensor *> *pair, unsigned rows,
                       struct MuyuNpuBatch **batch, NSError **error) {
    unsigned n = pair[0].shape[0].unsignedIntValue, k = pair[0].shape[1].unsignedIntValue;
    if (!valid(x, rows * k)) return nil;
    // The 439-way classifier needs 14 complete 32-column HMX tiles.
    // Discard the extra lanes before normalization.
    unsigned padded = n == 439 ? 448 : n;
    NSData *weights = pair[0].values, *bias = pair[1].values;
    if (padded != n) {
        NSMutableData *matrix = [weights mutableCopy], *offset = [bias mutableCopy];
        matrix.length = 2 * padded * k;
        offset.length = 2 * padded;
        weights = matrix;
        bias = offset;
    }
    NSMutableData *result = [NSMutableData dataWithCapacity:2 * rows * n];
    for (unsigned i = 0; i < rows; i += 128) @autoreleasepool {
        unsigned count = MIN(128u, rows - i);
        MuyuDensePair *plan = [[MuyuDensePair alloc] initWithRows:count widths:@[@(k), @(padded)]
                                                        reluMask:0 error:error];
        if (![plan setWeightData:@[weights, bias] error:error]) return nil;
        NSData *tile = [x subdataWithRange:NSMakeRange(2 * i * k, 2 * count * k)];
        NSData *y = [plan evaluatePacked:tile batch:batch error:error];
        if (!valid(y, count * padded)) return nil;
        if (n == padded) [result appendData:y];
        else for (unsigned r=0; r<count; ++r)
            [result appendBytes:(const uint8_t *)y.bytes+2*r*padded length:2*n];
    }
    return result;
}

static NSData *add(NSData *a, NSData *b, unsigned rows) {
    if (a.length != rows * 256 || b.length < a.length) return nil;
    NSMutableData *out = [NSMutableData dataWithLength:a.length];
    Half *y = out.mutableBytes;
    const Half *x = a.bytes, *z = b.bytes;
    for (unsigned i = 0; i < rows * 128; ++i) y[i] = (float)x[i] + z[i];
    return out;
}

static NSData *normalize(NSData *input, NSArray<NSData *> *params, unsigned rows) {
    if (!valid(input, rows * 128)) return nil;
    NSMutableData *out = [NSMutableData dataWithLength:input.length];
    const Half *x = input.bytes, *beta = params[0].bytes, *gamma = params[1].bytes;
    Half *y = out.mutableBytes;
    for (unsigned r = 0; r < rows; ++r, x += 128, y += 128) {
        double mean = 0, variance = 0;
        for (unsigned i = 0; i < 128; ++i) mean += x[i];
        mean /= 128;
        for (unsigned i = 0; i < 128; ++i) variance += (x[i] - mean) * (x[i] - mean);
        double inv = 1 / sqrt(variance / 128 + 0x1.5p-17);
        for (unsigned i = 0; i < 128; ++i) y[i] = (x[i] - mean) * inv * gamma[i] + beta[i];
    }
    return out;
}

static Half clipped(double x) {
    return (Half)fmin(65504., fmax(-65504., x));
}

// Activations are time-major. Two value heads share one bank of 64 keys.
// Accumulate the 13-tap local correlation and global sum separately and
// round at each MIL operator boundary before the gated division.
static NSData *attention(NSData *keys, NSData *queries, NSData *values, NSData *filter, unsigned rows) {
    if (!keys || !queries || !values) return nil;
    const Half *k = keys.bytes, *q = queries.bytes, *v = values.bytes, *w = filter.bytes;
    NSMutableData *result = [NSMutableData dataWithLength:rows * 256];
    Half *y = result.mutableBytes;
    NSMutableData *scratch = [NSMutableData dataWithLength:rows * 3 * sizeof(Half)];
    Half *s = scratch.mutableBytes;
    for (unsigned c = 0; c < 64; ++c) {
        double sum[3] = {};
        for (unsigned t = 0; t < rows; ++t) {
            Half e = exp(fmin(10., fmax(-10., k[t * 64 + c])));
            s[3*t] = e;
            for (unsigned h = 0; h < 2; ++h)
                s[3*t+1+h] = clipped((double)e * v[t * 128 + h * 64 + c]);
            for (unsigned j = 0; j < 3; ++j) sum[j] += s[3*t+j];
        }
        for (unsigned t = 0; t < rows; ++t) {
            double dot[3] = {};
            for (unsigned i = 0; i < 13; ++i) {
                if (t + i < 6 || t + i >= rows + 6) continue;
                for (unsigned j = 0; j < 3; ++j)
                    dot[j] += (double)s[(t+i-6)*3+j] * w[c*13+i];
            }
            Half a[3];
            for (unsigned j = 0; j < 3; ++j) {
                double z = (double)(Half)sum[j] + (Half)dot[j];
                if (isnan(z)) return nil;
                a[j] = clipped(z);
            }
            for (unsigned h = 0; h < 2; ++h) {
                unsigned i = t * 128 + h * 64 + c;
                Half gate = 1 / (1 + exp(-(double)q[i]));
                Half num = (float)gate * a[1+h];
                y[i] = (double)num / (a[0] ? a[0] : 0x1.1p-20);
            }
        }
    }
    return result;
}

static NSData *gelu(NSData *input) {
    if (!input) return nil;
    NSMutableData *out = [input mutableCopy];
    Half *x = out.mutableBytes;
    for (NSUInteger i = 0; i < out.length / 2; ++i) {
        double a = x[i];
        x[i] = 0.5 * a * (1 + tanh(0.7978845608028654 * (a + 0.044715 * a * a * a)));
    }
    return out;
}

NSData *MuyuSequenceEncode(NSData *stem, NSData *positions, NSArray<NSArray<MuyuQuantizedTensor *> *> *matrices,
                           NSArray<MuyuQuantizedTensor *> *filters, NSArray<NSArray<NSData *> *> *norms,
                           struct MuyuNpuBatch **batch, NSError **error) {
    if (stem.length % 384 || stem.length < 32*384 || stem.length > 704*384 ||
        positions.length != 5000*256 || matrices.count != 26 || filters.count != 4 || norms.count != 8)
        return nil;
    unsigned rows = (unsigned)(stem.length / 384);
    if (rows % (rows > 256 ? 64 : 16) || !valid(positions, 5000 * 128)) return nil;
    for (NSArray<NSData *> *p in norms)
        if (p.count != 2 || !valid(p[0], 128) || !valid(p[1], 128)) return nil;
    for (MuyuQuantizedTensor *f in filters)
        if (![f.shape isEqual:@[@64,@1,@13]] || !valid(f.values, 64*13)) return nil;
    if (matrices.lastObject.count != 2 || !matrices.lastObject[0].shape.count) return nil;
    unsigned classes = matrices.lastObject[0].shape[0].unsignedIntValue;
    if (classes != 34 && classes != 439) return nil;
    for (unsigned i = 0; i < 26; ++i) {
        NSArray<MuyuQuantizedTensor *> *p = matrices[i];
        unsigned op = i && i < 25 ? (i-1)%6 : 6;
        unsigned n = i == 25 ? classes : op == 0 ? 64 : op == 4 ? 512 : 128;
        unsigned k = !i ? 192 : op == 5 ? 512 : 128;
        NSArray *shape = op < 4 ? @[@(n),@(k),@1] : @[@(n),@(k)];
        if (p.count != 2 || ![p[0].shape isEqual:shape] || ![p[1].shape isEqual:@[@(n)]] ||
            !valid(p[0].values, n*k) || !valid(p[1].values, n)) return nil;
    }
    NSData *x = add(project(stem, matrices[0], rows, batch, error), positions, rows);
    for (unsigned b = 0; b < 4; ++b) @autoreleasepool {
        unsigned i = 1 + b*6;
        NSData *z = normalize(x, norms[2*b], rows);
        NSData *k = project(z, matrices[i], rows, batch, error);
        if (!k) return nil;
        NSData *q = project(z, matrices[i+1], rows, batch, error);
        if (!q) return nil;
        NSData *v = project(z, matrices[i+2], rows, batch, error);
        NSData *a = attention(k, q, v, filters[b].values, rows);
        x = add(x, project(a, matrices[i+3], rows, batch, error), rows);
        z = normalize(x, norms[2*b+1], rows);
        z = gelu(project(z, matrices[i+4], rows, batch, error));
        x = add(x, project(z, matrices[i+5], rows, batch, error), rows);
        if (!x) return nil;
    }
    NSData *logits = project(x, matrices[25], rows, batch, error);
    if (!logits) return nil;
    NSMutableData *out = [logits mutableCopy];
    Half *p = out.mutableBytes;
    for (unsigned t = 0; t < rows; ++t, p += classes) {
        double max = p[0], sum = 0;
        for (unsigned i = 1; i < classes; ++i) max = fmax(max, p[i]);
        for (unsigned i = 0; i < classes; ++i) sum += exp(p[i] - max);
        for (unsigned i = 0; i < classes; ++i) p[i] = exp(p[i] - max) / sum;
    }
    return out;
}
