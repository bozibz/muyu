// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include "PenSession.h"

static inline bool muyu_pen_property(void *context, bool active_key, int requested, bool write)
{
    io_service_t service = *(const io_service_t *)context;
    CFStringRef key = active_key ? CFSTR("MuyuPenInUse") : CFSTR("MuyuPenType");
    CFTypeRef value = active_key ? (CFTypeRef)(requested ? kCFBooleanTrue : kCFBooleanFalse)
                                 : (CFTypeRef)CFNumberCreate(NULL, kCFNumberIntType, &requested);
    if (!value) return false;
    kern_return_t code = write ? IORegistryEntrySetCFProperty(service, key, value) : KERN_SUCCESS;
    CFTypeRef result = code == KERN_SUCCESS ? IORegistryEntryCreateCFProperty(service, key, NULL, 0) : NULL;
    bool ok = result && CFEqual(value, result);
    if (result) CFRelease(result);
    if (!active_key) CFRelease(value);
    return ok;
}

static inline bool muyu_pen_set_checked(void *context, bool active_key, int requested)
{
    return muyu_pen_property(context, active_key, requested, true);
}

static inline bool muyu_pen_read_matches(void *context, bool active_key, int requested)
{
    return muyu_pen_property(context, active_key, requested, false);
}
