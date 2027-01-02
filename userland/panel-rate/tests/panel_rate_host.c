// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan unit tests for PanelRatePolicy.h (muyu-panel-rate).
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>

#include "PanelRatePolicy.h"

int main(void)
{
    MuyuPanelRatePolicy p;
    double target = 0.0;

    // 1. Fresh boot on unseen 144 Hz topology: set permanently to 120 Hz once.
    muyu_panel_rate_init(&p, MUYU_PANEL_RATE_DEFAULT_HZ, MUYU_PANEL_RATE_PEN_HZ);
    assert(muyu_panel_rate_step(&p, true, 144.0, false, false, false, &target) == MUYU_PANEL_RATE_SET_PERMANENT);
    assert(muyu_panel_rate_matches(target, 120.0));
    muyu_panel_rate_on_permanent_applied(&p, true);
    assert(p.permanent_sets == 1u && !p.held_for_pen);

    // 2. Once topology is seen, user switches to 144 Hz in System Settings: policy respects & remembers 144 Hz.
    assert(muyu_panel_rate_step(&p, true, 144.0, true, false, false, &target) == MUYU_PANEL_RATE_NONE);
    assert(muyu_panel_rate_matches(p.preferred_hz, 144.0));

    // 3. Pen is picked up while at 144 Hz -> temporary hold at 120 Hz.
    assert(muyu_panel_rate_step(&p, true, 144.0, true, true, false, &target) == MUYU_PANEL_RATE_SET_TEMP);
    assert(muyu_panel_rate_matches(target, 120.0));
    muyu_panel_rate_on_temp_applied(&p, true);
    assert(p.held_for_pen && p.temp_holds == 1u);

    // 4. Subsequent reconfig settled at 120 Hz while pen still in hand: stays held, does NOT overwrite preferred_hz.
    assert(muyu_panel_rate_step(&p, true, 120.0, true, true, false, &target) == MUYU_PANEL_RATE_NONE);
    assert(p.held_for_pen && muyu_panel_rate_matches(p.preferred_hz, 144.0));

    // 5. Pen released -> restore user's previous permanent configuration (144 Hz).
    assert(muyu_panel_rate_step(&p, true, 120.0, true, false, false, &target) == MUYU_PANEL_RATE_RESTORE);
    assert(!p.held_for_pen && p.restores == 1u);
    // Settled back at 144 Hz -> no further change.
    assert(muyu_panel_rate_step(&p, true, 144.0, true, false, false, &target) == MUYU_PANEL_RATE_NONE);

    // 6. Pen picked up when user is ALREADY at 120 Hz: no temporary switch, no spurious restore on release.
    assert(muyu_panel_rate_step(&p, true, 120.0, true, true, false, &target) == MUYU_PANEL_RATE_NONE);
    assert(!p.held_for_pen);
    assert(muyu_panel_rate_step(&p, true, 120.0, true, false, false, &target) == MUYU_PANEL_RATE_NONE);
    assert(p.restores == 1u && muyu_panel_rate_matches(p.preferred_hz, 120.0));

    // 7. Failed temp set does NOT arm held_for_pen, avoiding spurious restore.
    assert(muyu_panel_rate_step(&p, true, 144.0, true, true, false, &target) == MUYU_PANEL_RATE_SET_TEMP);
    muyu_panel_rate_on_temp_applied(&p, false);
    assert(!p.held_for_pen);
    assert(muyu_panel_rate_step(&p, true, 144.0, true, false, false, &target) == MUYU_PANEL_RATE_NONE);
    assert(p.restores == 1u);

    // 8. Overlapping policy hold + pen-in-use: restore only after BOTH are released.
    assert(muyu_panel_rate_step(&p, true, 144.0, true, true, true, &target) == MUYU_PANEL_RATE_SET_TEMP);
    muyu_panel_rate_on_temp_applied(&p, true);
    assert(muyu_panel_rate_step(&p, true, 120.0, true, false, true, &target) == MUYU_PANEL_RATE_NONE);
    assert(p.held_for_pen);
    assert(muyu_panel_rate_step(&p, true, 120.0, true, false, false, &target) == MUYU_PANEL_RATE_RESTORE);
    assert(!p.held_for_pen && p.restores == 2u);

    // 9. New external display topology carries user's remembered preferred_hz (144 Hz).
    assert(muyu_panel_rate_step(&p, true, 144.0, true, false, false, &target) == MUYU_PANEL_RATE_NONE);
    assert(muyu_panel_rate_matches(p.preferred_hz, 144.0));
    assert(muyu_panel_rate_step(&p, true, 60.0, false, false, false, &target) == MUYU_PANEL_RATE_SET_PERMANENT);
    assert(muyu_panel_rate_matches(target, 144.0));

    // 10. Built-in panel disappears while held: release triggers clean restore.
    assert(muyu_panel_rate_step(&p, true, 144.0, true, true, false, &target) == MUYU_PANEL_RATE_SET_TEMP);
    muyu_panel_rate_on_temp_applied(&p, true);
    assert(muyu_panel_rate_step(&p, false, 0.0, true, true, false, &target) == MUYU_PANEL_RATE_NONE);
    assert(muyu_panel_rate_step(&p, false, 0.0, true, false, false, &target) == MUYU_PANEL_RATE_RESTORE);
    assert(!p.held_for_pen);

    // 11. Display mode matching tolerance & pixel dimensions.
    assert(muyu_panel_rate_mode_matches(1600, 3200, 2136, 120.0, 1600, 3200, 2136, 120.0));
    assert(muyu_panel_rate_mode_matches(1600, 3200, 2136, 120.58, 1600, 3200, 2136, 120.0));
    assert(muyu_panel_rate_mode_matches(1600, 3200, 2136, 119.2, 1600, 3200, 2136, 120.0));
    assert(!muyu_panel_rate_mode_matches(1600, 3200, 2136, 144.0, 1600, 3200, 2136, 120.0));
    assert(!muyu_panel_rate_mode_matches(1440, 3200, 2136, 120.0, 1600, 3200, 2136, 120.0));
    assert(!muyu_panel_rate_mode_matches(1600, 2560, 1600, 120.0, 1600, 3200, 2136, 120.0));

    printf("panel_rate_host: ALL CHECKS PASSED\n");
    return 0;
}
