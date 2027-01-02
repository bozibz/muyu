/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * One-shot trial-boot metadata and state machine for BOOT.NEXT.BIN, kept in
 * macos_nvram LBAs 2..3 (see boot/guard/nvram_layout.h).
 *
 * Semantics:
 *   1. Deploy writes \EFI\DARWIN\BOOT.NEXT.BIN to macos_esp and calls
 *      trial_boot_arm() to set pending=1 with the bundle's SHA-256 prefix and
 *      byte length.
 *   2. On the next boot, DarwinLoader calls trial_boot_consume_on_boot():
 *      - If pending==1, it DURABLY clears pending=0 (state=CONSUMED) via
 *        alternating single-LBA FUA write BEFORE returning TRIAL_BOOT_USE_NEXT.
 *      - If the FUA clear fails, it fails closed to TRIAL_BOOT_USE_PRIMARY.
 *      - DarwinLoader verifies BOOT.NEXT.BIN against the returned sha256_prefix
 *        and bundle_bytes; on mismatch it calls trial_boot_abort() and boots
 *        BOOT.BIN instead.
 *   3. Once desktop is healthy, boot-healthy replaces BOOT.BIN with
 *      BOOT.NEXT.BIN and calls trial_boot_promote() (CONSUMED -> PROMOTED).
 *   4. If the trial boot crashes, hangs, or resets before boot-healthy,
 *      pending is already 0, so the next boot automatically uses BOOT.BIN.
 *      Existing boot_guard ("BGRD") counters remain the last-resort fallback.
 *
 * Record format (64 bytes, zero-padded to 4096-byte slot, all little-endian):
 *   0..3   magic         "TRLB" (0x424C5254)
 *   4..7   version       1
 *   8..11  sequence      monotonic u32 (wrap-safe signed comparison)
 *   12     state         enum trial_boot_state_code (0..4)
 *   13     pending       0 or 1 (invariant: pending==1 iff state==PENDING)
 *   14     flags         0 (reserved)
 *   15     reserved0     0 (reserved)
 *   16..23 sha256_prefix first 8 bytes of BOOT.NEXT.BIN SHA-256
 *   24..27 bundle_bytes  expected BOOT.NEXT.BIN length in bytes
 *   28..59 reserved      32 zero bytes
 *   60..63 crc32         IEEE 802.3 CRC-32 over bytes 0..59
 *
 * Freestanding C11 / C++17: no libc, EDK II, XNU, or POSIX dependencies.
 */
#ifndef BOOT_GUARD_TRIAL_BOOT_H
#define BOOT_GUARD_TRIAL_BOOT_H

#include "nvram_layout.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __UINT8_TYPE__
typedef __UINT8_TYPE__  trial_u8;
typedef __UINT32_TYPE__ trial_u32;
typedef __INT32_TYPE__  trial_s32;
#else
typedef unsigned char trial_u8;
typedef unsigned int  trial_u32;
typedef int           trial_s32;
#endif

#define TRIAL_BOOT_SLOT_BYTES          NVRAM_LAYOUT_BLOCK_BYTES
#define TRIAL_BOOT_SLOTS               NVRAM_LAYOUT_TRIAL_LBA_COUNT
#define TRIAL_BOOT_LBA_START           NVRAM_LAYOUT_TRIAL_LBA_START
#define TRIAL_BOOT_RECORD_BYTES        64u
#define TRIAL_BOOT_RECORD_BODY         60u
#define TRIAL_BOOT_RESERVED_OFFSET     28u
#define TRIAL_BOOT_SHA256_PREFIX_BYTES 8u
#define TRIAL_BOOT_MAGIC               0x424C5254u /* "TRLB" LE */
#define TRIAL_BOOT_VERSION             1u

NVRAM_LAYOUT_STATIC_ASSERT(TRIAL_BOOT_SLOTS == 2u,
                           "trial_boot requires exactly 2 alternating slots");
NVRAM_LAYOUT_STATIC_ASSERT(TRIAL_BOOT_SLOT_BYTES == 4096u,
                           "trial_boot slot size must be 4 KiB");

enum trial_boot_state_code {
	TRIAL_STATE_IDLE     = 0u,
	TRIAL_STATE_PENDING  = 1u,
	TRIAL_STATE_CONSUMED = 2u,
	TRIAL_STATE_PROMOTED = 3u,
	TRIAL_STATE_ABORTED  = 4u
};

enum trial_boot_choice {
	TRIAL_BOOT_USE_PRIMARY = 0, /* Boot \EFI\DARWIN\BOOT.BIN */
	TRIAL_BOOT_USE_NEXT    = 1  /* Boot \EFI\DARWIN\BOOT.NEXT.BIN (one-shot) */
};

struct trial_boot_record {
	trial_u8  state;
	trial_u8  pending;
	trial_u8  flags;
	trial_u8  reserved0;
	trial_u8  sha256_prefix[TRIAL_BOOT_SHA256_PREFIX_BYTES];
	trial_u32 bundle_bytes;
};

/*
 * Slot I/O. `slot` is 0 or 1, mapping to macos_nvram relative LBAs 2 and 3.
 * `write` must store a full 4096-byte block (the 64-byte record followed by
 * zeros) with forced unit access (FUA). Both return 0 on success.
 */
struct trial_boot_io {
	int (*read)(void *ctx, unsigned slot, trial_u8 record[TRIAL_BOOT_RECORD_BYTES]);
	int (*write)(void *ctx, unsigned slot, const trial_u8 record[TRIAL_BOOT_RECORD_BYTES]);
	void *ctx;
};

/* Loaded newest valid record: `slot` is -1 when neither slot is valid. */
struct trial_boot_state {
	struct trial_boot_record rec;
	trial_u32                sequence;
	int                      slot;
};

static inline void trial_boot_zero(struct trial_boot_record *r)
{
	unsigned i;

	r->state = (trial_u8)TRIAL_STATE_IDLE;
	r->pending = 0u;
	r->flags = 0u;
	r->reserved0 = 0u;
	for (i = 0u; i < TRIAL_BOOT_SHA256_PREFIX_BYTES; ++i)
		r->sha256_prefix[i] = 0u;
	r->bundle_bytes = 0u;
}

static inline trial_u32 trial_boot_crc32(const trial_u8 *data, unsigned length)
{
	trial_u32 crc = ~0u;
	unsigned i, bit;

	for (i = 0u; i < length; ++i) {
		crc ^= data[i];
		for (bit = 0u; bit < 8u; ++bit)
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
	}
	return ~crc;
}

static inline void trial_boot_put32(trial_u8 *p, trial_u32 v)
{
	p[0] = (trial_u8)v;
	p[1] = (trial_u8)(v >> 8);
	p[2] = (trial_u8)(v >> 16);
	p[3] = (trial_u8)(v >> 24);
}

static inline trial_u32 trial_boot_get32(const trial_u8 *p)
{
	return (trial_u32)p[0] | ((trial_u32)p[1] << 8) |
	       ((trial_u32)p[2] << 16) | ((trial_u32)p[3] << 24);
}

static inline int trial_boot_prefix_equal(
	const trial_u8 a[TRIAL_BOOT_SHA256_PREFIX_BYTES],
	const trial_u8 b[TRIAL_BOOT_SHA256_PREFIX_BYTES])
{
	trial_u8 diff = 0u;
	unsigned i;

	for (i = 0u; i < TRIAL_BOOT_SHA256_PREFIX_BYTES; ++i)
		diff |= (trial_u8)(a[i] ^ b[i]);
	return diff == 0u;
}

static inline int trial_boot_record_equal(
	const struct trial_boot_record *a,
	const struct trial_boot_record *b)
{
	return a->state == b->state &&
	       a->pending == b->pending &&
	       a->flags == b->flags &&
	       a->reserved0 == b->reserved0 &&
	       a->bundle_bytes == b->bundle_bytes &&
	       trial_boot_prefix_equal(a->sha256_prefix, b->sha256_prefix);
}

static inline int trial_boot_record_valid(const struct trial_boot_record *r)
{
	if (r->state > (trial_u8)TRIAL_STATE_ABORTED)
		return 0;
	if (r->pending > 1u)
		return 0;
	/* Strict invariant: pending flag is 1 if and only if state is PENDING. */
	if ((r->state == (trial_u8)TRIAL_STATE_PENDING) != (r->pending == 1u))
		return 0;
	if (r->flags != 0u || r->reserved0 != 0u)
		return 0;
	return 1;
}

static inline void trial_boot_encode(
	const struct trial_boot_record *r,
	trial_u32 sequence,
	trial_u8 record[TRIAL_BOOT_RECORD_BYTES])
{
	unsigned i;

	for (i = 0u; i < TRIAL_BOOT_RECORD_BYTES; ++i)
		record[i] = 0u;
	trial_boot_put32(record + 0u, TRIAL_BOOT_MAGIC);
	trial_boot_put32(record + 4u, TRIAL_BOOT_VERSION);
	trial_boot_put32(record + 8u, sequence);
	record[12] = r->state;
	record[13] = r->pending;
	record[14] = r->flags;
	record[15] = r->reserved0;
	for (i = 0u; i < TRIAL_BOOT_SHA256_PREFIX_BYTES; ++i)
		record[16u + i] = r->sha256_prefix[i];
	trial_boot_put32(record + 24u, r->bundle_bytes);
	trial_boot_put32(record + TRIAL_BOOT_RECORD_BODY,
	                 trial_boot_crc32(record, TRIAL_BOOT_RECORD_BODY));
}

static inline int trial_boot_decode(
	const trial_u8 record[TRIAL_BOOT_RECORD_BYTES],
	struct trial_boot_record *out,
	trial_u32 *sequence)
{
	struct trial_boot_record r;
	unsigned i;

	if (trial_boot_get32(record + 0u) != TRIAL_BOOT_MAGIC ||
	    trial_boot_get32(record + 4u) != TRIAL_BOOT_VERSION ||
	    trial_boot_get32(record + TRIAL_BOOT_RECORD_BODY) !=
	        trial_boot_crc32(record, TRIAL_BOOT_RECORD_BODY))
		return 0;
	for (i = TRIAL_BOOT_RESERVED_OFFSET; i < TRIAL_BOOT_RECORD_BODY; ++i) {
		if (record[i] != 0u)
			return 0;
	}
	r.state = record[12];
	r.pending = record[13];
	r.flags = record[14];
	r.reserved0 = record[15];
	for (i = 0u; i < TRIAL_BOOT_SHA256_PREFIX_BYTES; ++i)
		r.sha256_prefix[i] = record[16u + i];
	r.bundle_bytes = trial_boot_get32(record + 24u);
	if (!trial_boot_record_valid(&r))
		return 0;
	*out = r;
	*sequence = trial_boot_get32(record + 8u);
	return 1;
}

/* Load newest valid slot; corrupt/unreadable slots are skipped. */
static inline void trial_boot_load(
	const struct trial_boot_io *io,
	struct trial_boot_state *st)
{
	trial_u8 raw[TRIAL_BOOT_RECORD_BYTES];
	struct trial_boot_record rec;
	trial_u32 seq = 0u;
	unsigned slot;

	trial_boot_zero(&st->rec);
	st->sequence = 0u;
	st->slot = -1;
	for (slot = 0u; io && io->read && slot < TRIAL_BOOT_SLOTS; ++slot) {
		if (io->read(io->ctx, slot, raw) != 0 ||
		    !trial_boot_decode(raw, &rec, &seq))
			continue;
		if (st->slot < 0 || (trial_s32)(seq - st->sequence) > 0) {
			st->rec = rec;
			st->sequence = seq;
			st->slot = (int)slot;
		}
	}
}

/* Write `rec` to the alternate slot with sequence+1; no-op if unchanged. */
static inline int trial_boot_store(
	const struct trial_boot_io *io,
	struct trial_boot_state *st,
	const struct trial_boot_record *rec)
{
	trial_u8 raw[TRIAL_BOOT_RECORD_BYTES];
	unsigned target_slot = st->slot == 0 ? 1u : 0u;

	if (!io || !io->write || !trial_boot_record_valid(rec))
		return -1;
	if (st->slot >= 0 && trial_boot_record_equal(&st->rec, rec))
		return 0;
	trial_boot_encode(rec, st->sequence + 1u, raw);
	if (io->write(io->ctx, target_slot, raw) != 0)
		return -1;
	st->rec = *rec;
	st->sequence += 1u;
	st->slot = (int)target_slot;
	return 0;
}

/* Read-only inspection: never writes to storage. */
static inline enum trial_boot_choice trial_boot_peek(
	const struct trial_boot_io *io,
	struct trial_boot_state *out)
{
	struct trial_boot_state st;

	trial_boot_load(io, &st);
	if (out)
		*out = st;
	if (st.slot >= 0 &&
	    st.rec.state == (trial_u8)TRIAL_STATE_PENDING &&
	    st.rec.pending == 1u)
		return TRIAL_BOOT_USE_NEXT;
	return TRIAL_BOOT_USE_PRIMARY;
}

/*
 * Arm a one-shot trial boot for BOOT.NEXT.BIN.
 * Called by deploy after staging BOOT.NEXT.BIN on macos_esp.
 */
static inline int trial_boot_arm(
	const struct trial_boot_io *io,
	const trial_u8 sha256_prefix[TRIAL_BOOT_SHA256_PREFIX_BYTES],
	trial_u32 bundle_bytes)
{
	struct trial_boot_state st;
	struct trial_boot_record rec;
	unsigned i;

	if (!io || !io->write || !sha256_prefix || bundle_bytes == 0u)
		return -1;
	trial_boot_load(io, &st);
	trial_boot_zero(&rec);
	rec.state = (trial_u8)TRIAL_STATE_PENDING;
	rec.pending = 1u;
	for (i = 0u; i < TRIAL_BOOT_SHA256_PREFIX_BYTES; ++i)
		rec.sha256_prefix[i] = sha256_prefix[i];
	rec.bundle_bytes = bundle_bytes;
	return trial_boot_store(io, &st, &rec);
}

/*
 * Consume the one-shot trial-boot flag BEFORE jumping to XNU.
 *
 * Returns TRIAL_BOOT_USE_NEXT at most once, and ONLY after durably clearing
 * pending=0 (state=CONSUMED) via alternating FUA write. Any corruption,
 * absent arm flag, or FUA write failure fails closed to TRIAL_BOOT_USE_PRIMARY.
 * If `out_rec` is non-NULL and USE_NEXT is returned, it receives the armed
 * metadata (sha256_prefix, bundle_bytes) so DarwinLoader can verify the bundle.
 */
static inline enum trial_boot_choice trial_boot_consume_on_boot(
	const struct trial_boot_io *io,
	struct trial_boot_record *out_rec)
{
	struct trial_boot_state st;
	struct trial_boot_record next;

	trial_boot_load(io, &st);
	if (st.slot < 0 ||
	    st.rec.state != (trial_u8)TRIAL_STATE_PENDING ||
	    st.rec.pending != 1u)
		return TRIAL_BOOT_USE_PRIMARY;
	next = st.rec;
	next.state = (trial_u8)TRIAL_STATE_CONSUMED;
	next.pending = 0u;
	if (trial_boot_store(io, &st, &next) != 0)
		return TRIAL_BOOT_USE_PRIMARY;
	if (out_rec)
		*out_rec = next;
	return TRIAL_BOOT_USE_NEXT;
}

/*
 * Record promotion after boot-healthy replaces BOOT.BIN with BOOT.NEXT.BIN.
 * Only transitions CONSUMED -> PROMOTED. If `sha256_prefix` is non-NULL, it
 * must match the consumed trial's recorded prefix.
 */
static inline int trial_boot_promote(
	const struct trial_boot_io *io,
	const trial_u8 sha256_prefix[TRIAL_BOOT_SHA256_PREFIX_BYTES])
{
	struct trial_boot_state st;
	struct trial_boot_record next;

	if (!io || !io->write)
		return -1;
	trial_boot_load(io, &st);
	if (st.slot < 0 || st.rec.state != (trial_u8)TRIAL_STATE_CONSUMED ||
	    st.rec.pending != 0u)
		return -1;
	if (sha256_prefix && !trial_boot_prefix_equal(st.rec.sha256_prefix, sha256_prefix))
		return -1;
	next = st.rec;
	next.state = (trial_u8)TRIAL_STATE_PROMOTED;
	next.pending = 0u;
	return trial_boot_store(io, &st, &next);
}

/*
 * Explicitly abort a pending or consumed trial boot (e.g. SHA-256 verification
 * failed before XNU handoff, or operator cancelled deploy). Always leaves
 * pending=0 so subsequent boots use BOOT.BIN.
 */
static inline int trial_boot_abort(const struct trial_boot_io *io)
{
	struct trial_boot_state st;
	struct trial_boot_record next;

	if (!io || !io->write)
		return -1;
	trial_boot_load(io, &st);
	next = st.rec;
	next.state = (trial_u8)TRIAL_STATE_ABORTED;
	next.pending = 0u;
	next.flags = 0u;
	next.reserved0 = 0u;
	return trial_boot_store(io, &st, &next);
}

#ifdef __cplusplus
}
#endif

#endif /* BOOT_GUARD_TRIAL_BOOT_H */
