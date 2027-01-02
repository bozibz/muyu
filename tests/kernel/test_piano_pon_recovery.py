#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the patched kernel's PON samplers and shared IRQ handler with simulated MMIO.

Pass the post-series XNU osfmk/arm64 directory as the only argument.
"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def run(arm64: Path):
    code = (arm64 / "piano_pm.c").read_text()
    start = code.index("static uint8_t piano_pon_diag_t")
    stop = code.index("\n}", code.index("piano_pon_recheck(void)", start)) + 2
    samplers = code[start:stop]
    # The interval setting lives beside PON counters but belongs to the timer loop.
    samplers = samplers.replace("static uint32_t piano_recheck_s;", "")
    start = code.index("static int\npiano_handle_spmi_irq(void)")
    handler = code[start:code.index("\n}", start) + 2]
    assert "piano_wait_power_release(" not in code
    harness = r"""
#include <assert.h>
#include "piano_pdc.h"
#include "piano_s2idle_policy.h"
#define PIANO_PON_RT_STS 0x10u
#define PIANO_QPNPINT_LATCHED_STS 0x18u
static int piano_pon_apid = 0;
static uint32_t *piano_spmi_cnfg, *piano_spmi_intr, *piano_pon_chnl;
static bool piano_pdc_pon_armed;
static unsigned failures, reads;
static uint8_t rt, lat;

static int piano_spmi_read(int apid, uint8_t reg, uint8_t *value, unsigned n)
{
    assert(apid == 0 && n == 1);
    assert(reg == PIANO_PON_RT_STS || reg == PIANO_QPNPINT_LATCHED_STS);
    ++reads;
    if (failures & (reg == PIANO_PON_RT_STS ? 1u : 2u)) return -1;
    *value = reg == PIANO_PON_RT_STS ? rt : lat;
    return 0;
}
""" + samplers + r"""
enum { PIANO_RTC_FEED = -1, PIANO_WAKE_POWER_KEY = 2, PIANO_WAKE_TIMER = 6, PIANO_WAKE_IRQ = 7 };
static uint32_t piano_spmi_count = 3, *piano_rtc_alarm_chnl;
static int piano_rtc_alarm_apid = 1;
static bool piano_pdc_rtc_armed = true, piano_wdt_on = true;
static uint32_t piano_rtc_final_s = 200;
static unsigned piano_pdc_pon_irqs, piano_pdc_rtc_irqs, piano_pdc_rtc_feeds, piano_pdc_foreign_spmi;
static unsigned eoi, clears, disarms, masks;
#define __builtin_arm_wsr64(reg, value) (++eoi)
#define __builtin_arm_isb(barrier) ((void)0)
static void piano_qpnpint_mask_clear(uint32_t *channel, unsigned bit)
{
    assert(channel == piano_pon_chnl && bit == PIANO_PON_PWRKEY_IRQ_BIT && !eoi);
    ++clears;
}
static bool piano_rtc_read_raw(uint32_t *now) { *now = 100; return true; }
static void piano_rtc_alarm_disarm(void) { assert(!eoi); ++disarms; }
static bool piano_rtc_alarm_next(uint32_t now) { return now == 100; }
static int armcpu_spi_set_enabled(unsigned id, bool on)
{
    assert(id == PIANO_PDC_SPMI_INTID && !on && !eoi);
    ++masks;
    return 0;
}
""" + handler + r"""
int main(void)
{
    uint32_t pic[PIANO_SPMI_PIC_IRQ_STATUS / 4 + 1] = {0};
    uint32_t rtc[PIANO_SPMI_PIC_IRQ_STATUS / 4 + 1] = {0};
    rtc[PIANO_SPMI_PIC_IRQ_STATUS / 4] = PIANO_RTC_ALARM_IRQ_BIT;
    piano_rtc_alarm_chnl = rtc;
    uint32_t pending = 0;
    piano_spmi_intr = &pending;
    piano_pon_chnl = pic;
    assert(!piano_pon_recheck() && !reads && !piano_pon_rescues);
    piano_pdc_pon_armed = true;
    for (unsigned bits = 0; bits < 8; ++bits) {
        rt  = bits & 1 ? PIANO_PON_PWRKEY_IRQ_BIT : PIANO_PON_RESIN_IRQ_BIT;
        lat = bits & 2 ? PIANO_PON_PWRKEY_IRQ_BIT : PIANO_PON_RESIN_IRQ_BIT;
        pic[PIANO_SPMI_PIC_IRQ_STATUS / 4] = bits & 4 ? PIANO_PON_PWRKEY_IRQ_BIT : 0;
        for (failures = 0; failures < 4; ++failures) {
            // Poison the previous snapshot so failed reads cannot pass by accident.
            piano_pon_diag_rt = piano_pon_diag_lat = 0xff;
            const bool hit = piano_pon_recheck();
            assert(hit == ((bits & ~failures) != 0));
            // APIDs 0, 1 and 2 represent PON, RTC and an unrelated peripheral.
            // Exercise lost owner bits and simultaneous IRQs through the real handler.
            for (unsigned irq = 1; irq < 8; ++irq) {
                pending = irq;
                eoi = clears = disarms = masks = 0;
                const unsigned before = piano_pon_rescues;
                const int result = piano_handle_spmi_irq();
                const bool direct = (irq & 1) && (bits & 4);
                const bool alarm = irq & 2;
                const bool foreign = irq & 4;
                assert(piano_pon_rescues - before == (unsigned)(hit && !direct));
                assert(eoi == 1 && clears == hit && disarms == alarm && pending == irq);
                assert(masks == (unsigned)(!hit && !alarm));
                if (hit) assert(result == PIANO_WAKE_POWER_KEY);
                else if (!alarm) assert(result == PIANO_WAKE_IRQ);
                else assert(result == (foreign ? PIANO_WAKE_TIMER : PIANO_RTC_FEED));
            }
        }
    }
    assert(piano_s2idle_rtc_target(100, 101, true, 2) == 101);
    assert(piano_s2idle_rtc_target(100, 200, true, 2) == 102);
    return 0;
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "pon"
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra",
                        "-Werror", "-fsanitize=address,undefined", "-I", str(arm64),
                        "-x", "c", "-", "-o", str(exe)], input=harness, text=True, check=True)
        subprocess.run([exe], check=True)
    print("PON recovery: 32 sample combinations and 224 shared IRQ cases passed")


if __name__ == "__main__":
    run(Path(sys.argv[1]))
