/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Host unit tests for SM8635 s2idle hardware addresses, GPIO 97 PDC wakeup refusal,
 * and opt-in isolation gates (local/muyu-sm8635-s2idle-addrs.patch).
 *
 * Build & run:
 *   cc -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion \
 *      -fsanitize=address,undefined -I<patched-arm64-dir> \
 *      tests/kernel/test_piano_s2idle_addrs.c -o /tmp/test_piano_s2idle_addrs \
 *      && /tmp/test_piano_s2idle_addrs
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "piano_pdc.h"
#include "piano_rpmh.h"
#include "piano_s2idle_policy.h"

static void
test_sm8635_pdc_constants_and_ranges(void)
{
	/* muyu-stock-abl.dtb: pdc@b220000 reg = <0xb220000 0x10000 0x174000f0 0x64> */
	assert(PIANO_PDC_BASE_PA == 0x0B220000ULL);
	assert(PIANO_PDC_SIZE == 0x10000u);
	assert(PIANO_PDC_SPI_CFG_PAGE_PA == 0x17400000ULL);
	assert(PIANO_PDC_SPI_CFG_PAGE_PA + PIANO_PDC_SPI_CFG_PAGE_OFF == 0x174000F0ULL);
	assert(PIANO_PDC_SPI_CFG_SIZE == 0x64u);

	/* Ensure SM8750 0x16440000 is gone. */
	assert(PIANO_PDC_SPI_CFG_PAGE_PA != 0x16440000ULL);

	/* SM8635 qcom,pdc-ranges endpoints. */
	assert(piano_pdc_pin_to_intid(0u) == 480u + 32u);
	assert(piano_pdc_pin_to_intid(1u) == PIANO_PDC_SPMI_INTID);
	assert(PIANO_PDC_SPMI_INTID == 513u);
	assert(piano_pdc_pin_to_intid(3u) == 483u + 32u);    /* spmi1_bus pin 3 */
	assert(piano_pdc_pin_to_intid(93u) == 573u + 32u);
	assert(piano_pdc_pin_to_intid(94u) == 609u + 32u);
	assert(piano_pdc_pin_to_intid(124u) == 639u + 32u);
	assert(piano_pdc_pin_to_intid(125u) == 63u + 32u);
	assert(piano_pdc_pin_to_intid(126u) == 716u + 32u);
	assert(piano_pdc_pin_to_intid(137u) == 727u + 32u);
	assert(piano_pdc_pin_to_intid(138u) == 251u + 32u);
	assert(piano_pdc_pin_to_intid(142u) == 255u + 32u);
	assert(piano_pdc_pin_to_intid(143u) == 244u + 32u);
	assert(piano_pdc_pin_to_intid(146u) == 247u + 32u);
	assert(piano_pdc_pin_to_intid(147u) == 0u);

	/* SPMI INTID 513 (SPI 481) falls inside spi_cfg [0xf0, 0x154). */
	uint32_t off = 0u, mask = 0u;
	assert(piano_pdc_spi_cfg_pos(PIANO_PDC_SPMI_INTID, &off, &mask));
	assert(off == 0xF0u + (481u / 32u) * 4u);
	assert(off >= PIANO_PDC_SPI_CFG_PAGE_OFF);
	assert(off + 4u <= PIANO_PDC_SPI_CFG_PAGE_OFF + PIANO_PDC_SPI_CFG_SIZE);
	assert(mask == (1u << (481u % 32u)));

	/* Max SM8635 PDC INTID (SPI 727 -> INTID 759) also fits in spi_cfg window. */
	assert(piano_pdc_spi_cfg_pos(759u, &off, &mask));
	assert(off + 4u <= PIANO_PDC_SPI_CFG_PAGE_OFF + PIANO_PDC_SPI_CFG_SIZE);
}

static void
test_gpio97_refusal(void)
{
	/* Live winZ11 readback: GPIO 97 INTR_CFG=0x702 (WAKEUP_PRESENT=0). */
	const uint32_t live_gpio97_cfg = 0x702u;
	assert((live_gpio97_cfg & PIANO_TLMM_WAKEUP_PRESENT) == 0u);
	assert(!piano_pdc_gpio_wakeup_allowed(97u, live_gpio97_cfg));
	assert(!piano_pdc_gpio_wakeup_allowed(97u, live_gpio97_cfg | PIANO_TLMM_WAKEUP_PRESENT));
	assert(!piano_pdc_gpio_wakeup_allowed(PIANO_PDC_HALL_GPIO, 0xFFFFFFFFu));

	/* Other GPIOs require WAKEUP_PRESENT bit set. */
	assert(!piano_pdc_gpio_wakeup_allowed(99u, 0x702u));
	assert(piano_pdc_gpio_wakeup_allowed(99u, 0x702u | PIANO_TLMM_WAKEUP_PRESENT));

	/* Unverified SM8635 GPIO->PDC pin mappings return 0. */
	assert(piano_tlmm_gpio_to_pdc_pin(97u) == 0u);
	assert(piano_tlmm_gpio_to_pdc_pin(96u) == 0u);
	assert(PIANO_PDC_HALL_PIN == 0u);
	assert(PIANO_PDC_HALL_INTID == 0u);
}

static void
test_sm8635_rpmh_and_disp_rsc_constants(void)
{
	/* muyu-stock-abl.dtb: apps_rsc drv-2 @ 0x17a20000, tcs-offset 0xd00. */
	assert(PIANO_RPMH_DRV2_PA == 0x17A20000ULL);
	assert(PIANO_RPMH_DRV2_SIZE == 0x10000u);
	assert(PIANO_RPMH_TCS_OFFSET == 0xD00u);

	/* muyu-stock-abl.dtb: disp_rsc@af20000 reg size 0x10000, tcs-offset 0x1c00. */
	assert(PIANO_DISP_RSC_PA == 0x0AF20000ULL);
	assert(PIANO_DISP_RSC_SIZE == 0x10000u);
	assert(PIANO_DISP_RSC_TCS_OFFSET == 0x1C00u);
	assert(PIANO_DISP_RSC_TCS_OFFSET != 0x520u);
	assert(PIANO_DISP_RSC_TCS_OFFSET + 2u * PIANO_DISP_RSC_TCS_STRIDE <= PIANO_DISP_RSC_SIZE);

	/* Verified DISPCC/GCC anchors. */
	assert(PIANO_GCC_DISP_AHB_PA + PIANO_GCC_DISP_AHB_OFF == 0x00127004ULL);
	assert(PIANO_DISPCC_GATE_PA + PIANO_DISPCC_MDSS_GDSC_OFF == 0x0AF09000ULL);
	assert(PIANO_DISPCC_GATE_PA + PIANO_DISPCC_NON_GDSC_AHB_OFF == 0x0AF0C004ULL);

	/* muyu-stock-abl.dtb: sram@c3f0000 size 0x400. */
	assert(PIANO_RPMH_STATS_SIZE == 0x400u);
	assert(PIANO_DDR_STATS_OFF + 8u + PIANO_DDR_STATS_MAX_MODES * 16u <= PIANO_RPMH_STATS_SIZE);
}

static void
test_isolation_gates_and_safety_defaults(void)
{
	const struct piano_s2idle_gates d = PIANO_S2IDLE_GATES_DEFAULT;
	assert(d.pdc == 0u);
	assert(d.disp_rsc == 0u);
	assert(d.rpmh_flush == 0u);

	assert(piano_s2idle_gate_norm(0u) == 0u);
	assert(piano_s2idle_gate_norm(1u) == 1u);
	assert(piano_s2idle_gate_norm(2u) == 0u);
	assert(piano_s2idle_gate_norm(0xFFFFFFFFu) == 0u);

	/* PDC gate. */
	assert(!piano_s2idle_pdc_allowed(0u, false));
	assert(!piano_s2idle_pdc_allowed(0u, true));
	assert(!piano_s2idle_pdc_allowed(1u, false));
	assert(piano_s2idle_pdc_allowed(1u, true));

	/* DISP_RSC gate. */
	assert(!piano_s2idle_disp_rsc_allowed(0u, false));
	assert(!piano_s2idle_disp_rsc_allowed(0u, true));
	assert(!piano_s2idle_disp_rsc_allowed(1u, false));
	assert(piano_s2idle_disp_rsc_allowed(1u, true));

	/* RPMh flush gate. */
	assert(!piano_s2idle_rpmh_flush_allowed(0u, true, true));
	assert(!piano_s2idle_rpmh_flush_allowed(1u, false, true));
	assert(!piano_s2idle_rpmh_flush_allowed(1u, true, false));
	assert(piano_s2idle_rpmh_flush_allowed(1u, true, true));

	/* piano-sleep-max=15 default ceiling and wdt=1 probe requirement still hold. */
	assert(piano_s2idle_effective_max_s(0u, true, false, false) == 15u);
	assert(piano_s2idle_pd_probe_allowed(true, true, true, 15u, 1u) == PIANO_PROBE_OK);
	assert(piano_s2idle_pd_probe_allowed(true, true, true, 15u, 0u) == PIANO_PROBE_ERR_WDT);
}

int
main(void)
{
	test_sm8635_pdc_constants_and_ranges();
	test_gpio97_refusal();
	test_sm8635_rpmh_and_disp_rsc_constants();
	test_isolation_gates_and_safety_defaults();
	puts("test_piano_s2idle_addrs: PASS");
	return 0;
}
