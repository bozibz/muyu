/* SPDX-License-Identifier: MIT
 * Adapted from Snapdragon-Hackintosh/tools/macos/x1e-battery-set.c
 * (commit c0d3d9870e02ab16f64d8cd9a497426002b2ec89).
 *
 * Charge-limit CLI for Xiaomi Pad 7 Pro (muyu, SM8635 battmgr).
 *
 * Default backend targets MuyuPower::setProperties("muyu-charge-limit")
 * (requires boot-arg muyu-power=2; limit 100 maps to wire value 0 = unlimited).
 * Optional --legacy-ship-limit / --backend legacy targets AppleSmartBattery's
 * ShipChargeLimitData property for upstream compatibility diagnostics.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "BatteryLimitCore.h"

static void usage(const char *prog) {
    fprintf(stderr,
            "usage: %s [options] <0|50..100>\n"
            "       %s --default-80 [--dry-run] [--backend muyu|legacy]\n"
            "       %s --status\n"
            "\n"
            "options:\n"
            "  --default-80          set the recommended 80%% charge limit\n"
            "  --backend muyu|legacy target MuyuPower/muyu-charge-limit (default)\n"
            "                        or AppleSmartBattery/ShipChargeLimitData\n"
            "  --legacy-ship-limit   shorthand for --backend legacy\n"
            "  --status              read current battery limit status (read-only)\n"
            "  --dry-run             validate and print request without calling IOKit\n"
            "  -h, --help            show this help message\n",
            prog, prog, prog);
}

static void printIntProperty(io_service_t service, CFStringRef key, const char *label) {
    CFTypeRef v = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    if (!v) return;
    if (CFGetTypeID(v) == CFBooleanGetTypeID()) {
        printf("%s=%d\n", label, CFBooleanGetValue((CFBooleanRef)v) ? 1 : 0);
    } else if (CFGetTypeID(v) == CFNumberGetTypeID()) {
        long long n = 0;
        if (CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &n)) {
            printf("%s=%lld\n", label, n);
        }
    }
    CFRelease(v);
}

static int showStatus(void) {
    io_service_t service = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"));
    if (!service) {
        fprintf(stderr, "AppleSmartBattery not found\n");
        return 1;
    }
    printIntProperty(service, CFSTR("CurrentCapacity"), "current_capacity_pct");
    printIntProperty(service, CFSTR("ExternalConnected"), "external_connected");
    printIntProperty(service, CFSTR("IsCharging"), "is_charging");
    printIntProperty(service, CFSTR("MuyuPowerActiveMode"), "muyu_power_active_mode");
    printIntProperty(service, CFSTR("MuyuChargeLimit"), "muyu_charge_limit_pct");
    printIntProperty(service, CFSTR("MuyuChargeHold"), "muyu_charge_hold");
    printIntProperty(service, CFSTR("MuyuChargeCapMa"), "muyu_charge_cap_ma");
    printIntProperty(service, CFSTR("MuyuInputSuspend"), "muyu_input_suspend");
    IOObjectRelease(service);
    return 0;
}

int main(int argc, char **argv) {
    MuyuBatteryRequest req;
    if (!muyu_battery_parse_args(argc, argv, &req)) {
        fprintf(stderr, "error: %s\n", req.error);
        usage(argv[0]);
        return 2;
    }
    if (req.cmd == MUYU_CMD_HELP) {
        usage(argv[0]);
        return 0;
    }
    if (req.cmd == MUYU_CMD_STATUS) {
        if (req.dryRun) {
            printf("dry-run: read AppleSmartBattery status properties\n");
            return 0;
        }
        return showStatus();
    }

    if (req.dryRun) {
        printf("dry-run: service=%s property=%s requested=%u wire=%u\n",
               req.serviceName, req.propertyName, req.requestedLimit, req.wireValue);
        return 0;
    }

    CFStringRef propKey = CFStringCreateWithCString(
        kCFAllocatorDefault, req.propertyName, kCFStringEncodingUTF8);
    CFMutableDictionaryRef properties = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFNumberRef number = CFNumberCreate(
        kCFAllocatorDefault, kCFNumberSInt32Type, &req.wireValue);
    if (!propKey || !properties || !number) {
        if (number) CFRelease(number);
        if (properties) CFRelease(properties);
        if (propKey) CFRelease(propKey);
        return 1;
    }
    CFDictionarySetValue(properties, propKey, number);

    io_service_t service = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching(req.serviceName));
    if (!service) {
        fprintf(stderr, "%s not found\n", req.serviceName);
        CFRelease(number);
        CFRelease(properties);
        CFRelease(propKey);
        return 1;
    }

    kern_return_t result = IORegistryEntrySetCFProperties(service, properties);
    printf("service=%s %s=%u requested=%u result=0x%08x\n",
           req.serviceName, req.propertyName, req.wireValue, req.requestedLimit, result);
    if (result == kIOReturnNotPermitted && req.backend == MUYU_BACKEND_MUYU_POWER) {
        fprintf(stderr, "note: runtime charging limits require boot-arg muyu-power=2\n");
    }

    IOObjectRelease(service);
    CFRelease(number);
    CFRelease(properties);
    CFRelease(propKey);
    return result == KERN_SUCCESS ? 0 : 1;
}
