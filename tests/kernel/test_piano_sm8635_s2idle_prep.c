/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Host unit tests for SM8635 s2idle prep patches (series #205-#207):
 *   - apps_rsc drv-2 FAST_PATH TCS 7 capture (PIANO_RPMH_TOTAL_TCS == 8)
 *   - SM8635 HLOS BCM table (MC4, SH5, IP0 present; QUP2, UBW0, gmxc.lvl, nsp2.lvl removed)
 *   - Full SLV_BCM/SLV_ARC cmd-db enumeration + qphy.lvl presence check
 *   - sys-pm-vx@c320000 default-off (piano-sleep-vx=0), window check, all-0xffffffff fail-closed
 *   - 0060 RTC 3-attempt carry-verified read loop and piano-rtc-sdam-offset collision guard
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "piano_rpmh.h"
#include "piano_rtc.h"
#include "piano_s2idle_policy.h"
#include "piano_sys_pm_vx.h"

struct test_cmddb_item {
	const char *name;
	uint32_t    addr;
	uint8_t     vcd;
};

static size_t
build_cmddb(uint8_t *buf, size_t cap,
    const struct test_cmddb_item *bcms, size_t n_bcm,
    const struct test_cmddb_item *arcs, size_t n_arc)
{
	assert(cap >= 4096u);
	memset(buf, 0, cap);
	const size_t base = sizeof(struct piano_cmddb_header);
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
		memcpy(ent.id, bcms[i].name, strlen(bcms[i].name));
		ent.addr = bcms[i].addr;
		ent.len = 8u;
		ent.offset = (uint16_t)(i * 8u);
		memcpy(buf + base + i * sizeof(ent), &ent, sizeof(ent));
		buf[base + 0x400u + i * 8u + 6u] = bcms[i].vcd;
	}

	struct piano_cmddb_rsc_hdr r1 = {
		.slv_id = PIANO_CMD_DB_SLV_ARC,
		.header_offset = 0x600u,
		.data_offset = 0x900u,
		.cnt = (uint16_t)n_arc,
		.version = 1u,
	};
	memcpy(buf + 8u + sizeof(r0), &r1, sizeof(r1));
	for (size_t i = 0; i < n_arc; i++) {
		struct piano_cmddb_entry ent;
		memset(&ent, 0, sizeof(ent));
		memcpy(ent.id, arcs[i].name, strlen(arcs[i].name));
		ent.addr = arcs[i].addr;
		memcpy(buf + base + 0x600u + i * sizeof(ent), &ent, sizeof(ent));
	}
	return cap;
}

struct log_buf {
	char     lines[32][PIANO_PRINTF_LINE_MAX + 1u];
	uint32_t count;
};

static void
log_emit(void *ctx, const char *line)
{
	struct log_buf *lb = (struct log_buf *)ctx;
	assert(strlen(line) <= PIANO_PRINTF_LINE_MAX);
	assert(lb->count < 32u);
	memcpy(lb->lines[lb->count], line, strlen(line) + 1u);
	lb->count++;
}

static bool
log_contains(const struct log_buf *lb, const char *needle)
{
	for (uint32_t i = 0; i < lb->count; i++) {
		if (strstr(lb->lines[i], needle) != NULL) {
			return true;
		}
	}
	return false;
}

struct fake_rsc {
	uint32_t words[PIANO_RPMH_DRV2_SIZE / 4u];
	uint32_t reads;
};

static uint32_t
fake_rsc_rd32(void *ctx, uint32_t off)
{
	struct fake_rsc *r = (struct fake_rsc *)ctx;
	assert((off & 3u) == 0u);
	assert(off + 4u <= PIANO_RPMH_DRV2_SIZE);
	r->reads++;
	return r->words[off / 4u];
}

static void
fake_rsc_set_cmd(struct fake_rsc *r, uint32_t tcs, uint32_t cmd, uint32_t addr, uint32_t data)
{
	r->words[piano_rpmh_tcs_cmd_off(tcs, cmd, PIANO_RSC_TCS_CMD_ADDR) / 4u] = addr;
	r->words[piano_rpmh_tcs_cmd_off(tcs, cmd, PIANO_RSC_TCS_CMD_DATA) / 4u] = data;
}

static void
test_tcs8_fast_path_and_bcms(void)
{
	assert(PIANO_RPMH_TOTAL_TCS == 8u);
	assert(PIANO_RPMH_FAST_PATH_TCS_BASE == 7u);
	assert(PIANO_RPMH_FAST_PATH_TCS_CNT == 1u);
	assert(PIANO_RPMH_TCS_OFFSET + PIANO_RPMH_TOTAL_TCS * PIANO_RSC_TCS_STRIDE <= PIANO_RPMH_DRV2_SIZE);

	/* Verify SM8635 BCM/ARC candidate tables. */
	assert(piano_rpmh_find_cand_hlos_bcm_idx((const uint8_t[8]){ 'M', 'C', '4', 0, 0, 0, 0, 0 }) < 0);
	assert(piano_rpmh_find_cand_hlos_bcm_idx((const uint8_t[8]){ 'S', 'H', '5', 0, 0, 0, 0, 0 }) < 0);
	assert(piano_rpmh_is_fastpath_reserved_bcm_name((const uint8_t[8]){ 'M', 'C', '4', 0, 0, 0, 0, 0 }));
	assert(piano_rpmh_is_fastpath_reserved_bcm_name((const uint8_t[8]){ 'S', 'H', '5', 0, 0, 0, 0, 0 }));
	assert(!piano_rpmh_is_keepalive_bcm_name((const uint8_t[8]){ 'M', 'C', '4', 0, 0, 0, 0, 0 }));
	assert(!piano_rpmh_is_keepalive_bcm_name((const uint8_t[8]){ 'S', 'H', '5', 0, 0, 0, 0, 0 }));
	assert(piano_rpmh_find_cand_hlos_bcm_idx((const uint8_t[8]){ 'I', 'P', '0', 0, 0, 0, 0, 0 }) >= 0);
	assert(piano_rpmh_find_cand_hlos_bcm_idx((const uint8_t[8]){ 'Q', 'U', 'P', '2', 0, 0, 0, 0 }) < 0);
	assert(piano_rpmh_find_cand_hlos_bcm_idx((const uint8_t[8]){ 'U', 'B', 'W', '0', 0, 0, 0, 0 }) < 0);
	assert(!piano_rpmh_is_keepalive_bcm_name((const uint8_t[8]){ 'Q', 'U', 'P', '2', 0, 0, 0, 0 }));
	assert(piano_rpmh_find_cand_arc_idx((const uint8_t[8]){ 'g', 'm', 'x', 'c', '.', 'l', 'v', 'l' }) < 0);
	assert(piano_rpmh_find_cand_arc_idx((const uint8_t[8]){ 'n', 's', 'p', '2', '.', 'l', 'v', 'l' }) < 0);

	static const struct test_cmddb_item bcms[] = {
		{ "MC0", 0x50010u, 1u },
		{ "MC4", 0x50020u, 1u },
		{ "SH5", 0x50030u, 2u },
		{ "IP0", 0x50040u, 3u },
		{ "ZZZ", 0x50050u, 4u }, /* non-candidate SLV_BCM must still be enumerated */
	};
	static const struct test_cmddb_item arcs[] = {
		{ "cx.lvl",   0x30000u, 0u },
		{ "qphy.lvl", 0x30010u, 0u },
	};
	_Alignas(4) uint8_t blob[4096];
	const size_t n = build_cmddb(blob, sizeof(blob), bcms, 5u, arcs, 2u);

	static struct piano_rpmh_cache c;
	memset(&c, 0, sizeof(c));
	assert(piano_rpmh_seed_from_cmddb_opts(&c, blob, n, true));
	assert(c.qphy_present && c.qphy_addr == 0x30010u);

	/* Populate ACTIVE TCS 0 (IP0), SLEEP TCS 3 (ignored), and FAST_PATH TCS 7 (MC4/SH5 + synthetic ZZZ). */
	static struct fake_rsc rsc;
	memset(&rsc, 0, sizeof(rsc));
	const uint32_t mc4_val = PIANO_BCM_TCS_CMD(1u, 1u, 100u, 200u);
	const uint32_t sh5_val = PIANO_BCM_TCS_CMD(0u, 1u, 50u, 60u);
	const uint32_t zzz_val = PIANO_BCM_TCS_CMD(1u, 1u, 11u, 22u);
	fake_rsc_set_cmd(&rsc, 0u, 0u, 0x50040u, PIANO_BCM_TCS_CMD(1u, 1u, 7u, 8u)); /* IP0 */
	fake_rsc_set_cmd(&rsc, 3u, 0u, 0x50050u, 0xdeadbeefu);                       /* SLEEP TCS: skipped */
	fake_rsc_set_cmd(&rsc, 7u, 0u, 0x50020u, mc4_val);                           /* FAST_PATH MC4 */
	fake_rsc_set_cmd(&rsc, 7u, 1u, 0x50030u, sh5_val);                           /* FAST_PATH SH5 */
	fake_rsc_set_cmd(&rsc, 7u, 2u, 0x50050u, zzz_val);                           /* FAST_PATH ZZZ: never applied */

	const struct piano_rpmh_io ro_io = { .ctx = &rsc, .rd32 = fake_rsc_rd32, .wr32 = NULL, .delay_us = NULL };
	struct piano_rpmh_boot_active_cap cap;
	memset(&cap, 0, sizeof(cap));
	piano_rpmh_capture_active_words(&ro_io, 4u, &cap);
	assert(cap.captured);
	assert(cap.count == 4u);
	assert(cap.words[0].tcs == 0u && cap.words[0].addr == 0x50040u);
	assert(cap.words[1].tcs == 7u && cap.words[1].addr == 0x50020u);
	assert(cap.words[2].tcs == 7u && cap.words[2].addr == 0x50030u);
	assert(cap.words[3].tcs == 7u && cap.words[3].addr == 0x50050u);

	/* Only ACTIVE TCS 0 (IP0) may be applied; ALL TCS 7 words (MC4/SH5/ZZZ) must be excluded. */
	assert(piano_rpmh_apply_boot_active_words(&c, &cap) == 1u);

	/* Explicit mutation attempts on MC4/SH5 must all fail closed so sleep_val=0 is never scheduled. */
	assert(!piano_rpmh_seed_boot_word(&c, 0x50020u, mc4_val));
	assert(!piano_rpmh_seed_boot_word(&c, 0x50030u, sh5_val));
	piano_rpmh_seed_tcs_slot(&c, PIANO_RPMH_STATE_SLEEP, 0x50020u, 0u);
	piano_rpmh_seed_tcs_slot(&c, PIANO_RPMH_STATE_SLEEP, 0x50030u, 0u);
	assert(!piano_rpmh_cache_update(&c, PIANO_RPMH_STATE_SLEEP, 0x50020u, 0u));
	assert(!piano_rpmh_cache_update(&c, PIANO_RPMH_STATE_SLEEP, 0x50030u, 0u));

	for (uint32_t i = 0u; i < c.count; i++) {
		assert(c.entries[i].addr != 0x50020u); /* MC4 never in cache */
		assert(c.entries[i].addr != 0x50030u); /* SH5 never in cache */
		assert(c.entries[i].addr != 0x50050u); /* TCS 7 ZZZ never applied to cache */
	}

	struct piano_rpmh_flush_plan plan;
	assert(piano_rpmh_plan_flush(&c, 16u, &plan) == KERN_SUCCESS);
	for (uint32_t b = 0u; b < 2u; b++) {
		for (uint32_t i = 0u; i < plan.sleep[b].count; i++) {
			assert(plan.sleep[b].cmds[i].addr != 0x50020u);
			assert(plan.sleep[b].cmds[i].addr != 0x50030u);
			assert(plan.sleep[b].cmds[i].addr != 0x50050u);
		}
		for (uint32_t i = 0u; i < plan.wake[b].count; i++) {
			assert(plan.wake[b].cmds[i].addr != 0x50020u);
			assert(plan.wake[b].cmds[i].addr != 0x50030u);
			assert(plan.wake[b].cmds[i].addr != 0x50050u);
		}
	}

	struct log_buf lb;
	memset(&lb, 0, sizeof(lb));
	piano_rpmh_emit_bcm_all_report(&c, log_emit, &lb);
	piano_rpmh_emit_fast_path_cap(&c, &cap, log_emit, &lb);
	assert(log_contains(&lb, "all SLV_BCM (5)"));
	assert(log_contains(&lb, "ZZZ(0x50050)"));
	assert(log_contains(&lb, "all SLV_ARC (2)"));
	assert(log_contains(&lb, "qphy.lvl present(0x30010)"));
	assert(log_contains(&lb, "fast-path tcs7 (3): tcs7[0] MC4(0x50020)"));
	assert(log_contains(&lb, "tcs7[1] SH5(0x50030)"));
	assert(log_contains(&lb, "tcs7[2] ZZZ(0x50050)"));

	struct piano_rpmh_suspend_snap snap;
	memset(&snap, 0, sizeof(snap));
	snap.fast_slots[0] = (struct piano_rpmh_tcs_slot_snap){ 7u, 0u, 0x50020u, mc4_val };
	snap.fast_count = 1u;
	memset(&lb, 0, sizeof(lb));
	piano_rpmh_format_tcs_snap(&c, &snap, 1u, log_emit, &lb);
	assert(log_contains(&lb, "fast-path-tcs (1.0): tcs7[0] MC4(0x50020)"));
}

struct fake_vx {
	uint32_t words[PIANO_SYS_PM_VX_WORDS];
	uint32_t reads;
};

static uint32_t
fake_vx_rd32(void *ctx, uint32_t off)
{
	struct fake_vx *v = (struct fake_vx *)ctx;
	assert((off & 3u) == 0u);
	assert(off + 4u <= PIANO_SYS_PM_VX_SIZE);
	v->reads++;
	return v->words[off / 4u];
}

static void
test_sys_pm_vx_default_off_and_ro(void)
{
	const struct piano_s2idle_gates d = PIANO_S2IDLE_GATES_DEFAULT;
	assert(d.vx == 0u);
	assert(!piano_s2idle_vx_allowed(0u, true));
	assert(!piano_s2idle_vx_allowed(1u, false));
	assert(!piano_s2idle_vx_allowed(2u, true));
	assert(piano_s2idle_vx_allowed(1u, true));
	assert(piano_sys_pm_vx_window_valid(0x0C320000ULL, 0x400u));
	assert(!piano_sys_pm_vx_window_valid(0x0C320000ULL, 0x1000u));
	assert(!piano_sys_pm_vx_window_valid(0x0C3F0000ULL, 0x400u));

	struct fake_vx vx;
	memset(&vx, 0, sizeof(vx));
	vx.words[0] = 0x12345678u;
	vx.words[1] = 0x0u;
	vx.words[4] = 0xabcdef01u;
	vx.words[8] = 0xFFFFFFFFu;

	struct piano_sys_pm_vx_snap snap;
	char buf[256];

	/* Default-off: zero MMIO reads and formats "off". */
	piano_sys_pm_vx_capture(0u, PIANO_SYS_PM_VX_PA, PIANO_SYS_PM_VX_SIZE, fake_vx_rd32, &vx, &snap);
	assert(vx.reads == 0u);
	assert(!snap.mapped);
	(void)piano_sys_pm_vx_format(&snap, buf, sizeof(buf), PIANO_SYS_PM_VX_SYSCTL_SHOW);
	assert(strcmp(buf, "off") == 0);

	/* Mismatched window: fail closed with zero MMIO reads. */
	piano_sys_pm_vx_capture(1u, 0x0C321000ULL, PIANO_SYS_PM_VX_SIZE, fake_vx_rd32, &vx, &snap);
	assert(vx.reads == 0u);
	assert(!snap.mapped);

	/* All 0xFFFFFFFF: fail closed as unavail(all-ff). */
	struct fake_vx ff;
	memset(&ff, 0xff, sizeof(ff));
	ff.reads = 0u;
	piano_sys_pm_vx_capture(1u, PIANO_SYS_PM_VX_PA, PIANO_SYS_PM_VX_SIZE, fake_vx_rd32, &ff, &snap);
	assert(ff.reads == PIANO_SYS_PM_VX_WORDS);
	assert(snap.all_ff && !snap.valid);
	(void)piano_sys_pm_vx_format(&snap, buf, sizeof(buf), PIANO_SYS_PM_VX_SYSCTL_SHOW);
	assert(strcmp(buf, "unavail(all-ff)") == 0);

	/* Valid read-only capture. */
	piano_sys_pm_vx_capture(1u, PIANO_SYS_PM_VX_PA, PIANO_SYS_PM_VX_SIZE, fake_vx_rd32, &vx, &snap);
	assert(vx.reads == PIANO_SYS_PM_VX_WORDS);
	assert(snap.mapped && snap.valid && !snap.all_ff);
	assert(snap.nonzero_cnt == 2u && snap.ff_cnt == 1u);
	assert(snap.w0 == 0x12345678u && snap.w1 == 0u);
	(void)piano_sys_pm_vx_format(&snap, buf, sizeof(buf), PIANO_SYS_PM_VX_SYSCTL_SHOW);
	assert(strstr(buf, "ro@0xc320000(nz=2,ff=1,w0=0x12345678,w1=0x0,+0x0=0x12345678,+0x10=0xabcdef01)") != NULL);

	/* Bounded single-buffer format preserves closing ')' even when truncated. */
	char small[80];
	memset(small, 0, sizeof(small));
	(void)piano_sys_pm_vx_format(&snap, small, sizeof(small), PIANO_SYS_PM_VX_MAX_ACTIVE);
	assert(strlen(small) < sizeof(small));
	assert(small[strlen(small) - 1u] == ')');

	/* 16 full-width 0xdeadbeef active entries at worst-case 3-hex-digit offsets never truncate or drop ')'. */
	struct fake_vx full_vx;
	memset(&full_vx, 0, sizeof(full_vx));
	full_vx.words[0] = 0xdeadbeefu;
	full_vx.words[1] = 0xdeadbeefu;
	for (uint32_t i = 0u; i < 14u; i++) {
		full_vx.words[(0x3c8u / 4u) + i] = 0xdeadbeefu;
	}
	piano_sys_pm_vx_capture(1u, PIANO_SYS_PM_VX_PA, PIANO_SYS_PM_VX_SIZE, fake_vx_rd32, &full_vx, &snap);
	assert(snap.valid && snap.nonzero_cnt == 16u && snap.active_cnt == 16u);

	struct log_buf vx_lb;
	memset(&vx_lb, 0, sizeof(vx_lb));
	const uint32_t nlines = piano_sys_pm_vx_emit_log(&snap, "boot", log_emit, &vx_lb);
	assert(nlines == vx_lb.count && nlines >= 2u);
	for (uint32_t i = 0u; i < vx_lb.count; i++) {
		assert(strncmp(vx_lb.lines[i], "piano-vx: boot ", 15u) == 0);
		/* Including trailing '\n' strictly <= 220 B and < SERIAL_CONS_BUF_SIZE (256 B). */
		assert(strlen(vx_lb.lines[i]) + 1u <= 220u);
		assert(strlen(vx_lb.lines[i]) + 1u < 256u);
	}
	const char *last = vx_lb.lines[vx_lb.count - 1u];
	assert(last[strlen(last) - 1u] == ')');
	for (uint32_t i = 0u; i < 16u; i++) {
		char needle[32];
		snprintf(needle, sizeof(needle), "+0x%x=0xdeadbeef", snap.active[i].off);
		assert(log_contains(&vx_lb, needle));
	}

	/* Single-line states for off, all-ff, and zero active words. */
	struct piano_sys_pm_vx_snap s0;
	memset(&s0, 0, sizeof(s0));
	memset(&vx_lb, 0, sizeof(vx_lb));
	assert(piano_sys_pm_vx_emit_log(&s0, "boot", log_emit, &vx_lb) == 1u);
	assert(strcmp(vx_lb.lines[0], "piano-vx: boot off") == 0);

	memset(&vx_lb, 0, sizeof(vx_lb));
	struct fake_vx zero_vx;
	memset(&zero_vx, 0, sizeof(zero_vx));
	piano_sys_pm_vx_capture(1u, PIANO_SYS_PM_VX_PA, PIANO_SYS_PM_VX_SIZE, fake_vx_rd32, &zero_vx, &s0);
	assert(piano_sys_pm_vx_emit_log(&s0, "wake", log_emit, &vx_lb) == 1u);
	assert(strcmp(vx_lb.lines[0], "piano-vx: wake ro@0xc320000(nz=0,ff=0,w0=0x0,w1=0x0)") == 0);
	assert(strlen(vx_lb.lines[0]) + 1u <= 220u);

	/* Bounded single-buffer format on 16 full-width entries still ends with ')'. */
	(void)piano_sys_pm_vx_format(&snap, small, sizeof(small), PIANO_SYS_PM_VX_MAX_ACTIVE);
	assert(strlen(small) < sizeof(small));
	assert(small[strlen(small) - 1u] == ')');
}

struct fake_rtc {
	uint32_t seq_idx;
	uint8_t  v4[4][4];
	uint8_t  lsb[4];
	uint32_t n;
};

static int
fake_rtc_rd(void *ctx, uint8_t reg, uint8_t *val, unsigned len)
{
	struct fake_rtc *f = (struct fake_rtc *)ctx;
	assert(reg == PIANO_RTC_RDATA);
	if (len == 4u) {
		assert(f->seq_idx < f->n);
		memcpy(val, f->v4[f->seq_idx], 4u);
		return 0;
	}
	assert(len == 1u);
	val[0] = f->lsb[f->seq_idx++];
	return 0;
}

static void
test_rtc_carry_and_sdam_guard(void)
{
	/* Default cell 0x72..0x75 and free slots accepted. */
	assert(piano_rtc_sdam_offset_valid(PIANO_RTC_SDAM_OFFSET) == 1);
	assert(piano_rtc_sdam_offset_valid(0x40u) == 1);
	assert(piano_rtc_sdam_offset_valid(0x44u) == 1);
	assert(piano_rtc_sdam_offset_valid(0x4cu) == 1);
	assert(piano_rtc_sdam_offset_valid(0x59u) == 1);
	assert(piano_rtc_sdam_offset_valid(0x66u) == 1);
	assert(piano_rtc_sdam_offset_valid(0x7cu) == 1);

	/* Out-of-range rejected. */
	assert(piano_rtc_sdam_offset_valid(0x00u) == 0);
	assert(piano_rtc_sdam_offset_valid(0x3fu) == 0);
	assert(piano_rtc_sdam_offset_valid(0x7du) == 0);
	assert(piano_rtc_sdam_offset_valid(0xfcu) == 0);

	/* Collisions (exact and partial overlap) with reserved SDAM2 cells rejected. */
	static const uint32_t bad[] = {
		0x45u, 0x48u, 0x49u, 0x4au, 0x4bu,         /* restart@48 & Stage 0 0x4a..0x4b */
		0x4du, 0x50u, 0x54u, 0x55u, 0x57u, 0x58u,  /* s2idle 0x50..0x57 & wr_thermal-flag@58 */
		0x5fu, 0x62u, 0x65u,                       /* USB host trace 0x62..0x65 */
		0x6du, 0x70u, 0x71u,                       /* Stage 0 0x70..0x71 */
		0x73u, 0x76u, 0x7bu,                       /* alarm-log@76..0x7b */
	};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		assert(piano_rtc_sdam_offset_valid(bad[i]) == 0);
	}

	/* 3-attempt carry-verified read loop: succeed on 2nd attempt after carry tear. */
	struct fake_rtc r = {
		.n = 3u,
		.v4 = {
			{ 0xffu, 0x01u, 0x02u, 0x03u },
			{ 0x00u, 0x02u, 0x02u, 0x03u },
		},
		.lsb = { 0x00u, 0x00u },
	};
	uint32_t cnt = 0u;
	assert(piano_rtc_read_count(fake_rtc_rd, &r, &cnt) == 0);
	assert(cnt == 0x03020200u);
	assert(r.seq_idx == 2u);

	/* 3 consecutive carry tears fail closed. */
	struct fake_rtc torn = {
		.n = 3u,
		.v4 = {
			{ 0xffu, 0x00u, 0x00u, 0x00u },
			{ 0xffu, 0x00u, 0x00u, 0x00u },
			{ 0xffu, 0x00u, 0x00u, 0x00u },
		},
		.lsb = { 0x00u, 0x00u, 0x00u },
	};
	assert(piano_rtc_read_count(fake_rtc_rd, &torn, &cnt) == -1);
	assert(torn.seq_idx == 3u);
}

int
main(void)
{
	test_tcs8_fast_path_and_bcms();
	test_sys_pm_vx_default_off_and_ro();
	test_rtc_carry_and_sdam_guard();
	puts("test_piano_sm8635_s2idle_prep: PASS");
	return 0;
}
