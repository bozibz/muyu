// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "GLDrawable.h"

#include <iterator>

namespace {

constexpr uint64_t depthMask = 0xf;                    // of a window's mode: its pixel format
constexpr uint32_t sizeEnabled = 2;                    // of the scale options: kCGLCESurfaceBackingSize. Bit 0: a size was given

struct Format { uint32_t code, bytes; };
Format formatOf(uint64_t mode) {
    switch (mode & depthMask) {
    case 11: return {'l64r', 8};
    case 12: return {'RGhA', 8};
    case 13: return {'RGfA', 16};
    case 15: return {'l10r', 4};
    default: return {'BGRA', 4};
    }
}

IOSurfaceRef CF_RETURNS_RETAINED makeSurface(uint32_t width, uint32_t height, Format format, uint32_t alignment) {
    const uint32_t row = (width * format.bytes + alignment - 1) / alignment * alignment;      // drawn in as it lies
    return IOSurfaceCreate((__bridge CFDictionaryRef) @{
        (__bridge NSString *)kIOSurfaceWidth: @(width),
        (__bridge NSString *)kIOSurfaceHeight: @(height),
        (__bridge NSString *)kIOSurfacePixelFormat: @(format.code),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @(format.bytes),
        (__bridge NSString *)kIOSurfaceBytesPerRow: @(row),
    });
}

}  // namespace

@implementation AdrenoGLDrawable {
    AdrenoDevice *_device;
    adreno::Window _window;
    uint32_t _width, _height;                          // of the images: the window's, or what the program fixed them to
    id _images[2];                                     // IOSurfaceRef
}

- (instancetype)initWithDevice:(AdrenoDevice *)device {
    if (!(self = [super init])) return nil;
    _device = device;
    return self;
}

- (int)setDrawableSurface:(uint32_t)window
                     mode:(uint64_t)mode
           colorDepthMode:(uint32_t)depth
                     face:(uint32_t)face
                    level:(uint32_t)level
                 volatile:(uint32_t)isVolatile
              fixedSource:(uint32_t)fixedSource
             scaleOptions:(uint32_t)options
              scaledWidth:(uint32_t)width
             scaledHeight:(uint32_t)height {
    adreno::Window found;
    if (!adreno::findWindow(_device->_gpu, window, &found)) return kIOReturnNotFound;
    if (depth != UINT32_MAX && depth != (found.mode & depthMask)) return kIOReturnBadArgument;        // the caller asks for the mode
    _window = found;
    const bool fixed = options & sizeEnabled;
    _width = fixed ? width : found.width;
    _height = fixed ? height : found.height;
    return 0;
}

- (uint32_t)width { return _width; }
- (uint32_t)height { return _height; }
- (uint32_t)surfaceWidth { return _window.width; }
- (uint32_t)surfaceHeight { return _window.height; }

- (bool)fits:(id)image {
    IOSurfaceRef surface = (__bridge IOSurfaceRef)image;
    return surface && IOSurfaceGetWidth(surface) == _width && IOSurfaceGetHeight(surface) == _height &&
           IOSurfaceGetPixelFormat(surface) == formatOf(_window.mode).code;
}

// The caller releases it. A window has no image after it changed size, also when it changes back; the renderer then still draws in the
// one it had, so that is the first to offer.
- (nullable IOSurfaceRef)lookupIOSurfaceAtIndex:(NSUInteger)index CF_RETURNS_RETAINED {
    if (index >= std::size(_images)) return nil;
    adreno::Device *gpu = _device->_gpu;
    @synchronized(_device) {
        uint32_t held = 0;
        if (adreno::windowImage(gpu, _window, index, 0, &held) && held) {
            const id image = CFBridgingRelease(IOSurfaceLookup(held));
            if ([self fits:image]) _images[index] = image;
        }
        if (![self fits:_images[index]])
            _images[index] = CFBridgingRelease(makeSurface(_width, _height, formatOf(_window.mode), gpu->limits.linearTextureAlignment));
        IOSurfaceRef surface = (__bridge IOSurfaceRef)_images[index];
        // Refused when the window has yet another size by now: the program is about to hear of that, and what it draws until then is lost.
        if (surface && IOSurfaceGetID(surface) != held) adreno::windowImage(gpu, _window, index, IOSurfaceGetID(surface), &held);
        return surface ? (IOSurfaceRef)CFRetain(surface) : nil;
    }
}

- (int)clearDrawable {
    _window = {};
    _images[0] = _images[1] = nil;
    return 0;
}

// The window server's library shows an image when it is told to.
- (int)setSwapInterval:(int)interval limit:(int)limit { return 0; }
- (int)setSwapRectX:(uint32_t)x y:(uint32_t)y w:(uint32_t)width h:(uint32_t)height { return 0; }

@end
