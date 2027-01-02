// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuImageSurfaces.h"

static BOOL matches(IOSurface *s, NSInteger width, NSInteger height, NSInteger element, NSInteger row) {
    return s && s.surfaceID && !s.planeCount && s.width == width && s.height == height &&
           s.bytesPerElement == element && s.bytesPerRow == row && s.allocationSize >= row * height;
}

BOOL MuyuEvaluateImageSurfaces(MuyuImageGraph *graph, NSData *metadata, IOSurface *input,
                               NSArray<IOSurface *> *outputs, struct MuyuNpuBatch **batch, NSError **error, BOOL (^beginWrite)(void)) {
    enum { Limit = 16 };
    outputs = [outputs copy];
    NSUInteger count = outputs.count;
    size_t row = 4ull * graph.width;
    if (!count || count > Limit || count != graph.outputs.count || ![graph matchesHWXLayout:metadata] ||
        !matches(input, graph.width, graph.height, 4, row) || input.pixelFormat != 'BGRA')
        return NO;
    size_t strides[Limit], lengths[Limit];
    size_t total = 0;
    for (NSUInteger i = 0; i < count; ++i) {
        IOSurface *s = outputs[i];
        NSArray *dims = graph.outputShapes[i];
        size_t h = [dims[0] unsignedIntValue], w = [dims[1] unsignedIntValue], c = [dims[2] unsignedIntValue];
        strides[i] = (2 * w + 63) & ~(size_t)63;
        lengths[i] = strides[i] * h * c;
        // E5RT exposes the same padded CHW bytes as a one-row L008 view.
        // Its backing allocation can be larger than the logical output.
        BOOL flat = s.pixelFormat == 'L008' && matches(s, lengths[i], 1, 1, lengths[i]);
        if ((total += lengths[i]) > 64 * 1024 * 1024 || !(flat || matches(s, w, h * c, 2, strides[i])) ||
            s.surfaceID == input.surfaceID)
            return NO;
        for (NSUInteger j = 0; j < i; ++j)
            if (outputs[j].surfaceID == s.surfaceID)
                return NO;
    }

    if ([input lockWithOptions:kIOSurfaceLockReadOnly seed:NULL])
        return NO;
    const void *base = input.baseAddress;
    NSData *image = base ? [NSData dataWithBytes:base length:row * graph.height] : nil;
    if ([input unlockWithOptions:kIOSurfaceLockReadOnly seed:NULL] || !image)
        return NO;
    uint64_t before = MuyuDensePair.hmxCalls;
    NSArray<NSData *> *values = [graph evaluateBGRA:image batch:batch error:error];
    if (values.count != count || MuyuDensePair.hmxCalls <= before)
        return NO;

    // Materialize every padded CHW plane before touching any destination.
    NSMutableArray<NSData *> *staged = [NSMutableArray arrayWithCapacity:count];
    for (NSUInteger i = 0; i < count; ++i) {
        NSArray *dims = graph.outputShapes[i];
        size_t h = [dims[0] unsignedIntValue], w = [dims[1] unsignedIntValue], c = [dims[2] unsignedIntValue];
        if (values[i].length != 2 * h * w * c)
            return NO;
        NSMutableData *plane = [NSMutableData dataWithLength:lengths[i]];
        uint8_t *dst = plane.mutableBytes;
        const uint8_t *src = values[i].bytes;
        for (size_t ch = 0; ch < c; ++ch)
            for (size_t y = 0; y < h; ++y)
                for (size_t x = 0; x < w; ++x)
                    memcpy(dst + (ch * h + y) * strides[i] + 2 * x, src + 2 * ((y * w + x) * c + ch), 2);
        [staged addObject:plane];
    }

    void *dest[Limit];
    NSUInteger locked = 0;
    BOOL ok = YES;
    for (NSUInteger i = 0; i < count; ++i) {
        if ([outputs[i] lockWithOptions:0 seed:NULL]) {
            ok = NO;
            break;
        }
        ++locked;
        dest[i] = outputs[i].baseAddress;
        if (!dest[i]) {
            ok = NO;
            break;
        }
    }
    if (ok && beginWrite) ok = beginWrite();
    if (ok)
        for (NSUInteger i = 0; i < count; ++i)
            memcpy(dest[i], staged[i].bytes, lengths[i]);
    while (locked)
        if ([outputs[--locked] unlockWithOptions:0 seed:NULL])
            ok = NO;
    return ok;
}
