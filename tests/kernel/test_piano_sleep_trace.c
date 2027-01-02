/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include "piano_sleep_trace.h"

struct sample {
	uint32_t w[8], reads, unstable;
};

static uint32_t
read_stat(void *ctx, uint32_t off)
{
	struct sample *s = ctx;
	assert(off < 32 && !(off & 3));
	s->reads++;
	if (s->unstable == off) return s->reads;
	return s->w[off / 4];
}

static uint32_t drv[PIANO_RPMH_DRV2_SIZE / 4], nreads;

static uint32_t
drv_read(uint32_t off)
{
	assert((off & 3) == 0 && off < sizeof(drv));
	assert(off == 0 || off == PIANO_RSC_DRV_PRNT_CHLD_CFG ||
	    off == 0x464 || off == 0x468 || (off >= 0x490 && off <= 0x4a0) ||
	    off == 0xd04 || off == 0xd40 || (off >= 0xd00 + 3 * 672 && off < 0xd00 + 7 * 672));
	nreads++;
	return drv[off / 4];
}

static void
channel_evidence(void)
{
	struct piano_channel_trace s;
	piano_channel_start(&s, NULL);
	assert(!s.valid && !s.samples);
	drv[0] = 0x20200;
	drv[3] = 0x80008000;
	piano_channel_start(&s, drv_read);
	assert(!s.valid && nreads == 2);
	drv[0] = 0x30200;
	drv[3] = 0x80007000;
	piano_channel_start(&s, drv_read);
	assert(!s.valid && nreads == 4);
	drv[3] = 0x80008000;
	const unsigned en = (0xd00 + 3 * 672 + 0x2c) / 4;
	const unsigned st = (0xd00 + 3 * 672 + 0x40) / 4;
	drv[en] = 3;
	drv[0x494/4] = 1;
	drv[st + 6] = 0x10101;
	piano_channel_start(&s, drv_read);
	assert(s.valid && s.entry.done == 1 && !s.rise && s.samples == 1);
	drv[0x494/4] = 3;
	drv[st] = 0x10101;
	piano_channel_sample(&s, drv_read, false);
	drv[0x494/4] = 1;
	drv[st] = 0;
	piano_channel_sample(&s, drv_read, true);
	assert(s.first.done == 3 && s.last.done == 1 && s.seen == 3 && s.rise == 2 && s.fall == 2);
	assert(s.samples == 3 && s.returns == 1 && !s.over && !s.invalid);
	assert(s.bank[0].new_issue == 1 && s.bank[0].new_complete == 1 && s.bank[0].complete == 2);
	drv[0x494/4] = 3;
	piano_channel_start(&s, drv_read);
	drv[st] = UINT32_MAX;
	for (unsigned i = 0; i != PIANO_CH_MAX_RETURNS; ++i) piano_channel_sample(&s, drv_read, false);
	assert(!s.rise && !s.fall && s.bank[0].bad == 1 && !s.bank[0].new_complete);
	unsigned before = nreads;
	piano_channel_sample(&s, drv_read, false);
	assert(nreads == before && s.over == 1);
	drv[en] = 1;
	piano_channel_sample(&s, drv_read, true);
	assert(nreads > before && s.bank[0].changed == 2);
	drv[0x494/4] = UINT32_MAX;
	piano_channel_start(&s, drv_read);
	assert(!s.valid && s.invalid && !s.rise);
	drv[0x494/4] = 0;
	drv[en] = 0x10000;
	piano_channel_start(&s, drv_read);
	assert(!s.valid && s.invalid);
}

static uint32_t
fp_read(uint32_t off)
{
	assert(!(off & 3u) && off < sizeof(drv));
	assert(off == 0 || off == 12 || (off >= 0xd00 + 7 * 672 && off < 0xd00 + 8 * 672));
	return drv[off / 4];
}

static void
fast_path_observation(void)
{
	struct piano_rpmh_cache c = {0};
	struct piano_rpmh_boot_active_cap boot = {.captured = true};
	memset(drv, 0, sizeof(drv));
	drv[0] = 0x30200;
	drv[3] = 0x800c8104;
	drv[piano_rpmh_tcs_off(7, PIANO_RSC_TCS_STATUS)/4] = 1;
	c.names[0] = (struct piano_rpmh_name){0x50090u, 5, "MC4"};
	c.names[1] = (struct piano_rpmh_name){0x50094u, 5, "SH5"};
	c.bcms[0] = (struct piano_rpmh_bcm_meta){0x50090u, 0, false, true};
	c.bcms[1] = (struct piano_rpmh_bcm_meta){0x50094u, 1, false, true};
	c.bcm_count = 2;
	c.name_count = 2;
	struct piano_fp_state p = piano_fp_observe(&c, &boot, fp_read);
	assert(p.resolved && p.idle && p.addr[0] == 0x50090 && p.addr[1] == 0x50094);
	assert(!piano_fp_observe(&c, &boot, NULL).idle);
	for (unsigned i = 0; i < 8; ++i) {
		struct piano_rpmh_cache bad = c;
		struct piano_rpmh_boot_active_cap b = boot;
		switch (i) {
		case 0: bad.bcm_count = 1; break;
		case 1: bad.names[1] = bad.names[0]; break;
		case 2: bad.names[1].addr = 0x50090; break;
		case 3: bad.bcms[1].fastpath_reserved = false; break;
		case 4: b.captured = false; break;
		case 5: b.count = 1; b.words[0].tcs = 7; break;
		case 6: b.count = 1; b.words[0].addr = 0x50094; break;
		case 7: bad.count = 1; bad.entries[0].addr = 0x50090; break;
		}
		assert(!piano_fp_observe(&bad, &b, fp_read).idle);
	}
	drv[piano_rpmh_tcs_cmd_off(7, 15, PIANO_RSC_TCS_CMD_ADDR)/4] = 0x50090;
	p = piano_fp_observe(&c, &boot, fp_read);
	assert(!p.idle && p.words == 0x8000);
}

static void
adsp_resources(void)
{
	uint32_t ram[64] = {0}, header = 0;
	struct piano_dsp_row r = {0};
	struct piano_dsp_map map = { .clients = 4 };
	ram[1] = 3;
	ram[4] = 2;
	ram[5] = 8;
	ram[16] = 0x10080001u;
	ram[18] = 0x20240002u;
	ram[19] = 300000u;
	ram[20] = 138000000u;
	ram[22] = 900000000u;
	map.event = piano_dsp_event(ram, sizeof(ram), 64, 44, &map.header);
	assert(map.event == 76 && map.header == ram[18]);
	piano_dsp_record(ram, sizeof(ram), &map, &r, 17);
	assert(r.tick == 17 && r.active_valid && r.q6_valid);
	assert(r.active[3] == 2 && r.active[4] == 8 && r.q6[1] == 138000000 && r.q6[3] == 900000000);
	assert(!piano_dsp_event(ram, sizeof(ram), 64, 43, &header) && !header);
	assert(!piano_dsp_event(ram, sizeof(ram), UINT32_MAX - 3u, 44, &header));
	assert(!piano_dsp_event(ram, sizeof(ram), 63, 44, &header));
	assert(!piano_dsp_event(NULL, sizeof(ram), 64, 44, &header));
	for (uint32_t i = 0; i < 36; ++i) {
		ram[18] = 0x20000001u | (i << 16);
		assert(!piano_dsp_event(ram, sizeof(ram), 64, 44, &header));
	}
	piano_dsp_record(ram, sizeof(ram), &map, &r, 21);
	assert(r.active_valid && !r.q6_valid);
	ram[16] = 0;
	assert(!piano_dsp_event(ram, sizeof(ram), 64, 44, &header));
	memset(ram, 0xff, sizeof(ram));
	ram[18] = map.header;
	piano_dsp_record(ram, sizeof(ram), &map, &r, 22);
	assert(!r.active_valid && !r.q6_valid);
	assert(!piano_dsp_stable(ram, sizeof(ram), 4, r.active, 14));
}

int main(void)
{
	channel_evidence();
	adsp_resources();
	fast_path_observation();
	struct sample s = {{1, 3, 10, 0, 12, 0, 2345, 1}, 0, UINT32_MAX};
	struct piano_raw_stat raw = piano_trace_read_stat(read_stat, &s, 0, 32);
	assert(raw.valid && raw.count == 3 && raw.accumulated == (1ULL << 32) + 2345);
	assert(s.reads == 16);
	assert(!piano_trace_read_stat(NULL, NULL, 0, 32).valid);
	assert(!piano_trace_read_stat(read_stat, &s, 1, 64).valid);
	assert(!piano_trace_read_stat(read_stat, &s, UINT32_MAX - 3, 32).valid);
	assert(!piano_trace_read_stat(read_stat, &s, 0, 31).valid);
	assert(s.reads == 16);
	for (unsigned i = 0; i < 8; ++i) {
		s.reads = 0;
		s.unstable = 4 * i;
		assert(!piano_trace_read_stat(read_stat, &s, 0, 32).valid);
		assert(s.reads <= 48);
	}
	s.unstable = UINT32_MAX;
	s.w[1] = UINT32_MAX;
	assert(!piano_trace_read_stat(read_stat, &s, 0, 32).valid);

	struct piano_bank_sample pre = {0}, post = {0};
	pre.enable = 0xff;
	post.enable = 0x17f;
	for (unsigned i = 0; i < 9; i++) {
		pre.cmd[i] = (struct piano_cmd_sample){0x10008, 0x30000 + 16*i, 0, 0};
		post.cmd[i] = pre.cmd[i];
		post.cmd[i].status = 0x10100;
	}
	pre.cmd[1].status = 0x10100; /* stale */
	pre.cmd[2].status = 0x10000; /* old completion, new issued */
	pre.cmd[3].data = 2;
	post.cmd[4].addr = 0x30060;
	post.cmd[5].msg = 0x10108;
	post.cmd[6].status = UINT32_MAX;
	struct piano_bank_delta diff = piano_bank_compare(&pre, &post);
	assert(diff.comparable == 7 && diff.issued == 5 && diff.complete == 1);
	assert(diff.retained == 6 && diff.uncertain == 0x1fe);
	post.enable = UINT32_MAX;
	diff = piano_bank_compare(&pre, &post);
	assert(!diff.comparable && !diff.complete && diff.uncertain == UINT32_MAX);
	puts("paired sleep counters and command status edges passed");
}
