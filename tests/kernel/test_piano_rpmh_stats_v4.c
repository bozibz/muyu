/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Host unit tests for SM8635 rpmh-stats-v4 dynamic SRAM record discovery,
 * bounds checking, cache/rescan logic, deltas, and formatting
 * (local/muyu-sm8635-rpmh-stats-v4.patch).
 *
 * Build & run:
 *   cc -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion \
 *      -fsanitize=address,undefined -I<patched-arm64-dir> \
 *      tests/kernel/test_piano_rpmh_stats_v4.c -o /tmp/test_piano_rpmh_stats_v4 \
 *      && /tmp/test_piano_rpmh_stats_v4
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "piano_rpmh_stats.h"

struct mock_sram {
	uint8_t  mem[PIANO_RPMH_STATS_SIZE];
	uint32_t size;
	uint32_t read_calls;
	bool     inject_hi_tear_once;
	uint32_t tear_off;
	bool     tore;
};

static uint32_t
mock_rd32(void *ctx, uint32_t off)
{
	struct mock_sram *s = (struct mock_sram *)ctx;
	assert(s != NULL);
	assert((off & 3u) == 0u);
	assert(s->size <= sizeof(s->mem));
	assert(off <= s->size - 4u);
	s->read_calls++;

	uint32_t v = 0u;
	memcpy(&v, s->mem + off, sizeof(v));
	if (s->inject_hi_tear_once && !s->tore && off == s->tear_off + 4u) {
		s->tore = true;
		return v ^ 1u;
	}
	return v;
}

static void
put_u32_le(struct mock_sram *s, uint32_t off, uint32_t v)
{
	assert((off & 3u) == 0u);
	assert(off + 4u <= s->size);
	memcpy(s->mem + off, &v, sizeof(v));
}

static void
put_u64_le(struct mock_sram *s, uint32_t off, uint64_t v)
{
	put_u32_le(s, off, (uint32_t)(v & 0xFFFFFFFFULL));
	put_u32_le(s, off + 4u, (uint32_t)(v >> 32));
}

static void
write_rec(struct mock_sram *s, uint32_t off, uint32_t tag, uint32_t count,
    uint64_t entered, uint64_t exited, uint64_t acc)
{
	put_u32_le(s, off + 0u, tag);
	put_u32_le(s, off + 4u, count);
	put_u64_le(s, off + 8u, entered);
	put_u64_le(s, off + 16u, exited);
	put_u64_le(s, off + 24u, acc);
}

static void
test_legacy_sm8750_0x48_layout(void)
{
	struct mock_sram s = { .size = PIANO_RPMH_STATS_SIZE };
	write_rec(&s, 0x48u, PIANO_RPMH_STATS_TAG_AOSD, 12u, 100ULL, 200ULL, 4500ULL * 19200ULL);
	write_rec(&s, 0x68u, PIANO_RPMH_STATS_TAG_CXSD, 8u, 300ULL, 400ULL, 3250ULL * 19200ULL);
	write_rec(&s, 0x88u, PIANO_RPMH_STATS_TAG_DDR_SP, 6u, 500ULL, 600ULL, 2000ULL * 19200ULL);

	struct piano_rpmh_stats_cache cache = { 0 };
	struct piano_rpmh_stats_snap snap;
	assert(piano_rpmh_stats_read(mock_rd32, &s, s.size, &cache, &snap) == 3u);
	assert(snap.mapped && snap.all_found && snap.found_count == 3u);
	assert(snap.rec[0].offset == 0x48u && snap.rec[0].count == 12u);
	assert(snap.rec[1].offset == 0x68u && snap.rec[1].count == 8u);
	assert(snap.rec[2].offset == 0x88u && snap.rec[2].count == 6u);

	char line[160];
	size_t n = piano_rpmh_stats_format(&snap, line, sizeof(line));
	assert(n == strlen(line));
	assert(strcmp(line,
	    "aosd 12 entries 4.500 s, cxsd 8 entries 3.250 s, ddr 6 entries 2.000 s [@0x48/0x68/0x88]") == 0);

	/* Second read hits cache without full 256-word scan. */
	s.read_calls = 0u;
	assert(piano_rpmh_stats_read(mock_rd32, &s, s.size, &cache, &snap) == 3u);
	assert(s.read_calls <= 36u);
}

static void
test_alt_sm8635_v4_offsets_and_strides(void)
{
	const struct {
		uint32_t aosd_off;
		uint32_t cxsd_off;
		uint32_t ddr_off;
		uint32_t ddr_tag;
		const char *expect_suffix;
	} layouts[] = {
		{ 0x00u, 0x20u, 0x40u, PIANO_RPMH_STATS_TAG_DDR_SP,  "[@0x00/0x20/0x40]" },
		{ 0x00u, 0x24u, 0x48u, PIANO_RPMH_STATS_TAG_DDR_NUL, "[@0x00/0x24/0x48]" },
		{ 0x18u, 0x40u, 0x68u, PIANO_RPMH_STATS_TAG_DDR_SP,  "[@0x18/0x40/0x68]" },
		{ 0x30u, 0x60u, 0x90u, PIANO_RPMH_STATS_TAG_DDR_NUL, "[@0x30/0x60/0x90]" },
		/* Reversed order and large arbitrary gaps. */
		{ 0x3e0u, 0x100u, 0x18u, PIANO_RPMH_STATS_TAG_DDR_SP, "[@0x3e0/0x100/0x18]" },
		/* 36-byte stride with client_votes word between records. */
		{ 0x60u, 0x84u, 0xa8u, PIANO_RPMH_STATS_TAG_DDR_SP,  "[@0x60/0x84/0xa8]" },
	};

	for (size_t i = 0; i < sizeof(layouts) / sizeof(layouts[0]); i++) {
		struct mock_sram s = { .size = PIANO_RPMH_STATS_SIZE };
		/* Seed noise header bytes at 0x00..0x17 if free. */
		if (layouts[i].aosd_off >= 0x18u && layouts[i].cxsd_off >= 0x18u && layouts[i].ddr_off >= 0x18u) {
			put_u32_le(&s, 0x00u, 0x00000004u); /* version 4 */
			put_u32_le(&s, 0x04u, 0x00000003u); /* 3 records */
			put_u32_le(&s, 0x08u, 0x54534154u);
		}
		write_rec(&s, layouts[i].aosd_off, PIANO_RPMH_STATS_TAG_AOSD, 1u + (uint32_t)i, 1ULL, 2ULL, 123ULL * 19200ULL);
		write_rec(&s, layouts[i].cxsd_off, PIANO_RPMH_STATS_TAG_CXSD, 2u + (uint32_t)i, 3ULL, 4ULL, 1005ULL * 19200ULL);
		write_rec(&s, layouts[i].ddr_off, layouts[i].ddr_tag, 3u + (uint32_t)i, 5ULL, 6ULL, 9999ULL * 19200ULL);

		struct piano_rpmh_stats_cache cache = { 0 };
		struct piano_rpmh_stats_snap snap;
		assert(piano_rpmh_stats_read(mock_rd32, &s, s.size, &cache, &snap) == 3u);
		assert(snap.rec[0].offset == layouts[i].aosd_off);
		assert(snap.rec[1].offset == layouts[i].cxsd_off);
		assert(snap.rec[2].offset == layouts[i].ddr_off);

		char line[160];
		(void)piano_rpmh_stats_format(&snap, line, sizeof(line));
		assert(strstr(line, layouts[i].expect_suffix) != NULL);

		uint32_t counts[3] = { 0u, 0u, 0u };
		piano_rpmh_stats_read_counts(mock_rd32, &s, s.size, &cache, counts);
		assert(counts[0] == 1u + (uint32_t)i);
		assert(counts[1] == 2u + (uint32_t)i);
		assert(counts[2] == 3u + (uint32_t)i);
	}
}

static void
test_zero_unclocked_missing_and_truncated_tail(void)
{
	/* All-zero SRAM. */
	{
		struct mock_sram s = { .size = PIANO_RPMH_STATS_SIZE };
		struct piano_rpmh_stats_cache cache = { 0 };
		struct piano_rpmh_stats_snap snap;
		assert(piano_rpmh_stats_read(mock_rd32, &s, s.size, &cache, &snap) == 0u);
		assert(snap.mapped && !snap.all_found && snap.found_count == 0u);
		char line[160];
		(void)piano_rpmh_stats_format(&snap, line, sizeof(line));
		assert(strcmp(line, "aosd 0 entries 0.000 s, cxsd 0 entries 0.000 s, ddr 0 entries 0.000 s [@-/-/-]") == 0);
	}

	/* All-0xffffffff unclocked SRAM. */
	{
		struct mock_sram s = { .size = PIANO_RPMH_STATS_SIZE };
		memset(s.mem, 0xFF, sizeof(s.mem));
		struct piano_rpmh_stats_cache cache = { 0 };
		struct piano_rpmh_stats_snap snap;
		assert(piano_rpmh_stats_read(mock_rd32, &s, s.size, &cache, &snap) == 0u);
		assert(snap.found_count == 0u);
	}

	/* Truncated tags near 0x3f8 / 0x3fc / 0x3e4 must be ignored without OOB read. */
	{
		struct mock_sram s = { .size = PIANO_RPMH_STATS_SIZE };
		put_u32_le(&s, 0x3e4u, PIANO_RPMH_STATS_TAG_AOSD); /* only 28 bytes left */
		put_u32_le(&s, 0x3f8u, PIANO_RPMH_STATS_TAG_CXSD); /* only 8 bytes left */
		put_u32_le(&s, 0x3fcu, PIANO_RPMH_STATS_TAG_DDR_SP); /* only 4 bytes left */
		struct piano_rpmh_stats_cache cache = { 0 };
		struct piano_rpmh_stats_snap snap;
		assert(piano_rpmh_stats_read(mock_rd32, &s, s.size, &cache, &snap) == 0u);

		/* Exact fitting record at 0x3e0 (0x3e0 + 0x20 == 0x400) MUST be discovered. */
		write_rec(&s, 0x3e0u, PIANO_RPMH_STATS_TAG_AOSD, 7u, 10ULL, 20ULL, 1000ULL * 19200ULL);
		assert(piano_rpmh_stats_read(mock_rd32, &s, s.size, &cache, &snap) == 1u);
		assert(snap.rec[0].found && snap.rec[0].offset == 0x3e0u && snap.rec[0].count == 7u);
		assert(!snap.rec[1].found && !snap.rec[2].found);

		char line[160];
		(void)piano_rpmh_stats_format(&snap, line, sizeof(line));
		assert(strcmp(line, "aosd 7 entries 1.000 s, cxsd 0 entries 0.000 s, ddr 0 entries 0.000 s [@0x3e0/-/-]") == 0);
	}

	/* Degenerate window sizes. */
	{
		struct mock_sram s = { .size = 31u };
		struct piano_rpmh_stats_cache cache = { 0 };
		struct piano_rpmh_stats_snap snap;
		assert(piano_rpmh_stats_read(mock_rd32, &s, 0u, &cache, &snap) == 0u);
		assert(!snap.mapped);
		assert(piano_rpmh_stats_read(mock_rd32, &s, 4u, &cache, &snap) == 0u);
		assert(piano_rpmh_stats_read(mock_rd32, &s, 31u, &cache, &snap) == 0u);
		assert(piano_rpmh_stats_read(NULL, NULL, PIANO_RPMH_STATS_SIZE, &cache, &snap) == 0u);
	}
}

static void
test_false_positive_rejection_and_rescan(void)
{
	struct mock_sram s = { .size = PIANO_RPMH_STATS_SIZE };

	/* Reject "ddrX" (only "ddr " and "ddr\0" allowed). */
	write_rec(&s, 0x00u, 0x58726464u /* "ddrX" */, 99u, 1ULL, 2ULL, 3ULL);
	/* Reject bogus "aosd" with count == 0xffffffff. */
	write_rec(&s, 0x20u, PIANO_RPMH_STATS_TAG_AOSD, 0xFFFFFFFFu, 0ULL, 0ULL, 0ULL);
	/* Reject bogus "cxsd" with all-0xffffffff timestamps. */
	write_rec(&s, 0x40u, PIANO_RPMH_STATS_TAG_CXSD, 1u,
	    0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL);

	/* Valid "aosd" whose payload embeds "cxsd" tag value must NOT match fake cxsd inside payload. */
	write_rec(&s, 0x80u, PIANO_RPMH_STATS_TAG_AOSD, 3u,
	    PIANO_RPMH_STATS_TAG_CXSD, 0ULL, 500ULL * 19200ULL);
	/* Real "cxsd" placed later at 0xc0. */
	write_rec(&s, 0xc0u, PIANO_RPMH_STATS_TAG_CXSD, 4u, 10ULL, 20ULL, 250ULL * 19200ULL);

	struct piano_rpmh_stats_cache cache = { 0 };
	struct piano_rpmh_stats_snap snap;
	assert(piano_rpmh_stats_read(mock_rd32, &s, s.size, &cache, &snap) == 2u);
	assert(snap.rec[0].found && snap.rec[0].offset == 0x80u && snap.rec[0].count == 3u);
	assert(snap.rec[1].found && snap.rec[1].offset == 0xc0u && snap.rec[1].count == 4u);
	assert(!snap.rec[2].found);

	/* Late-appearing "ddr " gets discovered by re-scan while keeping cached offsets. */
	write_rec(&s, 0x120u, PIANO_RPMH_STATS_TAG_DDR_SP, 5u, 30ULL, 40ULL, 750ULL * 19200ULL);
	assert(piano_rpmh_stats_read(mock_rd32, &s, s.size, &cache, &snap) == 3u);
	assert(snap.all_found);
	assert(snap.rec[0].offset == 0x80u);
	assert(snap.rec[1].offset == 0xc0u);
	assert(snap.rec[2].offset == 0x120u && snap.rec[2].count == 5u);

	/* Invalidate cached "ddr " slot -> re-scan finds relocated offset 0x200. */
	put_u32_le(&s, 0x120u, 0u);
	write_rec(&s, 0x200u, PIANO_RPMH_STATS_TAG_DDR_NUL, 9u, 50ULL, 60ULL, 1000ULL * 19200ULL);
	assert(piano_rpmh_stats_read(mock_rd32, &s, s.size, &cache, &snap) == 3u);
	assert(snap.rec[2].offset == 0x200u && snap.rec[2].count == 9u);
}

static void
test_deltas_ticks_and_tear_retry(void)
{
	struct mock_sram s = { .size = PIANO_RPMH_STATS_SIZE };
	write_rec(&s, 0x10u, PIANO_RPMH_STATS_TAG_AOSD, 2u, 100ULL, 200ULL, 1500ULL * 19200ULL + 19199ULL);
	write_rec(&s, 0x30u, PIANO_RPMH_STATS_TAG_CXSD, 10u, 300ULL, 400ULL, (1ULL << 32) + 500ULL);
	write_rec(&s, 0x50u, PIANO_RPMH_STATS_TAG_DDR_SP, 4u, 500ULL, 600ULL, 123456ULL * 19200ULL);

	struct piano_rpmh_stats_cache cache = { 0 };
	struct piano_rpmh_stats_snap before, after;

	/* Inject one hi-word tear on cxsd.accumulated to verify retry reads true 64-bit value. */
	s.inject_hi_tear_once = true;
	s.tear_off = 0x30u + 24u;
	s.tore = false;
	assert(piano_rpmh_stats_read(mock_rd32, &s, s.size, &cache, &before) == 3u);
	assert(s.tore);
	assert(before.rec[1].accumulated == ((1ULL << 32) + 500ULL));

	/* Advance counters & accumulated ticks (including 19.2 MHz -> sec.ms check). */
	write_rec(&s, 0x10u, PIANO_RPMH_STATS_TAG_AOSD, 5u, 1000ULL, 2000ULL, 16500ULL * 19200ULL);
	write_rec(&s, 0x30u, PIANO_RPMH_STATS_TAG_CXSD, 12u, 3000ULL, 4000ULL, (1ULL << 32) + 500ULL + 14000ULL * 19200ULL);
	write_rec(&s, 0x50u, PIANO_RPMH_STATS_TAG_DDR_SP, 7u, 5000ULL, 6000ULL, 138456ULL * 19200ULL);

	assert(piano_rpmh_stats_read(mock_rd32, &s, s.size, &cache, &after) == 3u);
	uint32_t d_cnt[3];
	uint64_t d_acc[3];
	piano_rpmh_stats_delta(&before, &after, d_cnt, d_acc);
	assert(d_cnt[0] == 3u && d_cnt[1] == 2u && d_cnt[2] == 3u);
	assert(d_acc[0] == 15000ULL * 19200ULL - 19199ULL);
	assert(d_acc[1] == 14000ULL * 19200ULL);
	assert(d_acc[2] == 15000ULL * 19200ULL);

	char line[160];
	(void)piano_rpmh_stats_format(&after, line, sizeof(line));
	assert(strcmp(line,
	    "aosd 5 entries 16.500 s, cxsd 12 entries 237.696 s, ddr 7 entries 138.456 s [@0x10/0x30/0x50]") == 0);

	/* Formatting edge cases: NULL snap, tiny buffers, NUL termination. */
	assert(piano_rpmh_stats_format(NULL, line, sizeof(line)) == strlen("not mapped"));
	assert(strcmp(line, "not mapped") == 0);
	assert(piano_rpmh_stats_format(&after, line, 0u) == 0u);
	char tiny[16];
	size_t tn = piano_rpmh_stats_format(&after, tiny, sizeof(tiny));
	assert(tn == 15u && tiny[15] == '\0');
	char one[1] = { 'X' };
	assert(piano_rpmh_stats_format(&after, one, 1u) == 0u && one[0] == '\0');
}

int
main(void)
{
	test_legacy_sm8750_0x48_layout();
	test_alt_sm8635_v4_offsets_and_strides();
	test_zero_unclocked_missing_and_truncated_tail();
	test_false_positive_rejection_and_rescan();
	test_deltas_ticks_and_tear_retry();
	puts("test_piano_rpmh_stats_v4: PASS");
	return 0;
}
