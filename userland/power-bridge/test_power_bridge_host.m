// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for userland/power-bridge/muyu-power-bridge.m (compiled with -DMUYU_POWER_BRIDGE_NO_MAIN).

#import <Foundation/Foundation.h>

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MUYU_POWER_BRIDGE_NO_MAIN 1
#include "muyu-power-bridge.m"

static void test_resolver_precedence(void) {
    const char *reason = NULL;
    muyu_power_inputs_t in;

    // Default -> auto
    memset(&in, 0, sizeof(in));
    in.mode_override = -1;
    assert(muyu_resolve_power_mode(&in, &reason) == MUYU_PM_AUTO);
    assert(strcmp(reason, "auto") == 0);

    // MuyuCore profile fallback when neither notify nor PowerManagement plist sets a mode
    memset(&in, 0, sizeof(in));
    in.mode_override = -1;
    in.muyucore_profile_valid = 1;
    in.muyucore_profile_mode = MUYU_PM_LOW_POWER;
    assert(muyu_resolve_power_mode(&in, &reason) == MUYU_PM_LOW_POWER);
    assert(strcmp(reason, "muyucore:Battery") == 0);

    in.muyucore_profile_mode = MUYU_PM_HIGH_POWER;
    assert(muyu_resolve_power_mode(&in, &reason) == MUYU_PM_HIGH_POWER);
    assert(strcmp(reason, "muyucore:Performance") == 0);

    in.muyucore_profile_mode = MUYU_PM_AUTO;
    assert(muyu_resolve_power_mode(&in, &reason) == MUYU_PM_AUTO);
    assert(strcmp(reason, "muyucore:Balanced") == 0);

    // PowerManagement plist overrides MuyuCore profile
    in.plist_low_valid = 1;
    in.plist_low_value = 1;
    in.muyucore_profile_mode = MUYU_PM_HIGH_POWER;
    assert(muyu_resolve_power_mode(&in, &reason) == MUYU_PM_LOW_POWER);
    assert(strcmp(reason, "plist:LowPowerMode") == 0);

    // Live powerd notify overrides plist and MuyuCore profile
    in.notify_high_valid = 1;
    in.notify_high_state = 1;
    assert(muyu_resolve_power_mode(&in, &reason) == MUYU_PM_HIGH_POWER);
    assert(strcmp(reason, "notify:highpowermode") == 0);

    // notify:lowpowermode takes priority over notify:highpowermode
    in.notify_low_valid = 1;
    in.notify_low_state = 1;
    assert(muyu_resolve_power_mode(&in, &reason) == MUYU_PM_LOW_POWER);
    assert(strcmp(reason, "notify:lowpowermode") == 0);

    // Explicit CLI override wins over everything
    in.mode_override = MUYU_PM_AUTO;
    assert(muyu_resolve_power_mode(&in, &reason) == MUYU_PM_AUTO);
    assert(strcmp(reason, "override") == 0);
}

static void test_profile_parsing(void) {
    int mode = -1;
    assert(muyu_profile_name_to_mode("Performance", &mode) && mode == MUYU_PM_HIGH_POWER);
    assert(muyu_profile_name_to_mode("performance", &mode) && mode == MUYU_PM_HIGH_POWER);
    assert(muyu_profile_name_to_mode("性能", &mode) && mode == MUYU_PM_HIGH_POWER);
    assert(muyu_profile_name_to_mode("Balanced", &mode) && mode == MUYU_PM_AUTO);
    assert(muyu_profile_name_to_mode("平衡", &mode) && mode == MUYU_PM_AUTO);
    assert(muyu_profile_name_to_mode("Battery", &mode) && mode == MUYU_PM_LOW_POWER);
    assert(muyu_profile_name_to_mode("续航", &mode) && mode == MUYU_PM_LOW_POWER);
    assert(!muyu_profile_name_to_mode("Turbo", &mode));
    assert(!muyu_profile_name_to_mode("", &mode));
    assert(!muyu_profile_name_to_mode(NULL, &mode));

    char buf[64];
    assert(muyu_parse_applied_profile(
        "cfg=plist profile=Balanced ba=+0/~0 nv=+0/-0", buf, sizeof(buf)));
    assert(strcmp(buf, "Balanced") == 0);
    assert(muyu_parse_applied_profile("profile=Battery", buf, sizeof(buf)));
    assert(strcmp(buf, "Battery") == 0);
    assert(muyu_parse_applied_profile("  profile=Performance\n", buf, sizeof(buf)));
    assert(strcmp(buf, "Performance") == 0);
    assert(!muyu_parse_applied_profile("cfg=fallback ba=+0/~0", buf, sizeof(buf)));
    assert(!muyu_parse_applied_profile("profile=", buf, sizeof(buf)));
    assert(!muyu_parse_applied_profile("profile=VeryLongName", buf, 5));
}

static void test_plist_readers(void) {
    @autoreleasepool {
        char pm_path[] = "/tmp/muyu-pm-test-XXXXXX";
        int fd = mkstemp(pm_path);
        assert(fd >= 0);
        close(fd);
        NSDictionary *pm = @{
            @"AC Power": @{@"HighPowerMode": @1},
            @"Battery Power": @{@"LowPowerMode": @1},
        };
        NSData *pmData = [NSPropertyListSerialization dataWithPropertyList:pm
                                                                    format:NSPropertyListXMLFormat_v1_0
                                                                   options:0
                                                                     error:NULL];
        assert(pmData && [pmData writeToFile:[NSString stringWithUTF8String:pm_path] atomically:YES]);

        muyu_power_inputs_t ac_in;
        memset(&ac_in, 0, sizeof(ac_in));
        ac_in.mode_override = -1;
        muyu_merge_plist_file(pm_path, MUYU_POWER_SOURCE_AC, &ac_in);
        assert(ac_in.plist_high_valid == 1 && ac_in.plist_high_value == 1);
        assert(muyu_resolve_power_mode(&ac_in, NULL) == MUYU_PM_HIGH_POWER);

        muyu_power_inputs_t bat_in;
        memset(&bat_in, 0, sizeof(bat_in));
        bat_in.mode_override = -1;
        muyu_merge_plist_file(pm_path, MUYU_POWER_SOURCE_BATTERY, &bat_in);
        assert(bat_in.plist_low_valid == 1 && bat_in.plist_low_value == 1);
        assert(muyu_resolve_power_mode(&bat_in, NULL) == MUYU_PM_LOW_POWER);

        unlink(pm_path);

        char cfg_path[] = "/tmp/muyu-cfg-test-XXXXXX";
        fd = mkstemp(cfg_path);
        assert(fd >= 0);
        close(fd);
        NSDictionary *cfg = @{
            @"Misc": @{
                @"Boot": @{
                    @"Profile": @"Battery",
                },
            },
        };
        NSData *cfgData = [NSPropertyListSerialization dataWithPropertyList:cfg
                                                                     format:NSPropertyListXMLFormat_v1_0
                                                                    options:0
                                                                      error:NULL];
        assert(cfgData && [cfgData writeToFile:[NSString stringWithUTF8String:cfg_path] atomically:YES]);

        int mode = -1;
        assert(muyu_read_config_plist_profile(cfg_path, &mode));
        assert(mode == MUYU_PM_LOW_POWER);
        assert(!muyu_read_config_plist_profile("/nonexistent/muyu-config.plist", &mode));
        unlink(cfg_path);
    }
}

static int g_fake_sysctl_calls = 0;
static int g_fake_sysctl_rc = 0;
static int g_fake_sysctl_errno = 0;
static int32_t g_fake_sysctl_last_mode = -1;

static int fake_write_sysctl(const char *name, const void *val, size_t len, int *err_out) {
    (void)name;
    assert(val != NULL && len == sizeof(int32_t));
    ++g_fake_sysctl_calls;
    g_fake_sysctl_last_mode = *(const int32_t *)val;
    if (g_fake_sysctl_rc != 0 && err_out) {
        *err_out = g_fake_sysctl_errno;
    }
    return g_fake_sysctl_rc;
}

static int g_fake_thermal_calls = 0;
static uint32_t g_fake_thermal_rc = NOTIFY_STATUS_OK;
static uint64_t g_fake_thermal_last_pressure = MUYU_THERMAL_PRESSURE_UNKNOWN;
static char g_fake_thermal_last_name[128];

static uint32_t fake_post_thermal(int token, const char *name, uint64_t pressure, void *user_ctx) {
    (void)user_ctx;
    assert(token != NOTIFY_TOKEN_INVALID);
    ++g_fake_thermal_calls;
    g_fake_thermal_last_pressure = pressure;
    strlcpy(g_fake_thermal_last_name, name, sizeof(g_fake_thermal_last_name));
    return g_fake_thermal_rc;
}

static void test_thermal_pressure_mapping_and_dedup(void) {
    assert(muyu_thermal_pressure_from_state(-5) == MUYU_THERMAL_PRESSURE_UNKNOWN);
    assert(muyu_thermal_pressure_from_state(-1) == MUYU_THERMAL_PRESSURE_UNKNOWN);
    assert(muyu_thermal_pressure_from_state(0) == MUYU_OSX_THERMAL_PRESSURE_NOMINAL);
    assert(muyu_thermal_pressure_from_state(1) == MUYU_OSX_THERMAL_PRESSURE_MODERATE);
    assert(muyu_thermal_pressure_from_state(2) == MUYU_OSX_THERMAL_PRESSURE_TRAPPING);
    assert(muyu_thermal_pressure_from_state(3) == MUYU_OSX_THERMAL_PRESSURE_SLEEPING);
    assert(muyu_thermal_pressure_from_state(9) == MUYU_OSX_THERMAL_PRESSURE_SLEEPING);

    assert(!muyu_thermal_pressure_should_post(MUYU_THERMAL_PRESSURE_UNKNOWN, MUYU_THERMAL_PRESSURE_UNKNOWN));
    assert(!muyu_thermal_pressure_should_post(MUYU_OSX_THERMAL_PRESSURE_NOMINAL, MUYU_THERMAL_PRESSURE_UNKNOWN));
    assert(muyu_thermal_pressure_should_post(MUYU_THERMAL_PRESSURE_UNKNOWN, MUYU_OSX_THERMAL_PRESSURE_NOMINAL));
    assert(!muyu_thermal_pressure_should_post(MUYU_OSX_THERMAL_PRESSURE_NOMINAL, MUYU_OSX_THERMAL_PRESSURE_NOMINAL));
    assert(muyu_thermal_pressure_should_post(MUYU_OSX_THERMAL_PRESSURE_MODERATE, MUYU_OSX_THERMAL_PRESSURE_TRAPPING));
    assert(muyu_thermal_pressure_should_post(MUYU_OSX_THERMAL_PRESSURE_TRAPPING, MUYU_OSX_THERMAL_PRESSURE_SLEEPING));
    assert(muyu_thermal_pressure_should_post(MUYU_OSX_THERMAL_PRESSURE_SLEEPING, MUYU_OSX_THERMAL_PRESSURE_NOMINAL));

    bridge_ctx_t ctx = {0};
    ctx.thermal_notify_name = MUYU_THERMAL_NOTIFY_NAME;
    ctx.thermal_token = 42;
    ctx.last_thermal_pressure = MUYU_THERMAL_PRESSURE_UNKNOWN;

    g_fake_thermal_calls = 0;
    g_fake_thermal_rc = NOTIFY_STATUS_OK;
    g_fake_thermal_last_pressure = MUYU_THERMAL_PRESSURE_UNKNOWN;
    g_fake_thermal_last_name[0] = '\0';

    // Initial unknown state does not post.
    assert(!muyu_apply_thermal_with_fn(&ctx, -1, "test", fake_post_thermal, NULL));
    assert(g_fake_thermal_calls == 0);

    // 0 -> Nominal posts once; repeat is deduplicated.
    assert(muyu_apply_thermal_with_fn(&ctx, 0, "test", fake_post_thermal, NULL));
    assert(g_fake_thermal_calls == 1);
    assert(g_fake_thermal_last_pressure == MUYU_OSX_THERMAL_PRESSURE_NOMINAL);
    assert(strcmp(g_fake_thermal_last_name, MUYU_THERMAL_NOTIFY_NAME) == 0);
    assert(muyu_apply_thermal_with_fn(&ctx, 0, "test", fake_post_thermal, NULL));
    assert(g_fake_thermal_calls == 1);

    // Failure during transition leaves last_thermal_pressure at Nominal so next event retries.
    g_fake_thermal_rc = NOTIFY_STATUS_FAILED;
    assert(!muyu_apply_thermal_with_fn(&ctx, 2, "test", fake_post_thermal, NULL));
    assert(g_fake_thermal_calls == 2);
    assert(ctx.last_thermal_pressure == MUYU_OSX_THERMAL_PRESSURE_NOMINAL);

    g_fake_thermal_rc = NOTIFY_STATUS_OK;
    assert(muyu_apply_thermal_with_fn(&ctx, 2, "test", fake_post_thermal, NULL));
    assert(g_fake_thermal_calls == 3);
    assert(g_fake_thermal_last_pressure == MUYU_OSX_THERMAL_PRESSURE_TRAPPING);
    assert(ctx.last_thermal_pressure == MUYU_OSX_THERMAL_PRESSURE_TRAPPING);

    // Escalate to Sleeping (3 -> 4), repeat suppressed.
    assert(muyu_apply_thermal_with_fn(&ctx, 3, "test", fake_post_thermal, NULL));
    assert(g_fake_thermal_calls == 4);
    assert(g_fake_thermal_last_pressure == MUYU_OSX_THERMAL_PRESSURE_SLEEPING);
    assert(muyu_apply_thermal_with_fn(&ctx, 3, "test", fake_post_thermal, NULL));
    assert(g_fake_thermal_calls == 4);

    // Missing/terminated resets last_thermal_pressure without posting; re-publish at Sleeping posts again.
    assert(!muyu_apply_thermal_with_fn(&ctx, -1, "test", fake_post_thermal, NULL));
    assert(g_fake_thermal_calls == 4);
    assert(ctx.last_thermal_pressure == MUYU_THERMAL_PRESSURE_UNKNOWN);
    assert(muyu_apply_thermal_with_fn(&ctx, 3, "test", fake_post_thermal, NULL));
    assert(g_fake_thermal_calls == 5);
    assert(g_fake_thermal_last_pressure == MUYU_OSX_THERMAL_PRESSURE_SLEEPING);
}

static void test_retry_after_enoent(void) {
    bridge_ctx_t ctx = {0};
    ctx.sysctl_name = "kern.muyu_power_mode";

    g_fake_sysctl_calls = 0;
    g_fake_sysctl_last_mode = -1;

    // ENOENT must NOT set has_applied = true.
    g_fake_sysctl_rc = -1;
    g_fake_sysctl_errno = ENOENT;
    assert(!muyu_apply_mode_with_fn(&ctx, MUYU_PM_LOW_POWER, "battery", "notify:lowpowermode", "test", fake_write_sysctl));
    assert(!ctx.has_applied);
    assert(ctx.enoent_logged);
    assert(g_fake_sysctl_calls == 1);

    // Second event with the SAME mode retries instead of being deduplicated.
    g_fake_sysctl_rc = 0;
    g_fake_sysctl_errno = 0;
    assert(muyu_apply_mode_with_fn(&ctx, MUYU_PM_LOW_POWER, "battery", "notify:lowpowermode", "test", fake_write_sysctl));
    assert(ctx.has_applied);
    assert(ctx.last_applied_mode == MUYU_PM_LOW_POWER);
    assert(!ctx.enoent_logged);
    assert(g_fake_sysctl_calls == 2);
    assert(g_fake_sysctl_last_mode == MUYU_PM_LOW_POWER);

    // Third event with the SAME mode is now deduplicated.
    assert(muyu_apply_mode_with_fn(&ctx, MUYU_PM_LOW_POWER, "battery", "notify:lowpowermode", "test", fake_write_sysctl));
    assert(g_fake_sysctl_calls == 2);

    // Transition to HIGH_POWER failing with EPERM keeps last_applied_mode at LOW_POWER so retry runs.
    g_fake_sysctl_rc = -1;
    g_fake_sysctl_errno = EPERM;
    assert(!muyu_apply_mode_with_fn(&ctx, MUYU_PM_HIGH_POWER, "ac", "notify:highpowermode", "test", fake_write_sysctl));
    assert(ctx.has_applied);
    assert(ctx.last_applied_mode == MUYU_PM_LOW_POWER);
    assert(ctx.perm_logged);
    assert(g_fake_sysctl_calls == 3);

    g_fake_sysctl_rc = 0;
    g_fake_sysctl_errno = 0;
    assert(muyu_apply_mode_with_fn(&ctx, MUYU_PM_HIGH_POWER, "ac", "notify:highpowermode", "test", fake_write_sysctl));
    assert(ctx.last_applied_mode == MUYU_PM_HIGH_POWER);
    assert(!ctx.perm_logged);
    assert(g_fake_sysctl_calls == 4);
    assert(g_fake_sysctl_last_mode == MUYU_PM_HIGH_POWER);
}

int main(void) {
    test_resolver_precedence();
    test_profile_parsing();
    test_plist_readers();
    test_thermal_pressure_mapping_and_dedup();
    test_retry_after_enoent();
    printf("muyu-power-bridge host unit tests: ALL PASSED\n");
    return 0;
}
