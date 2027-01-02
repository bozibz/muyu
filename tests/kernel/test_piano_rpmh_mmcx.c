/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "piano_rpmh.h"
#include "piano_s2idle_policy.h"

int main(void)
{
	const uint32_t addr = 0x30080;
	struct piano_rpmh_suspend_snap snap = {0};
	for (unsigned i = 0; i < 8; ++i) {
		assert(piano_s2idle_mmcx_release_allowed(i & 1, (i & 2) != 0, (i & 4) != 0) == (i == 7));
	}
	assert(piano_mmcx_sleep_slot(NULL, addr) == PIANO_MMCX_UNKNOWN);
	assert(piano_mmcx_sleep_slot(&snap, 0) == PIANO_MMCX_UNKNOWN);
	snap.wake_slots[0].addr = addr;
	snap.wake_count = 1;
	snap.sleep_slots[0].addr = addr;
	assert(piano_mmcx_sleep_slot(&snap, addr) == PIANO_MMCX_ABSENT);
	snap.sleep_count = 1;
	assert(piano_mmcx_sleep_slot(&snap, addr) == PIANO_MMCX_ZERO);
	snap.sleep_slots[0].data = 6;
	assert(piano_mmcx_sleep_slot(&snap, addr) == PIANO_MMCX_NONZERO);
	snap.sleep_count = PIANO_RPMH_SLEEP_SLOTS_MAX;
	snap.sleep_slots[snap.sleep_count - 1].addr = addr;
	assert(piano_mmcx_sleep_slot(&snap, addr) == PIANO_MMCX_MULTIPLE);
	snap.sleep_slots[0].addr = addr + 16;
	assert(piano_mmcx_sleep_slot(&snap, addr) == PIANO_MMCX_ZERO);
	++snap.sleep_count;
	assert(piano_mmcx_sleep_slot(&snap, addr) == PIANO_MMCX_UNKNOWN);
	puts("MMCX suspend gate and sleep slot readback passed");
}
