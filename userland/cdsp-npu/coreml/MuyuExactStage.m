// SPDX-License-Identifier: BSD-2-Clause-Patent
// Link into the application that loads models made by exact_pipeline.py.
// Only splitting, reconstruction and nonlinear operations run here.
// All dot products are standard Core ML convolutions in the pipeline.
#import <CoreML/CoreML.h>
#include <math.h>
#include "../src/muyu_half_dot.h"
#ifdef MUYU_EXACT_PROFILE
#include <stdatomic.h>
#include <time.h>

static _Atomic uint64_t splits, joins, stageNs;
void MuyuExactProfile(uint64_t *splitCount, uint64_t *joinCount, uint64_t *elapsed) {
    *splitCount = atomic_load(&splits);
    *joinCount = atomic_load(&joins);
    *elapsed = atomic_load(&stageNs);
}
#endif

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

// Unpack only after validating the complete dot range. Invalid vector
// lanes are masked out before shifting and cause the whole result to fail.
static BOOL accumulate(int64_t *restrict dst, const float *restrict src, unsigned n, unsigned shift) {
    unsigned j=0;
#if defined(__ARM_NEON)
    uint32x4_t valid = vdupq_n_u32(UINT32_MAX);
    int64x2_t amount = vdupq_n_s64(shift);
    for (; j+4<=n; j+=4) {
        float32x4_t v = vld1q_f32(src+j);
        int32x4_t q = vcvtq_s32_f32(v);
        uint32x4_t ok = vandq_u32(vcleq_f32(vabsq_f32(v),vdupq_n_f32(2048)),vceqq_f32(v,vcvtq_f32_s32(q)));
        valid = vandq_u32(valid,ok);
        q = vandq_s32(q,vreinterpretq_s32_u32(ok));
        int64x2_t a = vshlq_s64(vmovl_s32(vget_low_s32(q)),amount);
        int64x2_t b = vshlq_s64(vmovl_high_s32(q),amount);
        vst1q_s64(dst+j, vaddq_s64(vld1q_s64(dst+j),a));
        vst1q_s64(dst+j+2, vaddq_s64(vld1q_s64(dst+j+2),b));
    }
    if (vminvq_u32(valid)!=UINT32_MAX) return NO;
#endif
    for (;j<n;++j) {
        float v=src[j];
        if (!(fabsf(v)<=2048) || v!=truncf(v)) return NO;
        dst[j] += (int64_t)v*(INT64_C(1)<<shift);
    }
    return YES;
}

static void extractDigit(float *restrict dst, const int64_t *restrict src, unsigned n,
                         unsigned scale, unsigned radix) {
    for (unsigned j=0; j<n; ++j)
        dst[j] = (int)((src[j]>>scale)&(radix-1))-(int)(radix/2);
}

typedef enum { Linear, Relu, Gelu, TanhGelu, SigmoidGelu, Softmax } Activation;

static id failure(NSError **error, NSString *message) {
    if (error) *error = [NSError errorWithDomain:@"org.muyu.ExactStage" code:1
        userInfo:@{NSLocalizedDescriptionKey:message}];
    return nil;
}

static BOOL dimension(NSNumber *n, int lo, int hi) {
    return [n isKindOfClass:NSNumber.class] && [n isEqual:@(n.intValue)] && n.intValue >= lo && n.intValue <= hi;
}

static NSArray *strides(NSArray<NSNumber *> *shape) {
    NSMutableArray *result = [NSMutableArray array];
    NSUInteger step = 1;
    for (NSNumber *n in shape.reverseObjectEnumerator) {
        [result insertObject:@(step) atIndex:0];
        step *= n.unsignedIntegerValue;
    }
    return result;
}

// Core ML is free to supply a strided surface, including row padding.
static BOOL readFloats(MLMultiArray *x, MLMultiArrayConstraint *spec, BOOL (^consume)(const float *)) {
    // coremltools widens FP16 arguments to FP32 before entering MLModel.
    // The split stage explicitly rounds those values at the FP16 boundary.
    if (![x.shape isEqual:spec.shape] || (x.dataType != spec.dataType &&
        !(spec.dataType == MLMultiArrayDataTypeFloat16 && x.dataType == MLMultiArrayDataTypeFloat32)))
        return NO;
    NSArray *layout = strides(x.shape);
    if (x.dataType != MLMultiArrayDataTypeFloat32 || ![x.strides isEqual:layout]) {
        MLMultiArray *flat = [[MLMultiArray alloc] initWithShape:x.shape dataType:MLMultiArrayDataTypeFloat32
                                                        strides:layout];
        if (!flat) return NO;
        [x transferToMultiArray:flat];
        x = flat;
    }
    __block BOOL ok = NO;
    [x getBytesWithHandler:^(const void *p, NSInteger bytes) {
        ok = p && !((uintptr_t)p & 3) && bytes >= 4*x.count && [x.strides isEqual:layout] && consume(p);
    }];
    return ok;
}

static MLMultiArray *makeArray(MLMultiArrayConstraint *spec, BOOL (^write)(void *)) {
    NSArray *layout = strides(spec.shape);
    MLMultiArray *v = [[MLMultiArray alloc] initWithShape:spec.shape dataType:spec.dataType strides:layout];
    __block BOOL ok = NO;
    [v getMutableBytesWithHandler:^(void *p, NSInteger bytes, NSArray *actual) {
        unsigned step = spec.dataType == MLMultiArrayDataTypeFloat16 ? 2 : 4;
        ok = p && !((uintptr_t)p & (step-1)) && bytes >= (NSInteger)step*v.count &&
             [layout isEqual:actual] && write(p);
    }];
    return ok ? v : nil;
}

static _Float16 activate(_Float16 x, Activation mode) {
    double a = x;
    switch (mode) {
        case Linear: case Softmax: return x;
        case Relu: return fmax(a,0);
        case Gelu: return 0.5*a*erfc(-a*0.70710678118654752440);
        case TanhGelu: return 0.5*a*(1+tanh(0.79788456080286535588*(a+0.044715*a*a*a)));
        case SigmoidGelu: {
            double t = exp(-1.702*fabs(a));
            return a < 0 ? a*t/(1+t) : a/(1+t);
        }
    }
}

static void normalize(_Float16 *p, unsigned cols) {
    double peak = p[0], sum = 0;
    double values[1024];
    for (unsigned i=1; i<cols; ++i) peak = fmax(peak,p[i]);
    for (unsigned i=0; i<cols; ++i) {
        values[i] = exp((double)p[i]-peak);
        sum += values[i];
    }
    for (unsigned i=0; i<cols; ++i) p[i] = values[i]/sum;
}

@interface MuyuExactStage : NSObject <MLCustomModel>
@end

@implementation MuyuExactStage {
    BOOL _join;
    NSString *_name;
    MLMultiArrayConstraint *_spec;
    NSDictionary<NSString *,MLFeatureDescription *> *_parts;
    NSArray<NSString *> *_keys;
    unsigned _height, _width, _halo, _bits, _channels, _pixels;
    int _power;
    Activation _act;
    NSData *_bias;
}

- (instancetype)initWithModelDescription:(MLModelDescription *)desc
                      parameterDictionary:(NSDictionary *)args error:(NSError **)error {
    if (!(self=[super init])) return nil;
    if (!dimension(args[@"bits"],2,12) || !dimension(args[@"join"],0,1) ||
        !dimension(args[@"h"],1,256) || !dimension(args[@"w"],1,64) ||
        !dimension(args[@"offset"],0,2)) return failure(error,@"Invalid projection parameters.");
    _height = [args[@"h"] unsignedIntValue];
    _width = [args[@"w"] unsignedIntValue];
    _bits = [args[@"bits"] unsignedIntValue];
    _join = [args[@"join"] boolValue];
    _halo = [args[@"offset"] unsignedIntValue];
    if (_halo == 1 || _height <= _halo || _width <= _halo || _height*_width > 8192 ||
        args.count != (_join ? 8 : 5))
        return failure(error,@"Invalid convolution geometry.");
    NSDictionary *edge = _join ? desc.outputDescriptionsByName : desc.inputDescriptionsByName;
    _parts = _join ? desc.inputDescriptionsByName : desc.outputDescriptionsByName;
    if (edge.count != 1 || !_parts.count || _parts.count > 16)
        return failure(error,@"Invalid projection edges.");
    _keys = [_parts.allKeys sortedArrayUsingSelector:@selector(compare:)];
    _name = edge.allKeys.firstObject;
    _spec = [edge[_name] multiArrayConstraint];
    unsigned pad = _join ? _halo : 0;
    _pixels = (_height-pad)*(_width-pad);
    NSArray *shape = _spec.shape;
    if ((_spec.dataType != MLMultiArrayDataTypeFloat16 && _spec.dataType != MLMultiArrayDataTypeFloat32) ||
        shape.count != (_halo ? 4 : 2) || !dimension(shape[1],1,1024))
        return failure(error,@"Invalid endpoint type or dimensions.");
    _channels = [shape[1] unsignedIntValue];
    NSArray *expected = _halo ? @[@1,@(_channels),@(_height-pad),@(_width-pad)] : @[@(_pixels),@(_channels)];
    if (![shape isEqual:expected] || _pixels*_channels > 1048576)
        return failure(error,@"Projection shape mismatch.");
    unsigned digits = 40/_bits+1;
    for (unsigned i=0; i<_keys.count; ++i) {
        MLMultiArrayConstraint *part = _parts[_keys[i]].multiArrayConstraint;
        unsigned count = (digits+_keys.count-1-i)/_keys.count;
        if (!count || count*_height>256 || count*_height*_width>8192 ||
            count*_height*_channels > (_width > 32 ? 32768u : 65536u) ||
            part.dataType != MLMultiArrayDataTypeFloat32 ||
            ![part.shape isEqual:@[@(_channels),@(count*_height-pad),@(_width-pad)]])
            return failure(error,@"Invalid digit plane layout.");
    }
    if (_join) {
        NSDictionary *modes = @{@"none":@(Linear),@"relu":@(Relu),@"EXACT":@(Gelu),
            @"TANH_APPROXIMATION":@(TanhGelu),@"SIGMOID_APPROXIMATION":@(SigmoidGelu),@"softmax":@(Softmax)};
        NSString *activation = args[@"activation"];
        NSNumber *mode = [activation isKindOfClass:NSString.class] ? modes[activation] : nil;
        if (!mode || (_halo && mode.unsignedIntValue != Linear) || !dimension(args[@"power"],-24,15) ||
            ![args[@"bias"] isKindOfClass:NSData.class] || [args[@"bias"] length]!=2*_channels)
            return failure(error,@"Invalid projection epilogue.");
        _power = [args[@"power"] intValue];
        _bias = [args[@"bias"] copy];
        _act = mode.unsignedIntValue;
    }
    return self;
}

// A finite binary16 is an integer multiple of 2^-24. Adding a fixed
// midpoint per radix digit propagates carries once before extraction.
- (NSDictionary *)split:(MLMultiArray *)x {
    unsigned digits = 40/_bits+1, radix = 1u<<_bits;
    int64_t midpoint = ((INT64_C(1)<<(_bits*digits))-1)/(radix-1)*(radix/2);
    __attribute__((objc_precise_lifetime)) NSMutableData *storage =
        [NSMutableData dataWithLength:8*_pixels*_channels];
    int64_t *codes = storage.mutableBytes;
    if (!readFloats(x,_spec,^BOOL(const float *src) {
        for (unsigned c=0; c<self->_channels; ++c) {
            for (unsigned j=0; j<self->_pixels; ++j) {
                unsigned dest = c*self->_pixels+j;
                float value = src[self->_halo ? dest : j*self->_channels+c];
                if (!isfinite(value) || fabsf(value)>=65520) return NO;
                codes[dest] = (int64_t)((double)(_Float16)value * 16777216.0)+midpoint;
            }
        }
        return YES;
    })) return nil;
    NSMutableDictionary *outputs = [NSMutableDictionary dictionary];
    unsigned shift = 0;
    for (NSString *key in _keys) {
        MLMultiArrayConstraint *spec = _parts[key].multiArrayConstraint;
        unsigned planes = [spec.shape[1] unsignedIntValue]/_height;
        MLMultiArray *v = makeArray(spec,^BOOL(void *raw) {
            float *dst = raw;
            for (unsigned c=0;c<self->_channels;++c) {
                const int64_t *in = codes+c*self->_pixels;
                for (unsigned d=0; d<planes; ++d) {
                    unsigned scale = shift+d*self->_bits;
                    extractDigit(dst,in,self->_pixels,scale,radix);
                    dst += self->_pixels;
                }
            }
            return YES;
        });
        if (!v) return nil;
        outputs[key] = v;
        shift += planes*_bits;
    }
    return outputs;
}

- (MLMultiArray *)join:(id<MLFeatureProvider>)input {
    unsigned width = _width-_halo;
    __attribute__((objc_precise_lifetime)) NSMutableData *storage =
        [NSMutableData dataWithLength:8*_channels*_pixels];
    int64_t *sums = storage.mutableBytes;
    unsigned shift = 0;
    for (NSString *key in _keys) {
        MLMultiArrayConstraint *spec = _parts[key].multiArrayConstraint;
        unsigned pitch = [spec.shape[1] unsignedIntValue]*width;
        unsigned planes = ([spec.shape[1] unsignedIntValue]+_halo)/_height;
        if (!readFloats([input featureValueForName:key].multiArrayValue,spec,^BOOL(const float *data) {
            for (unsigned c=0;c<self->_channels;++c) {
                int64_t *dst = sums+c*self->_pixels;
                for (unsigned d=0;d<planes;++d) {
                    // A valid 3x3 output has two cross-plane rows. Skip them.
                    const float *src = data + c*pitch + d*self->_height*width;
                    if (!accumulate(dst,src,self->_pixels,shift+d*self->_bits)) return NO;
                }
            }
            return YES;
        })) return nil;
        shift += planes*_bits;
    }
    unsigned count = _channels*_pixels;
    NSMutableData *result = [NSMutableData dataWithLength:2*count];
    _Float16 *out = result.mutableBytes;
    // The same Q48 final rounding as the HMX graph handles widely
    // separated exponents without an intermediate rounding to double.
    __int128 scale = (__int128)1 << (_power+24);
    for (unsigned c=0;c<_channels;++c) {
        uint16_t bias;
        uint64_t units;
        memcpy(&bias,(const uint8_t *)_bias.bytes+2*c,2);
        if (half_units(bias,&units)) return nil;
        __int128 add = (__int128)units << 24;
        if (bias & 0x8000) add = -add;
        for (unsigned j=0; j<_pixels; ++j) {
            unsigned idx = c*_pixels+j;
            uint16_t bits = round_dot(scale*sums[idx]+add);
            if ((bits & 0x7c00) == 0x7c00) return nil;
            _Float16 v;
            memcpy(&v,&bits,2);
            out[_halo ? idx : j*_channels+c] = activate(v,_act);
        }
    }
    if (_act == Softmax)
        for (unsigned j=0;j<_pixels;++j) normalize(out+j*_channels,_channels);
    return makeArray(_spec,^BOOL(void *ptr) {
        if (self->_spec.dataType == MLMultiArrayDataTypeFloat16) memcpy(ptr,result.bytes,2*count);
        else for (unsigned i=0;i<count;++i) ((float *)ptr)[i] = out[i];
        return YES;
    });
}

- (id<MLFeatureProvider>)predictionFromFeatures:(id<MLFeatureProvider>)input
                                      options:(MLPredictionOptions *)options error:(NSError **)error {
    (void)options;
#ifdef MUYU_EXACT_PROFILE
    uint64_t begin = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
#endif
    NSDictionary *values = nil;
    if (_join) {
        MLMultiArray *v = [self join:input];
        if (v) values = @{_name:v};
    } else {
        values = [self split:[input featureValueForName:_name].multiArrayValue];
    }
    if (!values) return failure(error,@"Invalid tensor, nonintegral partial product or FP16 overflow.");
    id result = [[MLDictionaryFeatureProvider alloc] initWithDictionary:values error:error];
#ifdef MUYU_EXACT_PROFILE
    if (result) {
        atomic_fetch_add(_join ? &joins : &splits, 1);
        atomic_fetch_add(&stageNs,clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW)-begin);
    }
#endif
    return result;
}
@end
