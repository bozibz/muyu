/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Host unit tests for SM8635 opt-in boot-chain ACTIVE TCS + unused HLOS BCM withdrawal
 * and xo.lvl wake vote (local/muyu-sm8635-s2idle-bcm-all.patch).
 *
 * Build & run:
 *   cc -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion \
 *      -fsanitize=address,undefined -I<patched-arm64-dir> \
 *      tests/kernel/test_piano_s2idle_bcm_all.c -o /tmp/test_piano_s2idle_bcm_all \
 *      && /tmp/test_piano_s2idle_bcm_all
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "piano_rpmh.h"
#include "piano_s2idle_policy.h"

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

	/* version = 1, magic = { 0xdb, 0x30, 0x03, 0x0c } */
	buf[0] = 1u;
	buf[4] = 0xdbu;
	buf[5] = 0x30u;
	buf[6] = 0x03u;
	buf[7] = 0x0cu;

	/* Slot 0: SLV_BCM (5) */
	const uint16_t bcm_hdr_off = 0u;
	const uint16_t bcm_data_off = 0x400u;
	struct piano_cmddb_rsc_hdr r0 = {
		.slv_id = PIANO_CMD_DB_SLV_BCM,
		.header_offset = bcm_hdr_off,
		.data_offset = bcm_data_off,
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
		ent.len = 8u;
		ent.offset = (uint16_t)(i * 8u);
		memcpy(buf + base + bcm_hdr_off + i * sizeof(ent), &ent, sizeof(ent));
		buf[base + bcm_data_off + i * 8u + 6u] = bcms[i].vcd;
	}

	/* Slot 1: SLV_ARC (3) */
	const uint16_t arc_hdr_off = 0x600u;
	struct piano_cmddb_rsc_hdr r1 = {
		.slv_id = PIANO_CMD_DB_SLV_ARC,
		.header_offset = arc_hdr_off,
		.data_offset = 0x900u,
		.cnt = (uint16_t)n_arc,
		.version = 1u,
	};
	memcpy(buf + 8u + sizeof(struct piano_cmddb_rsc_hdr), &r1, sizeof(r1));

	for (size_t i = 0; i < n_arc; i++) {
		struct piano_cmddb_entry ent;
		memset(&ent, 0, sizeof(ent));
		size_t nl = strlen(arcs[i].name);
		assert(nl <= 8u);
		memcpy(ent.id, arcs[i].name, nl);
		ent.addr = arcs[i].addr;
		ent.len = 0u;
		ent.offset = 0u;
		memcpy(buf + base + arc_hdr_off + i * sizeof(ent), &ent, sizeof(ent));
	}

	return cap;
}

static const struct piano_rpmh_cache_entry *
find_entry(const struct piano_rpmh_cache *c, uint32_t addr)
{
	for (uint32_t i = 0; i < c->count; i++) {
		if (c->entries[i].addr == addr) {
			return &c->entries[i];
		}
	}
	return NULL;
}

static bool
plan_contains(const struct piano_rpmh_tcs_batch batches[2], uint32_t addr, uint32_t *data_out)
{
	for (uint32_t b = 0; b < 2u; b++) {
		for (uint32_t i = 0; i < batches[b].count; i++) {
			if (batches[b].cmds[i].addr == addr) {
				if (data_out != NULL) {
					*data_out = batches[b].cmds[i].data;
				}
				return true;
			}
		}
	}
	return false;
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

static bool
log_line_has_both(const struct log_buf *lb, const char *prefix, const char *needle)
{
	for (uint32_t i = 0; i < lb->count; i++) {
		if (strstr(lb->lines[i], prefix) != NULL && strstr(lb->lines[i], needle) != NULL) {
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
	const uint32_t aoff = piano_rpmh_tcs_cmd_off(tcs, cmd, PIANO_RSC_TCS_CMD_ADDR);
	const uint32_t doff = piano_rpmh_tcs_cmd_off(tcs, cmd, PIANO_RSC_TCS_CMD_DATA);
	r->words[aoff / 4u] = addr;
	r->words[doff / 4u] = data;
}

/* Representative SM8635 subset (18 cand BCMs - 11 present = 7 absent: CE0, CN1, CO0, LP0, MM0, SN2, SN3; MC4/SH5 reserved). */
static const struct test_cmddb_item kSm8635Bcms[] = {
	{ "CN0",  0x50000u, 0u },
	{ "MC0",  0x50010u, 1u },
	{ "QUP0", 0x50020u, 2u },
	{ "QUP1", 0x50030u, 2u },
	{ "SH0",  0x50040u, 1u },
	{ "SN0",  0x50050u, 0u },
	{ "SH1",  0x50060u, 1u },
	{ "ACV",  0x50070u, 3u },
	{ "MM1",  0x50080u, 4u },
	{ "SN4",  0x50090u, 5u },
	{ "IP0",  0x500a0u, 6u },
	{ "MC4",  0x500b0u, 7u },
	{ "XYZ0", 0x50100u, 8u }, /* extra SM8635-specific non-keepalive BCM */
};

static const struct test_cmddb_item kSm8635Arcs[] = {
	{ "cx.lvl",   0x30000u, 0u },
	{ "ebi.lvl",  0x30010u, 0u },
	{ "mmcx.lvl", 0x30020u, 0u },
	{ "lcx.lvl",  0x30030u, 0u },
	{ "lmx.lvl",  0x30040u, 0u },
	{ "xo.lvl",   0x30050u, 0u },
};

static const struct test_cmddb_item kSm8635ArcsNoXo[] = {
	{ "cx.lvl",   0x30000u, 0u },
	{ "mmcx.lvl", 0x30020u, 0u },
	{ "lcx.lvl",  0x30030u, 0u },
	{ "lmx.lvl",  0x30040u, 0u },
};

static void
test_default_zero_no_change(void)
{
	const struct piano_s2idle_gates d = PIANO_S2IDLE_GATES_DEFAULT;
	assert(d.bcm_all == 0u);
	assert(!piano_s2idle_bcm_all_allowed(0u));
	assert(!piano_s2idle_bcm_all_allowed(2u));
	assert(piano_s2idle_bcm_all_allowed(1u));

	uint8_t blob[4096];
	const size_t n = build_test_cmddb(blob, sizeof(blob),
	    kSm8635Bcms, sizeof(kSm8635Bcms) / sizeof(kSm8635Bcms[0]),
	    kSm8635Arcs, sizeof(kSm8635Arcs) / sizeof(kSm8635Arcs[0]));

	static struct piano_rpmh_cache c;
	memset(&c, 0, sizeof(c));
	assert(piano_rpmh_seed_from_cmddb(&c, blob, n));
	assert(!c.bcm_all_enabled);
	assert(!c.xo_wake_applied);
	assert(c.xo_addr == 0u);

	/* Unused non-keepalive HLOS BCMs are NOT added when bcm_all=0. */
	assert(find_entry(&c, 0x50070u) == NULL); /* ACV */
	assert(find_entry(&c, 0x50080u) == NULL); /* MM1 */
	assert(find_entry(&c, 0x50090u) == NULL); /* SN4 */
	assert(find_entry(&c, 0x50060u) == NULL); /* SH1 */
	assert(find_entry(&c, 0x50100u) == NULL); /* XYZ0 */

	/* xo.lvl keeps legacy wake_val=UINT32_MAX when bcm_all=0. */
	const struct piano_rpmh_cache_entry *xo = find_entry(&c, 0x30050u);
	assert(xo != NULL);
	assert(xo->wake_val == UINT32_MAX);
	assert(xo->sleep_val == 0u);

	/* Read-only ACTIVE TCS capture still works, but apply/seed are rejected when bcm_all=0. */
	static struct fake_rsc rsc;
	memset(&rsc, 0, sizeof(rsc));
	fake_rsc_set_cmd(&rsc, 0u, 0u, 0x50090u, PIANO_BCM_TCS_CMD(1u, 1u, 10u, 20u));
	const struct piano_rpmh_io ro_io = { .ctx = &rsc, .rd32 = fake_rsc_rd32, .wr32 = NULL, .delay_us = NULL };
	struct piano_rpmh_boot_active_cap cap;
	memset(&cap, 0, sizeof(cap));
	piano_rpmh_capture_active_words(&ro_io, 4u, &cap);
	assert(cap.captured);
	assert(cap.count == 1u);
	assert(piano_rpmh_apply_boot_active_words(&c, &cap) == 0u);
	assert(!piano_rpmh_seed_boot_word(&c, 0x50090u, PIANO_BCM_TCS_CMD(1u, 1u, 10u, 20u)));
	assert(find_entry(&c, 0x50090u) == NULL);
	assert(piano_rpmh_count_bcm_withdrawn(&c) == 0u);
	assert(piano_rpmh_count_bcm_boot_words(&c) == 0u);

	/* Legacy SLEEP TCS slot behavior stays intact when bcm_all=0. */
	piano_rpmh_seed_tcs_slot(&c, PIANO_RPMH_STATE_SLEEP, 0x30050u, 2u);
	xo = find_entry(&c, 0x30050u);
	assert(xo != NULL && xo->sleep_val == 2u);
}

static void
test_cmddb_filtering_and_absent_logging(void)
{
	uint8_t blob[4096];
	const size_t n = build_test_cmddb(blob, sizeof(blob),
	    kSm8635Bcms, sizeof(kSm8635Bcms) / sizeof(kSm8635Bcms[0]),
	    kSm8635Arcs, sizeof(kSm8635Arcs) / sizeof(kSm8635Arcs[0]));

	static struct piano_rpmh_cache c;
	memset(&c, 0, sizeof(c));
	assert(piano_rpmh_seed_from_cmddb_opts(&c, blob, n, true));
	assert(c.bcm_all_enabled);

	struct log_buf lb;
	memset(&lb, 0, sizeof(lb));
	piano_rpmh_emit_bcm_all_report(&c, log_emit, &lb);

	/* 18 candidates - 11 present (CN0,MC0,QUP0,QUP1,SH0,SN0,SH1,ACV,MM1,SN4,IP0) = 7 absent. */
	assert(c.bcm_all_absent_bcms == 7u);
	/* 11 ARC candidates - 6 present (cx,ebi,mmcx,lcx,lmx,xo) = 5 absent. */
	assert(c.bcm_all_absent_arcs == 5u);

	assert(log_contains(&lb, "skipped absent BCMs (7)"));
	assert(!log_line_has_both(&lb, "skipped absent BCMs", "SH5"));
	assert(!log_line_has_both(&lb, "skipped absent BCMs", "MC4"));
	assert(!log_line_has_both(&lb, "unused HLOS BCMs", "MC4"));
	assert(!log_line_has_both(&lb, "boot votes", "MC4"));
	assert(log_contains(&lb, "CE0"));
	assert(!log_contains(&lb, "QUP2"));
	assert(!log_contains(&lb, "UBW0"));
	assert(log_contains(&lb, "skipped absent ARCs (5)"));
	assert(!log_contains(&lb, "gmxc.lvl"));
	assert(!log_contains(&lb, "nsp2.lvl"));
	assert(log_contains(&lb, "all SLV_BCM (13)"));
	assert(log_contains(&lb, "XYZ0(0x50100)"));
	assert(log_contains(&lb, "MC4(0x500b0)"));
	assert(log_contains(&lb, "all SLV_ARC (6)"));
	assert(log_contains(&lb, "qphy.lvl absent"));
	assert(log_contains(&lb, "xo.lvl(0x30050) wake=3 sleep=0"));

	/* FAST_PATH TCS 7 reserved BCM MC4 must NOT be added to sleep withdrawal cache. */
	assert(find_entry(&c, 0x500b0u) == NULL);

	/* Present unused HLOS BCMs are seeded sleep_val=0, wake_val=UINT32_MAX. */
	const struct piano_rpmh_cache_entry *acv = find_entry(&c, 0x50070u);
	const struct piano_rpmh_cache_entry *mm1 = find_entry(&c, 0x50080u);
	assert(acv != NULL && acv->bcm_withdraw && acv->sleep_val == 0u && acv->wake_val == UINT32_MAX);
	assert(mm1 != NULL && mm1->bcm_withdraw && mm1->sleep_val == 0u && mm1->wake_val == UINT32_MAX);

	/* Test absent xo.lvl is skipped and logged rather than hardcoded. */
	const size_t n2 = build_test_cmddb(blob, sizeof(blob),
	    kSm8635Bcms, sizeof(kSm8635Bcms) / sizeof(kSm8635Bcms[0]),
	    kSm8635ArcsNoXo, sizeof(kSm8635ArcsNoXo) / sizeof(kSm8635ArcsNoXo[0]));
	memset(&c, 0, sizeof(c));
	memset(&lb, 0, sizeof(lb));
	assert(piano_rpmh_seed_from_cmddb_opts(&c, blob, n2, true));
	assert(!c.xo_wake_applied);
	assert(c.xo_addr == 0u);
	assert(find_entry(&c, 0x30050u) == NULL);
	piano_rpmh_emit_bcm_all_report(&c, log_emit, &lb);
	assert(c.bcm_all_absent_arcs == 7u);
	assert(log_contains(&lb, "xo.lvl absent in SM8635 cmd-db, skipped"));

	/* Invalid cmd-db fails cleanly without adding anything. */
	memset(&c, 0, sizeof(c));
	assert(!piano_rpmh_seed_from_cmddb_opts(&c, NULL, 0u, true));
	blob[4] = 0u;
	assert(!piano_rpmh_seed_from_cmddb_opts(&c, blob, n, true));
	assert(c.count == 0u);
}

static void
test_active_capture_mmcx_xo_and_handover(void)
{
	uint8_t blob[4096];
	const size_t n = build_test_cmddb(blob, sizeof(blob),
	    kSm8635Bcms, sizeof(kSm8635Bcms) / sizeof(kSm8635Bcms[0]),
	    kSm8635Arcs, sizeof(kSm8635Arcs) / sizeof(kSm8635Arcs[0]));

	static struct piano_rpmh_cache c;
	memset(&c, 0, sizeof(c));
	assert(piano_rpmh_seed_from_cmddb_opts(&c, blob, n, true));

	/* Fake DRV-2 with completed ACTIVE TCS transfers (CMD_ENABLE == 0). */
	static struct fake_rsc rsc;
	memset(&rsc, 0, sizeof(rsc));
	const uint32_t sn4_old = PIANO_BCM_TCS_CMD(1u, 1u, 1u, 2u);
	const uint32_t sn4_new = PIANO_BCM_TCS_CMD(1u, 1u, 12u, 34u);
	const uint32_t sh1_val = PIANO_BCM_TCS_CMD(0u, 1u, 4u, 4u);
	const uint32_t xyz_val = PIANO_BCM_TCS_CMD(1u, 1u, 3u, 5u);
	fake_rsc_set_cmd(&rsc, 0u, 0u, 0x50010u, PIANO_BCM_TCS_CMD(1u, 1u, 9u, 9u)); /* MC0 keepalive: skipped */
	fake_rsc_set_cmd(&rsc, 0u, 1u, 0x50090u, sn4_old);                           /* SN4 earlier slot */
	fake_rsc_set_cmd(&rsc, 1u, 0u, 0x50060u, sh1_val);                           /* SH1 */
	fake_rsc_set_cmd(&rsc, 1u, 1u, 0x50090u, sn4_new);                           /* SN4 later slot wins */
	fake_rsc_set_cmd(&rsc, 2u, 0u, 0x50100u, xyz_val);                           /* SM8635-specific non-keepalive */
	fake_rsc_set_cmd(&rsc, 2u, 1u, 0x30020u, 0x100u);                            /* mmcx.lvl ARC: ignored */
	fake_rsc_set_cmd(&rsc, 2u, 2u, 0x30050u, 0x1u);                              /* xo.lvl ARC: ignored */

	const struct piano_rpmh_io ro_io = { .ctx = &rsc, .rd32 = fake_rsc_rd32, .wr32 = NULL, .delay_us = NULL };
	struct piano_rpmh_boot_active_cap cap;
	memset(&cap, 0, sizeof(cap));
	piano_rpmh_capture_active_words(&ro_io, 4u, &cap);
	const uint32_t reads_after_first = rsc.reads;
	assert(cap.captured);
	assert(cap.count == 7u);
	/* Single-shot: second capture performs zero MMIO reads. */
	piano_rpmh_capture_active_words(&ro_io, 4u, &cap);
	assert(rsc.reads == reads_after_first);

	const uint32_t applied = piano_rpmh_apply_boot_active_words(&c, &cap);
	assert(applied == 4u); /* sn4_old, sh1_val, sn4_new, xyz_val */

	/* Stale boot-chain SLEEP TCS words for BCMs/ARCs must NOT be adopted under bcm_all=1. */
	piano_rpmh_seed_tcs_slot(&c, PIANO_RPMH_STATE_SLEEP, 0x50070u, 0x20001111u); /* ACV */
	piano_rpmh_seed_tcs_slot(&c, PIANO_RPMH_STATE_SLEEP, 0x30000u, 0x200u);      /* cx.lvl */
	/* Stale boot-chain WAKE/ACTIVE/SLEEP vote must NOT clobber xo.lvl wake=3, sleep=0. */
	piano_rpmh_seed_tcs_slot(&c, PIANO_RPMH_STATE_WAKE, 0x30050u, 1u);
	piano_rpmh_seed_tcs_slot(&c, PIANO_RPMH_STATE_SLEEP, 0x30050u, 2u);

	/* Preserve mmcx.lvl untouched (display/DPU/DSI). */
	piano_rpmh_preserve_mmcx_sleep(&c);

	const struct piano_rpmh_cache_entry *mc0 = find_entry(&c, 0x50010u);
	assert(mc0 != NULL && mc0->keepalive && !mc0->boot_word);
	assert(mc0->wake_val == PIANO_BCM_TCS_CMD(0u, 1u, 1u, 1u));
	assert(mc0->sleep_val == 0u);

	const struct piano_rpmh_cache_entry *sn4 = find_entry(&c, 0x50090u);
	assert(sn4 != NULL && sn4->boot_word && sn4->sleep_val == 0u);
	assert(sn4->wake_val == (sn4_new & ~PIANO_BCM_COMMIT_BIT));

	const struct piano_rpmh_cache_entry *xyz = find_entry(&c, 0x50100u);
	assert(xyz != NULL && xyz->boot_word && xyz->sleep_val == 0u);
	assert(xyz->wake_val == (xyz_val & ~PIANO_BCM_COMMIT_BIT));

	const struct piano_rpmh_cache_entry *mmcx = find_entry(&c, 0x30020u);
	assert(mmcx != NULL && !mmcx->arc_withdraw && mmcx->sleep_val == UINT32_MAX);

	const struct piano_rpmh_cache_entry *xo = find_entry(&c, 0x30050u);
	assert(xo != NULL && xo->arc_withdraw && xo->wake_val == 3u && xo->sleep_val == 0u);

	const struct piano_rpmh_cache_entry *acv = find_entry(&c, 0x50070u);
	assert(acv != NULL && acv->sleep_val == 0u && acv->wake_val == UINT32_MAX);

	/* Withdrawn non-keepalive BCMs: SH1, ACV, MM1, SN4, IP0, XYZ0 = 6 (MC4 reserved untouched). */
	assert(piano_rpmh_count_bcm_withdrawn(&c) == 6u);
	assert(piano_rpmh_count_bcm_boot_words(&c) == 3u);

	/* Verify flush plan BEFORE ADSP handover. */
	struct piano_rpmh_flush_plan plan;
	assert(piano_rpmh_plan_flush(&c, 16u, &plan) == KERN_SUCCESS);

	/* MC4 (dcvs_fp FAST_PATH TCS 7) must never be withdrawn to sleep_val=0 or woken. */
	assert(find_entry(&c, 0x500b0u) == NULL);
	assert(!plan_contains(plan.sleep, 0x500b0u, NULL));
	assert(!plan_contains(plan.wake, 0x500b0u, NULL));

	uint32_t d = 0u;
	/* Unused HLOS BCM ACV: SLEEP=0, absent from WAKE. */
	assert(plan_contains(plan.sleep, 0x50070u, &d) && (d & ~PIANO_BCM_COMMIT_BIT) == 0u);
	assert(!plan_contains(plan.wake, 0x50070u, NULL));
	/* Boot-word BCM SN4: SLEEP=0, WAKE restores boot word (COMMIT recalculated). */
	assert(plan_contains(plan.sleep, 0x50090u, &d) && (d & ~PIANO_BCM_COMMIT_BIT) == 0u);
	assert(plan_contains(plan.wake, 0x50090u, &d) && (d & ~PIANO_BCM_COMMIT_BIT) == (sn4_new & ~PIANO_BCM_COMMIT_BIT));
	/* mmcx.lvl preserved: absent from both SLEEP and WAKE. */
	assert(!plan_contains(plan.sleep, 0x30020u, NULL));
	assert(!plan_contains(plan.wake, 0x30020u, NULL));
	/* xo.lvl: SLEEP=0, WAKE=3. */
	assert(plan_contains(plan.sleep, 0x30050u, &d) && d == 0u);
	assert(plan_contains(plan.wake, 0x30050u, &d) && d == 3u);
	/* lcx.lvl / lmx.lvl gated on ADSP handover. */
	assert(!plan_contains(plan.sleep, 0x30030u, NULL));
	assert(!plan_contains(plan.sleep, 0x30040u, NULL));

	/* After ADSP handover: lcx.lvl / lmx.lvl withdraw to 0 asleep. */
	piano_rpmh_mark_adsp_handover(&c);
	assert(piano_rpmh_plan_flush(&c, 16u, &plan) == KERN_SUCCESS);
	assert(plan_contains(plan.sleep, 0x30030u, &d) && d == 0u);
	assert(plan_contains(plan.sleep, 0x30040u, &d) && d == 0u);
	assert(!plan_contains(plan.wake, 0x30030u, NULL));
	assert(!plan_contains(plan.wake, 0x30040u, NULL));
}

int
main(void)
{
	test_default_zero_no_change();
	test_cmddb_filtering_and_absent_logging();
	test_active_capture_mmcx_xo_and_handover();
	puts("test_piano_s2idle_bcm_all: PASS");
	return 0;
}
