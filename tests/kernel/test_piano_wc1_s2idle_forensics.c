/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Host unit tests for Wave C Track C1 (series #192-#195):
 *   - SM8635 PMK8550 sdam@7100 non-collision with Stage 0 / stock live-FDT cells
 *   - PMK8550 RTC alarm WDT feed target, clamping, and 32-bit wraparound math
 *   - xo.lvl wake=3 / sleep=0 guard against runtime cache updates & BCM filtering
 *   - Driver sleep cancel window semantics without a boot-arg gate
 *   - Lock-free CPU stuck-IRQ verdicts and elapsed-us conversion
 *
 * Build & run:
 *   cc -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion \
 *      -fsanitize=address,undefined -I<patched-arm64-dir> \
 *      tests/kernel/test_piano_wc1_s2idle_forensics.c -o /tmp/test_piano_wc1_s2idle_forensics \
 *      && /tmp/test_piano_wc1_s2idle_forensics
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "piano_reset_cause.h"
#include "piano_rpmh.h"
#include "piano_s2idle_policy.h"
#include "piano_stuck_policy.h"

struct test_cmddb_item {
	const char *name;
	uint32_t    addr;
	uint8_t     vcd;
};

static size_t
build_test_cmddb(uint8_t *buf, size_t cap,
    const struct test_cmddb_item *bcms, size_t n_bcm,
    const struct test_cmddb_item *arcs, size_t n_arc)
{
	assert(cap >= 4096u);
	memset(buf, 0, cap);

	const size_t base = sizeof(struct piano_cmddb_header);
	assert(base == 144u);

	buf[0] = 1u;
	buf[4] = 0xdbu;
	buf[5] = 0x30u;
	buf[6] = 0x03u;
	buf[7] = 0x0cu;

	struct piano_cmddb_rsc_hdr r0 = {
		.slv_id = PIANO_CMD_DB_SLV_BCM,
		.header_offset = 0u,
		.data_offset = 0x400u,
		.cnt = (uint16_t)n_bcm,
		.version = 1u,
	};
	memcpy(buf + 8u, &r0, sizeof(r0));

	for (size_t i = 0; i < n_bcm; i++) {
		struct piano_cmddb_entry ent;
		memset(&ent, 0, sizeof(ent));
		size_t nl = strlen(bcms[i].name);
		assert(nl <= 8u);
		memcpy(ent.id, bcms[i].name, nl);
		ent.addr = bcms[i].addr;
		ent.offset = (uint16_t)(i * 8u);
		ent.len = 8u;
		memcpy(buf + base + i * sizeof(ent), &ent, sizeof(ent));
		buf[base + 0x400u + i * 8u + 4u] = bcms[i].vcd;
	}

	const uint16_t arc_hdr_off = 0x200u;
	struct piano_cmddb_rsc_hdr r1 = {
		.slv_id = PIANO_CMD_DB_SLV_ARC,
		.header_offset = arc_hdr_off,
		.data_offset = 0x600u,
		.cnt = (uint16_t)n_arc,
		.version = 1u,
	};
	memcpy(buf + 8u + sizeof(r0), &r1, sizeof(r1));

	for (size_t i = 0; i < n_arc; i++) {
		struct piano_cmddb_entry ent;
		memset(&ent, 0, sizeof(ent));
		size_t nl = strlen(arcs[i].name);
		assert(nl <= 8u);
		memcpy(ent.id, arcs[i].name, nl);
		ent.addr = arcs[i].addr;
		ent.offset = (uint16_t)(i * 4u);
		ent.len = 4u;
		memcpy(buf + base + arc_hdr_off + i * sizeof(ent), &ent, sizeof(ent));
	}

	return cap;
}

static void
check_sdam_disjoint(uint32_t off, uint32_t len, uint32_t rsv_off, uint32_t rsv_len)
{
	assert(off >= 0x40u && off + len <= 0x80u);
	assert(off + len <= rsv_off || off >= rsv_off + rsv_len);
}

static void
test_sdam_non_collision(void)
{
	/* Both muyu's default 0x50..0x57 slot and legacy 0x68..0x6f slot must avoid
	 * Stage 0 (0x48, 0x4a..0x4b, 0x70..0x71) and SM8635 live-FDT reserved cells
	 * (restart@48, wr_thermal-flag@58, alarm-log@76..0x7b) plus trace/RTC cells. */
	static const uint32_t slots[] = { 0x50u, 0x68u };
	static const struct { uint32_t off; uint32_t len; } reserved[] = {
		{ 0x48u, 1u }, /* live FDT restart@48 */
		{ 0x4au, 2u }, /* Stage 0 one-shot request */
		{ 0x58u, 1u }, /* live FDT wr_thermal-flag@58 */
		{ 0x62u, 4u }, /* host trace */
		{ 0x70u, 2u }, /* Stage 0 boot-stage marker */
		{ 0x72u, 4u }, /* RTC offset cell */
		{ 0x76u, 6u }, /* live FDT alarm-log@76..0x7b */
	};
	for (size_t s = 0; s < sizeof(slots) / sizeof(slots[0]); s++) {
		for (size_t r = 0; r < sizeof(reserved) / sizeof(reserved[0]); r++) {
			check_sdam_disjoint(slots[s], 8u, reserved[r].off, reserved[r].len);
		}
	}
	/* Legacy 0x68..0x6f must also stay disjoint from muyu default 0x50..0x57. */
	check_sdam_disjoint(0x50u, 8u, 0x68u, 8u);
	/* Wake reason values (0..9) must fit strictly in the low nibble. */
	assert((9u & PIANO_RESET_MASK) == 0u);
	/* A reset and its subsequent consumption must preserve the wake reason at 0x56. */
	for (unsigned old = 0; old <= UINT8_MAX; ++old) {
		for (unsigned cause = 0; cause <= UINT8_MAX; cause += 16u) {
			uint8_t saved = piano_reset_cause_merge((uint8_t)old, (uint8_t)cause);
			assert(saved == (cause | (old & 0xfu)));
			assert(piano_reset_cause_merge(saved, PIANO_RESET_NONE) == (old & 0xfu));
		}
	}
	assert((PIANO_S2IDLE_SDAM_CAME_BACK & 0x10u) == 0u);
}

static void
test_rtc_alarm_bounds(void)
{
	/* Installed mode (final_s == 0): 10 s periodic WDT feed. */
	assert(piano_s2idle_rtc_target(1000u, 0u, true, PIANO_S2IDLE_RTC_FEED_S) == 1010u);
	assert(piano_s2idle_rtc_is_feed(1010u, 0u, true));
	assert(!piano_s2idle_rtc_is_feed(1010u, 0u, false));

	/* Not feeding: final_s only. */
	assert(piano_s2idle_rtc_target(1000u, 0u, false, PIANO_S2IDLE_RTC_FEED_S) == 0u);
	assert(piano_s2idle_rtc_target(1000u, 1045u, false, PIANO_S2IDLE_RTC_FEED_S) == 1045u);
	assert(!piano_s2idle_rtc_is_feed(1020u, 1045u, false));

	/* Feeding with piano-sleep-max: choose sooner of feed or final_s. */
	assert(piano_s2idle_rtc_target(1000u, 1025u, true, 10u) == 1010u);
	assert(piano_s2idle_rtc_is_feed(1010u, 1025u, true));
	assert(piano_s2idle_rtc_target(1010u, 1025u, true, 10u) == 1020u);
	assert(piano_s2idle_rtc_target(1020u, 1025u, true, 10u) == 1025u);
	assert(!piano_s2idle_rtc_is_feed(1025u, 1025u, true));
	assert(!piano_s2idle_rtc_is_feed(1030u, 1025u, true));

	/* Deadline already passed -> 0 (wake immediately). */
	assert(piano_s2idle_rtc_target(1025u, 1025u, true, 10u) == 0u);
	assert(piano_s2idle_rtc_target(1030u, 1025u, true, 10u) == 0u);
	assert(piano_s2idle_rtc_target(1030u, 1025u, false, 10u) == 0u);

	/* Clamping: 0 defaults to 10 s; > 20 s clamps to 20 s (10 s bark margin). */
	assert(piano_s2idle_rtc_target(100u, 0u, true, 0u) == 110u);
	assert(piano_s2idle_rtc_target(100u, 0u, true, 40u) == 120u);
	assert(piano_s2idle_rtc_target(100u, 0u, true, 20u) == 120u);

	/* 32-bit wraparound across UINT32_MAX, including exact wrap to 0. */
	assert(piano_s2idle_rtc_target(0xfffffffcu, 0x00000020u, true, 10u) == 0x00000006u);
	assert(piano_s2idle_rtc_is_feed(0x00000006u, 0x00000020u, true));
	assert(piano_s2idle_rtc_target(0x00000018u, 0x00000020u, true, 10u) == 0x00000020u);
	assert(!piano_s2idle_rtc_is_feed(0x00000020u, 0x00000020u, true));
	assert(piano_s2idle_rtc_target(0xfffffff6u, 0u, true, 10u) == 1u);
	assert(piano_s2idle_rtc_target(0xfffffff6u, 0xfffffffcu, true, 10u) == 0xfffffffcu);
	assert(piano_s2idle_rtc_target(0xfffffff6u, 1u, true, 10u) == 1u);
	assert(piano_s2idle_rtc_target(0xfffffff6u, 5u, true, 10u) == 1u);
}

static void
test_xo_lvl_guard_and_bcm_filter(void)
{
	static const struct test_cmddb_item bcms[] = {
		{ "MC0", 0x50000u, 0u }, /* keepalive */
		{ "MM0", 0x50010u, 1u }, /* HLOS BCM */
	};
	/* Intentionally omit SM8750-only "nsp2.lvl" to verify SM8635 cmd-db filtering. */
	static const struct test_cmddb_item arcs[] = {
		{ "cx.lvl",   0x30000u, 0u },
		{ "mmcx.lvl", 0x30010u, 0u },
		{ "xo.lvl",   0x30020u, 0u },
	};
	_Alignas(4) uint8_t blob[4096];
	const size_t sz = build_test_cmddb(blob, sizeof(blob), bcms, 2u, arcs, 3u);

	static struct piano_rpmh_cache cache;
	memset(&cache, 0, sizeof(cache));
	assert(piano_rpmh_seed_from_cmddb_opts(&cache, blob, sz, true));
	assert(cache.xo_wake_applied);
	assert(cache.xo_addr == 0x30020u);

	/* SM8750-only "nsp2.lvl" and "gmxc.lvl" are removed from SM8635 candidate ARCs. */
	assert(piano_rpmh_find_cand_arc_idx((const uint8_t[8]){ 'n', 's', 'p', '2', '.', 'l', 'v', 'l' }) < 0);
	assert(piano_rpmh_find_cand_arc_idx((const uint8_t[8]){ 'g', 'm', 'x', 'c', '.', 'l', 'v', 'l' }) < 0);
	const int nsp_idx = piano_rpmh_find_cand_arc_idx((const uint8_t[8]){ 'n', 's', 'p', '.', 'l', 'v', 'l', 0 });
	assert(nsp_idx >= 0);
	assert((cache.cand_arc_present_mask & (1u << (uint32_t)nsp_idx)) == 0u);

	/* Attempt to clobber xo.lvl through both seed_tcs_slot and cache_update. */
	piano_rpmh_seed_tcs_slot(&cache, PIANO_RPMH_STATE_WAKE, 0x30020u, 0u);
	piano_rpmh_seed_tcs_slot(&cache, PIANO_RPMH_STATE_SLEEP, 0x30020u, 9u);
	assert(piano_rpmh_cache_update(&cache, PIANO_RPMH_STATE_WAKE, 0x30020u, 0u));
	assert(piano_rpmh_cache_update(&cache, PIANO_RPMH_STATE_SLEEP, 0x30020u, 9u));

	const struct piano_rpmh_cache_entry *xo = NULL;
	for (uint32_t i = 0; i < cache.count; i++) {
		if (cache.entries[i].addr == 0x30020u) {
			xo = &cache.entries[i];
			break;
		}
	}
	assert(xo != NULL);
	assert(xo->wake_val == PIANO_RPMH_XO_ON);
	assert(xo->sleep_val == 0u);
	bool emit_wake = false;
	assert(piano_rpmh_entry_emit_sleep(&cache, xo, &emit_wake));
	assert(emit_wake);
}

static void
test_cancel_without_bootarg(void)
{
	struct piano_cancel c;
	memset(&c, 0, sizeof(c));

	assert(piano_cancel_request(&c, true, "UFS", "outside") == PIANO_CANCEL_NONE);
	piano_cancel_open(&c, 1u, true, false);
	assert(piano_cancel_request(&c, true, "UFS", "flush busy") == PIANO_CANCEL_TAKEN);
	assert(piano_cancel_pending(&c));
	assert(piano_cancel_consume(&c, true));
	assert(c.total == 1u);
	assert(piano_cancel_request(&c, true, "Touch", "too late") == PIANO_CANCEL_LATE);
	piano_cancel_close(&c);
	assert(piano_cancel_request(&c, true, "Touch", "closed") == PIANO_CANCEL_NONE);
}

static void
test_stuck_cpu_verdicts(void)
{
	struct piano_stuck_view v;

	/* Answers IPI takes highest priority. */
	v = (struct piano_stuck_view){
		.idle_in = 100u, .idle_out = 50u,
		.irq_in = 100u, .irq_out = 50u,
		.in_irq = true, .poked = true, .poke_irqs = 1u,
	};
	assert(piano_stuck_verdict(&v) == PIANO_STUCK_ANSWERS);
	assert(strcmp(piano_stuck_verdict_name(PIANO_STUCK_ANSWERS), "answers") == 0);

	/* Stuck in idle (idle_in > idle_out). */
	v = (struct piano_stuck_view){
		.idle_in = 200u, .idle_out = 100u,
		.poked = true, .poke_irqs = 0u,
	};
	assert(piano_stuck_verdict(&v) == PIANO_STUCK_IN_IDLE);
	assert(strcmp(piano_stuck_verdict_name(PIANO_STUCK_IN_IDLE), "in-idle") == 0);

	/* Stuck in IRQ (via in_irq flag or unclosed irq_in). */
	v = (struct piano_stuck_view){ .idle_in = 100u, .idle_out = 200u, .in_irq = true };
	assert(piano_stuck_verdict(&v) == PIANO_STUCK_IN_IRQ);
	v = (struct piano_stuck_view){ .idle_in = 100u, .idle_out = 200u, .irq_in = 300u, .irq_out = 250u };
	assert(piano_stuck_verdict(&v) == PIANO_STUCK_IN_IRQ);
	assert(strcmp(piano_stuck_verdict_name(PIANO_STUCK_IN_IRQ), "in-irq") == 0);

	/* Stuck in thread. */
	v = (struct piano_stuck_view){
		.idle_in = 100u, .idle_out = 200u,
		.irq_in = 150u, .irq_out = 250u,
		.poked = true, .poke_irqs = 0u,
	};
	assert(piano_stuck_verdict(&v) == PIANO_STUCK_IN_THREAD);
	assert(strcmp(piano_stuck_verdict_name(PIANO_STUCK_IN_THREAD), "in-thread") == 0);

	/* Elapsed microseconds at 19.2 MHz. */
	assert(piano_stuck_ago_us(1000u, 0u, 19200000u) == -1);
	assert(piano_stuck_ago_us(1000u, 1000u, 19200000u) == 0);
	assert(piano_stuck_ago_us(1000u, 2000u, 19200000u) == 0);
	assert(piano_stuck_ago_us(1000u, 500u, 0u) == 0);
	assert(piano_stuck_ago_us(19200000u + 19200u, 19200000u, 19200000u) == 1000);
	assert(piano_stuck_ago_us(38400000u, 0u + 19200000u, 19200000u) == 1000000);
}

int
main(void)
{
	test_sdam_non_collision();
	test_rtc_alarm_bounds();
	test_xo_lvl_guard_and_bcm_filter();
	test_cancel_without_bootarg();
	test_stuck_cpu_verdicts();
	printf("test_piano_wc1_s2idle_forensics: ALL PASS\n");
	return 0;
}
