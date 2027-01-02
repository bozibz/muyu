/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Host unit tests for SM8635 s2idle ArmCpu SPI park-to-boot lifecycle,
 * frozen secondary-CPU IRQ swallow hardening, and PDC arming diagnostics
 * (local/muyu-sm8635-s2idle-spi-park-and-swallow.patch).
 *
 * Build & run:
 *   cc -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion \
 *      -fsanitize=address,undefined -I<patched-arm64-dir> \
 *      tests/kernel/test_piano_s2idle_spi_park.c -o /tmp/test_piano_s2idle_spi_park \
 *      && /tmp/test_piano_s2idle_spi_park
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "piano_pdc.h"
#include "piano_s2idle_policy.h"

/* ---- 1. armcpu_spi_park_to_boot(1)/(0) pairing & context invariants ---- */

struct mock_armcpu_park {
	bool     irqs_enabled;
	bool     preempt_enabled;
	bool     spi_parked_hw;
	int      next_park_rc;
	int      next_unpark_rc;
	uint32_t calls_park;
	uint32_t calls_unpark;
	int      history[16];
	size_t   history_n;
};

static int
mock_park_fn(void *ctx, int park)
{
	struct mock_armcpu_park *m = (struct mock_armcpu_park *)ctx;
	/* ArmCpu::armcpu_spi_park_to_boot acquires IOLock: IRQs and preemption MUST be enabled. */
	assert(m->irqs_enabled);
	assert(m->preempt_enabled);
	assert(park == 0 || park == 1);
	if (m->history_n < sizeof(m->history) / sizeof(m->history[0])) {
		m->history[m->history_n++] = park;
	}
	if (park != 0) {
		m->calls_park++;
		if (m->next_park_rc != 0) {
			return m->next_park_rc;
		}
		m->spi_parked_hw = true;
		return 0;
	}
	m->calls_unpark++;
	if (m->next_unpark_rc != 0) {
		return m->next_unpark_rc;
	}
	m->spi_parked_hw = false;
	return 0;
}

enum sim_s2idle_path {
	SIM_PATH_NORMAL_WAKE = 0,
	SIM_PATH_PRE_PARK_CANCEL,
	SIM_PATH_CANCEL_DURING_PARK,
	SIM_PATH_PARK_TIMEOUT_ABORT,
	SIM_PATH_FREEZE_TIMEOUT_ABORT,
};

struct sim_s2idle_outcome {
	bool spi_parked_for_pdc;
	bool pdc_pon_armed;
	bool pdc_rtc_armed;
	bool fast_poll_fallback;
	int  unpark_rc;
};

/* Mirrors piano_s2idle_enter() SPI-park lifecycle across normal wake and all abort paths. */
static struct sim_s2idle_outcome
sim_s2idle_cycle(struct piano_s2idle_spi_park *st, struct mock_armcpu_park *hw,
    enum sim_s2idle_path path, bool rtc_readback_ok, bool pon_readback_ok)
{
	struct sim_s2idle_outcome out;
	memset(&out, 0, sizeof(out));

	assert(hw->irqs_enabled && hw->preempt_enabled);

	/* Pre-park cancel returns before armcpu_spi_park_to_boot(1). */
	if (path == SIM_PATH_PRE_PARK_CANCEL) {
		return out;
	}

	/* Step 0: Park SPIs to boot CPU BEFORE parking secondaries or masking IRQs. */
	const bool spi_parked = piano_s2idle_spi_park_enter(st, mock_park_fn, hw,
	    hw->irqs_enabled, hw->preempt_enabled);
	out.spi_parked_for_pdc = spi_parked;

	/* Step 1 & 2: Park secondary CPUs, then disable preemption & mask interrupts. */
	hw->preempt_enabled = false;
	hw->irqs_enabled = false;

	const bool aborted = (path == SIM_PATH_CANCEL_DURING_PARK ||
	    path == SIM_PATH_PARK_TIMEOUT_ABORT || path == SIM_PATH_FREEZE_TIMEOUT_ABORT);
	if (aborted) {
		/* Re-enable interrupts & preemption BEFORE unparking SPIs. */
		hw->irqs_enabled = true;
		hw->preempt_enabled = true;
		out.unpark_rc = piano_s2idle_spi_park_exit(st, mock_park_fn, hw,
		    hw->irqs_enabled, hw->preempt_enabled);
		return out;
	}

	/* PDC arming while IRQs masked: strictly gated on confirmed SPI-to-boot park. */
	const bool allow_spmi = piano_pdc_spi_wake_allowed(true, true, spi_parked);
	if (allow_spmi) {
		out.pdc_pon_armed = pon_readback_ok;
		out.pdc_rtc_armed = rtc_readback_ok;
	}
	out.fast_poll_fallback = !out.pdc_pon_armed;

	/* Step 4: Wake, release secondaries, re-enable IRQs & preemption, THEN unpark SPIs. */
	hw->irqs_enabled = true;
	hw->preempt_enabled = true;
	out.unpark_rc = piano_s2idle_spi_park_exit(st, mock_park_fn, hw,
	    hw->irqs_enabled, hw->preempt_enabled);
	return out;
}

static void
test_spi_park_pairing_and_paths(void)
{
	struct piano_s2idle_spi_park st;
	struct mock_armcpu_park hw;
	memset(&st, 0, sizeof(st));
	memset(&hw, 0, sizeof(hw));
	hw.irqs_enabled = true;
	hw.preempt_enabled = true;

	/* Pre-park cancel: 0 park, 0 unpark. */
	struct sim_s2idle_outcome o = sim_s2idle_cycle(&st, &hw, SIM_PATH_PRE_PARK_CANCEL, true, true);
	assert(hw.calls_park == 0u && hw.calls_unpark == 0u && !hw.spi_parked_hw);
	assert(st.park_calls == 0u && st.unpark_calls == 0u && st.errs == 0u);
	assert(!o.spi_parked_for_pdc);

	/* Normal wake: balanced 1:1 park(1) -> park(0), PDC armed, no fast-poll fallback. */
	o = sim_s2idle_cycle(&st, &hw, SIM_PATH_NORMAL_WAKE, true, true);
	assert(o.spi_parked_for_pdc && o.pdc_pon_armed && o.pdc_rtc_armed && !o.fast_poll_fallback);
	assert(o.unpark_rc == 0);
	assert(hw.calls_park == 1u && hw.calls_unpark == 1u && !hw.spi_parked_hw);
	assert(st.park_calls == 1u && st.unpark_calls == 1u && !st.parked && st.last_ok && st.errs == 0u);

	/* All 3 abort paths: balanced 1:1 park(1) -> park(0) after IRQs+preemption restored. */
	static const enum sim_s2idle_path aborts[] = {
		SIM_PATH_CANCEL_DURING_PARK,
		SIM_PATH_PARK_TIMEOUT_ABORT,
		SIM_PATH_FREEZE_TIMEOUT_ABORT,
	};
	for (size_t i = 0u; i < sizeof(aborts) / sizeof(aborts[0]); i++) {
		o = sim_s2idle_cycle(&st, &hw, aborts[i], true, true);
		assert(o.spi_parked_for_pdc && o.unpark_rc == 0);
		assert(hw.calls_park == hw.calls_unpark);
		assert(!hw.spi_parked_hw && !st.parked && st.errs == 0u);
	}
	assert(hw.calls_park == 4u && hw.calls_unpark == 4u);
	assert(hw.history_n == 8u);
	for (size_t i = 0u; i < hw.history_n; i += 2u) {
		assert(hw.history[i] == 1 && hw.history[i + 1u] == 0);
	}

	/* park(1) failure: records error, refuses PDC SPI arming, falls back to fast poll, no spurious park(0). */
	hw.next_park_rc = -1;
	o = sim_s2idle_cycle(&st, &hw, SIM_PATH_NORMAL_WAKE, true, true);
	assert(!o.spi_parked_for_pdc && !o.pdc_pon_armed && !o.pdc_rtc_armed && o.fast_poll_fallback);
	assert(o.unpark_rc == 0);
	assert(hw.calls_park == 5u && hw.calls_unpark == 4u);
	assert(!st.parked && !st.last_ok && st.errs == 1u && st.last_err == -1);
	hw.next_park_rc = 0;

	/* park(0) failure: records error and clears parked state without leaving lock/state stuck. */
	hw.next_unpark_rc = -1;
	o = sim_s2idle_cycle(&st, &hw, SIM_PATH_NORMAL_WAKE, true, true);
	assert(o.spi_parked_for_pdc && o.unpark_rc == -1);
	assert(hw.calls_park == 6u && hw.calls_unpark == 5u);
	assert(!st.parked && st.errs == 2u && st.last_err == -1);
	hw.next_unpark_rc = 0;

	/* Safety guards: refuse to invoke ArmCpu IOLock callback if IRQs or preemption are off. */
	uint32_t before_park = hw.calls_park;
	assert(!piano_s2idle_spi_park_enter(&st, mock_park_fn, &hw, false, true));
	assert(!piano_s2idle_spi_park_enter(&st, mock_park_fn, &hw, true, false));
	assert(hw.calls_park == before_park);
	assert(st.errs == 4u && st.last_err == -2);

	/* Likewise exit refuses when IRQs or preemption are off (leaves st.parked true for retry). */
	assert(piano_s2idle_spi_park_enter(&st, mock_park_fn, &hw, true, true));
	uint32_t before_unpark = hw.calls_unpark;
	assert(piano_s2idle_spi_park_exit(&st, mock_park_fn, &hw, false, true) == -2);
	assert(piano_s2idle_spi_park_exit(&st, mock_park_fn, &hw, true, false) == -2);
	assert(hw.calls_unpark == before_unpark && st.parked);
	assert(piano_s2idle_spi_park_exit(&st, mock_park_fn, &hw, true, true) == 0);
	assert(hw.calls_unpark == before_unpark + 1u && !st.parked);

	/* Double exit is a safe no-op. */
	assert(piano_s2idle_spi_park_exit(&st, mock_park_fn, &hw, true, true) == 0);
	assert(hw.calls_unpark == before_unpark + 1u);
}

/* ---- 2. piano_swallow_pending() refusing to blindly EOIR1 a level SPI ---- */

enum gic_op_kind {
	OP_HPPIR = 1,
	OP_IAR   = 2,
	OP_EOIR  = 3,
	OP_MASK  = 4,
};

struct mock_gic {
	uint32_t hppir;
	uint32_t iar;
	int      disable_rc;
	uint32_t iar_calls;
	uint32_t eoir_calls;
	uint32_t eoir_last;
	uint32_t mask_calls;
	uint32_t mask_last;
	enum gic_op_kind seq[8];
	size_t   seq_n;
};

static uint32_t
mock_read_hppir(void *ctx)
{
	struct mock_gic *g = (struct mock_gic *)ctx;
	if (g->seq_n < 8u) {
		g->seq[g->seq_n++] = OP_HPPIR;
	}
	return g->hppir;
}

static uint32_t
mock_read_iar(void *ctx)
{
	struct mock_gic *g = (struct mock_gic *)ctx;
	g->iar_calls++;
	if (g->seq_n < 8u) {
		g->seq[g->seq_n++] = OP_IAR;
	}
	return g->iar;
}

static void
mock_write_eoir(void *ctx, uint32_t id)
{
	struct mock_gic *g = (struct mock_gic *)ctx;
	g->eoir_calls++;
	g->eoir_last = id;
	if (g->seq_n < 8u) {
		g->seq[g->seq_n++] = OP_EOIR;
	}
}

static int
mock_disable_spi(void *ctx, uint32_t id)
{
	struct mock_gic *g = (struct mock_gic *)ctx;
	g->mask_calls++;
	g->mask_last = id;
	if (g->seq_n < 8u) {
		g->seq[g->seq_n++] = OP_MASK;
	}
	if (g->disable_rc == 0 && g->hppir == id) {
		/* Disabling the SPI in GICD_ICENABLER stops forwarding to this CPU immediately. */
		g->hppir = 1023u;
	}
	return g->disable_rc;
}

static void
test_swallow_pending_ipi_only(void)
{
	/* Verify IPI classification boundaries. */
	assert(piano_intid_is_ipi(0u));
	assert(piano_intid_is_ipi(15u));
	assert(!piano_intid_is_ipi(16u));
	assert(!piano_intid_is_ipi(27u));
	assert(!piano_intid_is_ipi(32u));
	assert(!piano_intid_is_ipi(261u));
	assert(!piano_intid_is_ipi(PIANO_PDC_SPMI_INTID));
	assert(!piano_intid_is_ipi(1003u));
	assert(piano_intid_is_ipi(1004u));
	assert(piano_intid_is_ipi(1019u));
	assert(!piano_intid_is_ipi(1020u));
	assert(!piano_intid_is_ipi(1023u));

	struct mock_gic g;
	struct piano_swallow_ops ops = {
		.read_hppir = mock_read_hppir,
		.read_iar = mock_read_iar,
		.write_eoir = mock_write_eoir,
		.disable_spi = mock_disable_spi,
		.ctx = &g,
	};
	uint32_t out_id = 0u;

	/* Spurious (1023): zero IAR, zero EOIR, zero mask. */
	memset(&g, 0, sizeof(g));
	g.hppir = 1023u;
	g.iar = 1023u;
	assert(piano_park_swallow_irq(&ops, &out_id) == PIANO_SWALLOW_NONE);
	assert(out_id == 1023u && g.iar_calls == 0u && g.eoir_calls == 0u && g.mask_calls == 0u);

	/* SGI IPI (0): IAR + EOIR(0), no mask. */
	memset(&g, 0, sizeof(g));
	g.hppir = 0u;
	g.iar = 0u;
	assert(piano_park_swallow_irq(&ops, &out_id) == PIANO_SWALLOW_IPI);
	assert(out_id == 0u && g.iar_calls == 1u && g.eoir_calls == 1u && g.eoir_last == 0u && g.mask_calls == 0u);

	/* ArmCpu SPI-IPI (1007): IAR + EOIR(1007), no mask. */
	memset(&g, 0, sizeof(g));
	g.hppir = 1007u;
	g.iar = 1007u;
	assert(piano_park_swallow_irq(&ops, &out_id) == PIANO_SWALLOW_IPI);
	assert(out_id == 1007u && g.iar_calls == 1u && g.eoir_calls == 1u && g.eoir_last == 1007u && g.mask_calls == 0u);

	/* Level SPI 513 (PMK8550 SPMI): MUST NOT call IAR or EOIR; masks via GICD_ICENABLER. */
	memset(&g, 0, sizeof(g));
	g.hppir = PIANO_PDC_SPMI_INTID;
	g.iar = PIANO_PDC_SPMI_INTID;
	assert(piano_park_swallow_irq(&ops, &out_id) == PIANO_SWALLOW_STRAY_MASKED);
	assert(out_id == PIANO_PDC_SPMI_INTID);
	assert(g.iar_calls == 0u);
	assert(g.eoir_calls == 0u);
	assert(g.mask_calls == 1u && g.mask_last == PIANO_PDC_SPMI_INTID);
	/* Next check sees HPPIR=1023 -> no 98k/s spin storm. */
	assert(piano_park_swallow_irq(&ops, &out_id) == PIANO_SWALLOW_NONE);
	assert(g.iar_calls == 0u && g.eoir_calls == 0u && g.mask_calls == 1u);

	/* IPCC SPI 261 & lowest SPI 32: likewise never IAR/EOIR'd. */
	static const uint32_t stray_spis[] = { 32u, 261u, 1003u };
	for (size_t i = 0u; i < sizeof(stray_spis) / sizeof(stray_spis[0]); i++) {
		memset(&g, 0, sizeof(g));
		g.hppir = stray_spis[i];
		g.iar = stray_spis[i];
		assert(piano_park_swallow_irq(&ops, &out_id) == PIANO_SWALLOW_STRAY_MASKED);
		assert(out_id == stray_spis[i] && g.iar_calls == 0u && g.eoir_calls == 0u && g.mask_calls == 1u);
	}

	/* Stray level SPI when disable_spi fails: still never IAR/EOIR'd, reports UNMASKED. */
	memset(&g, 0, sizeof(g));
	g.hppir = PIANO_PDC_SPMI_INTID;
	g.iar = PIANO_PDC_SPMI_INTID;
	g.disable_rc = -1;
	assert(piano_park_swallow_irq(&ops, &out_id) == PIANO_SWALLOW_STRAY_UNMASKED);
	assert(out_id == PIANO_PDC_SPMI_INTID && g.iar_calls == 0u && g.eoir_calls == 0u && g.mask_calls == 1u);

	/* Non-IPI PPI (vtimer 27): never IAR/EOIR'd and never passed to disable_spi. */
	memset(&g, 0, sizeof(g));
	g.hppir = 27u;
	g.iar = 27u;
	assert(piano_park_swallow_irq(&ops, &out_id) == PIANO_SWALLOW_STRAY_UNMASKED);
	assert(out_id == 27u && g.iar_calls == 0u && g.eoir_calls == 0u && g.mask_calls == 0u);

	/* Race: HPPIR1 saw IPI 0, then level SPI 513 overtook before IAR1 -> MUST mask BEFORE EOIR1. */
	memset(&g, 0, sizeof(g));
	g.hppir = 0u;
	g.iar = PIANO_PDC_SPMI_INTID;
	assert(piano_park_swallow_irq(&ops, &out_id) == PIANO_SWALLOW_STRAY_MASKED);
	assert(out_id == PIANO_PDC_SPMI_INTID);
	assert(g.iar_calls == 1u && g.mask_calls == 1u && g.mask_last == PIANO_PDC_SPMI_INTID);
	assert(g.eoir_calls == 1u && g.eoir_last == PIANO_PDC_SPMI_INTID);
	assert(g.seq_n == 4u);
	assert(g.seq[0] == OP_HPPIR && g.seq[1] == OP_IAR && g.seq[2] == OP_MASK && g.seq[3] == OP_EOIR);

	/* Race: HPPIR1 saw IPI 0, then IAR1 returned spurious 1023 -> NO EOIR1. */
	memset(&g, 0, sizeof(g));
	g.hppir = 0u;
	g.iar = 1023u;
	assert(piano_park_swallow_irq(&ops, &out_id) == PIANO_SWALLOW_NONE);
	assert(g.iar_calls == 1u && g.eoir_calls == 0u && g.mask_calls == 0u);
}

/* ---- 3. pon_arm / rtc_arm / park diagnostics & readback failure fallback ---- */

static void
test_diag_format_and_readback_fallback(void)
{
	char buf[256];

	/* Nominal armed SM8635 s2idle diagnostics. */
	const struct piano_pdc_diag ok_d = {
		.version = 0x30200u,
		.ok = true,
		.hall_attached = false,
		.spmi_attached = true,
		.hall_irqs = 0u,
		.pon_irqs = 2u,
		.rtc_irqs = 5u,
		.foreign_spmi = 1u,
		.rtc_feeds = 4u,
		.rtc_arm_fails = 0u,
		.pon_armed = true,
		.rtc_armed = true,
		.spi_parked = true,
		.spi_park_errs = 0u,
		.stray_spis = 0u,
	};
	size_t n = piano_pdc_diag_format(&ok_d, buf, sizeof(buf));
	assert(n == strlen(buf) && n < sizeof(buf));
	assert(strcmp(buf,
	    "pdc v0x30200 (v3.2+, spi hall:0 spmi:1, irqs hall:0 pon:2 rtc:5 foreign:1, "
	    "rtc_feeds:4 rtc_fail:0, pon_arm:1 rtc_arm:1 park:1 park_err:0 stray_spi:0)") == 0);
	/* Ensure existing standby-power-bench.sh tokens remain intact and unshadowed. */
	assert(strstr(buf, "rtc:5") != NULL);
	assert(strstr(buf, "foreign:1") != NULL);

	/* SPI park failure fallback: pon_arm=0, rtc_arm=0, park=0, park_err=1. */
	const struct piano_pdc_diag fail_park = {
		.version = 0x30200u,
		.ok = true,
		.spmi_attached = true,
		.pon_armed = false,
		.rtc_armed = false,
		.spi_parked = false,
		.spi_park_errs = 1u,
		.stray_spis = 0u,
	};
	(void)piano_pdc_diag_format(&fail_park, buf, sizeof(buf));
	assert(strstr(buf, "pon_arm:0 rtc_arm:0 park:0 park_err:1 stray_spi:0)") != NULL);

	/* RTC alarm readback verification failures drop rtc_arm to 0 and increment rtc_fail. */
	const uint8_t target_le[4] = { 0x10u, 0x04u, 0x00u, 0x00u }; /* 1040 */
	const uint8_t bad_le[4]    = { 0x0fu, 0x04u, 0x00u, 0x00u }; /* 1039 */
	assert(piano_rtc_alarm_verify(1040u, target_le, PIANO_RTC_ALARM_EN_BIT,
	    PIANO_RTC_ALARM_IRQ_BIT, PIANO_RTC_ALARM_IRQ_BIT, 1030u));
	assert(!piano_rtc_alarm_verify(1040u, bad_le, PIANO_RTC_ALARM_EN_BIT,
	    PIANO_RTC_ALARM_IRQ_BIT, PIANO_RTC_ALARM_IRQ_BIT, 1030u));
	assert(!piano_rtc_alarm_verify(1040u, target_le, 0u,
	    PIANO_RTC_ALARM_IRQ_BIT, PIANO_RTC_ALARM_IRQ_BIT, 1030u));
	assert(!piano_rtc_alarm_verify(1040u, target_le, PIANO_RTC_ALARM_EN_BIT,
	    0u, PIANO_RTC_ALARM_IRQ_BIT, 1030u));
	assert(!piano_rtc_alarm_verify(1040u, target_le, PIANO_RTC_ALARM_EN_BIT,
	    PIANO_RTC_ALARM_IRQ_BIT, PIANO_RTC_ALARM_IRQ_BIT, 1040u));

	/* Simulate readback failure fallback in s2idle: park=1, pon_arm=1, rtc_arm=0, rtc_fail=1. */
	struct piano_s2idle_spi_park st;
	struct mock_armcpu_park hw;
	memset(&st, 0, sizeof(st));
	memset(&hw, 0, sizeof(hw));
	hw.irqs_enabled = true;
	hw.preempt_enabled = true;
	struct sim_s2idle_outcome o = sim_s2idle_cycle(&st, &hw, SIM_PATH_NORMAL_WAKE, false, true);
	assert(o.spi_parked_for_pdc && o.pdc_pon_armed && !o.pdc_rtc_armed && !o.fast_poll_fallback);
	/* PON readback failure forces fast-poll fallback even when SPI park succeeded. */
	o = sim_s2idle_cycle(&st, &hw, SIM_PATH_NORMAL_WAKE, true, false);
	assert(o.spi_parked_for_pdc && !o.pdc_pon_armed && o.pdc_rtc_armed && o.fast_poll_fallback);

	const struct piano_pdc_diag rb_fail = {
		.version = 0x30200u,
		.ok = true,
		.spmi_attached = true,
		.rtc_arm_fails = 1u,
		.pon_armed = true,
		.rtc_armed = false,
		.spi_parked = st.last_ok,
		.spi_park_errs = st.errs,
		.stray_spis = 2u,
	};
	(void)piano_pdc_diag_format(&rb_fail, buf, sizeof(buf));
	assert(strstr(buf, "rtc_fail:1, pon_arm:1 rtc_arm:0 park:1 park_err:0 stray_spi:2)") != NULL);

	/* PDC disabled / version 0 formatting matches snprintf("%#x"). */
	const struct piano_pdc_diag off_d = { 0 };
	(void)piano_pdc_diag_format(&off_d, buf, sizeof(buf));
	assert(strncmp(buf, "pdc v0 (off, ", 13u) == 0);

	/* Tiny buffers remain safely null-terminated with zero OOB under ASan. */
	char tiny[16];
	assert(piano_pdc_diag_format(&ok_d, tiny, 0u) == 0u);
	assert(piano_pdc_diag_format(&ok_d, tiny, 1u) == 0u && tiny[0] == '\0');
	n = piano_pdc_diag_format(&ok_d, tiny, sizeof(tiny));
	assert(n == sizeof(tiny) - 1u && tiny[sizeof(tiny) - 1u] == '\0');
}

int
main(void)
{
	test_spi_park_pairing_and_paths();
	test_swallow_pending_ipi_only();
	test_diag_format_and_readback_fallback();
	puts("test_piano_s2idle_spi_park: PASS");
	return 0;
}
