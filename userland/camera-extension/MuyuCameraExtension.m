// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// MuyuCameraExtension.m - System-wide CoreMediaIO camera extension for
// Xiaomi Pad 7 Pro (muyu, SM8635). Bridges MuyuCameraUserClient ABI v2 live
// RAW10 frames directly into IOSurface-backed BT.709 420v / 32BGRA
// CMSampleBuffers for macOS apps.

#import <AVFoundation/AVError.h>
#import <CoreFoundation/CoreFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreMediaIO/CoreMediaIO.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <mach/mach_time.h>
#import <os/log.h>
#import <stdatomic.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>

#include "MuyuCameraABI.h"
#include "MuyuCameraConfig.h"
#include "MuyuCameraFocus.h"
#include "MuyuCameraIsp.h"

static os_log_t gLog;

enum {
    kMuyuFormat720p420v = 0,
    kMuyuFormat960p420v = 1,
    kMuyuFormatVga420v  = 2,
    kMuyuFormatVgaBgra  = 3,
    kMuyuFormatCount    = 4,
};

enum {
    kMuyuFps         = 30,
    kMuyuPoolBuffers = 24,
};

typedef struct {
    io_connect_t      conn;
    mach_vm_address_t ringAddr;
    mach_vm_size_t    ringLen;
} MuyuLiveSession;

typedef struct {
    uint32_t width;
    uint32_t height;
    OSType   pixelFormat;
    int      is420v;
} MuyuFormatSpec;

static const MuyuFormatSpec kFormats[kMuyuFormatCount] = {
    { 1280u, 720u, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1 },
    { 1280u, 960u, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1 },
    {  640u, 480u, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1 },
    {  640u, 480u, kCVPixelFormatType_32BGRA,                       0 },
};

static NSString *muyuSystemCountryCode(void)
{
    // Running under _cmiodalassistants: read system-wide /Library/Preferences/.GlobalPreferences first.
    CFPropertyListRef country = CFPreferencesCopyValue(
        CFSTR("Country"), kCFPreferencesAnyApplication,
        kCFPreferencesAnyUser, kCFPreferencesAnyHost);
    if (country) {
        NSString *cc = (CFGetTypeID(country) == CFStringGetTypeID())
                           ? [(__bridge NSString *)country copy]
                           : nil;
        CFRelease(country);
        if (cc.length == 2) return cc;
    }
    CFPropertyListRef localeId = CFPreferencesCopyValue(
        CFSTR("AppleLocale"), kCFPreferencesAnyApplication,
        kCFPreferencesAnyUser, kCFPreferencesAnyHost);
    if (localeId) {
        NSString *ident = (CFGetTypeID(localeId) == CFStringGetTypeID())
                              ? [(__bridge NSString *)localeId copy]
                              : nil;
        CFRelease(localeId);
        if (ident.length) {
            NSString *cc = [[NSLocale localeWithLocaleIdentifier:ident] objectForKey:NSLocaleCountryCode];
            if (cc.length == 2) return cc;
        }
    }
    return [[NSLocale autoupdatingCurrentLocale] objectForKey:NSLocaleCountryCode];
}

static uint32_t muyuPreferredAntiBandingHz(void)
{
    // Optional system-wide override: /Library/Preferences/org.muyu.camera.extension.plist
    // (AntiBandingHz: 0, 50, or 60).
    int hasPref = 0;
    int64_t prefVal = -1;
    CFPropertyListRef pref = CFPreferencesCopyValue(
        CFSTR("AntiBandingHz"), CFSTR(kMuyuCameraExtensionId),
        kCFPreferencesAnyUser, kCFPreferencesAnyHost);
    if (pref) {
        if (CFGetTypeID(pref) == CFNumberGetTypeID() &&
            CFNumberGetValue((CFNumberRef)pref, kCFNumberSInt64Type, &prefVal)) {
            hasPref = 1;
        }
        CFRelease(pref);
    }
    NSString *cc = muyuSystemCountryCode();
    return muyuAntiBandingFromPref(prefVal, hasPref, cc ? cc.UTF8String : NULL);
}

static uint64_t muyuTicksToNs(uint64_t ticks)
{
    static mach_timebase_info_data_t tb = {0, 0};
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        mach_timebase_info(&tb);
    });
    if (!tb.denom) return ticks;
    return (uint64_t)(((__uint128_t)ticks * tb.numer) / tb.denom);
}

static NSDictionary *muyuTimeDict(CMTime t)
{
    return CFBridgingRelease(CMTimeCopyAsDictionary(t, kCFAllocatorDefault));
}

static BOOL muyuMakeFormatDescription(const MuyuFormatSpec *spec, CMFormatDescriptionRef *outDesc)
{
    NSDictionary *ext = nil;
    if (spec->is420v) {
        ext = @{
            (__bridge NSString *)kCMFormatDescriptionExtension_ColorPrimaries :
                (__bridge NSString *)kCMFormatDescriptionColorPrimaries_ITU_R_709_2,
            (__bridge NSString *)kCMFormatDescriptionExtension_TransferFunction :
                (__bridge NSString *)kCMFormatDescriptionTransferFunction_ITU_R_709_2,
            (__bridge NSString *)kCMFormatDescriptionExtension_YCbCrMatrix :
                (__bridge NSString *)kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2,
        };
    }
    const OSStatus st = CMVideoFormatDescriptionCreate(
        kCFAllocatorDefault, spec->pixelFormat,
        (int32_t)spec->width, (int32_t)spec->height,
        (__bridge CFDictionaryRef)ext, outDesc);
    return st == noErr && *outDesc != NULL;
}

static BOOL muyuMakePool(const MuyuFormatSpec *spec, CVPixelBufferPoolRef *outPool)
{
    NSDictionary *poolAttrs = @{
        (__bridge NSString *)kCVPixelBufferPoolMinimumBufferCountKey : @(kMuyuPoolBuffers),
    };
    NSDictionary *pbAttrs = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(spec->pixelFormat),
        (__bridge NSString *)kCVPixelBufferWidthKey : @(spec->width),
        (__bridge NSString *)kCVPixelBufferHeightKey : @(spec->height),
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{},
        (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey : @YES,
    };
    const CVReturn cvr = CVPixelBufferPoolCreate(
        kCFAllocatorDefault, (__bridge CFDictionaryRef)poolAttrs,
        (__bridge CFDictionaryRef)pbAttrs, outPool);
    return cvr == kCVReturnSuccess && *outPool != NULL;
}

static void muyuAttachColorSpace(CVPixelBufferRef pb, int is420v)
{
    if (!is420v) return;
    CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
}

// ----------------------------------------------------------------------------- Stream Source

@interface MuyuCameraStreamSource : NSObject <CMIOExtensionStreamSource>
@property(nonatomic, strong) CMIOExtensionStream *stream;
@property(nonatomic, readonly) uint32_t sensor;
- (instancetype)initWithLocalizedName:(NSString *)name
                             streamID:(NSUUID *)streamID
                               sensor:(uint32_t)sensor;
@end

@implementation MuyuCameraStreamSource {
    uint32_t _sensor;
    NSArray<CMIOExtensionStreamFormat *> *_formats;
    CMFormatDescriptionRef _descs[kMuyuFormatCount];
    CVPixelBufferPoolRef _pools[kMuyuFormatCount];

    NSObject *_stateLock;
    NSUInteger _activeFormatIndex;
    CMTime _frameDuration;
    CMTime _maxFrameDuration;

    NSObject *_lifecycleLock;
    uint64_t _nextGen;
    _Atomic(uint64_t) _activeGen;
    dispatch_queue_t _captureQueue;
    dispatch_group_t _captureGroup;
}

@synthesize stream = _stream;
@synthesize sensor = _sensor;

- (instancetype)initWithLocalizedName:(NSString *)name
                             streamID:(NSUUID *)streamID
                               sensor:(uint32_t)sensor
{
    self = [super init];
    if (!self) return nil;
    _sensor = sensor;
    _stateLock = [NSObject new];
    _lifecycleLock = [NSObject new];
    _activeFormatIndex = kMuyuFormat720p420v;
    _frameDuration = CMTimeMake(1, kMuyuFps);
    _maxFrameDuration = CMTimeMake(1, kMuyuFps);
    _nextGen = 0;
    atomic_init(&_activeGen, 0);

    dispatch_queue_attr_t qattr =
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
    _captureQueue = dispatch_queue_create("org.muyu.camera.capture", qattr);
    _captureGroup = dispatch_group_create();

    NSMutableArray<CMIOExtensionStreamFormat *> *fmts =
        [NSMutableArray arrayWithCapacity:kMuyuFormatCount];
    for (NSUInteger i = 0; i < kMuyuFormatCount; ++i) {
        if (!muyuMakeFormatDescription(&kFormats[i], &_descs[i]) ||
            !muyuMakePool(&kFormats[i], &_pools[i])) {
            os_log_error(gLog, "failed to create format/pool %lu", (unsigned long)i);
            return nil;
        }
        CMIOExtensionStreamFormat *fmt =
            [CMIOExtensionStreamFormat streamFormatWithFormatDescription:_descs[i]
                                                        maxFrameDuration:CMTimeMake(1, kMuyuFps)
                                                        minFrameDuration:CMTimeMake(1, kMuyuFps)
                                                     validFrameDurations:nil];
        [fmts addObject:fmt];
    }
    _formats = [fmts copy];
    _stream = [CMIOExtensionStream streamWithLocalizedName:name
                                                  streamID:streamID
                                                 direction:CMIOExtensionStreamDirectionSource
                                                 clockType:CMIOExtensionStreamClockTypeHostTime
                                                    source:self];
    return self;
}

- (void)dealloc
{
    [self stopStreamAndReturnError:NULL];
    for (NSUInteger i = 0; i < kMuyuFormatCount; ++i) {
        if (_descs[i]) CFRelease(_descs[i]);
        if (_pools[i]) CVPixelBufferPoolRelease(_pools[i]);
    }
}

- (NSArray<CMIOExtensionStreamFormat *> *)formats
{
    return _formats;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
    return [NSSet setWithObjects:
        CMIOExtensionPropertyStreamActiveFormatIndex,
        CMIOExtensionPropertyStreamFrameDuration,
        CMIOExtensionPropertyStreamMaxFrameDuration,
        nil];
}

- (CMIOExtensionStreamProperties *)streamPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                           error:(NSError **)outError
{
    (void)outError;
    CMIOExtensionStreamProperties *p = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
    @synchronized(_stateLock) {
        if ([properties containsObject:CMIOExtensionPropertyStreamActiveFormatIndex]) {
            p.activeFormatIndex = @(_activeFormatIndex);
        }
        if ([properties containsObject:CMIOExtensionPropertyStreamFrameDuration]) {
            p.frameDuration = muyuTimeDict(_frameDuration);
        }
        if ([properties containsObject:CMIOExtensionPropertyStreamMaxFrameDuration]) {
            p.maxFrameDuration = muyuTimeDict(_maxFrameDuration);
        }
    }
    return p;
}

- (BOOL)setStreamProperties:(CMIOExtensionStreamProperties *)streamProperties error:(NSError **)outError
{
    BOOL setFmt = NO;
    NSUInteger nextFmt = 0;
    if (streamProperties.activeFormatIndex) {
        const NSInteger idx = streamProperties.activeFormatIndex.integerValue;
        if (idx < 0 || idx >= kMuyuFormatCount) {
            if (outError) {
                *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:paramErr userInfo:nil];
            }
            return NO;
        }
        setFmt = YES;
        nextFmt = (NSUInteger)idx;
    }

    BOOL setDur = NO;
    if (streamProperties.frameDuration) {
        CMTime d = CMTimeMakeFromDictionary((__bridge CFDictionaryRef)streamProperties.frameDuration);
        if (!CMTIME_IS_NUMERIC(d) || d.value <= 0 || d.timescale <= 0) {
            if (outError) {
                *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:paramErr userInfo:nil];
            }
            return NO;
        }
        setDur = YES;
    }

    BOOL setMaxDur = NO;
    if (streamProperties.maxFrameDuration) {
        CMTime d = CMTimeMakeFromDictionary((__bridge CFDictionaryRef)streamProperties.maxFrameDuration);
        if (!CMTIME_IS_NUMERIC(d) || d.value <= 0 || d.timescale <= 0) {
            if (outError) {
                *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:paramErr userInfo:nil];
            }
            return NO;
        }
        setMaxDur = YES;
    }

    NSMutableDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *changed =
        [NSMutableDictionary dictionary];
    const CMTime fixedDur = CMTimeMake(1, kMuyuFps);
    @synchronized(_stateLock) {
        if (setFmt) {
            _activeFormatIndex = nextFmt;
            changed[CMIOExtensionPropertyStreamActiveFormatIndex] =
                [CMIOExtensionPropertyState propertyStateWithValue:@(_activeFormatIndex)];
        }
        if (setDur) {
            _frameDuration = fixedDur;
            changed[CMIOExtensionPropertyStreamFrameDuration] =
                [CMIOExtensionPropertyState propertyStateWithValue:muyuTimeDict(_frameDuration)];
        }
        if (setMaxDur) {
            _maxFrameDuration = fixedDur;
            changed[CMIOExtensionPropertyStreamMaxFrameDuration] =
                [CMIOExtensionPropertyState propertyStateWithValue:muyuTimeDict(_maxFrameDuration)];
        }
    }
    if (changed.count) [self.stream notifyPropertiesChanged:changed];
    return YES;
}

- (BOOL)authorizedToStartStreamForClient:(CMIOExtensionClient *)client
{
    (void)client;
    return YES;
}

- (BOOL)isActiveGeneration:(uint64_t)gen
{
    return atomic_load(&_activeGen) == gen;
}

- (BOOL)sleepInterruptibleMs:(uint32_t)totalMs generation:(uint64_t)gen
{
    const uint32_t stepMs = 50u;
    for (uint32_t elapsed = 0; elapsed < totalMs; elapsed += stepMs) {
        if (![self isActiveGeneration:gen]) return NO;
        usleep(stepMs * 1000u);
    }
    return [self isActiveGeneration:gen];
}

- (BOOL)openLiveSession:(MuyuLiveSession *)outSession error:(NSError **)outError
{
    memset(outSession, 0, sizeof(*outSession));
    io_service_t service = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching("MuyuCamera"));
    if (!service) {
        os_log_error(gLog, "MuyuCamera IOService not found");
        if (outError) {
            *outError = [NSError errorWithDomain:NSOSStatusErrorDomain
                                            code:AVErrorDeviceNotConnected
                                        userInfo:nil];
        }
        return NO;
    }

    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0u, &conn);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) {
        os_log_error(gLog, "MuyuCamera IOServiceOpen failed: 0x%x", kr);
        if (outError) {
            const NSInteger code = (kr == kIOReturnNoMemory) ? AVErrorOutOfMemory : AVErrorUnknown;
            *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:code userInfo:nil];
        }
        return NO;
    }

    const uint32_t antiBandingHz = muyuPreferredAntiBandingHz();
    const kern_return_t propKr = IOConnectSetCFProperty(
        conn, CFSTR("AntiBandingHz"), (__bridge CFNumberRef)@(antiBandingHz));
    if (propKr != KERN_SUCCESS) {
        os_log(gLog, "AntiBandingHz=%u not applied (0x%x); continuing with kernel default",
               antiBandingHz, propKr);
    }

    MuyuCameraLiveStartArgs startArgs = {
        .version = kMuyuCameraLiveVersion,
        .sensor  = _sensor,
    };
    kr = IOConnectCallStructMethod(conn, kMuyuCameraLiveStart, &startArgs, sizeof(startArgs), NULL, NULL);
    if (kr != KERN_SUCCESS) {
        IOServiceClose(conn);
        NSInteger code = AVErrorUnknown;
        if (kr == kIOReturnBusy) {
            code = AVErrorDeviceInUseByAnotherApplication;
            os_log(gLog, "kMuyuCameraLiveStart(sensor=%u) busy (0x%x)", _sensor, kr);
        } else {
            if (kr == kIOReturnNoMemory) code = AVErrorOutOfMemory;
            os_log_error(gLog, "kMuyuCameraLiveStart(sensor=%u) failed: 0x%x", _sensor, kr);
        }
        if (outError) {
            *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:code userInfo:nil];
        }
        return NO;
    }

    mach_vm_address_t ringAddr = 0;
    mach_vm_size_t ringLen = 0;
    kr = IOConnectMapMemory64(conn, kMuyuCameraMemoryRing, mach_task_self(), &ringAddr, &ringLen,
                              kIOMapAnywhere | kIOMapReadOnly);
    if (kr != KERN_SUCCESS || !ringAddr || ringLen < kMuyuCameraRingBytes) {
        os_log_error(gLog, "IOConnectMapMemory64(ring) failed: 0x%x len=%llu",
                     kr, (unsigned long long)ringLen);
        if (ringAddr) {
            (void)IOConnectUnmapMemory64(conn, kMuyuCameraMemoryRing, mach_task_self(), ringAddr);
        }
        MuyuCameraLiveStatus st = {0};
        size_t stSize = sizeof(st);
        (void)IOConnectCallStructMethod(conn, kMuyuCameraLiveStop, NULL, 0u, &st, &stSize);
        IOServiceClose(conn);
        if (outError) {
            const NSInteger code = (kr == kIOReturnNoMemory) ? AVErrorOutOfMemory : AVErrorUnknown;
            *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:code userInfo:nil];
        }
        return NO;
    }

    outSession->conn = conn;
    outSession->ringAddr = ringAddr;
    outSession->ringLen = ringLen;
    return YES;
}

- (void)closeLiveSession:(MuyuLiveSession *)session
                    sent:(uint64_t)sessionSent
                  stopOk:(BOOL *)outStopOk
                hwUnsafe:(BOOL *)outHwUnsafe
            streamFailed:(BOOL *)outStreamFailed
{
    MuyuCameraLiveStatus st = {0};
    size_t stSize = sizeof(st);
    const kern_return_t kr = IOConnectCallStructMethod(
        session->conn, kMuyuCameraLiveStop, NULL, 0u, &st, &stSize);
    (void)IOConnectUnmapMemory64(session->conn, kMuyuCameraMemoryRing, mach_task_self(), session->ringAddr);
    IOServiceClose(session->conn);
    memset(session, 0, sizeof(*session));

    os_log(gLog,
           "ABI 2 live stream stopped sensor=%u sent=%llu stopRc=0x%x state=%u step=%u cleanOff=%u produced=%llu dropped=%llu",
           _sensor, (unsigned long long)sessionSent, kr, st.state, st.failedStep, st.cleanOff,
           (unsigned long long)st.produced, (unsigned long long)st.dropped);

    // Fault-closed gating: stop immediately on unconfirmed teardown, guard/SMMU fault, or failed sensor stream.
    const BOOL stopOk = (kr == KERN_SUCCESS && stSize == sizeof(st));
    const BOOL hwUnsafe = (!stopOk || !st.cleanOff || st.guardFault || st.smmuFault);
    const BOOL streamFailed = (stopOk && (st.state == kMuyuCameraFailed || st.failedStep != 0u));
    if (outStopOk) *outStopOk = stopOk;
    if (outHwUnsafe) *outHwUnsafe = hwUnsafe;
    if (outStreamFailed) *outStreamFailed = streamFailed;
}

- (void)captureLoopForGeneration:(uint64_t)gen initialSession:(MuyuLiveSession)initialSession
{
    uint16_t *linBuf = NULL;
    size_t linCap = 0;
    MuyuIspDenoiseBuf denoiseBuf = {0};
    uint64_t totalSent = 0;
    uint64_t lastPtsNs = 0;
    unsigned consecutiveReconnects = 0;
    const unsigned kMaxReconnects = 3u;
    MuyuLiveSession session = initialSession;
    BOOL haveSession = (session.conn != IO_OBJECT_NULL);

    while ([self isActiveGeneration:gen]) {
        @autoreleasepool {
            if (!haveSession) {
                if (![self openLiveSession:&session error:NULL]) break;
                haveSession = YES;
            }
            const io_connect_t conn = session.conn;
            const mach_vm_address_t ringAddr = session.ringAddr;
            const mach_vm_size_t ringLen = session.ringLen;

            os_log(gLog, "ABI 2 live stream started sensor=%u ring=%llu bytes",
                   _sensor, (unsigned long long)ringLen);

            MuyuIspAwbState awb = {0};
            MuyuFocus focus = {0};
            muyuIspDenoiseReset(&denoiseBuf);
            uint64_t sessionSent = 0;
            uint64_t prevSeq = 0;
            BOOL haveSeq = NO;
            BOOL needReconnect = NO;
            BOOL hadDrop = NO;
            NSDictionary *poolAux = @{
                (__bridge NSString *)kCVPixelBufferPoolAllocationThresholdKey : @(kMuyuPoolBuffers),
            };

            while ([self isActiveGeneration:gen]) {
                @autoreleasepool {
                    MuyuCameraLiveFrame f = {0};
                    size_t fSize = sizeof(f);
                    kern_return_t kr = IOConnectCallStructMethod(
                        conn, kMuyuCameraLiveWait, NULL, 0u, &f, &fSize);
                    if (kr == kIOReturnTimeout) continue;
                    if (kr != KERN_SUCCESS) {
                        if ((kr == kIOReturnNotOpen || kr == kIOReturnAborted) &&
                            [self isActiveGeneration:gen]) {
                            os_log(gLog, "kMuyuCameraLiveWait interrupted (0x%x); checking stop status", kr);
                            needReconnect = YES;
                        } else {
                            os_log_error(gLog, "kMuyuCameraLiveWait failed: 0x%x", kr);
                        }
                        break;
                    }

                    const uint64_t offset = (uint64_t)f.slot * kMuyuCameraSlotBytes;
                    const BOOL valid =
                        (fSize == sizeof(f) &&
                         f.version == kMuyuCameraLiveVersion &&
                         f.sensor == _sensor &&
                         muyuIspSensorParams(f.sensor) != NULL &&
                         f.slot < kMuyuCameraSlots &&
                         f.width >= 8u && f.height >= 8u &&
                         (f.width & 3u) == 0u && (f.height & 1u) == 0u &&
                         f.bayer <= kMuyuCameraGbrg && f.black < 1023u &&
                         f.stride >= (uint64_t)(f.width / 4u) * 5u &&
                         (uint64_t)f.stride * f.height <= f.bytes &&
                         f.bytes <= kMuyuCameraSlotBytes &&
                         offset <= ringLen && f.bytes <= ringLen - offset);

                    if (valid && [self isActiveGeneration:gen]) {
                        if (haveSeq && f.sequence > prevSeq + 1u) hadDrop = YES;
                        prevSeq = f.sequence;
                        haveSeq = YES;

                        const uint8_t *rawPtr = (const uint8_t *)(uintptr_t)(ringAddr + offset);
                        const uint32_t prevScans = focus.scans;
                        muyuFocusLive(&focus, conn, rawPtr, f.bytes, &f);
                        if (focus.scans != prevScans) {
                            os_log(gLog, "focus %u: lens %u sharpness %.4f frame %llu",
                                   focus.scans, focus.want, focus.sharpness,
                                   (unsigned long long)f.sequence);
                        }

                        const size_t need = (size_t)f.width * f.height;
                        if (need > linCap) {
                            uint16_t *nextBuf = (uint16_t *)realloc(linBuf, need * sizeof(uint16_t));
                            if (nextBuf) {
                                linBuf = nextBuf;
                                linCap = need;
                            }
                        }

                        NSUInteger fmtIdx = kMuyuFormat720p420v;
                        CMTime frameDur = CMTimeMake(1, kMuyuFps);
                        @synchronized(_stateLock) {
                            fmtIdx = _activeFormatIndex;
                            frameDur = _frameDuration;
                        }
                        const MuyuFormatSpec *spec = &kFormats[fmtIdx];

                        CVPixelBufferRef pb = NULL;
                        const CVReturn cvr = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(
                            kCFAllocatorDefault, _pools[fmtIdx], (__bridge CFDictionaryRef)poolAux, &pb);

                        if (cvr == kCVReturnSuccess && pb && linBuf && linCap >= need) {
                            muyuAttachColorSpace(pb, spec->is420v);
                            if (CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess) {
                                uint8_t *p0 = NULL;
                                uint8_t *p1 = NULL;
                                size_t s0 = 0, s1 = 0;
                                if (spec->is420v) {
                                    p0 = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
                                    p1 = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
                                    s0 = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                                    s1 = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
                                } else {
                                    p0 = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
                                    s0 = CVPixelBufferGetBytesPerRow(pb);
                                }

                                const float sensorGain = muyuIspSensorGain(f.gain, f.gainUnit);
                                const int ispRc = muyuIspRenderSensor(
                                    _sensor, rawPtr, f.bytes, f.width, f.height, f.stride, f.bayer, f.black,
                                    linBuf, linCap, &awb, sensorGain, &denoiseBuf,
                                    spec->is420v, p0, s0, p1, s1, spec->width, spec->height);
                                CVPixelBufferUnlockBaseAddress(pb, 0);

                                if (ispRc == 0) {
                                    uint64_t hostNs = f.sofTicks
                                                          ? muyuTicksToNs(f.sofTicks)
                                                          : muyuTicksToNs(mach_absolute_time());
                                    if (hostNs <= lastPtsNs) hostNs = lastPtsNs + 1000ULL;
                                    lastPtsNs = hostNs;

                                    CMSampleTimingInfo timing = {
                                        .duration              = frameDur,
                                        .presentationTimeStamp = CMTimeMake((int64_t)hostNs, 1000000000),
                                        .decodeTimeStamp       = kCMTimeInvalid,
                                    };
                                    CMSampleBufferRef sb = NULL;
                                    const OSStatus st = CMSampleBufferCreateForImageBuffer(
                                        kCFAllocatorDefault, pb, true, NULL, NULL,
                                        _descs[fmtIdx], &timing, &sb);
                                    if (st == noErr && sb) {
                                        CMIOExtensionStreamDiscontinuityFlags disc =
                                            CMIOExtensionStreamDiscontinuityFlagNone;
                                        if (sessionSent == 0) {
                                            disc |= CMIOExtensionStreamDiscontinuityFlagTime;
                                        }
                                        if (hadDrop) {
                                            disc |= CMIOExtensionStreamDiscontinuityFlagSampleDropped;
                                            hadDrop = NO;
                                        }
                                        [self.stream sendSampleBuffer:sb
                                                        discontinuity:disc
                                                hostTimeInNanoseconds:hostNs];
                                        CFRelease(sb);
                                        ++sessionSent;
                                        ++totalSent;
                                        consecutiveReconnects = 0;
                                        if (sessionSent == 1 || (sessionSent % 150) == 0) {
                                            os_log_debug(gLog,
                                                         "delivered frames=%llu sensor=%u src=%ux%u dst=%ux%u fmt=%lu exp=%u gain=%u(%.2fx) awb=%.2f/%.2f dig=%.2f",
                                                         (unsigned long long)totalSent, _sensor,
                                                         f.width, f.height, spec->width, spec->height,
                                                         (unsigned long)fmtIdx, f.exposure, f.gain,
                                                         (double)sensorGain, awb.gainR, awb.gainB, awb.digital);
                                        }
                                    } else {
                                        hadDrop = YES;
                                    }
                                } else {
                                    hadDrop = YES;
                                }
                            } else {
                                hadDrop = YES;
                            }
                            CVPixelBufferRelease(pb);
                        } else {
                            hadDrop = YES;
                            if (pb) CVPixelBufferRelease(pb);
                        }
                    } else if ([self isActiveGeneration:gen]) {
                        hadDrop = YES;
                    }

                    MuyuCameraLiveReleaseArgs rel = {
                        .version  = kMuyuCameraLiveVersion,
                        .slot     = f.slot,
                        .sequence = f.sequence,
                    };
                    kr = IOConnectCallStructMethod(
                        conn, kMuyuCameraLiveRelease, &rel, sizeof(rel), NULL, NULL);
                    if (kr != KERN_SUCCESS) {
                        if (kr == kIOReturnNotOpen && [self isActiveGeneration:gen]) {
                            needReconnect = YES;
                        } else {
                            os_log_error(gLog, "kMuyuCameraLiveRelease failed: 0x%x", kr);
                        }
                        break;
                    }
                }
            }

            BOOL hwUnsafe = NO, streamFailed = NO;
            [self closeLiveSession:&session
                              sent:sessionSent
                            stopOk:NULL
                          hwUnsafe:&hwUnsafe
                      streamFailed:&streamFailed];
            haveSession = NO;

            if (needReconnect && !hwUnsafe && !streamFailed &&
                ++consecutiveReconnects <= kMaxReconnects && [self isActiveGeneration:gen]) {
                if ([self sleepInterruptibleMs:350u generation:gen]) continue;
            }
            break;
        }
    }

    if (haveSession) {
        [self closeLiveSession:&session sent:0 stopOk:NULL hwUnsafe:NULL streamFailed:NULL];
    }

    free(linBuf);
    muyuIspDenoiseFree(&denoiseBuf);
    uint64_t expected = gen;
    atomic_compare_exchange_strong(&_activeGen, &expected, 0);
}

- (BOOL)startStreamAndReturnError:(NSError **)outError
{
    @synchronized(_lifecycleLock) {
        if (atomic_load(&_activeGen) != 0) return YES;
        MuyuLiveSession session = {0};
        if (![self openLiveSession:&session error:outError]) return NO;
        const uint64_t gen = ++_nextGen;
        os_log(gLog, "startStream sensor=%u gen=%llu", _sensor, (unsigned long long)gen);
        atomic_store(&_activeGen, gen);
        dispatch_group_async(_captureGroup, _captureQueue, ^{
            [self captureLoopForGeneration:gen initialSession:session];
        });
    }
    return YES;
}

- (BOOL)stopStreamAndReturnError:(NSError **)outError
{
    const int64_t stopWaitNs = 9LL * NSEC_PER_SEC;
    @synchronized(_lifecycleLock) {
        if (atomic_exchange(&_activeGen, 0) != 0) {
            os_log(gLog, "stopStream sensor=%u", _sensor);
        }
        if (dispatch_group_wait(_captureGroup, dispatch_time(DISPATCH_TIME_NOW, stopWaitNs)) != 0) {
            os_log_error(gLog, "stopStream sensor=%u timed out waiting for capture teardown", _sensor);
            if (outError) {
                *outError = [NSError errorWithDomain:NSPOSIXErrorDomain code:ETIMEDOUT userInfo:nil];
            }
            return NO;
        }
    }
    return YES;
}

@end

// ----------------------------------------------------------------------------- Device Source

@interface MuyuCameraDeviceSource : NSObject <CMIOExtensionDeviceSource>
@property(nonatomic, strong) CMIOExtensionDevice *device;
@property(nonatomic, strong) MuyuCameraStreamSource *streamSource;
- (instancetype)initWithLocalizedName:(NSString *)name
                             deviceID:(NSUUID *)deviceID
                             streamID:(NSUUID *)streamID
                               sensor:(uint32_t)sensor
                        transportType:(uint32_t)transportType
                    canBeDefaultInput:(BOOL)canBeDefaultInput;
@end

@implementation MuyuCameraDeviceSource {
    uint32_t _transportType;
    BOOL _canBeDefaultInput;
}

- (instancetype)initWithLocalizedName:(NSString *)name
                             deviceID:(NSUUID *)deviceID
                             streamID:(NSUUID *)streamID
                               sensor:(uint32_t)sensor
                        transportType:(uint32_t)transportType
                    canBeDefaultInput:(BOOL)canBeDefaultInput
{
    self = [super init];
    if (!self) return nil;
    _transportType = transportType;
    _canBeDefaultInput = canBeDefaultInput;
    _device = [CMIOExtensionDevice deviceWithLocalizedName:name
                                                  deviceID:deviceID
                                            legacyDeviceID:deviceID.UUIDString
                                                    source:self];
    _streamSource = [[MuyuCameraStreamSource alloc] initWithLocalizedName:name
                                                                 streamID:streamID
                                                                   sensor:sensor];
    if (!_device || !_streamSource) return nil;

    NSError *err = nil;
    if (![_device addStream:_streamSource.stream error:&err]) {
        os_log_error(gLog, "addStream(%{public}@) failed: %{public}@", name, err);
        return nil;
    }
    return self;
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
    return [NSSet setWithObjects:
        CMIOExtensionPropertyDeviceModel,
        CMIOExtensionPropertyDeviceTransportType,
        CMIOExtensionPropertyDeviceIsSuspended,
        CMIOExtensionPropertyDeviceCanBeDefaultInputDevice,
        nil];
}

- (CMIOExtensionDeviceProperties *)devicePropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                           error:(NSError **)outError
{
    (void)outError;
    CMIOExtensionDeviceProperties *p = [CMIOExtensionDeviceProperties devicePropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyDeviceModel]) {
        p.model = @kMuyuCameraDeviceModel;
    }
    if ([properties containsObject:CMIOExtensionPropertyDeviceTransportType]) {
        p.transportType = @(_transportType);
    }
    if ([properties containsObject:CMIOExtensionPropertyDeviceIsSuspended]) {
        p.suspended = @NO;
    }
    if ([properties containsObject:CMIOExtensionPropertyDeviceCanBeDefaultInputDevice]) {
        [p setPropertyState:[CMIOExtensionPropertyState
                                propertyStateWithValue:@(_canBeDefaultInput)
                                            attributes:CMIOExtensionPropertyAttributes.readOnlyPropertyAttribute]
                forProperty:CMIOExtensionPropertyDeviceCanBeDefaultInputDevice];
    }
    return p;
}

- (BOOL)setDeviceProperties:(CMIOExtensionDeviceProperties *)deviceProperties error:(NSError **)outError
{
    (void)deviceProperties;
    (void)outError;
    return YES;
}

@end

// ----------------------------------------------------------------------------- Provider Source

@interface MuyuCameraProviderSource : NSObject <CMIOExtensionProviderSource>
@property(nonatomic, strong) CMIOExtensionProvider *provider;
@property(nonatomic, strong) NSArray<MuyuCameraDeviceSource *> *deviceSources;
- (instancetype)initWithClientQueue:(dispatch_queue_t)clientQueue;
@end

@implementation MuyuCameraProviderSource

- (instancetype)initWithClientQueue:(dispatch_queue_t)clientQueue
{
    self = [super init];
    if (!self) return nil;
    _provider = [CMIOExtensionProvider providerWithSource:self clientQueue:clientQueue];

    NSMutableArray<MuyuCameraDeviceSource *> *devs =
        [NSMutableArray arrayWithCapacity:kMuyuCameraDeviceCount];
    for (NSUInteger i = 0; i < kMuyuCameraDeviceCount; ++i) {
        const MuyuCameraDeviceMeta *spec = &kMuyuCameraDevices[i];
        NSString *name = [NSString stringWithUTF8String:spec->name];
        NSUUID *devId = [[NSUUID alloc] initWithUUIDString:[NSString stringWithUTF8String:spec->deviceUUID]];
        NSUUID *strId = [[NSUUID alloc] initWithUUIDString:[NSString stringWithUTF8String:spec->streamUUID]];
        MuyuCameraDeviceSource *dev =
            [[MuyuCameraDeviceSource alloc] initWithLocalizedName:name
                                                         deviceID:devId
                                                         streamID:strId
                                                           sensor:spec->sensor
                                                    transportType:spec->transportType
                                                canBeDefaultInput:(spec->canBeDefaultInput != 0)];
        if (!dev) return nil;
        NSError *err = nil;
        if (![_provider addDevice:dev.device error:&err]) {
            os_log_error(gLog, "addDevice(%{public}@) failed: %{public}@", name, err);
            return nil;
        }
        [devs addObject:dev];
    }
    _deviceSources = [devs copy];
    return self;
}

- (BOOL)connectClient:(CMIOExtensionClient *)client error:(NSError **)outError
{
    (void)outError;
    os_log(gLog, "client connected: %{public}@", client.clientID);
    return YES;
}

- (void)disconnectClient:(CMIOExtensionClient *)client
{
    os_log(gLog, "client disconnected: %{public}@", client.clientID);
}

- (NSSet<CMIOExtensionProperty> *)availableProperties
{
    return [NSSet setWithObjects:
        CMIOExtensionPropertyProviderName,
        CMIOExtensionPropertyProviderManufacturer,
        nil];
}

- (CMIOExtensionProviderProperties *)providerPropertiesForProperties:(NSSet<CMIOExtensionProperty> *)properties
                                                               error:(NSError **)outError
{
    (void)outError;
    CMIOExtensionProviderProperties *p = [CMIOExtensionProviderProperties providerPropertiesWithDictionary:@{}];
    if ([properties containsObject:CMIOExtensionPropertyProviderName]) {
        p.name = @kMuyuCameraProviderName;
    }
    if ([properties containsObject:CMIOExtensionPropertyProviderManufacturer]) {
        p.manufacturer = @kMuyuCameraManufacturer;
    }
    return p;
}

- (BOOL)setProviderProperties:(CMIOExtensionProviderProperties *)providerProperties error:(NSError **)outError
{
    (void)providerProperties;
    (void)outError;
    return YES;
}

@end

static MuyuCameraProviderSource *gProviderSource;

int main(void)
{
    @autoreleasepool {
        gLog = os_log_create(kMuyuCameraExtensionId, "provider");
        os_log(gLog, "MuyuCameraExtension starting (uid=%u euid=%u)",
               (unsigned)getuid(), (unsigned)geteuid());
        // CMIOExtensionProvider.source is weak; hold in a static global so ARC keeps it alive.
        gProviderSource = [[MuyuCameraProviderSource alloc] initWithClientQueue:nil];
        if (!gProviderSource) {
            os_log_error(gLog, "failed to initialize MuyuCameraProviderSource");
            return 1;
        }
        [CMIOExtensionProvider startServiceWithProvider:gProviderSource.provider];
        CFRunLoopRun();
    }
    return 0;
}
