// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuQuantized.h"
#include "muyu_npu_graph.h"
#include <math.h>

@implementation MuyuQuantizedTensor
- (instancetype)initWithShape:(NSArray *)shape values:(NSData *)values
                      codes:(NSData *)codes zeros:(NSData *)zeros scales:(NSData *)scales {
    if ((self = [super init])) {
        _shape = [shape copy];
        _values = [values copy];
        _codes = [codes copy];
        _zeroPoints = [zeros copy];
        _scales = [scales copy];
    }
    return self;
}
@end

typedef struct {
    const uint8_t *base;
    NSUInteger size, cursor;
    unsigned records;
    BOOL original;
} Blob;

static NSData *record(Blob *b, NSString *source, unsigned count, BOOL fp) {
    NSUInteger pos = (b->cursor + 63) & ~(NSUInteger)63;
    NSUInteger length = count * (fp ? 2u : 1u);
    NSString *expected = b->original
        ? [NSString stringWithFormat:@"BLOBFILE(path = tensor<string, []>(\"@model_path/weights/weight.bin\"), "
                                       "offset = tensor<uint64, []>(%lu))", (unsigned long)pos]
        : [NSString stringWithFormat:@"BLOBFILE(path = string(\"@model_path/weights1.bin\"), offset = uint64(%lu))",
                                     (unsigned long)pos];
    if (pos + 64 + length > b->size || ![source isEqual:expected])
        return nil;
    for (NSUInteger i = b->cursor; i < pos; ++i)
        if (b->base[i])
            return nil;
    uint64_t h[8] = {fp ? 0x1deadbeefULL : 0x3deadbeefULL, length, pos + 64};
    if (memcmp(b->base + pos, h, 64))
        return nil;
    b->cursor = pos + 64 + length;
    ++b->records;
    return [NSData dataWithBytes:b->base + pos + 64 length:length];
}

// Small tensors may be emitted inline. Parse their complete bracket structure.
static BOOL literal(const char **p, NSArray *dims, unsigned depth, BOOL fp, BOOL original, NSMutableData *dst) {
    if (depth == dims.count) {
        char *end;
        if (fp) {
            if (original ? (**p < '0' || **p > '9') : strncmp(*p, "0x", 2))
                return NO;
            double d = strtod(*p, &end);
            _Float16 f = (_Float16)d;
            if (end == *p || !isfinite(d) || !isfinite((float)f) ||
                (original ? (double)(float)f != (double)(float)d : (double)f != d))
                return NO;
            [dst appendBytes:&f length:2];
        } else {
            if (**p < '0' || **p > '9')
                return NO;
            unsigned long n = strtoul(*p, &end, 10);
            if (n > 255)
                return NO;
            uint8_t byte = (uint8_t)n;
            [dst appendBytes:&byte length:1];
        }
        *p = end;
        return YES;
    }
    if (**p != '[')
        return NO;
    ++*p;
    for (unsigned i = 0; i < [dims[depth] unsignedIntValue]; ++i) {
        if (i) {
            if (strncmp(*p, ", ", 2))
                return NO;
            *p += 2;
        }
        if (!literal(p, dims, depth + 1, fp, original, dst))
            return NO;
    }
    if (**p != ']')
        return NO;
    ++*p;
    return YES;
}

static NSData *operand(Blob *b, NSString *field, NSArray *dims, unsigned count, BOOL fp) {
    NSString *prefix = [NSString
        stringWithFormat:@"tensor<%@, [%@]>(", fp ? @"fp16" : @"uint8", [dims componentsJoinedByString:@", "]];
    if (![field hasPrefix:prefix] || ![field hasSuffix:@")"] || field.length <= prefix.length + 1)
        return nil;
    NSString *s = [field substringWithRange:NSMakeRange(prefix.length, field.length - prefix.length - 1)];
    if ([s hasPrefix:@"BLOBFILE("])
        return record(b, s, count, fp);
    if (count > 64)
        return nil;
    const char *p = s.UTF8String;
    NSMutableData *data = [NSMutableData data];
    if (!literal(&p, dims, 0, fp, b->original, data) || *p || data.length != count * (fp ? 2u : 1u))
        return nil;
    return data;
}

static NSDictionary *decodeBlockwise(NSData *mil, NSData *blob, BOOL original, BOOL raw, NSMutableDictionary *norms) {
    if (!mil.length || mil.length > 1024 * 1024 || memchr(mil.bytes, 0, mil.length) || blob.length < 64 ||
        blob.length > 16 * 1024 * 1024)
        return nil;
    NSString *text = [[NSString alloc] initWithData:mil encoding:NSASCIIStringEncoding];
    if (![text hasPrefix:original ? @"program(1.2)\n" : @"program(1.3)\n"])
        return nil;
    Blob b = {blob.bytes, blob.length, 64, 0, original};
    NSMutableDictionary *constants = [NSMutableDictionary dictionary];
    NSUInteger total = 0;
    NSString *prefix = @"^            tensor<fp16, \\[([0-9, ]{1,32})\\]> ([A-Za-z0-9_]{1,128}) = "
                        "constexpr_blockwise_shift_scale\\(data = (.+?), offset = (tensor<uint8,.+?), scale = (tensor<.+?)\\)";
    NSString *suffix = original ? @";$" :
        @"\\[" MUYU_MIL_GROUP_PATTERN "milId = "
         "uint64\\([0-9]+\\)\\];$";
    NSRegularExpression *pattern = [NSRegularExpression
        regularExpressionWithPattern:[prefix stringByAppendingString:suffix] options:0 error:NULL];
    NSMutableDictionary *shared = norms ? [NSMutableDictionary dictionary] : nil;
    // Sequence models interleave dense matrices and unquantized normalization
    // vectors. Consume all records in MIL order with the same checked cursor.
    NSRegularExpression *norm = norms ? [NSRegularExpression regularExpressionWithPattern:
        @"^            tensor<fp16, \\[[1-9][0-9]{0,3}, \\?, ([1-9][0-9]{0,3})\\]> ([A-Za-z0-9_]{1,128}) = "
         "layer_norm\\(axes = tensor<int32, \\[1\\]>\\(\\[-1\\]\\), beta = (tensor<fp16,.+?), "
         "epsilon = fp16\\(0x[0-9a-f.]+p-[0-9]+\\), gamma = (tensor<fp16,.+?), x = [A-Za-z0-9_]{1,128}\\)"
         "\\[milId = uint64\\([0-9]+\\), name = string\\(\"[A-Za-z0-9_]{1,128}\"\\)\\];$"
        options:0 error:NULL] : nil;
    for (NSString *line in [text componentsSeparatedByString:@"\n"])
        @autoreleasepool {
            if (norms && [line containsString:@" = layer_norm("]) {
                if (line.length > 4096 || norms.count >= 128) return nil;
                NSTextCheckingResult *m = [norm firstMatchInString:line options:0 range:NSMakeRange(0, line.length)];
                if (!m || m.range.length != line.length) return nil;
                unsigned n = [line substringWithRange:[m rangeAtIndex:1]].intValue;
                NSString *name = [line substringWithRange:[m rangeAtIndex:2]];
                if (n > 4096 || norms[name] || constants[name]) return nil;
                NSMutableArray *vectors = [NSMutableArray array];
                for (unsigned i = 3; i <= 4; ++i) {
                    NSString *field = [line substringWithRange:[m rangeAtIndex:i]];
                    NSData *v = operand(&b, field, @[@(n)], n, YES);
                    if (!v) return nil;
                    const _Float16 *values = v.bytes;
                    for (unsigned j = 0; j < n; ++j)
                        if (!isfinite((float)values[j])) return nil;
                    [vectors addObject:v];
                }
                norms[name] = [vectors copy];
                continue;
            }
            if (![line containsString:@"constexpr_blockwise_shift_scale"])
                continue;
            if (line.length > 4096 || constants.count >= 1024)
                return nil;
            NSTextCheckingResult *m = [pattern firstMatchInString:line
                                                          options:0
                                                            range:NSMakeRange(0, line.length)];
            if (!m || m.range.length != line.length)
                return nil;
            NSString * (^part)(NSUInteger) = ^NSString *(NSUInteger i) {
                return [line substringWithRange:[m rangeAtIndex:i]];
            };
            NSString *name = part(2);
            if (constants[name] || norms[name])
                return nil;
            NSMutableArray *dims = [NSMutableArray array];
            unsigned count = 1;
            for (NSString *s in [part(1) componentsSeparatedByString:@", "]) {
                NSInteger n = s.integerValue;
                if (n < 1 || n > 4096 || ![s isEqual:@(n).stringValue] || count > 4194304u / n)
                    return nil;
                count *= n;
                [dims addObject:@(n)];
            }
            if ((dims.count != 1 && dims.count != 4 && !(norms && (dims.count == 2 || dims.count == 3))) || (total += count) > 16777216u)
                return nil;
            unsigned channels = [dims[0] unsignedIntValue], block = count / channels;
            // Attention branches can reuse an entire 1-D convolution filter.
            // Match all three operands including shapes and offsets.
            NSArray *binding = norms ? @[part(3), part(4), part(5)] : nil;
            MuyuQuantizedTensor *prior = shared[binding];
            if (prior) {
                if (![prior.shape isEqual:dims]) return nil;
                constants[name] = prior;
                continue;
            }
            NSMutableArray *axis = [NSMutableArray arrayWithObject:dims[0]];
            while (axis.count < dims.count) [axis addObject:@1];
            NSData *data = operand(&b, part(3), dims, count, NO);
            NSData *offset = operand(&b, part(4), axis, channels, NO);
            NSData *scale = operand(&b, part(5), axis, channels, YES);
            if (!data || !offset || !scale)
                return nil;
            if (raw) {
                constants[name] = @[ [dims copy], data, offset, scale ];
                continue;
            }
            const uint8_t *x = data.bytes, *zero = offset.bytes;
            NSMutableData *values = [NSMutableData dataWithLength:2 * count];
            _Float16 *out = values.mutableBytes;
            for (unsigned c = 0; c < channels; ++c) {
                _Float16 f;
                memcpy(&f, (const uint8_t *)scale.bytes + 2 * c, 2);
                if (!isfinite((float)f) || f < 0)
                    return nil;
                for (unsigned i = c * block; i < (c + 1) * block; ++i) {
                    out[i] = (_Float16)((int)(x[i] - zero[c]) * (float)f);
                    if (!isfinite((float)out[i]))
                        return nil;
                }
            }
            constants[name] = [[MuyuQuantizedTensor alloc] initWithShape:dims values:values codes:data zeros:offset scales:scale];
            if (binding) shared[binding] = constants[name];
        }
    uint32_t h[16] = {b.records, 2};
    if (!constants.count || memcmp(b.base, h, 64) || b.cursor != b.size)
        return nil;
    return [constants copy];
}

NSDictionary<NSString *, MuyuQuantizedTensor *> *MuyuDecodeBlockwise(NSData *mil, NSData *blob) {
    return decodeBlockwise(mil, blob, NO, NO, nil);
}

NSDictionary *MuyuDecodeSequenceWeights(NSData *mil, NSData *blob, NSDictionary **normalizations) {
    if (!normalizations) return nil;
    *normalizations = nil;
    NSMutableDictionary *norms = [NSMutableDictionary dictionary];
    NSDictionary *constants = decodeBlockwise(mil, blob, NO, NO, norms);
    if (!constants || !norms.count) return nil;
    *normalizations = [norms copy];
    return constants;
}

// Resolve quantized operands by convolution and role. The compiler swaps
// bias/weight record order, renames constants and rewrites inline scales.
static NSArray *convolutionBindings(NSData *mil, NSDictionary *raw) {
    NSString *text = [[NSString alloc] initWithData:mil encoding:NSASCIIStringEncoding];
    NSRegularExpression *pattern = [NSRegularExpression regularExpressionWithPattern:
        @"^            tensor<fp16, \\[([0-9, ]{1,32})\\]> (\\w+) = conv\\(bias = (\\w+), .+?, "
         "weight = (\\w+), x = (\\w+)\\)\\[" options:0 error:NULL];
    NSMutableSet *used = [NSMutableSet set], *names = [NSMutableSet set];
    NSMutableArray *layers = [NSMutableArray array];
    for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
        if (![line containsString:@" = conv("]) continue;
        if (line.length > 4096) return nil;
        NSTextCheckingResult *m = [pattern firstMatchInString:line options:0 range:NSMakeRange(0, line.length)];
        if (!m) return nil;
        NSString * (^part)(NSUInteger) = ^NSString *(NSUInteger i) {
            return [line substringWithRange:[m rangeAtIndex:i]];
        };
        NSString *name = part(2), *bias = part(3), *weight = part(4);
        if (!raw[bias] || !raw[weight] || [names containsObject:name] || [bias isEqual:weight] ||
            [used containsObject:bias] || [used containsObject:weight]) return nil;
        [names addObject:name];
        [used addObject:bias];
        [used addObject:weight];
        [layers addObject:@[name, part(1), part(5), raw[bias], raw[weight]]];
    }
    return used.count == raw.count && layers.count ? layers : nil;
}

BOOL MuyuImageCoefficientsMatch(NSData *originalMIL, NSData *originalBlob, NSData *mil, NSData *blob) {
    NSDictionary *original = decodeBlockwise(originalMIL, originalBlob, YES, YES, nil);
    NSDictionary *compiled = decodeBlockwise(mil, blob, NO, YES, nil);
    if (!original || original.count != compiled.count) return NO;
    NSArray *layers = convolutionBindings(originalMIL, original);
    return layers && [layers isEqual:convolutionBindings(mil, compiled)];
}

// Compare the restricted image frontend with its lowered form. Only call
// this alongside the executable graph parser and the raw operand check.
static NSString *inlineConstant(NSString *type, NSString *value) {
    if (![value hasPrefix:[type stringByAppendingString:@"("]] || ![value hasSuffix:@")"])
        return nil;
    if ([type hasSuffix:@", []>"]) {
        if (![type hasPrefix:@"tensor<"]) return nil;
        value = [[type substringWithRange:NSMakeRange(7, type.length - 12)]
            stringByAppendingString:[value substringFromIndex:type.length]];
    }
    if (![type hasPrefix:@"tensor<fp"]) return value;
    BOOL half = [type hasPrefix:@"tensor<fp16,"];
    NSRegularExpression *number = [NSRegularExpression regularExpressionWithPattern:
        @"[0-9]+(?:\\.[0-9]+)?(?:e[+-]?[0-9]+)?" options:0 error:NULL];
    NSUInteger start = [value rangeOfString:@"("].location + 1;
    NSMutableString *expanded = [value mutableCopy];
    NSArray *matches = [number matchesInString:value options:0 range:NSMakeRange(start, value.length-start)];
    for (NSTextCheckingResult *match in matches.reverseObjectEnumerator) {
        float f = [value substringWithRange:match.range].floatValue;
        if (!isfinite(f) || (half && (float)(_Float16)f != f)) return nil;
        char hex[48];
        snprintf(hex, sizeof(hex), "%a", (double)f);
        [expanded replaceCharactersInRange:match.range withString:@(hex)];
    }
    return expanded;
}

static NSArray<NSString *> *sourceLines(NSData *source) {
    if (!source.length || source.length > 1048576) return nil;
    NSArray<NSString *> *a = [[[NSString alloc] initWithData:source encoding:NSASCIIStringEncoding]
                              componentsSeparatedByString:@"\n"];
    if (a.count < 10 || a.count > 4096 || ![a[0] isEqual:@"program(1.2)"] ||
        ![a[1] hasPrefix:@"[buildInfo = dict<"] || ![a[1] hasSuffix:@"})]"] ||
        ![a[2] isEqual:@"{"] || ![a.lastObject isEqual:@"}"] || ![a[3] hasPrefix:@"    func main<"]) return nil;
    NSString *entry = [a[3] stringByReplacingOccurrencesOfString:@" main<" withString:@" main_ane<"];
    NSString *ret = a[a.count-2];
    if (![ret hasPrefix:@"        } -> ("] || ![ret hasSuffix:@");"] || ret.length < 17) return nil;
    NSArray *outputs = [[ret substringWithRange:NSMakeRange(14, ret.length-16)] componentsSeparatedByString:@", "];
    NSMutableArray *renamed = [NSMutableArray array];
    for (NSString *key in outputs) [renamed addObject:[key stringByAppendingString:@"_ane"]];
    NSString *result = [NSString stringWithFormat:@"        } -> (%@);", [renamed componentsJoinedByString:@", "]];
    NSRegularExpression *definition = [NSRegularExpression regularExpressionWithPattern:
        @"^(tensor<[^>]+>|string) (\\w+) = (.+);$" options:0 error:NULL];
    NSRegularExpression *reference = [NSRegularExpression regularExpressionWithPattern:
        @"(?<= = )\\w+\\b(?!\\()" options:0 error:NULL];
    NSMutableDictionary *values = [NSMutableDictionary dictionary];
    NSMutableSet *seen = [NSMutableSet set];
    NSMutableArray *ops = [NSMutableArray array];
    NSString *rgb = nil;
    for (NSUInteger i = 4; i + 2 < a.count; ++i) @autoreleasepool {
        NSString *line = [a[i] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        if (!line.length || [line hasPrefix:@"//"]) continue;
        if (line.length > 4096) return nil;
        NSTextCheckingResult *m = [definition firstMatchInString:line options:0 range:NSMakeRange(0, line.length)];
        if (!m || m.range.length != line.length) return nil;
        NSString *type = [line substringWithRange:[m rangeAtIndex:1]];
        NSString *name = [line substringWithRange:[m rangeAtIndex:2]];
        NSString *expr = [line substringWithRange:[m rangeAtIndex:3]];
        if ([seen containsObject:name]) return nil;
        [seen addObject:name];
        if ([expr hasPrefix:@"const()[name = "]) {
            NSRange split = [expr rangeOfString:@", val = "];
            if (!split.length || ![expr hasSuffix:@"]"] || NSMaxRange(split) >= expr.length-1) return nil;
            NSString *v = [expr substringWithRange:NSMakeRange(NSMaxRange(split), expr.length-1-NSMaxRange(split))];
            if (v.length > 256) return nil;
            NSString *value = inlineConstant(type, v);
            if (!value) return nil;
            values[name] = value;
            continue;
        }
        if ([expr hasPrefix:@"constexpr_blockwise_shift_scale("]) {
            values[name] = [name stringByAppendingString:@"0"];
            continue;
        }
        NSRange attr = [expr rangeOfString:@")[name = "];
        if (attr.length) {
            NSString *annotation = [expr substringFromIndex:NSMaxRange(attr)];
            if (![annotation hasPrefix:@"tensor<string, []>(\""] || ![annotation hasSuffix:@"\")]"] ||
                [annotation componentsSeparatedByString:@"\""].count != 3) return nil;
            expr = [expr substringToIndex:attr.location+1];
        }
        NSMutableString *body = [expr mutableCopy];
        NSArray *refs = [reference matchesInString:expr options:0 range:NSMakeRange(0, expr.length)];
        for (NSTextCheckingResult *ref in refs.reverseObjectEnumerator) {
            NSString *v = values[[expr substringWithRange:ref.range]];
            if (v) [body replaceCharactersInRange:ref.range withString:v];
            if (body.length > 4096) return nil;
        }
        if (!ops.count)
            [body replaceOccurrencesOfString:@"(input=" withString:@"(input = " options:0 range:NSMakeRange(0, body.length)];
        if (ops.count == 1) {
            NSArray *args = [body componentsSeparatedByString:@", axes = "];
            if (args.count != 2 || ![body hasPrefix:@"expand_dims(x = "] || ![body hasSuffix:@")"]) return nil;
            NSString *axes = args[1];
            body = [NSMutableString stringWithFormat:@"expand_dims(axes = %@, %@)",
                [axes substringToIndex:axes.length-1], [args[0] substringFromIndex:12]];
        }
        if (ops.count == 6) rgb = name;
        // The compiler folds the redundant FP16 cast into the RGB concat.
        if (ops.count == 7 && rgb && [body isEqual:
            [NSString stringWithFormat:@"cast(dtype = string(\"fp16\"), x = %@)", rgb]]) {
            NSString *prefix = [NSString stringWithFormat:@"%@ %@ = concat(", type, rgb];
            NSString *previous = ops.lastObject;
            if (![type hasPrefix:@"tensor<fp16, "] || ![previous hasPrefix:prefix]) return nil;
            ops[6] = [NSString stringWithFormat:@"%@ %@ = concat(%@", type, name,
                      [previous substringFromIndex:prefix.length]];
            rgb = nil;
            continue;
        }
        if ([outputs containsObject:name]) name = [name stringByAppendingString:@"_ane"];
        [ops addObject:[NSString stringWithFormat:@"%@ %@ = %@", type, name, body]];
    }
    if (!ops.count || ops.count > 2048 || rgb) return nil;
    NSMutableArray *lines = [NSMutableArray arrayWithObjects:a[0], a[1], a[2], entry, nil];
    [lines addObjectsFromArray:ops];
    [lines addObject:result];
    [lines addObject:@"}"];
    return [lines copy];
}

NSArray<NSString *> *MuyuLowerImageSource(NSData *source, NSData *weights, NSDictionary **constants) {
    NSDictionary *decoded = decodeBlockwise(source, weights, YES, NO, nil);
    if (!constants || !decoded || !convolutionBindings(source, decoded)) return nil;
    NSArray *lines = sourceLines(source);
    if (!lines) return nil;
    NSMutableDictionary *bound = [NSMutableDictionary dictionary];
    for (NSString *name in decoded)
        bound[[name stringByAppendingString:@"0"]] = decoded[name];
    *constants = [bound copy];
    return lines;
}

BOOL MuyuImageOperationsMatch(NSData *source, NSData *clone) {
    if (!clone.length || clone.length > 1048576) return NO;
    NSArray<NSString *> *a = sourceLines(source);
    NSArray<NSString *> *b = [[[NSString alloc] initWithData:clone encoding:NSASCIIStringEncoding]
                              componentsSeparatedByString:@"\n"];
    if (!a || b.count < 10 || b.count > 2054 || ![b[0] isEqual:@"program(1.3)"] ||
        ![a[3] isEqual:b[3]] || ![a[a.count-2] isEqual:b[b.count-2]]) return NO;
    NSArray *ops = [a subarrayWithRange:NSMakeRange(4, a.count-6)];
    NSUInteger j = 0;
    for (NSUInteger i = 4; i + 2 < b.count; ++i) {
        NSString *line = [b[i] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        NSRange end = [line rangeOfString:@")["];
        if (!end.length || line.length > 4096) return NO;
        NSString *op = [line substringToIndex:end.location+1];
        if ([op containsString:@" = constexpr_blockwise_shift_scale("]) continue;
        if (j >= ops.count || ![op isEqual:ops[j++]]) return NO;
    }
    return j && j == ops.count;
}

// Each tile carries its own halo. Padding applies at the image boundary only.
// Explicit padding avoids the asymmetric SAME_UPPER convention for even inputs.
NSData *MuyuTiledConv(NSData *input, unsigned height, unsigned width, MuyuQuantizedTensor *weight,
                      MuyuQuantizedTensor *bias, unsigned stride, unsigned pad, unsigned groups, BOOL relu,
                      MuyuNpuBatch **batch, NSError **error) {
    NSArray *dims = weight.shape;
    if (dims.count != 4 || bias.shape.count != 1 || ![dims[0] isEqual:bias.shape[0]] ||
        ![dims[2] isEqual:dims[3]] || !height || !width || height > 4096 || width > 4096 ||
        (stride != 1 && stride != 2))
        return nil;
    unsigned n = [dims[0] unsignedIntValue], c = [dims[1] unsignedIntValue], k = [dims[2] unsignedIntValue];
    if ((k != 1 && k != 3) || pad > k / 2 || height + 2 * pad < k || width + 2 * pad < k || !n || n > 1024 ||
        !groups || groups > n || n % groups || !c || c > 4096 / (k * k) ||
        input.length != 2ull * c * groups * height * width || input.length > 64 * 1024 * 1024 ||
        weight.values.length != 2ull * n * c * k * k || bias.values.length != 2 * n)
        return nil;
    unsigned oh = (height + 2 * pad - k) / stride + 1, ow = (width + 2 * pad - k) / stride + 1;
    if (2ull * n * oh * ow > 64 * 1024 * 1024)
        return nil;
    NSMutableData *result = [NSMutableData dataWithLength:2ull * n * oh * ow];
    const uint8_t *src = input.bytes;
    uint8_t *dst = result.mutableBytes;
    MuyuSpatialStage stage = {.kernel = k, .patchFlags = stride == 2 ? MUYU_PATCH_STRIDE2 : 0};
    // Fit each input halo, expanded patch matrix and output plane within
    // the dense graph bounds. Balance columns to avoid thin right edges.
    unsigned maxWidth = (64 - k) / stride + 1;
    unsigned columns = (ow + maxWidth - 1) / maxWidth;
    unsigned tw = (ow + columns - 1) / columns;
    unsigned iw = (tw - 1) * stride + k;
    unsigned maxHeight = MIN(256u, 8192u / iw);
    maxHeight = MIN(maxHeight, (iw > 32 ? 32768u : 65536u) / c);
    unsigned outputs = n / groups;
    unsigned th = (maxHeight - k) / stride + 1;
    th = MIN(th, (tw > 32 ? 32768u : 65536u) / outputs);
    th = MIN(th, 4194304u / (tw * c * k * k));
    // Full 64-row HMX tiles avoid wasting lanes in every interior band.
    unsigned quantum = 64u / (tw & -tw);
    if (th >= quantum)
        th -= th % quantum;
    for (unsigned group = 0; group < groups; ++group) {
        NSRange wr = NSMakeRange(group * outputs * c * k * k * 2, outputs * c * k * k * 2);
        NSData *matrix = groups == 1 ? weight.values : [weight.values subdataWithRange:wr];
        NSData *offset = groups == 1
                             ? bias.values
                             : [bias.values subdataWithRange:NSMakeRange(group * outputs * 2, outputs * 2)];
        NSMutableDictionary *plans = [NSMutableDictionary dictionary];
        for (unsigned y = 0; y < oh; y += th) {
            for (unsigned x = 0; x < ow; x += tw) {
                unsigned rows = MIN(th, oh - y), cols = MIN(tw, ow - x);
                unsigned h = (rows - 1) * stride + k, w = (cols - 1) * stride + k;
                NSNumber *key = @(h * 128 + w);
                MuyuDensePair *pair = plans[key];
                if (!pair) {
                    pair = [[MuyuDensePair alloc] initWithHeight:h
                                                           width:w
                                                          stages:&stage
                                                          widths:@[ @(c), @(outputs) ]
                                                        reluMask:relu
                                                           error:error];
                    if (![pair setWeightData:@[ matrix, offset ] error:error] || pair.outputHeight != rows ||
                        pair.outputWidth != cols)
                        return nil;
                    plans[key] = pair;
                }
                NSMutableData *tile = [[NSMutableData alloc] initWithLength:2 * w * h * c];
                unsigned left = x * stride < pad ? pad - x * stride : 0;
                unsigned col = x * stride + left - pad;
                unsigned copy = MIN(w - left, width - col);
                for (unsigned j = 0; j < h; ++j) {
                    unsigned row = y * stride + j - pad;
                    if (row >= height)
                        continue;
                    uint8_t *line = (uint8_t *)tile.mutableBytes + 2 * (j * w + left) * c;
                    const uint8_t *start = src + 2 * ((row * width + col) * groups + group) * c;
                    if (groups == 1)
                        memcpy(line, start, 2 * copy * c);
                    else
                        for (unsigned i = 0; i < copy; ++i)
                            memcpy(line + 2 * i * c, start + 2 * i * groups * c, 2 * c);
                }
                NSError *local = nil;
                BOOL ok = NO;
                @autoreleasepool {
                    pair.useImageBatch = YES;
                    NSData *output = [pair evaluatePacked:tile batch:batch error:&local];
                    ok = output != nil;
                    if (ok)
                        for (unsigned j = 0; j < rows; ++j) {
                            const uint8_t *line = (const uint8_t *)output.bytes + 2 * j * cols * outputs;
                            uint8_t *start = dst + 2 * (((y + j) * ow + x) * n + group * outputs);
                            if (groups == 1)
                                memcpy(start, line, 2 * cols * n);
                            else
                                for (unsigned i = 0; i < cols; ++i)
                                    memcpy(start + 2 * i * n, line + 2 * i * outputs, 2 * outputs);
                        }
                }
                if (!ok) {
                    if (error)
                        *error = local;
                    return nil;
                }
            }
        }
    }
    return result;
}

#include <CommonCrypto/CommonDigest.h>

// This execution plan is specific to a reviewed sequence graph and constant
// layout. Reject other revisions before binding any specialized operations.
BOOL MuyuSequenceAssetMatches(NSData *data, const char *hex) {
    if (!data.length || data.length > 16 * 1024 * 1024) return NO;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.bytes, (CC_LONG)data.length, digest);
    const char *digits = "0123456789abcdef";
    for (unsigned i = 0; i < sizeof(digest); ++i)
        if (hex[i*2] != digits[digest[i] >> 4] || hex[i*2+1] != digits[digest[i] & 15]) return NO;
    return YES;
}

// The Chinese/Japanese Espresso stem stores float biases, one float
// convolution and ten byte kernels with per-output min and max vectors.
// Both hashes bind the graph, blob indices and OIHW layout together.
NSArray<MuyuQuantizedTensor *> *MuyuDecodeCJStem(NSData *net, NSData *blob) {
    if (!MuyuSequenceAssetMatches(net,"f8e0b998039712cc6f83c08fc77a72d1f2242309d39598ad9022f8d150544402") ||
        !MuyuSequenceAssetMatches(blob,"ee81d45ef0d99fc3bebc4318f76c00b8c96370f2afdfd3c7f6b24ce828b359b8")) return nil;
    const uint8_t *bytes = blob.bytes;
    uint64_t count;
    memcpy(&count,bytes,8);
    if (count < 64 || count > (blob.length-8)/16) return nil;
    size_t offset = 8 + 16*count;
    NSData *records[64];
    for (unsigned i=0; i<64; ++i) {
        uint64_t header[2];
        memcpy(header,bytes+8+16*i,16);
        if (header[0] != i || header[1] > blob.length-offset) return nil;
        records[i] = [blob subdataWithRange:NSMakeRange(offset,header[1])];
        offset += header[1];
    }
    const unsigned channels[] = {1,24,24,48,48,96,96,96,192,192,192,192};
    NSMutableArray *layers = [NSMutableArray array];
    for (unsigned i=0; i<11; ++i) {
        unsigned c=channels[i], n=channels[i+1], k=i==10 ? 2 : 3, depth=c*k*k;
        unsigned b=i ? 6*i-1 : 1;
        if (records[b].length != 4*n || records[b+2].length != (i ? 1 : 4)*n*depth ||
            (i && records[b+4].length != 8*n)) return nil;
        const float *bias=records[b].bytes, *ranges=i ? records[b+4].bytes : NULL;
        const uint8_t *codes=records[b+2].bytes;
        NSMutableData *kernel=[NSMutableData dataWithLength:2*n*depth];
        NSMutableData *offsets=[NSMutableData dataWithLength:2*n];
        _Float16 *w=kernel.mutableBytes, *v=offsets.mutableBytes;
        for (unsigned o=0; o<n; ++o) {
            v[o]=bias[o];
            float scale=i ? -ranges[o]/128 : 0;
            if (i && (!(scale>0) || fabsf(ranges[n+o]-127*scale)>1e-6f)) return nil;
            for (unsigned j=o*depth; j<(o+1)*depth; ++j)
                w[j]=i ? (codes[j]-128)*scale : ((const float *)codes)[j];
        }
        [layers addObject:[[MuyuQuantizedTensor alloc] initWithShape:@[@(n),@(c),@(k),@(k)]
            values:kernel codes:nil zeros:nil scales:nil]];
        [layers addObject:[[MuyuQuantizedTensor alloc] initWithShape:@[@(n)]
            values:offsets codes:nil zeros:nil scales:nil]];
    }
    return layers;
}
