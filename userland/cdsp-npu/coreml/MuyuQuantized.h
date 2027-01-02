// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuDensePair.h"

// Shared by the constant and SSA parsers. All-mode compilation may add key 5.
#define MUYU_MIL_GROUP_PATTERN "groupId = dict<uint32, uint64>\\(\\{(?:\\{2, [0-9]+\\}, \\{7, [0-9]+\\}|\\{2, [0-9]+\\}, \\{3, [0-9]+\\}, (?:\\{5, [0-9]+\\}, )?\\{7, [0-9]+\\}, \\{8, [0-9]+\\}, \\{9, [0-9]+\\})\\}\\), "

// Only decodes constants. Callers must separately validate SSA, operators,
// tensor layouts and asset identity before binding a compiled program.
@interface MuyuQuantizedTensor : NSObject
@property(nonatomic, readonly) NSArray<NSNumber *> *shape;
@property(nonatomic, readonly) NSData *values;
// Original bytes for verifying the compiler's packed kernel records.
@property(nonatomic, readonly) NSData *codes, *zeroPoints, *scales;
@end
NSDictionary<NSString *, MuyuQuantizedTensor *> *MuyuDecodeBlockwise(NSData *mil, NSData *blob);

// MIL 1.3 sequence constants and per-output [beta, gamma] vectors.
// The graph parser must separately validate operators and their shapes.
NSDictionary *MuyuDecodeSequenceWeights(NSData *mil, NSData *blob, NSDictionary **normalizations);

// HWC input, OIHW coefficients, symmetric zero padding, binary16 output.
NSData *MuyuTiledConv(NSData *input, unsigned height, unsigned width, MuyuQuantizedTensor *weight,
                      MuyuQuantizedTensor *bias, unsigned stride, unsigned pad, unsigned groups, BOOL relu,
                      struct MuyuNpuBatch **batch, NSError **error);

// Compare every quantized operand in convolution order between a system
// MIL 1.2 source and a lowered MIL 1.3 clone. This does not validate other
// operators, prove HWX identity or establish trust in the source location.
BOOL MuyuImageCoefficientsMatch(NSData *originalMIL, NSData *originalBlob, NSData *mil, NSData *blob);
BOOL MuyuImageOperationsMatch(NSData *source, NSData *clone);

// Normalized source operations and dequantized operands for the image
// graph parser. Callers still need to validate tensor shapes and layout.
NSArray<NSString *> *MuyuLowerImageSource(NSData *source, NSData *weights, NSDictionary **constants);

// Reviewed sequence programs only. No program registration or I/O binding.
BOOL MuyuSequenceAssetMatches(NSData *data, const char *hex);
NSArray<MuyuQuantizedTensor *> *MuyuDecodeCJStem(NSData *net, NSData *blob);
