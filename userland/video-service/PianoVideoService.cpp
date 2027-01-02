// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room CoreMedia .videodecoder and .videoencoder factories enabling
// sandboxed VTDecoderXPCService and VTEncoderXPCService clients (Safari,
// WebKit, QuickTime, Photos, TV, ScreenCaptureKit, FaceTime, AirPlay, etc.)
// to route hardware decode and encode requests through PianoVideo's
// paravirtualized HFI V4 entries.
//
// VideoToolbox skips in-process-only paravirtualized codecs inside
// VTDecoderXPCService / VTEncoderXPCService unless a specification explicitly
// names one via:
//   - kVTVideoDecoderSpecification_DecoderID = "paravirtualized:<vtId>"
//   - kVTVideoEncoderSpecification_EncoderID = "paravirtualized:<vtId>"
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CMFormatDescription.h>
#include <VideoToolbox/VTErrors.h>

#include "PianoVideoServiceMap.h"

typedef CFTypeRef VTVideoDecoderRef;
typedef CFTypeRef VTVideoEncoderRef;

extern "C" {

extern const CFStringRef kVTVideoDecoderSpecification_DecoderID;
extern const CFStringRef kVTVideoEncoderSpecification_EncoderID;

OSStatus VTSelectAndCreateVideoDecoderInstance(CMVideoCodecType codecType,
                                               CFAllocatorRef allocator,
                                               CFDictionaryRef specification,
                                               VTVideoDecoderRef *decoderOut);

OSStatus VTSelectAndCreateVideoEncoderInstance(CMVideoCodecType codecType,
                                               CFAllocatorRef allocator,
                                               CFDictionaryRef specification,
                                               VTVideoEncoderRef *encoderOut);

// CMFactoryFunction referenced by every .videodecoder CMClassImplementations
// entry in PianoVideoService.bundle/Contents/Info.plist.
OSStatus PianoVideoServiceCreateInstance(CMVideoCodecType codecType,
                                         CFAllocatorRef allocator,
                                         VTVideoDecoderRef *decoderOut)
{
    if (!decoderOut) {
        return kVTParameterErr;
    }

    const char *vtId = pianovideo::videoservice::vtIdForCodecType(static_cast<uint32_t>(codecType));
    if (!vtId) {
        return kVTCouldNotFindVideoDecoderErr;
    }

    CFStringRef decoderId = CFStringCreateWithFormat(
        allocator,
        nullptr,
        CFSTR("paravirtualized:%s"),
        vtId);
    if (!decoderId) {
        return kVTAllocationFailedErr;
    }

    const void *keys[1] = { kVTVideoDecoderSpecification_DecoderID };
    const void *values[1] = { decoderId };
    CFDictionaryRef specification = CFDictionaryCreate(
        allocator,
        keys,
        values,
        1,
        &kCFTypeDictionaryKeyCallBacks,
        &kCFTypeDictionaryValueCallBacks);
    CFRelease(decoderId);
    if (!specification) {
        return kVTAllocationFailedErr;
    }

    const OSStatus status = VTSelectAndCreateVideoDecoderInstance(
        codecType,
        allocator,
        specification,
        decoderOut);
    CFRelease(specification);
    return status;
}

// CMFactoryFunction referenced by every .videoencoder CMClassImplementations
// entry in PianoVideoService.bundle/Contents/Info.plist.
OSStatus PianoVideoServiceCreateEncoderInstance(CMVideoCodecType codecType,
                                                CFAllocatorRef allocator,
                                                VTVideoEncoderRef *encoderOut)
{
    if (!encoderOut) {
        return kVTParameterErr;
    }

    const char *vtId =
        pianovideo::videoservice::vtEncoderIdForCodecType(static_cast<uint32_t>(codecType));
    if (!vtId) {
        return kVTCouldNotFindVideoEncoderErr;
    }

    CFStringRef encoderId = CFStringCreateWithFormat(
        allocator,
        nullptr,
        CFSTR("paravirtualized:%s"),
        vtId);
    if (!encoderId) {
        return kVTAllocationFailedErr;
    }

    const void *keys[1] = { kVTVideoEncoderSpecification_EncoderID };
    const void *values[1] = { encoderId };
    CFDictionaryRef specification = CFDictionaryCreate(
        allocator,
        keys,
        values,
        1,
        &kCFTypeDictionaryKeyCallBacks,
        &kCFTypeDictionaryValueCallBacks);
    CFRelease(encoderId);
    if (!specification) {
        return kVTAllocationFailedErr;
    }

    const OSStatus status = VTSelectAndCreateVideoEncoderInstance(
        codecType,
        allocator,
        specification,
        encoderOut);
    CFRelease(specification);
    return status;
}

} // extern "C"
