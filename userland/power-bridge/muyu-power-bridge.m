// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ported from UniXNU/scripts/power-bridge/unixnu-power-bridge.m (UniXNU@733ec93c4b6e41e9b08eef71c7062a9f4758418f).
// Event-driven power mode bridge for macOS 27 on Xiaomi Pad 7 Pro (muyu / SM8635).
//
// Subscribes to powerd's Low Power Mode and High Power Mode Darwin notifications,
// IOKit power-source transitions, PowerManagement preference updates, and optional
// MuyuCore config.plist updates (zero polling, 0% idle CPU), then pushes the resolved
// mode (0=auto, 1=low, 2=high) into the kernel via sysctlbyname("kern.muyu_power_mode", ...).
//
// Resolution precedence (highest to lowest):
//   1. Explicit CLI --mode-override <0|1|2>
//   2. Live powerd Darwin notifications (com.apple.system.lowpowermode / highpowermode)
//   3. PowerManagement plist fallback (LowPowerMode / HighPowerMode / PowerMode)
//      for the active power source ("AC Power" vs "Battery Power")
//   4. MuyuCore profile coordination (Misc.Boot.Profile from --muyu-config-plist
//      or /chosen/muyucore-applied "profile=<name>"):
//        Battery -> low (1), Performance -> high (2), Balanced -> auto (0)
//   5. Default: auto (0)
//
// Compile with -DMUYU_POWER_BRIDGE_NO_MAIN to unit-test resolver/parser helpers on host.

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/IOMessage.h>
#import <IOKit/ps/IOPSKeys.h>
#import <IOKit/ps/IOPowerSources.h>
#import <SystemConfiguration/SystemConfiguration.h>

#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSThermalNotification.h>
#include <notify.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "ThermalNotifyMap.h"

_Static_assert((int)kOSThermalPressureLevelNominal == MUYU_OSX_THERMAL_PRESSURE_NOMINAL,
               "Nominal OSThermalPressureLevel mismatch");
_Static_assert((int)kOSThermalPressureLevelModerate == MUYU_OSX_THERMAL_PRESSURE_MODERATE,
               "Moderate OSThermalPressureLevel mismatch");
_Static_assert((int)kOSThermalPressureLevelHeavy == MUYU_OSX_THERMAL_PRESSURE_HEAVY,
               "Heavy OSThermalPressureLevel mismatch");
_Static_assert((int)kOSThermalPressureLevelTrapping == MUYU_OSX_THERMAL_PRESSURE_TRAPPING,
               "Trapping OSThermalPressureLevel mismatch");
_Static_assert((int)kOSThermalPressureLevelSleeping == MUYU_OSX_THERMAL_PRESSURE_SLEEPING,
               "Sleeping OSThermalPressureLevel mismatch");

enum {
    MUYU_PM_AUTO = 0,
    MUYU_PM_LOW_POWER = 1,
    MUYU_PM_HIGH_POWER = 2,
};

typedef enum {
    MUYU_POWER_SOURCE_UNKNOWN = 0,
    MUYU_POWER_SOURCE_AC = 1,
    MUYU_POWER_SOURCE_BATTERY = 2,
} muyu_power_source_t;

typedef struct {
    int mode_override;
    int notify_low_valid;
    uint64_t notify_low_state;
    int notify_high_valid;
    uint64_t notify_high_state;
    int plist_low_valid;
    int plist_low_value;
    int plist_high_valid;
    int plist_high_value;
    int muyucore_profile_valid;
    int muyucore_profile_mode;
} muyu_power_inputs_t;

#define MAX_WATCH_PLISTS 3

typedef struct {
    char path[512];
    SCPreferencesRef sc_prefs;
    dispatch_source_t vnode_source;
} plist_watcher_t;

typedef struct {
    const char *low_notify_name;
    const char *high_notify_name;
    const char *sysctl_name;
    const char *thermal_service_class;
    const char *thermal_notify_name;
    const char *custom_plist_path;
    const char *muyu_config_plist_path;
    const char *muyucore_profile_override;
    muyu_power_source_t power_source_override;
    int mode_override;
    bool once;
    bool dry_run;
    bool verbose;
    bool custom_notify_names;

    int low_token;
    int high_token;
    int pm_mode_token;
    int ps_token;
    int ps_attach_token;
    int thermal_token;
    CFRunLoopSourceRef iops_source;
    IONotificationPortRef thermal_port;
    io_iterator_t thermal_match_iter;
    io_service_t thermal_service;
    io_object_t thermal_interest;
    dispatch_source_t sigterm_source;
    dispatch_source_t sigint_source;

    size_t watch_count;
    plist_watcher_t watchers[MAX_WATCH_PLISTS];
    plist_watcher_t muyu_config_watcher;
    bool watch_muyu_config;

    int32_t last_applied_mode;
    uint64_t last_thermal_pressure;
    bool watchers_started;
    bool has_applied;
    bool enoent_logged;
    bool perm_logged;
    bool thermal_notify_err_logged;
} bridge_ctx_t;

static const char kDefaultLowPowerNotify[] = "com.apple.system.lowpowermode";
static const char kDefaultHighPowerNotify[] = "com.apple.system.highpowermode";
static const char kPowerModeNotify[] = "com.apple.system.powermanagement.powermode";
static const char kDefaultSysctlName[] = "kern.muyu_power_mode";
static const char kLegacySCPlistPath[] =
    "/Library/Preferences/SystemConfiguration/com.apple.PowerManagement.plist";
static const char kGlobalPrefsPlistPath[] =
    "/Library/Preferences/com.apple.PowerManagement.plist";

#ifdef MUYU_POWER_BRIDGE_NO_MAIN
#define MUYU_HELPER
#else
#define MUYU_HELPER static
#endif

MUYU_HELPER const char *muyu_power_source_name(muyu_power_source_t source) {
    switch (source) {
        case MUYU_POWER_SOURCE_AC:
            return "ac";
        case MUYU_POWER_SOURCE_BATTERY:
            return "battery";
        default:
            return "unknown";
    }
}

// Map a MuyuCore Misc.Boot.Profile name (English or localized alias matching tools/muyu-config)
// to a kernel power mode integer. Returns true if recognized.
MUYU_HELPER bool muyu_profile_name_to_mode(const char *name, int *mode_out) {
    if (!name || name[0] == '\0' || !mode_out) {
        return false;
    }
    if (strcasecmp(name, "Performance") == 0 || strcmp(name, "\xe6\x80\xa7\xe8\x83\xbd") == 0) {
        *mode_out = MUYU_PM_HIGH_POWER;
        return true;
    }
    if (strcasecmp(name, "Balanced") == 0 || strcmp(name, "\xe5\xb9\xb3\xe8\xa1\xa1") == 0) {
        *mode_out = MUYU_PM_AUTO;
        return true;
    }
    if (strcasecmp(name, "Battery") == 0 || strcmp(name, "\xe7\xbb\xad\xe8\x88\xaa") == 0) {
        *mode_out = MUYU_PM_LOW_POWER;
        return true;
    }
    return false;
}

// Extract "profile=<name>" token from /chosen/muyucore-applied summary string.
// Example: "cfg=plist profile=Balanced ba=+0/~0 ..." -> "Balanced".
MUYU_HELPER bool muyu_parse_applied_profile(const char *applied, char *out, size_t out_cap) {
    if (!applied || !out || out_cap < 2) {
        return false;
    }
    out[0] = '\0';
    const char *p = applied;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            ++p;
        }
        if (strncmp(p, "profile=", 8) == 0) {
            p += 8;
            size_t len = 0;
            while (p[len] != '\0' && p[len] != ' ' && p[len] != '\t' &&
                   p[len] != '\r' && p[len] != '\n') {
                ++len;
            }
            if (len == 0 || len >= out_cap) {
                return false;
            }
            memcpy(out, p, len);
            out[len] = '\0';
            return true;
        }
        while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
            ++p;
        }
    }
    return false;
}

MUYU_HELPER int32_t muyu_resolve_power_mode(const muyu_power_inputs_t *in, const char **reason_out) {
    const char *reason = "auto";
    int32_t mode = MUYU_PM_AUTO;

    if (in->mode_override >= MUYU_PM_AUTO && in->mode_override <= MUYU_PM_HIGH_POWER) {
        mode = (int32_t)in->mode_override;
        reason = "override";
    } else if (in->notify_low_valid && in->notify_low_state != 0) {
        mode = MUYU_PM_LOW_POWER;
        reason = "notify:lowpowermode";
    } else if (in->notify_high_valid && in->notify_high_state != 0) {
        mode = MUYU_PM_HIGH_POWER;
        reason = "notify:highpowermode";
    } else if (in->plist_low_valid && in->plist_low_value != 0) {
        mode = MUYU_PM_LOW_POWER;
        reason = "plist:LowPowerMode";
    } else if (in->plist_high_valid && in->plist_high_value != 0) {
        mode = MUYU_PM_HIGH_POWER;
        reason = "plist:HighPowerMode";
    } else if (in->muyucore_profile_valid) {
        mode = (int32_t)in->muyucore_profile_mode;
        if (mode == MUYU_PM_LOW_POWER) {
            reason = "muyucore:Battery";
        } else if (mode == MUYU_PM_HIGH_POWER) {
            reason = "muyucore:Performance";
        } else {
            reason = "muyucore:Balanced";
        }
    }

    if (reason_out) {
        *reason_out = reason;
    }
    return mode;
}

typedef int (*muyu_sysctl_write_fn)(const char *name, const void *val, size_t len, int *err_out);
typedef uint32_t (*muyu_thermal_post_fn)(int token, const char *name, uint64_t pressure, void *user_ctx);

// Apply resolved power mode with transition deduplication. Never sets has_applied
// when sysctl write fails so subsequent events retry after ENOENT/EPERM/errors.
MUYU_HELPER bool muyu_apply_mode_with_fn(bridge_ctx_t *ctx,
                                         int32_t mode,
                                         const char *source_name,
                                         const char *reason,
                                         const char *trigger,
                                         muyu_sysctl_write_fn write_fn) {
    if (ctx->has_applied && mode == ctx->last_applied_mode) {
        if (ctx->verbose) {
            fprintf(stdout,
                    "muyu-power-bridge: unchanged mode=%d source=%s reason=%s trigger=%s\n",
                    mode, source_name, reason, trigger);
        }
        return true;
    }

    if (ctx->dry_run) {
        ctx->last_applied_mode = mode;
        ctx->has_applied = true;
        fprintf(stdout,
                "muyu-power-bridge: mode=%d source=%s reason=%s trigger=%s sysctl=%s dry_run=1\n",
                mode, source_name, reason, trigger, ctx->sysctl_name);
        return true;
    }

    int saved_errno = 0;
    int rc = write_fn ? write_fn(ctx->sysctl_name, &mode, sizeof(mode), &saved_errno) : -1;
    if (rc == 0) {
        ctx->last_applied_mode = mode;
        ctx->has_applied = true;
        ctx->enoent_logged = false;
        ctx->perm_logged = false;
        fprintf(stdout,
                "muyu-power-bridge: mode=%d source=%s reason=%s trigger=%s sysctl=%s status=ok\n",
                mode, source_name, reason, trigger, ctx->sysctl_name);
        return true;
    }

    if (saved_errno == ENOENT) {
        if (!ctx->enoent_logged || ctx->verbose || ctx->once) {
            ctx->enoent_logged = true;
            fprintf(stderr,
                    "muyu-power-bridge: mode=%d source=%s reason=%s trigger=%s sysctl=%s status=enoent\n",
                    mode, source_name, reason, trigger, ctx->sysctl_name);
        }
    } else if (saved_errno == EPERM || saved_errno == EACCES) {
        if (!ctx->perm_logged || ctx->verbose || ctx->once) {
            ctx->perm_logged = true;
            fprintf(stderr,
                    "muyu-power-bridge: mode=%d source=%s reason=%s trigger=%s sysctl=%s status=eperm\n",
                    mode, source_name, reason, trigger, ctx->sysctl_name);
        }
    } else {
        fprintf(stderr,
                "muyu-power-bridge: mode=%d source=%s reason=%s trigger=%s sysctl=%s status=error errno=%d (%s)\n",
                mode, source_name, reason, trigger, ctx->sysctl_name,
                saved_errno, strerror(saved_errno));
    }
    return false;
}

// Broadcast macOS native thermal pressure level strictly on valid transitions.
// Leaves last_thermal_pressure unchanged on post failure so the next event retries.
MUYU_HELPER bool muyu_apply_thermal_with_fn(bridge_ctx_t *ctx,
                                            int64_t raw_state,
                                            const char *trigger,
                                            muyu_thermal_post_fn post_fn,
                                            void *user_ctx) {
    uint64_t pressure = muyu_thermal_pressure_from_state(raw_state);
    if (pressure == MUYU_THERMAL_PRESSURE_UNKNOWN) {
        ctx->last_thermal_pressure = MUYU_THERMAL_PRESSURE_UNKNOWN;
        return false;
    }
    if (!muyu_thermal_pressure_should_post(ctx->last_thermal_pressure, pressure)) {
        if (ctx->verbose) {
            fprintf(stdout,
                    "muyu-power-bridge: thermal unchanged state=%lld pressure=%llu trigger=%s\n",
                    (long long)raw_state, (unsigned long long)pressure, trigger);
        }
        return true;
    }
    if (ctx->dry_run) {
        ctx->last_thermal_pressure = pressure;
        fprintf(stdout,
                "muyu-power-bridge: thermal-state=%lld pressure=%llu trigger=%s notify=%s dry_run=1\n",
                (long long)raw_state, (unsigned long long)pressure, trigger,
                ctx->thermal_notify_name ? ctx->thermal_notify_name : MUYU_THERMAL_NOTIFY_NAME);
        return true;
    }
    if (ctx->thermal_token == NOTIFY_TOKEN_INVALID || !post_fn) {
        if (!ctx->thermal_notify_err_logged || ctx->verbose || ctx->once) {
            ctx->thermal_notify_err_logged = true;
            fprintf(stderr,
                    "muyu-power-bridge: thermal-state=%lld pressure=%llu trigger=%s notify=%s status=no-token\n",
                    (long long)raw_state, (unsigned long long)pressure, trigger,
                    ctx->thermal_notify_name ? ctx->thermal_notify_name : MUYU_THERMAL_NOTIFY_NAME);
        }
        return false;
    }
    const char *key = ctx->thermal_notify_name ? ctx->thermal_notify_name : MUYU_THERMAL_NOTIFY_NAME;
    uint32_t rc = post_fn(ctx->thermal_token, key, pressure, user_ctx);
    if (rc == NOTIFY_STATUS_OK) {
        ctx->last_thermal_pressure = pressure;
        ctx->thermal_notify_err_logged = false;
        fprintf(stdout,
                "muyu-power-bridge: thermal-state=%lld pressure=%llu trigger=%s notify=%s status=ok\n",
                (long long)raw_state, (unsigned long long)pressure, trigger, key);
        return true;
    }
    if (!ctx->thermal_notify_err_logged || ctx->verbose || ctx->once) {
        ctx->thermal_notify_err_logged = true;
        fprintf(stderr,
                "muyu-power-bridge: thermal-state=%lld pressure=%llu trigger=%s notify=%s status=error rc=%u\n",
                (long long)raw_state, (unsigned long long)pressure, trigger, key, rc);
    }
    return false;
}

#ifndef MUYU_POWER_BRIDGE_NO_MAIN
static muyu_power_source_t detect_power_source_from_iokit_battery(void) {
    muyu_power_source_t result = MUYU_POWER_SOURCE_UNKNOWN;
    CFMutableDictionaryRef matching = IOServiceMatching("AppleSmartBattery");
    if (!matching) {
        return result;
    }
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, matching);
    if (service == IO_OBJECT_NULL) {
        return result;
    }
    CFTypeRef ext = IORegistryEntryCreateCFProperty(
        service, CFSTR("ExternalConnected"), kCFAllocatorDefault, 0);
    if (ext) {
        if (CFGetTypeID(ext) == CFBooleanGetTypeID()) {
            result = CFBooleanGetValue((CFBooleanRef)ext) ? MUYU_POWER_SOURCE_AC
                                                          : MUYU_POWER_SOURCE_BATTERY;
        } else if (CFGetTypeID(ext) == CFNumberGetTypeID()) {
            int val = 0;
            if (CFNumberGetValue((CFNumberRef)ext, kCFNumberIntType, &val)) {
                result = val ? MUYU_POWER_SOURCE_AC : MUYU_POWER_SOURCE_BATTERY;
            }
        }
        CFRelease(ext);
    }
    IOObjectRelease(service);
    return result;
}

static muyu_power_source_t detect_power_source(const bridge_ctx_t *ctx) {
    if (ctx->power_source_override != MUYU_POWER_SOURCE_UNKNOWN) {
        return ctx->power_source_override;
    }
    muyu_power_source_t result = MUYU_POWER_SOURCE_UNKNOWN;
    CFTypeRef blob = IOPSCopyPowerSourcesInfo();
    if (blob) {
        CFStringRef type = IOPSGetProvidingPowerSourceType(blob);
        if (type) {
            if (CFEqual(type, CFSTR(kIOPSACPowerValue))) {
                result = MUYU_POWER_SOURCE_AC;
            } else if (CFEqual(type, CFSTR(kIOPSBatteryPowerValue))) {
                result = MUYU_POWER_SOURCE_BATTERY;
            }
        }
        CFRelease(blob);
    }
    if (result == MUYU_POWER_SOURCE_UNKNOWN) {
        result = detect_power_source_from_iokit_battery();
    }
    return result;
}

static bool copy_platform_uuid(char *out, size_t out_cap) {
    if (!out || out_cap < 2) {
        return false;
    }
    out[0] = '\0';
    CFMutableDictionaryRef matching = IOServiceMatching("IOPlatformExpertDevice");
    if (!matching) {
        return false;
    }
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, matching);
    if (service == IO_OBJECT_NULL) {
        return false;
    }
    bool ok = false;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(
        service, CFSTR("IOPlatformUUID"), kCFAllocatorDefault, 0);
    if (prop && CFGetTypeID(prop) == CFStringGetTypeID()) {
        if (CFStringGetCString((CFStringRef)prop, out, (CFIndex)out_cap, kCFStringEncodingUTF8) &&
            out[0] != '\0' && strchr(out, '/') == NULL && strstr(out, "..") == NULL) {
            ok = true;
        }
    }
    if (prop) {
        CFRelease(prop);
    }
    IOObjectRelease(service);
    return ok;
}

static bool read_muyucore_applied_profile(char *out, size_t out_cap) {
    if (!out || out_cap < 2) {
        return false;
    }
    out[0] = '\0';
    io_registry_entry_t chosen = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/chosen");
    if (chosen == IO_OBJECT_NULL) {
        return false;
    }
    bool ok = false;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(
        chosen, CFSTR("muyucore-applied"), kCFAllocatorDefault, 0);
    if (prop) {
        char buf[512];
        buf[0] = '\0';
        if (CFGetTypeID(prop) == CFStringGetTypeID()) {
            if (CFStringGetCString((CFStringRef)prop, buf, (CFIndex)sizeof(buf), kCFStringEncodingUTF8)) {
                ok = muyu_parse_applied_profile(buf, out, out_cap);
            }
        } else if (CFGetTypeID(prop) == CFDataGetTypeID()) {
            CFIndex len = CFDataGetLength((CFDataRef)prop);
            if (len > 0) {
                if ((size_t)len >= sizeof(buf)) {
                    len = (CFIndex)(sizeof(buf) - 1);
                }
                memcpy(buf, CFDataGetBytePtr((CFDataRef)prop), (size_t)len);
                buf[len] = '\0';
                ok = muyu_parse_applied_profile(buf, out, out_cap);
            }
        }
        CFRelease(prop);
    }
    IOObjectRelease(chosen);
    return ok;
}
#endif

static bool extract_bool_or_int(NSDictionary *dict, NSString *key, int *out_val) {
    id obj = dict[key];
    if ([obj isKindOfClass:[NSNumber class]]) {
        *out_val = ([(NSNumber *)obj integerValue] != 0) ? 1 : 0;
        return true;
    }
    return false;
}

static bool extract_raw_int(NSDictionary *dict, NSString *key, NSInteger *out_val) {
    id obj = dict[key];
    if ([obj isKindOfClass:[NSNumber class]]) {
        *out_val = [(NSNumber *)obj integerValue];
        return true;
    }
    return false;
}

static NSDictionary *find_power_section(NSDictionary *root, NSString *section_key) {
    id direct = root[section_key];
    if ([direct isKindOfClass:[NSDictionary class]]) {
        return (NSDictionary *)direct;
    }
    id custom = root[@"Custom Profile"];
    if ([custom isKindOfClass:[NSDictionary class]]) {
        id nested = ((NSDictionary *)custom)[section_key];
        if ([nested isKindOfClass:[NSDictionary class]]) {
            return (NSDictionary *)nested;
        }
    }
    return nil;
}

MUYU_HELPER void muyu_merge_plist_file(const char *path,
                                     muyu_power_source_t source,
                                     muyu_power_inputs_t *in) {
    if (!path || path[0] == '\0' || source == MUYU_POWER_SOURCE_UNKNOWN) {
        return;
    }
    if (in->plist_low_valid && in->plist_high_valid) {
        return;
    }
    @autoreleasepool {
        NSString *ns_path = [NSString stringWithUTF8String:path];
        if (!ns_path) {
            return;
        }
        NSData *data = [NSData dataWithContentsOfFile:ns_path];
        if (!data || data.length == 0) {
            return;
        }
        id plist = [NSPropertyListSerialization propertyListWithData:data
                                                             options:NSPropertyListImmutable
                                                              format:NULL
                                                               error:NULL];
        if (![plist isKindOfClass:[NSDictionary class]]) {
            return;
        }
        NSString *section_key = (source == MUYU_POWER_SOURCE_AC) ? @"AC Power" : @"Battery Power";
        NSDictionary *section = find_power_section((NSDictionary *)plist, section_key);
        if (!section) {
            return;
        }
        int val = 0;
        if (!in->plist_low_valid) {
            if (extract_bool_or_int(section, @"LowPowerMode", &val) ||
                extract_bool_or_int(section, @"lowpowermode", &val)) {
                in->plist_low_valid = 1;
                in->plist_low_value = val;
            }
        }
        if (!in->plist_high_valid) {
            if (extract_bool_or_int(section, @"HighPowerMode", &val) ||
                extract_bool_or_int(section, @"highpowermode", &val)) {
                in->plist_high_valid = 1;
                in->plist_high_value = val;
            }
        }
        if (!in->plist_low_valid && !in->plist_high_valid) {
            NSInteger pm = 0;
            if (extract_raw_int(section, @"PowerMode", &pm)) {
                in->plist_low_valid = 1;
                in->plist_low_value = (pm == MUYU_PM_LOW_POWER) ? 1 : 0;
                in->plist_high_valid = 1;
                in->plist_high_value = (pm == MUYU_PM_HIGH_POWER) ? 1 : 0;
            }
        }
    }
}

MUYU_HELPER bool muyu_read_config_plist_profile(const char *path, int *mode_out) {
    if (!path || path[0] == '\0' || !mode_out) {
        return false;
    }
    @autoreleasepool {
        NSString *ns_path = [NSString stringWithUTF8String:path];
        if (!ns_path) {
            return false;
        }
        NSData *data = [NSData dataWithContentsOfFile:ns_path];
        if (!data || data.length == 0) {
            return false;
        }
        id plist = [NSPropertyListSerialization propertyListWithData:data
                                                             options:NSPropertyListImmutable
                                                              format:NULL
                                                               error:NULL];
        if (![plist isKindOfClass:[NSDictionary class]]) {
            return false;
        }
        id misc = ((NSDictionary *)plist)[@"Misc"];
        if (![misc isKindOfClass:[NSDictionary class]]) {
            return false;
        }
        id boot = ((NSDictionary *)misc)[@"Boot"];
        if (![boot isKindOfClass:[NSDictionary class]]) {
            return false;
        }
        id profile = ((NSDictionary *)boot)[@"Profile"];
        if (![profile isKindOfClass:[NSString class]]) {
            return false;
        }
        const char *utf8 = [(NSString *)profile UTF8String];
        return muyu_profile_name_to_mode(utf8, mode_out);
    }
}

#ifndef MUYU_POWER_BRIDGE_NO_MAIN
static bool query_notify_state(int token, const char *name, uint64_t *state_out) {
    uint64_t state = 0;
    if (token != NOTIFY_TOKEN_INVALID) {
        if (notify_get_state(token, &state) == NOTIFY_STATUS_OK) {
            *state_out = state;
            return true;
        }
        return false;
    }
    int temp_token = NOTIFY_TOKEN_INVALID;
    if (notify_register_check(name, &temp_token) != NOTIFY_STATUS_OK) {
        return false;
    }
    uint32_t rc = notify_get_state(temp_token, &state);
    notify_cancel(temp_token);
    if (rc != NOTIFY_STATUS_OK) {
        return false;
    }
    *state_out = state;
    return true;
}

static int default_write_sysctl(const char *name, const void *val, size_t len, int *err_out) {
    int rc = sysctlbyname(name, NULL, NULL, (void *)val, len);
    if (rc != 0 && err_out) {
        *err_out = errno;
    }
    return rc;
}

static uint32_t default_post_thermal(int token, const char *name, uint64_t pressure, void *user_ctx) {
    (void)user_ctx;
    uint32_t set_rc = notify_set_state(token, pressure);
    if (set_rc != NOTIFY_STATUS_OK) {
        return set_rc;
    }
    return notify_post(name);
}

static void sync_thermal_from_service(bridge_ctx_t *ctx, io_service_t service, const char *trigger) {
    if (service == IO_OBJECT_NULL) {
        return;
    }
    CFStringRef key_str = CFStringCreateWithCString(
        kCFAllocatorDefault, MUYU_THERMAL_STATE_PROP, kCFStringEncodingUTF8);
    if (!key_str) {
        return;
    }
    CFTypeRef prop = IORegistryEntryCreateCFProperty(service, key_str, kCFAllocatorDefault, 0);
    CFRelease(key_str);
    int64_t state = -1;
    if (prop) {
        if (CFGetTypeID(prop) == CFNumberGetTypeID()) {
            if (!CFNumberGetValue((CFNumberRef)prop, kCFNumberSInt64Type, &state)) {
                state = -1;
            }
        }
        CFRelease(prop);
    }
    (void)muyu_apply_thermal_with_fn(ctx, state, trigger, default_post_thermal, NULL);
}

static void detach_thermal_service(bridge_ctx_t *ctx) {
    if (ctx->thermal_interest != IO_OBJECT_NULL) {
        IOObjectRelease(ctx->thermal_interest);
        ctx->thermal_interest = IO_OBJECT_NULL;
    }
    if (ctx->thermal_service != IO_OBJECT_NULL) {
        IOObjectRelease(ctx->thermal_service);
        ctx->thermal_service = IO_OBJECT_NULL;
    }
}

static void on_thermal_service_interest(void *refcon,
                                        io_service_t service,
                                        uint32_t message_type,
                                        void *message_argument) {
    (void)message_argument;
    bridge_ctx_t *ctx = (bridge_ctx_t *)refcon;
    if (!ctx) {
        return;
    }
    if (message_type == kIOMessageServicePropertyChange) {
        sync_thermal_from_service(ctx, service, "thermal:interest");
    } else if (message_type == kIOMessageServiceIsTerminated) {
        detach_thermal_service(ctx);
        ctx->last_thermal_pressure = MUYU_THERMAL_PRESSURE_UNKNOWN;
    }
}

static void on_thermal_service_matched(void *refcon, io_iterator_t iterator) {
    bridge_ctx_t *ctx = (bridge_ctx_t *)refcon;
    if (!ctx) {
        return;
    }
    io_service_t s = IO_OBJECT_NULL;
    while ((s = IOIteratorNext(iterator)) != IO_OBJECT_NULL) {
        detach_thermal_service(ctx);
        ctx->thermal_service = s;
        if (ctx->thermal_port) {
            kern_return_t kr = IOServiceAddInterestNotification(
                ctx->thermal_port,
                ctx->thermal_service,
                kIOGeneralInterest,
                on_thermal_service_interest,
                ctx,
                &ctx->thermal_interest);
            if (kr != KERN_SUCCESS) {
                fprintf(stderr,
                        "muyu-power-bridge: IOServiceAddInterestNotification(%s) failed: 0x%x\n",
                        ctx->thermal_service_class, kr);
            }
        }
        sync_thermal_from_service(ctx, ctx->thermal_service, "thermal:match");
    }
}

static void start_thermal_watcher(bridge_ctx_t *ctx) {
    if (!ctx->dry_run && ctx->thermal_notify_name && ctx->thermal_notify_name[0] != '\0') {
        uint32_t rc = notify_register_check(ctx->thermal_notify_name, &ctx->thermal_token);
        if (rc != NOTIFY_STATUS_OK || ctx->thermal_token == NOTIFY_TOKEN_INVALID) {
            ctx->thermal_token = NOTIFY_TOKEN_INVALID;
            fprintf(stderr,
                    "muyu-power-bridge: notify_register_check(%s) failed: %u\n",
                    ctx->thermal_notify_name, rc);
        }
    }

    if (!ctx->thermal_service_class || ctx->thermal_service_class[0] == '\0') {
        return;
    }

    ctx->thermal_port = IONotificationPortCreate(kIOMainPortDefault);
    if (!ctx->thermal_port) {
        fprintf(stderr, "muyu-power-bridge: IONotificationPortCreate failed\n");
        return;
    }
    CFRunLoopAddSource(CFRunLoopGetMain(),
                       IONotificationPortGetRunLoopSource(ctx->thermal_port),
                       kCFRunLoopCommonModes);

    CFMutableDictionaryRef matching = IOServiceMatching(ctx->thermal_service_class);
    if (!matching) {
        fprintf(stderr, "muyu-power-bridge: IOServiceMatching(%s) failed\n",
                ctx->thermal_service_class);
        return;
    }
    kern_return_t kr = IOServiceAddMatchingNotification(
        ctx->thermal_port,
        kIOFirstPublishNotification,
        matching,
        on_thermal_service_matched,
        ctx,
        &ctx->thermal_match_iter);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr,
                "muyu-power-bridge: IOServiceAddMatchingNotification(%s) failed: 0x%x\n",
                ctx->thermal_service_class, kr);
        return;
    }
    // Drain immediately: attaches if already present, arms for late arrival (zero polling).
    on_thermal_service_matched(ctx, ctx->thermal_match_iter);
}

static void stop_thermal_watcher(bridge_ctx_t *ctx) {
    detach_thermal_service(ctx);
    if (ctx->thermal_match_iter != IO_OBJECT_NULL) {
        IOObjectRelease(ctx->thermal_match_iter);
        ctx->thermal_match_iter = IO_OBJECT_NULL;
    }
    if (ctx->thermal_port) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(),
                              IONotificationPortGetRunLoopSource(ctx->thermal_port),
                              kCFRunLoopCommonModes);
        IONotificationPortDestroy(ctx->thermal_port);
        ctx->thermal_port = NULL;
    }
    if (ctx->thermal_token != NOTIFY_TOKEN_INVALID) {
        notify_cancel(ctx->thermal_token);
        ctx->thermal_token = NOTIFY_TOKEN_INVALID;
    }
}

static void evaluate_and_apply(bridge_ctx_t *ctx, const char *trigger) {
    @autoreleasepool {
        muyu_power_source_t source = detect_power_source(ctx);
        muyu_power_inputs_t inputs;
        memset(&inputs, 0, sizeof(inputs));
        inputs.mode_override = ctx->mode_override;

        if (inputs.mode_override < 0) {
            uint64_t low_state = 0;
            if (query_notify_state(ctx->low_token, ctx->low_notify_name, &low_state)) {
                inputs.notify_low_valid = 1;
                inputs.notify_low_state = low_state;
            }
            uint64_t high_state = 0;
            if (query_notify_state(ctx->high_token, ctx->high_notify_name, &high_state)) {
                inputs.notify_high_valid = 1;
                inputs.notify_high_state = high_state;
            }
            for (size_t i = 0; i < ctx->watch_count; ++i) {
                muyu_merge_plist_file(ctx->watchers[i].path, source, &inputs);
            }
            int profile_mode = MUYU_PM_AUTO;
            if (ctx->muyucore_profile_override) {
                if (muyu_profile_name_to_mode(ctx->muyucore_profile_override, &profile_mode)) {
                    inputs.muyucore_profile_valid = 1;
                    inputs.muyucore_profile_mode = profile_mode;
                }
            } else if (ctx->muyu_config_plist_path &&
                       muyu_read_config_plist_profile(ctx->muyu_config_plist_path, &profile_mode)) {
                inputs.muyucore_profile_valid = 1;
                inputs.muyucore_profile_mode = profile_mode;
            } else {
                char applied_profile[64];
                if (read_muyucore_applied_profile(applied_profile, sizeof(applied_profile)) &&
                    muyu_profile_name_to_mode(applied_profile, &profile_mode)) {
                    inputs.muyucore_profile_valid = 1;
                    inputs.muyucore_profile_mode = profile_mode;
                }
            }
        }

        const char *reason = "auto";
        int32_t mode = muyu_resolve_power_mode(&inputs, &reason);
        (void)muyu_apply_mode_with_fn(
            ctx, mode, muyu_power_source_name(source), reason, trigger, default_write_sysctl);
    }
}

static void on_iops_callback(void *context) {
    bridge_ctx_t *ctx = (bridge_ctx_t *)context;
    evaluate_and_apply(ctx, "iops");
}

static void arm_vnode_watcher(bridge_ctx_t *ctx, plist_watcher_t *watcher, const char *trigger);

static void on_scprefs_callback(SCPreferencesRef prefs,
                                SCPreferencesNotification flags,
                                void *info) {
    (void)flags;
    if (prefs) {
        SCPreferencesSynchronize(prefs);
    }
    bridge_ctx_t *ctx = (bridge_ctx_t *)info;
    for (size_t i = 0; i < ctx->watch_count; ++i) {
        if (!ctx->watchers[i].vnode_source) {
            arm_vnode_watcher(ctx, &ctx->watchers[i], "plist-vnode");
        }
    }
    if (ctx->watch_muyu_config && !ctx->muyu_config_watcher.vnode_source) {
        arm_vnode_watcher(ctx, &ctx->muyu_config_watcher, "muyu-config-vnode");
    }
    evaluate_and_apply(ctx, "scprefs");
}

static void arm_vnode_watcher(bridge_ctx_t *ctx, plist_watcher_t *watcher, const char *trigger) {
    if (watcher->vnode_source) {
        dispatch_source_cancel(watcher->vnode_source);
        watcher->vnode_source = nil;
    }
    int fd = open(watcher->path, O_EVTONLY);
    if (fd < 0) {
        return;
    }
    dispatch_source_t src = dispatch_source_create(
        DISPATCH_SOURCE_TYPE_VNODE,
        (uintptr_t)fd,
        DISPATCH_VNODE_WRITE | DISPATCH_VNODE_DELETE | DISPATCH_VNODE_RENAME |
            DISPATCH_VNODE_EXTEND,
        dispatch_get_main_queue());
    if (!src) {
        close(fd);
        return;
    }
    dispatch_source_set_cancel_handler(src, ^{
        close(fd);
    });
    __weak dispatch_source_t weak_src = src;
    dispatch_source_set_event_handler(src, ^{
        dispatch_source_t strong_src = weak_src;
        if (!strong_src || watcher->vnode_source != strong_src) {
            return;
        }
        unsigned long flags = dispatch_source_get_data(strong_src);
        if (flags & (DISPATCH_VNODE_DELETE | DISPATCH_VNODE_RENAME)) {
            arm_vnode_watcher(ctx, watcher, trigger);
        }
        evaluate_and_apply(ctx, trigger);
    });
    watcher->vnode_source = src;
    dispatch_resume(src);
}

static void add_watch_path(bridge_ctx_t *ctx, const char *path) {
    if (!path || path[0] == '\0' || ctx->watch_count >= MAX_WATCH_PLISTS) {
        return;
    }
    for (size_t i = 0; i < ctx->watch_count; ++i) {
        if (strcmp(ctx->watchers[i].path, path) == 0) {
            return;
        }
    }
    plist_watcher_t *w = &ctx->watchers[ctx->watch_count++];
    w->sc_prefs = NULL;
    w->vnode_source = nil;
    strlcpy(w->path, path, sizeof(w->path));
}

static void configure_watch_paths(bridge_ctx_t *ctx) {
    if (ctx->muyu_config_plist_path) {
        ctx->watch_muyu_config = true;
        ctx->muyu_config_watcher.sc_prefs = NULL;
        ctx->muyu_config_watcher.vnode_source = nil;
        strlcpy(ctx->muyu_config_watcher.path,
                ctx->muyu_config_plist_path,
                sizeof(ctx->muyu_config_watcher.path));
    }
    if (ctx->custom_plist_path) {
        add_watch_path(ctx, ctx->custom_plist_path);
        return;
    }
    char uuid[128];
    if (copy_platform_uuid(uuid, sizeof(uuid))) {
        char host_plist[512];
        int n = snprintf(host_plist, sizeof(host_plist),
                         "/Library/Preferences/com.apple.PowerManagement.%s.plist", uuid);
        if (n > 0 && (size_t)n < sizeof(host_plist)) {
            add_watch_path(ctx, host_plist);
        }
    }
    add_watch_path(ctx, kLegacySCPlistPath);
    add_watch_path(ctx, kGlobalPrefsPlistPath);
}

static void start_watchers(bridge_ctx_t *ctx) {
    dispatch_queue_t q = dispatch_get_main_queue();

    (void)notify_register_dispatch(ctx->low_notify_name, &ctx->low_token, q, ^(int token) {
        (void)token;
        evaluate_and_apply(ctx, "notify:lowpowermode");
    });
    (void)notify_register_dispatch(ctx->high_notify_name, &ctx->high_token, q, ^(int token) {
        (void)token;
        evaluate_and_apply(ctx, "notify:highpowermode");
    });
    if (!ctx->custom_notify_names) {
        (void)notify_register_dispatch(kPowerModeNotify, &ctx->pm_mode_token, q, ^(int token) {
            (void)token;
            evaluate_and_apply(ctx, "notify:powermode");
        });
    }

    if (ctx->power_source_override == MUYU_POWER_SOURCE_UNKNOWN) {
        (void)notify_register_dispatch(kIOPSNotifyPowerSource, &ctx->ps_token, q, ^(int token) {
            (void)token;
            evaluate_and_apply(ctx, "notify:powersource");
        });
        (void)notify_register_dispatch(kIOPSNotifyAttach, &ctx->ps_attach_token, q, ^(int token) {
            (void)token;
            evaluate_and_apply(ctx, "notify:powersource-attach");
        });
        ctx->iops_source = IOPSNotificationCreateRunLoopSource(on_iops_callback, ctx);
        if (ctx->iops_source) {
            CFRunLoopAddSource(CFRunLoopGetMain(), ctx->iops_source, kCFRunLoopCommonModes);
        }
    }

    for (size_t i = 0; i < ctx->watch_count; ++i) {
        plist_watcher_t *w = &ctx->watchers[i];
        @autoreleasepool {
            CFStringRef cf_path = CFStringCreateWithCString(
                kCFAllocatorDefault, w->path, kCFStringEncodingUTF8);
            if (cf_path) {
                SCPreferencesRef sc = SCPreferencesCreate(
                    kCFAllocatorDefault, CFSTR("org.muyu.power-bridge"), cf_path);
                CFRelease(cf_path);
                if (sc) {
                    SCPreferencesContext sc_ctx;
                    memset(&sc_ctx, 0, sizeof(sc_ctx));
                    sc_ctx.info = ctx;
                    if (SCPreferencesSetCallback(sc, on_scprefs_callback, &sc_ctx) &&
                        SCPreferencesScheduleWithRunLoop(
                            sc, CFRunLoopGetMain(), kCFRunLoopCommonModes)) {
                        w->sc_prefs = sc;
                    } else {
                        CFRelease(sc);
                    }
                }
            }
        }
        arm_vnode_watcher(ctx, w, "plist-vnode");
    }

    if (ctx->watch_muyu_config) {
        arm_vnode_watcher(ctx, &ctx->muyu_config_watcher, "muyu-config-vnode");
    }

    signal(SIGTERM, SIG_IGN);
    signal(SIGINT, SIG_IGN);
    ctx->sigterm_source = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, q);
    if (ctx->sigterm_source) {
        dispatch_source_set_event_handler(ctx->sigterm_source, ^{
            CFRunLoopStop(CFRunLoopGetMain());
        });
        dispatch_resume(ctx->sigterm_source);
    }
    ctx->sigint_source = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0, q);
    if (ctx->sigint_source) {
        dispatch_source_set_event_handler(ctx->sigint_source, ^{
            CFRunLoopStop(CFRunLoopGetMain());
        });
        dispatch_resume(ctx->sigint_source);
    }
    start_thermal_watcher(ctx);
    ctx->watchers_started = true;
}

static void stop_watchers(bridge_ctx_t *ctx) {
    ctx->watchers_started = false;
    stop_thermal_watcher(ctx);
    if (ctx->low_token != NOTIFY_TOKEN_INVALID) {
        notify_cancel(ctx->low_token);
        ctx->low_token = NOTIFY_TOKEN_INVALID;
    }
    if (ctx->high_token != NOTIFY_TOKEN_INVALID) {
        notify_cancel(ctx->high_token);
        ctx->high_token = NOTIFY_TOKEN_INVALID;
    }
    if (ctx->pm_mode_token != NOTIFY_TOKEN_INVALID) {
        notify_cancel(ctx->pm_mode_token);
        ctx->pm_mode_token = NOTIFY_TOKEN_INVALID;
    }
    if (ctx->ps_token != NOTIFY_TOKEN_INVALID) {
        notify_cancel(ctx->ps_token);
        ctx->ps_token = NOTIFY_TOKEN_INVALID;
    }
    if (ctx->ps_attach_token != NOTIFY_TOKEN_INVALID) {
        notify_cancel(ctx->ps_attach_token);
        ctx->ps_attach_token = NOTIFY_TOKEN_INVALID;
    }
    if (ctx->iops_source) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), ctx->iops_source, kCFRunLoopCommonModes);
        CFRelease(ctx->iops_source);
        ctx->iops_source = NULL;
    }
    for (size_t i = 0; i < ctx->watch_count; ++i) {
        plist_watcher_t *w = &ctx->watchers[i];
        if (w->sc_prefs) {
            SCPreferencesUnscheduleFromRunLoop(
                w->sc_prefs, CFRunLoopGetMain(), kCFRunLoopCommonModes);
            SCPreferencesSetCallback(w->sc_prefs, NULL, NULL);
            CFRelease(w->sc_prefs);
            w->sc_prefs = NULL;
        }
        if (w->vnode_source) {
            dispatch_source_cancel(w->vnode_source);
            w->vnode_source = NULL;
        }
    }
    if (ctx->muyu_config_watcher.vnode_source) {
        dispatch_source_cancel(ctx->muyu_config_watcher.vnode_source);
        ctx->muyu_config_watcher.vnode_source = NULL;
    }
    if (ctx->sigterm_source) {
        dispatch_source_cancel(ctx->sigterm_source);
        ctx->sigterm_source = NULL;
    }
    if (ctx->sigint_source) {
        dispatch_source_cancel(ctx->sigint_source);
        ctx->sigint_source = NULL;
    }
}

static void print_usage(FILE *stream) {
    fprintf(stream,
            "Usage: muyu-power-bridge [options]\n"
            "  --once                         Evaluate once and exit\n"
            "  --dry-run                      Resolve mode without writing sysctl\n"
            "  --mode-override <0|1|2>        Force mode (0=auto, 1=low, 2=high)\n"
            "  --plist <path>                 Override PowerManagement plist path\n"
            "  --muyu-config-plist <path>     Read/watch MuyuCore config.plist Misc.Boot.Profile\n"
            "  --muyucore-profile <name>      Override MuyuCore profile (Performance|Balanced|Battery)\n"
            "  --power-source <ac|battery>    Override power source detection\n"
            "  --notify-low-name <name>       Override lowpowermode notify key\n"
            "  --notify-high-name <name>      Override highpowermode notify key\n"
            "  --thermal-service <class>      Override thermal IOKit service class (default MuyuThermal)\n"
            "  --thermal-notify-name <name>   Override thermal pressure notify key\n"
            "  --sysctl-name <name>           Override target sysctl name (default kern.muyu_power_mode)\n"
            "  --verbose, -v                  Log unchanged evaluations as well\n"
            "  --help, -h                     Show this help\n");
}

static bool parse_mode_arg(const char *arg, int *out_mode) {
    if (!arg || arg[0] == '\0') {
        return false;
    }
    char *end = NULL;
    long val = strtol(arg, &end, 10);
    if (!end || *end != '\0' || val < MUYU_PM_AUTO || val > MUYU_PM_HIGH_POWER) {
        return false;
    }
    *out_mode = (int)val;
    return true;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);

    bridge_ctx_t ctx = {0};
    ctx.low_notify_name = kDefaultLowPowerNotify;
    ctx.high_notify_name = kDefaultHighPowerNotify;
    ctx.sysctl_name = kDefaultSysctlName;
    ctx.thermal_service_class = MUYU_THERMAL_SERVICE_CLASS;
    ctx.thermal_notify_name = kOSThermalNotificationPressureLevelName
                                  ? kOSThermalNotificationPressureLevelName
                                  : MUYU_THERMAL_NOTIFY_NAME;
    ctx.mode_override = -1;
    ctx.low_token = NOTIFY_TOKEN_INVALID;
    ctx.high_token = NOTIFY_TOKEN_INVALID;
    ctx.pm_mode_token = NOTIFY_TOKEN_INVALID;
    ctx.ps_token = NOTIFY_TOKEN_INVALID;
    ctx.ps_attach_token = NOTIFY_TOKEN_INVALID;
    ctx.thermal_token = NOTIFY_TOKEN_INVALID;
    ctx.last_thermal_pressure = MUYU_THERMAL_PRESSURE_UNKNOWN;

    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (strcmp(arg, "--once") == 0) {
            ctx.once = true;
        } else if (strcmp(arg, "--dry-run") == 0) {
            ctx.dry_run = true;
        } else if (strcmp(arg, "--verbose") == 0 || strcmp(arg, "-v") == 0) {
            ctx.verbose = true;
        } else if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_usage(stdout);
            return 0;
        } else if (strcmp(arg, "--mode-override") == 0) {
            if (i + 1 >= argc || !parse_mode_arg(argv[++i], &ctx.mode_override)) {
                fprintf(stderr, "muyu-power-bridge: invalid --mode-override (expected 0, 1, or 2)\n");
                return 2;
            }
        } else if (strcmp(arg, "--plist") == 0) {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                fprintf(stderr, "muyu-power-bridge: --plist requires a path\n");
                return 2;
            }
            ctx.custom_plist_path = argv[++i];
        } else if (strcmp(arg, "--muyu-config-plist") == 0) {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                fprintf(stderr, "muyu-power-bridge: --muyu-config-plist requires a path\n");
                return 2;
            }
            ctx.muyu_config_plist_path = argv[++i];
        } else if (strcmp(arg, "--muyucore-profile") == 0) {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                fprintf(stderr, "muyu-power-bridge: --muyucore-profile requires a profile name\n");
                return 2;
            }
            int tmp_mode = 0;
            const char *prof = argv[++i];
            if (!muyu_profile_name_to_mode(prof, &tmp_mode)) {
                fprintf(stderr,
                        "muyu-power-bridge: invalid --muyucore-profile '%s' (expected Performance, Balanced, or Battery)\n",
                        prof);
                return 2;
            }
            ctx.muyucore_profile_override = prof;
        } else if (strcmp(arg, "--power-source") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "muyu-power-bridge: --power-source requires ac or battery\n");
                return 2;
            }
            const char *src = argv[++i];
            if (strcmp(src, "ac") == 0) {
                ctx.power_source_override = MUYU_POWER_SOURCE_AC;
            } else if (strcmp(src, "battery") == 0) {
                ctx.power_source_override = MUYU_POWER_SOURCE_BATTERY;
            } else {
                fprintf(stderr, "muyu-power-bridge: invalid --power-source '%s' (expected ac or battery)\n", src);
                return 2;
            }
        } else if (strcmp(arg, "--notify-low-name") == 0) {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                fprintf(stderr, "muyu-power-bridge: --notify-low-name requires a name\n");
                return 2;
            }
            ctx.low_notify_name = argv[++i];
            ctx.custom_notify_names = true;
        } else if (strcmp(arg, "--notify-high-name") == 0) {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                fprintf(stderr, "muyu-power-bridge: --notify-high-name requires a name\n");
                return 2;
            }
            ctx.high_notify_name = argv[++i];
            ctx.custom_notify_names = true;
        } else if (strcmp(arg, "--thermal-service") == 0) {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                fprintf(stderr, "muyu-power-bridge: --thermal-service requires a class name\n");
                return 2;
            }
            ctx.thermal_service_class = argv[++i];
        } else if (strcmp(arg, "--thermal-notify-name") == 0) {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                fprintf(stderr, "muyu-power-bridge: --thermal-notify-name requires a name\n");
                return 2;
            }
            ctx.thermal_notify_name = argv[++i];
        } else if (strcmp(arg, "--sysctl-name") == 0) {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                fprintf(stderr, "muyu-power-bridge: --sysctl-name requires a name\n");
                return 2;
            }
            ctx.sysctl_name = argv[++i];
        } else {
            fprintf(stderr, "muyu-power-bridge: unknown option '%s'\n", arg);
            print_usage(stderr);
            return 2;
        }
    }

    configure_watch_paths(&ctx);

    if (ctx.once) {
        evaluate_and_apply(&ctx, "startup");
        if (!ctx.dry_run && ctx.thermal_notify_name && ctx.thermal_notify_name[0] != '\0') {
            uint32_t rc = notify_register_check(ctx.thermal_notify_name, &ctx.thermal_token);
            if (rc != NOTIFY_STATUS_OK) {
                ctx.thermal_token = NOTIFY_TOKEN_INVALID;
            }
        }
        CFMutableDictionaryRef matching = IOServiceMatching(ctx.thermal_service_class);
        if (matching) {
            io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, matching);
            if (svc != IO_OBJECT_NULL) {
                sync_thermal_from_service(&ctx, svc, "startup");
                IOObjectRelease(svc);
            }
        }
        if (ctx.thermal_token != NOTIFY_TOKEN_INVALID) {
            notify_cancel(ctx.thermal_token);
            ctx.thermal_token = NOTIFY_TOKEN_INVALID;
        }
        return 0;
    }

    start_watchers(&ctx);
    evaluate_and_apply(&ctx, "startup");
    CFRunLoopRun();
    stop_watchers(&ctx);
    return 0;
}
#endif
