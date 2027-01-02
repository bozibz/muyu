// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>

static inline CFStringRef muyuCopyWifiBSDName(void)
{
    io_service_t service = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching("PianoWifi80211"));
    if (!service)
        return NULL;
    CFTypeRef name = IORegistryEntrySearchCFProperty(
        service, kIOServicePlane, CFSTR("BSD Name"),
        kCFAllocatorDefault, kIORegistryIterateRecursively);
    IOObjectRelease(service);
    if (name && CFGetTypeID(name) != CFStringGetTypeID()) {
        CFRelease(name);
        return NULL;
    }
    return (CFStringRef)name;
}
