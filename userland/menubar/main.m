// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lightweight macOS menu-bar utility (MuyuControl) for Xiaomi Pad 7 Pro (muyu, SM8635).
// Clean-room implementation using public AppKit/IOKit/CoreFoundation APIs and the
// repository's Stage 0 boot mailbox (ErhaiBootMailbox) and muyu-config CLI.
//
// Zero-polling default: refreshes on menu open, IOPS power-source events, and
// distributed preference notifications (org.muyu.rotate.prefs).
// Pass --interval <sec> (>0) to additionally update the menu-bar title on a coalesced timer.
//
// SM8635 hardware calibration notes:
// - PMIC thermal zone & Adreno 735 live OPP ceiling clamping 待对照 muyu 实时 FDT/厂商模块核实.
// - CSOT O81 backlight curve & PianoDpu shadow refresh timing 待对照 muyu 实时 FDT/厂商模块核实.

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreServices/CoreServices.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/ps/IOPSKeys.h>
#import <IOKit/ps/IOPowerSources.h>

#include "MuyuControlCore.h"

#include <dlfcn.h>
#include <objc/message.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <time.h>

typedef struct {
    int hour;
    int minute;
} MuyuCBTime;

typedef struct {
    MuyuCBTime fromTime;
    MuyuCBTime toTime;
} MuyuCBSchedule;

typedef struct {
    BOOL active;
    BOOL enabled;
    BOOL sunSchedulePermitted;
    int mode;
    MuyuCBSchedule schedule;
    unsigned long long disableFlags;
    BOOL available;
} MuyuCBBlueLightStatus;

static void *loadCoreBrightness(void) {
    static void *handle = NULL;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        handle = dlopen("/System/Library/PrivateFrameworks/CoreBrightness.framework/CoreBrightness",
                        RTLD_LAZY | RTLD_LOCAL);
    });
    return handle;
}

static MuyuDisplayColorState readDisplayColorState(void) {
    MuyuDisplayColorState st;
    memset(&st, 0, sizeof(st));
    if (!loadCoreBrightness()) {
        return st;
    }
    Class blCls = NSClassFromString(@"CBBlueLightClient");
    if (blCls) {
        SEL supSel = sel_registerName("supportsBlueLightReduction");
        BOOL supported = [blCls respondsToSelector:supSel]
            ? ((BOOL (*)(id, SEL))objc_msgSend)(blCls, supSel)
            : NO;
        if (supported) {
            id client = [[blCls alloc] init];
            SEL getSel = sel_registerName("getBlueLightStatus:");
            if (client && [client respondsToSelector:getSel]) {
                MuyuCBBlueLightStatus bl;
                memset(&bl, 0, sizeof(bl));
                if (((BOOL (*)(id, SEL, MuyuCBBlueLightStatus *))objc_msgSend)(client, getSel, &bl)) {
                    st.night_shift_available = bl.available ? true : false;
                    st.night_shift_enabled = bl.enabled ? true : false;
                }
            }
        }
    }
    Class ttCls = NSClassFromString(@"CBTrueToneClient");
    if (ttCls) {
        id client = [[ttCls alloc] init];
        SEL supSel = sel_registerName("supported");
        SEL availSel = sel_registerName("available");
        SEL enSel = sel_registerName("enabled");
        if (client && [client respondsToSelector:supSel] && [client respondsToSelector:enSel]) {
            BOOL supported = ((BOOL (*)(id, SEL))objc_msgSend)(client, supSel);
            BOOL available = [client respondsToSelector:availSel]
                ? ((BOOL (*)(id, SEL))objc_msgSend)(client, availSel)
                : supported;
            if (supported && available) {
                st.true_tone_available = true;
                st.true_tone_enabled = ((BOOL (*)(id, SEL))objc_msgSend)(client, enSel) ? true : false;
            }
        }
    }
    return st;
}

static BOOL setNightShiftEnabled(BOOL enabled, NSString **errOut) {
    if (!loadCoreBrightness()) {
        if (errOut) *errOut = @"CoreBrightness unavailable";
        return NO;
    }
    Class blCls = NSClassFromString(@"CBBlueLightClient");
    if (!blCls) {
        if (errOut) *errOut = @"CBBlueLightClient unavailable";
        return NO;
    }
    id client = [[blCls alloc] init];
    SEL setSel = sel_registerName("setEnabled:");
    if (!client || ![client respondsToSelector:setSel]) {
        if (errOut) *errOut = @"Night Shift control unavailable";
        return NO;
    }
    BOOL ok = ((BOOL (*)(id, SEL, BOOL))objc_msgSend)(client, setSel, enabled);
    if (!ok && errOut) {
        *errOut = @"Night Shift setEnabled failed";
    }
    return ok;
}

static BOOL setTrueToneEnabled(BOOL enabled, NSString **errOut) {
    if (!loadCoreBrightness()) {
        if (errOut) *errOut = @"CoreBrightness unavailable";
        return NO;
    }
    Class ttCls = NSClassFromString(@"CBTrueToneClient");
    if (!ttCls) {
        if (errOut) *errOut = @"CBTrueToneClient unavailable";
        return NO;
    }
    id client = [[ttCls alloc] init];
    SEL setSel = sel_registerName("setEnabled:");
    if (!client || ![client respondsToSelector:setSel]) {
        if (errOut) *errOut = @"True Tone control unavailable";
        return NO;
    }
    BOOL ok = ((BOOL (*)(id, SEL, BOOL))objc_msgSend)(client, setSel, enabled);
    if (!ok && errOut) {
        *errOut = @"True Tone setEnabled failed";
    }
    return ok;
}

static MuyuBatteryLimitConfig readBatteryLimitState(const char *configPath) {
    MuyuBatteryLimitConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"));
    if (svc) {
        CFTypeRef limRef = IORegistryEntryCreateCFProperty(svc, CFSTR("MuyuChargeLimit"), kCFAllocatorDefault, 0);
        if (limRef) {
            int64_t v = -1;
            if (CFGetTypeID(limRef) == CFNumberGetTypeID() &&
                CFNumberGetValue((CFNumberRef)limRef, kCFNumberSInt64Type, &v) &&
                v >= 0 && v <= 100) {
                cfg.valid = true;
                if (v >= 50 && v <= 99) {
                    cfg.enabled = true;
                    cfg.limit_pct = (uint32_t)v;
                } else {
                    cfg.enabled = false;
                    cfg.limit_pct = 0u;
                }
            }
            CFRelease(limRef);
        }
        IOObjectRelease(svc);
    }
    if (!cfg.valid) {
        const char *path = (configPath && configPath[0]) ? configPath : MUYU_BATTERY_LIMIT_CONFIG;
        (void)muyu_read_battery_limit_file(path, &cfg);
    }
    return cfg;
}

static BOOL applyBatteryLimitPersistent(BOOL enable80, const char *configPath, NSString **errOut) {
    const uint32_t pct = enable80 ? MUYU_BATTERY_LIMIT_DEFAULT_PCT : 0u;
    const char *path = (configPath && configPath[0]) ? configPath : MUYU_BATTERY_LIMIT_CONFIG;
    if (geteuid() == 0) {
        NSString *nsPath = [NSString stringWithUTF8String:path];
        NSString *dir = [nsPath stringByDeletingLastPathComponent];
        [[NSFileManager defaultManager] createDirectoryAtPath:dir
                                  withIntermediateDirectories:YES
                                                   attributes:nil
                                                        error:nil];
        if (!muyu_write_battery_limit_file(path, enable80 ? true : false, pct)) {
            if (errOut) *errOut = @"failed to write battery-limit config";
            return NO;
        }
        if (access(MUYU_BATTERY_LIMIT_BIN, X_OK) == 0) {
            NSTask *task = [[NSTask alloc] init];
            task.executableURL = [NSURL fileURLWithPath:@MUYU_BATTERY_LIMIT_BIN];
            task.arguments = @[[NSString stringWithFormat:@"%u", pct]];
            NSError *err = nil;
            if (![task launchAndReturnError:&err]) {
                if (errOut) *errOut = err.localizedDescription ?: @"muyu-battery-limit failed";
                return NO;
            }
            [task waitUntilExit];
            if (task.terminationStatus != 0) {
                if (errOut) *errOut = [NSString stringWithFormat:@"muyu-battery-limit exited %d", task.terminationStatus];
                return NO;
            }
        }
        return YES;
    }
    /* Non-root Aqua session: atomically persist config and apply via administrator privileges. */
    NSString *nsPath = [NSString stringWithUTF8String:path];
    NSString *escapedPath = [nsPath stringByReplacingOccurrencesOfString:@"'" withString:@"'\\''"];
    NSString *shellCmd = [NSString stringWithFormat:
        @"mkdir -p \"$(dirname '%@')\" && printf '# MuyuControl persistent battery charge limit\\nlimit=%u\\n' > '%@.tmp' && mv -f '%@.tmp' '%@' && if [ -x '%s' ]; then '%s' %u; fi",
        escapedPath, pct, escapedPath, escapedPath, escapedPath,
        MUYU_BATTERY_LIMIT_BIN, MUYU_BATTERY_LIMIT_BIN, pct];
    NSString *osaEscaped = [[shellCmd stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"]
        stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""];
    NSString *script = [NSString stringWithFormat:@"do shell script \"%@\" with administrator privileges", osaEscaped];
    NSTask *task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/osascript"];
    task.arguments = @[@"-e", script];
    NSError *err = nil;
    if (![task launchAndReturnError:&err]) {
        if (errOut) *errOut = err.localizedDescription ?: @"osascript failed";
        return NO;
    }
    [task waitUntilExit];
    if (task.terminationStatus != 0) {
        if (errOut) *errOut = @"Battery limit change cancelled or failed";
        return NO;
    }
    return YES;
}

static BOOL runAdminCommand(NSString *shellCmd, NSString **errOut) {
    NSString *osaEscaped = [[shellCmd stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"]
        stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""];
    NSString *script = [NSString stringWithFormat:@"do shell script \"%@\" with administrator privileges", osaEscaped];
    NSTask *task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/osascript"];
    task.arguments = @[@"-e", script];
    NSError *err = nil;
    if (![task launchAndReturnError:&err]) {
        if (errOut) *errOut = err.localizedDescription ?: @"osascript failed";
        return NO;
    }
    [task waitUntilExit];
    if (task.terminationStatus != 0) {
        if (errOut) *errOut = @"Administrator action cancelled or failed";
        return NO;
    }
    return YES;
}

static NSString *readSysctlString(const char *name) {
    size_t len = 0;
    if (sysctlbyname(name, NULL, &len, NULL, 0) != 0 || len == 0 || len > 16384) {
        return nil;
    }
    char *buf = (char *)calloc(1, len + 1);
    if (!buf) {
        return nil;
    }
    if (sysctlbyname(name, buf, &len, NULL, 0) != 0) {
        free(buf);
        return nil;
    }
    buf[len] = '\0';
    NSString *s = [NSString stringWithUTF8String:buf];
    free(buf);
    return s;
}

static int32_t cfNumberI32(CFTypeRef ref, int32_t fallback) {
    int64_t v = fallback;
    if (ref && CFGetTypeID(ref) == CFNumberGetTypeID()) {
        CFNumberGetValue((CFNumberRef)ref, kCFNumberSInt64Type, &v);
    }
    return (int32_t)v;
}

static int32_t cfBoolI32(CFTypeRef ref, int32_t fallback) {
    if (ref && CFGetTypeID(ref) == CFBooleanGetTypeID()) {
        return CFBooleanGetValue((CFBooleanRef)ref) ? 1 : 0;
    }
    return fallback;
}

typedef struct {
    int valid, port;
    int64_t input, battery, load, sec;
} PowerFields;

static int64_t powerNumber(CFDictionaryRef dict, CFStringRef name) {
    CFTypeRef v = CFDictionaryGetValue(dict, name);
    int64_t result;
    if (!v || CFGetTypeID(v) != CFNumberGetTypeID() || CFNumberIsFloatType((CFNumberRef)v) ||
        !CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &result)) return INT64_MIN;
    return result;
}

static MuyuBatteryInfo readAppleSmartBattery(PowerFields *flow) {
    *flow = (PowerFields){.valid = -1, .input = INT64_MIN, .battery = INT64_MIN, .load = INT64_MIN};
    MuyuBatteryInfo b;
    memset(&b, 0, sizeof(b));
    b.percent = -1;
    b.voltage_mv = -1;
    b.ac = -1;
    b.charging = -1;
    b.system_load_mw = -1;

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"));
    if (!svc) {
        return b;
    }
    CFMutableDictionaryRef props = NULL;
    if (IORegistryEntryCreateCFProperties(svc, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS && props) {
        b.valid = true;
        b.percent = cfNumberI32(CFDictionaryGetValue(props, CFSTR("CurrentCapacity")), -1);
        b.voltage_mv = cfNumberI32(CFDictionaryGetValue(props, CFSTR("Voltage")), -1);
        b.ac = cfBoolI32(CFDictionaryGetValue(props, CFSTR("ExternalConnected")), -1);
        b.charging = cfBoolI32(CFDictionaryGetValue(props, CFSTR("IsCharging")), -1);
        flow->valid = cfBoolI32(CFDictionaryGetValue(props, CFSTR("TelemetryValid")), -1);
        flow->sec = powerNumber(props, CFSTR("UpdateTime"));
        CFTypeRef gauge = CFDictionaryGetValue(props, CFSTR("MuyuStandbyGauge"));
        if (gauge && CFGetTypeID(gauge) == CFDictionaryGetTypeID()) {
            CFDictionaryRef g = (CFDictionaryRef)gauge;
            const int64_t port = powerNumber(g, CFSTR("NowPort"));
            const int64_t ms = powerNumber(g, CFSTR("NowMs"));
            // A previous role is not evidence for the current sample.
            if (port >= 1 && port <= 3 && ms > 0 && flow->sec > 0 &&
                llabs(ms / 1000 - flow->sec) <= 1) flow->port = (int)port;
        }
        CFTypeRef tel = CFDictionaryGetValue(props, CFSTR("PowerTelemetryData"));
        if (tel && CFGetTypeID(tel) == CFDictionaryGetTypeID()) {
            flow->input = powerNumber((CFDictionaryRef)tel, CFSTR("SystemPowerIn"));
            flow->battery = powerNumber((CFDictionaryRef)tel, CFSTR("BatteryPower"));
            flow->load = powerNumber((CFDictionaryRef)tel, CFSTR("SystemLoad"));
            if (flow->load > 0 && flow->load <= 150000) b.system_load_mw = (int32_t)flow->load;
        }
        CFRelease(props);
    }
    IOObjectRelease(svc);
    return b;
}

static BOOL readSysctlU32(const char *name, uint32_t *out) {
    int val = 0;
    size_t len = sizeof(val);
    if (!out || sysctlbyname(name, &val, &len, NULL, 0) != 0 || len != sizeof(val) || val < 0) {
        return NO;
    }
    *out = (uint32_t)val;
    return YES;
}

static void describeCGDisplayMode(CGDisplayModeRef mode, MuyuDisplayModeDesc *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!mode) return;
    out->width = (uint32_t)CGDisplayModeGetWidth(mode);
    out->height = (uint32_t)CGDisplayModeGetHeight(mode);
    out->pixel_width = (uint32_t)CGDisplayModeGetPixelWidth(mode);
    out->pixel_height = (uint32_t)CGDisplayModeGetPixelHeight(mode);
    out->refresh_hz = CGDisplayModeGetRefreshRate(mode);
    out->io_flags = CGDisplayModeGetIOFlags(mode);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CFStringRef enc = CGDisplayModeCopyPixelEncoding(mode);
#pragma clang diagnostic pop
    if (enc) {
        (void)CFStringGetCString(enc, out->pixel_encoding,
                                 (CFIndex)sizeof(out->pixel_encoding), kCFStringEncodingUTF8);
        CFRelease(enc);
    }
}

static uint32_t readCGDisplayRefreshHz(void) {
    CGDirectDisplayID did = CGMainDisplayID();
    if (!did) return 0u;
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(did);
    if (!mode) return 0u;
    double hz = CGDisplayModeGetRefreshRate(mode);
    CFRelease(mode);
    if (hz > 0.5 && hz < 1000.0) {
        return (uint32_t)(hz + 0.5);
    }
    return 0u;
}

static BOOL setDisplayRefreshHz(uint32_t targetHz, NSString **errOut) {
    if (!muyu_is_valid_refresh_hz(targetHz)) {
        if (errOut) *errOut = @"unsupported refresh rate";
        return NO;
    }
    CGDirectDisplayID did = CGMainDisplayID();
    if (!did) {
        if (errOut) *errOut = @"no main display";
        return NO;
    }
    CGDisplayModeRef curMode = CGDisplayCopyDisplayMode(did);
    if (!curMode) {
        if (errOut) *errOut = @"unable to query current display mode";
        return NO;
    }
    MuyuDisplayModeDesc curDesc;
    describeCGDisplayMode(curMode, &curDesc);
    CFRelease(curMode);

    NSDictionary *opts = @{
        (__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES,
    };
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(did, (__bridge CFDictionaryRef)opts);
    if (!modes) {
        if (errOut) *errOut = @"unable to enumerate display modes";
        return NO;
    }
    const CFIndex count = CFArrayGetCount(modes);
    if (count <= 0) {
        CFRelease(modes);
        if (errOut) *errOut = @"no display modes available";
        return NO;
    }
    MuyuDisplayModeDesc *descs = (MuyuDisplayModeDesc *)calloc((size_t)count, sizeof(MuyuDisplayModeDesc));
    if (!descs) {
        CFRelease(modes);
        if (errOut) *errOut = @"out of memory";
        return NO;
    }
    for (CFIndex i = 0; i < count; ++i) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        describeCGDisplayMode(m, &descs[i]);
    }
    const int idx = muyu_select_display_mode(descs, (size_t)count, &curDesc, targetHz);
    free(descs);
    if (idx < 0 || idx >= count) {
        CFRelease(modes);
        if (errOut) {
            *errOut = [NSString stringWithFormat:@"no matching %u Hz mode for %ux%u",
                                                 targetHz, curDesc.width, curDesc.height];
        }
        return NO;
    }
    CGDisplayModeRef chosen = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, (CFIndex)idx);
    CGError cgErr = CGDisplaySetDisplayMode(did, chosen, NULL);
    CFRelease(modes);
    if (cgErr != kCGErrorSuccess) {
        if (errOut) {
            *errOut = [NSString stringWithFormat:@"CGDisplaySetDisplayMode failed (%d)", (int)cgErr];
        }
        return NO;
    }
    return YES;
}

static MuyuStorageInfo readStorageInfo(void) {
    MuyuStorageInfo st;
    memset(&st, 0, sizeof(st));
    NSURL *root = [NSURL fileURLWithPath:@"/"];
    NSArray<NSURLResourceKey> *keys = @[
        NSURLVolumeTotalCapacityKey,
        NSURLVolumeAvailableCapacityForImportantUsageKey,
        NSURLVolumeAvailableCapacityKey,
    ];
    NSDictionary<NSURLResourceKey, id> *vals = [root resourceValuesForKeys:keys error:nil];
    if (!vals) {
        return st;
    }
    NSNumber *totalNum = vals[NSURLVolumeTotalCapacityKey];
    NSNumber *impNum = vals[NSURLVolumeAvailableCapacityForImportantUsageKey];
    NSNumber *availNum = vals[NSURLVolumeAvailableCapacityKey];
    if (!totalNum || totalNum.longLongValue <= 0) {
        return st;
    }
    const uint64_t totalBytes = (uint64_t)totalNum.unsignedLongLongValue;
    uint64_t availBytes = 0u;
    bool important = false;
    if (impNum && impNum.longLongValue >= 0) {
        availBytes = (uint64_t)impNum.unsignedLongLongValue;
        important = true;
    } else if (availNum && availNum.longLongValue >= 0) {
        availBytes = (uint64_t)availNum.unsignedLongLongValue;
    } else {
        return st;
    }
    (void)muyu_storage_compute(totalBytes, availBytes, important, &st);
    return st;
}

static MuyuDisplayInfo readDisplayInfo(void) {
    MuyuDisplayInfo d;
    memset(&d, 0, sizeof(d));
    d.brightness_code = -1;
    d.brightness_min = MUYU_BACKLIGHT_CODE_MIN;
    d.brightness_max = MUYU_BACKLIGHT_CODE_MAX;
    d.brightness_pct = -1;

    io_service_t dpu = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoDpu"));
    if (dpu) {
        CFTypeRef hz = IORegistryEntryCreateCFProperty(dpu, CFSTR("piano-dpu-refresh-hz"), kCFAllocatorDefault, 0);
        if (hz) {
            int32_t v = cfNumberI32(hz, 0);
            if (v > 0) {
                d.refresh_hz = (uint32_t)v;
                d.valid = true;
            }
            CFRelease(hz);
        }
        CFTypeRef mhz = IORegistryEntryCreateCFProperty(dpu, CFSTR("piano-dpu-refresh-mhz"), kCFAllocatorDefault, 0);
        if (mhz) {
            int64_t v = 0;
            if (CFGetTypeID(mhz) == CFNumberGetTypeID() &&
                CFNumberGetValue((CFNumberRef)mhz, kCFNumberSInt64Type, &v) && v > 0) {
                d.refresh_mhz = (uint64_t)v;
                if (d.refresh_hz == 0u) {
                    d.refresh_hz = (uint32_t)((d.refresh_mhz + 500u) / 1000u);
                }
                d.valid = true;
            }
            CFRelease(mhz);
        }
        IOObjectRelease(dpu);
    }

    io_service_t bl = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("ErhaiBacklight"));
    if (bl) {
        CFTypeRef params = IORegistryEntryCreateCFProperty(bl, CFSTR("IODisplayParameters"), kCFAllocatorDefault, 0);
        if (params && CFGetTypeID(params) == CFDictionaryGetTypeID()) {
            CFTypeRef bdict = CFDictionaryGetValue((CFDictionaryRef)params, CFSTR("brightness"));
            if (bdict && CFGetTypeID(bdict) == CFDictionaryGetTypeID()) {
                int32_t bmin = cfNumberI32(CFDictionaryGetValue((CFDictionaryRef)bdict, CFSTR("min")), MUYU_BACKLIGHT_CODE_MIN);
                int32_t bmax = cfNumberI32(CFDictionaryGetValue((CFDictionaryRef)bdict, CFSTR("max")), MUYU_BACKLIGHT_CODE_MAX);
                int32_t bval = cfNumberI32(CFDictionaryGetValue((CFDictionaryRef)bdict, CFSTR("value")), -1);
                if (bval >= 0 && bmax > bmin) {
                    d.brightness_min = bmin;
                    d.brightness_max = bmax;
                    d.brightness_code = bval;
                    d.brightness_pct = muyu_brightness_pct(bval, bmin, bmax);
                    d.has_brightness = true;
                    d.valid = true;
                }
            }
        }
        if (params) CFRelease(params);
        IOObjectRelease(bl);
    }
    if (d.refresh_hz == 0u) {
        uint32_t cgHz = readCGDisplayRefreshHz();
        if (cgHz > 0u) {
            d.refresh_hz = cgHz;
            d.valid = true;
        }
    }
    return d;
}

static MuyuPersistInfo readPersistInfo(void) {
    MuyuPersistInfo p;
    memset(&p, 0, sizeof(p));

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NativeRamBlock"));
    if (!svc) {
        return p;
    }
    CFTypeRef directRef = IORegistryEntryCreateCFProperty(svc, CFSTR("DataStoreDirect"), kCFAllocatorDefault, 0);
    if (directRef) {
        int32_t dv = -1;
        if (CFGetTypeID(directRef) == CFBooleanGetTypeID()) {
            dv = CFBooleanGetValue((CFBooleanRef)directRef) ? 1 : 0;
        } else if (CFGetTypeID(directRef) == CFNumberGetTypeID()) {
            dv = cfNumberI32(directRef, -1);
        }
        if (dv == 0 || dv == 1) {
            p.has_direct = true;
            p.direct = (dv == 1);
            p.valid = true;
        }
        CFRelease(directRef);
    }
    CFTypeRef stateRef = IORegistryEntryCreateCFProperty(svc, CFSTR("DataStoreState"), kCFAllocatorDefault, 0);
    if (stateRef && CFGetTypeID(stateRef) == CFNumberGetTypeID()) {
        int32_t st = cfNumberI32(stateRef, -1);
        if (st >= 0) {
            p.has_state = true;
            p.state = (uint32_t)st;
            p.valid = true;
        }
    }
    if (stateRef) CFRelease(stateRef);

    CFTypeRef reqRef = IORegistryEntryCreateCFProperty(svc, CFSTR("DataStoreRequiredBlocks"), kCFAllocatorDefault, 0);
    if (reqRef && CFGetTypeID(reqRef) == CFNumberGetTypeID()) {
        int64_t rq = 0;
        if (CFNumberGetValue((CFNumberRef)reqRef, kCFNumberSInt64Type, &rq) && rq >= 0) {
            p.required_blocks = (uint64_t)rq;
            p.valid = true;
        }
    }
    if (reqRef) CFRelease(reqRef);

    CFTypeRef unavailRef = IORegistryEntryCreateCFProperty(svc, CFSTR("DataStoreUnavailable"), kCFAllocatorDefault, 0);
    if (unavailRef && CFGetTypeID(unavailRef) == CFStringGetTypeID()) {
        if (CFStringGetCString((CFStringRef)unavailRef, p.unavailable, (CFIndex)sizeof(p.unavailable),
                               kCFStringEncodingUTF8) && p.unavailable[0] != '\0') {
            p.valid = true;
        }
    }
    if (unavailRef) CFRelease(unavailRef);

    IOObjectRelease(svc);
    return p;
}

static BOOL readRotateLockedPref(void) {
    CFStringRef domain = CFSTR(MUYU_ROTATE_PREFS_DOMAIN);
    CFStringRef key = CFSTR(MUYU_ROTATE_PREFS_LOCK_KEY);
    (void)CFPreferencesAppSynchronize(domain);
    CFPropertyListRef val = CFPreferencesCopyAppValue(key, domain);
    if (!val) {
        return NO;
    }
    BOOL locked = NO;
    if (CFGetTypeID(val) == CFBooleanGetTypeID()) {
        locked = CFBooleanGetValue((CFBooleanRef)val) ? YES : NO;
    } else if (CFGetTypeID(val) == CFNumberGetTypeID()) {
        locked = (cfNumberI32(val, 0) != 0) ? YES : NO;
    }
    CFRelease(val);
    return locked;
}

static void writeRotateLockedPref(BOOL locked) {
    CFStringRef domain = CFSTR(MUYU_ROTATE_PREFS_DOMAIN);
    CFStringRef key = CFSTR(MUYU_ROTATE_PREFS_LOCK_KEY);
    CFPreferencesSetAppValue(key, locked ? kCFBooleanTrue : kCFBooleanFalse, domain);
    (void)CFPreferencesAppSynchronize(domain);
    CFNotificationCenterRef dc = CFNotificationCenterGetDistributedCenter();
    if (dc) {
        CFNotificationCenterPostNotification(dc, CFSTR(MUYU_ROTATE_PREFS_NOTIFY), NULL, NULL, true);
    }
}

static void postTouchKeyboardToggle(void) {
    CFNotificationCenterRef dc = CFNotificationCenterGetDistributedCenter();
    if (dc) {
        CFNotificationCenterPostNotification(dc, CFSTR(MUYU_TOUCH_KEYBOARD_TOGGLE_NOTIFY), NULL, NULL, true);
    }
}

static BOOL setGpuMaxMhzSysctl(uint32_t mhz, NSString **errOut) {
    if (!muyu_is_valid_gpu_cap_mhz(mhz)) {
        if (errOut) *errOut = @"invalid GPU frequency cap";
        return NO;
    }
    if (geteuid() == 0) {
        int val = (int)mhz;
        if (sysctlbyname(MUYU_GPU_MAX_MHZ_SYSCTL, NULL, NULL, &val, sizeof(val)) == 0) {
            return YES;
        }
        if (errOut) {
            *errOut = [NSString stringWithFormat:@"sysctl %s failed", MUYU_GPU_MAX_MHZ_SYSCTL];
        }
        return NO;
    }
    /* Non-root Aqua session: ask macOS for admin authorization to write validated integer. */
    NSString *script = [NSString stringWithFormat:
        @"do shell script \"/usr/sbin/sysctl -w %s=%u\" with administrator privileges",
        MUYU_GPU_MAX_MHZ_SYSCTL, mhz];
    NSTask *task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/osascript"];
    task.arguments = @[@"-e", script];
    NSError *err = nil;
    if (![task launchAndReturnError:&err]) {
        if (errOut) *errOut = err.localizedDescription ?: @"osascript failed";
        return NO;
    }
    [task waitUntilExit];
    if (task.terminationStatus != 0) {
        if (errOut) *errOut = @"GPU cap change cancelled or failed";
        return NO;
    }
    return YES;
}

static void collectTelemetry(MuyuCpuidleSample *prevIdle, const char *batteryLimitConfigPath, MuyuTelemetry *out) {
    MuyuThermalInfo th;
    MuyuCpuidleSample curIdle;
    MuyuWifiIrqInfo wi;
    MuyuGpuGxInfo gx;
    memset(&th, 0, sizeof(th));
    memset(&curIdle, 0, sizeof(curIdle));
    memset(&wi, 0, sizeof(wi));
    memset(&gx, 0, sizeof(gx));

    NSString *thText = readSysctlString("machdep.muyu_thermal");
    if (thText) {
        muyu_parse_thermal(thText.UTF8String, &th);
    }
    NSString *gxText = readSysctlString(MUYU_GPU_GX_MHZ_SYSCTL);
    if (gxText) {
        muyu_parse_gpu_gx_mhz(gxText.UTF8String, &gx);
    }
    NSString *idleText = readSysctlString("machdep.piano_cpuidle_raw");
    if (!idleText) {
        idleText = readSysctlString("machdep.piano_cpuidle");
    }
    if (idleText && muyu_parse_cpuidle(idleText.UTF8String, prevIdle, &curIdle)) {
        if (prevIdle) {
            *prevIdle = curIdle;
        }
    }
    NSString *wifiText = readSysctlString("machdep.piano_wifi_irq_stats");
    if (wifiText) {
        muyu_parse_wifi_irq_stats(wifiText.UTF8String, &wi);
    }
    PowerFields flow;
    MuyuBatteryInfo bt = readAppleSmartBattery(&flow);
    muyu_telemetry_build(&th, &bt, &curIdle, &wi, out);
    muyu_telemetry_set_power_flow(out, flow.valid, flow.port, flow.input, flow.battery,
                                  flow.load, flow.sec, (int64_t)time(NULL));

    uint32_t gpuMax = 0u;
    BOOL hasGpuMax = readSysctlU32(MUYU_GPU_MAX_MHZ_SYSCTL, &gpuMax);
    MuyuDisplayInfo disp = readDisplayInfo();
    MuyuPersistInfo persist = readPersistInfo();
    MuyuStorageInfo storage = readStorageInfo();
    MuyuBatteryLimitConfig battLim = readBatteryLimitState(batteryLimitConfigPath);
    MuyuDisplayColorState colorState = readDisplayColorState();
    BOOL rotLocked = readRotateLockedPref();
    muyu_telemetry_set_extras(out, hasGpuMax ? true : false, gpuMax,
                              &disp, &persist, true, rotLocked ? true : false);
    muyu_telemetry_set_storage(out, &storage);
    muyu_telemetry_set_gpu_gx(out, &gx);
    muyu_telemetry_set_battery_limit(out, &battLim);
    muyu_telemetry_set_display_color(out, &colorState);
}

static OSStatus sendLoginWindowRestart(void) {
    ProcessSerialNumber psn = { 0, kSystemProcess };
    AEAddressDesc targetDesc;
    OSStatus err = AECreateDesc(typeProcessSerialNumber, &psn, sizeof(psn), &targetDesc);
    if (err != noErr) {
        return err;
    }
    AppleEvent event = { typeNull, NULL };
    err = AECreateAppleEvent(kCoreEventClass, kAERestart, &targetDesc,
                             kAutoGenerateReturnID, kAnyTransactionID, &event);
    AEDisposeDesc(&targetDesc);
    if (err != noErr) {
        return err;
    }
    err = AESendMessage(&event, NULL, kAENoReply, kAEDefaultTimeout);
    AEDisposeDesc(&event);
    return err;
}

static BOOL setMailboxRequestNext(const MuyuActionPlan *plan, NSString **errOut) {
    io_service_t svc = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching(plan->mailbox_service));
    if (!svc) {
        if (errOut) {
            *errOut = [NSString stringWithFormat:@"%s service unavailable", plan->mailbox_service];
        }
        return NO;
    }
    NSDictionary *props = @{
        [NSString stringWithUTF8String:plan->mailbox_key]:
            [NSString stringWithUTF8String:plan->mailbox_value]
    };
    kern_return_t kr = IORegistryEntrySetCFProperties(svc, (__bridge CFDictionaryRef)props);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        if (errOut) {
            *errOut = [NSString stringWithFormat:@"%s rejected %s=%s (0x%x)",
                                                 plan->mailbox_service, plan->mailbox_key,
                                                 plan->mailbox_value, kr];
        }
        return NO;
    }
    return YES;
}

static BOOL spawnArgv(const MuyuActionPlan *plan, NSString **errOut) {
    if (plan->argc == 0 || !plan->argv[0]) {
        if (errOut) *errOut = @"empty command";
        return NO;
    }
    NSTask *task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:[NSString stringWithUTF8String:plan->argv[0]]];
    NSMutableArray<NSString *> *args = [NSMutableArray arrayWithCapacity:plan->argc];
    for (size_t i = 1; i < plan->argc; ++i) {
        [args addObject:[NSString stringWithUTF8String:plan->argv[i]]];
    }
    task.arguments = args;
    NSError *err = nil;
    if (![task launchAndReturnError:&err]) {
        if (errOut) *errOut = err.localizedDescription ?: @"launch failed";
        return NO;
    }
    [task waitUntilExit];
    if (task.terminationStatus != 0) {
        if (errOut) {
            *errOut = [NSString stringWithFormat:@"command exited with status %d", task.terminationStatus];
        }
        return NO;
    }
    return YES;
}

@interface MuyuControlApp : NSObject <NSApplicationDelegate, NSMenuDelegate>
@property (nonatomic, strong) NSStatusItem *statusItem;
@property (nonatomic, strong) NSMenu *menu;
@property (nonatomic, strong) NSMenuItem *infoSoc;
@property (nonatomic, strong) NSMenuItem *infoCpu;
@property (nonatomic, strong) NSMenuItem *infoTemps;
@property (nonatomic, strong) NSMenuItem *infoGpu;
@property (nonatomic, strong) NSMenuItem *infoDisplay;
@property (nonatomic, strong) NSMenuItem *infoStorage;
@property (nonatomic, strong) NSMenuItem *infoLoad;
@property (nonatomic, strong) NSMenuItem *infoBatt;
@property (nonatomic, strong) NSMenuItem *infoFlow;
@property (nonatomic, strong) NSMenuItem *infoL3;
@property (nonatomic, strong) NSMenuItem *infoWifi;
@property (nonatomic, strong) NSMenuItem *infoPersist;
@property (nonatomic, strong) NSMenuItem *infoProfile;
@property (nonatomic, strong) NSMenuItem *statusNotice;
@property (nonatomic, strong) NSMenuItem *batteryLimitItem;
@property (nonatomic, strong) NSMenuItem *nightShiftItem;
@property (nonatomic, strong) NSMenuItem *trueToneItem;
@property (nonatomic, strong) NSMenuItem *rotateLockItem;
@property (nonatomic, strong) NSMenuItem *refreshRateRoot;
@property (nonatomic, strong) NSMenu *refreshRateMenu;
@property (nonatomic, strong) NSMenu *gpuCapMenu;
@property (nonatomic, strong) NSTimer *pollTimer;
@property (nonatomic, assign) CFRunLoopSourceRef powerSource;
@property (nonatomic, assign) MuyuCpuidleSample prevIdle;
@property (nonatomic, copy) NSString *muyuConfigPath;
@property (nonatomic, copy) NSString *batteryLimitConfigPath;
@property (nonatomic, assign) MuyuLang lang;
@property (nonatomic, assign) double intervalSec;
@property (nonatomic, assign) BOOL rotateObserverAdded;
- (void)refresh;
@end

static void onPowerSourceChanged(void *ctx) {
    MuyuControlApp *app = (__bridge MuyuControlApp *)ctx;
    dispatch_async(dispatch_get_main_queue(), ^{
        [app refresh];
    });
}

static void onRotatePrefsChanged(CFNotificationCenterRef center, void *observer,
                                 CFNotificationName name, const void *object,
                                 CFDictionaryRef userInfo) {
    (void)center;
    (void)name;
    (void)object;
    (void)userInfo;
    MuyuControlApp *app = (__bridge MuyuControlApp *)observer;
    dispatch_async(dispatch_get_main_queue(), ^{
        [app refresh];
    });
}

@implementation MuyuControlApp

- (NSString *)tr:(MuyuStringId)sid {
    return [NSString stringWithUTF8String:muyu_str(self.lang, sid)];
}

- (NSMenuItem *)makeInfoItem:(NSString *)title {
    NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""];
    item.enabled = NO;
    return item;
}

- (NSMenuItem *)makeActionItem:(NSString *)title tag:(MuyuAction)action {
    NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:title action:@selector(handleAction:) keyEquivalent:@""];
    item.target = self;
    item.tag = (NSInteger)action;
    return item;
}

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    self.statusItem.button.title = @"Muyu";

    self.menu = [[NSMenu alloc] initWithTitle:[self tr:MUYU_STR_APP_TITLE]];
    self.menu.delegate = self;

    self.infoSoc = [self makeInfoItem:[NSString stringWithFormat:@"%@: --", [self tr:MUYU_STR_SOC_LABEL]]];
    self.infoCpu = [self makeInfoItem:[NSString stringWithFormat:@"%@: --", [self tr:MUYU_STR_CPU_LABEL]]];
    self.infoTemps = [self makeInfoItem:[NSString stringWithFormat:@"%@: --", [self tr:MUYU_STR_TEMPS_LABEL]]];
    self.infoGpu = [self makeInfoItem:[NSString stringWithFormat:@"%@: --", [self tr:MUYU_STR_GPU_LABEL]]];
    self.infoDisplay = [self makeInfoItem:[NSString stringWithFormat:@"%@: --", [self tr:MUYU_STR_DISPLAY_LABEL]]];
    self.infoStorage = [self makeInfoItem:[NSString stringWithFormat:@"%@: --", [self tr:MUYU_STR_STORAGE_LABEL]]];
    self.infoLoad = [self makeInfoItem:[NSString stringWithFormat:@"%@: --", [self tr:MUYU_STR_POWER_LABEL]]];
    self.infoFlow = [self makeInfoItem:@""];
    self.infoBatt = [self makeInfoItem:[NSString stringWithFormat:@"%@: --", [self tr:MUYU_STR_BATTERY_LABEL]]];
    self.infoL3 = [self makeInfoItem:[NSString stringWithFormat:@"%@: --", [self tr:MUYU_STR_L3_OFF_LABEL]]];
    self.infoWifi = [self makeInfoItem:[NSString stringWithFormat:@"%@: --", [self tr:MUYU_STR_WIFI_LABEL]]];
    self.infoPersist = [self makeInfoItem:[NSString stringWithFormat:@"%@: --", [self tr:MUYU_STR_PERSIST_LABEL]]];
    self.infoProfile = [self makeInfoItem:[NSString stringWithFormat:@"%@: --", [self tr:MUYU_STR_PROFILE_LABEL]]];
    self.statusNotice = [self makeInfoItem:@""];
    self.statusNotice.hidden = YES;

    [self.menu addItem:self.infoSoc];
    [self.menu addItem:self.infoCpu];
    [self.menu addItem:self.infoTemps];
    [self.menu addItem:self.infoGpu];
    [self.menu addItem:self.infoDisplay];
    [self.menu addItem:self.infoStorage];
    [self.menu addItem:self.infoLoad];
    [self.menu addItem:self.infoFlow];
    [self.menu addItem:self.infoBatt];
    [self.menu addItem:self.infoL3];
    [self.menu addItem:self.infoWifi];
    [self.menu addItem:self.infoPersist];
    [self.menu addItem:self.infoProfile];
    [self.menu addItem:self.statusNotice];
    [self.menu addItem:[NSMenuItem separatorItem]];

    /* Persistent 80% battery charge limit toggle */
    self.batteryLimitItem = [[NSMenuItem alloc] initWithTitle:[self tr:MUYU_STR_BATTERY_LIMIT_80]
                                                       action:@selector(handleToggleBatteryLimit:)
                                                keyEquivalent:@""];
    self.batteryLimitItem.target = self;
    [self.menu addItem:self.batteryLimitItem];

    /* Display Refresh Rate submenu (60 Hz / 120 Hz via CoreGraphics) */
    self.refreshRateRoot = [[NSMenuItem alloc] initWithTitle:[self tr:MUYU_STR_REFRESH_RATE] action:nil keyEquivalent:@""];
    self.refreshRateMenu = [[NSMenu alloc] initWithTitle:[self tr:MUYU_STR_REFRESH_RATE]];
    size_t refreshCount = 0u;
    const uint32_t *refreshPresets = muyu_refresh_presets(&refreshCount);
    for (size_t i = 0u; i < refreshCount; ++i) {
        uint32_t hz = refreshPresets[i];
        NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:[NSString stringWithFormat:@"%u Hz", hz]
                                                      action:@selector(handleRefreshRate:)
                                               keyEquivalent:@""];
        item.target = self;
        item.tag = (NSInteger)hz;
        [self.refreshRateMenu addItem:item];
    }
    self.refreshRateRoot.submenu = self.refreshRateMenu;
    [self.menu addItem:self.refreshRateRoot];

    /* Night Shift & True Tone quick toggles (enabled when CoreBrightness reports availability) */
    self.nightShiftItem = [[NSMenuItem alloc] initWithTitle:[self tr:MUYU_STR_NIGHT_SHIFT]
                                                     action:@selector(handleToggleNightShift:)
                                              keyEquivalent:@""];
    self.nightShiftItem.target = self;
    [self.menu addItem:self.nightShiftItem];

    self.trueToneItem = [[NSMenuItem alloc] initWithTitle:[self tr:MUYU_STR_TRUE_TONE]
                                                   action:@selector(handleToggleTrueTone:)
                                            keyEquivalent:@""];
    self.trueToneItem.target = self;
    [self.menu addItem:self.trueToneItem];

    /* GPU frequency cap submenu */
    NSMenuItem *gpuCapRoot = [[NSMenuItem alloc] initWithTitle:[self tr:MUYU_STR_GPU_FREQ_CAP] action:nil keyEquivalent:@""];
    self.gpuCapMenu = [[NSMenu alloc] initWithTitle:[self tr:MUYU_STR_GPU_FREQ_CAP]];
    size_t presetCount = 0u;
    const uint32_t *presets = muyu_gpu_cap_presets(&presetCount);
    for (size_t i = 0u; i < presetCount; ++i) {
        uint32_t mhz = presets[i];
        NSString *title = (mhz == 0u)
            ? [NSString stringWithFormat:@"%@ (%u MHz)", [self tr:MUYU_STR_GPU_UNCAPPED], MUYU_GPU_TOP_OPP_MHZ]
            : [NSString stringWithFormat:@"%u MHz", mhz];
        NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:title
                                                      action:@selector(handleGpuCap:)
                                               keyEquivalent:@""];
        item.target = self;
        item.tag = (NSInteger)mhz;
        [self.gpuCapMenu addItem:item];
    }
    gpuCapRoot.submenu = self.gpuCapMenu;
    [self.menu addItem:gpuCapRoot];

    /* Auto-rotation lock toggle + manual rotation submenu */
    self.rotateLockItem = [[NSMenuItem alloc] initWithTitle:[self tr:MUYU_STR_LOCK_ROTATION]
                                                     action:@selector(handleToggleRotateLock:)
                                              keyEquivalent:@""];
    self.rotateLockItem.target = self;
    [self.menu addItem:self.rotateLockItem];

    NSMenuItem *rotManualRoot = [[NSMenuItem alloc] initWithTitle:[self tr:MUYU_STR_ROTATE_MANUAL] action:nil keyEquivalent:@""];
    NSMenu *rotManualMenu = [[NSMenu alloc] initWithTitle:[self tr:MUYU_STR_ROTATE_MANUAL]];
    const int degs[4] = {0, 90, 180, 270};
    for (int i = 0; i < 4; ++i) {
        NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:[NSString stringWithFormat:@"%d\xc2\xb0", degs[i]]
                                                      action:@selector(handleManualRotate:)
                                               keyEquivalent:@""];
        item.target = self;
        item.tag = degs[i];
        [rotManualMenu addItem:item];
    }
    rotManualRoot.submenu = rotManualMenu;
    [self.menu addItem:rotManualRoot];

    [self.menu addItem:[self makeActionItem:[self tr:MUYU_STR_TOGGLE_OSK] tag:MUYU_ACTION_TOGGLE_OSK]];
    [self.menu addItem:[NSMenuItem separatorItem]];

    [self.menu addItem:[self makeActionItem:[self tr:MUYU_STR_PROFILE_PERFORMANCE] tag:MUYU_ACTION_PROFILE_PERFORMANCE]];
    [self.menu addItem:[self makeActionItem:[self tr:MUYU_STR_PROFILE_BALANCED] tag:MUYU_ACTION_PROFILE_BALANCED]];
    [self.menu addItem:[self makeActionItem:[self tr:MUYU_STR_PROFILE_BATTERY] tag:MUYU_ACTION_PROFILE_BATTERY]];
    [self.menu addItem:[NSMenuItem separatorItem]];

    /* Default Boot OS switcher submenu (delegates to boot-switch default <os>) */
    NSMenuItem *defaultOsRoot = [[NSMenuItem alloc] initWithTitle:[self tr:MUYU_STR_DEFAULT_BOOT_OS] action:nil keyEquivalent:@""];
    NSMenu *defaultOsMenu = [[NSMenu alloc] initWithTitle:[self tr:MUYU_STR_DEFAULT_BOOT_OS]];
    [defaultOsMenu addItem:[self makeActionItem:[self tr:MUYU_STR_DEFAULT_OS_MACOS] tag:MUYU_ACTION_DEFAULT_OS_MACOS]];
    [defaultOsMenu addItem:[self makeActionItem:[self tr:MUYU_STR_DEFAULT_OS_LINUX] tag:MUYU_ACTION_DEFAULT_OS_LINUX]];
    [defaultOsMenu addItem:[self makeActionItem:[self tr:MUYU_STR_DEFAULT_OS_ANDROID] tag:MUYU_ACTION_DEFAULT_OS_ANDROID]];
    defaultOsRoot.submenu = defaultOsMenu;
    [self.menu addItem:defaultOsRoot];

    [self.menu addItem:[self makeActionItem:[self tr:MUYU_STR_SLEEP_NOW] tag:MUYU_ACTION_SLEEP_NOW]];
    [self.menu addItem:[self makeActionItem:[self tr:MUYU_STR_REBOOT_MENU] tag:MUYU_ACTION_REBOOT_MENU]];
    [self.menu addItem:[self makeActionItem:[self tr:MUYU_STR_REBOOT_ANDROID] tag:MUYU_ACTION_REBOOT_ANDROID]];
    [self.menu addItem:[self makeActionItem:[self tr:MUYU_STR_REBOOT_FASTBOOT] tag:MUYU_ACTION_REBOOT_FASTBOOT]];
    [self.menu addItem:[NSMenuItem separatorItem]];

    NSMenuItem *quit = [[NSMenuItem alloc] initWithTitle:[self tr:MUYU_STR_QUIT]
                                                  action:@selector(terminate:)
                                           keyEquivalent:@"q"];
    [self.menu addItem:quit];
    self.statusItem.menu = self.menu;

    self.powerSource = IOPSNotificationCreateRunLoopSource(onPowerSourceChanged, (__bridge void *)self);
    if (self.powerSource) {
        CFRunLoopAddSource(CFRunLoopGetMain(), self.powerSource, kCFRunLoopCommonModes);
    }
    CFNotificationCenterRef dc = CFNotificationCenterGetDistributedCenter();
    if (dc) {
        CFNotificationCenterAddObserver(dc, (__bridge const void *)self, onRotatePrefsChanged,
                                        CFSTR(MUYU_ROTATE_PREFS_NOTIFY), NULL,
                                        CFNotificationSuspensionBehaviorDeliverImmediately);
        self.rotateObserverAdded = YES;
    }
    if (self.intervalSec > 0.0) {
        self.pollTimer = [NSTimer scheduledTimerWithTimeInterval:self.intervalSec
                                                          target:self
                                                        selector:@selector(refresh)
                                                        userInfo:nil
                                                         repeats:YES];
        self.pollTimer.tolerance = self.intervalSec * 0.25;
    }
    [self refresh];
}

- (void)applicationWillTerminate:(NSNotification *)note {
    (void)note;
    if (self.pollTimer) {
        [self.pollTimer invalidate];
        self.pollTimer = nil;
    }
    if (self.rotateObserverAdded) {
        CFNotificationCenterRef dc = CFNotificationCenterGetDistributedCenter();
        if (dc) {
            CFNotificationCenterRemoveObserver(dc, (__bridge const void *)self,
                                               CFSTR(MUYU_ROTATE_PREFS_NOTIFY), NULL);
        }
        self.rotateObserverAdded = NO;
    }
    if (self.powerSource) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), self.powerSource, kCFRunLoopCommonModes);
        CFRelease(self.powerSource);
        self.powerSource = NULL;
    }
}

- (void)menuWillOpen:(NSMenu *)menu {
    (void)menu;
    [self refresh];
}

- (void)refresh {
    MuyuTelemetry t;
    const char *blCfg = self.batteryLimitConfigPath ? self.batteryLimitConfigPath.UTF8String : NULL;
    collectTelemetry(&_prevIdle, blCfg, &t);

    char title[80];
    if (muyu_format_menubar_title(&t, title, sizeof(title)) > 0) {
        self.statusItem.button.title = [NSString stringWithUTF8String:title];
    }

    self.infoSoc.title = t.has_soc
        ? [NSString stringWithFormat:@"%@: %.1f C", [self tr:MUYU_STR_SOC_LABEL], t.soc_c]
        : [NSString stringWithFormat:@"%@: --", [self tr:MUYU_STR_SOC_LABEL]];

    if (t.has_cpu_mhz && t.has_cpu_busy) {
        self.infoCpu.title = [NSString stringWithFormat:@"%@: %u/%u/%u MHz (busy %u/%u/%u%%)",
                              [self tr:MUYU_STR_CPU_LABEL],
                              t.cpu_live_mhz[0], t.cpu_live_mhz[1], t.cpu_live_mhz[2],
                              t.cpu_busy_pct[0], t.cpu_busy_pct[1], t.cpu_busy_pct[2]];
    } else if (t.has_cpu_mhz) {
        self.infoCpu.title = [NSString stringWithFormat:@"%@: %u/%u/%u MHz",
                              [self tr:MUYU_STR_CPU_LABEL],
                              t.cpu_live_mhz[0], t.cpu_live_mhz[1], t.cpu_live_mhz[2]];
    } else if (t.has_cpu_busy) {
        self.infoCpu.title = [NSString stringWithFormat:@"%@: busy %u/%u/%u%%",
                              [self tr:MUYU_STR_CPU_LABEL],
                              t.cpu_busy_pct[0], t.cpu_busy_pct[1], t.cpu_busy_pct[2]];
    } else {
        self.infoCpu.title = [NSString stringWithFormat:@"%@: --", [self tr:MUYU_STR_CPU_LABEL]];
    }

    if (t.has_cpu_temp || t.has_gpu_temp || t.has_ddr_temp || t.has_pmic_temp) {
        NSString *cs = t.has_cpu_temp ? [NSString stringWithFormat:@"%.1f", t.cpu_c] : @"--";
        NSString *gs = t.has_gpu_temp ? [NSString stringWithFormat:@"%.1f", t.gpu_c] : @"--";
        NSString *ds = t.has_ddr_temp ? [NSString stringWithFormat:@"%.1f", t.ddr_c] : @"--";
        NSString *ps = t.has_pmic_temp ? [NSString stringWithFormat:@"%.1f", t.pmic_c] : @"--";
        self.infoTemps.title = [NSString stringWithFormat:@"%@: CPU %@ / GPU %@ / DDR %@ / PMIC %@ C",
                                [self tr:MUYU_STR_TEMPS_LABEL], cs, gs, ds, ps];
    } else {
        self.infoTemps.title = [NSString stringWithFormat:@"%@: --", [self tr:MUYU_STR_TEMPS_LABEL]];
    }

    char gxBuf[64];
    (void)muyu_format_gpu_gx_status(&t.gpu_gx, gxBuf, sizeof(gxBuf));
    NSString *gpuTemp = t.has_gpu_temp ? [NSString stringWithFormat:@"%.1f C", t.gpu_c] : @"--";
    NSString *gpuCap = t.has_gpu_max_mhz
        ? (t.gpu_max_mhz == 0u
           ? [NSString stringWithFormat:@"%@ (%u MHz)", [self tr:MUYU_STR_GPU_UNCAPPED], MUYU_GPU_TOP_OPP_MHZ]
           : [NSString stringWithFormat:@"%u MHz", t.gpu_max_mhz])
        : @"--";
    NSString *gpuLvl = t.has_gpu_cap ? [NSString stringWithFormat:@"L%u", t.gpu_cap_level] : @"--";
    if (t.gpu_gx.valid && t.gpu_gx.has_gx_mhz) {
        self.infoGpu.title = [NSString stringWithFormat:@"%@: %s \xc2\xb7 %@ (cap %@ / %@)",
                              [self tr:MUYU_STR_GPU_LABEL], gxBuf, gpuTemp, gpuCap, gpuLvl];
    } else {
        self.infoGpu.title = [NSString stringWithFormat:@"%@: %@ (cap %@ / %@)",
                              [self tr:MUYU_STR_GPU_LABEL], gpuTemp, gpuCap, gpuLvl];
    }
    for (NSMenuItem *item in self.gpuCapMenu.itemArray) {
        item.state = (t.has_gpu_max_mhz && (uint32_t)item.tag == t.gpu_max_mhz)
            ? NSControlStateValueOn : NSControlStateValueOff;
    }

    if (t.display.valid) {
        NSString *hzStr = (t.display.refresh_hz > 0u)
            ? [NSString stringWithFormat:@"%u Hz", t.display.refresh_hz]
            : @"--";
        NSString *blStr = t.display.has_brightness
            ? [NSString stringWithFormat:@"%d%% (%d/%d)",
               t.display.brightness_pct, t.display.brightness_code, t.display.brightness_max]
            : @"--";
        self.infoDisplay.title = [NSString stringWithFormat:@"%@: %@ \xc2\xb7 %@",
                                  [self tr:MUYU_STR_DISPLAY_LABEL], hzStr, blStr];
    } else {
        self.infoDisplay.title = [NSString stringWithFormat:@"%@: --", [self tr:MUYU_STR_DISPLAY_LABEL]];
    }
    self.refreshRateRoot.title = (t.display.valid && t.display.refresh_hz > 0u)
        ? [NSString stringWithFormat:@"%@ (%u Hz)", [self tr:MUYU_STR_REFRESH_RATE], t.display.refresh_hz]
        : [self tr:MUYU_STR_REFRESH_RATE];
    for (NSMenuItem *item in self.refreshRateMenu.itemArray) {
        item.state = (t.display.valid && (uint32_t)item.tag == t.display.refresh_hz)
            ? NSControlStateValueOn : NSControlStateValueOff;
    }

    if (t.display_color.night_shift_available) {
        self.nightShiftItem.enabled = YES;
        self.nightShiftItem.title = [self tr:MUYU_STR_NIGHT_SHIFT];
        self.nightShiftItem.state = t.display_color.night_shift_enabled
            ? NSControlStateValueOn : NSControlStateValueOff;
    } else {
        self.nightShiftItem.enabled = NO;
        self.nightShiftItem.state = NSControlStateValueOff;
        self.nightShiftItem.title = [NSString stringWithFormat:@"%@ (%@)",
                                     [self tr:MUYU_STR_NIGHT_SHIFT], [self tr:MUYU_STR_UNAVAILABLE]];
    }
    if (t.display_color.true_tone_available) {
        self.trueToneItem.enabled = YES;
        self.trueToneItem.title = [self tr:MUYU_STR_TRUE_TONE];
        self.trueToneItem.state = t.display_color.true_tone_enabled
            ? NSControlStateValueOn : NSControlStateValueOff;
    } else {
        self.trueToneItem.enabled = NO;
        self.trueToneItem.state = NSControlStateValueOff;
        self.trueToneItem.title = [NSString stringWithFormat:@"%@ (%@)",
                                   [self tr:MUYU_STR_TRUE_TONE], [self tr:MUYU_STR_UNAVAILABLE]];
    }

    char sbuf[96];
    (void)muyu_format_storage_status(&t.storage, sbuf, sizeof(sbuf));
    self.infoStorage.title = [NSString stringWithFormat:@"%@: %s", [self tr:MUYU_STR_STORAGE_LABEL], sbuf];

    if (t.has_load_mw) {
        char wbuf[24];
        (void)muyu_format_power_watts(t.load_mw, wbuf, sizeof(wbuf));
        self.infoLoad.title = [NSString stringWithFormat:@"%@: %s (%d mW)",
                               [self tr:MUYU_STR_POWER_LABEL], wbuf, t.load_mw];
    } else {
        self.infoLoad.title = [NSString stringWithFormat:@"%@: --", [self tr:MUYU_STR_POWER_LABEL]];
    }

    char flowText[192];
    muyu_format_power_flow(&t.flow, self.lang, flowText, sizeof flowText);
    self.infoFlow.title = [NSString stringWithUTF8String:flowText];
    self.infoFlow.hidden = t.flow.quality == MUYU_POWER_ABSENT;

    NSString *acStr = (t.ac == 1) ? [self tr:MUYU_STR_AC_POWER]
                    : (t.ac == 0) ? [self tr:MUYU_STR_BATTERY_POWER]
                                  : [self tr:MUYU_STR_UNKNOWN];
    NSString *pctStr = t.has_battery_pct ? [NSString stringWithFormat:@"%d%%", t.battery_pct] : @"--";
    NSString *mvStr = t.has_voltage_mv ? [NSString stringWithFormat:@"%d mV", t.voltage_mv] : @"--";
    self.infoBatt.title = [NSString stringWithFormat:@"%@: %@ / %@ / %@",
                           [self tr:MUYU_STR_BATTERY_LABEL], pctStr, mvStr, acStr];

    self.batteryLimitItem.state = (t.battery_limit.valid && t.battery_limit.enabled)
        ? NSControlStateValueOn : NSControlStateValueOff;

    self.infoL3.title = t.has_l3_off
        ? [NSString stringWithFormat:@"%@: %.1f%%", [self tr:MUYU_STR_L3_OFF_LABEL], t.l3_off_pct]
        : [NSString stringWithFormat:@"%@: --", [self tr:MUYU_STR_L3_OFF_LABEL]];
    self.infoWifi.title = t.has_wifi
        ? [NSString stringWithFormat:@"%@: irqs=%llu empty=%llu mode=%u",
                                     [self tr:MUYU_STR_WIFI_LABEL],
                                     (unsigned long long)t.wifi_irqs,
                                     (unsigned long long)t.wifi_empty,
                                     t.wifi_mode]
        : [NSString stringWithFormat:@"%@: --", [self tr:MUYU_STR_WIFI_LABEL]];

    char pbuf[192];
    (void)muyu_format_persist_status(&t.persist, pbuf, sizeof(pbuf));
    self.infoPersist.title = [NSString stringWithFormat:@"%@: %s", [self tr:MUYU_STR_PERSIST_LABEL], pbuf];

    self.rotateLockItem.state = (t.has_rotate_locked && t.rotate_locked)
        ? NSControlStateValueOn : NSControlStateValueOff;
    self.infoProfile.title = [NSString stringWithFormat:@"%@: %s",
                              [self tr:MUYU_STR_PROFILE_LABEL],
                              muyu_profile_name_localized(t.profile, self.lang)];
}

- (void)showNotice:(NSString *)msg {
    self.statusNotice.title = msg ?: @"";
    self.statusNotice.hidden = (msg.length == 0);
}

- (void)handleToggleBatteryLimit:(NSMenuItem *)sender {
    BOOL enable80 = (sender.state != NSControlStateValueOn);
    NSString *err = nil;
    const char *blCfg = self.batteryLimitConfigPath ? self.batteryLimitConfigPath.UTF8String : NULL;
    if (applyBatteryLimitPersistent(enable80, blCfg, &err)) {
        [self showNotice:enable80
            ? @"OK: 80% battery charge limit enabled (persistent)"
            : @"OK: Battery charge limit disabled (100%)"];
    } else {
        [self showNotice:[NSString stringWithFormat:@"Error: %@", err ?: @"failed"]];
    }
    [self refresh];
}

- (void)handleToggleNightShift:(NSMenuItem *)sender {
    BOOL next = (sender.state != NSControlStateValueOn);
    NSString *err = nil;
    if (setNightShiftEnabled(next, &err)) {
        [self showNotice:next ? @"OK: Night Shift enabled" : @"OK: Night Shift disabled"];
    } else {
        [self showNotice:[NSString stringWithFormat:@"Error: %@", err ?: @"failed"]];
    }
    [self refresh];
}

- (void)handleToggleTrueTone:(NSMenuItem *)sender {
    BOOL next = (sender.state != NSControlStateValueOn);
    NSString *err = nil;
    if (setTrueToneEnabled(next, &err)) {
        [self showNotice:next ? @"OK: True Tone enabled" : @"OK: True Tone disabled"];
    } else {
        [self showNotice:[NSString stringWithFormat:@"Error: %@", err ?: @"failed"]];
    }
    [self refresh];
}

- (void)handleRefreshRate:(NSMenuItem *)sender {
    uint32_t hz = (uint32_t)sender.tag;
    NSString *err = nil;
    if (setDisplayRefreshHz(hz, &err)) {
        [self showNotice:[NSString stringWithFormat:@"OK: Display refresh set to %u Hz", hz]];
    } else {
        [self showNotice:[NSString stringWithFormat:@"Error: %@", err ?: @"failed"]];
    }
    [self refresh];
}

- (void)handleGpuCap:(NSMenuItem *)sender {
    uint32_t mhz = (uint32_t)sender.tag;
    NSString *err = nil;
    if (setGpuMaxMhzSysctl(mhz, &err)) {
        [self showNotice:(mhz == 0u)
            ? @"OK: GPU cap uncapped (1100 MHz)"
            : [NSString stringWithFormat:@"OK: GPU cap set to %u MHz", mhz]];
    } else {
        [self showNotice:[NSString stringWithFormat:@"Error: %@", err ?: @"failed"]];
    }
    [self refresh];
}

- (void)handleToggleRotateLock:(NSMenuItem *)sender {
    (void)sender;
    BOOL next = !readRotateLockedPref();
    writeRotateLockedPref(next);
    [self showNotice:next ? @"Auto-rotation locked" : @"Auto-rotation unlocked"];
    [self refresh];
}

- (void)handleManualRotate:(NSMenuItem *)sender {
    int deg = (int)sender.tag;
    if (deg != 0 && deg != 90 && deg != 180 && deg != 270) {
        [self showNotice:@"Invalid rotation angle"];
        return;
    }
    NSTask *task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:@MUYU_CONTROL_ROTATE_BIN];
    task.arguments = @[@"--rotate", [NSString stringWithFormat:@"%d", deg]];
    NSError *err = nil;
    if (![task launchAndReturnError:&err]) {
        [self showNotice:[NSString stringWithFormat:@"Error: %@", err.localizedDescription ?: @"launch failed"]];
        return;
    }
    [task waitUntilExit];
    if (task.terminationStatus == 0) {
        [self showNotice:[NSString stringWithFormat:@"Rotated to %d\xc2\xb0", deg]];
    } else {
        [self showNotice:[NSString stringWithFormat:@"Rotate exited %d", task.terminationStatus]];
    }
}

- (void)handleAction:(NSMenuItem *)sender {
    MuyuActionPlan plan;
    const char *cfg = self.muyuConfigPath ? self.muyuConfigPath.UTF8String : NULL;
    if (!muyu_build_action((MuyuAction)sender.tag, cfg, NULL, &plan)) {
        [self showNotice:@"Invalid action"];
        return;
    }

    if (plan.uses_notification) {
        if (strcmp(plan.notification_name, MUYU_TOUCH_KEYBOARD_TOGGLE_NOTIFY) == 0) {
            postTouchKeyboardToggle();
            [self showNotice:@"Toggled Touch Keyboard"];
        }
        return;
    }

    if (plan.requires_confirm) {
        NSAlert *alert = [[NSAlert alloc] init];
        alert.messageText = [NSString stringWithUTF8String:plan.summary];
        alert.informativeText = plan.confirm_detail
            ? [NSString stringWithUTF8String:plan.confirm_detail]
            : @"Stage 0 will write a one-shot request to PMIC SDAM2 and restart macOS.";
        [alert addButtonWithTitle:plan.requires_reboot ? @"Restart" : @"Confirm"];
        [alert addButtonWithTitle:@"Cancel"];
        if ([alert runModal] != NSAlertFirstButtonReturn) {
            return;
        }
    }

    NSString *err = nil;
    BOOL ok = NO;
    if (plan.uses_mailbox) {
        ok = setMailboxRequestNext(&plan, &err);
        if (ok && plan.requires_reboot) {
            OSStatus st = sendLoginWindowRestart();
            if (st != noErr) {
                ok = NO;
                err = [NSString stringWithFormat:@"loginwindow restart failed (%d)", (int)st];
            }
        }
    } else if (plan.requires_admin && geteuid() != 0 && plan.argc >= 3 &&
               strcmp(plan.argv[0], MUYU_CONTROL_BOOT_SWITCH) == 0 &&
               strcmp(plan.argv[1], "default") == 0) {
        NSString *cmd = [NSString stringWithFormat:@"%s default %s", plan.argv[0], plan.argv[2]];
        ok = runAdminCommand(cmd, &err);
    } else {
        ok = spawnArgv(&plan, &err);
    }

    if (ok) {
        [self showNotice:[NSString stringWithFormat:@"OK: %s", plan.summary]];
    } else {
        [self showNotice:[NSString stringWithFormat:@"Error: %@", err ?: @"failed"]];
    }
    [self refresh];
}

@end

static void printUsage(FILE *out) {
    fprintf(out,
            "usage: MuyuControl [--self-test] [--dump] [--dry-run <action>] "
            "[--muyu-config <path>] [--battery-limit-config <path>] [--lang <en|zh>] [--interval <sec>]\n"
            "  actions: android | fastboot | menu | osk | sleep | gpu-cap:<mhz> | "
            "refresh:<60|120> | battery-limit:<on|off|0|50..100> | "
            "default-os:<macos|linux|android> | night-shift | true-tone | "
            "profile:<Performance|Balanced|Battery>\n");
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        BOOL selfTest = NO;
        BOOL dumpOnly = NO;
        const char *dryRunArg = NULL;
        const char *muyuConfigPath = NULL;
        const char *batteryLimitConfigPath = NULL;
        const char *langArg = NULL;
        double intervalSec = 0.0;

        for (int i = 1; i < argc; ++i) {
            const char *a = argv[i];
            if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
                printUsage(stdout);
                return 0;
            } else if (strcmp(a, "--self-test") == 0) {
                selfTest = YES;
            } else if (strcmp(a, "--dump") == 0) {
                dumpOnly = YES;
            } else if (strcmp(a, "--dry-run") == 0 && i + 1 < argc) {
                dryRunArg = argv[++i];
            } else if (strcmp(a, "--muyu-config") == 0 && i + 1 < argc) {
                muyuConfigPath = argv[++i];
            } else if (strcmp(a, "--battery-limit-config") == 0 && i + 1 < argc) {
                batteryLimitConfigPath = argv[++i];
            } else if (strcmp(a, "--lang") == 0 && i + 1 < argc) {
                langArg = argv[++i];
            } else if (strcmp(a, "--interval") == 0 && i + 1 < argc) {
                intervalSec = atof(argv[++i]);
                if (intervalSec < 0.0) intervalSec = 0.0;
            } else {
                fprintf(stderr, "MuyuControl: unknown argument '%s'\n", a);
                printUsage(stderr);
                return 2;
            }
        }

        if (selfTest) {
            char err[128] = {0};
            int rc = muyu_selftest(err, sizeof(err));
            if (rc != 0) {
                fprintf(stderr, "MuyuControl self-test FAILED (%d): %s\n", rc, err);
                return 1;
            }
            puts("MuyuControl self-test: PASS");
            return 0;
        }

        if (dryRunArg) {
            MuyuAction action;
            MuyuActionPlan plan;
            uint32_t gpuMhz = 0u;
            uint32_t refreshHz = 0u;
            bool battEn = false;
            uint32_t battPct = 0u;
            char argBuf[64];
            char out[512];
            BOOL built = NO;
            if (muyu_parse_refresh_arg(dryRunArg, &refreshHz)) {
                printf("action: Set display refresh rate to %u Hz (CoreGraphics CGDisplaySetDisplayMode)\n",
                       refreshHz);
                return 0;
            }
            if (muyu_parse_battery_limit_arg(dryRunArg, &battEn, &battPct)) {
                built = muyu_build_battery_limit_action(battEn, battPct, argBuf, sizeof(argBuf), &plan);
            } else if (muyu_parse_gpu_cap_arg(dryRunArg, &gpuMhz)) {
                built = muyu_build_gpu_cap_action(gpuMhz, argBuf, sizeof(argBuf), &plan);
            } else if (muyu_parse_action_arg(dryRunArg, &action)) {
                built = muyu_build_action(action, muyuConfigPath, NULL, &plan);
            }
            if (!built || muyu_format_action_plan(&plan, out, sizeof(out)) <= 0) {
                fprintf(stderr, "MuyuControl: invalid --dry-run action '%s'\n", dryRunArg);
                return 2;
            }
            fputs(out, stdout);
            return 0;
        }

        if (dumpOnly) {
            MuyuTelemetry t;
            char out[1536];
            collectTelemetry(NULL, batteryLimitConfigPath, &t);
            if (muyu_format_telemetry_report(&t, out, sizeof(out)) > 0) {
                fputs(out, stdout);
            }
            return 0;
        }

        MuyuLang lang = MUYU_LANG_EN;
        if (langArg) {
            lang = muyu_detect_lang(langArg);
        } else {
            NSString *pref = [NSLocale preferredLanguages].firstObject;
            if (pref) {
                lang = muyu_detect_lang(pref.UTF8String);
            }
        }

        NSApplication *app = [NSApplication sharedApplication];
        app.activationPolicy = NSApplicationActivationPolicyAccessory;
        MuyuControlApp *delegate = [[MuyuControlApp alloc] init];
        delegate.muyuConfigPath = muyuConfigPath ? [NSString stringWithUTF8String:muyuConfigPath] : nil;
        delegate.batteryLimitConfigPath = batteryLimitConfigPath ? [NSString stringWithUTF8String:batteryLimitConfigPath] : nil;
        delegate.lang = lang;
        delegate.intervalSec = intervalSec;
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
