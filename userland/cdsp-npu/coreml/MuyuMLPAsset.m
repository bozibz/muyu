// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuMLPAsset.h"
#import <CoreML/CoreML.h>
#include "../src/muyu_dense3_reference.h"

// Core ML Model, FeatureTypes and NeuralNetwork protobufs. A small
// writer suffices for the two bounded graphs, including submodels whose
// weights are embedded directly in the MLModelAsset specification.
static void varint(NSMutableData *out, uint64_t v) {
    uint8_t bytes[10];
    unsigned n = 0;
    while (v > 127) {
        bytes[n++] = (uint8_t)(v | 128);
        v >>= 7;
    }
    bytes[n++] = (uint8_t)v;
    [out appendBytes:bytes length:n];
}
static void number(NSMutableData *out, unsigned key, uint64_t v) {
    varint(out, key << 3);
    varint(out, v);
}
static void field(NSMutableData *out, unsigned key, NSData *v) {
    varint(out, (key << 3) | 2);
    varint(out, v.length);
    [out appendData:v];
}
static void stringField(NSMutableData *out, unsigned key, NSString *v) {
    field(out, key, [v dataUsingEncoding:NSUTF8StringEncoding]);
}

static NSData *feature(NSString *name, NSArray<NSNumber *> *shape, MLMultiArrayDataType type) {
    NSMutableData *array = [NSMutableData data], *description = [NSMutableData data], *f = [NSMutableData data];
    for (NSNumber *axis in shape)
        number(array, 1, axis.unsignedIntValue);
    number(array, 2, type);
    field(description, 5, array);
    stringField(f, 1, name);
    field(f, 3, description);
    return f;
}
static NSData *model(unsigned version, NSData *in, NSData *out, unsigned kind, NSData *body) {
    NSMutableData *d = [NSMutableData data], *m = [NSMutableData data];
    field(d, 1, in);
    field(d, 10, out);
    number(m, 1, version);
    field(m, 2, d);
    field(m, kind, body);
    return m;
}
static void layer(NSMutableData *net, NSString *x, NSString *y, unsigned op, NSData *params) {
    NSMutableData *l = [NSMutableData data];
    stringField(l, 1, y);
    stringField(l, 2, x);
    stringField(l, 3, y);
    field(l, op, params);
    field(net, 1, l);
}
static void coefficients(NSMutableData *params, unsigned key, NSData *half) {
    NSMutableData *w = [NSMutableData data];
    field(w, 2, half);
    field(params, key, w);
}

static NSData *nativeNetwork(NSString *x, NSString *y, NSArray<NSData *> *weights) {
    NSMutableData *net = [NSMutableData data];
    for (unsigned i = 0; i < 3; ++i) {
        NSString *z = i == 2 ? y : [NSString stringWithFormat:@"mxp_fc%u", i];
        NSMutableData *params = [NSMutableData data];
        number(params, 1, 256);
        number(params, 2, i == 2 ? 128 : 256);
        coefficients(params, 20, weights[2 * i]);
        layer(net, x, z, 140, params);
        if (i != 2) {
            x = [NSString stringWithFormat:@"mxp_relu%u", i];
            NSMutableData *activation = [NSMutableData data];
            field(activation, 10, NSData.data);
            layer(net, z, x, 130, activation);
        }
    }
    number(net, 5, 1); // EXACT_ARRAY_MAPPING, keep both matrices rank two
    number(net, 6, 1);
    return net;
}

// In a stricter backup graph each weight is an integer with |w|<=3.
// 256*3*2 <= 2048 bounds the absolute sum of every two-bit digit.
// A finite binary16 uses 21 balanced digits. Stack them in 42x32.
static NSData *transform(NSData *x, NSData *y, NSString *activation, NSData *bias) {
    NSMutableData *custom = [NSMutableData data];
    stringField(custom, 10, @"MuyuExactStage");
    NSMutableDictionary *values =
        [@{@"bits" : @2,
           @"h" : @2,
           @"w" : @32,
           @"offset" : @0,
           @"join" : @(bias != nil)} mutableCopy];
    if (bias) [values addEntriesFromDictionary:@{@"power" : @(-5), @"activation" : activation, @"bias" : bias}];
    for (NSString *key in [values.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
        id value = values[key];
        NSMutableData *item = [NSMutableData data], *param = [NSMutableData data];
        if ([value isKindOfClass:NSString.class])
            stringField(param, 20, value);
        else if ([value isKindOfClass:NSData.class])
            field(param, 60, value);
        else
            number(param, 30, (uint64_t)[value longLongValue]);
        stringField(item, 1, key);
        field(item, 2, param);
        field(custom, 30, item);
    }
    return model(7, x, y, 555, custom);
}
static NSData *splitNetwork(NSData *x, NSData *y, NSArray<NSData *> *weights) {
    NSMutableData *pipeline = [NSMutableData data];
    for (unsigned i = 0; i < 3; ++i) {
        unsigned n = i == 2 ? 128 : 256;
        NSString *src = [NSString stringWithFormat:@"mxp_a%u_00", i];
        NSString *dst = [NSString stringWithFormat:@"mxp_r%u_00", i];
        NSData *input = feature(src, @[ @256, @42, @32 ], MLMultiArrayDataTypeFloat32);
        NSData *output = feature(dst, @[ @(n), @42, @32 ], MLMultiArrayDataTypeFloat32);
        field(pipeline, 1, transform(x, input, nil, nil));
        NSMutableData *net = [NSMutableData data], *conv = [NSMutableData data];
        number(conv, 1, n);
        number(conv, 2, 256);
        number(conv, 10, 1);
        for (unsigned k = 20; k <= 40; k += 10) {
            number(conv, k, 1);
            number(conv, k, 1);
        }
        field(conv, 50, NSData.data);
        NSMutableData *normalized = [weights[2 * i] mutableCopy];
        _Float16 *v = normalized.mutableBytes;
        for (unsigned j = 0; j < n * 256; ++j)
            v[j] *= 32;
        coefficients(conv, 90, normalized);
        layer(net, src, dst, 100, conv);
        field(pipeline, 1, model(2, input, output, 500, net));
        x = i == 2 ? y
                   : feature([NSString stringWithFormat:@"mxp_h%u", i], @[ @64, @256 ],
                             MLMultiArrayDataTypeFloat16);
        field(pipeline, 1, transform(output, x, i == 2 ? @"none" : @"relu", weights[2 * i + 1]));
    }
    return pipeline;
}

NSData *MuyuMLPAsset(NSString *source, NSString *target, NSArray<NSData *> *weights, BOOL split) {
    if (weights.count != 6 || !source.length || !target.length || [source isEqual:target] ||
        [source hasPrefix:@"mxp_"] || [target hasPrefix:@"mxp_"])
        return nil;
    MuyuDense3Layer layers[3];
    for (unsigned i = 0; i < 3; ++i) {
        NSData *w = weights[2 * i], *b = weights[2 * i + 1];
        if ((w.length | b.length) & 1) return nil;
        layers[i] = (MuyuDense3Layer){w.bytes, b.bytes, w.length / 2, b.length / 2};
    }
    MuyuDense3Plan *verified = dense3_prepare(layers);
    if (!verified) return nil;
    free(verified);
    NSData *x = feature(source, @[ @64, @256 ], MLMultiArrayDataTypeFloat16);
    NSData *y = feature(target, @[ @64, @128 ], MLMultiArrayDataTypeFloat16);
    return split ? model(7, x, y, 202, splitNetwork(x, y, weights))
                 : model(7, x, y, 500, nativeNetwork(source, target, weights));
}

// Preserve a validated MIL 1.0 main function as an ML Program. The
// original weight blob is bound separately by the Core ML asset loader.
static NSData *entry(NSString *key, NSData *value) {
    NSMutableData *v = [NSMutableData data];
    stringField(v, 1, key);
    field(v, 2, value);
    return v;
}

static NSData *tensorType(unsigned dtype, NSArray<NSNumber *> *shape) {
    NSMutableData *tensor = [NSMutableData data], *type = [NSMutableData data];
    number(tensor, 1, dtype);
    if (shape.count) number(tensor, 2, shape.count);
    for (NSNumber *dim in shape) {
        NSMutableData *size = [NSMutableData data], *dimension = [NSMutableData data];
        number(size, 1, dim.unsignedIntValue);
        field(dimension, 1, size);
        field(tensor, 3, dimension);
    }
    field(type, 1, tensor);
    return type;
}

static NSData *literalName(NSString *name) {
    NSMutableData *strings = [NSMutableData data], *tensor = [NSMutableData data];
    NSMutableData *immediate = [NSMutableData data], *value = [NSMutableData data];
    stringField(strings, 1, name);
    field(tensor, 4, strings);
    field(immediate, 1, tensor);
    field(value, 2, tensorType(2, @[])); // scalar STRING
    field(value, 3, immediate);
    return value;
}

NSData *MuyuMLProgramSpec(NSString *source, NSString *target, NSArray<NSDictionary *> *operations) {
    if (!source.length || !target.length || !operations.count) return nil;
    NSMutableData *block = [NSMutableData data];
    stringField(block, 2, target);
    for (NSDictionary *item in operations) {
        NSMutableData *op = [NSMutableData data];
        NSString *name = item[@"name"];
        stringField(op, 1, item[@"op"]);
        NSDictionary *inputs = item[@"inputs"];
        for (NSString *key in [inputs.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
            NSMutableData *binding = [NSMutableData data], *argument = [NSMutableData data];
            stringField(binding, 1, inputs[key]);
            field(argument, 1, binding);
            field(op, 2, entry(key, argument));
        }
        NSData *type = tensorType(10, item[@"shape"]); // FLOAT16
        field(op, 3, entry(name, type));
        field(op, 5, entry(@"name", literalName(name)));
        if (item[@"offset"]) {
            NSMutableData *blob = [NSMutableData data], *value = [NSMutableData data];
            stringField(blob, 1, @"@model_path/weights/weight.bin");
            number(blob, 2, [item[@"offset"] unsignedLongLongValue]);
            field(value, 2, type);
            field(value, 5, blob);
            field(op, 5, entry(@"val", value));
        }
        field(block, 3, op);
    }
    NSMutableData *function = [NSMutableData data], *program = [NSMutableData data];
    field(function, 1, entry(source, tensorType(10, @[ @64, @256 ])));
    stringField(function, 2, @"CoreML6");
    field(function, 3, entry(@"CoreML6", block));
    number(program, 1, 1);
    field(program, 2, entry(@"main", function));
    return model(7, feature(source, @[ @64, @256 ], MLMultiArrayDataTypeFloat16),
                 feature(target, @[ @64, @128 ], MLMultiArrayDataTypeFloat16), 502, program);
}
