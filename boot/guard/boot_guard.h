/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Boot guard: consecutive unconfirmed boot attempts of the launcher, BOOT.BIN,
 * macOS and Linux, kept in the macos_nvram partition.
 *   - Two 4 KiB slots at partition offsets 0 and 4096. A slot holds a 64-byte
 *     record followed by zeros: magic, version, sequence, the four counters
 *     and an IEEE 802.3 CRC-32 over bytes 0..59, all little-endian.
 *   - A read takes the valid slot with the newer sequence; with none valid
 *     every counter is zero.
 *   - A write goes to the other slot with the next sequence, with forced unit
 *     access. Power loss in a write loses at most that update.
 *   - Freestanding C11 / C++17 with no external headers, so UEFI, XNU kexts,
 *     Linux tools and host tests compile the exact same code.
 */
#ifndef BOOT_GUARD_H
#define BOOT_GUARD_H

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __UINT8_TYPE__
typedef __UINT8_TYPE__  boot_guard_u8;
typedef __UINT32_TYPE__ boot_guard_u32;
typedef __INT32_TYPE__  boot_guard_s32;
#else
typedef unsigned char boot_guard_u8;
typedef unsigned int  boot_guard_u32;
typedef int           boot_guard_s32;
#endif

/* tools/installer/layout.py NVRAM_NAME and NVRAM. */
#define BOOT_GUARD_PART_NAME      "macos_nvram"
#define BOOT_GUARD_PART_TYPE      "7e0056a9-c6bc-4a77-bdba-d5535f1c827b"
/* The type GUID as stored in a GPT entry (first three fields little-endian). */
#define BOOT_GUARD_PART_TYPE_GPT  { 0xa9, 0x56, 0x00, 0x7e, 0xbc, 0xc6, 0x77, 0x4a, \
                                    0xbd, 0xba, 0xd5, 0x53, 0x5f, 0x1c, 0x82, 0x7b }

#define BOOT_GUARD_SLOT_BYTES     4096u
#define BOOT_GUARD_SLOTS          2u
#define BOOT_GUARD_RECORD_BYTES   64u
#define BOOT_GUARD_RECORD_BODY    60u
#define BOOT_GUARD_MAGIC          0x44524742u /* "BGRD" */
#define BOOT_GUARD_VERSION        1u

/* An entry or payload that failed this many times in a row is not retried automatically. */
#define BOOT_GUARD_MAX_ATTEMPTS   2u
#define BOOT_GUARD_CAP            255u

struct boot_guard {
	boot_guard_u8 launcher;
	boot_guard_u8 boot_bin;
	boot_guard_u8 macos;
	boot_guard_u8 linux_os;
};

/*
 * Slot I/O. read fills the first 64 bytes of a slot; write stores a whole slot
 * (the record, then zeros) with forced unit access. Both return 0 on success.
 */
struct boot_guard_io {
	int (*read)(void *ctx, unsigned slot, boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES]);
	int (*write)(void *ctx, unsigned slot, const boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES]);
	void *ctx;
};

/* The newest valid record: `slot` is -1 when neither slot is valid. */
struct boot_guard_state {
	struct boot_guard g;
	boot_guard_u32    sequence;
	int               slot;
};

static inline void boot_guard_zero(struct boot_guard *g)
{
	g->launcher = 0u;
	g->boot_bin = 0u;
	g->macos = 0u;
	g->linux_os = 0u;
}

static inline boot_guard_u8 boot_guard_inc(boot_guard_u8 v)
{
	return v < BOOT_GUARD_CAP ? (boot_guard_u8)(v + 1u) : (boot_guard_u8)BOOT_GUARD_CAP;
}

static inline boot_guard_u32 boot_guard_crc32(const boot_guard_u8 *data, unsigned length)
{
	boot_guard_u32 crc = ~0u;
	unsigned i, bit;

	for (i = 0u; i < length; ++i) {
		crc ^= data[i];
		for (bit = 0u; bit < 8u; ++bit)
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
	}
	return ~crc;
}

static inline void boot_guard_put32(boot_guard_u8 *p, boot_guard_u32 v)
{
	p[0] = (boot_guard_u8)v;
	p[1] = (boot_guard_u8)(v >> 8);
	p[2] = (boot_guard_u8)(v >> 16);
	p[3] = (boot_guard_u8)(v >> 24);
}

static inline boot_guard_u32 boot_guard_get32(const boot_guard_u8 *p)
{
	return (boot_guard_u32)p[0] | ((boot_guard_u32)p[1] << 8) |
	       ((boot_guard_u32)p[2] << 16) | ((boot_guard_u32)p[3] << 24);
}

static inline void boot_guard_encode(
	const struct boot_guard *g,
	boot_guard_u32 sequence,
	boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES])
{
	unsigned i;

	for (i = 0u; i < BOOT_GUARD_RECORD_BYTES; ++i)
		record[i] = 0u;
	boot_guard_put32(record, BOOT_GUARD_MAGIC);
	boot_guard_put32(record + 4, BOOT_GUARD_VERSION);
	boot_guard_put32(record + 8, sequence);
	record[12] = g->launcher;
	record[13] = g->boot_bin;
	record[14] = g->macos;
	record[15] = g->linux_os;
	boot_guard_put32(record + BOOT_GUARD_RECORD_BODY, boot_guard_crc32(record, BOOT_GUARD_RECORD_BODY));
}

static inline int boot_guard_decode(
	const boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES],
	struct boot_guard *g,
	boot_guard_u32 *sequence)
{
	if (boot_guard_get32(record) != BOOT_GUARD_MAGIC ||
	    boot_guard_get32(record + 4) != BOOT_GUARD_VERSION ||
	    boot_guard_get32(record + BOOT_GUARD_RECORD_BODY) != boot_guard_crc32(record, BOOT_GUARD_RECORD_BODY))
		return 0;
	*sequence = boot_guard_get32(record + 8);
	g->launcher = record[12];
	g->boot_bin = record[13];
	g->macos = record[14];
	g->linux_os = record[15];
	return 1;
}

/* Fills `st` with the newest valid record; an unreadable slot counts as invalid. */
static inline void boot_guard_load(const struct boot_guard_io *io, struct boot_guard_state *st)
{
	boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES];
	struct boot_guard g;
	boot_guard_u32 sequence = 0u;
	unsigned slot;

	boot_guard_zero(&st->g);
	st->sequence = 0u;
	st->slot = -1;
	for (slot = 0u; io && io->read && slot < BOOT_GUARD_SLOTS; ++slot) {
		if (io->read(io->ctx, slot, record) != 0 || !boot_guard_decode(record, &g, &sequence))
			continue;
		if (st->slot < 0 || (boot_guard_s32)(sequence - st->sequence) > 0) {
			st->g = g;
			st->sequence = sequence;
			st->slot = (int)slot;
		}
	}
}

/* Writes `g` over the older slot unless it equals the loaded counters; updates `st`. */
static inline int boot_guard_store(const struct boot_guard_io *io, struct boot_guard_state *st, const struct boot_guard *g)
{
	boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES];
	unsigned slot = st->slot == 0 ? 1u : 0u;

	if (!io || !io->write)
		return -1;
	if (st->slot >= 0 && st->g.launcher == g->launcher && st->g.boot_bin == g->boot_bin &&
	    st->g.macos == g->macos && st->g.linux_os == g->linux_os)
		return 0;
	boot_guard_encode(g, st->sequence + 1u, record);
	if (io->write(io->ctx, slot, record) != 0)
		return -1;
	st->g = *g;
	st->sequence += 1u;
	st->slot = (int)slot;
	return 0;
}

static inline void boot_guard_read(const struct boot_guard_io *io, struct boot_guard *g)
{
	struct boot_guard_state st;

	boot_guard_load(io, &st);
	*g = st.g;
}

static inline int boot_guard_write(const struct boot_guard_io *io, const struct boot_guard *g)
{
	struct boot_guard_state st;

	boot_guard_load(io, &st);
	return boot_guard_store(io, &st, g);
}

/* Returns the launcher count after this start, or 0 if it could not be stored. */
static inline boot_guard_u8 boot_guard_note_launcher(const struct boot_guard_io *io)
{
	struct boot_guard_state st;
	struct boot_guard g;

	boot_guard_load(io, &st);
	g = st.g;
	g.launcher = boot_guard_inc(g.launcher);
	return boot_guard_store(io, &st, &g) == 0 ? g.launcher : 0u;
}

static inline int boot_guard_clear_launcher(const struct boot_guard_io *io)
{
	struct boot_guard_state st;
	struct boot_guard g;

	boot_guard_load(io, &st);
	g = st.g;
	g.launcher = 0u;
	return boot_guard_store(io, &st, &g);
}

/* The menu started Linux: the launcher is confirmed and Linux counts one more attempt. */
static inline boot_guard_u8 boot_guard_note_linux(const struct boot_guard_io *io)
{
	struct boot_guard_state st;
	struct boot_guard g;

	boot_guard_load(io, &st);
	g = st.g;
	g.launcher = 0u;
	g.linux_os = boot_guard_inc(g.linux_os);
	return boot_guard_store(io, &st, &g) == 0 ? g.linux_os : 0u;
}

static inline int boot_guard_clear(const struct boot_guard_io *io)
{
	struct boot_guard g;

	boot_guard_zero(&g);
	return boot_guard_write(io, &g);
}

#ifdef __cplusplus
}
#endif

#endif /* BOOT_GUARD_H */
