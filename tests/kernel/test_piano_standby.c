// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdio.h>
#include "piano_pm_policy.h"

int main(void)
{
    assert(piano_maintenance_s(true, 0, 0, 0) == 2);
    assert(piano_maintenance_s(true, 1, 0, 0) == 10);
    assert(piano_maintenance_s(true, 1, 1, 0) == 2);
    assert(piano_maintenance_s(true, 0, 0, 11) == 2);
    assert(piano_maintenance_s(true, 1, 0, 5) == 5);
    assert(piano_maintenance_s(false, 0, 0, 1) == 10);
    for (unsigned a = 0; a <= 255; ++a) {
        for (unsigned b = 0; b <= 255; ++b) {
            struct piano_pm_wake w = {0};
            piano_pm_wake_arm(&w, PIANO_SRC_USB, false, false, 0, false, 0, false, 0, true, (uint8_t)a);
            assert(!piano_pm_wake_check(&w, false, 0, 0, 0, false, (uint8_t)b));
            bool sink_started = (a & 0x61) != 0x21 && (b & 0x61) == 0x21;
            bool source_ended = (a & 0x41) == 0x41 && (b & 0x41) != 0x41;
            int expected = (sink_started || source_ended) ? PIANO_PM_WAKE_USB : 0;
            assert(piano_pm_wake_check(&w, false, 0, 0, 0, true, (uint8_t)b) == expected);
            assert(!piano_pm_wake_check(&w, false, 0, 0, 0, true, (uint8_t)b));
        }
    }
    puts("standby: PON intervals and 65536 USB transitions passed");
}
