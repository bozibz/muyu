// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "muyu_cdsprpc.h"
#include <string.h>

// Require explicit opt-in on this boot. Conflicting duplicate keys fail closed.
static inline bool muyu_ane_boot_enabled(const char *args) {
    unsigned enabled = 0;
    const char *keys[] = {"muyu-cdsp=", "muyu-ane-discovery="};
    while (args && *args) {
        args += strspn(args, " \t\n");
        size_t n = strcspn(args, " \t\n");
        for (unsigned i = 0; i < 2; ++i) {
            size_t len = strlen(keys[i]);
            if (n >= len && !memcmp(args, keys[i], len)) {
                if (n != len + 1 || args[len] != '1')
                    return false;
                enabled |= 1u << i;
            }
        }
        args += n;
    }
    return enabled == 3;
}

static inline bool muyu_ane_boot_ready(const muyu_cdsp_caps_t *caps) {
    return caps->status.boot_state == MuyuCdspBootReady && caps->board_configured &&
           caps->vpu_gate_passed && caps->glink_up && caps->hmx_present &&
           caps->unsigned_pd_supported && caps->shell_found;
}
