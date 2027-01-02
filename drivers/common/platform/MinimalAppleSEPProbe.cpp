/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MinimalAppleSEPProbe.cpp — Deferred boot probe for MinimalAppleSEP on SM8635 (muyu).
 * Adapted from TongHuaQWQ/MinimalAppleSEP (2662e83, BSD-2-Clause-Patent).
 *
 * Gated behind boot-arg `sep`:
 *   0 (default) : disabled, zero IORegistry footprint (classes not registered)
 *   1           : register isolated node "MinimalAppleSEP" (bring-up)
 *   2           : audit-only mode (records MinimalSEPAudit, Fail-Closed)
 *   3           : active local keybag/vault + OpenDirectory PBKDF2-SHA512 +
 *                 AppleKeyStore/MinimalAppleACM bridge (Fail-Closed on wrong secret)
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

#include "MinimalAppleSEP.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" void minimal_applesep_static_init(void) __asm__("__GLOBAL__sub_I_MinimalAppleSEP.cpp");
extern "C" void minimal_applesep_start(unsigned mode);

extern "C" {
volatile int32_t minimal_applesep_stats[8] = {0};
}

extern "C" void minimal_applesep_probe(void) {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("sep", &mode, sizeof(mode)) || mode == 0) {
        return;
    }
    int32_t expected = 0;
    if (!__atomic_compare_exchange_n(&minimal_applesep_stats[0], &expected, -1, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }

    minimal_applesep_stats[1] = static_cast<int32_t>(mode);

    if (const OSSymbol *sym = OSSymbol::withCString("MinimalAppleSEP")) {
        const bool exists = OSMetaClass::getMetaClassWithName(sym) != nullptr;
        sym->release();
        if (exists) {
            minimal_applesep_stats[0] = -17;
            IOLog("MinimalSEP: MinimalAppleSEP class already registered; skipping\n");
            return;
        }
    }

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        minimal_applesep_stats[0] = -10;
        IOLog("MinimalSEP: preModLoad failed\n");
        return;
    }
    minimal_applesep_static_init();
    const OSReturn status = OSMetaClass::postModLoad(handle);
    if (status != kOSReturnSuccess) {
        minimal_applesep_stats[0] = -11;
        IOLog("MinimalSEP: postModLoad failed (%d)\n", static_cast<int>(status));
        return;
    }

    minimal_applesep_start(mode);
}
