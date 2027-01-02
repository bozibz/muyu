// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// One serialized FastRPC client per UserPD. Only change the cached state
// after HAP accepts the request so module close can retry a failed release.
extern int HAP_power_set(void *, void *);
static u32 power_client;
static int powered;
static int matrix_power(int enable) {
    if (powered == enable)
        return 0;
    u32 request[30] __attribute__((aligned(8))) = {13, 0, enable};
    if (HAP_power_set(&power_client, request))
        return -14;
    powered = enable;
    return 0;
}
