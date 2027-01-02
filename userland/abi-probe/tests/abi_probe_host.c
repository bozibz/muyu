// SPDX-License-Identifier: BSD-2-Clause-Patent
// ASan/UBSan host unit tests for userland/abi-probe/AbiProbeCore.h.
#include "../AbiProbeCore.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    assert(muyu_abi_slot_in_bounds(0u, 272u));
    assert(muyu_abi_slot_in_bounds(271u, 272u));
    assert(!muyu_abi_slot_in_bounds(272u, 272u));
    assert(!muyu_abi_slot_in_bounds(0u, 0u));

    const MuyuAbiVtableSpec agx = { "AGXAccelerator", "IOAccelerator", 272u, 256u };
    assert(muyu_abi_vtable_budget_ok(&agx, 256u));
    assert(muyu_abi_vtable_budget_ok(&agx, 272u));
    assert(!muyu_abi_vtable_budget_ok(&agx, 255u));
    assert(!muyu_abi_vtable_budget_ok(&agx, 273u));
    assert(!muyu_abi_vtable_budget_ok(NULL, 272u));

    const MuyuAbiVtableSpec badSpec = { "AGXAccelerator", "IOAccelerator", 100u, 200u };
    assert(!muyu_abi_vtable_budget_ok(&badSpec, 150u));

    const char *chain[] = {
        "PianoWifi80211",
        "PianoWifiEthernet",
        "IOEthernetController",
        "IONetworkController",
        "IOService",
        "IORegistryEntry",
        "OSObject",
    };
    assert(muyu_abi_chain_inherits(chain, 7, "IOEthernetController"));
    assert(muyu_abi_chain_inherits(chain, 7, "IOService"));
    assert(!muyu_abi_chain_inherits(chain, 7, "IOAccelerator"));
    assert(!muyu_abi_chain_inherits(NULL, 7, "IOService"));
    assert(!muyu_abi_chain_inherits(chain, 0, "IOService"));
    assert(!muyu_abi_chain_inherits(chain, 7, ""));

    assert(!muyu_abi_chain_inherits(chain, 7, "PianoWifi80211"));
    assert(!muyu_abi_chain_inherits(chain, 1, "IOService"));
    assert(muyu_abi_result(0, 0) == 3);
    assert(muyu_abi_result(1, 1) == 1);
    assert(muyu_abi_result(6, 0) == 0);
    puts("muyu-abi-probe host tests: vtable budget and IOKit class-chain checks PASSED");
    return 0;
}
