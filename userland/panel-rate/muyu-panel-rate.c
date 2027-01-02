// SPDX-License-Identifier: BSD-2-Clause-Patent
// Built-in panel refresh-rate LaunchAgent for Xiaomi Pad 7 Pro (muyu).
// Ported from onepluspad-2pro-macos (erhai b72876d1):
//   - Initializes each unseen display topology to 120 Hz (or the panel's remembered rate) once,
//     preserving whatever refresh rate the user subsequently picks in System Settings.
//   - Temporarily holds 120 Hz (kCGConfigureForAppOnly) while the pen is in hand (MuyuPenInUse
//     on MuyuTouchHID) or while a policy hold is requested, and restores the user's permanent
//     refresh rate (CGRestorePermanentDisplayConfiguration) as soon as it is released.
#include <ColorSync/ColorSync.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "PanelRatePolicy.h"

#define MUYU_SEEN_KEY       CFSTR("DisplaysSeen")
#define MUYU_POLICY_HOLD    CFSTR("PolicyHold")
#define MUYU_PEN_IN_USE     CFSTR("MuyuPenInUse")

static MuyuPanelRatePolicy gPolicy;
static io_service_t gTouch;
static bool gCliHold;

static int byName(const void *a, const void *b)
{
    return (int)CFStringCompare(*(const CFStringRef *)a, *(const CFStringRef *)b, 0);
}

// Concatenate online displays' UUIDs in sorted order, and report the built-in panel ID (0 if none).
static CFStringRef copyDisplays(CGDirectDisplayID *panel)
{
    CGDirectDisplayID ids[16];
    CFStringRef names[16];
    uint32_t count = 0u;
    uint32_t n = 0u;
    *panel = 0;
    if (CGGetOnlineDisplayList(16, ids, &count) != kCGErrorSuccess) {
        return NULL;
    }
    for (uint32_t i = 0u; i < count; ++i) {
        if (CGDisplayIsBuiltin(ids[i])) {
            *panel = ids[i];
        }
        CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(ids[i]);
        if (!uuid) {
            continue;
        }
        names[n++] = CFUUIDCreateString(NULL, uuid);
        CFRelease(uuid);
    }
    qsort(names, n, sizeof(names[0]), byName);
    CFMutableStringRef all = CFStringCreateMutable(NULL, 0);
    if (!all) {
        for (uint32_t i = 0u; i < n; ++i) {
            CFRelease(names[i]);
        }
        return NULL;
    }
    for (uint32_t i = 0u; i < n; ++i) {
        CFStringAppend(all, names[i]);
        CFRelease(names[i]);
    }
    return all;
}

static bool setRate(CGDirectDisplayID panel, CGDisplayModeRef now, double rate, CGConfigureOption option)
{
    if (muyu_panel_rate_matches(CGDisplayModeGetRefreshRate(now), rate)) {
        return true;
    }
    const void *key = kCGDisplayShowDuplicateLowResolutionModes;
    const void *yes = kCFBooleanTrue;
    CFDictionaryRef options = CFDictionaryCreate(
        NULL, &key, &yes, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(panel, options);
    if (options) {
        CFRelease(options);
    }
    if (!modes) {
        return false;
    }
    const size_t curW = CGDisplayModeGetWidth(now);
    const size_t curPW = CGDisplayModeGetPixelWidth(now);
    const size_t curPH = CGDisplayModeGetPixelHeight(now);
    bool done = false;
    for (CFIndex i = 0; i < CFArrayGetCount(modes) && !done; ++i) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        if (!muyu_panel_rate_mode_matches(CGDisplayModeGetWidth(m),
                                          CGDisplayModeGetPixelWidth(m),
                                          CGDisplayModeGetPixelHeight(m),
                                          CGDisplayModeGetRefreshRate(m),
                                          curW, curPW, curPH, rate)) {
            continue;
        }
        CGDisplayConfigRef config = NULL;
        if (CGBeginDisplayConfiguration(&config) != kCGErrorSuccess) {
            continue;
        }
        if (CGConfigureDisplayWithDisplayMode(config, panel, m, NULL) != kCGErrorSuccess) {
            CGCancelDisplayConfiguration(config);
        } else {
            done = (CGCompleteDisplayConfiguration(config, option) == kCGErrorSuccess);
        }
    }
    CFRelease(modes);
    return done;
}

static bool penInUse(void)
{
    if (!gTouch) {
        return false;
    }
    CFTypeRef value = IORegistryEntryCreateCFProperty(gTouch, MUYU_PEN_IN_USE, NULL, 0);
    const bool active = (value == kCFBooleanTrue);
    if (value) {
        CFRelease(value);
    }
    return active;
}

static bool policyHoldRequested(void)
{
    if (gCliHold) {
        return true;
    }
    CFPropertyListRef pref = CFPreferencesCopyAppValue(MUYU_POLICY_HOLD, kCFPreferencesCurrentApplication);
    bool hold = false;
    if (pref) {
        if (CFGetTypeID(pref) == CFBooleanGetTypeID()) {
            hold = CFBooleanGetValue((CFBooleanRef)pref);
        } else if (CFGetTypeID(pref) == CFNumberGetTypeID()) {
            int v = 0;
            if (CFNumberGetValue((CFNumberRef)pref, kCFNumberIntType, &v)) {
                hold = (v != 0);
            }
        }
        CFRelease(pref);
    }
    return hold;
}

static void settled(CFRunLoopTimerRef timer, void *context)
{
    (void)timer;
    (void)context;
    CGDirectDisplayID panel = 0;
    CFStringRef displays = copyDisplays(&panel);
    CGDisplayModeRef now = (displays && panel) ? CGDisplayCopyDisplayMode(panel) : NULL;

    CFPropertyListRef old = CFPreferencesCopyAppValue(MUYU_SEEN_KEY, kCFPreferencesCurrentApplication);
    CFMutableArrayRef seen = (old && CFGetTypeID(old) == CFArrayGetTypeID())
                                 ? CFArrayCreateMutableCopy(NULL, 0, (CFArrayRef)old)
                                 : CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    const bool topologySeen = (displays && seen)
                                  ? CFArrayContainsValue(seen, CFRangeMake(0, CFArrayGetCount(seen)), displays)
                                  : false;
    const double currentHz = now ? CGDisplayModeGetRefreshRate(now) : 0.0;

    double targetHz = gPolicy.preferred_hz;
    const MuyuPanelRateAction action = muyu_panel_rate_step(
        &gPolicy, now != NULL, currentHz, topologySeen, penInUse(), policyHoldRequested(), &targetHz);

    if (action == MUYU_PANEL_RATE_SET_TEMP && now) {
        const bool ok = setRate(panel, now, targetHz, kCGConfigureForAppOnly);
        muyu_panel_rate_on_temp_applied(&gPolicy, ok);
    } else if (action == MUYU_PANEL_RATE_RESTORE) {
        CGRestorePermanentDisplayConfiguration();
    } else if (action == MUYU_PANEL_RATE_SET_PERMANENT && now && displays && seen) {
        const bool ok = setRate(panel, now, targetHz, kCGConfigurePermanently);
        muyu_panel_rate_on_permanent_applied(&gPolicy, ok);
        if (ok) {
            CFArrayAppendValue(seen, displays);
            CFPreferencesSetAppValue(MUYU_SEEN_KEY, seen, kCFPreferencesCurrentApplication);
            CFPreferencesAppSynchronize(kCFPreferencesCurrentApplication);
        }
    }

    if (seen) {
        CFRelease(seen);
    }
    if (old) {
        CFRelease(old);
    }
    if (now) {
        CGDisplayModeRelease(now);
    }
    if (displays) {
        CFRelease(displays);
    }
}

static void changed(CGDirectDisplayID display, CGDisplayChangeSummaryFlags flags, void *timer)
{
    (void)display;
    (void)flags;
    CFRunLoopTimerSetNextFireDate((CFRunLoopTimerRef)timer, CFAbsoluteTimeGetCurrent() + 1.0);
}

static void touchSays(void *context, io_service_t service, natural_t type, void *argument)
{
    (void)service;
    (void)argument;
    if (type == kIOMessageServicePropertyChange) {
        settled(NULL, context);
    }
}

int main(int argc, char **argv)
{
    double defaultHz = MUYU_PANEL_RATE_DEFAULT_HZ;
    double penHz = MUYU_PANEL_RATE_PEN_HZ;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--hold") == 0) {
            gCliHold = true;
        } else if (strcmp(argv[i], "--rate") == 0 && i + 1 < argc) {
            const double parsed = strtod(argv[++i], NULL);
            if (parsed >= 30.0 && parsed <= 240.0) {
                defaultHz = parsed;
                penHz = parsed;
            } else {
                fprintf(stderr, "muyu-panel-rate: invalid --rate value\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: muyu-panel-rate [--hold] [--rate <30..240>]\n");
            return 0;
        } else {
            fprintf(stderr, "Usage: muyu-panel-rate [--hold] [--rate <30..240>]\n");
            return 2;
        }
    }

    muyu_panel_rate_init(&gPolicy, defaultHz, penHz);

    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(
        NULL, CFAbsoluteTimeGetCurrent() + 1.0, 1e10, 0, 0, settled, NULL);
    if (!timer) {
        return 1;
    }
    CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopDefaultMode);
    if (CGDisplayRegisterReconfigurationCallback(changed, timer) != kCGErrorSuccess) {
        CFRelease(timer);
        return 1;
    }

    IONotificationPortRef port = IONotificationPortCreate(kIOMainPortDefault);
    io_object_t interest = 0;
    gTouch = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("MuyuTouchHID"));
    if (gTouch && port) {
        IOServiceAddInterestNotification(port, gTouch, kIOGeneralInterest, touchSays, NULL, &interest);
    }
    if (port) {
        CFRunLoopAddSource(CFRunLoopGetMain(), IONotificationPortGetRunLoopSource(port), kCFRunLoopDefaultMode);
    }
    CFRunLoopRun();
    return 0;
}
