// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuSequenceStem.h"

static NSData *pool(NSData *x, unsigned h, unsigned w, unsigned c, unsigned stage, unsigned *width) {
    // Horizontal windows are 2/2, 2/2, padded 2/1, valid 2/1 and 1/1.
    unsigned stride = stage < 2 ? 2 : 1, pad = stage == 2, kernel = stage == 4 ? 1 : 2;
    unsigned cols = (w + 2 * pad - kernel) / stride + 1;
    if (!x || x.length != 2ull * h * w * c || h % 2) return nil;
    NSMutableData *out = [NSMutableData dataWithLength:(size_t)h * cols * c];
    const _Float16 *src = x.bytes;
    _Float16 *dst = out.mutableBytes;
    for (unsigned y = 0; y < h; y += 2)
        for (unsigned j = 0; j < cols; ++j) {
            unsigned first = j * stride < pad ? 0 : j * stride - pad;
            unsigned end = MIN(w, j * stride + kernel - pad);
            for (unsigned k = 0; k < c; ++k) {
                _Float16 m = src[(y * w + first) * c + k];
                for (unsigned i = first; i < end; ++i) {
                    unsigned idx = (y * w + i) * c + k;
                    if (src[idx] > m) m = src[idx];
                    if (src[idx + w * c] > m) m = src[idx + w * c];
                }
                *dst++ = m;
            }
        }
    *width = cols;
    return out;
}

// After four vertical pools only two rows remain. Gather 2x2 patches
// directly in OIHW order, padding the bottom and right edges only.
// Both rows share one projection, including when a tile crosses the row end.
static NSData *lastProjection(NSData *input, unsigned width, NSData *matrix, NSData *bias,
                              struct MuyuNpuBatch **batch, NSError **error) {
    enum { channels = 192, depth = 4*channels };
    if (!width || width > 750 || input.length != 4*width*channels ||
        matrix.length != 2*channels*depth || bias.length != 2*channels) return nil;
    NSMutableData *result = [NSMutableData dataWithCapacity:input.length];
    const uint16_t *src = input.bytes;
    for (unsigned start=0; start<2*width; start+=256) @autoreleasepool {
        unsigned count = MIN(256u,2*width-start);
        NSMutableData *patches = [NSMutableData dataWithLength:2*count*depth];
        uint16_t *dst = patches.mutableBytes;
        for (unsigned j=0; j<count; ++j) {
            unsigned i = start+j;
            BOOL right = (i+1)%width != 0, below = i<width;
            const uint16_t *row = src + i*channels;
            for (unsigned c=0; c<channels; ++c) {
                dst[0] = row[c];
                if (right) dst[1] = row[channels+c];
                if (below) {
                    dst[2] = row[width*channels+c];
                    if (right) dst[3] = row[(width+1)*channels+c];
                }
                dst += 4;
            }
        }
        MuyuDensePair *plan = [[MuyuDensePair alloc] initWithRows:count widths:@[@(depth),@(channels)]
                                                        reluMask:1 error:error];
        if (![plan setWeightData:@[matrix,bias] error:error]) return nil;
        NSData *tile = [plan evaluatePacked:patches batch:batch error:error];
        if (tile.length != 2*count*channels) return nil;
        [result appendData:tile];
    }
    return result;
}

static NSData *stem(NSData *input, unsigned width, NSArray<MuyuQuantizedTensor *> *layers,
                         struct MuyuNpuBatch **batch, NSError **error) {
    if (input.length != 64ull * width || layers.count != 22) return nil;
    static const unsigned depth[] = {2, 2, 3, 3, 1}, channels[] = {24, 48, 96, 192, 192};
    NSData *x = input;
    unsigned h = 32, w = width, c = 1, i = 0;
    for (unsigned stage = 0; stage < 5; ++stage) {
        for (unsigned j = 0; j < depth[stage]; ++j) {
            MuyuQuantizedTensor *weight = layers[i++], *bias = layers[i++];
            unsigned k = stage == 4 ? 2 : 3;
            if (![weight.shape isEqual:@[@(channels[stage]), @(c), @(k), @(k)]] ||
                ![bias.shape isEqual:@[@(channels[stage])]]) return nil;
            c = channels[stage];
        }
    }
    i = 0;
    for (unsigned stage = 0; stage < 5; ++stage) {
        for (unsigned j = 0; j < depth[stage]; ++j) @autoreleasepool {
            MuyuQuantizedTensor *weight = layers[i++], *bias = layers[i++];
            x = stage == 4 ? lastProjection(x,w,weight.values,bias.values,batch,error) :
                MuyuTiledConv(x, h, w, weight, bias, 1, 1, 1, YES, batch, error);
            if (!x) return nil;
        }
        x = pool(x, h, w, channels[stage], stage, &w);
        if (!x) return nil;
        h /= 2;
    }
    return w == width / 4 && x.length == 2ull * w * 192 ? x : nil;
}

NSData *MuyuSequenceStem(NSData *input, unsigned width, NSArray<MuyuQuantizedTensor *> *layers,
                         struct MuyuNpuBatch **batch, NSError **error) {
    if (width < 128 || width > 2816 || width % (width > 1024 ? 256 : 64)) return nil;
    return stem(input,width,layers,batch,error);
}

NSData *MuyuCJStem(NSData *input, unsigned width, NSArray<MuyuQuantizedTensor *> *layers,
                   struct MuyuNpuBatch **batch, NSError **error) {
    // The two stride-two pools discard incomplete windows.
    if (width != 9 && (width < 100 || width > 3000 || width % 50)) return nil;
    return stem(input,width,layers,batch,error);
}
