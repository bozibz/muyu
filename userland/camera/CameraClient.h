// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <AppKit/AppKit.h>
#import <IOKit/IOKitLib.h>
#include "../camera-extension/MuyuCameraFocus.h"

@interface CameraClient : NSObject
@property(nonatomic, readonly) kern_return_t lastError;
@property(nonatomic) BOOL fixedLens; // disable contrast autofocus when YES
@property(nonatomic, readonly) const MuyuFocus *focus;
@property(nonatomic, readonly) uint64_t focusNs; // CPU nanoseconds spent in autofocus
@property(nonatomic, readonly) const uint8_t *lastBgra;
@property(nonatomic, readonly) uint32_t lastWidth;
@property(nonatomic, readonly) uint32_t lastHeight;
@property(nonatomic, readonly) size_t lastStride;

- (BOOL)open;
- (BOOL)start:(unsigned)sensor;
- (NSBitmapImageRep *)frame;
- (BOOL)lens:(uint32_t)position state:(MuyuCameraLiveLensState *)state; // kMuyuCameraLensKeep: query only
- (void)close;
@end
