// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "MuyuEspresso.h"
#include "MuyuAneProgram.h"

typedef enum {
    MuyuCacheAsset, MuyuCacheSource, MuyuCacheProgram, MuyuCacheFiles,
    MuyuCacheEspresso, MuyuCacheLayout, MuyuCacheDriver, MuyuCacheLoaded, MuyuCacheCount
} MuyuCacheStage;

MuyuDensePair *MuyuLoadCachedGraph(const MuyuAneAutoJob *request, MuyuAneLoadedInfo *reply,
                                   MuyuCacheStage *stage, NSError **error);
// Returns an owned descriptor. The system cache always requires uid 0.
int MuyuOpenKeyDirectory(int parent, const char *key, uid_t owner);
BOOL MuyuEspressoCloneMatches(NSData *plist, const char *key, const char *name);
BOOL MuyuProgramSourceKey(NSData *header, const char *client, const char *variant, char *key);
BOOL MuyuReadTensorLayout(NSData *header, unsigned inputCount, unsigned outputCount,
                          MuyuAneSpatial in, MuyuAneSpatial out,
                          NSString *input, NSString *output, MuyuAneNames *names);
BOOL MuyuBindEspressoLayout(MuyuDensePair *pair, NSData *header, NSString *input, NSString *output,
                            MuyuAneLoadedInfo *reply);
NSArray *MuyuLinearChain(NSDictionary *net, NSData *constants, NSData *weights, NSMutableArray *widths);

typedef struct {
    unsigned kernel, outputs, groups;
    BOOL bias;
} MuyuConvFilter;

typedef struct {
    MuyuAneSpatial input, output;
    unsigned inputs, depth, reluMask;
    BOOL fp32Surfaces;
    char softmaxInput[121];
    MuyuSpatialStage stages[MuyuDenseLimit];
    MuyuConvFilter filters[MuyuDenseLimit];
} MuyuConvPlan;

BOOL MuyuConvChain(NSDictionary *net, MuyuConvPlan *plan);
NSArray *MuyuConvData(NSData *constants, NSData *weights, unsigned inputs,
                      const MuyuConvFilter *filters, const MuyuSpatialStage *stages, unsigned depth);
NSData *MuyuTextConstants(NSData *header);
NSArray *MuyuH17ConvData(NSData *kernel, NSData *weights, const MuyuConvPlan *plan);
BOOL MuyuNativeSourceKey(NSData *header, const char *asset, char *key);
NSArray *MuyuNativeConvData(NSData *header, NSData *mil, NSData *blob, MuyuConvPlan *plan, MuyuAneNames *names);
NSArray *MuyuRowProgram(NSDictionary *net, NSData *header, NSData *weights, MuyuConvPlan *plan, MuyuAneNames *names);
NSArray *MuyuNativeLinearData(NSData *header, NSData *mil, NSData *blob, MuyuConvPlan *plan, MuyuAneNames *names);

// These snapshots require graph, layout and coefficient checks before use.
NSArray<NSString *> *MuyuImageSourceComponents(NSData *source);
BOOL MuyuSameImageProgram(NSData *a, NSData *b);
BOOL MuyuSystemImageFiles(const MuyuAneAutoJob *request, NSData **asset, NSData **mil, NSData **weights);

BOOL MuyuOrientationFiles(const MuyuAneAutoJob *request, NSData **asset, NSData **mil, NSData **weights);
