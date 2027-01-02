// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "CameraClient.h"
#import <CoreGraphics/CoreGraphics.h>
#include "CameraFrame.h"
#include <stdlib.h>
#include <time.h>

_Static_assert(sizeof(MuyuCameraLiveFrame) == 72, "MuyuCamera response ABI");
_Static_assert(sizeof(MuyuCameraLiveStartArgs) == 8 &&
               sizeof(MuyuCameraLiveReleaseArgs) == 16,
               "MuyuCamera request ABI");

static CGColorSpaceRef muyuCameraSrgbSpace(void)
{
    static CGColorSpaceRef space;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    });
    return space;
}

@implementation CameraClient {
    io_connect_t _connection;
    mach_vm_address_t _ring;
    mach_vm_size_t _length;
    BOOL _started;
    kern_return_t _lastError;
    uint16_t *_linBuf;
    size_t _linCap;
    uint8_t *_bgraBuf;
    size_t _bgraCap;
    uint32_t _lastWidth;
    uint32_t _lastHeight;
    size_t _lastStride;
    MuyuIspAwbState _awb;
    MuyuFocus _focus;
}

@synthesize lastError = _lastError;
@synthesize lastWidth = _lastWidth;
@synthesize lastHeight = _lastHeight;
@synthesize lastStride = _lastStride;

- (const MuyuFocus *)focus { return &_focus; }
- (const uint8_t *)lastBgra { return _bgraBuf; }

- (BOOL)open
{
    io_service_t service = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching("MuyuCamera"));
    if (!service) {
        _lastError = kIOReturnNotFound;
        return NO;
    }
    _lastError = IOServiceOpen(service, mach_task_self(), 0, &_connection);
    IOObjectRelease(service);
    return !_lastError;
}

- (BOOL)start:(unsigned)sensor
{
    _awb = (MuyuIspAwbState){0};
    _focus = (MuyuFocus){0};
    _focusNs = 0;
    _lastWidth = 0;
    _lastHeight = 0;
    _lastStride = 0;
    MuyuCameraLiveStartArgs args = { kMuyuCameraLiveVersion, sensor };
    _lastError = IOConnectCallStructMethod(
        _connection, kMuyuCameraLiveStart, &args, sizeof args, NULL, NULL);
    if (_lastError)
        return NO;
    _started = YES;
    _lastError = IOConnectMapMemory64(
        _connection, kMuyuCameraMemoryRing, mach_task_self(),
        &_ring, &_length, kIOMapAnywhere | kIOMapReadOnly);
    return !_lastError;
}

- (NSBitmapImageRep *)frame
{
    MuyuCameraLiveFrame f = {0};
    size_t size = sizeof f;
    _lastError = IOConnectCallStructMethod(
        _connection, kMuyuCameraLiveWait, NULL, 0, &f, &size);
    if (_lastError)
        return nil;

    NSBitmapImageRep *image = nil;
    const uint64_t offset = (uint64_t)f.slot * kMuyuCameraSlotBytes;
    uint32_t w = 0, h = 0;
    if (size == sizeof f && offset <= _length &&
        muyuCameraFrameValid(&f, (size_t)(_length - offset)) &&
        muyuCameraDefaultSize(&f, &w, &h) == 0) {
        const uint8_t *rawPtr = (const uint8_t *)(uintptr_t)(_ring + offset);
        const size_t rawAvail = (size_t)(_length - offset);
        if (!_fixedLens) {
            const uint64_t before = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
            muyuFocusLive(&_focus, _connection, rawPtr, rawAvail, &f);
            _focusNs += clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - before;
        }
        const size_t needLin = (size_t)f.width * f.height;
        const size_t needBgra = (size_t)w * h * 4u;
        if (needLin > _linCap) {
            uint16_t *next = (uint16_t *)realloc(_linBuf, needLin * sizeof(uint16_t));
            if (next) {
                _linBuf = next;
                _linCap = needLin;
            }
        }
        if (needBgra > _bgraCap) {
            uint8_t *next = (uint8_t *)realloc(_bgraBuf, needBgra);
            if (next) {
                _bgraBuf = next;
                _bgraCap = needBgra;
            }
        }
        if (_linBuf && _linCap >= needLin && _bgraBuf && _bgraCap >= needBgra &&
            muyuCameraRenderBgra(&f, rawPtr, rawAvail, _linBuf, _linCap, &_awb,
                                 _bgraBuf, (size_t)w * 4u, w, h) == 0) {
            _lastWidth = w;
            _lastHeight = h;
            _lastStride = (size_t)w * 4u;
            CFDataRef data = CFDataCreate(kCFAllocatorDefault, _bgraBuf, (CFIndex)needBgra);
            CGDataProviderRef provider = data ? CGDataProviderCreateWithCFData(data) : NULL;
            CGColorSpaceRef srgb = muyuCameraSrgbSpace();
            const CGBitmapInfo info =
                (CGBitmapInfo)kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaNoneSkipFirst;
            CGImageRef cg = (provider && srgb)
                ? CGImageCreate(w, h, 8, 32, (size_t)w * 4u, srgb, info, provider,
                                NULL, false, kCGRenderingIntentDefault)
                : NULL;
            if (cg) {
                image = [[NSBitmapImageRep alloc] initWithCGImage:cg];
                CGImageRelease(cg);
            }
            if (provider)
                CGDataProviderRelease(provider);
            if (data)
                CFRelease(data);
        }
        if (!image)
            _lastError = kIOReturnNoMemory;
    } else {
        _lastError = kIOReturnBadArgument;
    }

    MuyuCameraLiveReleaseArgs release = { kMuyuCameraLiveVersion, f.slot, f.sequence };
    kern_return_t rc = IOConnectCallStructMethod(
        _connection, kMuyuCameraLiveRelease, &release, sizeof release, NULL, NULL);
    if (rc) {
        _lastError = rc;
        return nil;
    }
    return image;
}

- (BOOL)lens:(uint32_t)position state:(MuyuCameraLiveLensState *)state
{
    MuyuCameraLiveLensArgs args = { kMuyuCameraLiveVersion, position };
    size_t size = sizeof *state;
    _lastError = IOConnectCallStructMethod(
        _connection, kMuyuCameraLiveLens, &args, sizeof args, state, &size);
    return !_lastError;
}

- (void)close
{
    if (_started) {
        MuyuCameraLiveStatus status = {0};
        size_t size = sizeof status;
        IOConnectCallStructMethod(_connection, kMuyuCameraLiveStop, NULL, 0, &status, &size);
        _started = NO;
    }
    if (_ring) {
        IOConnectUnmapMemory64(_connection, kMuyuCameraMemoryRing, mach_task_self(), _ring);
        _ring = 0;
    }
    if (_connection) {
        IOServiceClose(_connection);
        _connection = 0;
    }
    free(_linBuf);
    _linBuf = NULL;
    _linCap = 0;
    free(_bgraBuf);
    _bgraBuf = NULL;
    _bgraCap = 0;
    _lastWidth = 0;
    _lastHeight = 0;
    _lastStride = 0;
    _awb = (MuyuIspAwbState){0};
}

- (void)dealloc
{
    [self close];
}

@end
