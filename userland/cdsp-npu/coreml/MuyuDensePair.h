// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <CoreML/CoreML.h>

struct MuyuNpuBatch;
enum { MuyuDenseLimit = 16 };
static inline BOOL MuyuLinearOutputWidth(unsigned width, BOOL finalProjection) {
    return width && width <= 1024 && (!(width % 32) || (finalProjection && width <= 64));
}

typedef struct {
    unsigned kernel, patchFlags, poolAfter;
    // Zero uses the preceding tensor. Explicit sources use the same numbering as skip.
    unsigned source;
    // Zero disables the residual. One selects model input, two selects stage 0.
    unsigned skip, skipRelu, globalPool;
    unsigned flattenInputs, channelsLast; // Flatten HWC source before this projection.
    unsigned gelu; // Zero or a MUYU_GELU_* formula before any residual.
} MuyuSpatialStage;

static inline unsigned MuyuStageInput(const MuyuSpatialStage *stages, unsigned i) {
    return stages[i].source ? stages[i].source - 1 : i;
}

// Keep the original class name for serialized custom-layer models.
// Link this class into the client. The DSP ELF path is supplied by the app,
// never by the model. Configure it before loading a model.
@interface MuyuDensePair : NSObject <MLCustomLayer>
// ML Program packs one dense vector along the width of a single channel.
@property(nonatomic) BOOL rowVector;
// Set only for a validated MIL graph with explicit FP32 boundary casts.
@property(nonatomic) BOOL fp32Surfaces;
// Non-nil only when the worker must normalize the named logits itself.
@property(nonatomic, copy) NSString *softmaxInput;
@property(nonatomic, readonly) unsigned inputCount, outputCount;
@property(nonatomic, readonly) unsigned inputHeight, inputWidth, outputHeight, outputWidth;
- (instancetype)initWithRows:(unsigned)rows widths:(NSArray<NSNumber *> *)widths
                    reluMask:(uint32_t)mask error:(NSError **)error;
- (instancetype)initWithRows:(unsigned)rows widths:(NSArray<NSNumber *> *)widths
                    reluMask:(uint32_t)mask residuals:(const MuyuSpatialStage *)stages error:(NSError **)error;
- (instancetype)initWithHeight:(unsigned)height width:(unsigned)width
                       stages:(const MuyuSpatialStage *)stages widths:(NSArray<NSNumber *> *)widths
                     reluMask:(uint32_t)mask error:(NSError **)error;
- (instancetype)initWithWidths:(NSArray<NSNumber *> *)widths
                         reluMask:(uint32_t)mask
                            error:(NSError **)error;
- (BOOL)evaluateInputs:(NSArray<MLMultiArray *> *)inputs outputs:(NSArray<MLMultiArray *> *)outputs
                 batch:(struct MuyuNpuBatch **)batch error:(NSError **)error;
// Packed, contiguous HWC binary16 input and output for the surface worker.
// The image tiler explicitly requests DMA even for single-row tiles.
@property(nonatomic) BOOL useImageBatch;
- (NSData *)evaluatePacked:(NSData *)input batch:(struct MuyuNpuBatch **)batch error:(NSError **)error;
+ (void)configureModule:(NSString *)path;
#ifdef MUYU_DENSE3
// Opt-in companion for the serial worker. Set before loading graphs.
+ (void)configureDense3Module:(NSString *)path;
// An explicit, separate contract for eligible FP16 row programs. The
// ordinary pointwise, FP32 and layer-rounded paths retain their semantics.
+ (void)configureOrderedModule:(NSString *)path;
+ (void)configureOrderedModule:(NSString *)path compact:(BOOL)compact;
@property(nonatomic, readonly) BOOL dense3Eligible;
@property(nonatomic, readonly) BOOL dense3Ordered;
@property(nonatomic, readonly) BOOL dense3Compact;
- (BOOL)orderedReceiptTag:(char *)tag epoch:(uint64_t)epoch submitter:(uint32_t)pid;
+ (uint64_t)dense3Verified;
+ (uint64_t)dense3Rejected;
#endif
+ (uint64_t)completedEvaluations;
+ (uint64_t)hmxCalls;
@end
