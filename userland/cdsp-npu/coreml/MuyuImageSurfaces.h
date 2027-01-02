// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuImageGraph.h"
#import <IOSurface/IOSurface.h>
#import <IOSurface/IOSurfaceObjC.h>

// Caller must establish asset identity separately. The HWX header is used
// only to check layout and output order. No surface is locked during HMX.
BOOL MuyuEvaluateImageSurfaces(MuyuImageGraph *graph, NSData *metadata, IOSurface *input,
                               NSArray<IOSurface *> *outputs, struct MuyuNpuBatch **batch, NSError **error, BOOL (^beginWrite)(void));
