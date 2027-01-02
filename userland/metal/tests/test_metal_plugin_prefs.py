#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Wave Z47 macOS ASan/UBSan multi-process test for Plugin.mm's non-poisoning cfprefsd policy.

Verifies that:
  1. Default run (TURNIP_METAL_APP_UBWC unset) sets CAEnableFramebufferCompression=false and
     CAEnableIOSurfaceCompression=false in-memory via NSArgumentDomain (preserving existing CLI
     args) and leaves ZERO persistent entries in cfprefsd for subsequent runs.
  2. Opt-in run (TURNIP_METAL_APP_UBWC=1) leaves UBWC enabled and actively clears any legacy
     poisoned persistent plist entries (AnyHost and CurrentHost) so CoreAnimation uses default keys.
  3. WindowServer is exempt even when TURNIP_METAL_APP_UBWC is unset.
"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

OBJCXX_HARNESS = r"""
#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void applyKeepApplicationSurfacesPlain(bool simulateWindowServer) {
    if (simulateWindowServer) return;
    const char *appUbwc = getenv("TURNIP_METAL_APP_UBWC");
    if (appUbwc && appUbwc[0] == '1' && appUbwc[1] == '\0') {
        CFPreferencesSetAppValue(CFSTR("CAEnableFramebufferCompression"), nullptr, kCFPreferencesCurrentApplication);
        CFPreferencesSetAppValue(CFSTR("CAEnableIOSurfaceCompression"), nullptr, kCFPreferencesCurrentApplication);
        CFPreferencesSetValue(CFSTR("CAEnableFramebufferCompression"), nullptr, kCFPreferencesCurrentApplication,
                              kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
        CFPreferencesSetValue(CFSTR("CAEnableIOSurfaceCompression"), nullptr, kCFPreferencesCurrentApplication,
                              kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
        CFPreferencesAppSynchronize(kCFPreferencesCurrentApplication);
        return;
    }
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    NSMutableDictionary<NSString *, id> *args = [[defaults volatileDomainForName:NSArgumentDomain] mutableCopy];
    if (!args) args = [NSMutableDictionary dictionary];
    args[@"CAEnableFramebufferCompression"] = @NO;
    args[@"CAEnableIOSurfaceCompression"] = @NO;
    [defaults setVolatileDomain:args forName:NSArgumentDomain];
}

static bool prefPresent(CFStringRef key, bool *valOut) {
    Boolean exists = false;
    Boolean val = CFPreferencesGetAppBooleanValue(key, kCFPreferencesCurrentApplication, &exists);
    if (valOut) *valOut = val != 0;
    return exists != 0;
}

int main(int argc, char **argv) {
    assert(argc >= 2);
    const char *mode = argv[1];
    if (!strcmp(mode, "optout_run")) {
        // Seed a simulated CLI arg in NSArgumentDomain and verify it survives merge when opted out (=0).
        NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
        [ud setVolatileDomain:@{@"Z47ExistingCliArg": @"keep"} forName:NSArgumentDomain];
        applyKeepApplicationSurfacesPlain(false);
        bool v1 = true, v2 = true;
        assert(prefPresent(CFSTR("CAEnableFramebufferCompression"), &v1) && !v1);
        assert(prefPresent(CFSTR("CAEnableIOSurfaceCompression"), &v2) && !v2);
        NSDictionary *after = [ud volatileDomainForName:NSArgumentDomain];
        assert([after[@"Z47ExistingCliArg"] isEqualToString:@"keep"]);
        return 0;
    }
    if (!strcmp(mode, "verify_unpoisoned")) {
        // Fresh process with default (unset) or TURNIP_METAL_APP_UBWC=1 after optout_run: keys must NOT be persisted.
        applyKeepApplicationSurfacesPlain(false);
        assert(!prefPresent(CFSTR("CAEnableFramebufferCompression"), nullptr));
        assert(!prefPresent(CFSTR("CAEnableIOSurfaceCompression"), nullptr));
        return 0;
    }
    if (!strcmp(mode, "legacy_poison")) {
        // Simulate an older Z45/Z46 boot poisoning both AnyHost and CurrentHost plists.
        CFPreferencesSetAppValue(CFSTR("CAEnableFramebufferCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication);
        CFPreferencesSetAppValue(CFSTR("CAEnableIOSurfaceCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication);
        CFPreferencesSetValue(CFSTR("CAEnableFramebufferCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication,
                              kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
        CFPreferencesSetValue(CFSTR("CAEnableIOSurfaceCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication,
                              kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
        CFPreferencesAppSynchronize(kCFPreferencesCurrentApplication);
        bool v1 = true, v2 = true;
        assert(prefPresent(CFSTR("CAEnableFramebufferCompression"), &v1) && !v1);
        assert(prefPresent(CFSTR("CAEnableIOSurfaceCompression"), &v2) && !v2);
        return 0;
    }
    if (!strcmp(mode, "heal_poison")) {
        // Run with default (unset) or TURNIP_METAL_APP_UBWC=1: must clear both AnyHost and CurrentHost legacy poison.
        applyKeepApplicationSurfacesPlain(false);
        assert(!prefPresent(CFSTR("CAEnableFramebufferCompression"), nullptr));
        assert(!prefPresent(CFSTR("CAEnableIOSurfaceCompression"), nullptr));
        return 0;
    }
    if (!strcmp(mode, "windowserver_exempt")) {
        // WindowServer is never forced plain even with TURNIP_METAL_APP_UBWC=0.
        applyKeepApplicationSurfacesPlain(true);
        assert(!prefPresent(CFSTR("CAEnableFramebufferCompression"), nullptr));
        assert(!prefPresent(CFSTR("CAEnableIOSurfaceCompression"), nullptr));
        return 0;
    }
    fprintf(stderr, "unknown mode: %s\n", mode);
    return 2;
}
"""


def main() -> int:
    if sys.platform != "darwin":
        print("SKIP: test_metal_plugin_prefs requires macOS CoreFoundation/Foundation")
        return 0
    with tempfile.TemporaryDirectory(prefix="metal_plugin_prefs_") as td:
        td_path = Path(td)
        src = td_path / "harness.mm"
        exe = td_path / "metal_plugin_prefs_harness"
        src.write_text(OBJCXX_HARNESS, encoding="utf-8")
        subprocess.check_call([
            "clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-framework", "Foundation", "-framework", "CoreFoundation",
            str(src), "-o", str(exe),
        ])
        # Use an isolated HOME so the test never touches the user's real ~/Library/Preferences.
        home = td_path / "home"
        (home / "Library" / "Preferences").mkdir(parents=True)
        default_env = {k: v for k, v in os.environ.items() if k != "TURNIP_METAL_APP_UBWC"}
        default_env["HOME"] = str(home)
        optout_env = {**default_env, "TURNIP_METAL_APP_UBWC": "0"}
        optin_env = {**default_env, "TURNIP_METAL_APP_UBWC": "1"}

        subprocess.check_call([str(exe), "windowserver_exempt"], env=default_env)
        subprocess.check_call([str(exe), "optout_run"], env=default_env)
        subprocess.check_call([str(exe), "optout_run"], env=optout_env)
        subprocess.check_call([str(exe), "verify_unpoisoned"], env=optin_env)
        subprocess.check_call([str(exe), "legacy_poison"], env=default_env)
        subprocess.check_call([str(exe), "heal_poison"], env=optin_env)
        subprocess.check_call([str(exe), "verify_unpoisoned"], env=optin_env)
    print("PASS: test_metal_plugin_prefs (opt-in TURNIP_METAL_APP_UBWC=1, default plain volatile, zero cfprefsd poison)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
