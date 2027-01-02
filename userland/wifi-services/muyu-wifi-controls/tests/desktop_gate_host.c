// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang; adapted for muyu (SM8635).
#include "../DesktopGate.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    assert(!muyu_wifi_desktop_ready(NULL, 501, 1, 1, 1));

    struct muyu_wifi_desktop_gate g = {0};
    // Cold boot, no console, absent SC publication, or raw OFF never arms.
    for (int i = 0; i < 30; ++i)
        assert(!muyu_wifi_desktop_ready(&g, 0, 0, 1, 1));
    for (int i = 0; i < 30; ++i)
        assert(!muyu_wifi_desktop_ready(&g, 501, 1, 0, 1));
    for (int i = 0; i < 30; ++i)
        assert(!muyu_wifi_desktop_ready(&g, 501, 1, 1, 0));

    // Two stable samples are not yet enough; UID switch resets stability.
    assert(!muyu_wifi_desktop_ready(&g, 501, 1, 1, 1));
    assert(!muyu_wifi_desktop_ready(&g, 501, 1, 1, 1));
    assert(!muyu_wifi_desktop_ready(&g, 502, 1, 1, 1));
    assert(!muyu_wifi_desktop_ready(&g, 502, 1, 1, 1));
    assert(muyu_wifi_desktop_ready(&g, 502, 1, 1, 1));
    assert(muyu_wifi_desktop_ready(&g, 502, 1, 1, 1)); // remains ready once stable

    // Logout breaks readiness and requires 3 fresh consecutive samples.
    assert(!muyu_wifi_desktop_ready(&g, 502, 0, 1, 1));
    assert(!muyu_wifi_desktop_ready(&g, 502, 1, 1, 1));
    assert(!muyu_wifi_desktop_ready(&g, 502, 1, 1, 1));
    assert(muyu_wifi_desktop_ready(&g, 502, 1, 1, 1));

    // Transient SC drop or raw power blip resets stability.
    assert(!muyu_wifi_desktop_ready(&g, 502, 1, 0, 1));
    assert(!muyu_wifi_desktop_ready(&g, 502, 1, 1, 1));
    assert(!muyu_wifi_desktop_ready(&g, 502, 1, 1, 0));
    assert(!muyu_wifi_desktop_ready(&g, 502, 1, 1, 1));
    assert(!muyu_wifi_desktop_ready(&g, 502, 1, 1, 1));
    assert(muyu_wifi_desktop_ready(&g, 502, 1, 1, 1));

    puts("muyu desktop gate: cold boot, publication, raw OFF, UID switch, logout, blip and handoff passed");
    return 0;
}
