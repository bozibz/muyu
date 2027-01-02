/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MinimalAppleACMProbe.cpp — Deferred boot probe for MinimalAppleACM on SM8635 (muyu).
 * Adapted from TongHuaQWQ/MinimalAppleACM (4869843, BSD-2-Clause-Patent).
 *
 * Gated behind boot-arg `acm`:
 *   0 (default) : disabled, zero IORegistry footprint (classes not registered)
 *   1           : register with isolated node name "MinimalAppleACM" (local test)
 *   2           : publish as "AppleCredentialManager" in audit-only mode
 *   3           : publish as "AppleCredentialManager" with verified minimal
 *                 protocol support (HKDF-SHA256 + AES-256-GCM dataType=7 v2 unwrap)
 *
 * Safety guard: refuses deferred registration cleanly (stats[0] = -14) if stock
 * com.apple.driver.AppleCredentialManager already registered the
 * "AppleCredentialManager" OSMetaClass in the kernel collection.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

#include "MinimalAppleACM.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" void minimal_appleacm_static_init(void) __asm__("__GLOBAL__sub_I_MinimalAppleACM.cpp");
extern "C" void minimal_appleacm_start(unsigned mode);

extern "C" {
volatile int32_t minimal_appleacm_stats[8] = {0};
}

extern "C" void minimal_appleacm_probe(void) {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("acm", &mode, sizeof(mode)) || mode == 0) {
        return;
    }
    int32_t expected = 0;
    if (!__atomic_compare_exchange_n(&minimal_appleacm_stats[0], &expected, -1, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }

    minimal_appleacm_stats[1] = static_cast<int32_t>(mode);

    /* Never panic on duplicate OSMetaClass if stock AppleCredentialManager is kept in KC. */
    if (const OSSymbol *sym = OSSymbol::withCString("AppleCredentialManager")) {
        const bool exists = OSMetaClass::getMetaClassWithName(sym) != nullptr;
        sym->release();
        if (exists) {
            minimal_appleacm_stats[0] = -14;
            IOLog("MinimalACM: AppleCredentialManager class already present in KC; skipping (remove stock kext to enable acm=%u)\n",
                  mode);
            return;
        }
    }

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        minimal_appleacm_stats[0] = -10;
        IOLog("MinimalACM: preModLoad failed\n");
        return;
    }
    minimal_appleacm_static_init();
    const OSReturn status = OSMetaClass::postModLoad(handle);
    if (status != kOSReturnSuccess) {
        minimal_appleacm_stats[0] = -11;
        IOLog("MinimalACM: postModLoad failed (%d)\n", static_cast<int>(status));
        return;
    }

    minimal_appleacm_start(mode);
}
