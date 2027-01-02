// SPDX-License-Identifier: BSD-2-Clause-Patent
// Darwin fixture. Call the actual collector with memory-only CVPixelBuffers.
// The benchmark entry point, VT sessions and registry queries are never run.
#define main unused_video_bench_main
#include "../../tools/lab/bench/video-vt-bench.m"
#undef main
#include <assert.h>

static const OSType nv12 = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
static const OSType p010 = kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;

static CVPixelBufferRef image(size_t w, size_t h, OSType format, BOOL surface) {
    NSDictionary *props = surface ? @{
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
        (id)kCVPixelBufferBytesPerRowAlignmentKey: @128,
        (id)kCVPixelBufferPlaneAlignmentKey: @4096,
        (id)kCVPixelBufferExtendedPixelsBottomKey: @16
    } : nil;
    CVPixelBufferRef pb = NULL;
    CVReturn rc = CVPixelBufferCreate(kCFAllocatorDefault, w, h, format, (__bridge CFDictionaryRef)props, &pb);
    assert(rc == kCVReturnSuccess && pb);
    assert((CVPixelBufferGetIOSurface(pb) != NULL) == surface);
    return pb;
}

static CeilingCollector *collector(size_t n, size_t warmup, MuyuOutputSpec spec) {
    CeilingCollector *col = [[CeilingCollector alloc] init];
    assert(col && muyu_delivery_init(&col->delivery, n, spec));
    col.warmupFrames = (NSInteger)warmup;
    col.inflightSem = dispatch_semaphore_create(0);
    return col;
}

static void output(CeilingCollector *col, uintptr_t index, CVPixelBufferRef pb,
                   OSStatus status, VTDecodeInfoFlags flags) {
    ceiling_output_cb((__bridge void *)col, (void *)index, status, flags, pb, kCMTimeInvalid, kCMTimeInvalid);
}

static void verify_signals(CeilingCollector *col, size_t n) {
    for (size_t i = 0; i < n; ++i) assert(!dispatch_semaphore_wait(col.inflightSem, DISPATCH_TIME_NOW));
    assert(dispatch_semaphore_wait(col.inflightSem, DISPATCH_TIME_NOW) != 0);
}

static void valid(OSType format) {
    CVPixelBufferRef pb = image(3840, 2160, format, YES);
    CeilingCollector *col = collector(7200, 120, (MuyuOutputSpec){3840, 2160, format});
    // Deliberately reuse a surface. The evidence counts valid metadata,
    // never pixel contents, uniqueness of surfaces, or actual decoder speed.
    for (size_t i = 0; i < 7200; ++i) {
        muyu_delivery_submit(&col->delivery, i, monotonic_ns() - 1);
        output(col, i, pb, noErr, 0);
    }
    verify_signals(col, 7200);
    MuyuDeliveryStats s = muyu_delivery_stats(&col->delivery, 120);
    assert(s.complete && s.measured == 7080 && !s.errors && !s.drops && s.delivered == 7200);
    assert(col.hasIOSurface && col.surfaceFormat == format && col.surfacePlanes == 2);
    NSDictionary *evidence = delivery_evidence(&s);
    assert(CFGetTypeID((__bridge CFTypeRef)evidence[@"complete"]) == CFBooleanGetTypeID());
    assert([evidence[@"complete"] boolValue] && ![evidence[@"pixel_content_verified"] boolValue]);
    for (NSString *field in @[@"callbacks", @"unique_callbacks", @"submitted", @"validated_frames"]) {
        assert([evidence[field] integerValue] == 7200);
    }
    assert([NSJSONSerialization isValidJSONObject:evidence]);
    printf("4K %s: 7200 valid callbacks, 7080 intervals, no pixel claim\n", fourcc_string(format).UTF8String);
    CVPixelBufferRelease(pb);
}

static void failures(void) {
    CVPixelBufferRef good = image(64, 32, nv12, YES);
    CVPixelBufferRef size = image(66, 34, nv12, YES);
    CVPixelBufferRef wrong = image(64, 32, p010, YES);
    CVPixelBufferRef plain = image(64, 32, nv12, NO);
    CeilingCollector *col = collector(9, 0, (MuyuOutputSpec){64, 32, nv12});
    for (size_t i = 0; i < 8; ++i) muyu_delivery_submit(&col->delivery, i, monotonic_ns()-1);
    output(col, 0, good, noErr, 0);
    const uint64_t first = col->delivery.slots[0].completeNs;
    output(col, 0, good, noErr, 0);
    assert(col->delivery.slots[0].completeNs == first);
    output(col, 1, NULL, noErr, 0);
    output(col, 2, size, noErr, 0);
    output(col, 3, wrong, noErr, 0);
    output(col, 4, plain, noErr, 0);
    output(col, 5, NULL, -12911, 0);
    ceiling_release_slot(col, 5, MUYU_SYNC_ERROR);
    output(col, 6, NULL, noErr, kVTDecodeInfo_FrameDropped);
    ceiling_release_slot(col, 6, MUYU_DROPPED);
    // Index 7 is missing. Neither an early nor an unknown callback may
    // release its credit. The final cleanup will return it once.
    output(col, 8, good, noErr, 0);
    output(col, UINTPTR_MAX, good, noErr, 0);
    verify_signals(col, 7);
    for (size_t i = 0; i < 8; ++i) ceiling_release_slot(col, i, 0);
    verify_signals(col, 1);
    MuyuDeliveryStats s = muyu_delivery_stats(&col->delivery, 0);
    assert(!s.complete && !s.fps && s.errors == 9 && s.drops == 1 && s.delivered == 1);
    assert(s.callbacks == 10 && s.uniqueCallbacks == 7 && s.missing == 1 && s.duplicates == 1);
    assert(s.invalidIndices == 1 && s.notSubmitted == 1 && s.nullImages == 1 && s.noSurface == 1);
    assert(s.wrongFormat == 1 && s.wrongSize == 1 && s.wrongPlanes == 1);
    assert(s.callbackErrors == 1 && s.syncErrors == 1 && atomic_load(&col->firstCbError) == -12911);
    assert(![delivery_evidence(&s)[@"complete"] boolValue]);
    CVPixelBufferRelease(good); CVPixelBufferRelease(size);
    CVPixelBufferRelease(wrong); CVPixelBufferRelease(plain);
    puts("Rejected missing image/surface, wrong format/size, invalid/reused index, missing callback and duplicate status");
}

int main(void) {
    @autoreleasepool {
        valid(nv12);
        valid(p010);
        failures();
    }
    return 0;
}
