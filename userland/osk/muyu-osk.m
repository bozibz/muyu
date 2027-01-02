// SPDX-License-Identifier: BSD-2-Clause-Patent
// muyu-osk: event-driven LaunchAgent choosing between MuyuTouchKeyboard (IMK
// palette) and macOS's built-in Accessibility Keyboard by the rules of OskPolicy.h.
//
// Runs in both LoginWindow and Aqua sessions via org.muyu.osk.plist with zero polling:
//   - MuyuKeyboard properties ("muyu-keyboard-state", "muyu-keyboard-attached",
//     "muyu-keyboard-table", and optional "muyu-keyboard-in-use")
//   - IOHIDDevice arrival/termination (external keyboards with HID letter+LED filter,
//     plus MuyuTouchKeyboard's virtual HID device)
//   - Universal Access Assistive Control settings change
//   - Screen lock / unlock notifications
//
// MUYU fast-path: when muyu-keyboard=0 (default), MuyuKeyboard.cpp sets
// muyu-keyboard-state="disabled" without setting muyu-keyboard-attached. Treating
// "disabled" and "absent-parked" as immediately resolving gCoverKnown=true avoids a
// 5 s stall at loginwindow.
//
// Optional environment overrides for pogo cover Serial exclusion:
//   MUYU_OSK_COVER_VID (hex/dec uint32, default 0 = disabled)
//   MUYU_OSK_COVER_PID (hex/dec uint32, default 0 = disabled)
//
// Diagnostics:
//   muyu-osk --probe | --once | --stderr
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <IOKit/hid/IOHIDUsageTables.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <os/log.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "OskPolicy.h"

_Static_assert(MUYU_OSK_HID_PAGE_GENERIC_DESKTOP == kHIDPage_GenericDesktop &&
                   MUYU_OSK_HID_USAGE_GD_MOUSE == kHIDUsage_GD_Mouse &&
                   MUYU_OSK_HID_USAGE_GD_KEYBOARD == kHIDUsage_GD_Keyboard,
               "OskPolicy.h HID usage constants must match IOHIDUsageTables.h");

#ifndef TOUCH_KEYBOARD_ID
#define TOUCH_KEYBOARD_ID "org.muyu.inputmethod.TouchKeyboard"
#endif
#ifndef TOUCH_KEYBOARD_PRODUCT
#define TOUCH_KEYBOARD_PRODUCT "MuyuTouchKeyboard"
#endif
#ifndef TOUCH_KEYBOARD_APP
#define TOUCH_KEYBOARD_APP "/Library/Input Methods/MuyuTouchKeyboard.app"
#endif

#define APP_ID "org.muyu.osk"
#define COVER_CLASS "MuyuKeyboard"
#define COVER_STATE_KEY "muyu-keyboard-state"
#define COVER_ATTACH_KEY "muyu-keyboard-attached"
#define COVER_TABLE_KEY "muyu-keyboard-table"
#define COVER_IN_USE_KEY "muyu-keyboard-in-use"
#define UA_DOMAIN CFSTR("com.apple.universalaccess")
#define UA_CHANGED CFSTR("UniversalAccessDomainAssistiveControlSettingsDidChangeNotification")
#define SCREEN_LOCKED CFSTR("com.apple.screenIsLocked")
#define SCREEN_UNLOCKED CFSTR("com.apple.screenIsUnlocked")

// HIToolbox SPI: option 2 enables a non-system input method without prompting.
extern OSStatus TISEnableInputSourceWithOptions(TISInputSourceRef source, uint32_t options);

typedef Boolean (*UABoolGetFn)(void);
typedef void (*UAVirtualKeyboardSetFn)(Boolean enabled,
                                       Boolean dwell,
                                       Boolean startStopAssistiveControl,
                                       Boolean startStopDwell);

typedef struct {
    bool ready;
    const char *library;
    UABoolGetFn isEnabled;
    UAVirtualKeyboardSetFn setEnabled;
    UABoolGetFn switchControlEnabled;
    char error[160];
} UaBackend;

typedef struct {
    uint64_t regId;
    uint32_t vendorId;
    uint32_t productId;
    uint32_t primaryUsagePage;
    uint32_t primaryUsage;
    bool typesLetters;
    char ioClass[128];
    char transport[64];
    char product[128];
    char serial[16];
} ExternalKeyboard;

static os_log_t gLog;
static bool gStderr = false;
static bool gRunning = false;
static UaBackend gUa;
static enum MuyuOskState gSystemWanted = MUYU_OSK_LEAVE;
static MuyuOskAutoHideState gAutoHide;
static uint32_t gCoverVendorId = 0u;
static uint32_t gCoverProductId = 0u;

static IONotificationPortRef gPort = NULL;
static io_iterator_t gCoverMatchIter = 0;
static io_service_t gCoverService = 0;
static io_object_t gCoverInterest = 0;
static bool gCoverInUse = false;
static bool gCoverKnown = false;

static io_iterator_t gHidMatchIter = 0;
static io_iterator_t gHidTermIter = 0;
enum { kMaxExternalKeyboards = 32 };
static ExternalKeyboard gExternals[kMaxExternalKeyboards];
static unsigned gExternalCount = 0;
static enum MuyuTouchKeyboard gTouchKeyboard = MUYU_TOUCH_ABSENT;
static uint64_t gTouchDevice = 0;
static dispatch_source_t gTouchExitSource = NULL;
static bool gLocked = false;

static void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void note(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (gLog) os_log(gLog, "%{public}s", line);
    if (gStderr) fprintf(stderr, "muyu-osk: %s\n", line);
}

static uint32_t readEnvUint32(const char *name) {
    const char *s = getenv(name);
    if (!s || !*s) return 0u;
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 0);
    if (errno || !end || *end || v > UINT32_MAX) return 0u;
    return (uint32_t)v;
}

static bool loadUaBackend(void) {
    static const char *const kLibs[] = {
        "/System/Library/PrivateFrameworks/UniversalAccess.framework/Frameworks/UniversalAccessCore.framework/UniversalAccessCore",
        "/System/Library/PrivateFrameworks/UniversalAccess.framework/UniversalAccess",
        "/usr/lib/libUniversalAccess.dylib",
    };
    memset(&gUa, 0, sizeof(gUa));
    for (size_t i = 0; i < sizeof(kLibs) / sizeof(kLibs[0]); ++i) {
        void *handle = dlopen(kLibs[i], RTLD_LAZY | RTLD_LOCAL);
        if (!handle) continue;
        UABoolGetFn isEn = (UABoolGetFn)dlsym(handle, "UAVirtualKeyboardIsEnabled");
        UAVirtualKeyboardSetFn setEn = (UAVirtualKeyboardSetFn)dlsym(handle, "UAVirtualKeyboardSetEnabled");
        if (!isEn || !setEn) continue;
        gUa.ready = true;
        gUa.library = kLibs[i];
        gUa.isEnabled = isEn;
        gUa.setEnabled = setEn;
        gUa.switchControlEnabled = (UABoolGetFn)dlsym(handle, "UASwitchControlIsEnabled");
        return true;
    }
    snprintf(gUa.error, sizeof(gUa.error),
             "UniversalAccessCore symbols UAVirtualKeyboardIsEnabled/SetEnabled unavailable");
    return false;
}

// launchd runs LoginWindow agents as root and Aqua agents as the logged-in user.
static bool atLoginWindow(void) {
    return geteuid() == 0;
}

static bool readBoolProperty(io_service_t service, CFStringRef key, bool *out) {
    if (!service) return false;
    CFTypeRef v = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    bool ok = false;
    if (v) {
        if (CFGetTypeID(v) == CFBooleanGetTypeID()) {
            *out = CFBooleanGetValue((CFBooleanRef)v) != false;
            ok = true;
        } else if (CFGetTypeID(v) == CFNumberGetTypeID()) {
            long n = 0;
            if (CFNumberGetValue((CFNumberRef)v, kCFNumberLongType, &n)) {
                *out = (n != 0);
                ok = true;
            }
        }
        CFRelease(v);
    }
    return ok;
}

static bool readUint32Property(io_service_t service, CFStringRef key, uint32_t *out) {
    if (!service) return false;
    CFTypeRef v = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    bool ok = false;
    if (v) {
        if (CFGetTypeID(v) == CFNumberGetTypeID()) {
            long long n = 0;
            if (CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &n) && n >= 0) {
                *out = (uint32_t)n;
                ok = true;
            }
        }
        CFRelease(v);
    }
    return ok;
}

static void readStringProperty(io_service_t service, CFStringRef key, bool searchParents, char *out, size_t cap) {
    if (!cap) return;
    out[0] = '\0';
    if (!service) return;
    CFTypeRef v = searchParents
        ? IORegistryEntrySearchCFProperty(service, kIOServicePlane, key, kCFAllocatorDefault,
                                          kIORegistryIterateRecursively | kIORegistryIterateParents)
        : IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    if (v) {
        if (CFGetTypeID(v) == CFStringGetTypeID()) {
            CFStringGetCString((CFStringRef)v, out, (CFIndex)cap, kCFStringEncodingUTF8);
        }
        CFRelease(v);
    }
}

static void hidInspectUsages(io_service_t service,
                             uint32_t *primaryPage,
                             uint32_t *primaryUsage,
                             bool *hasKeyboard) {
    *primaryPage = 0;
    *primaryUsage = 0;
    readUint32Property(service, CFSTR(kIOHIDPrimaryUsagePageKey), primaryPage);
    readUint32Property(service, CFSTR(kIOHIDPrimaryUsageKey), primaryUsage);
    if (!hasKeyboard) return;
    *hasKeyboard = (*primaryPage == kHIDPage_GenericDesktop && *primaryUsage == kHIDUsage_GD_Keyboard);
    if (*hasKeyboard) return;

    CFTypeRef pairs = IORegistryEntryCreateCFProperty(service, CFSTR(kIOHIDDeviceUsagePairsKey), kCFAllocatorDefault, 0);
    if (!pairs) return;
    if (CFGetTypeID(pairs) == CFArrayGetTypeID()) {
        CFArrayRef arr = (CFArrayRef)pairs;
        CFIndex count = CFArrayGetCount(arr);
        for (CFIndex i = 0; i < count; ++i) {
            CFTypeRef item = CFArrayGetValueAtIndex(arr, i);
            if (!item || CFGetTypeID(item) != CFDictionaryGetTypeID()) continue;
            CFDictionaryRef dict = (CFDictionaryRef)item;
            CFTypeRef p = CFDictionaryGetValue(dict, CFSTR(kIOHIDDeviceUsagePageKey));
            CFTypeRef u = CFDictionaryGetValue(dict, CFSTR(kIOHIDDeviceUsageKey));
            long pv = -1, uv = -1;
            if (p && u &&
                CFGetTypeID(p) == CFNumberGetTypeID() &&
                CFGetTypeID(u) == CFNumberGetTypeID() &&
                CFNumberGetValue((CFNumberRef)p, kCFNumberLongType, &pv) &&
                CFNumberGetValue((CFNumberRef)u, kCFNumberLongType, &uv) &&
                pv == kHIDPage_GenericDesktop && uv == kHIDUsage_GD_Keyboard) {
                *hasKeyboard = true;
                break;
            }
        }
    }
    CFRelease(pairs);
}

static void inspectHidDevice(io_service_t service, ExternalKeyboard *info, bool *hasUsage, bool *isExternal) {
    memset(info, 0, sizeof(*info));
    IORegistryEntryGetRegistryEntryID(service, &info->regId);
    io_name_t cls = {};
    if (IOObjectGetClass(service, cls) == KERN_SUCCESS) {
        strlcpy(info->ioClass, cls, sizeof(info->ioClass));
    }
    readUint32Property(service, CFSTR(kIOHIDVendorIDKey), &info->vendorId);
    readUint32Property(service, CFSTR(kIOHIDProductIDKey), &info->productId);
    readStringProperty(service, CFSTR(kIOHIDTransportKey), true, info->transport, sizeof(info->transport));
    readStringProperty(service, CFSTR(kIOHIDProductKey), false, info->product, sizeof(info->product));
    readStringProperty(service, CFSTR(kIOHIDSerialNumberKey), false, info->serial, sizeof(info->serial));
    hidInspectUsages(service, &info->primaryUsagePage, &info->primaryUsage, hasUsage);
    bool builtIn = false;
    readBoolProperty(service, CFSTR(kIOHIDBuiltInKey), &builtIn);
    CFTypeRef descriptor = IORegistryEntryCreateCFProperty(service, CFSTR(kIOHIDReportDescriptorKey),
                                                           kCFAllocatorDefault, 0);
    info->typesLetters = descriptor && CFGetTypeID(descriptor) == CFDataGetTypeID() &&
                         muyu_osk_types_letters(CFDataGetBytePtr((CFDataRef)descriptor),
                                                (size_t)CFDataGetLength((CFDataRef)descriptor));
    if (descriptor) CFRelease(descriptor);
    *isExternal = muyu_osk_is_external_keyboard_ex(builtIn,
                                                   info->vendorId,
                                                   info->productId,
                                                   info->transport,
                                                   info->primaryUsagePage,
                                                   info->primaryUsage,
                                                   info->typesLetters,
                                                   gCoverVendorId,
                                                   gCoverProductId);
}

static bool isTouchKeyboard(const ExternalKeyboard *info) {
    char user[16];
    snprintf(user, sizeof(user), "%u", getuid());
    return strcmp(info->product, TOUCH_KEYBOARD_PRODUCT) == 0 && strcmp(info->serial, user) == 0;
}

static bool addExternalKeyboard(const ExternalKeyboard *info) {
    for (unsigned i = 0; i < gExternalCount; ++i) {
        if (gExternals[i].regId == info->regId) return false;
    }
    if (gExternalCount >= kMaxExternalKeyboards) {
        note("external keyboard table full (%u), ignoring %#llx", gExternalCount, (unsigned long long)info->regId);
        return false;
    }
    gExternals[gExternalCount++] = *info;
    return true;
}

static bool removeExternalKeyboard(uint64_t regId, ExternalKeyboard *removed) {
    for (unsigned i = 0; i < gExternalCount; ++i) {
        if (gExternals[i].regId == regId) {
            if (removed) *removed = gExternals[i];
            gExternals[i] = gExternals[--gExternalCount];
            return true;
        }
    }
    return false;
}

static void refreshCoverStateFromService(io_service_t service) {
    if (!service) return;
    bool inUse = false;
    const bool hasInUse = readBoolProperty(service, CFSTR(COVER_IN_USE_KEY), &inUse);
    char state[64];
    readStringProperty(service, CFSTR(COVER_STATE_KEY), false, state, sizeof(state));
    bool attached = false;
    const bool hasAttached =
        readBoolProperty(service, CFSTR(COVER_ATTACH_KEY), &attached) ||
        readBoolProperty(service, CFSTR("CoverConnected"), &attached);
    char table[32];
    readStringProperty(service, CFSTR(COVER_TABLE_KEY), false, table, sizeof(table));
    muyu_osk_eval_cover_state(hasInUse, inUse, state, hasAttached, attached, table,
                              &gCoverKnown, &gCoverInUse);
}

static void postTouchKeyboardAutoHide(enum MuyuOskHideReason reason) {
    CFNotificationCenterRef dc = CFNotificationCenterGetDistributedCenter();
    if (dc) {
        CFNotificationCenterPostNotification(dc, CFSTR(MUYU_OSK_AUTOHIDE_NOTIFY), NULL, NULL, true);
    }
    note("auto-hide touch keyboard (reason=%s cover=%d ext=%u count=%u)",
         muyu_osk_hide_reason_name(reason), gCoverInUse ? 1 : 0, gExternalCount, gAutoHide.hideCount);
}

static void refreshCoverState(void) {
    refreshCoverStateFromService(gCoverService);
}

static MuyuOskFacts currentFacts(void) {
    return (MuyuOskFacts){
        .switchControl = gUa.switchControlEnabled && gUa.switchControlEnabled(),
        .keyboard = gCoverInUse || gExternalCount > 0,
        .coverUnknown = !gCoverKnown,
        .loginOrLocked = gLocked || atLoginWindow(),
        .touchKeyboard = gTouchKeyboard,
    };
}

static const char *stateName(enum MuyuOskState state) {
    return state == MUYU_OSK_ON ? "on" : state == MUYU_OSK_OFF ? "off" : "leave";
}

static void reconcile(const char *trigger);

static void touchKeyboardFailed(const char *trigger) {
    if (gTouchKeyboard == MUYU_TOUCH_FAILED) return;
    gTouchKeyboard = MUYU_TOUCH_FAILED;
    reconcile(trigger);
}

static void startTouchKeyboard(void) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (gTouchKeyboard == MUYU_TOUCH_STARTING) {
            note("%s did not publish HID device within 5s; falling back to system keyboard", TOUCH_KEYBOARD_APP);
            touchKeyboardFailed("startup-timeout");
        }
    });
    NSWorkspaceOpenConfiguration *how = [NSWorkspaceOpenConfiguration configuration];
    how.activates = how.addsToRecentItems = NO;
    [NSWorkspace.sharedWorkspace openApplicationAtURL:[NSURL fileURLWithPath:@TOUCH_KEYBOARD_APP]
                                        configuration:how
                                    completionHandler:^(NSRunningApplication *app, NSError *error) {
        if (error) note("starting %s: %s", TOUCH_KEYBOARD_APP, error.description.UTF8String);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (error || !app) {
                touchKeyboardFailed("not-started");
                return;
            }
            if (gTouchExitSource) {
                dispatch_source_cancel(gTouchExitSource);
                gTouchExitSource = NULL;
            }
            dispatch_source_t src = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC,
                                                           (uintptr_t)app.processIdentifier,
                                                           DISPATCH_PROC_EXIT,
                                                           dispatch_get_main_queue());
            gTouchExitSource = src;
            dispatch_source_set_event_handler(src, ^{
                dispatch_source_cancel(src);
                if (gTouchExitSource == src) gTouchExitSource = NULL;
                if (gTouchKeyboard == MUYU_TOUCH_STARTING) {
                    touchKeyboardFailed("exited");
                }
            });
            dispatch_activate(src);
        });
    }];
}

static void setTouchKeyboard(bool on) {
    NSDictionary *ours = @{(__bridge id)kTISPropertyBundleID: @TOUCH_KEYBOARD_ID};
    NSArray *sources = CFBridgingRelease(TISCreateInputSourceList((__bridge CFDictionaryRef)ours, true));
    if (!sources.count && on) {
        const OSStatus error = TISRegisterInputSource((__bridge CFURLRef)[NSURL fileURLWithPath:@TOUCH_KEYBOARD_APP]);
        if (error) note("registering %s: %d", TOUCH_KEYBOARD_APP, (int)error);
        sources = CFBridgingRelease(TISCreateInputSourceList((__bridge CFDictionaryRef)ours, true));
    }
    TISInputSourceRef source = (__bridge TISInputSourceRef)sources.firstObject;
    if (!source && on) {
        gTouchKeyboard = MUYU_TOUCH_FAILED;
        return;
    }
    if (!source) return;
    CFBooleanRef selected = TISGetInputSourceProperty(source, kTISPropertyInputSourceIsSelected);
    if (selected && (CFBooleanGetValue(selected) != false) == on) return;
    OSStatus error = on ? TISEnableInputSourceWithOptions(source, 2) : TISDeselectInputSource(source);
    if (on && !error) error = TISSelectInputSource(source);
    note("touch keyboard %s: %d", on ? "on" : "off", (int)error);
    if (on && error) gTouchKeyboard = MUYU_TOUCH_FAILED;
}

static void reconcile(const char *trigger) {
    if (!gUa.ready) return;
    bool shouldHide = false;
    const enum MuyuOskHideReason hideReason =
        muyu_osk_autohide_step(&gAutoHide, gCoverInUse, gExternalCount, &shouldHide);
    if (shouldHide) {
        postTouchKeyboardAutoHide(hideReason);
    }
    const MuyuOskFacts before = currentFacts();
    const enum MuyuOskState touch = muyu_osk_target(before).touch;
    if (touch != MUYU_OSK_LEAVE) setTouchKeyboard(touch == MUYU_OSK_ON);
    if (muyu_osk_starts_touch(&gTouchKeyboard, muyu_osk_wants_touch_app(before))) startTouchKeyboard();

    const MuyuOskFacts now = currentFacts();
    const MuyuOskTarget target = muyu_osk_target(now);
    const bool enabled = gUa.isEnabled() != false;
    if (!muyu_osk_switches(&gSystemWanted, target.system, enabled)) return;
    gUa.setEnabled(!enabled, false, true, true);
    note("trigger=%s cover=%s ext=%u login-or-locked=%d touch-keyboard=%d -> system=%s enabled=%d->%d",
         trigger,
         !now.coverUnknown ? (gCoverInUse ? "in-use" : "away") : "unknown",
         gExternalCount,
         now.loginOrLocked ? 1 : 0,
         now.touchKeyboard == MUYU_TOUCH_THERE ? 1 : 0,
         stateName(target.system),
         enabled ? 1 : 0,
         gUa.isEnabled() ? 1 : 0);
}

static void coverInterestCallback(void *ctx, io_service_t service, natural_t messageType, void *argument) {
    (void)ctx;
    (void)service;
    (void)argument;
    if (messageType == kIOMessageServiceIsTerminated) {
        note("%s terminated", COVER_CLASS);
        if (gCoverInterest) IOObjectRelease(gCoverInterest);
        if (gCoverService) IOObjectRelease(gCoverService);
        gCoverInterest = 0;
        gCoverService = 0;
        gCoverInUse = false;
        gCoverKnown = true;
        if (gRunning) reconcile("cover-terminated");
        return;
    }
    if (messageType == kIOMessageServicePropertyChange) {
        const bool prevInUse = gCoverInUse;
        const bool prevKnown = gCoverKnown;
        refreshCoverState();
        if (prevInUse != gCoverInUse || prevKnown != gCoverKnown) {
            note("%s state resolved: known=%d in-use=%d", COVER_CLASS, gCoverKnown ? 1 : 0, gCoverInUse ? 1 : 0);
        }
        if (gRunning) reconcile("cover-property");
    }
}

static void uaChangedCallback(CFNotificationCenterRef center, void *observer, CFNotificationName name,
                              const void *object, CFDictionaryRef userInfo) {
    (void)center;
    (void)observer;
    (void)name;
    (void)object;
    CFNumberRef pid = userInfo ? CFDictionaryGetValue(userInfo, CFSTR("pid")) : NULL;
    int poster = 0;
    if (pid && CFGetTypeID(pid) == CFNumberGetTypeID() &&
        CFNumberGetValue(pid, kCFNumberIntType, &poster) && poster == getpid()) {
        return;
    }
    CFPreferencesAppSynchronize(UA_DOMAIN);
    if (gRunning) reconcile("ua-changed");
}

static void lockCallback(CFNotificationCenterRef center, void *observer, CFNotificationName name,
                         const void *object, CFDictionaryRef userInfo) {
    (void)center;
    (void)observer;
    (void)object;
    (void)userInfo;
    gLocked = CFEqual(name, SCREEN_LOCKED);
    if (gRunning) reconcile(gLocked ? "locked" : "unlocked");
}

static void readLocked(void) {
    NSDictionary *session = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    gLocked = [session[@"CGSSessionScreenIsLocked"] boolValue];
}

static void drainCoverIterator(io_iterator_t iter, bool notify) {
    bool foundNew = false;
    for (io_service_t service; (service = IOIteratorNext(iter));) {
        if (gCoverService) {
            IOObjectRelease(service);
            continue;
        }
        gCoverService = service;
        if (IOServiceAddInterestNotification(gPort, gCoverService, kIOGeneralInterest,
                                             coverInterestCallback, NULL, &gCoverInterest) != KERN_SUCCESS) {
            note("IOServiceAddInterestNotification failed for %s", COVER_CLASS);
        }
        refreshCoverState();
        note("watching %s (known=%d in-use=%d)", COVER_CLASS, gCoverKnown ? 1 : 0, gCoverInUse ? 1 : 0);
        foundNew = true;
    }
    if (foundNew && notify && gRunning) reconcile("cover-matched");
}

static void coverMatchedCallback(void *ctx, io_iterator_t iter) {
    (void)ctx;
    drainCoverIterator(iter, true);
}

static void drainHidMatched(io_iterator_t iter, bool notify) {
    bool changed = false;
    for (io_service_t service; (service = IOIteratorNext(iter));) {
        ExternalKeyboard info;
        bool isExternal = false;
        inspectHidDevice(service, &info, NULL, &isExternal);
        IOObjectRelease(service);
        if (isTouchKeyboard(&info)) {
            gTouchDevice = info.regId;
            gTouchKeyboard = MUYU_TOUCH_THERE;
            changed = true;
        }
        if (isExternal && addExternalKeyboard(&info)) {
            changed = true;
            if (notify) {
                note("external keyboard added: reg=%#llx vid=%#06x pid=%#06x transport=%s product=\"%s\"",
                     (unsigned long long)info.regId, info.vendorId, info.productId,
                     info.transport[0] ? info.transport : "-", info.product[0] ? info.product : "-");
            }
        }
    }
    if (changed && notify && gRunning) reconcile("hid-added");
}

static void hidMatchedCallback(void *ctx, io_iterator_t iter) {
    (void)ctx;
    drainHidMatched(iter, true);
}

static void hidTerminatedCallback(void *ctx, io_iterator_t iter) {
    (void)ctx;
    bool changed = false;
    for (io_service_t service; (service = IOIteratorNext(iter));) {
        uint64_t regId = 0;
        IORegistryEntryGetRegistryEntryID(service, &regId);
        IOObjectRelease(service);
        if (regId == gTouchDevice) {
            gTouchDevice = 0;
            gTouchKeyboard = MUYU_TOUCH_FAILED;
            changed = true;
        }
        ExternalKeyboard removed;
        if (removeExternalKeyboard(regId, &removed)) {
            changed = true;
            note("external keyboard removed: reg=%#llx vid=%#06x pid=%#06x transport=%s product=\"%s\"",
                 (unsigned long long)removed.regId, removed.vendorId, removed.productId,
                 removed.transport[0] ? removed.transport : "-", removed.product[0] ? removed.product : "-");
        }
    }
    if (changed && gRunning) reconcile("hid-removed");
}

static void scanSnapshot(bool verboseProbe) {
    gCoverInUse = false;
    gCoverKnown = true;
    gExternalCount = 0;
    gTouchKeyboard = MUYU_TOUCH_FAILED;
    readLocked();

    bool coverFound = false;
    char coverState[64] = "";
    io_service_t cover = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(COVER_CLASS));
    if (cover) {
        coverFound = true;
        readStringProperty(cover, CFSTR(COVER_STATE_KEY), false, coverState, sizeof(coverState));
        refreshCoverStateFromService(cover);
        IOObjectRelease(cover);
    }

    if (verboseProbe) {
        printf("muyu-osk probe:\n");
        printf("  session: %s\n", atLoginWindow() ? "loginwindow" : "aqua");
        if (gUa.ready) {
            printf("  backend: %s\n", gUa.library);
            printf("  osk-enabled: %d\n", gUa.isEnabled() ? 1 : 0);
            if (gUa.switchControlEnabled) {
                printf("  switch-control: %d\n", gUa.switchControlEnabled() ? 1 : 0);
            }
        } else {
            printf("  backend: unavailable (%s)\n", gUa.error);
        }
        printf("  cover: %s state=\"%s\" in-use=%d (serial-filter vid=%#06x pid=%#06x)\n",
               coverFound ? "found" : "absent",
               coverState[0] ? coverState : "-",
               gCoverInUse ? 1 : 0,
               gCoverVendorId,
               gCoverProductId);
        printf("  keyboard HID devices:\n");
    }

    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOHIDDevice"), &it) == KERN_SUCCESS) {
        for (io_service_t s; (s = IOIteratorNext(it));) {
            ExternalKeyboard info;
            bool hasUsage = false, isExternal = false;
            inspectHidDevice(s, &info, verboseProbe ? &hasUsage : NULL, &isExternal);
            IOObjectRelease(s);
            if (isExternal) addExternalKeyboard(&info);
            if (isTouchKeyboard(&info)) gTouchKeyboard = MUYU_TOUCH_THERE;
            if (verboseProbe && hasUsage) {
                printf("    reg=%#llx class=%s vid=%#06x pid=%#06x primary=%u/%u letters=%d transport=%s product=\"%s\" external=%s\n",
                       (unsigned long long)info.regId, info.ioClass, info.vendorId, info.productId,
                       info.primaryUsagePage, info.primaryUsage, info.typesLetters ? 1 : 0,
                       info.transport[0] ? info.transport : "-", info.product[0] ? info.product : "-",
                       isExternal ? "yes" : "no");
            }
        }
        IOObjectRelease(it);
    }

    if (verboseProbe) {
        const MuyuOskFacts now = currentFacts();
        const MuyuOskTarget target = muyu_osk_target(now);
        printf("  external-keyboards: %u\n", gExternalCount);
        printf("  auto-hide: %s\n", gAutoHide.autoHideEnabled ? "enabled" : "disabled");
        printf("  login-or-locked=%d touch-keyboard=%d\n",
               now.loginOrLocked ? 1 : 0,
               now.touchKeyboard == MUYU_TOUCH_THERE ? 1 : 0);
        printf("  target: touch=%s system=%s\n", stateName(target.touch), stateName(target.system));
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        bool doProbe = false, doOnce = false;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--probe") == 0) doProbe = true;
            else if (strcmp(argv[i], "--once") == 0) doOnce = true;
            else if (strcmp(argv[i], "--stderr") == 0) gStderr = true;
            else {
                fprintf(stderr, "usage: muyu-osk [--probe | --once] [--stderr]\n");
                return 2;
            }
        }

        gCoverVendorId = readEnvUint32("MUYU_OSK_COVER_VID");
        gCoverProductId = readEnvUint32("MUYU_OSK_COVER_PID");
        const char *autoHideEnv = getenv("MUYU_OSK_AUTOHIDE");
        const bool autoHideEnabled = !(autoHideEnv && strcmp(autoHideEnv, "0") == 0);
        muyu_osk_autohide_init(&gAutoHide, autoHideEnabled);
        gLog = os_log_create(APP_ID, "daemon");
        loadUaBackend();

        if (doProbe) {
            scanSnapshot(true);
            return gUa.ready ? 0 : 1;
        }

        if (!gUa.ready) {
            note("%s; exiting cleanly", gUa.error);
            return doOnce ? 1 : 0;
        }

        if (doOnce) {
            scanSnapshot(false);
            reconcile("startup");
            return 0;
        }

        gPort = IONotificationPortCreate(kIOMainPortDefault);
        if (!gPort) {
            note("IONotificationPortCreate failed");
            return 1;
        }
        IONotificationPortSetDispatchQueue(gPort, dispatch_get_main_queue());

        // Arm termination before first-match so removals during startup are never missed.
        if (IOServiceAddMatchingNotification(gPort, kIOTerminatedNotification,
                                             IOServiceMatching("IOHIDDevice"),
                                             hidTerminatedCallback, NULL, &gHidTermIter) == KERN_SUCCESS) {
            for (io_service_t s; (s = IOIteratorNext(gHidTermIter));) IOObjectRelease(s);
        }
        if (IOServiceAddMatchingNotification(gPort, kIOFirstMatchNotification,
                                             IOServiceMatching(COVER_CLASS),
                                             coverMatchedCallback, NULL, &gCoverMatchIter) == KERN_SUCCESS) {
            drainCoverIterator(gCoverMatchIter, false);
        }
        if (IOServiceAddMatchingNotification(gPort, kIOFirstMatchNotification,
                                             IOServiceMatching("IOHIDDevice"),
                                             hidMatchedCallback, NULL, &gHidMatchIter) == KERN_SUCCESS) {
            drainHidMatched(gHidMatchIter, false);
        }

        CFNotificationCenterAddObserver(CFNotificationCenterGetDistributedCenter(), NULL, uaChangedCallback, UA_CHANGED,
                                        NULL, CFNotificationSuspensionBehaviorDeliverImmediately);
        CFNotificationCenterAddObserver(CFNotificationCenterGetDistributedCenter(), NULL, lockCallback, SCREEN_LOCKED,
                                        NULL, CFNotificationSuspensionBehaviorDeliverImmediately);
        CFNotificationCenterAddObserver(CFNotificationCenterGetDistributedCenter(), NULL, lockCallback, SCREEN_UNLOCKED,
                                        NULL, CFNotificationSuspensionBehaviorDeliverImmediately);
        readLocked();

        gRunning = true;
        note("started (session=%s cover=%s ext=%u touch-keyboard=%d locked=%d system-keyboard=%d)",
             atLoginWindow() ? "loginwindow" : "aqua",
             !gCoverKnown ? "unknown" : (gCoverInUse ? "in-use" : "away"),
             gExternalCount,
             gTouchKeyboard == MUYU_TOUCH_THERE ? 1 : 0,
             gLocked ? 1 : 0,
             gUa.isEnabled() ? 1 : 0);
        reconcile("startup");
        // Fallback if MuyuKeyboard is absent or has not published its first state within 5 s.
        // When muyu-keyboard=0, muyu-keyboard-state="disabled" already resolved gCoverKnown=true.
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            if (gCoverKnown) return;
            gCoverKnown = true;
            reconcile("no-answer-about-the-cover");
        });
        CFRunLoopRun();
    }
    return 0;
}
