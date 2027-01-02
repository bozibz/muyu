/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "piano_rpmh.h"

struct output {
	unsigned lines;
	char text[2048];
};

static void
collect(void *ctx, const char *line)
{
	struct output *out = ctx;
	size_t len = strlen(line);
	assert(len <= PIANO_PRINTF_LINE_MAX);
	assert(strlen(out->text) + len + 2 <= sizeof(out->text));
	strcat(out->text, line);
	strcat(out->text, "\n");
	++out->lines;
}

static void
reject(const struct piano_ddr_stats_snap *before, const struct piano_ddr_stats_snap *after)
{
	struct output out = {0};
	piano_ddr_stats_format_delta(before, after, 12, collect, &out);
	assert(out.lines == 1);
	assert(strstr(out.text, "piano-rpmh: suspend 12 delta ddr-stats: unavailable (") == out.text);
	assert(!strchr(out.text, '+'));
}

int
main(void)
{
	const uint32_t freq = (800u << 16) | (PIANO_DDR_STATS_TYPE_FREQ << 8);
	const struct piano_ddr_stats_snap base = {
		.valid = true, .magic = PIANO_DDR_STATS_MAGIC, .count = 2,
		.entries = { {0xd4, 8, 100}, {freq, 6, 500} },
	};
	struct piano_ddr_stats_snap wake = base;
	struct output out = {0};
	piano_ddr_stats_format_delta(&base, &wake, 12, collect, &out);
	assert(!strcmp(out.text, "piano-rpmh: suspend 12 delta ddr-stats: lpm0xd4:+0\n"));

	/* Reordering is legal. Do not truncate duration deltas to 32 bits. */
	wake.entries[0] = (struct piano_ddr_stats_entry){freq, 9, 505};
	wake.entries[1] = (struct piano_ddr_stats_entry){0xd4, 8, 4294967397ULL};
	out = (struct output){0};
	piano_ddr_stats_format_delta(&base, &wake, 12, collect, &out);
	assert(!strcmp(out.text, "piano-rpmh: suspend 12 delta ddr-stats: 800MHz:+3/+5t lpm0xd4:+0/+4294967297t\n"));

	wake = base;
	wake.entries[1].name = 0xd3;
	reject(&base, &wake);
	wake.entries[1].name = 0xd4;
	reject(&base, &wake);
	reject(&wake, &base);
	reject(&wake, &wake);
	wake.count = 1;
	reject(&base, &wake);
	reject(&wake, &base);
	wake.count = 0;
	reject(&wake, &wake);
	wake.count = PIANO_DDR_STATS_MAX_MODES + 1;
	reject(&wake, &wake);
	wake = base;
	wake.entries[0].count = 0;
	reject(&base, &wake);
	wake = base;
	--wake.entries[1].duration;
	reject(&base, &wake);
	wake.valid = false;
	reject(&base, &wake);
	reject(NULL, &base);

	/* A bad last row must invalidate the window before the first chunk. */
	struct piano_ddr_stats_snap many = base;
	many.count = PIANO_DDR_STATS_MAX_MODES;
	for (uint32_t i = 0; i < many.count; ++i) {
		many.entries[i] = (struct piano_ddr_stats_entry){i, 1, 1};
	}
	wake = many;
	for (uint32_t i = 0; i < wake.count; ++i) {
		wake.entries[i].count = UINT32_MAX;
		wake.entries[i].duration = UINT64_MAX;
	}
	out = (struct output){0};
	piano_ddr_stats_format_delta(&many, &wake, 12, collect, &out);
	assert(out.lines > 1 && strstr(out.text, "+4294967294/+18446744073709551614t"));
	wake.entries[wake.count - 1].count = 0;
	reject(&many, &wake);
	puts("DDR modes: reordered, missing, duplicate, reset and multi-line cases passed");
}
