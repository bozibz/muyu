// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Host unit tests for osfmk/kern/muyu_kfeat.h (extracted from
 * kernel/patches/xnu-12377.121.6/local/muyu-kfeat-registry.patch).
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "muyu_kfeat.h"

static void
test_defaults_and_masking(void)
{
	assert(MUYU_KFEAT_KNOWN_MASK == 0x01FFu);
	assert(MUYU_KFEAT_DEFAULT == 0x003Fu);
	assert(MUYU_KFEAT_WINW_EQUIV == 0x0000u);

	assert(muyu_kfeat_sanitize(0xFFFFFFFFu) == 0x01FFu);
	assert(muyu_kfeat_sanitize(0x0200u) == 0x0000u);
	assert(muyu_kfeat_sanitize(0xF105u) == 0x0105u);

	assert(muyu_kfeat_is_enabled(MUYU_KFEAT_DEFAULT, MUYU_KFEAT_TIMEBASE_FASTTRAP));
	assert(muyu_kfeat_is_enabled(MUYU_KFEAT_DEFAULT, MUYU_KFEAT_TIMEBASE_NODIV));
	assert(muyu_kfeat_is_enabled(MUYU_KFEAT_DEFAULT, MUYU_KFEAT_KTRACE_BG_BLOCK));
	assert(muyu_kfeat_is_enabled(MUYU_KFEAT_DEFAULT, MUYU_KFEAT_CONN_TG_ISOLATION));
	assert(muyu_kfeat_is_enabled(MUYU_KFEAT_DEFAULT, MUYU_KFEAT_LOCATIOND_FIX));
	assert(muyu_kfeat_is_enabled(MUYU_KFEAT_DEFAULT, MUYU_KFEAT_GPU_CACHE_VIEW));
	/* Pure telemetry bits 6/7/8 default OFF; still opt-in via muyu-kfeat. */
	assert(!muyu_kfeat_is_enabled(MUYU_KFEAT_DEFAULT, MUYU_KFEAT_CS_NATIVE4K_STATS));
	assert(!muyu_kfeat_is_enabled(MUYU_KFEAT_DEFAULT, MUYU_KFEAT_WORK_INTERVAL_STATS));
	assert(!muyu_kfeat_is_enabled(MUYU_KFEAT_DEFAULT, MUYU_KFEAT_TIMEBASE_TRAP_COUNT));
	assert(muyu_kfeat_is_enabled(MUYU_KFEAT_KNOWN_MASK, MUYU_KFEAT_CS_NATIVE4K_STATS));
	assert(muyu_kfeat_is_enabled(MUYU_KFEAT_KNOWN_MASK, MUYU_KFEAT_WORK_INTERVAL_STATS));
	assert(muyu_kfeat_is_enabled(MUYU_KFEAT_KNOWN_MASK, MUYU_KFEAT_TIMEBASE_TRAP_COUNT));
	assert(!muyu_kfeat_is_enabled(MUYU_KFEAT_WINW_EQUIV, MUYU_KFEAT_TIMEBASE_FASTTRAP));
	assert(!muyu_kfeat_is_enabled(0xFFFFFFFFu, (1u << 12)));
}

static void
test_parse_valid(void)
{
	uint32_t out = 0xDEADBEEFu;

	assert(muyu_kfeat_parse_str("0", MUYU_KFEAT_DEFAULT, &out));
	assert(out == 0u);

	assert(muyu_kfeat_parse_str("0x0", MUYU_KFEAT_DEFAULT, &out));
	assert(out == 0u);

	assert(muyu_kfeat_parse_str("0X1ff", MUYU_KFEAT_DEFAULT, &out));
	assert(out == 0x01FFu);

	assert(muyu_kfeat_parse_str("0x000f", MUYU_KFEAT_DEFAULT, &out));
	assert(out == 0x000Fu);

	assert(muyu_kfeat_parse_str("  0x01fe\t ", MUYU_KFEAT_DEFAULT, &out));
	assert(out == 0x01FEu);

	/* Decimal and octal */
	assert(muyu_kfeat_parse_str("511", 0u, &out));
	assert(out == 0x01FFu);

	assert(muyu_kfeat_parse_str("017", 0u, &out));
	assert(out == 0x000Fu);

	assert(muyu_kfeat_parse_str("00", MUYU_KFEAT_DEFAULT, &out));
	assert(out == 0u);

	/* Unknown high bits masked cleanly */
	assert(muyu_kfeat_parse_str("0xffffffff", 0u, &out));
	assert(out == MUYU_KFEAT_KNOWN_MASK);
}

static void
test_parse_invalid_falls_back(void)
{
	uint32_t out = 0u;

	const char *bad[] = {
		NULL,
		"",
		"   ",
		"0x",
		"0xzzz",
		"-1",
		"+1",
		"08",
		"12abc",
		"0x100000000",
		"0x1 0x2",
		"abc",
	};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		out = 0u;
		assert(!muyu_kfeat_parse_str(bad[i], MUYU_KFEAT_DEFAULT, &out));
		assert(out == MUYU_KFEAT_DEFAULT);
	}
}

static void
test_format_summary(void)
{
	char buf[256];
	size_t n = muyu_kfeat_format_summary_impl(MUYU_KFEAT_DEFAULT, buf, sizeof(buf), snprintf);
	assert(n == strlen(buf));
	assert(strstr(buf, "0x003f/0x01ff") != NULL);
	assert(strstr(buf, "fasttrap=1") != NULL);
	assert(strstr(buf, "nodiv=1") != NULL);
	assert(strstr(buf, "ktrace_bg_blk=1") != NULL);
	assert(strstr(buf, "conn_tg=1") != NULL);
	assert(strstr(buf, "locd_fix=1") != NULL);
	assert(strstr(buf, "gpucache=1") != NULL);
	assert(strstr(buf, "cs_stats=0") != NULL);
	assert(strstr(buf, "wi_stats=0") != NULL);
	assert(strstr(buf, "tb_cnt=0") != NULL);

	n = muyu_kfeat_format_summary_impl(0x0101u, buf, sizeof(buf), snprintf);
	assert(n == strlen(buf));
	assert(strstr(buf, "0x0101/0x01ff") != NULL);
	assert(strstr(buf, "fasttrap=1") != NULL);
	assert(strstr(buf, "nodiv=0") != NULL);
	assert(strstr(buf, "tb_cnt=1") != NULL);

	/* Truncation safety */
	char tiny[12];
	n = muyu_kfeat_format_summary_impl(MUYU_KFEAT_DEFAULT, tiny, sizeof(tiny), snprintf);
	assert(n == sizeof(tiny) - 1);
	assert(tiny[sizeof(tiny) - 1] == '\0');
	assert(muyu_kfeat_format_summary_impl(MUYU_KFEAT_DEFAULT, NULL, 10, snprintf) == 0);
	assert(muyu_kfeat_format_summary_impl(MUYU_KFEAT_DEFAULT, buf, 0, snprintf) == 0);
}

int
main(void)
{
	test_defaults_and_masking();
	test_parse_valid();
	test_parse_invalid_falls_back();
	test_format_summary();
	printf("muyu_kfeat host unit tests passed\n");
	return 0;
}
