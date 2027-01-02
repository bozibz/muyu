// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuImageGraph.h"
#include <math.h>

typedef enum {
    Input,
    Conv,
    Relu,
    Clip,
    Sigmoid,
    Softmax,
    Mean,
    Pool,
    MaxPool,
    Upsample,
    Slice,
    Concat,
    Add,
    Multiply,
    AffineScale,
    AffineSub
} ImageOp;

@interface ImageNode : NSObject {
  @public
    ImageOp op;
    NSString *name;
    NSArray<ImageNode *> *inputs;
    unsigned c, h, w, offset, groups, stride, pad;
    double coeff[3];
    MuyuQuantizedTensor *weight, *bias;
}
@end
@implementation ImageNode
@end

static NSArray<NSString *> *fields(NSString *s, NSString *pattern) {
    NSRegularExpression *re = [NSRegularExpression regularExpressionWithPattern:pattern options:0 error:NULL];
    NSTextCheckingResult *m = [re firstMatchInString:s options:0 range:NSMakeRange(0, s.length)];
    if (!m || m.range.length != s.length)
        return nil;
    NSMutableArray *a = [NSMutableArray array];
    for (NSUInteger i = 1; i < m.numberOfRanges; ++i) {
        NSRange range = [m rangeAtIndex:i];
        [a addObject:range.location == NSNotFound ? @"" : [s substringWithRange:range]];
    }
    return a;
}

static BOOL scalar(NSString *s, double *out) {
    const char *p = s.UTF8String;
    if (!p || strncmp(p, "0x", 2))
        return NO;
    char *end;
    double f = strtod(p, &end);
    if (*end || !isfinite(f) || (double)(_Float16)f != f)
        return NO;
    *out = f;
    return YES;
}

static BOOL shape(ImageNode *a, ImageNode *b) { return a->h == b->h && a->w == b->w && a->c == b->c; }

static BOOL parseNode(ImageNode *n, NSString *expr, NSDictionary *nodes, NSDictionary *constants) {
    NSArray *a = fields(
        expr, @"concat\\(axis = int32\\(1\\), interleave = bool\\(false\\), values = \\(([a-zA-Z0-9_, ]+)\\)\\)");
    if (a) {
        NSMutableArray *sources = [NSMutableArray array];
        unsigned channels = 0;
        for (NSString *key in [a[0] componentsSeparatedByString:@", "]) {
            ImageNode *src = nodes[key];
            if (!src || src->h != n->h || src->w != n->w || sources.count >= 32)
                return NO;
            channels += src->c;
            [sources addObject:src];
        }
        n->op = Concat;
        n->inputs = sources;
        return channels == n->c;
    }
    a = fields(expr, @"(mul|sub|add)\\(x = ([a-zA-Z0-9_]+), y = (.+)\\)");
    if (a) {
        ImageNode *x = nodes[a[1]], *y = nodes[a[2]];
        if (!x)
            return NO;
        if (y) {
            if ([a[0] isEqual:@"sub"] || !shape(n, y) || x->c != n->c ||
                (!shape(x, y) && (x->h != 1 || x->w != 1)))
                return NO;
            n->inputs = @[ x, y ];
            n->op = [a[0] isEqual:@"mul"] ? Multiply : Add;
            return YES;
        }
        if (!shape(n, x) || n->c != 3 || [a[0] isEqual:@"add"])
            return NO;
        n->inputs = @[ x ];
        n->op = [a[0] isEqual:@"mul"] ? AffineScale : AffineSub;
        NSArray *single = fields(a[2], @"fp16\\(([^)]+)\\)");
        if (single) {
            if (!scalar(single[0], n->coeff))
                return NO;
            n->coeff[1] = n->coeff[2] = n->coeff[0];
            return YES;
        }
        NSArray *v = fields(a[2], @"tensor<fp16, \\[3, 1, 1\\]>\\(\\[\\[\\[([^\\]]+)\\]\\], "
                                  @"\\[\\[([^\\]]+)\\]\\], \\[\\[([^\\]]+)\\]\\]\\]\\)");
        if (!v)
            return NO;
        for (int i = 0; i < 3; ++i)
            if (!scalar(v[i], &n->coeff[i]))
                return NO;
        return YES;
    }
    a = fields(expr, @"(.+?\\()((?:.+, )?)x = ([a-zA-Z0-9_]+)\\)");
    if (!a)
        return NO;
    ImageNode *x = nodes[a[2]];
    if (!x)
        return NO;
    n->inputs = @[ x ];
    NSString *op = a[0], *args = a[1];
    if ([op isEqual:@"conv("]) {
        NSArray *params =
            fields(args, @"bias = ([A-Za-z0-9_]+), dilations = tensor<int32, \\[2\\]>\\(\\[1, 1\\]\\), "
                          "groups = int32\\(([1-9][0-9]{0,3})\\), pad = tensor<int32, \\[4\\]>\\(\\[([01]), \\3, "
                          "\\3, \\3\\]\\), "
                          "pad_type = string\\(\"(valid|custom|same)\"\\), strides = tensor<int32, "
                          "\\[2\\]>\\(\\[([12]), \\5\\]\\), weight = ([a-zA-Z0-9_]+), ");
        if (!params)
            return NO;
        n->op = Conv;
        n->weight = constants[params[5]];
        n->bias = constants[params[0]];
        NSArray *d = n->weight.shape;
        n->groups = [params[1] intValue];
        n->pad = [params[2] intValue];
        n->stride = [params[4] intValue];
        if (d.count != 4 || ![n->bias.shape isEqual:@[ @(n->c) ]] || [d[0] unsignedIntValue] != n->c ||
            n->c % n->groups || n->groups * [d[1] unsignedIntValue] != x->c || ![d[2] isEqual:d[3]])
            return NO;
        unsigned k = [d[2] unsignedIntValue];
        if ((k != 1 && k != 3) || [d[1] unsignedIntValue] * k * k > 4096 || n->c > 1024 ||
            (n->pad && ![params[3] isEqual:@"custom"]))
            return NO;
        if ([params[3] isEqual:@"same"]) {
            if (n->stride != 1)
                return NO;
            n->pad = k / 2;
        }
        return n->pad <= k / 2 && x->h + 2 * n->pad >= k && x->w + 2 * n->pad >= k &&
               n->h == (x->h + 2 * n->pad - k) / n->stride + 1 && n->w == (x->w + 2 * n->pad - k) / n->stride + 1;
    }
    if ([op isEqual:@"slice_by_index("]) {
        NSArray *s =
            fields(args, @"begin = tensor<int32, \\[4\\]>\\(\\[0, ([0-9]{1,4}), 0, 0\\]\\), "
                          "end = tensor<int32, \\[4\\]>\\(\\[1, ([0-9]{1,4}), ([0-9]{1,4}), ([0-9]{1,4})\\]\\), "
                          "end_mask = tensor<bool, \\[4\\]>\\(\\[true, (true|false), true, true\\]\\), ");
        if (!s)
            return NO;
        n->op = Slice;
        n->offset = [s[0] intValue];
        unsigned end = [s[4] isEqual:@"true"] ? x->c : (unsigned)[s[1] intValue];
        return n->offset + n->c == end && end <= x->c && x->h == n->h && x->w == n->w;
    }
    if (x->c != n->c)
        return NO;
    if ([op isEqual:@"reduce_mean("]) {
        n->op = Mean;
        return n->h == 1 && n->w == 1 &&
               [args isEqual:@"axes = tensor<int32, [2]>([-2, -1]), keep_dims = bool(true), "];
    }
    if ([op isEqual:@"upsample_bilinear("]) {
        n->op = Upsample;
        return n->h == 2 * x->h && n->w == 2 * x->w &&
               [args isEqual:@"align_corners = bool(false), scale_factor_height = fp32(0x1p+1), "
                             @"scale_factor_width = fp32(0x1p+1), "];
    }
    if ([op isEqual:@"avg_pool("] || [op isEqual:@"max_pool("]) {
        n->op = [op isEqual:@"avg_pool("] ? Pool : MaxPool;
        NSString *prefix = n->op == Pool ? @"ceil_mode = bool(false), exclude_padding_from_average = bool(false), "
                                         : @"ceil_mode = bool(false), ";
        return n->h == x->h / 2 && n->w == x->w / 2 &&
               [args isEqual:
                         [prefix
                             stringByAppendingString:
                                 @"kernel_sizes = tensor<int32, [2]>([2, 2]), pad = tensor<int32, [4]>([0, 0, 0, "
                                 @"0]), pad_type = string(\"custom\"), strides = tensor<int32, [2]>([2, 2]), "]];
    }
    if (!shape(n, x))
        return NO;
    if ([op isEqual:@"relu("] && !args.length)
        n->op = Relu;
    else if ([op isEqual:@"sigmoid("] && !args.length)
        n->op = Sigmoid;
    else if ([op isEqual:@"softmax("] && [args isEqual:@"axis = int32(1), "])
        n->op = Softmax;
    else if ([op isEqual:@"clip("]) {
        NSArray *limits = fields(args, @"alpha = fp16\\(([^)]+)\\), beta = fp16\\(([^)]+)\\), ");
        if (!limits || !scalar(limits[0], n->coeff) || !scalar(limits[1], n->coeff + 1) ||
            n->coeff[0] > n->coeff[1])
            return NO;
        n->op = Clip;
    } else
        return NO;
    return YES;
}

static id failure(NSError **error, unsigned index, NSString *reason) {
    if (error)
        *error = [NSError errorWithDomain:@"MuyuImageGraph"
                                     code:index
                                 userInfo:@{
                                     NSLocalizedDescriptionKey :
                                         [NSString stringWithFormat:@"MIL instruction %u: %@", index, reason]
                                 }];
    return nil;
}

static NSData *transform(ImageNode *n, NSDictionary *values) {
    ImageNode *x = n->inputs.firstObject;
    const _Float16 *src = [values[x->name] bytes];
    unsigned c = n->c, pixels = n->h * n->w, count = pixels * c;
    NSMutableData *data = [[NSMutableData alloc] initWithLength:2 * count];
    _Float16 *dst = data.mutableBytes;
    switch (n->op) {
    case Slice:
    case Concat: {
        unsigned pos = 0;
        for (ImageNode *v in n->inputs) {
            const _Float16 *a = [values[v->name] bytes];
            unsigned size = n->op == Slice ? c : v->c;
            for (unsigned i = 0; i < pixels; ++i)
                memcpy(dst + i * c + pos, a + i * v->c + n->offset, 2 * size);
            pos += size;
        }
        break;
    }
    case Add:
    case Multiply: {
        ImageNode *y = n->inputs[1];
        const _Float16 *b = [values[y->name] bytes];
        unsigned span = x->h * x->w * c;
        for (unsigned i = 0; i < count; ++i) {
            float a = src[i % span];
            dst[i] = n->op == Add ? a + b[i] : a * b[i];
        }
        break;
    }
    case AffineScale:
    case AffineSub:
        for (unsigned i = 0; i < count; ++i)
            dst[i] = n->op == AffineScale ? src[i] * n->coeff[i % 3] : src[i] - n->coeff[i % 3];
        break;
    case Relu:
        for (unsigned i = 0; i < count; ++i)
            dst[i] = src[i] > 0 ? src[i] : 0;
        break;
    case Clip:
        for (unsigned i = 0; i < count; ++i)
            dst[i] = fmin(n->coeff[1], fmax(n->coeff[0], src[i]));
        break;
    case Sigmoid:
        for (unsigned i = 0; i < count; ++i)
            dst[i] = 1.0 / (1.0 + exp(-(double)src[i]));
        break;
    case Softmax:
        for (unsigned i = 0; i < count; i += c) {
            double peak = src[i], sum = 0;
            for (unsigned j = 1; j < c; ++j)
                peak = fmax(peak, src[i + j]);
            for (unsigned j = 0; j < c; ++j)
                sum += exp(src[i + j] - peak);
            for (unsigned j = 0; j < c; ++j)
                dst[i + j] = exp(src[i + j] - peak) / sum;
        }
        break;
    case Mean:
        for (unsigned j = 0; j < c; ++j) {
            double sum = 0;
            for (unsigned i = 0; i < x->h * x->w; ++i)
                sum += src[i * c + j];
            dst[j] = sum / (x->h * x->w);
        }
        break;
    case Pool:
    case MaxPool:
        for (unsigned i = 0; i < pixels; ++i) {
            unsigned base = (i / n->w * x->w + i % n->w) * 2 * c;
            for (unsigned j = 0; j < c; ++j) {
                const _Float16 *p = src + base + j;
                double a = p[0], b = p[c], d = p[x->w * c], e = p[(x->w + 1) * c];
                dst[i * c + j] = n->op == MaxPool ? fmax(fmax(a, b), fmax(d, e)) : (a + b + d + e) * 0.25;
            }
        }
        break;
    case Upsample:
        // Half-pixel sampling for 2x bilinear resize with clamped borders.
        for (unsigned i = 0; i < pixels; ++i) {
            unsigned row = i / n->w, col = i % n->w, r = row / 2, s = col / 2;
            unsigned rr = (row & 1) ? MIN(r + 1, x->h - 1) : (r ? r - 1 : 0);
            unsigned ss = (col & 1) ? MIN(s + 1, x->w - 1) : (s ? s - 1 : 0);
            for (unsigned j = 0; j < c; ++j) {
                double a = src[(r * x->w + s) * c + j], b = src[(r * x->w + ss) * c + j];
                double d = src[(rr * x->w + s) * c + j], e = src[(rr * x->w + ss) * c + j];
                dst[i * c + j] = (9 * a + 3 * b + 3 * d + e) / 16;
            }
        }
        break;
    default:
        return nil;
    }
    return data;
}

@implementation MuyuImageGraph {
    NSArray<ImageNode *> *_steps;
    NSDictionary<NSString *, NSNumber *> *_uses;
    NSString *_pixelName;
}

+ (instancetype)graphWithMIL:(NSData *)mil weights:(NSData *)weights error:(NSError **)error {
    BOOL source = mil.length >= 13 && !memcmp(mil.bytes, "program(1.2)\n", 13);
    NSDictionary *constants = nil;
    NSArray<NSString *> *lines = nil;
    if (source) {
        lines = MuyuLowerImageSource(mil, weights, &constants);
    } else {
        constants = MuyuDecodeBlockwise(mil, weights);
        if (constants) {
            NSString *text = [[NSString alloc] initWithData:mil encoding:NSASCIIStringEncoding];
            lines = [text componentsSeparatedByString:@"\n"];
        }
    }
    if (!constants)
        return failure(error, 0, @"invalid image source or quantized constants");
    if (lines.count < 10 || lines.count > 2054 || ![lines[1] hasPrefix:@"[buildInfo = dict<"] ||
        ![lines[1] hasSuffix:@"})]"] || ![lines[2] isEqual:@"{"] || ![lines.lastObject isEqual:@"}"])
        return nil;
    NSArray *entry =
        fields(lines[3], @"    func main_ane<ios18>\\(pixel_buffer<FMT_32BGRA, shape=\\[([1-9][0-9]{0,3}), "
                         @"([1-9][0-9]{0,3})\\]> ([A-Za-z0-9_]{1,128})\\) \\{");
    if (!entry)
        return nil;
    MuyuImageGraph *graph = [[self alloc] init];
    graph->_height = [entry[0] intValue];
    graph->_width = [entry[1] intValue];
    graph->_inputName = entry[2];
    if (graph.width > 2048 || graph.height > 2048 || graph.width != graph.height)
        return nil;
    NSMutableDictionary *nodes = [NSMutableDictionary dictionary], *bound = [NSMutableDictionary dictionary];
    NSMutableDictionary *uses = [NSMutableDictionary dictionary];
    NSMutableArray *steps = [NSMutableArray array];
    NSMutableSet *seen = [NSMutableSet setWithObject:graph.inputName];
    if (source) {
        [bound addEntriesFromDictionary:constants];
        [seen addObjectsFromArray:constants.allKeys];
    }
    NSString *previous = graph.inputName;
    uint64_t elements = 0;
    for (unsigned i = 0; i + 6 < lines.count; ++i) {
        NSString *line = lines[4 + i];
        if (line.length > 4096)
            return nil;
        NSArray *parts = source ? fields(
            line, @"tensor<(fp16|uint8), \\[([0-9, ]{1,32})\\]> ([A-Za-z0-9_]{1,128}) = "
                  @"([a-z_0-9]+\\()(.+\\))") : fields(
            line, @"            tensor<(fp16|uint8), \\[([0-9, ]{1,32})\\]> ([A-Za-z0-9_]{1,128}) = "
                  @"([a-z_0-9]+\\()(.+\\))"
                   "\\[(?:" MUYU_MIL_GROUP_PATTERN ")?milId = uint64\\(([0-9]+)\\)(?:, name = string\\(\"[A-Za-z0-9_]{1,128}\"\\))?\\];");
        if (!parts || (!source && ![parts[5] isEqual:@(i).stringValue]) || [seen containsObject:parts[2]] ||
            ![parts[0] isEqual:i < 2 ? @"uint8" : @"fp16"])
            return failure(error, i, @"invalid SSA definition");
        NSString *key = parts[2], *expr = [parts[3] stringByAppendingString:parts[4]];
        [seen addObject:key];
        if (i < 3) {
            NSString *expected = [NSString stringWithFormat:@[
                @"pixel_buffer_to_tensor(input = %@)", @"expand_dims(axes = tensor<int32, [1]>([0]), x = %@)",
                @"cast(dtype = string(\"fp16\"), x = %@)"
            ][i],
                                                            previous];
            NSString *dims =
                [NSString stringWithFormat:@"%@4, %u, %u", i ? @"1, " : @"", graph.height, graph.width];
            if (![expr isEqual:expected] || ![parts[1] isEqual:dims])
                return failure(error, i, @"invalid BGRA conversion");
            if (!i)
                graph->_pixelName = key;
            previous = key;
            if (i < 2)
                continue;
        }
        if ([expr hasPrefix:@"constexpr_blockwise_shift_scale("]) {
            if (!constants[key])
                return nil;
            bound[key] = constants[key];
            continue;
        }
        NSArray *dims = fields(parts[1], @"1, ([1-9][0-9]{0,3}), ([1-9][0-9]{0,3}), ([1-9][0-9]{0,3})");
        if (!dims)
            return failure(error, i, @"invalid feature shape");
        ImageNode *n = [ImageNode new];
        n->name = key;
        n->c = [dims[0] intValue];
        n->h = [dims[1] intValue];
        n->w = [dims[2] intValue];
        uint64_t extent = (uint64_t)n->c * n->h * n->w;
        if (n->c > 4096 || extent > 16777216 || (elements += extent) > 536870912)
            return failure(error, i, @"tensor limit");
        if (i == 2)
            n->op = Input;
        else if (!parseNode(n, expr, nodes, bound))
            return failure(error, i, @"unsupported operation or shape");
        if (n->op == Conv)
            ++graph->_convolutions;
        for (ImageNode *v in n->inputs)
            uses[v->name] = @([uses[v->name] intValue] + 1);
        nodes[key] = n;
        [steps addObject:n];
    }
    NSArray *ret = fields(lines[lines.count - 2], @"        \\} -> \\(([A-Za-z0-9_, ]+)\\);");
    if (!ret || !graph.convolutions || bound.count != constants.count)
        return nil;
    graph->_outputs = [ret[0] componentsSeparatedByString:@", "];
    if (graph.outputs.count > 16 || [NSSet setWithArray:graph.outputs].count != graph.outputs.count)
        return nil;
    NSMutableArray *shapes = [NSMutableArray array];
    for (NSString *out in graph.outputs) {
        ImageNode *n = nodes[out];
        if (!n)
            return nil;
        uses[out] = @([uses[out] intValue] + 1);
        [shapes addObject:@[ @(n->h), @(n->w), @(n->c) ]];
    }
    if (uses.count != nodes.count)
        return nil;
    graph->_outputShapes = [shapes copy];
    graph->_steps = [steps copy];
    graph->_uses = [uses copy];
    return graph;
}

- (NSArray<NSData *> *)evaluateBGRA:(NSData *)image batch:(struct MuyuNpuBatch **)batch error:(NSError **)error {
    if (image.length != 4 * _width * _height)
        return nil;
    NSMutableDictionary *uses = [_uses mutableCopy], *values = [NSMutableDictionary dictionary];
    for (ImageNode *n in _steps) {
        NSError *local = nil;
        BOOL ok;
        @autoreleasepool {
            ok = [self evaluateNode:n image:image values:values batch:batch error:&local];
        }
        if (!ok) {
            if (error)
                *error = local
                             ?: [NSError errorWithDomain:@"MuyuImageGraph"
                                                    code:1
                                                userInfo:@{
                                                    NSLocalizedDescriptionKey : [NSString
                                                        stringWithFormat:@"Evaluation failed at %@", n->name]
                                                }];
            return nil;
        }
        for (ImageNode *x in n->inputs) {
            unsigned left = [uses[x->name] unsignedIntValue] - 1;
            if (!left)
                [values removeObjectForKey:x->name];
            uses[x->name] = @(left);
        }
    }
    return [values objectsForKeys:_outputs notFoundMarker:NSNull.null];
}

- (BOOL)evaluateNode:(ImageNode *)n
               image:(NSData *)image
              values:(NSMutableDictionary *)values
               batch:(struct MuyuNpuBatch **)batch
               error:(NSError **)error {
    NSData *data = nil;
    if (n->op == Input) {
        NSUInteger bytes = image.length;
        NSMutableData *pixels = [NSMutableData dataWithLength:bytes * 2];
        _Float16 *dst = pixels.mutableBytes;
        const uint8_t *src = image.bytes;
        for (NSUInteger i = 0; i < bytes; ++i)
            dst[i] = src[i];
        data = pixels;
    } else if (n->op == Conv) {
        ImageNode *x = n->inputs[0];
        data = MuyuTiledConv(values[x->name], x->h, x->w, n->weight, n->bias, n->stride, n->pad, n->groups, NO,
                             batch, error);
    } else
        data = transform(n, values);
    NSUInteger count = (NSUInteger)n->h * n->w * n->c;
    if (data.length != 2 * count)
        return NO;
    // Keep Objective-C accessors outside the per-element scan. Reduce
    // exponent checks as integers so even signaling NaNs are rejected.
    const _Float16 *v = data.bytes;
    unsigned invalid = 0;
    for (NSUInteger i = 0; i < count; ++i) {
        uint16_t bits;
        memcpy(&bits, v + i, sizeof(bits));
        invalid |= (bits & 0x7c00) == 0x7c00;
    }
    if (invalid)
        return NO;
    values[n->name] = data;
    return YES;
}

// Compare names within their own length-delimited load command.
static BOOL matchesString(const uint8_t *command, uint32_t size, uint32_t offset, NSString *s) {
    if (offset < 136 || offset >= size || !s.length || s.length >= 128 || s.length >= size - offset)
        return NO;
    return !memcmp(command + offset, s.UTF8String, s.length + 1);
}

- (BOOL)matchesHWXLayout:(NSData *)metadata {
    uint32_t h[8];
    if (metadata.length < sizeof(h))
        return NO;
    memcpy(h, metadata.bytes, sizeof(h));
    if (h[0] != 0xbeefface || h[1] != 128 || h[2] != 9 || h[3] != 2 || h[4] > 128 ||
        h[5] > metadata.length - sizeof(h))
        return NO;
    const uint8_t *cmd = (const uint8_t *)metadata.bytes + sizeof(h);
    unsigned remaining = h[5], buffers = 0, procedures = 0;
    for (unsigned i = 0; i < h[4]; ++i) {
        uint32_t t[34];
        if (remaining < 8)
            return NO;
        memcpy(t, cmd, 8);
        unsigned size = t[1];
        if (size < 8 || size > remaining)
            return NO;
        if (t[0] == 4) {
            if (size < sizeof(t))
                return NO;
            memcpy(t, cmd, sizeof(t));
            if (t[2] == 4) {
                if (t[3] != 554 || ++procedures != 1)
                    return NO;
            } else {
                BOOL input = buffers == 0;
                if (buffers > _outputs.count || t[2] != 3 || t[3] != 842 || t[4] != 3 ||
                    t[5] != (input ? 1u : 2u) || !matchesString(cmd, size, t[6], @"main_ane"))
                    return NO;
                NSArray *dims = input ? nil : _outputShapes[buffers - 1];
                unsigned height = input ? _height : [dims[0] unsignedIntValue];
                unsigned width = input ? _width : [dims[1] unsignedIntValue];
                unsigned channels = input ? 4 : [dims[2] unsignedIntValue];
                unsigned row = input ? width * 4 : ((width * 2 + 63) & ~63u);
                unsigned plane = height * row, length = input ? plane : channels * plane;
                uint64_t strides[] = {length, plane, row, input ? 4u : 2u, length};
                NSString *feature = input ? _pixelName : _outputs[buffers - 1];
                NSString *symbol = input ? _inputName : [feature stringByAppendingString:@"@output"];
                if (!matchesString(cmd, size, t[8], symbol) || !matchesString(cmd, size, t[31], feature) ||
                    t[9] != (input ? 3u : 5u) || t[10] != 1 || t[11] != channels || t[12] != height ||
                    t[13] != width || t[14] != 1 || memcmp(t + 20, strides, sizeof(strides)) ||
                    t[30] != (input ? 4u : 1u) || t[32] != length || t[33])
                    return NO;
                ++buffers;
            }
        }
        remaining -= size;
        cmd += size;
    }
    return !remaining && procedures == 1 && buffers == _outputs.count + 1;
}
// HWX v9 stores quantized rows in 64-byte units. Each output bank can
// contain several groups of up to 16 lanes. Stride-two records have a
// three-byte payload length and masks over parity-ordered padded taps.
static BOOL appendBank(NSMutableData *row, ImageNode *node, unsigned first, unsigned lanes,
                       BOOL halve, NSData **scalar) {
    MuyuQuantizedTensor *w = node->weight;
    unsigned side = [w.shape[2] unsignedIntValue], inputs = [w.shape[1] unsignedIntValue];
    unsigned cols = inputs * side * side;
    if (!lanes || lanes > 16 || first + lanes > node->c || w.codes.length != node->c * cols ||
        w.scales.length != 2 * node->c || w.zeroPoints.length != node->c ||
        node->bias.values.length != 2 * node->c) return NO;
    const uint8_t *codes = (const uint8_t *)w.codes.bytes + first * cols;
    const uint8_t *zero = (const uint8_t *)w.zeroPoints.bytes + first;
    const uint8_t *scales = (const uint8_t *)w.scales.bytes + 2 * first;
    uint16_t bias[16];
    for (unsigned j = 0; j < lanes; ++j) {
        _Float16 b, s;
        memcpy(&b, (const uint8_t *)node->bias.values.bytes + 2*(first+j), 2);
        memcpy(&s, scales + 2*j, 2);
        if (!s) bias[j] = !b ? 0x7e00 : (b < 0 ? 0xfc00 : 0x7c00);
        else {
            _Float16 v = (_Float16)((float)b / (float)s * (halve ? 0.5f : 1.f));
            memcpy(&bias[j], &v, 2);
        }
    }
    if (node->c == 1) {
        // Single-output kernels carry the normalized bias and scale as
        // immediate operands in the text section, not in the bank.
        uint32_t imm[] = {0x80069240, 0x01000080, 0x00120000, bias[0], 0};
        memcpy(&imm[4], scales, 2);
        *scalar = [NSData dataWithBytes:imm length:sizeof(imm)];
    } else {
        [row appendBytes:scales length:2*lanes];
        [row appendBytes:bias length:2*lanes];
    }
    [row appendBytes:zero length:lanes];
    if (node->stride == 1) {
        NSUInteger offset = row.length;
        [row increaseLengthBy:cols*lanes];
        uint8_t *dst = (uint8_t *)row.mutableBytes + offset;
        for (unsigned i = 0; i < cols; ++i)
            for (unsigned j = 0; j < lanes; ++j)
                *dst++ = codes[j*cols+i];
        return YES;
    }
    static const int taps[] = {0,2,6,8,1,-1,7,-1,3,5,-1,-1,4,-1,-1,-1};
    unsigned padded = (lanes+1)&~1u, count = side == 1 ? 4 : 16;
    unsigned slots = inputs * padded * count;
    if (slots % 16) return NO;
    NSUInteger offset = row.length;
    [row increaseLengthBy:3 + slots + slots/8];
    uint8_t *start = (uint8_t *)row.mutableBytes + offset, *dst = start+3;
    for (unsigned i = 0; i < slots; i += 16) {
        uint8_t *mask = dst;
        dst += 2;
        for (unsigned bit = 0; bit < 16; ++bit) {
            unsigned j = (i+bit)%padded, index = (i+bit)/padded;
            int tap = side == 1 ? (index%count ? -1 : 0) : taps[index%count];
            if (j >= lanes || tap < 0) continue;
            uint8_t code = codes[j*cols + index/count*side*side + tap];
            if (code == zero[j]) continue;
            mask[bit/8] |= 1u << (bit%8);
            *dst++ = code;
        }
    }
    uint32_t length = (uint32_t)(dst-start-3);
    memcpy(start, &length, 3);
    row.length = offset+3+length;
    return YES;
}

static NSArray<NSData *> *packedRows(ImageNode *n, unsigned banks, BOOL halve, NSData **scalar) {
    NSMutableArray *rows = [NSMutableArray array];
    unsigned groups = n->groups, channels = n->c;
    BOOL grouped = groups > 1 && groups < channels;
    if (grouped) banks = channels;
    for (unsigned i = 0; i < banks; ++i) {
        NSMutableData *row = [NSMutableData data];
        if (groups > 1) {
            unsigned first = grouped ? (i%groups)*(channels/groups) + i/groups : i;
            for (unsigned j = first; j < channels; j += banks)
                if (!appendBank(row, n, j, 1, halve, scalar)) return nil;
        } else {
            for (unsigned base = 0; base < channels; base += banks*16) {
                unsigned size = MIN(channels-base, banks*16);
                unsigned first = base + i*(size/banks) + MIN(i, size%banks);
                unsigned lanes = size/banks + (i < size%banks);
                if (lanes && !appendBank(row, n, first, lanes, halve, scalar)) return nil;
            }
        }
        if (!row.length) return nil;
        row.length = (row.length+63)&~(NSUInteger)63;
        [rows addObject:row];
    }
    return rows;
}

static BOOL coefficientSections(NSData *asset, NSData **kernel, NSData **text) {
    // The caller has already validated all load command sizes and the layout.
    const uint8_t *p = asset.bytes;
    uint32_t h[8];
    memcpy(h, p, sizeof(h));
    unsigned end = 32+h[5];
    NSRange ranges[2] = {};
    for (unsigned pos = 32; pos < end;) {
        uint32_t cmd[2];
        memcpy(cmd, p+pos, 8);
        if (cmd[0] == 25) {
            if (cmd[1] < 72) return NO;
            uint32_t count;
            memcpy(&count, p+pos+64, 4);
            if (count > (cmd[1]-72)/80) return NO;
            for (unsigned j = 0; j < count; ++j) {
                const uint8_t *s = p+pos+72+80*j;
                unsigned index;
                if (!memcmp(s,"__kern_0",9) && !memcmp(s+16,"__KERN_0",9)) index = 0;
                else if (!memcmp(s,"__text",7) && !memcmp(s+16,"__TEXT",7)) index = 1;
                else continue;
                uint64_t size;
                uint32_t offset;
                memcpy(&size, s+40, 8);
                memcpy(&offset, s+48, 4);
                if (ranges[index].length || !size || offset < end || offset > asset.length ||
                    size > asset.length-offset || (offset&63)) return NO;
                ranges[index] = NSMakeRange(offset, size);
            }
        }
        pos += cmd[1];
    }
    if (!ranges[0].length || !ranges[1].length || NSIntersectionRange(ranges[0],ranges[1]).length) return NO;
    *kernel = [asset subdataWithRange:ranges[0]];
    *text = [asset subdataWithRange:ranges[1]];
    return YES;
}

// Index aligned bank starts once by their first two bytes. Each link uses
// a one-based block index, leaving zero for the end of a bucket.
static unsigned prefix16(const uint8_t *p) { return p[0] | (p[1] << 8); }

static BOOL claimRows(NSData *kernel, const uint32_t *index, NSArray<NSData *> *rows,
                      NSUInteger gap, NSMutableIndexSet *used) {
    if (!rows.count) return NO;
    NSUInteger size = gap*(rows.count-1);
    for (NSData *row in rows) size += row.length;
    if (size > kernel.length) return NO;
    const uint8_t *data = kernel.bytes;
    NSRange match = {};
    const void *first = rows.firstObject.bytes;
    NSUInteger length = rows.firstObject.length;
    for (uint32_t block = index[prefix16(first)]; block; block = index[65536+block-1]) {
        NSUInteger pos = 64*(block-1);
        if (pos > kernel.length-size || memcmp(data+pos, first, length)) continue;
        NSUInteger cursor = pos;
        for (NSData *row in rows) {
            if (memcmp(data+cursor, row.bytes, row.length)) break;
            cursor += row.length + gap;
        }
        if (cursor != pos+size+gap) continue;
        if (match.length) return NO;
        match = NSMakeRange(pos,size);
    }
    if (!match.length || [used intersectsIndexesInRange:match]) return NO;
    [used addIndexesInRange:match];
    return YES;
}

- (BOOL)matchesHWXCoefficients:(NSData *)asset {
    if (asset.length > 32*1024*1024 || ![self matchesHWXLayout:asset]) return NO;
    NSData *kernel = nil, *text = nil;
    if (!coefficientSections(asset, &kernel, &text)) return NO;
    NSUInteger blocks = kernel.length/64;
    __attribute__((objc_precise_lifetime)) NSMutableData *storage =
        [NSMutableData dataWithLength:sizeof(uint32_t)*(65536+blocks)];
    uint32_t *index = storage.mutableBytes;
    if (!index) return NO;
    for (uint32_t i = 0; i < blocks; ++i) {
        unsigned key = prefix16((const uint8_t *)kernel.bytes+64*i);
        index[65536+i] = index[key];
        index[key] = i+1;
    }
    NSMutableIndexSet *used = [NSMutableIndexSet indexSet];
    unsigned matched = 0;
    for (NSUInteger i = 0; i < _steps.count; ++i) @autoreleasepool {
        ImageNode *n = _steps[i];
        if (n->op != Conv) continue;
        ImageNode *next = i+1 < _steps.count ? _steps[i+1] : nil;
        BOOL sigmoid = next && next->op == Sigmoid && next->inputs.firstObject == n;
        unsigned options[] = {MIN(n->c,16u),8,4,2,1};
        // Observed v9 packing halves the layer's normalized biases
        // when a finite lane exceeds the signed 16-bit range.
        if (n->weight.scales.length != n->c*2 || n->bias.values.length != n->c*2) return NO;
        BOOL halve = NO;
        for (unsigned j = 0; j < n->c; ++j) {
            _Float16 scale, b;
            memcpy(&scale, (const uint8_t *)n->weight.scales.bytes + j*2, 2);
            memcpy(&b, (const uint8_t *)n->bias.values.bytes + j*2, 2);
            if (scale && fabsf((float)b) > 32768.f*(float)scale) halve = YES;
        }
        BOOL ok = NO;
        for (unsigned t = 0; t < 5 && !ok; ++t) {
            if (t && (n->groups > 1 || options[t] >= options[0])) continue;
            NSData *scalar = nil;
            NSArray *rows = packedRows(n, options[t], halve, &scalar);
            if (scalar && [text rangeOfData:scalar options:0 range:NSMakeRange(0,text.length)].location == NSNotFound)
                return NO;
            ok = claimRows(kernel, index, rows, sigmoid ? 128 : 0, used);
        }
        if (!ok) return NO;
        ++matched;
    }
    return matched && matched == _convolutions;
}
@end
