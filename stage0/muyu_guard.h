/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Hardware-agnostic Stage 0 + BOOT.PREV.BIN boot guard state machine and
 * AVB footer/vbmeta hash-descriptor verifier for Xiaomi Pad 7 Pro (muyu).
 *
 * Scope & status:
 *   - Offline host-side prototype state machine (NOT hardware-verified; muyu
 *     remains strictly in RAM-only temporary boot).
 *   - Pure C11 freestanding: zero EDK II, XNU, POSIX, or libc header deps.
 *   - All storage and cryptographic operations are injected via caller
 *     callbacks; NO SM8750 hardware parameters are embedded here.
 *
 * Pending stock/hardware verification before any device integration:
 *   - SM8635 (muyu) PMIC SDAM2 PPID, writable offsets, and stock NV cells
 *     (must be checked against live muyu FDT / vendor modules).
 *   - DRAM mailbox base, cont_splash window, PON/GPIO key PPIDs/bits, and
 *     Gunyah watchdog SMC ID.
 *   - Stock boot_a AVB properties (algorithm, rollback index/location, props,
 *     partition name, and ABL behavior without an AVB footer).
 *   - Missing tools/build-support/avbtool.py: tracked strictly as a future
 *     separately pinned and license-reviewed import item (never bundled here).
 *
 * Contract alignment notes vs:
 *   - struct muyu_guard_snapshot is fixed at 32 bytes (_Static_assert checked)
 *     with IEEE 802.3 CRC-32 (polynomial 0xEDB88320) over bytes 0..27.
 *   - MUYU_GUARD_MAX_ATTEMPTS = 2 (BOOT.BIN default limit; matches
 *     STAGE0_MAX_ATTEMPTS), MUYU_GUARD_MAX_PREV_TOTAL = 4 (incl. BOOT.PREV.BIN),
 *     MUYU_GUARD_ATTEMPT_CAP = 15 (saturating increment; matches
 *     STAGE0_ATTEMPT_CAP).
 *   - On MUYU_EV_BOOT_HEALTHY, all four attempt counters (launcher, boot_bin,
 *     macos, linux_os) are zeroed value-byte-first with mandatory read-back
 *     verification, and active_slot resets to MUYU_SLOT_PRIMARY. This matches
 *     PRODUCTIZATION-PLAN.md §1.3 item 3 and handoff.h's
 *     stage0_sdam_guard_clear() (which clears boot_bin too). Retaining a
 *     BOOT.PREV.BIN latch after a healthy fallback boot would require a
 *     separate slot hint from DarwinBoot not yet in the §1.3 contract.
 */
#ifndef BOOT_STAGE0_MUYU_GUARD_H
#define BOOT_STAGE0_MUYU_GUARD_H

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Freestanding fixed-width integer types ---- */

#ifdef __UINT8_TYPE__
typedef __UINT8_TYPE__  muyu_u8;
typedef __UINT16_TYPE__ muyu_u16;
typedef __UINT32_TYPE__ muyu_u32;
typedef __UINT64_TYPE__ muyu_u64;
typedef __SIZE_TYPE__   muyu_size;
#else
typedef unsigned char      muyu_u8;
typedef unsigned short     muyu_u16;
typedef unsigned int       muyu_u32;
typedef unsigned long long muyu_u64;
typedef unsigned long      muyu_size;
#endif

/* ---- Snapshot constants and layout (32 bytes) ---- */

#define MUYU_GUARD_MAGIC          0x4452474D5559554DULL /* "MUYUMGRD" LE, distinct from STAGE0_HANDOFF_MAGIC */
#define MUYU_GUARD_VERSION        1u
#define MUYU_GUARD_SNAPSHOT_BYTES 32u
#define MUYU_GUARD_SNAPSHOT_BODY  28u

#define MUYU_GUARD_MAX_ATTEMPTS   2u  /* BOOT.BIN default consecutive failure limit */
#define MUYU_GUARD_MAX_PREV_TOTAL 4u  /* 2 * MUYU_GUARD_MAX_ATTEMPTS (incl. BOOT.PREV.BIN) */
#define MUYU_GUARD_ATTEMPT_CAP    15u /* saturating nibble cap */

/* Flags in struct muyu_guard_snapshot.flags */
#define MUYU_GF_HAS_PREV          (1u << 0) /* BOOT.PREV.BIN exists on ESP */
#define MUYU_GF_CLEAR_ERR         (1u << 1) /* clear/IO/read-back error latched */
#define MUYU_GF_FORCE_MENU        (1u << 2) /* force UEFI boot menu display */
#define MUYU_GF_HEALTHY_SEEN      (1u << 3) /* boot-healthy clear verified */
#define MUYU_GF_ALL_MASK          0x0000000Fu

/* Active Darwin bundle slot in struct muyu_guard_snapshot.active_slot */
#define MUYU_SLOT_PRIMARY         0u /* \EFI\DARWIN\BOOT.BIN */
#define MUYU_SLOT_PREV            1u /* \EFI\DARWIN\BOOT.PREV.BIN */

/* Logical relative offsets within the abstracted 8-byte cross-reset store.
 * No physical PMIC PPID or register address is assumed. */
#define MUYU_GUARD_SLOT_BYTES     8u
#define MUYU_GUARD_REL_REQUEST    0u /* +0..+1: one-shot request [target, ~target] */
#define MUYU_GUARD_REL_LAUNCHER   2u /* +2..+3: launcher attempts [launcher, ~launcher] */
#define MUYU_GUARD_REL_MACOS      4u /* +4..+5: [(boot_bin<<4)|macos, ~val] */
#define MUYU_GUARD_REL_LINUX      6u /* +6..+7: linux attempts [linux_os, ~linux_os] */

/* One-shot request target IDs (protocol-level, matching handoff.h). */
#define MUYU_REQ_NONE             0u
#define MUYU_REQ_ANDROID          1u
#define MUYU_REQ_MACOS            2u
#define MUYU_REQ_LINUX            3u
#define MUYU_REQ_MENU             4u
#define MUYU_REQ_FASTBOOT         5u

/* Protocol-level 2-byte boot-stage marker values (matching handoff.h). */
#define MUYU_STAGE_NONE           0x00u
#define MUYU_STAGE_STAGE0         0xB1u
#define MUYU_STAGE_UEFI           0xB2u
#define MUYU_STAGE_DARWINBOOT     0xB3u
#define MUYU_STAGE_XNU            0xB4u

struct muyu_guard_snapshot {
	muyu_u64 magic;        /*  0: MUYU_GUARD_MAGIC */
	muyu_u32 version;      /*  8: MUYU_GUARD_VERSION */
	muyu_u32 flags;        /* 12: MUYU_GF_* */
	muyu_u8  launcher;     /* 16: 0..15 */
	muyu_u8  boot_bin;     /* 17: 0..15 */
	muyu_u8  macos;        /* 18: 0..15 */
	muyu_u8  linux_os;     /* 19: 0..15 */
	muyu_u8  active_slot;  /* 20: 0=BOOT.BIN, 1=BOOT.PREV.BIN */
	muyu_u8  reserved[7];  /* 21: must all be 0 */
	muyu_u32 crc32;        /* 28: IEEE 802.3 CRC-32 over bytes 0..27 */
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct muyu_guard_snapshot) == MUYU_GUARD_SNAPSHOT_BYTES,
               "muyu_guard_snapshot must be exactly 32 bytes");
#else
typedef char muyu_guard_snapshot_size_check[
	(sizeof(struct muyu_guard_snapshot) == MUYU_GUARD_SNAPSHOT_BYTES) ? 1 : -1];
#endif

#if (defined(__GNUC__) || defined(__clang__)) && \
    defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(__builtin_offsetof(struct muyu_guard_snapshot, crc32) == MUYU_GUARD_SNAPSHOT_BODY,
               "muyu_guard_snapshot.crc32 must sit at byte offset 28");
#endif

/* ---- Error codes, events, actions, and launcher policy types ---- */

enum muyu_guard_err {
	MUYU_OK                =  0,
	MUYU_ERR_ARG           = -1,
	MUYU_ERR_IO            = -2, /* underlying read8/write8 callback failed */
	MUYU_ERR_READBACK      = -3, /* read-back bytes did not match written bytes */
	MUYU_ERR_UNPAIRED      = -4, /* value ^ complement != 0xFF (torn/corrupt pair) */
	MUYU_ERR_RANGE         = -5, /* counter > 15 or invalid slot/target */
	MUYU_ERR_FOREIGN_STAGE = -6, /* non-zero foreign stage marker refused */
	MUYU_ERR_CORRUPT       = -7  /* snapshot failed integrity validation */
};

enum muyu_guard_event {
	MUYU_EV_STAGE0_ENTER = 0,
	MUYU_EV_UEFI_LAUNCH_PRIMARY,
	MUYU_EV_DARWIN_PRE_EXIT_OK,   /* about to ExitBootServices; record attempt */
	MUYU_EV_DARWIN_PRIMARY_FAIL,  /* BOOT.BIN failed before ExitBootServices */
	MUYU_EV_DARWIN_PREV_FAIL,     /* BOOT.PREV.BIN failed before ExitBootServices */
	MUYU_EV_BOOT_HEALTHY,         /* desktop ready: zero counters + read-back verify */
	MUYU_EV_USER_REQUEST_ANDROID,  /* write one-shot Android request and clear launcher */
	MUYU_EV_SDAM_IO_ERROR,         /* read/write/read-back failure reported */
	MUYU_EV_USER_REQUEST_FASTBOOT  /* write one-shot Fastboot request (STAGE0_ID_FASTBOOT = 5) */
};

enum muyu_guard_action {
	MUYU_ACT_NONE = 0,
	MUYU_ACT_BOOT_PRIMARY,        /* load \EFI\DARWIN\BOOT.BIN */
	MUYU_ACT_BOOT_PREV,           /* fall back to \EFI\DARWIN\BOOT.PREV.BIN */
	MUYU_ACT_PAUSE_MENU,          /* stop auto-boot and stay in menu */
	MUYU_ACT_COLD_RESET,          /* first launcher failure cold reset */
	MUYU_ACT_TERMINAL,            /* terminal state: Fastboot or shutdown per VBUS */
	MUYU_ACT_HANDOFF_ANDROID      /* hand back to stock Android via Stage 0 */
};

enum muyu_vbus_state {
	MUYU_VBUS_UNKNOWN = -1, /* read failed or unavailable -> Fastboot */
	MUYU_VBUS_ABSENT  =  0, /* confirmed unplugged -> shutdown */
	MUYU_VBUS_PRESENT =  1  /* confirmed plugged -> Fastboot */
};

enum muyu_terminal_mode {
	MUYU_TERM_NONE     = 0,
	MUYU_TERM_FASTBOOT = 1,
	MUYU_TERM_SHUTDOWN = 2
};

struct muyu_launcher_plan {
	int                     try_primary;
	int                     try_prev;
	enum muyu_guard_action  on_timeout;
	enum muyu_terminal_mode terminal;
};

/* Abstracted byte storage callbacks (relative offsets 0..7 for guard mailbox,
 * 0..1 for stage marker). Both read8 and write8 are required for verified
 * writes and boot-healthy clears. */
typedef int (*muyu_byte_read_fn)(void *ctx, muyu_u8 rel, muyu_u8 *val_out);
typedef int (*muyu_byte_write_fn)(void *ctx, muyu_u8 rel, muyu_u8 val);

struct muyu_guard_io {
	muyu_byte_read_fn  read8;
	muyu_byte_write_fn write8;
	void              *ctx;
};

struct muyu_guard_input {
	enum muyu_vbus_state vbus;
	int                  have_android;
};

struct muyu_guard_step_out {
	enum muyu_guard_action  action;
	enum muyu_guard_err     err;
	enum muyu_terminal_mode terminal;
	int                     snapshot_bad;
	unsigned                request_target;
};

/* ---- Primitives ---- */

muyu_u32 muyu_crc32(const muyu_u8 *data, muyu_size len);
muyu_u8  muyu_sat_inc_u8(muyu_u8 value);
int      muyu_ct_memeq(const muyu_u8 *a, const muyu_u8 *b, muyu_size len);

/* ---- Snapshot helpers ---- */

void muyu_guard_snapshot_init(struct muyu_guard_snapshot *snap, int has_prev);
void muyu_guard_snapshot_reset_safe(struct muyu_guard_snapshot *snap, int has_prev);
void muyu_guard_snapshot_seal(struct muyu_guard_snapshot *snap);
int  muyu_guard_snapshot_valid(const struct muyu_guard_snapshot *snap);

/* ---- Value/complement pair storage helpers ---- */

enum muyu_guard_err muyu_guard_pair_read(
	const struct muyu_guard_io *io,
	muyu_u8 rel,
	muyu_u8 *val_out,
	int *was_present_out);

enum muyu_guard_err muyu_guard_pair_write(
	const struct muyu_guard_io *io,
	muyu_u8 rel,
	muyu_u8 val,
	int clear_when_zero);

/* Zero only launcher (+2..+3), boot_bin/macos (+4..+5), and linux_os (+6..+7),
 * value byte first, with mandatory read-back check. Leaves request (+0..+1)
 * and any external stage marker untouched. */
enum muyu_guard_err muyu_guard_clear_counters(const struct muyu_guard_io *io);

/* Read current/previous stage marker (rel 0/1) and write `stage` only when
 * existing bytes are 0x00 or our own MUYU_STAGE_* values. */
enum muyu_guard_err muyu_guard_stage_write(
	const struct muyu_guard_io *stage_io,
	muyu_u8 stage);

/* ---- Launcher protection and boot guard state machine ---- */

void muyu_guard_launcher_plan(
	muyu_u8 prior_launcher_attempts,
	enum muyu_vbus_state vbus,
	struct muyu_launcher_plan *out);

void muyu_guard_launcher_timeout(
	struct muyu_guard_snapshot *snap,
	enum muyu_vbus_state vbus,
	const struct muyu_guard_io *io,
	struct muyu_guard_step_out *out);

void muyu_guard_step(
	struct muyu_guard_snapshot *snap,
	enum muyu_guard_event event,
	const struct muyu_guard_input *in,
	const struct muyu_guard_io *io,
	struct muyu_guard_step_out *out);

/* ---- macos_nvram dual-slot boot_guard bridge (boot/guard/boot_guard.h) ---- */

struct boot_guard_io;

/* Load the four persistent attempt counters from macos_nvram into `snap`
 * (clamping to MUYU_GUARD_ATTEMPT_CAP for snapshot integrity) and re-seal. */
enum muyu_guard_err muyu_guard_nvram_load(
	struct muyu_guard_snapshot *snap,
	const struct boot_guard_io *nvram);

/* Persist `snap`'s four attempt counters into macos_nvram dual-slot storage. */
enum muyu_guard_err muyu_guard_nvram_save(
	const struct muyu_guard_snapshot *snap,
	const struct boot_guard_io *nvram);

/* Handle boot-healthy against macos_nvram (zeroes the four counters in
 * macos_nvram without touching the SDAM2 one-shot request cell) and updates
 * `snap` with MUYU_GF_HEALTHY_SEEN on verified success. */
enum muyu_guard_err muyu_guard_nvram_boot_healthy(
	struct muyu_guard_snapshot *snap,
	const struct boot_guard_io *nvram);

/* ---- AVB footer + AVB0 vbmeta + AvbHashDescriptor verifier ---- */

#define MUYU_AVB_FOOTER_BYTES 64u
#define MUYU_AVB_HEADER_BYTES 256u
#define MUYU_AVB_TAG_PROPERTY 0u
#define MUYU_AVB_TAG_HASH     2u
#define MUYU_AVB_HASH_HDR_MIN 116u
#define MUYU_AVB_SHA256_BYTES 32u
#define MUYU_AVB_SHA512_BYTES 64u

enum muyu_avb_hash_alg {
	MUYU_AVB_HASH_SHA256 = 0,
	MUYU_AVB_HASH_SHA512 = 1
};

enum muyu_avb_err {
	MUYU_AVB_OK                =  0,
	MUYU_AVB_ERR_ARG           = -1,
	MUYU_AVB_ERR_TRUNCATED     = -2,
	MUYU_AVB_ERR_FOOTER_MAGIC  = -3,
	MUYU_AVB_ERR_FOOTER_BOUNDS = -4,
	MUYU_AVB_ERR_VBMETA_MAGIC  = -5,
	MUYU_AVB_ERR_VBMETA_BOUNDS = -6,
	MUYU_AVB_ERR_DESC_ALIGN    = -7,
	MUYU_AVB_ERR_DESC_BOUNDS   = -8,
	MUYU_AVB_ERR_PROP_INVALID  = -9,
	MUYU_AVB_ERR_DUP_HASH_DESC = -10,
	MUYU_AVB_ERR_NO_HASH_DESC  = -11,
	MUYU_AVB_ERR_HASH_DESC     = -12,
	MUYU_AVB_ERR_HASH_ALG      = -13,
	MUYU_AVB_ERR_DIGEST_LEN    = -14,
	MUYU_AVB_ERR_HASH_FAIL     = -15,
	MUYU_AVB_ERR_DIGEST_MISMATCH = -16,
	MUYU_AVB_ERR_PARTITION     = -17
};

typedef int (*muyu_avb_hash_fn)(
	void *ctx,
	enum muyu_avb_hash_alg alg,
	const muyu_u8 *salt,
	muyu_size salt_len,
	const muyu_u8 *payload,
	muyu_size payload_len,
	muyu_u8 *digest_out,
	muyu_size digest_cap,
	muyu_size *digest_len_out);

struct muyu_avb_hash_cb {
	muyu_avb_hash_fn compute;
	void            *ctx;
};

struct muyu_avb_info {
	muyu_u32               footer_version_major;
	muyu_u32               footer_version_minor;
	muyu_u64               original_size;
	muyu_u64               partition_size;
	muyu_u64               vbmeta_offset;
	muyu_u64               vbmeta_size;
	muyu_u32               algorithm;
	muyu_u64               rollback_index;
	muyu_u32               rollback_index_location;
	muyu_u32               flags;
	enum muyu_avb_hash_alg hash_alg;
	muyu_u32               prop_count;
};

/* Parse and verify a sealed AVB boot partition image:
 *   - 64-byte "AVBf" footer at end of image;
 *   - "AVB0" vbmeta header and overflow-checked auth/aux/descriptor bounds;
 *   - 8-byte aligned descriptor table and AvbPropertyDescriptor validation;
 *   - exactly one AvbHashDescriptor (tag 2) with img_len == original_size,
 *     algorithm sha256 or sha512, constant-time digest match via hash_cb,
 *     and partition_name strictly equal to "boot". */
enum muyu_avb_err muyu_avb_verify_image(
	const muyu_u8 *data,
	muyu_size image_size,
	const struct muyu_avb_hash_cb *hash_cb,
	struct muyu_avb_info *info_out);

#ifdef __cplusplus
}
#endif

#endif /* BOOT_STAGE0_MUYU_GUARD_H */
