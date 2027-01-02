/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Host unit tests for boot/stage0/handoff.h and boot/stage0/stage0_fdt.h:
 *   - 8-byte PMIC SDAM2 cross-reset mailbox (+0 request pair, +2..+7 guard pairs)
 *     and 4 KiB same-boot DRAM handoff page (+0x40 CRC-32 record);
 *   - Shared request/guard writer ordering (torn write/clear safety), bit-flip
 *     rejection, saturation at 15, and Stage 0 clear + read-back;
 *   - Stage 0 decision order (charger/recovery, valid request clear + clear-failure
 *     fallback to default, invalid untouched, volume keys, default) across named
 *     flows and exhaustive input combinations;
 *   - FDT /chosen/bootargs token classification and structural validation.
 */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "../../boot/stage0/handoff.h"
#include "../../boot/stage0/stage0_fdt.h"

static int g_checks;
static int g_fails;

#define CHECK(cond, ...)                                                       \
	do {                                                                   \
		++g_checks;                                                    \
		if (!(cond)) {                                                 \
			++g_fails;                                             \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);   \
			fprintf(stderr, __VA_ARGS__);                          \
			fprintf(stderr, "\n");                                 \
		}                                                              \
	} while (0)

struct sim_sdam {
	stage0_u8 bytes[128];
	unsigned  read_calls;
	unsigned  write_calls;
	unsigned  fail_write_at;
	unsigned  fail_read_at;
	unsigned  log_len;
	stage0_u8 log_reg[64];
	stage0_u8 log_val[64];
};

static void sim_sdam_init(struct sim_sdam *s)
{
	memset(s, 0, sizeof(*s));
	s->bytes[0x44] = 0x04u;
}

static int sim_sdam_read8(void *ctx, stage0_u8 reg, stage0_u8 *val)
{
	struct sim_sdam *s = (struct sim_sdam *)ctx;

	++s->read_calls;
	if (s->fail_read_at && s->read_calls == s->fail_read_at)
		return -1;
	if (reg >= sizeof(s->bytes))
		return -1;
	*val = s->bytes[reg];
	return 0;
}

static int sim_sdam_write8(void *ctx, stage0_u8 reg, stage0_u8 val)
{
	struct sim_sdam *s = (struct sim_sdam *)ctx;

	++s->write_calls;
	if (s->fail_write_at && s->write_calls == s->fail_write_at)
		return -1;
	if (reg < 0x40u || reg >= sizeof(s->bytes))
		return -1;
	if (s->log_len < 64u) {
		s->log_reg[s->log_len] = reg;
		s->log_val[s->log_len] = val;
		++s->log_len;
	}
	s->bytes[reg] = val;
	return 0;
}

static struct stage0_sdam_io sim_sdam_io(struct sim_sdam *s, stage0_u8 base)
{
	struct stage0_sdam_io io = { sim_sdam_read8, sim_sdam_write8, s, base };
	return io;
}

static void test_layout_invariants(void)
{
	CHECK(STAGE0_SDAM_BYTES == 2u, "sdam request 2 B");
	CHECK(STAGE0_SDAM_REQ_OFFSET == 0u, "sdam req +0");
	CHECK(STAGE0_MAILBOX_BYTES == 4096u, "mailbox 4 KiB");
	CHECK(STAGE0_HANDOFF_OFFSET == 0x40u, "handoff at +0x40");
	CHECK(STAGE0_MAILBOX_USED == 0x80u, "mailbox used 128 B");

	CHECK(sizeof(struct stage0_record) == 64u, "record size 64");
	CHECK(offsetof(struct stage0_record, magic) == 0u, "magic offset 0");
	CHECK(offsetof(struct stage0_record, version) == 8u, "version offset 8");
	CHECK(offsetof(struct stage0_record, flags) == 12u, "flags offset 12");
	CHECK(offsetof(struct stage0_record, request_target) == 16u, "request_target offset 16");
	CHECK(offsetof(struct stage0_record, target) == 20u, "target offset 20");
	CHECK(offsetof(struct stage0_record, keys) == 24u, "keys offset 24");
	CHECK(offsetof(struct stage0_record, boot_mode) == 28u, "boot_mode offset 28");
	CHECK(offsetof(struct stage0_record, reserved) == 32u, "reserved offset 32");
	CHECK(offsetof(struct stage0_record, checksum) == 60u, "checksum offset 60");

	CHECK(sizeof(struct stage0_meta) == 272u, "stage0_meta size 272");
	CHECK(offsetof(struct stage0_meta, stage0_offset) == 16u, "stage0_offset 16");
	CHECK(offsetof(struct stage0_meta, orig_code1) == 24u, "orig_code1 24");
	CHECK(offsetof(struct stage0_meta, uefi_offset) == 32u, "uefi_offset 32");
	CHECK(offsetof(struct stage0_meta, mailbox_base) == 88u, "mailbox_base 88");
	CHECK(offsetof(struct stage0_meta, spmi_chnl) == 112u, "spmi_chnl 112");
	CHECK(offsetof(struct stage0_meta, pon_ppid) == 120u, "pon_ppid 120");
	CHECK(offsetof(struct stage0_meta, gpio_ppid) == 122u, "gpio_ppid 122");
	CHECK(offsetof(struct stage0_meta, sdam_ppid) == 124u, "sdam_ppid 124");
	CHECK(offsetof(struct stage0_meta, sdam_offset) == 126u, "sdam_offset 126");
	CHECK(offsetof(struct stage0_meta, sdam_stage_offset) == 132u, "sdam_stage_offset 132");
	CHECK(offsetof(struct stage0_meta, charger_args) == 144u, "charger_args 144");
	CHECK(offsetof(struct stage0_meta, recovery_args) == 208u, "recovery_args 208");
}

static void assert_invalid_sdam_request_untouched(stage0_u8 b0, stage0_u8 b1, const char *label)
{
	struct sim_sdam s;
	struct stage0_sdam_io io;
	struct stage0_in in = { 1, 1, 1, STAGE0_MODE_NORMAL, STAGE0_ID_NONE, 0u };
	struct stage0_out out;
	unsigned target = 99u;

	sim_sdam_init(&s);
	s.bytes[0x50] = b0;
	s.bytes[0x51] = b1;
	io = sim_sdam_io(&s, 0x50u);

	CHECK(stage0_sdam_request_read(&io, &target) == 0, "%s: read must reject", label);
	CHECK(target == STAGE0_ID_NONE, "%s: target_out must be NONE", label);
	in.request_target = target;
	stage0_decide(&in, &out);
	CHECK(out.clear_request == 0, "%s: invalid request must not set clear_request", label);
	CHECK(s.bytes[0x50] == b0 && s.bytes[0x51] == b1 && s.write_calls == 0u,
	      "%s: invalid SDAM request must stay untouched", label);
}

static void test_request_record(void)
{
	struct sim_sdam s;
	struct stage0_sdam_io io, bad_low, bad_high;
	stage0_u8 pair[2], decoded_u8 = 99u;
	unsigned got = 99u;

	sim_sdam_init(&s);
	io = sim_sdam_io(&s, 0x50u);
	bad_low = sim_sdam_io(&s, 0x3Fu);
	bad_high = sim_sdam_io(&s, 0x7Fu);

	/* Pair encoding/decoding and edge cases (00,00 / ff,ff / all values / bitflips). */
	CHECK(stage0_pair_decode(0x00u, 0x00u, &decoded_u8) == 0 && decoded_u8 == 0u, "00,00 unpaired");
	CHECK(stage0_pair_decode(0xFFu, 0xFFu, &decoded_u8) == 0 && decoded_u8 == 0u, "ff,ff unpaired");
	for (unsigned v = 0u; v <= 255u; ++v) {
		stage0_pair_encode((stage0_u8)v, pair);
		CHECK(pair[0] == (stage0_u8)v && pair[1] == (stage0_u8)~v, "pair encode %u", v);
		CHECK(stage0_pair_decode(pair[0], pair[1], &decoded_u8) == 1 && decoded_u8 == (stage0_u8)v,
		      "pair decode %u", v);
		for (unsigned bit = 0u; bit < 8u; ++bit) {
			CHECK(stage0_pair_decode((stage0_u8)(pair[0] ^ (1u << bit)), pair[1], &decoded_u8) == 0 &&
			      decoded_u8 == 0u, "pair decode bitflip0 v=%u b=%u", v, bit);
			CHECK(stage0_pair_decode(pair[0], (stage0_u8)(pair[1] ^ (1u << bit)), &decoded_u8) == 0 &&
			      decoded_u8 == 0u, "pair decode bitflip1 v=%u b=%u", v, bit);
		}
	}

	/* Writer rejects NULL, out-of-range offsets, and invalid targets without touching SDAM. */
	CHECK(stage0_sdam_request_write(NULL, STAGE0_ID_ANDROID) == -1, "NULL io rejected");
	CHECK(stage0_sdam_request_write(&bad_low, STAGE0_ID_ANDROID) == -1, "base 0x3F rejected");
	CHECK(stage0_sdam_request_write(&bad_high, STAGE0_ID_ANDROID) == -1, "base 0x7F rejected");
	CHECK(stage0_sdam_request_write(&io, STAGE0_ID_NONE) == -1, "target 0 rejected");
	CHECK(stage0_sdam_request_write(&io, 6u) == -1, "target 6 rejected");
	CHECK(stage0_sdam_request_write(&io, 0xC1u) == -1, "invalid target 0xC1 rejected");
	CHECK(s.bytes[0x50] == 0u && s.bytes[0x51] == 0u && s.write_calls == 0u, "rejected writes leave SDAM clean");
	CHECK(stage0_sdam_request_read(NULL, &got) == 0 && got == STAGE0_ID_NONE, "NULL read safe");
	CHECK(stage0_sdam_request_read(&io, NULL) == 0, "NULL target_out safe");
	CHECK(stage0_sdam_request_clear(NULL) == 0, "NULL clear fails");

	/* Seed the bytes after the request to verify request ops never disturb them. */
	s.bytes[0x52] = 0x5Au;
	s.bytes[0x55] = 0xA5u;

	for (unsigned id = STAGE0_ID_ANDROID; id <= STAGE0_ID_FASTBOOT; ++id) {
		s.log_len = 0u;
		CHECK(stage0_sdam_request_write(&io, id) == 0, "write target %u", id);
		CHECK(s.log_len == 2u && s.log_reg[0] == 0x51u && s.log_reg[1] == 0x50u,
		      "write writes complement byte before value byte");
		CHECK(s.bytes[0x50] == (stage0_u8)id && s.bytes[0x51] == (stage0_u8)~id, "pair bytes set");
		CHECK(stage0_sdam_request_read(&io, &got) == 1 && got == id, "read target %u", id);

		for (unsigned byte = 0u; byte < 2u; ++byte) {
			for (unsigned bit = 0u; bit < 8u; ++bit) {
				stage0_u8 b[2] = { s.bytes[0x50], s.bytes[0x51] };
				b[byte] ^= (stage0_u8)(1u << bit);
				assert_invalid_sdam_request_untouched(b[0], b[1], "request bitflip");
			}
		}

		s.log_len = 0u;
		CHECK(stage0_sdam_request_clear(&io) == 1, "clear target %u", id);
		CHECK(s.log_len == 2u && s.log_reg[0] == 0x50u && s.log_val[0] == 0u &&
		      s.log_reg[1] == 0x51u && s.log_val[1] == 0u,
		      "clear zeros value byte before complement byte");
		CHECK(stage0_sdam_request_read(&io, &got) == 0 && got == STAGE0_ID_NONE,
		      "cleared request reads NONE");
	}

	CHECK(s.bytes[0x52] == 0x5Au && s.bytes[0x55] == 0xA5u, "neighbouring bytes survived request ops");

	/* Torn write/clear safety: losing power mid-write or mid-clear never leaves a valid pair. */
	sim_sdam_init(&s);
	s.fail_write_at = 2u;
	CHECK(stage0_sdam_request_write(&io, STAGE0_ID_LINUX) == -1, "torn write fails");
	CHECK(stage0_sdam_request_read(&io, &got) == 0 && got == STAGE0_ID_NONE, "torn write unreadable");
	s.fail_write_at = 0u;
	CHECK(stage0_sdam_request_write(&io, STAGE0_ID_MACOS) == 0, "seed macos before torn clear");
	s.write_calls = 0u;
	s.fail_write_at = 2u;
	CHECK(stage0_sdam_request_clear(&io) == 0, "torn clear fails");
	CHECK(stage0_sdam_request_read(&io, &got) == 0 && got == STAGE0_ID_NONE, "torn clear unreadable");

	/* Semantically invalid paired targets (0, 6, 0xFF) rejected cleanly. */
	stage0_pair_encode(STAGE0_ID_NONE, pair);
	assert_invalid_sdam_request_untouched(pair[0], pair[1], "paired target 0");
	stage0_pair_encode(6u, pair);
	assert_invalid_sdam_request_untouched(pair[0], pair[1], "paired target 6");
	assert_invalid_sdam_request_untouched(0x00u, 0x00u, "all-zero pair");
	assert_invalid_sdam_request_untouched(0xFFu, 0xFFu, "all-ones pair");
}

static void test_handoff_record(void)
{
	stage0_u8 mailbox[STAGE0_MAILBOX_BYTES];
	struct stage0_record in_ho, out_ho;

	memset(mailbox, 0, sizeof(mailbox));
	CHECK(stage0_handoff_consume(mailbox, &out_ho) == 0, "all-zero handoff slot rejected");

	memset(&in_ho, 0, sizeof(in_ho));
	in_ho.flags = STAGE0_HF_REQ_CLEARED | STAGE0_HF_HAVE_ANDROID;
	in_ho.request_target = STAGE0_ID_LINUX;
	in_ho.target = STAGE0_ID_LINUX;
	in_ho.keys = STAGE0_KEY_VOL_DOWN;
	in_ho.boot_mode = STAGE0_MODE_NORMAL;

	stage0_handoff_write(mailbox, &in_ho);
	const struct stage0_record *slot1 =
		(const struct stage0_record *)(mailbox + STAGE0_HANDOFF_OFFSET);
	CHECK(stage0_record_valid(slot1, STAGE0_HANDOFF_MAGIC) == 1, "written handoff valid");

	/* Flip every single bit across all 64 bytes of +0x40: each must fail and stay untouched. */
	for (unsigned byte = 0u; byte < STAGE0_RECORD_BYTES; ++byte) {
		for (unsigned bit = 0u; bit < 8u; ++bit) {
			stage0_u8 bad_mb[STAGE0_MAILBOX_BYTES];
			struct stage0_record orig_bad, tmp;

			memcpy(bad_mb, mailbox, sizeof(bad_mb));
			bad_mb[STAGE0_HANDOFF_OFFSET + byte] ^= (stage0_u8)(1u << bit);
			memcpy(&orig_bad, bad_mb + STAGE0_HANDOFF_OFFSET, sizeof(orig_bad));
			CHECK(stage0_handoff_consume(bad_mb, &tmp) == 0,
			      "corrupt handoff byte %u bit %u accepted", byte, bit);
			CHECK(memcmp(bad_mb + STAGE0_HANDOFF_OFFSET, &orig_bad, sizeof(orig_bad)) == 0,
			      "corrupt handoff untouched");
		}
	}

	/* First consume succeeds and clears magic at +0x40; second consume rejects. */
	memset(&out_ho, 0, sizeof(out_ho));
	CHECK(stage0_handoff_consume(mailbox, &out_ho) == 1, "valid handoff consumed");
	CHECK(out_ho.request_target == STAGE0_ID_LINUX && out_ho.target == STAGE0_ID_LINUX &&
	      out_ho.keys == STAGE0_KEY_VOL_DOWN,
	      "consumed handoff fields match");
	CHECK(slot1->magic == 0ULL, "consume cleared magic at +0x40");
	CHECK(stage0_handoff_consume(mailbox, &out_ho) == 0, "second consume rejected");
}

static void test_named_decisions_and_mailbox_flows(void)
{
	struct scenario {
		const char      *name;
		struct stage0_in in;
		int              clear_ok;
		enum stage0_dest want_dest;
		unsigned         want_target;
		int              want_clear;
		stage0_u32       want_flags;
	};
	static const struct scenario cases[] = {
		{
			"charger with Android -> Android untouched, pending request not consumed",
			{ 1, 1, 1, STAGE0_MODE_CHARGER, STAGE0_ID_MACOS, STAGE0_KEY_VOL_UP },
			1, STAGE0_DEST_ANDROID, STAGE0_ID_NONE, 0,
			STAGE0_HF_HAVE_ANDROID
		},
		{
			"recovery with Android -> Android untouched",
			{ 1, 1, 1, STAGE0_MODE_RECOVERY, STAGE0_ID_MENU, STAGE0_KEY_VOL_DOWN },
			1, STAGE0_DEST_ANDROID, STAGE0_ID_NONE, 0,
			STAGE0_HF_HAVE_ANDROID
		},
		{
			"charger without Android -> continues to UEFI",
			{ 1, 0, 1, STAGE0_MODE_CHARGER, STAGE0_ID_NONE, 0u },
			1, STAGE0_DEST_UEFI, STAGE0_ID_NONE, 0,
			0u
		},
		{
			"recovery without Android + vol-down -> UEFI forced menu",
			{ 1, 0, 1, STAGE0_MODE_RECOVERY, STAGE0_ID_NONE, STAGE0_KEY_VOL_DOWN },
			1, STAGE0_DEST_UEFI, STAGE0_ID_MENU, 0,
			STAGE0_HF_FORCE_MENU
		},
		{
			"one-shot Android cleared -> Android",
			{ 1, 1, 1, STAGE0_MODE_NORMAL, STAGE0_ID_ANDROID, 0u },
			1, STAGE0_DEST_ANDROID, STAGE0_ID_ANDROID, 1,
			STAGE0_HF_HAVE_ANDROID | STAGE0_HF_REQ_CLEARED
		},
		{
			"one-shot Android clear fails -> default UEFI (no reboot loop)",
			{ 1, 1, 1, STAGE0_MODE_NORMAL, STAGE0_ID_ANDROID, 0u },
			0, STAGE0_DEST_UEFI, STAGE0_ID_NONE, 1,
			STAGE0_HF_HAVE_ANDROID | STAGE0_HF_REQ_CLEAR_ERR
		},
		{
			"one-shot Android without Android installed -> cleared, UEFI default",
			{ 1, 0, 1, STAGE0_MODE_NORMAL, STAGE0_ID_ANDROID, 0u },
			1, STAGE0_DEST_UEFI, STAGE0_ID_NONE, 1,
			STAGE0_HF_REQ_CLEARED
		},
		{
			"one-shot macOS cleared -> UEFI target macOS",
			{ 1, 1, 1, STAGE0_MODE_NORMAL, STAGE0_ID_MACOS, 0u },
			1, STAGE0_DEST_UEFI, STAGE0_ID_MACOS, 1,
			STAGE0_HF_HAVE_ANDROID | STAGE0_HF_REQ_CLEARED
		},
		{
			"one-shot Linux cleared -> UEFI target Linux",
			{ 1, 1, 1, STAGE0_MODE_NORMAL, STAGE0_ID_LINUX, 0u },
			1, STAGE0_DEST_UEFI, STAGE0_ID_LINUX, 1,
			STAGE0_HF_HAVE_ANDROID | STAGE0_HF_REQ_CLEARED
		},
		{
			"one-shot Menu cleared -> UEFI forced menu",
			{ 1, 1, 1, STAGE0_MODE_NORMAL, STAGE0_ID_MENU, 0u },
			1, STAGE0_DEST_UEFI, STAGE0_ID_MENU, 1,
			STAGE0_HF_HAVE_ANDROID | STAGE0_HF_REQ_CLEARED | STAGE0_HF_FORCE_MENU
		},
		{
			"one-shot Menu clear fails -> UEFI default (not forced menu)",
			{ 1, 1, 1, STAGE0_MODE_NORMAL, STAGE0_ID_MENU, 0u },
			0, STAGE0_DEST_UEFI, STAGE0_ID_NONE, 1,
			STAGE0_HF_HAVE_ANDROID | STAGE0_HF_REQ_CLEAR_ERR
		},
		{
			"one-shot Fastboot cleared -> UEFI target Fastboot",
			{ 1, 1, 1, STAGE0_MODE_NORMAL, STAGE0_ID_FASTBOOT, 0u },
			1, STAGE0_DEST_UEFI, STAGE0_ID_FASTBOOT, 1,
			STAGE0_HF_HAVE_ANDROID | STAGE0_HF_REQ_CLEARED
		},
		{
			"one-shot Fastboot clear fails -> UEFI default (no fastboot loop)",
			{ 1, 1, 1, STAGE0_MODE_NORMAL, STAGE0_ID_FASTBOOT, 0u },
			0, STAGE0_DEST_UEFI, STAGE0_ID_NONE, 1,
			STAGE0_HF_HAVE_ANDROID | STAGE0_HF_REQ_CLEAR_ERR
		},
		{
			"vol-down held, no request -> UEFI forced menu",
			{ 1, 1, 1, STAGE0_MODE_NORMAL, STAGE0_ID_NONE, STAGE0_KEY_VOL_DOWN },
			0, STAGE0_DEST_UEFI, STAGE0_ID_MENU, 0,
			STAGE0_HF_HAVE_ANDROID | STAGE0_HF_FORCE_MENU
		},
		{
			"power button alone held -> normal UEFI default",
			{ 1, 1, 1, STAGE0_MODE_NORMAL, STAGE0_ID_NONE, STAGE0_KEY_POWER },
			0, STAGE0_DEST_UEFI, STAGE0_ID_NONE, 0,
			STAGE0_HF_HAVE_ANDROID
		},
		{
			"no request, no keys, UEFI installed -> UEFI default",
			{ 1, 1, 1, STAGE0_MODE_NORMAL, STAGE0_ID_NONE, 0u },
			0, STAGE0_DEST_UEFI, STAGE0_ID_NONE, 0,
			STAGE0_HF_HAVE_ANDROID
		},
		{
			"no UEFI installed, Android present -> Android",
			{ 1, 1, 0, STAGE0_MODE_NORMAL, STAGE0_ID_NONE, STAGE0_KEY_VOL_UP },
			0, STAGE0_DEST_ANDROID, STAGE0_ID_NONE, 0,
			STAGE0_HF_HAVE_ANDROID
		},
	};

	for (unsigned i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		struct stage0_out out;
		stage0_u32 flags;

		stage0_decide(&cases[i].in, &out);
		CHECK(out.clear_request == cases[i].want_clear,
		      "%s: clear_request %d != %d", cases[i].name, out.clear_request, cases[i].want_clear);
		flags = stage0_finalize_decision(&cases[i].in, &out, cases[i].clear_ok);
		CHECK(out.dest == cases[i].want_dest,
		      "%s: dest %d != %d", cases[i].name, (int)out.dest, (int)cases[i].want_dest);
		CHECK(out.target == cases[i].want_target,
		      "%s: target %u != %u", cases[i].name, out.target, cases[i].want_target);
		CHECK(flags == cases[i].want_flags,
		      "%s: flags %#x != %#x", cases[i].name, flags, cases[i].want_flags);
	}

	/* End-to-end SDAM2 + handoff flow: valid request cleared -> handoff records request_target. */
	{
		stage0_u8 mailbox[STAGE0_MAILBOX_BYTES];
		struct sim_sdam s;
		struct stage0_sdam_io io;
		struct stage0_record consumed;
		struct stage0_in in = { 1, 1, 1, STAGE0_MODE_NORMAL, STAGE0_ID_NONE, 0u };
		struct stage0_out out;
		stage0_u32 flags;
		unsigned pending;

		memset(mailbox, 0, sizeof(mailbox));
		sim_sdam_init(&s);
		io = sim_sdam_io(&s, 0x50u);
		CHECK(stage0_sdam_request_write(&io, STAGE0_ID_MACOS) == 0, "flow write macOS");

		CHECK(stage0_sdam_request_read(&io, &in.request_target) == 1, "flow read macOS");
		stage0_decide(&in, &out);
		CHECK(out.clear_request == 1 && stage0_sdam_request_clear(&io) == 1, "flow clear macOS");
		flags = stage0_finalize_decision(&in, &out, 1);
		stage0_emit_handoff(mailbox, &in, &out, flags);

		CHECK(stage0_sdam_request_read(&io, &pending) == 0, "flow SDAM2 request cleared");
		CHECK(stage0_handoff_consume(mailbox, &consumed) == 1, "flow +0x40 consumed");
		CHECK(consumed.request_target == STAGE0_ID_MACOS &&
		      consumed.target == STAGE0_ID_MACOS &&
		      (consumed.flags & STAGE0_HF_REQ_CLEARED) != 0u,
		      "flow handoff carries request_target and target");
	}

	/* End-to-end SDAM2 + handoff flow: clear failure on Android request falls back to UEFI and logs request_target. */
	{
		stage0_u8 mailbox[STAGE0_MAILBOX_BYTES];
		struct sim_sdam s;
		struct stage0_sdam_io io;
		struct stage0_record consumed;
		struct stage0_in in = { 1, 1, 1, STAGE0_MODE_NORMAL, STAGE0_ID_NONE, 0u };
		struct stage0_out out;
		stage0_u32 flags;

		memset(mailbox, 0, sizeof(mailbox));
		sim_sdam_init(&s);
		io = sim_sdam_io(&s, 0x50u);
		CHECK(stage0_sdam_request_write(&io, STAGE0_ID_ANDROID) == 0, "flow write Android");
		CHECK(stage0_sdam_request_read(&io, &in.request_target) == 1, "flow read Android");
		stage0_decide(&in, &out);
		CHECK(out.clear_request == 1 && out.dest == STAGE0_DEST_ANDROID, "initially Android");

		flags = stage0_finalize_decision(&in, &out, /*clear_ok=*/0);
		CHECK(out.dest == STAGE0_DEST_UEFI && out.target == STAGE0_ID_NONE,
		      "clear failure redirects Android request to default UEFI");
		stage0_emit_handoff(mailbox, &in, &out, flags);
		CHECK(stage0_handoff_consume(mailbox, &consumed) == 1, "clear-fail handoff consumed");
		CHECK(consumed.request_target == STAGE0_ID_ANDROID &&
		      consumed.target == STAGE0_ID_NONE &&
		      (consumed.flags & STAGE0_HF_REQ_CLEAR_ERR) != 0u,
		      "clear-fail handoff records request_target=ANDROID, target=NONE, REQ_CLEAR_ERR");
	}
}

static void test_exhaustive_decisions(void)
{
	for (unsigned can_run = 0u; can_run < 2u; ++can_run) {
		for (unsigned ha = 0u; ha < 2u; ++ha) {
			for (unsigned hu = 0u; hu < 2u; ++hu) {
				if (!ha && !hu)
					continue;
				for (unsigned mode = 0u; mode <= STAGE0_MODE_INVALID; ++mode) {
					for (unsigned keys = 0u; keys < 8u; ++keys) {
						for (unsigned req = 0u; req < 8u; ++req) {
							struct stage0_in in = {
								(int)can_run, (int)ha, (int)hu,
								mode, req, keys
							};
							struct stage0_out o_ok, o_fail;

							stage0_decide(&in, &o_ok);
							o_fail = o_ok;

							if (o_ok.clear_request) {
								CHECK(can_run &&
								      !(mode != STAGE0_MODE_NORMAL && ha) &&
								      stage0_id_is_request_target(req),
								      "clear on invalid state req=%u", req);
							} else if (can_run && !(mode != STAGE0_MODE_NORMAL && ha)) {
								CHECK(!stage0_id_is_request_target(req),
								      "valid request %u not cleared", req);
							}
							(void)stage0_finalize_decision(&in, &o_ok, 1);
							(void)stage0_finalize_decision(&in, &o_fail, 0);

							if (!ha && hu) {
								CHECK(o_ok.dest == STAGE0_DEST_UEFI &&
								      o_fail.dest == STAGE0_DEST_UEFI,
								      "standalone must always enter UEFI");
							}
							if (ha && !hu) {
								CHECK(o_ok.dest == STAGE0_DEST_ANDROID &&
								      o_fail.dest == STAGE0_DEST_ANDROID,
								      "Android-only must always enter Android");
							}
							if (o_fail.clear_request && hu) {
								CHECK(o_fail.dest == STAGE0_DEST_UEFI &&
								      o_fail.target == STAGE0_ID_NONE,
								      "failed clear must fall back to UEFI default");
							}
						}
					}
				}
			}
		}
	}
}

static void put_be32(stage0_u8 *p, unsigned val)
{
	p[0] = (stage0_u8)(val >> 24);
	p[1] = (stage0_u8)(val >> 16);
	p[2] = (stage0_u8)(val >> 8);
	p[3] = (stage0_u8)val;
}

static unsigned build_fdt(stage0_u8 *fdt, const char *node_name, const char *bootargs)
{
	const unsigned struct_off = 56u;
	unsigned nlen = (unsigned)strlen(node_name);
	unsigned prop_off = struct_off + 12u + ((nlen + 4u) & ~3u);
	unsigned alen = bootargs ? ((unsigned)strlen(bootargs) + 1u) : 0u;
	unsigned end_off = bootargs ? (prop_off + 12u + ((alen + 3u) & ~3u)) : prop_off;
	unsigned strings_off = end_off + 12u;
	unsigned total = strings_off + 9u;

	memset(fdt, 0, total);
	put_be32(fdt + 0u, 0xD00DFEEDu);
	put_be32(fdt + 4u, total);
	put_be32(fdt + 8u, struct_off);
	put_be32(fdt + 12u, strings_off);
	put_be32(fdt + 16u, 40u);
	put_be32(fdt + 20u, 17u);
	put_be32(fdt + 24u, 16u);
	put_be32(fdt + 32u, 9u);
	put_be32(fdt + 36u, strings_off - struct_off);

	put_be32(fdt + struct_off, 1u); /* root BEGIN_NODE */
	put_be32(fdt + struct_off + 8u, 1u); /* child BEGIN_NODE */
	memcpy(fdt + struct_off + 12u, node_name, nlen);
	if (bootargs) {
		put_be32(fdt + prop_off, 3u); /* FDT_PROP */
		put_be32(fdt + prop_off + 4u, alen);
		put_be32(fdt + prop_off + 8u, 0u);
		memcpy(fdt + prop_off + 12u, bootargs, alen);
	}
	put_be32(fdt + end_off, 2u);
	put_be32(fdt + end_off + 4u, 2u);
	put_be32(fdt + end_off + 8u, 9u);
	memcpy(fdt + strings_off, "bootargs", 9u);
	return total;
}

static void test_fdt_bootmode(void)
{
	char charger[STAGE0_BOOTARG_CAP] = "oplusboot.mode=charger androidboot.mode=charger";
	char recovery[STAGE0_BOOTARG_CAP] = "oplusboot.mode=recovery androidboot.mode=recovery";
	stage0_u8 fdt[512];
	unsigned sz;

	sz = build_fdt(fdt, "chosen", "quiet oplusboot.mode=normal loglevel=4");
	CHECK(stage0_fdt_bootmode(fdt, sz, charger, sizeof(charger), recovery, sizeof(recovery)) == STAGE0_MODE_NORMAL,
	      "normal bootargs");

	sz = build_fdt(fdt, "chosen", "foo\toplusboot.mode=charger\tbar");
	CHECK(stage0_fdt_bootmode(fdt, sz, charger, sizeof(charger), recovery, sizeof(recovery)) == STAGE0_MODE_CHARGER,
	      "oplus charger token");

	sz = build_fdt(fdt, "chosen", "androidboot.mode=charger");
	CHECK(stage0_fdt_bootmode(fdt, sz, charger, sizeof(charger), recovery, sizeof(recovery)) == STAGE0_MODE_CHARGER,
	      "androidboot charger token");

	sz = build_fdt(fdt, "chosen", "oplusboot.mode=recovery");
	CHECK(stage0_fdt_bootmode(fdt, sz, charger, sizeof(charger), recovery, sizeof(recovery)) == STAGE0_MODE_RECOVERY,
	      "oplus recovery token");

	sz = build_fdt(fdt, "chosen", "x=oplusboot.mode=charger oplusboot.mode=charger2");
	CHECK(stage0_fdt_bootmode(fdt, sz, charger, sizeof(charger), recovery, sizeof(recovery)) == STAGE0_MODE_NORMAL,
	      "partial token must not match");

	sz = build_fdt(fdt, "chosen", NULL);
	CHECK(stage0_fdt_bootmode(fdt, sz, charger, sizeof(charger), recovery, sizeof(recovery)) == STAGE0_MODE_NORMAL,
	      "/chosen without bootargs is normal");

	sz = build_fdt(fdt, "other", "oplusboot.mode=recovery");
	CHECK(stage0_fdt_bootmode(fdt, sz, charger, sizeof(charger), recovery, sizeof(recovery)) == STAGE0_MODE_NORMAL,
	      "bootargs outside /chosen ignored");

	sz = build_fdt(fdt, "chosen", "oplusboot.mode=charger");
	for (unsigned i = 0u; i < sz; ++i) {
		CHECK(stage0_fdt_bootmode(fdt, i, charger, sizeof(charger), recovery, sizeof(recovery)) == STAGE0_MODE_INVALID,
		      "truncated FDT at %u must be INVALID", i);
	}
	CHECK(stage0_fdt_bootmode(NULL, sz, charger, sizeof(charger), recovery, sizeof(recovery)) == STAGE0_MODE_INVALID,
	      "NULL FDT is INVALID");

	/* Trailing NUL padding is tolerated; trailing non-NUL after embedded NUL is rejected. */
	{
		static const char padded_rec[] = "quiet oplusboot.mode=recovery\0\0\0";
		const unsigned alen = (unsigned)sizeof(padded_rec) - 1u; /* 32 bytes incl. 3 trailing NULs */
		const unsigned prop_data_off = 56u + 12u + ((6u + 4u) & ~3u) + 12u;
		sz = build_fdt(fdt, "chosen", "quiet oplusboot.mode=recovery__");
		memcpy(fdt + prop_data_off, padded_rec, alen);
		CHECK(stage0_fdt_bootmode(fdt, sz, charger, sizeof(charger), recovery, sizeof(recovery)) == STAGE0_MODE_RECOVERY,
		      "trailing NUL padded bootargs accepted");
		/* Embedded NUL followed by non-NUL garbage must still fail. */
		fdt[prop_data_off + alen - 1u] = 'x';
		CHECK(stage0_fdt_bootmode(fdt, sz, charger, sizeof(charger), recovery, sizeof(recovery)) == STAGE0_MODE_INVALID,
		      "embedded NUL with trailing garbage rejected");
		/* Missing NUL terminator altogether must still fail. */
		memset(fdt + prop_data_off, 'a', alen);
		CHECK(stage0_fdt_bootmode(fdt, sz, charger, sizeof(charger), recovery, sizeof(recovery)) == STAGE0_MODE_INVALID,
		      "unterminated bootargs rejected");
	}
}

static void test_boot_stage_marker(void)
{
	struct sim_sdam s;
	struct stage0_sdam_io io;
	stage0_u8 cur = 0xFFu, prev = 0xFFu;

	CHECK(stage0_boot_stage_is_ours(STAGE0_BOOT_STAGE_NONE) == 0, "0x00 is not ours");
	CHECK(stage0_boot_stage_is_ours(STAGE0_BOOT_STAGE_STAGE0) == 1, "0xB1 is ours");
	CHECK(stage0_boot_stage_is_ours(STAGE0_BOOT_STAGE_UEFI) == 1, "0xB2 is ours");
	CHECK(stage0_boot_stage_is_ours(STAGE0_BOOT_STAGE_DARWINBOOT) == 1, "0xB3 is ours");
	CHECK(stage0_boot_stage_is_ours(STAGE0_BOOT_STAGE_XNU) == 1, "0xB4 is ours");
	CHECK(stage0_boot_stage_is_ours(0xB0u) == 0, "0xB0 is not ours");
	CHECK(stage0_boot_stage_is_ours(0xB5u) == 0, "0xB5 is not ours");

	CHECK(strcmp(stage0_boot_stage_name(STAGE0_BOOT_STAGE_NONE), "none") == 0, "name none");
	CHECK(strcmp(stage0_boot_stage_name(STAGE0_BOOT_STAGE_STAGE0), "stage0") == 0, "name stage0");
	CHECK(strcmp(stage0_boot_stage_name(STAGE0_BOOT_STAGE_UEFI), "uefi") == 0, "name uefi");
	CHECK(strcmp(stage0_boot_stage_name(STAGE0_BOOT_STAGE_DARWINBOOT), "darwinboot") == 0, "name darwinboot");
	CHECK(strcmp(stage0_boot_stage_name(STAGE0_BOOT_STAGE_XNU), "xnu") == 0, "name xnu");
	CHECK(strcmp(stage0_boot_stage_name(0x5Au), "foreign") == 0, "name foreign");

	sim_sdam_init(&s);
	io = sim_sdam_io(&s, 0x50u);

	/* Boot 1: 0x00 -> Stage0 -> UEFI -> UEFI (duplicate, no rotate) -> DarwinBoot (stops here). */
	CHECK(stage0_sdam_stage_read(&io, 0x70u, &cur, &prev) == 0 && cur == 0x00u && prev == 0x00u,
	      "initial stage pair is none/none");
	CHECK(stage0_sdam_stage_write(&io, 0x70u, STAGE0_BOOT_STAGE_STAGE0) == 0 &&
	      s.bytes[0x70u] == STAGE0_BOOT_STAGE_STAGE0 && s.bytes[0x71u] == 0x00u,
	      "boot1 write stage0 rotates initial 0x00 into +1");
	CHECK(stage0_sdam_stage_write(&io, 0x70u, STAGE0_BOOT_STAGE_UEFI) == 0 &&
	      s.bytes[0x70u] == STAGE0_BOOT_STAGE_UEFI && s.bytes[0x71u] == 0x00u,
	      "boot1 write uefi forward without rotation");
	CHECK(stage0_sdam_stage_write(&io, 0x70u, STAGE0_BOOT_STAGE_UEFI) == 0 &&
	      s.bytes[0x70u] == STAGE0_BOOT_STAGE_UEFI && s.bytes[0x71u] == 0x00u,
	      "duplicate uefi write in same boot does not rotate");
	CHECK(stage0_sdam_stage_write(&io, 0x70u, STAGE0_BOOT_STAGE_DARWINBOOT) == 0 &&
	      s.bytes[0x70u] == STAGE0_BOOT_STAGE_DARWINBOOT && s.bytes[0x71u] == 0x00u,
	      "boot1 write darwinboot without rotation");

	/* Consecutive persistent boot 2: Stage 0 rotates boot 1's 0xB3 into +1 before writing 0xB1. */
	CHECK(stage0_sdam_stage_write(&io, 0x70u, STAGE0_BOOT_STAGE_STAGE0) == 0 &&
	      s.bytes[0x70u] == STAGE0_BOOT_STAGE_STAGE0 && s.bytes[0x71u] == STAGE0_BOOT_STAGE_DARWINBOOT,
	      "boot2 stage0 captures previous boot 0xB3 in +1");
	CHECK(stage0_sdam_stage_write(&io, 0x70u, STAGE0_BOOT_STAGE_UEFI) == 0 &&
	      stage0_sdam_stage_write(&io, 0x70u, STAGE0_BOOT_STAGE_DARWINBOOT) == 0 &&
	      stage0_sdam_stage_write(&io, 0x70u, STAGE0_BOOT_STAGE_XNU) == 0 &&
	      s.bytes[0x70u] == STAGE0_BOOT_STAGE_XNU && s.bytes[0x71u] == STAGE0_BOOT_STAGE_DARWINBOOT,
	      "boot2 reaches xnu while preserving +1=0xB3");
	CHECK(stage0_sdam_stage_read(&io, 0x70u, &cur, &prev) == 0 &&
	      cur == STAGE0_BOOT_STAGE_XNU && prev == STAGE0_BOOT_STAGE_DARWINBOOT,
	      "readback reports current=0xB4 and previous=0xB3");

	/* Temporary fastboot boot (no Stage 0): +0=0xB4, launcher writes 0xB2 (<0xB4) -> rotates +1=0xB4, +0=0xB2. */
	sim_sdam_init(&s);
	s.bytes[0x70u] = STAGE0_BOOT_STAGE_XNU;
	s.bytes[0x71u] = STAGE0_BOOT_STAGE_UEFI;
	CHECK(stage0_sdam_stage_write(&io, 0x70u, STAGE0_BOOT_STAGE_UEFI) == 0 &&
	      s.bytes[0x71u] == STAGE0_BOOT_STAGE_XNU && s.bytes[0x70u] == STAGE0_BOOT_STAGE_UEFI,
	      "temp boot uefi write rotates previous 0xB4 to +1");
	/* Second UEFI write (bridge) in same temp boot has equal stage (0xB2 == 0xB2) -> must NOT rotate. */
	s.write_calls = 0u;
	CHECK(stage0_sdam_stage_write(&io, 0x70u, STAGE0_BOOT_STAGE_UEFI) == 0 &&
	      s.bytes[0x71u] == STAGE0_BOOT_STAGE_XNU && s.bytes[0x70u] == STAGE0_BOOT_STAGE_UEFI &&
	      s.write_calls == 1u,
	      "same-stage 0xB2 write does not rotate +1");
	CHECK(stage0_sdam_stage_write(&io, 0x70u, STAGE0_BOOT_STAGE_DARWINBOOT) == 0 &&
	      s.bytes[0x71u] == STAGE0_BOOT_STAGE_XNU && s.bytes[0x70u] == STAGE0_BOOT_STAGE_DARWINBOOT,
	      "temp boot darwinboot preserves +1=0xB4");

	/* 2-byte upper boundary 0x7E..0x7F is valid; 0x7F..0x80 crosses 0x80 and must fail. */
	sim_sdam_init(&s);
	CHECK(stage0_sdam_stage_write(&io, 0x7Eu, STAGE0_BOOT_STAGE_STAGE0) == 0 &&
	      s.bytes[0x7Eu] == STAGE0_BOOT_STAGE_STAGE0 && s.bytes[0x7Fu] == 0x00u,
	      "0x7E 2-byte boundary write succeeds");
	CHECK(stage0_sdam_stage_read(&io, 0x7Eu, &cur, &prev) == 0 &&
	      cur == STAGE0_BOOT_STAGE_STAGE0 && prev == 0x00u,
	      "0x7E 2-byte boundary read succeeds");

	/* Out-of-range offsets (including 0x7F for 2 bytes) and invalid stage values are rejected without writes. */
	s.write_calls = 0u;
	CHECK(stage0_sdam_stage_read(&io, 0x44u, &cur, &prev) == -1 && cur == 0x00u && prev == 0x00u,
	      "reject header offset read");
	CHECK(stage0_sdam_stage_read(&io, 0x7Fu, &cur, &prev) == -1, "reject 0x7F read crossing 0x80");
	CHECK(stage0_sdam_stage_read(&io, 0x80u, &cur, &prev) == -1, "reject >= 0x80 offset read");
	CHECK(stage0_sdam_stage_write(&io, 0x00u, STAGE0_BOOT_STAGE_STAGE0) == -1, "reject 0x00 offset write");
	CHECK(stage0_sdam_stage_write(&io, 0x44u, STAGE0_BOOT_STAGE_STAGE0) == -1, "reject 0x44 offset write");
	CHECK(stage0_sdam_stage_write(&io, 0x7Fu, STAGE0_BOOT_STAGE_STAGE0) == -1, "reject 0x7F write crossing 0x80");
	CHECK(stage0_sdam_stage_write(&io, 0x80u, STAGE0_BOOT_STAGE_STAGE0) == -1, "reject 0x80 offset write");
	CHECK(stage0_sdam_stage_write(&io, 0x70u, STAGE0_BOOT_STAGE_NONE) == -1, "reject stage 0x00 write");
	CHECK(stage0_sdam_stage_write(&io, 0x70u, 0x01u) == -1, "reject non-stage value 0x01");
	CHECK(stage0_sdam_stage_write(&io, 0x70u, 0xB5u) == -1, "reject out-of-range stage value 0xB5");
	CHECK(s.write_calls == 0u, "rejected stage writes perform zero SPMI writes");

	/* Foreign non-zero bytes in +0 or +1 must leave both bytes untouched. */
	const stage0_u8 foreign_vals[] = { 0x01u, 0x5Au, 0xB0u, 0xB5u, 0xFFu };
	for (unsigned i = 0u; i < sizeof(foreign_vals); ++i) {
		sim_sdam_init(&s);
		s.bytes[0x70u] = foreign_vals[i];
		s.bytes[0x71u] = STAGE0_BOOT_STAGE_UEFI;
		CHECK(stage0_sdam_stage_write(&io, 0x70u, STAGE0_BOOT_STAGE_STAGE0) == -1 &&
		      stage0_sdam_stage_write(&io, 0x70u, STAGE0_BOOT_STAGE_DARWINBOOT) == -1,
		      "refuse write when +0 is foreign");
		CHECK(s.bytes[0x70u] == foreign_vals[i] && s.bytes[0x71u] == STAGE0_BOOT_STAGE_UEFI &&
		      s.write_calls == 0u,
		      "both +0 and +1 left untouched when +0 is foreign");

		sim_sdam_init(&s);
		s.bytes[0x70u] = STAGE0_BOOT_STAGE_UEFI;
		s.bytes[0x71u] = foreign_vals[i];
		CHECK(stage0_sdam_stage_write(&io, 0x70u, STAGE0_BOOT_STAGE_STAGE0) == -1 &&
		      stage0_sdam_stage_write(&io, 0x70u, STAGE0_BOOT_STAGE_DARWINBOOT) == -1,
		      "refuse write when +1 is foreign");
		CHECK(s.bytes[0x70u] == STAGE0_BOOT_STAGE_UEFI && s.bytes[0x71u] == foreign_vals[i] &&
		      s.write_calls == 0u,
		      "both +0 and +1 left untouched when +1 is foreign");
	}

	/* Read-back mismatch fails closed on both rotation (+1) and current (+0) writes. */
	sim_sdam_init(&s);
	s.bytes[0x70u] = STAGE0_BOOT_STAGE_DARWINBOOT;
	s.fail_read_at = 3u;
	CHECK(stage0_sdam_stage_write(&io, 0x70u, STAGE0_BOOT_STAGE_STAGE0) == -1,
	      "fail when rotation +1 read-back fails");

	sim_sdam_init(&s);
	s.fail_read_at = 4u;
	CHECK(stage0_sdam_stage_write(&io, 0x70u, STAGE0_BOOT_STAGE_STAGE0) == -1,
	      "fail when current +0 read-back fails after rotation");
}

int main(void)
{
	test_layout_invariants();
	test_request_record();
	test_handoff_record();
	test_named_decisions_and_mailbox_flows();
	test_exhaustive_decisions();
	test_fdt_bootmode();
	test_boot_stage_marker();
	printf("%s: %d checks, %d failures\n", g_fails ? "FAIL" : "PASS", g_checks, g_fails);
	return g_fails != 0;
}
