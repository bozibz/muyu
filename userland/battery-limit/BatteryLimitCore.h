/* SPDX-License-Identifier: MIT
 * Adapted from Snapdragon-Hackintosh/tools/macos/x1e-battery-set.c
 * (commit c0d3d9870e02ab16f64d8cd9a497426002b2ec89).
 *
 * Pure C11 CLI parser and safety-bounds validator for muyu-battery-limit.
 */
#pragma once

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MUYU_BATTERY_LIMIT_MIN 50u
#define MUYU_BATTERY_LIMIT_MAX 100u
#define MUYU_BATTERY_LIMIT_DEFAULT 80u

enum MuyuBatteryBackend {
    MUYU_BACKEND_MUYU_POWER = 0,     /* MuyuPower::setProperties("muyu-charge-limit") */
    MUYU_BACKEND_LEGACY_SHIP = 1,    /* AppleSmartBattery::setProperties("ShipChargeLimitData") */
};

enum MuyuBatteryCommand {
    MUYU_CMD_SET = 0,
    MUYU_CMD_STATUS = 1,
    MUYU_CMD_HELP = 2,
};

typedef struct {
    enum MuyuBatteryCommand cmd;
    enum MuyuBatteryBackend backend;
    bool dryRun;
    uint32_t requestedLimit;   /* 0 (disable) or 50..100 */
    uint32_t wireValue;        /* Value sent over IORegistrySetCFProperties */
    const char *serviceName;
    const char *propertyName;
    char error[160];
} MuyuBatteryRequest;

static inline bool muyu_battery_limit_valid(uint32_t pct) {
    return pct == 0u || (pct >= MUYU_BATTERY_LIMIT_MIN && pct <= MUYU_BATTERY_LIMIT_MAX);
}

static inline const char *muyu_battery_service(enum MuyuBatteryBackend backend) {
    return backend == MUYU_BACKEND_LEGACY_SHIP ? "AppleSmartBattery" : "MuyuPower";
}

static inline const char *muyu_battery_property(enum MuyuBatteryBackend backend) {
    return backend == MUYU_BACKEND_LEGACY_SHIP ? "ShipChargeLimitData" : "muyu-charge-limit";
}

static inline uint32_t muyu_battery_wire_value(enum MuyuBatteryBackend backend, uint32_t requested) {
    /* On muyu, MuyuPower enforces kMaxChargeLimitPct = 99 and treats 0 as disabled (charge to 100%). */
    if (backend == MUYU_BACKEND_MUYU_POWER && requested == 100u) {
        return 0u;
    }
    return requested;
}

static inline bool muyu_battery_parse_limit(const char *text, uint32_t *out, char *err, size_t errCap) {
    if (!text || !*text) {
        if (err && errCap) snprintf(err, errCap, "empty charge limit");
        return false;
    }
    /* Reject leading whitespace, '+' or '-' signs, and non-decimal prefixes like 0x. */
    for (const char *p = text; *p; ++p) {
        if (*p < '0' || *p > '9') {
            if (err && errCap) snprintf(err, errCap, "invalid limit '%s': must be decimal 0 or 50..100", text);
            return false;
        }
    }
    errno = 0;
    char *end = NULL;
    unsigned long parsed = strtoul(text, &end, 10);
    if (errno || !end || *end || parsed > UINT32_MAX) {
        if (err && errCap) snprintf(err, errCap, "limit out of range: '%s'", text);
        return false;
    }
    uint32_t pct = (uint32_t)parsed;
    if (!muyu_battery_limit_valid(pct)) {
        if (err && errCap) {
            snprintf(err, errCap, "unsafe limit %u: allowed values are 0 (disable) or %u..%u",
                     pct, MUYU_BATTERY_LIMIT_MIN, MUYU_BATTERY_LIMIT_MAX);
        }
        return false;
    }
    *out = pct;
    return true;
}

static inline bool muyu_battery_parse_args(int argc, char **argv, MuyuBatteryRequest *req) {
    memset(req, 0, sizeof(*req));
    req->cmd = MUYU_CMD_SET;
    req->backend = MUYU_BACKEND_MUYU_POWER;

    const char *limitArg = NULL;
    bool useDefault80 = false;

    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            req->cmd = MUYU_CMD_HELP;
            return true;
        } else if (strcmp(a, "--status") == 0) {
            req->cmd = MUYU_CMD_STATUS;
        } else if (strcmp(a, "--dry-run") == 0) {
            req->dryRun = true;
        } else if (strcmp(a, "--default-80") == 0) {
            useDefault80 = true;
        } else if (strcmp(a, "--legacy-ship-limit") == 0) {
            req->backend = MUYU_BACKEND_LEGACY_SHIP;
        } else if (strcmp(a, "--backend") == 0) {
            if (i + 1 >= argc) {
                snprintf(req->error, sizeof(req->error), "missing value for --backend (muyu|legacy)");
                return false;
            }
            const char *b = argv[++i];
            if (strcmp(b, "muyu") == 0) {
                req->backend = MUYU_BACKEND_MUYU_POWER;
            } else if (strcmp(b, "legacy") == 0) {
                req->backend = MUYU_BACKEND_LEGACY_SHIP;
            } else {
                snprintf(req->error, sizeof(req->error), "unknown backend '%s' (expected muyu|legacy)", b);
                return false;
            }
        } else if (a[0] == '-' && a[1] != '\0' && !(a[1] >= '0' && a[1] <= '9')) {
            snprintf(req->error, sizeof(req->error), "unknown option '%s'", a);
            return false;
        } else {
            if (limitArg != NULL) {
                snprintf(req->error, sizeof(req->error), "unexpected extra argument '%s'", a);
                return false;
            }
            limitArg = a;
        }
    }

    req->serviceName = muyu_battery_service(req->backend);
    req->propertyName = muyu_battery_property(req->backend);

    if (req->cmd == MUYU_CMD_STATUS) {
        if (limitArg != NULL || useDefault80) {
            snprintf(req->error, sizeof(req->error), "--status cannot be combined with a limit value");
            return false;
        }
        return true;
    }

    if (useDefault80 && limitArg != NULL) {
        snprintf(req->error, sizeof(req->error), "cannot specify both --default-80 and a limit value");
        return false;
    }
    if (useDefault80) {
        req->requestedLimit = MUYU_BATTERY_LIMIT_DEFAULT;
    } else if (limitArg != NULL) {
        if (!muyu_battery_parse_limit(limitArg, &req->requestedLimit, req->error, sizeof(req->error))) {
            return false;
        }
    } else {
        snprintf(req->error, sizeof(req->error), "missing charge limit (0 or 50..100, --default-80, or --status)");
        return false;
    }

    req->wireValue = muyu_battery_wire_value(req->backend, req->requestedLimit);
    return true;
}

#ifdef __cplusplus
}
#endif
