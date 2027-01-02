// SPDX-License-Identifier: BSD-2-Clause-Patent
// CLI utility for Xiaomi Pad 7 Pro (muyu) Focus Pen userland status and scan-mode control.
// Ported from onepluspad-2pro-macos (erhai 00e7d461 / cd65174b / a6c403d9).
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <libproc.h>
#include <notify.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "PenProperties.h"

#define MUYU_PEN_APP_ID CFSTR("org.muyu.pen")

static int cfNumberOrBool(CFTypeRef value, int missing)
{
    int v = missing;
    if (!value) {
        return v;
    }
    if (CFGetTypeID(value) == CFNumberGetTypeID()) {
        CFNumberGetValue((CFNumberRef)value, kCFNumberIntType, &v);
    } else if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
        v = CFBooleanGetValue((CFBooleanRef)value) ? 1 : 0;
    }
    return v;
}

static int servicePropertyInt(io_service_t service, CFStringRef key)
{
    CFTypeRef value = IORegistryEntryCreateCFProperty(service, key, NULL, 0);
    const int v = cfNumberOrBool(value, -1);
    if (value) {
        CFRelease(value);
    }
    return v;
}

static int prefInt(CFStringRef key, int missing)
{
    CFTypeRef value = CFPreferencesCopyAppValue(key, MUYU_PEN_APP_ID);
    const int v = cfNumberOrBool(value, missing);
    if (value) {
        CFRelease(value);
    }
    return v;
}

static const char *dictText(CFDictionaryRef state, CFStringRef key, char *out, size_t size)
{
    CFTypeRef raw = CFDictionaryGetValue(state, key);
    if (!raw || CFGetTypeID(raw) != CFStringGetTypeID()) {
        return "none";
    }
    if (!CFStringGetCString((CFStringRef)raw, out, (CFIndex)size, kCFStringEncodingUTF8) || !out[0]) {
        return "none";
    }
    return out;
}

static void printStatus(io_service_t touch)
{
    static const char *const kRadio[] = {
        "not used yet", "resetting", "unsupported", "unauthorized", "off", "on",
    };
    CFPropertyListRef rawState = CFPreferencesCopyAppValue(CFSTR("State"), MUYU_PEN_APP_ID);
    CFDictionaryRef state = (rawState && CFGetTypeID(rawState) == CFDictionaryGetTypeID())
                                ? (CFDictionaryRef)rawState
                                : NULL;
    char a[256];
    char b[256];
    char procName[2 * MAXCOMLEN + 1] = "";
    if (state) {
        const unsigned power = (unsigned)cfNumberOrBool(CFDictionaryGetValue(state, CFSTR("Radio")), 0);
        const int pid = cfNumberOrBool(CFDictionaryGetValue(state, CFSTR("Process")), 0);
        if (pid > 0) {
            proc_name(pid, procName, sizeof(procName));
        }
        printf("daemon     %s\n",
               strcmp(procName, "MuyuPenDaemon") == 0 ? "running" : "not running (showing last state)");
        printf("bluetooth  %s\n", power < 6u ? kRadio[power] : "unknown");
        printf("pen        %s: %s\n",
               dictText(state, CFSTR("Name"), a, sizeof(a)),
               dictText(state, CFSTR("Stage"), b, sizeof(b)));
        printf("identity   verified=%d, driver properties confirmed=%d, retries=%d\n",
               cfNumberOrBool(CFDictionaryGetValue(state, CFSTR("IdentityVerified")), 0),
               cfNumberOrBool(CFDictionaryGetValue(state, CFSTR("DriverPropertiesConfirmed")), 0),
               cfNumberOrBool(CFDictionaryGetValue(state, CFSTR("DriverRetries")), 0));
        printf("pressure   ready=%d, observing=%d, retries=%d, rejected=%d, %s\n",
               cfNumberOrBool(CFDictionaryGetValue(state, CFSTR("ForceReady")), 0),
               cfNumberOrBool(CFDictionaryGetValue(state, CFSTR("ForceWatching")), 0),
               cfNumberOrBool(CFDictionaryGetValue(state, CFSTR("ForceRetries")), 0),
               cfNumberOrBool(CFDictionaryGetValue(state, CFSTR("ForceRejected")), 0),
               dictText(state, CFSTR("ForceStatus"), a, sizeof(a)));
        const int batt = cfNumberOrBool(CFDictionaryGetValue(state, CFSTR("Battery")), -1);
        if (batt >= 0 && batt <= 100) {
            printf("battery    %d%% (GATT 0x%s/0x%s)\n",
                   batt, MUYU_PEN_GATT_BATTERY_SERVICE, MUYU_PEN_GATT_BATTERY_LEVEL);
        } else {
            printf("battery    unknown\n");
        }
        printf("firmware   %s, scan type %d\n",
               dictText(state, CFSTR("Firmware"), a, sizeof(a)),
               prefInt(CFSTR("PenType"), 0));
        printf("commands   %d acknowledged; last error: %s\n",
               cfNumberOrBool(CFDictionaryGetValue(state, CFSTR("Acknowledged")), 0),
               dictText(state, CFSTR("Error"), a, sizeof(a)));
    } else {
        puts("daemon     has not run for this user");
    }
    if (rawState) {
        CFRelease(rawState);
    }

    const int kernelEnabled = servicePropertyInt(touch, CFSTR("MuyuPenEnabled"));
    const int activeType = servicePropertyInt(touch, CFSTR("MuyuPenType"));
    const int inUse = servicePropertyInt(touch, CFSTR("MuyuPenInUse"));
    const int choice = prefInt(CFSTR("ScanType"), -1);
    printf("kernel     muyu-pen=%d, scan type %d (chosen by %s), in-use=%d\n",
           kernelEnabled < 0 ? 0 : kernelEnabled,
           activeType < 0 ? 0 : activeType,
           choice < 0 ? "auto" : "muyu-pen",
           inUse < 0 ? 0 : inUse);
    printf("gatt       std HID=0x%s Battery=0x%s DevInfo=0x%s; vendor UUIDs: configurable (pending live FDT/module verification)\n",
           MUYU_PEN_GATT_HID_SERVICE, MUYU_PEN_GATT_BATTERY_SERVICE, MUYU_PEN_GATT_DEVICE_INFO);

    char line[1024] = "";
    size_t size = sizeof(line);
    if (sysctlbyname("machdep.muyu_touch_stats", line, &size, NULL, 0) == 0) {
        const char *pen = strstr(line, "pen_en=");
        printf("stats      %s\n", pen ? pen : "not reported");
    } else {
        printf("stats      unavailable\n");
    }
}

static int printRawCapture(void)
{
    if (geteuid() != 0) {
        fprintf(stderr, "muyu-pen: raw captures require root\n");
        return 1;
    }
    char dump[6144] = "";
    size_t dumpSize = sizeof(dump);
    if (sysctlbyname("machdep.muyu_touch_pen_dump", dump, &dumpSize, NULL, 0) ||
        !dumpSize || dumpSize > sizeof(dump) || dump[dumpSize - 1] != 0) {
        fprintf(stderr, "muyu-pen: raw capture unavailable\n");
        return 1;
    }
    printf("spi-cap    %s\n", dump);
    return 0;
}

static int applyChoice(io_service_t touch, int choice)
{
    CFNumberRef prefVal = choice < 0 ? NULL : CFNumberCreate(NULL, kCFNumberIntType, &choice);
    if (choice >= 0 && !prefVal) return 1;
    CFPreferencesSetAppValue(CFSTR("ScanType"), prefVal, MUYU_PEN_APP_ID);
    if (prefVal) {
        CFRelease(prefVal);
    }
    if (!CFPreferencesAppSynchronize(MUYU_PEN_APP_ID)) {
        fprintf(stderr, "muyu-pen: unable to save scan preference\n");
        return 1;
    }

    // The message carries no state. The agent re-reads preferences and
    // validates the currently connected peripheral before any activation.
    const uint32_t notice = notify_post(MUYU_PEN_PREFS_NOTICE);
    if (muyu_pen_cli_deactivate(choice) && touch &&
        !muyu_pen_sync_request(&touch, muyu_pen_read_matches, muyu_pen_set_checked, true, 0, false)) {
        fprintf(stderr, "muyu-pen: touch driver did not confirm deactivation\n");
        return 1;
    }
    if (notice != NOTIFY_STATUS_OK) {
        fprintf(stderr, "muyu-pen: preference saved, agent notification failed (%u)\n", notice);
        return 1;
    }
    if (choice != 0) puts("Preference recorded. The agent must verify the current pen before activation.");
    return 0;
}

int main(int argc, char **argv)
{
    const MuyuPenCliCmd cmd = muyu_pen_parse_cli(argc, (const char *const *)argv);
    if (cmd.verb == MUYU_PEN_CLI_INVALID) {
        fprintf(stderr, "Usage: muyu-pen status [--raw]|on [1-%d]|off\n", MUYU_PEN_SCAN_MAX);
        return 2;
    }

    io_service_t touch = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("MuyuTouchHID"));
    if (!touch && (cmd.verb == MUYU_PEN_CLI_STATUS || cmd.verb == MUYU_PEN_CLI_STATUS_RAW)) {
        fprintf(stderr, "muyu-pen: MuyuTouchHID service unavailable\n");
        return 1;
    }

    int rc = 0;
    if (cmd.verb == MUYU_PEN_CLI_STATUS) {
        printStatus(touch);
    } else if (cmd.verb == MUYU_PEN_CLI_STATUS_RAW) {
        rc = printRawCapture();
    } else {
        rc = applyChoice(touch, cmd.choice);
    }
    if (touch) IOObjectRelease(touch);
    return rc;
}
