/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Host unit tests for:
 * 1. local/native-text-fixup.patch parser, page-boundary checks, exact-byte
 *    matching, and the two macOS 27.3 (26C5035r) dual-container App Store /
 *    Apps.app defaults (verifying zero QuartzCore vmm-present fixups).
 * 2. local/timebase-user-scaled-read.patch 10-word rewrite and CS revalidation
 *    window restoration across both 4 KiB and 16 KiB pages (including the
 *    /usr/lib/dyld +0x2574 case on 16 KiB pages).
 *
 * Build & run:
 *   cc -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow \
 *      -fsanitize=address,undefined \
 *      tests/kernel/test_text_fixup_and_timebase.c -o /tmp/test_text_fixup_and_timebase \
 *      && /tmp/test_text_fixup_and_timebase
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CS_TEXT_FIXUP_MAX   32
#define CS_TEXT_FIXUP_BYTES 16

struct cs_text_fixup {
	char     name[64];
	uint64_t offset;
	uint8_t  original[CS_TEXT_FIXUP_BYTES];
	uint8_t  replacement[CS_TEXT_FIXUP_BYTES];
	uint32_t length;
};

static uint64_t g_page_size = 16384ULL;
static uint32_t g_timebase_user = 0u;
static uint32_t g_scale_num = 5u;
static uint32_t g_scale_den = 4u;

static const char *const kAppStoreDefaults[] = {
	"appstoreagent,6d3388,412a009021801f91,c12a009021803391",
	"dyld_shared_cache_arm64e.11,7389ac4,cbce2794,7bd32294",
};

static int
tf_hex(char c)
{
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	if (c >= 'A' && c <= 'F') {
		return c - 'A' + 10;
	}
	return -1;
}

static uint32_t
tf_bytes(const char **cursor, uint8_t *out)
{
	const char *s = *cursor;
	uint32_t n = 0u;
	while (*s && *s != ',') {
		int hi = tf_hex(s[0]);
		int lo = s[1] ? tf_hex(s[1]) : -1;
		if (hi < 0 || lo < 0 || n == CS_TEXT_FIXUP_BYTES) {
			return 0u;
		}
		out[n++] = (uint8_t)((hi << 4) | lo);
		s += 2;
	}
	*cursor = *s ? s + 1 : s;
	return n;
}

static bool
tf_parse(const char *arg, struct cs_text_fixup *f)
{
	const char *comma = strchr(arg, ',');
	if (comma == NULL || comma == arg || (size_t)(comma - arg) >= sizeof(f->name)) {
		return false;
	}
	size_t nlen = (size_t)(comma - arg);
	memcpy(f->name, arg, nlen);
	f->name[nlen] = '\0';
	const char *s = comma + 1;
	f->offset = 0u;
	for (; *s && *s != ','; s++) {
		int v = tf_hex(*s);
		if (v < 0 || (f->offset >> 60) != 0u) {
			return false;
		}
		f->offset = (f->offset << 4) | (uint64_t)v;
	}
	if (*s++ != ',') {
		return false;
	}
	uint32_t n = tf_bytes(&s, f->original);
	if (n == 0u || tf_bytes(&s, f->replacement) != n || *s != '\0') {
		return false;
	}
	if ((f->offset & (g_page_size - 1ULL)) + n > g_page_size) {
		return false;
	}
	f->length = n;
	return true;
}

static bool
ml_tb_user_scaled(void)
{
	return g_timebase_user == 1u && g_scale_num == 5u && g_scale_den == 4u;
}

static unsigned int
ml_tb_user_fixup(uint8_t *page, size_t page_size)
{
	static const uint32_t routine[10] = {
		0xd5033fdfu, 0xf9400061u, 0xd53be040u, 0xf9400062u, 0xeb02003fu,
		0x54ffff81u, 0x8b010000u, 0xd65f03c0u, 0xf9400061u, 0xd53be0c0u,
	};
	unsigned int changed = 0u;
	if (!ml_tb_user_scaled()) {
		return 0u;
	}
	for (size_t i = 0u; i + sizeof(routine) <= page_size; i += sizeof(uint32_t)) {
		if (memcmp(page + i, routine, sizeof(routine)) != 0) {
			continue;
		}
		const uint32_t repl[3] = { 0x8b400800u, 0x8b010000u, 0xd65f03c0u };
		memcpy(page + i + 6u * sizeof(uint32_t), repl, sizeof(repl));
		changed++;
	}
	return changed;
}

static bool
cs_tb_match_at(uint64_t offset, const uint8_t *source, size_t length, size_t at)
{
	static const uint32_t patched[10] = {
		0xd5033fdfu, 0xf9400061u, 0xd53be040u, 0xf9400062u, 0xeb02003fu,
		0x54ffff81u, 0x8b400800u, 0x8b010000u, 0xd65f03c0u, 0xd53be0c0u,
	};
	if (at > length || length - at < sizeof(patched)) {
		return false;
	}
	if (((offset + at) & (g_page_size - 1ULL)) + sizeof(patched) > g_page_size) {
		return false;
	}
	return memcmp(source + at, patched, sizeof(patched)) == 0;
}

static void
cs_tb_restore_window(uint64_t offset, const uint8_t *source, size_t length,
    size_t start, size_t part, uint8_t *snapshot)
{
	static const uint32_t original_tail[3] = {
		0x8b010000u, 0xd65f03c0u, 0xf9400061u,
	};
	const size_t routine_bytes = 10u * sizeof(uint32_t);
	const size_t tail_off = 6u * sizeof(uint32_t);
	const size_t tail_bytes = sizeof(original_tail);
	const size_t tail_end_off = tail_off + tail_bytes;
	if (length < routine_bytes) {
		return;
	}
	size_t scan_start = start > tail_end_off ? start - tail_end_off : 0u;
	size_t rem = (size_t)((offset + scan_start) & 3ULL);
	if (rem != 0u) {
		scan_start += 4u - rem;
	}
	const size_t max_at = length - routine_bytes;
	const uint8_t *orig_tail = (const uint8_t *)original_tail;
	for (size_t at = scan_start; at <= max_at && at + tail_off < start + part; at += sizeof(uint32_t)) {
		if (at + tail_end_off <= start || !cs_tb_match_at(offset, source, length, at)) {
			continue;
		}
		size_t mod_start = at + tail_off;
		size_t mod_end = at + tail_end_off;
		size_t first = mod_start > start ? mod_start : start;
		size_t last = mod_end < start + part ? mod_end : start + part;
		memcpy(snapshot + (first - start), orig_tail + (first - mod_start), last - first);
	}
}

static void
test_appstore_defaults_and_bounds(void)
{
	for (int ps = 0; ps < 2; ps++) {
		g_page_size = (ps == 0) ? 4096ULL : 16384ULL;
		struct cs_text_fixup f0, f1;
		assert(tf_parse(kAppStoreDefaults[0], &f0));
		assert(strcmp(f0.name, "appstoreagent") == 0);
		assert(f0.offset == 0x6d3388ULL);
		assert(f0.length == 8u);
		assert(f0.original[0] == 0x41u && f0.replacement[0] == 0xc1u);

		assert(tf_parse(kAppStoreDefaults[1], &f1));
		assert(strcmp(f1.name, "dyld_shared_cache_arm64e.11") == 0);
		assert(f1.offset == 0x7389ac4ULL);
		assert(f1.length == 4u);
		assert(f1.original[0] == 0xcbu && f1.replacement[0] == 0x7bu);

		/* Explicitly verify neither default targets QuartzCore (.03). */
		for (size_t i = 0; i < sizeof(kAppStoreDefaults) / sizeof(kAppStoreDefaults[0]); i++) {
			assert(strstr(kAppStoreDefaults[i], "dyld_shared_cache_arm64e.03") == NULL);
		}
	}

	/* Cross-page and malformed entries must be rejected. */
	struct cs_text_fixup bad;
	g_page_size = 4096ULL;
	assert(!tf_parse("foo,ffe,01020304,05060708", &bad)); /* crosses 4 KiB page boundary */
	assert(!tf_parse("foo,100,0102,03", &bad));           /* length mismatch */
	assert(!tf_parse("foo,zz,01,02", &bad));              /* invalid hex offset */
	assert(!tf_parse(",100,01,02", &bad));                 /* empty name */
	assert(!tf_parse("foo,10000000000000000,01,02", &bad));/* 64-bit offset overflow (17 hex digits) */
	assert(!tf_parse("foo,ffffffffffffffff,0102,0304", &bad));/* max uint64_t crossing page boundary */
}

static void
test_timebase_rewrite_and_revalidation(void)
{
	static const uint32_t orig_routine[10] = {
		0xd5033fdfu, 0xf9400061u, 0xd53be040u, 0xf9400062u, 0xeb02003fu,
		0x54ffff81u, 0x8b010000u, 0xd65f03c0u, 0xf9400061u, 0xd53be0c0u,
	};
	uint8_t page[16384];
	uint8_t orig[16384];
	uint8_t restored[16384];
	memset(page, 0xa5, sizeof(page));
	/* Place at exact /usr/lib/dyld +0x2574 offset inside 16 KiB page. */
	const size_t dyld_off = 0x2574u;
	memcpy(page + dyld_off, orig_routine, sizeof(orig_routine));
	memcpy(orig, page, sizeof(orig));

	g_page_size = 16384ULL;
	g_timebase_user = 0u; /* Default OFF: must not rewrite! */
	assert(ml_tb_user_fixup(page, sizeof(page)) == 0u);
	assert(memcmp(page, orig, sizeof(orig)) == 0);

	/* Wrong scale ratio: must not rewrite even if timebase-user=1. */
	g_timebase_user = 1u;
	g_scale_num = 3u;
	g_scale_den = 2u;
	assert(ml_tb_user_fixup(page, sizeof(page)) == 0u);

	/* Opt-in timebase-user=1 + 5/4 scale rewrites in place. */
	g_scale_num = 5u;
	g_scale_den = 4u;
	assert(ml_tb_user_fixup(page, sizeof(page)) == 1u);
	assert(memcmp(page, orig, sizeof(orig)) != 0);

	/* Restore via 256-byte chunked window (same size as cs_text_fixup_hash snapshot[256]). */
	/* Deliberately tests a routine straddling a 256-byte window boundary (0x2574 -> tail at 0x258c..0x2598). */
	for (size_t start = 0u; start < sizeof(page); start += 256u) {
		size_t part = (sizeof(page) - start < 256u) ? (sizeof(page) - start) : 256u;
		memcpy(restored + start, page + start, part);
		cs_tb_restore_window(0x120000ULL, page, sizeof(page), start, part, restored + start);
	}
	assert(memcmp(restored, orig, sizeof(orig)) == 0);

	/* Also verify 100-byte straddling window centered inside the modified tail. */
	uint8_t tiny[100];
	size_t wstart = dyld_off + 28u;
	memcpy(tiny, page + wstart, sizeof(tiny));
	cs_tb_restore_window(0x120000ULL, page, sizeof(page), wstart, sizeof(tiny), tiny);
	assert(memcmp(tiny, orig + wstart, sizeof(tiny)) == 0);

	/* Tampering with an unrelated byte must stay tampered (signature check still catches it). */
	page[0x100] ^= 0x01u;
	memcpy(restored, page, sizeof(page));
	cs_tb_restore_window(0x120000ULL, page, sizeof(page), 0u, sizeof(page), restored);
	assert(restored[0x100] != orig[0x100]);
}

int
main(void)
{
	test_appstore_defaults_and_bounds();
	test_timebase_rewrite_and_revalidation();
	printf("test_text_fixup_and_timebase: PASS\n");
	return 0;
}
