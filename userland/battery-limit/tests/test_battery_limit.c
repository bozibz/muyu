/* SPDX-License-Identifier: MIT
 * Host unit tests for muyu-battery-limit CLI parsing and safety bounds [50..100].
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../BatteryLimitCore.h"

static bool parse(MuyuBatteryRequest *req, int argc, const char **argv) {
    return muyu_battery_parse_args(argc, (char **)argv, req);
}

static void testValidLimits(void) {
    MuyuBatteryRequest r;

    const char *a0[] = {"muyu-battery-limit", "0"};
    assert(parse(&r, 2, a0));
    assert(r.cmd == MUYU_CMD_SET && r.backend == MUYU_BACKEND_MUYU_POWER);
    assert(r.requestedLimit == 0u && r.wireValue == 0u);
    assert(strcmp(r.serviceName, "MuyuPower") == 0);
    assert(strcmp(r.propertyName, "muyu-charge-limit") == 0);

    const char *a50[] = {"muyu-battery-limit", "50"};
    assert(parse(&r, 2, a50));
    assert(r.requestedLimit == 50u && r.wireValue == 50u);

    const char *a80[] = {"muyu-battery-limit", "80"};
    assert(parse(&r, 2, a80));
    assert(r.requestedLimit == 80u && r.wireValue == 80u);

    const char *a99[] = {"muyu-battery-limit", "99"};
    assert(parse(&r, 2, a99));
    assert(r.requestedLimit == 99u && r.wireValue == 99u);

    /* On muyu backend, 100 maps to wire value 0 (unlimited) because MuyuPower caps at 99. */
    const char *a100[] = {"muyu-battery-limit", "100"};
    assert(parse(&r, 2, a100));
    assert(r.requestedLimit == 100u && r.wireValue == 0u);

    /* On legacy ShipChargeLimitData backend, 100 passes through literally. */
    const char *leg100[] = {"muyu-battery-limit", "--legacy-ship-limit", "100"};
    assert(parse(&r, 3, leg100));
    assert(r.backend == MUYU_BACKEND_LEGACY_SHIP);
    assert(strcmp(r.serviceName, "AppleSmartBattery") == 0);
    assert(strcmp(r.propertyName, "ShipChargeLimitData") == 0);
    assert(r.requestedLimit == 100u && r.wireValue == 100u);

    const char *def80[] = {"muyu-battery-limit", "--default-80", "--dry-run"};
    assert(parse(&r, 3, def80));
    assert(r.dryRun && r.requestedLimit == 80u && r.wireValue == 80u);

    const char *legFlag[] = {"muyu-battery-limit", "--backend", "legacy", "80"};
    assert(parse(&r, 4, legFlag));
    assert(r.backend == MUYU_BACKEND_LEGACY_SHIP && r.wireValue == 80u);

    const char *status[] = {"muyu-battery-limit", "--status"};
    assert(parse(&r, 2, status));
    assert(r.cmd == MUYU_CMD_STATUS);

    const char *help[] = {"muyu-battery-limit", "--help"};
    assert(parse(&r, 2, help));
    assert(r.cmd == MUYU_CMD_HELP);
}

static void testRejectedBoundsAndArgs(void) {
    MuyuBatteryRequest r;
    const char *bad_values[] = {
        "",
        "1",
        "20",
        "49",
        "101",
        "255",
        "-1",
        "-80",
        "+80",
        "0x50",
        "80x",
        " 80",
        "abc",
        "99999999999999999999999999",
    };
    for (size_t i = 0; i < sizeof(bad_values) / sizeof(bad_values[0]); ++i) {
        const char *argv[] = {"muyu-battery-limit", bad_values[i]};
        assert(!parse(&r, 2, argv));
        assert(r.error[0] != '\0');
    }

    const char *noArgs[] = {"muyu-battery-limit"};
    assert(!parse(&r, 1, noArgs));

    const char *extra[] = {"muyu-battery-limit", "80", "90"};
    assert(!parse(&r, 3, extra));

    const char *statusAndVal[] = {"muyu-battery-limit", "--status", "80"};
    assert(!parse(&r, 3, statusAndVal));

    const char *defAndVal[] = {"muyu-battery-limit", "--default-80", "75"};
    assert(!parse(&r, 3, defAndVal));

    const char *badBackend[] = {"muyu-battery-limit", "--backend", "invalid", "80"};
    assert(!parse(&r, 4, badBackend));

    const char *missingBackend[] = {"muyu-battery-limit", "--backend"};
    assert(!parse(&r, 2, missingBackend));

    const char *unknownOpt[] = {"muyu-battery-limit", "--bogus", "80"};
    assert(!parse(&r, 3, unknownOpt));
}

int main(void) {
    testValidLimits();
    testRejectedBoundsAndArgs();
    puts("muyu-battery-limit tests PASS");
    return 0;
}
