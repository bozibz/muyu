// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuEspresso.h"
#include "muyu_npu_graph.h"
#include <math.h>

static id reject(NSError **error, NSString *reason) {
    if (error)
        *error = [NSError errorWithDomain:@"org.muyu.Espresso"
                                     code:1
                                 userInfo:@{NSLocalizedDescriptionKey : reason}];
    return nil;
}

static NSDictionary *json(NSData *data) {
    if (!data || data.length > 1024 * 1024)
        return nil;
    id value = [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL];
    return [value isKindOfClass:NSDictionary.class] ? value : nil;
}

static unsigned width(id value) {
    if (![value isKindOfClass:NSNumber.class])
        return 0;
    double d = [value doubleValue];
    return d >= 1 && d <= 4096 && d == floor(d) ? (unsigned)d : 0;
}

// Little-endian count, then (blob ID, byte length) pairs, then contiguous
// payloads. Padding is accounted for by the directory lengths, including empty
// slots.
static NSDictionary *archive(NSData *data) {
    if (data.length < 8 || data.length > 80 * 1024 * 1024)
        return nil;
    uint64_t table[1 + 8 * MuyuDenseLimit];
    memcpy(table, data.bytes, 8);
    if (!table[0] || table[0] > 4 * MuyuDenseLimit)
        return nil;
    NSUInteger offset = (1 + 2 * table[0]) * sizeof(uint64_t);
    if (data.length < offset)
        return nil;
    memcpy(table, data.bytes, offset);
    NSMutableDictionary *blobs = [NSMutableDictionary dictionary];
    for (unsigned i = 0; i < table[0]; ++i) {
        NSNumber *key = @(table[1 + 2 * i]);
        uint64_t size = table[2 + 2 * i];
        if (blobs[key] || size > data.length - offset)
            return nil;
        blobs[key] = [data subdataWithRange:NSMakeRange(offset, size)];
        offset += size;
    }
    return offset == data.length ? blobs : nil;
}

static NSData *coefficients(NSData *data, NSUInteger count, BOOL fp32) {
    NSUInteger stride = fp32 ? 4 : 2;
    if (data.length < count * stride)
        return nil;
    NSMutableData *result = [NSMutableData dataWithLength:2 * count];
    for (NSUInteger i = 0; i < count; i++) {
        const void *src = (const uint8_t *)data.bytes + i * stride;
        _Float16 v;
        if (fp32) {
            float f;
            memcpy(&f, src, 4);
            if (!isfinite(f) || fabsf(f) > 65504) return nil;
            v = f;
            if ((float)v != f)
                return nil; // Require a lossless conversion of every coefficient.
        } else {
            memcpy(&v, src, 2);
        }
        if (!isfinite((float)v))
            return nil;
        memcpy((uint8_t *)result.mutableBytes + i * 2, &v, 2);
    }
    return result;
}

static BOOL appendWeights(NSDictionary *layer, NSDictionary *blobs, NSMutableSet *used,
                          NSMutableArray *weights, unsigned n, unsigned k, BOOL biased) {
    BOOL fp32 = layer[@"blob_weights"] != nil;
    if (fp32 == (layer[@"blob_weights_f16"] != nil)) return NO;
    for (unsigned bias = 0; bias <= 1; ++bias) {
        if (bias && !biased) {
            [weights addObject:[NSMutableData dataWithLength:2 * n]];
            continue;
        }
        id key = layer[bias ? @"blob_biases" : fp32 ? @"blob_weights" : @"blob_weights_f16"];
        if (![key isKindOfClass:NSNumber.class] || [used containsObject:key])
            return NO;
        [used addObject:key];
        if (!bias && fp32 && [blobs[key] length] != 4ull * n * k) return NO;
        NSData *values = coefficients(blobs[key], bias ? n : n * k, bias || fp32);
        if (!values)
            return NO;
        [weights addObject:values];
    }
    return YES;
}

static BOOL appendDense(NSDictionary *layer, NSMutableDictionary *op, NSDictionary *blobs,
                        NSMutableSet *used, NSMutableArray *weights, unsigned n, unsigned k, BOOL rows) {
    BOOL activated = [op[@"has_relu"] isEqual:@1];
    BOOL biased = [op[@"has_biases"] isEqual:@1];
    [op removeObjectsForKeys:@[@"nB", @"nC", @"blob_weights_f16"]];
    if (rows) {
        // A rank-two inner product keeps the feature axis in w. Require
        // exact records even when coefficient storage is FP32.
        id full=layer[@"blob_weights"], half=layer[@"blob_weights_f16"];
        if (!!full==!!half || ![(full ?: half) isKindOfClass:NSNumber.class] ||
            [blobs[full ?: half] length]!=(full ? 4ull : 2ull)*n*k) return NO;
        if (biased) {
            id bias=layer[@"blob_biases"];
            if (![bias isKindOfClass:NSNumber.class] || [blobs[bias] length]!=4ull*n) return NO;
        }
        [op removeObjectForKey:@"blob_weights"];
    }
    if (biased)
        [op removeObjectForKey:@"blob_biases"];
    if (![op isEqual:@{
            @"type" : @"inner_product", @"has_relu" : @(activated), @"has_biases" : @(biased),
            @"has_tanh" : @0, @"has_prelu" : @0, @"weights" : @{}
        }])
        return NO;
    return appendWeights(layer, blobs, used, weights, n, k, biased);
}

// Keep each reduction attached to its producing convolution.
static MuyuDensePair *convolution(NSArray *layers, NSDictionary *shapes, NSDictionary *blobs,
                                   NSError **error) {
    MuyuSpatialStage stages[MuyuDenseLimit] = {};
    NSMutableArray *widths = [NSMutableArray array], *weights = [NSMutableArray array];
    NSMutableSet *names = [NSMutableSet set], *used = [NSMutableSet set];
    // Keep only completed stages addressable across branches.
    uint32_t ancestors[MuyuDenseLimit + 1] = {};
    NSMutableDictionary<NSString *, NSNumber *> *history = [NSMutableDictionary dictionary];
    unsigned depth = 0, height = 0, widthIn = 0;
    NSUInteger expandedBytes = 0;
    uint32_t mask = 0;
    for (unsigned i = 0; i < layers.count; ++i) {
        NSDictionary *layer = layers[i];
        if (![layer isKindOfClass:NSDictionary.class])
            return reject(error, @"Invalid convolution layer.");
        NSString *x = layer[@"bottom"], *y = layer[@"top"];
        if (![x isKindOfClass:NSString.class] || ![y isKindOfClass:NSString.class] ||
            !x.length || !y.length || [y containsString:@","] || [names containsObject:y])
            return reject(error, @"Invalid convolution edge.");
        NSString *previous = i ? layers[i - 1][@"top"] : nil;
        if ([layer[@"type"] isEqual:@"elementwise"]) {
            NSArray *inputs = [x componentsSeparatedByString:@","];
            if (!depth || stages[depth - 1].skip || stages[depth - 1].globalPool ||
                inputs.count != 2 || ![inputs containsObject:previous])
                return reject(error, @"Invalid residual edge.");
            NSString *other = [inputs[0] isEqual:previous] ? inputs[1] : inputs[0];
            unsigned skip = history[other].unsignedIntValue;
            BOOL relu = [layer[@"fused_relu"] isEqual:@1];
            NSMutableDictionary *op = [layer mutableCopy];
            [op removeObjectsForKeys:@[@"name", @"debug_info", @"bottom", @"top"]];
            if (i + 1 == layers.count && [op[@"attributes"] isEqual:@{@"is_output" : @1}])
                [op removeObjectForKey:@"attributes"];
            if (!skip || skip > depth || ![shapes[other] isEqual:shapes[previous]] ||
                ![shapes[y] isEqual:shapes[previous]] ||
                ![op isEqual:@{@"type":@"elementwise", @"weights":@{}, @"operation":@0,
                               @"alpha":@1, @"beta":@0, @"fused_relu":@(relu)}])
                return reject(error, @"Unsupported residual operation.");
            ancestors[depth] |= ancestors[skip - 1];
            stages[depth - 1].skip = skip;
            stages[depth - 1].skipRelu = relu;
            [history removeObjectForKey:previous];
            history[y] = @(depth + 1);
            [names addObject:y];
            continue;
        }
        if ([x containsString:@","] || ![shapes[x] isKindOfClass:NSDictionary.class] ||
            (i && !history[x]) || [x isEqual:y])
            return reject(error, @"Invalid convolution source.");
        if (!i)
            history[x] = @1;
        [names addObject:x];
        [names addObject:y];
        unsigned source = history[x].unsignedIntValue;
        if ([layer[@"type"] isEqual:@"activation"]) {
            NSMutableDictionary *op = [layer mutableCopy];
            [op removeObjectsForKeys:@[@"name", @"debug_info", @"bottom", @"top"]];
            if (i + 1 == layers.count && [op[@"attributes"] isEqual:@{@"is_output":@1}])
                [op removeObjectForKey:@"attributes"];
            if (!depth || ![x isEqual:previous] || !stages[depth-1].skip || stages[depth-1].skipRelu ||
                stages[depth-1].globalPool || ![shapes[x] isEqual:shapes[y]] ||
                ![op isEqual:@{@"type":@"activation", @"weights":@{}, @"mode":@0}])
                return reject(error, @"Invalid post-add ReLU.");
            stages[depth-1].skipRelu = 1;
            [history removeObjectForKey:x];
            history[y] = @(source);
            continue;
        }
        unsigned k = width(layer[@"K"]), n = width(layer[@"C"]), kernel = width(layer[@"Nx"]);
        unsigned h = width(shapes[x][@"h"]), w = width(shapes[x][@"w"]);
        if ([layer[@"type"] isEqual:@"flatten"]) {
            unsigned c = width(shapes[x][@"k"]);
            BOOL hwc = [layer[@"mode"] isEqual:@1];
            NSMutableDictionary *op = [layer mutableCopy];
            [op removeObjectsForKeys:@[@"name", @"debug_info", @"bottom", @"top"]];
            if (!depth || depth >= MuyuDenseLimit || ![x isEqual:previous] ||
                i+1 >= layers.count || ![layers[i+1] isKindOfClass:NSDictionary.class] ||
                ![layers[i+1][@"type"] isEqual:@"inner_product"] || ![layers[i+1][@"bottom"] isEqual:y] ||
                !h || !w || !c || (uint64_t)h*w*c > 4096 ||
                ![shapes[x] isEqual:@{@"k":@(c), @"n":@1, @"w":@(w), @"h":@(h)}] ||
                ![shapes[y] isEqual:@{@"k":@(h*w*c), @"n":@1, @"w":@1, @"h":@1}] ||
                ![op isEqual:@{@"type":@"flatten", @"mode":@(hwc), @"nd_axis":@0, @"weights":@{}}])
                return reject(error, @"Invalid classifier flatten.");
            stages[depth].flattenInputs = h*w*c;
            stages[depth].channelsLast = hwc;
            history[y] = @(source);
            continue;
        }
        if ([layer[@"type"] isEqual:@"inner_product"]) {
            k = width(layer[@"nB"]);
            n = width(layer[@"nC"]);
            NSMutableDictionary *op = [layer mutableCopy];
            [op removeObjectsForKeys:@[@"name", @"debug_info", @"bottom", @"top"]];
            if (i + 1 == layers.count && [op[@"attributes"] isEqual:@{@"is_output":@1}])
                [op removeObjectForKey:@"attributes"];
            if (!depth || depth >= MuyuDenseLimit || !n || !k ||
                ![shapes[x] isEqual:@{@"k":@(k), @"n":@1, @"w":@1, @"h":@1}] ||
                ![shapes[y] isEqual:@{@"k":@(n), @"n":@1, @"w":@1, @"h":@1}] ||
                !appendDense(layer, op, blobs, used, weights, n, k, NO))
                return reject(error, @"Invalid dense classifier.");
            if ([layer[@"has_relu"] isEqual:@1])
                mask |= 1u << depth;
            [widths addObject:@(n)];
            stages[depth].source = source;
            ancestors[depth+1] = ancestors[source-1] | (1u << depth);
            stages[depth++].kernel = 1;
            if (stages[depth-1].flattenInputs) [history removeObjectForKey:x];
            history[y] = @(depth + 1);
            continue;
        }
        if ([layer[@"type"] isEqual:@"pool"]) {
            unsigned channels = width(shapes[x][@"k"]);
            BOOL maximum = [layer[@"avg_or_max"] isEqual:@1];
            NSMutableDictionary *pool = [layer mutableCopy];
            [pool removeObjectsForKeys:@[@"name", @"debug_info", @"bottom", @"top"]];
            if (i + 1 == layers.count && [pool[@"attributes"] isEqual:@{@"is_output" : @1}])
                [pool removeObjectForKey:@"attributes"];
            BOOL global = [pool[@"is_global"] isEqual:@1];
            if (global)
                [pool removeObjectForKey:@"is_global"];
            if (!depth || ![x isEqual:previous] || !h || !w || stages[depth - 1].globalPool ||
                (!global && (stages[depth - 1].poolAfter || stages[depth - 1].skip || h % 2 || w % 2)) ||
                ![shapes[y] isEqual:@{@"k":@(channels), @"n":@1, @"w":@(global ? 1 : w/2), @"h":@(global ? 1 : h/2)}] ||
                ![pool isEqual:@{@"type":@"pool", @"weights":@{}, @"avg_or_max":@(maximum),
                        @"size_x":@(global ? w : 2), @"size_y":@(global ? h : 2),
                        @"stride_x":@(global ? 1 : 2), @"stride_y":@(global ? 1 : 2),
                        @"average_count_exclude_padding":@0, @"top_shape_style":@0,
                        @"pad_l":@0, @"pad_r":@0, @"pad_b":@0, @"pad_t":@0,
                        @"pad_mode":@2, @"pad_fill_mode":@0, @"pad_value":@0}])
                return reject(error, @"Unsupported pooling geometry or options.");
            [history removeObjectForKey:x];
            history[y] = @(depth + 1);
            if (global)
                stages[depth - 1].globalPool = maximum ? MUYU_POOL_GLOBAL_MAX : MUYU_POOL_GLOBAL_AVG;
            else
                stages[depth - 1].poolAfter = maximum ? MUYU_POOL_MAX : MUYU_POOL_AVG;
            continue;
        }
        unsigned groups = width(layer[@"n_groups"]);
        if (!groups || k % groups || n % groups)
            return reject(error, @"Invalid convolution groups.");
        BOOL same = [layer[@"pad_mode"] isEqual:@1];
        BOOL down = [layer[@"stride_x"] isEqual:@2] && [layer[@"stride_y"] isEqual:@2];
        unsigned span = same ? 1 : kernel;
        unsigned step = down ? 2 : 1;
        if (depth >= MuyuDenseLimit || !n || !k || (kernel != 1 && kernel != 3) ||
            h < span || w < span || w > 64 || h > 256 || h * w > 8192 || k * kernel * kernel > 4096 ||
            ![shapes[x] isEqual:@{@"k":@(k), @"n":@1, @"w":@(w), @"h":@(h)}] ||
            ![shapes[y] isEqual:@{@"k":@(n), @"n":@1, @"w":@((w-span)/step+1), @"h":@((h-span)/step+1)}])
            return reject(error, @"Convolution shape mismatch.");
        if (!i) {
            height = h;
            widthIn = w;
            [widths addObject:@(k)];
        }
        [widths addObject:@(n)];
        BOOL relu = [layer[@"fused_relu"] isEqual:@1];
        BOOL bias = [layer[@"has_biases"] isEqual:@1];
        NSMutableDictionary *op = [layer mutableCopy];
        [op removeObjectsForKeys:@[@"name", @"debug_info", @"bottom", @"top", @"blob_weights_f16"]];
        // Core ML can select ANE for a pointwise network with FP32 storage
        // and FP16 compute. Only accept the verified dense projection layout.
        if (kernel == 1 && groups == 1 && !down && !same)
            [op removeObjectForKey:@"blob_weights"];
        if (bias)
            [op removeObjectForKey:@"blob_biases"];
        if (i + 1 == layers.count && [op[@"attributes"] isEqual:@{@"is_output" : @1}])
            [op removeObjectForKey:@"attributes"];
        if (groups > 1 && [op[@"hint_fallback_from_metal"] isEqual:@1])
            [op removeObjectForKey:@"hint_fallback_from_metal"];
        if (down)
            [op removeObjectsForKeys:@[@"stride_x", @"stride_y"]];
        if (![op isEqual:@{
                @"type" : @"convolution", @"K" : @(k), @"C" : @(n), @"Nx" : @(kernel), @"Ny" : @(kernel),
                @"n_groups" : @(groups), @"n_parallel" : @1, @"has_batch_norm" : @0, @"has_biases" : @(bias),
                @"fused_relu" : @(relu), @"fused_tanh" : @0, @"weights" : @{},
                @"pad_mode" : @(same), @"pad_value" : @0, @"pad_fill_mode" : @0,
                @"pad_l" : @0, @"pad_r" : @0, @"pad_t" : @0, @"pad_b" : @0
            }])
            return reject(error, @"Unsupported convolution options.");
        if (relu)
            mask |= 1u << depth;
        stages[depth].patchFlags = (same && kernel == 3 ? MUYU_PATCH_MATCH_SIZE : 0) |
                                   (down ? MUYU_PATCH_STRIDE2 : 0);
        stages[depth].source = source;
        ancestors[depth+1] = ancestors[source-1] | (1u << depth);
        stages[depth++].kernel = kernel;
        history[y] = @(depth + 1);
        const unsigned cols = k * kernel * kernel, compact = cols / groups;
        if (!appendWeights(layer, blobs, used, weights, n, compact, bias))
            return reject(error, @"Invalid convolution coefficients.");
        if (groups > 1) {
            // Espresso stores each output row in its group's local channel order.
            // Put it in the matching band of the CHW patch matrix once at load.
            NSUInteger index = weights.count - 2;
            NSData *source = weights[index];
            expandedBytes += 2ull * n * cols;
            if (expandedBytes > 80 * 1024 * 1024 ||
                [blobs[layer[@"blob_weights_f16"]] length] != source.length)
                return reject(error, @"Invalid grouped matrix size.");
            NSMutableData *matrix = [NSMutableData dataWithLength:2ull * n * cols];
            for (unsigned row = 0; row < n; ++row) {
                unsigned group = row / (n / groups);
                memcpy((uint8_t *)matrix.mutableBytes + 2 * (row * cols + group * compact),
                       (const uint8_t *)source.bytes + 2 * row * compact, 2 * compact);
            }
            weights[index] = matrix;
        }
    }
    if (ancestors[depth] != (1u << depth) - 1)
        return reject(error, @"Disconnected spatial branch.");
    if (blobs.count != used.count * 2)
        return reject(error, @"Unexpected convolution weight directory size.");
    MuyuDensePair *model = [[MuyuDensePair alloc] initWithHeight:height width:widthIn stages:stages
                                                       widths:widths reluMask:mask error:error];
    return [model setWeightData:weights error:error] ? model : nil;
}

MuyuDensePair *MuyuLoadEspresso(NSString *directory, NSError **error) {
    return MuyuLoadEspressoData(
        [NSData dataWithContentsOfFile:[directory stringByAppendingPathComponent:@"model.espresso.net"]],
        [NSData dataWithContentsOfFile:[directory stringByAppendingPathComponent:@"model.espresso.shape"]],
        [NSData dataWithContentsOfFile:[directory stringByAppendingPathComponent:@"model.espresso.weights"]],
        NULL, NULL, error);
}

MuyuDensePair *MuyuLoadEspressoData(NSData *network, NSData *shape, NSData *weightsData,
                                    NSString **inputName, NSString **outputName, NSError **error) {
    NSDictionary *net = json(network);
    NSDictionary *shapes = json(shape)[@"layer_shapes"];
    NSArray *layers = net[@"layers"];
    if (![net[@"format_version"] isEqual:@200] || ![net[@"storage"] isEqual:@"model.espresso.weights"] ||
        ![layers isKindOfClass:NSArray.class] || !layers.count || layers.count > 2 * MuyuDenseLimit ||
        ![shapes isKindOfClass:NSDictionary.class] || shapes.count != layers.count + 1)
        return reject(error, @"Expected an Espresso 200 vector chain.");
    NSDictionary *blobs = archive(weightsData);
    if (!blobs)
        return reject(error, @"Invalid Espresso weight directory.");
    NSString *probabilities = nil;
    NSDictionary *last = layers.lastObject;
    if ([last isKindOfClass:NSDictionary.class] && [last[@"type"] isEqual:@"softmax"]) {
        NSString *x = last[@"bottom"], *y = last[@"top"];
        NSMutableDictionary *op = [last mutableCopy];
        [op removeObjectsForKeys:@[@"name", @"debug_info", @"bottom", @"top"]];
        if (layers.count < 2 || ![x isKindOfClass:NSString.class] || ![y isKindOfClass:NSString.class] ||
            !x.length || !y.length || [y containsString:@","] || ![shapes[x] isEqual:shapes[y]] ||
            ![op isEqual:@{@"type":@"softmax", @"C":@2, @"weights":@{}, @"attributes":@{@"is_output":@1}}])
            return reject(error, @"Invalid terminal channel Softmax.");
        layers = [layers subarrayWithRange:NSMakeRange(0, layers.count - 1)];
        for (id layer in layers)
            if (![layer isKindOfClass:NSDictionary.class] || [y isEqual:layer[@"top"]] || [y isEqual:layer[@"bottom"]])
                return reject(error, @"Invalid Softmax output.");
        if (![x isEqual:layers.lastObject[@"top"]])
            return reject(error, @"Disconnected Softmax.");
        probabilities = y;
    }
    if ([layers[0] isKindOfClass:NSDictionary.class] &&
        [layers[0][@"type"] isEqual:@"convolution"]) {
        MuyuDensePair *model = convolution(layers, shapes, blobs, error);
        model.softmaxInput = probabilities ? last[@"bottom"] : nil;
        if (model && inputName)
            *inputName = layers[0][@"bottom"];
        if (model && outputName)
            *outputName = probabilities ?: layers.lastObject[@"top"];
        return model;
    }
    NSMutableArray *weights = [NSMutableArray array], *widths = [NSMutableArray array];
    NSMutableSet *names = [NSMutableSet set], *used = [NSMutableSet set];
    unsigned depth = 0, rows = 0;
    uint32_t relu = 0;
    for (unsigned i = 0; i < layers.count; ++i) {
        NSDictionary *layer = layers[i];
        if (![layer isKindOfClass:NSDictionary.class])
            return reject(error, @"Invalid layer.");
        NSString *x = layer[@"bottom"], *y = layer[@"top"];
        if (![x isKindOfClass:NSString.class] || ![y isKindOfClass:NSString.class] || !x.length ||
            !y.length || (i && ![x isEqual:layers[i - 1][@"top"]]))
            return reject(error, @"Disconnected dense layers.");
        [names addObject:x];
        if ([names containsObject:y])
            return reject(error, @"Overlapping vector names.");
        [names addObject:y];
        NSMutableDictionary *op = [layer mutableCopy];
        [op removeObjectsForKeys:@[@"name", @"debug_info", @"bottom", @"top"]];
        if (i + 1 == layers.count && [op[@"attributes"] isEqual:@{@"is_output" : @1}])
            [op removeObjectForKey:@"attributes"];
        // The compiler can emit the final ReLU as a standalone operation.
        if ([op isEqual:@{@"type" : @"activation", @"mode" : @0, @"weights" : @{}}]) {
            if (!depth || ![shapes[x] isEqual:shapes[y]])
                return reject(error, @"Unexpected ReLU shape.");
            relu |= 1u << (depth - 1);
            continue;
        }
        unsigned k = width(layer[@"nB"]), n = width(layer[@"nC"]);
        if (depth >= MuyuDenseLimit || !k || !n || (depth && ![widths.lastObject isEqual:@(k)]))
            return reject(error, @"Unsupported dense chain.");
        if (!depth && [shapes[x] isKindOfClass:NSDictionary.class] && [shapes[x][@"_rank"] isEqual:@2])
            rows = width(shapes[x][@"h"]);
        if (rows) {
            if (rows>256 || probabilities || ![shapes[x] isEqual:@{@"_rank":@2,@"k":@1,@"n":@1,@"h":@(rows),@"w":@(k)}] ||
                ![shapes[y] isEqual:@{@"_rank":@2,@"k":@1,@"n":@1,@"h":@(rows),@"w":@(n)}])
                return reject(error, @"Unsupported row layout.");
        } else if (![shapes[x] isEqual:@{@"k":@(k),@"w":@1,@"n":@1,@"h":@1}] ||
                   ![shapes[y] isEqual:@{@"k":@(n),@"w":@1,@"n":@1,@"h":@1}])
            return reject(error, @"Unsupported vector layout.");
        if (!appendDense(layer, op, blobs, used, weights, n, k, rows!=0))
            return reject(error, @"Unsupported dense operation or invalid coefficients.");
        if (!depth)
            [widths addObject:@(k)];
        [widths addObject:@(n)];
        if ([layer[@"has_relu"] isEqual:@1])
            relu |= 1u << depth;
        ++depth;
    }
    if (blobs.count != used.count * 2)
        return reject(error, @"Unexpected Espresso weight directory size.");
    MuyuDensePair *pair = rows ? [[MuyuDensePair alloc] initWithRows:rows widths:widths reluMask:relu error:error] :
                                 [[MuyuDensePair alloc] initWithWidths:widths reluMask:relu error:error];
    if (![pair setWeightData:weights error:error])
        return nil;
    pair.softmaxInput = probabilities ? last[@"bottom"] : nil;
    if (inputName)
        *inputName = layers.firstObject[@"bottom"];
    if (outputName)
        *outputName = probabilities ?: layers.lastObject[@"top"];
    return pair;
}
