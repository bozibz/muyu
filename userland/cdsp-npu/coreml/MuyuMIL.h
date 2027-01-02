// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "MuyuAneCache.h"

// Parse a snapshot of one Core ML compiler output. No path resolution here.
MuyuDensePair *MuyuLoadMILData(NSData *program, NSData *weights, NSError **error);

// Unmodified rank-two input, three projections, two intervening ReLUs.
// This parser does not open a device or initiate a prediction.
NSArray<NSData *> *MuyuMILReadDense3(NSData *program, NSData *weights, NSString **inputName, NSString **outputName);
// Preserve SSA names, operation order, explicit shared bindings and
// validated offsets for an in-memory ML Program asset.
NSArray<NSData *> *MuyuMILReadDense3Graph(NSData *program, NSData *weights, NSString **inputName,
                                          NSString **outputName, NSArray<NSDictionary *> **operations);

// Return the compact coefficients in convolution order, before group expansion.
// Output arguments are published only after the full graph has been checked.
NSData *MuyuMILPlan(NSData *program, NSData *weights, MuyuConvPlan *plan,
                    NSString **inputName, NSString **outputName);

// A match is meaningful only after the caller binds a compiler record to
// its asset. Equal weights and shapes alone do not identify a model.
BOOL MuyuMILMatchesPlan(NSData *program, NSData *weights, const MuyuConvPlan *compiled,
                        NSString *input, NSString *output, NSData *coefficients);
