// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "Device.h"

NS_ASSUME_NONNULL_BEGIN

// What macOS's OpenGL, which is a client of Metal, draws a window through: the methods are those of its MTLIOAccelGLDrawable. A window's
// images are surfaces that every context drawing in it shares, and that the window server's library takes from the kernel to show.
@interface AdrenoGLDrawable : NSObject
- (instancetype)initWithDevice:(AdrenoDevice *)device;
@end

NS_ASSUME_NONNULL_END
