// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuDensePair.h"
#include "muyu_npu_graph.h"
#include <math.h>
#include <stdatomic.h>
#ifdef MUYU_DENSE3
#include "muyu_dense3.h"
#include "MuyuOrderedTag.h"
#include <errno.h>
static NSString *dense3Path, *orderedPath;
static BOOL compactOrdered;
static _Atomic uint64_t verified3, rejected3;
#endif

static NSString *modulePath;
static _Atomic uint64_t evaluations, calls;

static BOOL fail(NSError **error, NSString *message) {
    if (error)
        *error = [NSError errorWithDomain:@"org.muyu.DensePair"
                                     code:1
                                 userInfo:@{NSLocalizedDescriptionKey : message}];
    return NO;
}

static unsigned dimension(id value) {
    if (![value isKindOfClass:NSNumber.class])
        return 0;
    double d = [value doubleValue];
    return d >= 1 && d <= 4096 && d == floor(d) ? (unsigned)d : 0;
}

static MuyuNpuGraphOp dense(uint16_t input, uint16_t weights, uint16_t bias, uint16_t output, unsigned k,
                            unsigned n, BOOL relu) {
    return (MuyuNpuGraphOp){.opcode = MUYU_NPU_GOP_GEMM_F16,
                            .flags = MUYU_NPU_OP_FLAG_REQUIRE_HMX | MUYU_NPU_OP_FLAG_TRANSB |
                                     MUYU_NPU_OP_FLAG_HAS_BIAS,
                            .act = relu ? MUYU_NPU_ACT_RELU : MUYU_NPU_ACT_NONE,
                            .n_inputs = 3,
                            .in = {input, weights, bias, MUYU_NPU_GRAPH_UNUSED_TID},
                            .out = output,
                            .params = {1, n, k}};
}

// Each stage adds at most one patch tensor, three GEMM tensors and two pools and one residual tensor.
enum { MaxTensors = 2 + 7 * MuyuDenseLimit, MaxOps = 1 + 5 * MuyuDenseLimit };
typedef struct {
    MuyuNpuBinding bindings[MaxTensors];
    MuyuNpuGraphTensor tensors[MaxTensors];
    MuyuNpuGraphOp ops[MaxOps];
    unsigned count, opCount;
} Plan;

static uint16_t bindTensor(Plan *p, NSData *data, unsigned rows, unsigned cols) {
    unsigned t = p->count++;
    p->bindings[t] = (MuyuNpuBinding){(void *)data.bytes, data.length};
    p->tensors[t] = (MuyuNpuGraphTensor){.dtype = MUYU_NPU_DTYPE_FP16, .ext_idx = t,
        .byte_size = (uint32_t)data.length, .dims = {rows, cols}};
    return t;
}

static uint16_t temporary(Plan *p, NSMutableArray *storage, unsigned rows, unsigned cols) {
    NSMutableData *data = [NSMutableData dataWithLength:2 * rows * cols];
    [storage addObject:data];
    uint16_t t = bindTensor(p, data, rows, cols);
    p->bindings[t].data = data.mutableBytes;
    return t;
}

static MuyuNpuGraphOp spatial(uint16_t input, uint16_t output, unsigned h, unsigned w,
                              unsigned channels, unsigned pool) {
    return (MuyuNpuGraphOp){.opcode = pool ? MUYU_NPU_GOP_POOL : MUYU_NPU_GOP_IM2COL,
                            .n_inputs = 1,
                            .in = {input, MUYU_NPU_GRAPH_UNUSED_TID, MUYU_NPU_GRAPH_UNUSED_TID,
                                   MUYU_NPU_GRAPH_UNUSED_TID},
                            .out = output, .params = {h, w, channels, pool}};
}

@implementation MuyuDensePair {
    NSString *_module;
    NSArray<NSData *> *_weights;
    unsigned _n, _depth, _widths[MuyuDenseLimit + 1];
    uint32_t _reluMask;
    unsigned _channels;
    MuyuSpatialStage _stages[MuyuDenseLimit];
#ifdef MUYU_DENSE3
    NSString *_dense3Module, *_orderedModule;
    MuyuDense3Plan *_dense3;
    BOOL _dense3Disabled, _compactOrdered;
#endif
}

#ifdef MUYU_DENSE3
+ (void)configureDense3Module:(NSString *)path {
    @synchronized(MuyuDensePair.class) {
        dense3Path = path.isAbsolutePath ? [path copy] : nil;
        orderedPath = nil;
        compactOrdered = NO;
    }
}
+ (void)configureOrderedModule:(NSString *)path {
    [self configureOrderedModule:path compact:NO];
}
+ (void)configureOrderedModule:(NSString *)path compact:(BOOL)compact {
    @synchronized(MuyuDensePair.class) {
        orderedPath = path.isAbsolutePath ? [path copy] : nil;
        compactOrdered = orderedPath && compact;
    }
}
+ (uint64_t)dense3Verified {
    return atomic_load(&verified3);
}
+ (uint64_t)dense3Rejected {
    return atomic_load(&rejected3);
}
- (void)dealloc {
    muyu_dense3_free(_dense3);
}
- (BOOL)dense3Eligible {
    return _dense3 && !_dense3Disabled && !self.softmaxInput && !self.useImageBatch;
}
- (BOOL)dense3Ordered {
    return _orderedModule && _dense3 && _rowVector && !self.fp32Surfaces &&
           !self.softmaxInput && !self.useImageBatch;
}
- (BOOL)dense3Compact {
    return self.dense3Ordered && _compactOrdered;
}
- (BOOL)orderedReceiptTag:(char *)tag epoch:(uint64_t)epoch submitter:(uint32_t)pid {
    return self.dense3Ordered && self.dense3Eligible && MuyuOrderedTag(_dense3,epoch,pid,tag);
}

// The row and 8x8 pointwise loaders both supply 64 independent HWC
// vectors. Reject every operation not represented by method 12.
- (BOOL)supportsDense3Shape {
    if (!_dense3Module || _depth != 3 || _reluMask != 3 || _inputHeight * _inputWidth != MuyuDense3Rows ||
        _outputHeight != _inputHeight || _outputWidth != _inputWidth || _widths[0] != 256 ||
        _widths[1] != 256 || _widths[2] != 256 || _widths[3] != 128)
        return NO;
    for (unsigned i = 0; i < 3; ++i) {
        MuyuSpatialStage s = _stages[i];
        if (s.kernel != 1 || s.patchFlags || s.poolAfter || MuyuStageInput(_stages, i) != i || s.skip ||
            s.skipRelu || s.globalPool || s.flattenInputs || s.channelsLast || s.gelu)
            return NO;
    }
    return YES;
}
- (MuyuDense3Plan *)prepareDense3:(NSArray<NSData *> *)weights {
    MuyuDense3Layer layers[3];
    for (unsigned i = 0; i < 3; ++i) {
        NSData *w = weights[2 * i], *b = weights[2 * i + 1];
        layers[i] = (MuyuDense3Layer){w.bytes, b.bytes, w.length / 2, b.length / 2};
    }
    return muyu_dense3_prepare(layers);
}
#endif

- (unsigned)inputCount { return _channels; }
- (unsigned)outputCount { return _n; }

+ (void)configureModule:(NSString *)path {
    @synchronized(MuyuDensePair.class) {
        modulePath = [path copy];
    }
}
+ (uint64_t)completedEvaluations {
    return atomic_load(&evaluations);
}
+ (uint64_t)hmxCalls {
    return atomic_load(&calls);
}

- (instancetype)initWithParameterDictionary:(NSDictionary<NSString *, id> *)parameters
                                      error:(NSError **)error {
    return [self initWithWidths:@[parameters[@"inputCount"] ?: @0, parameters[@"hiddenCount"] ?: @0,
                                  parameters[@"outputCount"] ?: @0] reluMask:1 error:error];
}

- (instancetype)initWithRows:(unsigned)rows widths:(NSArray<NSNumber *> *)widths
                    reluMask:(uint32_t)mask error:(NSError **)error {
    return [self initWithRows:rows widths:widths reluMask:mask residuals:NULL error:error];
}

- (instancetype)initWithRows:(unsigned)rows widths:(NSArray<NSNumber *> *)widths
                    reluMask:(uint32_t)mask residuals:(const MuyuSpatialStage *)stages error:(NSError **)error {
    if (!(self = [self initWithWidths:widths reluMask:mask error:error]))
        return nil;
    unsigned elements = 0;
    for (unsigned i = 0; i <= _depth; ++i) {
        if (!rows || rows > 256 || _widths[i] > 1024 ||
            (i ? !MuyuLinearOutputWidth(_widths[i], i == _depth) : _widths[i] % 16) ||
            (elements += rows * _widths[i]) > 4194304) {
            fail(error, @"Unsupported packed linear dimensions.");
            return nil;
        }
    }
    for (unsigned i=0; stages && i<_depth; ++i) {
        unsigned skip=stages[i].skip;
        if (stages[i].skipRelu > 1 || (!skip && stages[i].skipRelu) || skip>i+1 ||
            (skip && (_widths[skip-1]!=_widths[i+1] ||
                      (elements+=rows*_widths[i+1])>4194304))) {
            fail(error, @"Invalid row residual source, shape or storage.");
            return nil;
        }
        unsigned gelu=stages[i].gelu;
        if (gelu && (gelu>MUYU_GELU_SIGMOID || (mask & (1u<<i)) ||
                     (elements+=rows*_widths[i+1])>4194304)) {
            fail(error, @"Invalid GELU mode, activation order or storage.");
            return nil;
        }
        _stages[i].gelu=gelu;
        _stages[i].skip=skip;
        _stages[i].skipRelu=stages[i].skipRelu;
    }
    _inputHeight = _outputHeight = rows;
    _rowVector = YES;
    return self;
}

- (instancetype)initWithHeight:(unsigned)height width:(unsigned)width
                       stages:(const MuyuSpatialStage *)stages widths:(NSArray<NSNumber *> *)widths
                     reluMask:(uint32_t)mask error:(NSError **)error {
    if (!(self = [self initWithWidths:widths reluMask:mask error:error]))
        return nil;
    if (!stages || !height || height > 256 || !width || width > 64 || height * width > 8192 ||
        _channels * height > (width > 32 ? 32768u : 65536u)) {
        fail(error, @"Unsupported spatial dimensions.");
        return nil;
    }
    _inputHeight = height;
    _inputWidth = width;
    unsigned heights[MuyuDenseLimit + 1] = {height}, columns[MuyuDenseLimit + 1] = {width};
    uint64_t elements = height * width * _channels;
    for (unsigned i = 0; i < _depth; ++i) {
        unsigned src = MuyuStageInput(stages, i);
        if (src > i) {
            fail(error, @"Invalid spatial source.");
            return nil;
        }
        height = heights[src];
        width = columns[src];
        unsigned k = stages[i].kernel, pool = stages[i].poolAfter;
        unsigned flags = stages[i].patchFlags;
        if (stages[i].flattenInputs) {
            unsigned count = stages[i].flattenInputs;
            if (k != 1 || flags || stages[i].channelsLast > 1 || count > 4096 ||
                (uint64_t)height * width * _widths[src] != count) {
                fail(error, @"Invalid classifier input layout.");
                return nil;
            }
            elements += count;
            height = width = 1;
        }
        unsigned span = flags & MUYU_PATCH_MATCH_SIZE ? 1 : k;
        unsigned step = flags & MUYU_PATCH_STRIDE2 ? 2 : 1;
        if ((k != 1 && k != 3) || (k == 1 && flags && flags != MUYU_PATCH_STRIDE2) || flags > 3 ||
            height < span || width < span || _widths[src] * k * k > 4096) {
            fail(error, @"Unsupported spatial kernel.");
            return nil;
        }
        height = (height - span) / step + 1;
        width = (width - span) / step + 1;
        unsigned patches = height * width * _widths[src] * k * k;
        if (patches > 4194304 || _widths[i + 1] * height > (width > 32 ? 32768u : 65536u)) {
            fail(error, @"Spatial intermediate exceeds plane limit.");
            return nil;
        }
        elements += (k == 3 || step == 2 ? patches : 0) + height * width * _widths[i + 1];
        if (pool) {
            if ((pool != MUYU_POOL_MAX && pool != MUYU_POOL_AVG) || height % 2 || width % 2) {
                fail(error, @"Unsupported pooling geometry.");
                return nil;
            }
            height /= 2;
            width /= 2;
            elements += height * width * _widths[i + 1];
        }
        unsigned skip = stages[i].skip;
        if (skip) {
            if (skip > i + 1 || heights[skip - 1] != height || columns[skip - 1] != width ||
                _widths[skip - 1] != _widths[i + 1]) {
                fail(error, @"Invalid residual source or dimensions.");
                return nil;
            }
            elements += height * width * _widths[i + 1];
        }
        if (stages[i].globalPool) {
            if (stages[i].globalPool != MUYU_POOL_GLOBAL_AVG && stages[i].globalPool != MUYU_POOL_GLOBAL_MAX) {
                fail(error, @"Unsupported global pooling mode.");
                return nil;
            }
            height = width = 1;
            elements += _widths[i + 1];
        }
        heights[i + 1] = height;
        columns[i + 1] = width;
        if (elements > 16777216) {
            fail(error, @"Spatial graph exceeds intermediate storage limit.");
            return nil;
        }
        _stages[i] = stages[i];
    }
    _outputHeight = height;
    _outputWidth = width;
    return self;
}

- (instancetype)initWithWidths:(NSArray<NSNumber *> *)widths
                         reluMask:(uint32_t)mask
                            error:(NSError **)error {
    if (!(self = [super init]))
        return nil;
    @synchronized(MuyuDensePair.class) {
        _module = modulePath;
#ifdef MUYU_DENSE3
        _dense3Module = dense3Path;
        _orderedModule = orderedPath;
        _compactOrdered = compactOrdered;
#endif
    }
    if (!_module.isAbsolutePath || widths.count < 2 || widths.count > MuyuDenseLimit + 1 ||
        mask >> (widths.count - 1)) {
        fail(error, @"Invalid module, dense depth or activation mask.");
        return nil;
    }
    _depth = (unsigned)widths.count - 1;
    _reluMask = mask;
    for (unsigned i = 0; i <= _depth; ++i) {
        _widths[i] = dimension(widths[i]);
        if (!_widths[i]) {
            fail(error, @"Invalid vector dimension.");
            return nil;
        }
    }
    _channels = _widths[0];
    for (unsigned i = 0; i < _depth; ++i)
        _stages[i].kernel = 1;
    _inputHeight = _inputWidth = _outputHeight = _outputWidth = 1;
    _n = _widths[_depth];
    return self;
}

- (BOOL)setWeightData:(NSArray<NSData *> *)weights error:(NSError **)error {
    if (weights.count != 2 * _depth)
        return fail(error, @"Expected a matrix and bias per dense layer.");
    for (unsigned i = 0; i < weights.count; i++) {
        unsigned layer = i / 2;
        unsigned k = _stages[layer].kernel;
        unsigned cols = _stages[layer].flattenInputs ?: _widths[MuyuStageInput(_stages, layer)] * k * k;
        unsigned count = _widths[layer + 1] * (i % 2 ? 1 : cols);
        if (weights[i].length != 2 * count || ((uintptr_t)weights[i].bytes & 1))
            return fail(error, @"Invalid binary16 weight size or alignment.");
    }
#ifdef MUYU_DENSE3
    if ([self supportsDense3Shape]) {
        // Freeze mutable coefficient buffers for both the dense and
        // ordinary paths before binding. Replacement starts a fresh plan.
        weights = [[NSArray alloc] initWithArray:weights copyItems:YES];
        muyu_dense3_free(_dense3);
        _dense3 = [self prepareDense3:weights];
        _dense3Disabled = NO;
    }
#endif
    _weights = [weights copy];
    return YES;
}

- (NSArray<NSArray<NSNumber *> *> *)outputShapesForInputShapes:(NSArray<NSArray<NSNumber *> *> *)shapes
                                                         error:(NSError **)error {
    if (_rowVector && shapes.count == 1 && [shapes[0] isEqual:@[@(_inputHeight), @(_channels)]])
        return @[@[@(_outputHeight), @(_n)]];
    if (shapes.count != 1 || ![shapes[0] isEqual:@[ @1, @1, @(_channels), @(_inputHeight), @(_inputWidth) ]]) {
        fail(error, @"Expected one tensor with matching channel and spatial dimensions.");
        return nil;
    }
    return @[ @[ @1, @1, @(_n), @(_outputHeight), @(_outputWidth) ] ];
}

- (BOOL)evaluateOnCPUWithInputs:(NSArray<MLMultiArray *> *)inputs
                        outputs:(NSArray<MLMultiArray *> *)outputs
                          error:(NSError **)error {
    return [self evaluateInputs:inputs outputs:outputs batch:NULL error:error];
}

- (BOOL)evaluateInputs:(NSArray<MLMultiArray *> *)inputs outputs:(NSArray<MLMultiArray *> *)outputs
                 batch:(MuyuNpuBatch **)batch error:(NSError **)error {
    if (!_weights || inputs.count != 1 || outputs.count != 1)
        return fail(error, @"Expected weights, one input and one output.");
    NSArray *expected = [self outputShapesForInputShapes:@[inputs[0].shape] error:error];
    if (!expected) return NO;
    if (![outputs[0].shape isEqual:expected[0]])
        return fail(error, @"Unexpected output shape.");
    BOOL matrix = inputs[0].shape.count == 2;
    unsigned h = _inputHeight, w = _inputWidth;
    NSMutableData *input = [NSMutableData dataWithLength:2ull*h*w*_channels];
    _Float16 *packed = input.mutableBytes;
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x)
            for (unsigned c = 0; c < _channels; ++c) {
                NSArray *index = matrix ? @[@(y), @(c)] : @[ @0, @0, @(c), @(y), @(x) ];
                _Float16 v = [inputs[0][index] floatValue];
                if (!isfinite((float)v))
                    return fail(error, @"Input cannot be represented as finite binary16.");
                *packed++ = v;
            }
    __attribute__((objc_precise_lifetime)) NSData *result = [self evaluatePacked:input batch:batch error:error];
    if (!result) return NO;
    const _Float16 *values = result.bytes;
    const unsigned rows = _outputHeight * _outputWidth;
    for (unsigned row = 0; row < rows; ++row)
        for (unsigned c = 0; c < _n; ++c) {
            NSArray *index = matrix ? @[@(row), @(c)] : @[ @0, @0, @(c), @(row / _outputWidth), @(row % _outputWidth) ];
            outputs[0][index] = @((float)values[row * _n + c]);
        }
    return YES;
}

- (NSData *)evaluatePacked:(NSData *)input batch:(MuyuNpuBatch **)batch error:(NSError **)error {
    unsigned h = _inputHeight, w = _inputWidth;
    if (!_weights || input.length != 2ull * h * w * _channels || ((uintptr_t)input.bytes & 1)) {
        fail(error, @"Invalid packed input or missing weights.");
        return nil;
    }
#ifdef MUYU_DENSE3
    const BOOL ordered = self.dense3Ordered;
    if (ordered && (!batch || _dense3Disabled)) {
        fail(error, @"Ordered FP16 requires an available verified batch.");
        return nil;
    }
    if (batch && self.dense3Eligible) {
        NSMutableData *output = [NSMutableData dataWithLength:2 * MuyuDense3Outputs];
        uint64_t verified = 0;
        NSString *module = ordered ? _orderedModule : _dense3Module;
        int rc = (self.dense3Compact ? muyu_dense3_predict_compact :
                  ordered ? muyu_dense3_predict_ordered : muyu_dense3_predict)(
            batch, module.fileSystemRepresentation, _dense3, input.bytes,
            input.length / 2, output.mutableBytes, output.length / 2, &verified);
        if (!rc) {
            atomic_fetch_add(&calls, verified);
            atomic_fetch_add(&evaluations, 1);
            atomic_fetch_add(&verified3, 1);
            return output;
        }
        _dense3Disabled = YES;
        if (ordered || rc != -ENOTSUP) {
            atomic_fetch_add(&rejected3, 1);
            fail(error, [NSString stringWithFormat:@"Dense3 prediction rejected (rc=%d).", rc]);
            return nil;
        }
    }
#endif
    Plan plan = {};
    __attribute__((objc_precise_lifetime)) NSMutableArray *storage = [NSMutableArray arrayWithObject:input];
    uint16_t current = bindTensor(&plan, input, h*w, _channels);
    uint16_t history[MuyuDenseLimit + 1] = {current};
    unsigned heights[MuyuDenseLimit + 1] = {h}, columns[MuyuDenseLimit + 1] = {w};
    for (unsigned i = 0; i < _depth; ++i) {
        unsigned src = MuyuStageInput(_stages, i);
        current = history[src];
        h = heights[src];
        w = columns[src];
        unsigned k = _widths[src], n = _widths[i + 1];
        unsigned kernel = _stages[i].kernel;
        if (_stages[i].flattenInputs) {
            uint16_t flat = temporary(&plan, storage, 1, _stages[i].flattenInputs);
            MuyuNpuGraphOp op = spatial(current, flat, h, w, k, 0);
            op.opcode = _stages[i].channelsLast ? MUYU_NPU_GOP_RESHAPE_CPY : MUYU_NPU_GOP_TRANSPOSE;
            plan.ops[plan.opCount++] = op;
            current = flat;
            k = _stages[i].flattenInputs;
            h = w = 1;
        }
        if (kernel == 3 || (_stages[i].patchFlags & MUYU_PATCH_STRIDE2)) {
            unsigned flags = _stages[i].patchFlags;
            unsigned span = flags & MUYU_PATCH_MATCH_SIZE ? 1 : kernel;
            unsigned step = flags & MUYU_PATCH_STRIDE2 ? 2 : 1;
            unsigned rows = (h - span) / step + 1, cols = (w - span) / step + 1;
            uint16_t patches = temporary(&plan, storage, rows * cols, k * kernel * kernel);
            MuyuNpuGraphOp patch = spatial(current, patches, h, w, k, 0);
            patch.params[3] = kernel == 1 ? MUYU_PATCH_POINT_STRIDE2 : flags;
            plan.ops[plan.opCount++] = patch;
            current = patches;
            h = rows;
            w = cols;
            k *= kernel * kernel;
        }
        uint16_t matrix = bindTensor(&plan, _weights[2 * i], n, k);
        uint16_t bias = bindTensor(&plan, _weights[2 * i + 1], 1, n);
        uint16_t result = temporary(&plan, storage, h * w, n);
        MuyuNpuGraphOp op = dense(current, matrix, bias, result, k, n, (_reluMask >> i) & 1);
        op.params[0] = h * w;
        plan.ops[plan.opCount++] = op;
        current = result;
        if (_rowVector && _stages[i].gelu) {
            uint16_t activated = temporary(&plan, storage, h * w, n);
            plan.ops[plan.opCount++] = (MuyuNpuGraphOp){
                .opcode = MUYU_NPU_GOP_UNARY_ACT, .act = MUYU_NPU_ACT_GELU, .n_inputs = 1,
                .in = {current, MUYU_NPU_GRAPH_UNUSED_TID, MUYU_NPU_GRAPH_UNUSED_TID, MUYU_NPU_GRAPH_UNUSED_TID},
                .out = activated, .params = {_stages[i].gelu}};
            current = activated;
        }
        if (_stages[i].poolAfter) {
            uint16_t pooled = temporary(&plan, storage, h * w / 4, n);
            plan.ops[plan.opCount++] = spatial(current, pooled, h, w, n, _stages[i].poolAfter);
            current = pooled;
            h /= 2;
            w /= 2;
        }
        if (_stages[i].skip) {
            uint16_t sum = temporary(&plan, storage, h * w, n);
            uint16_t earlier = history[_stages[i].skip - 1];
            plan.ops[plan.opCount++] = (MuyuNpuGraphOp){
                .opcode = MUYU_NPU_GOP_BINARY_EW,
                .act = _stages[i].skipRelu ? MUYU_NPU_ACT_RELU : MUYU_NPU_ACT_NONE,
                .n_inputs = 2, .in = {current, earlier, MUYU_NPU_GRAPH_UNUSED_TID, MUYU_NPU_GRAPH_UNUSED_TID},
                .out = sum, .params = {MUYU_EW_ADD}};
            current = sum;
        }
        if (_stages[i].globalPool) {
            uint16_t pooled = temporary(&plan, storage, 1, n);
            plan.ops[plan.opCount++] = spatial(current, pooled, h, w, n, _stages[i].globalPool);
            current = pooled;
            h = w = 1;
        }
        history[i + 1] = current;
        heights[i + 1] = h;
        columns[i + 1] = w;
    }
    if (_softmaxInput) {
        uint16_t normalized = temporary(&plan, storage, h * w, _n);
        plan.ops[plan.opCount++] = (MuyuNpuGraphOp){
            .opcode = MUYU_NPU_GOP_SOFTMAX, .n_inputs = 1,
            .in = {current, MUYU_NPU_GRAPH_UNUSED_TID, MUYU_NPU_GRAPH_UNUSED_TID, MUYU_NPU_GRAPH_UNUSED_TID},
            .out = normalized, .params = {h * w, _n}};
        current = normalized;
    }
    MuyuNpuGraphHdr header = {.magic = MUYU_NPU_GRAPH_MAGIC, .version = MUYU_NPU_GRAPH_VERSION,
                              .n_tensors = plan.count, .n_ops = plan.opCount};
    MuyuNpuExecution stats = {};
    __typeof__(&muyu_npu_execute_batch) execute = muyu_npu_execute_batch;
#ifdef MUYU_IMAGE_MAPPED_BATCH
    // Mappings span the graph, including successive projections. Count
    // their aggregate uncompressed work. Individual operations still drain
    // separately. The transport crossover is independent of bank capacity.
    uint64_t work = 0;
    BOOL mapped = self.useImageBatch || (self.rowVector && _inputHeight > 1);
    for (unsigned i=0; batch && !mapped && i<plan.opCount; ++i) {
        const MuyuNpuGraphOp *op = &plan.ops[i];
        if (op->opcode != MUYU_NPU_GOP_GEMM_F16 || op->params[0] <= 1) continue;
        unsigned rows = (op->params[0]+63)/64;
        unsigned cols = (op->params[1]+31)/32;
        unsigned depth = (op->params[2]+31)/32;
        work += (uint64_t)rows*cols*depth;
        mapped = work >= 128;
    }
    if (batch && mapped)
        execute = muyu_npu_execute_mapped_batch;
#endif
    int rc = execute(batch, _module.fileSystemRepresentation, &header, plan.tensors, plan.count,
                     plan.ops, plan.opCount, plan.bindings, plan.count, &stats);
    if (rc || stats.completed_ops != plan.opCount) {
        fail(error, [NSString stringWithFormat:@"HMX graph failed (rc=%d, completed=%u)", rc,
                                                      stats.completed_ops]);
        return nil;
    }
    NSData *output = storage.lastObject;
    if (output.bytes != plan.bindings[current].data || output.length != 2ull*_outputHeight*_outputWidth*_n) {
        fail(error, @"Invalid packed output binding.");
        return nil;
    }
    atomic_fetch_add(&calls, stats.hmx_calls);
    atomic_fetch_add(&evaluations, 1);
    return output;
}
@end
