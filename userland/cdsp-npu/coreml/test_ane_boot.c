// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "MuyuAneBoot.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
    assert(!muyu_ane_boot_enabled(NULL));
    assert(!muyu_ane_boot_enabled(""));
    assert(!muyu_ane_boot_enabled("muyu-cdsp=0 muyu-ane-discovery=1"));
    assert(!muyu_ane_boot_enabled("muyu-cdsp=1"));
    assert(!muyu_ane_boot_enabled("muyu-cdsp=1 other-muyu-ane-discovery=1"));
    assert(!muyu_ane_boot_enabled("muyu-cdsp=1 muyu-ane-discovery=10"));
    assert(!muyu_ane_boot_enabled("muyu-cdsp=1 muyu-ane-discovery=1 muyu-cdsp=0"));
    assert(muyu_ane_boot_enabled(" -v\tmuyu-ane-discovery=1   muyu-cdsp=1 \n"));
    muyu_cdsp_caps_t c = {.status = {.boot_state = MuyuCdspBootReady}, .board_configured = true,
                          .vpu_gate_passed = true, .glink_up = true, .hmx_present = true,
                          .unsigned_pd_supported = true, .shell_found = true};
    assert(muyu_ane_boot_ready(&c));
    bool *fields[] = {&c.board_configured, &c.vpu_gate_passed, &c.glink_up, &c.hmx_present,
                      &c.unsigned_pd_supported, &c.shell_found};
    for (unsigned i = 0; i < sizeof(fields) / sizeof(*fields); ++i) {
        *fields[i] = false;
        assert(!muyu_ane_boot_ready(&c));
        *fields[i] = true;
    }
    c.status.boot_state = 0;
    assert(!muyu_ane_boot_ready(&c));
    puts("[PASS] ANE startup opt-in and readiness");
}
