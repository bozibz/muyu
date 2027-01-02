/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Pure C11 freestanding implementation of the muyu Stage 0 boot guard state
 * machine and AVB footer/vbmeta hash-descriptor verifier.
 *
 * Host-side prototype only; NOT hardware-verified. No external headers used.
 */
#include "muyu_guard.h"
#include "../guard/boot_guard.h"

#define MUYU_NULL ((void *)0)

static void muyu_zero_bytes(muyu_u8 *dst, muyu_size len)
{
	muyu_size i;

	for (i = 0u; i < len; ++i) {
		dst[i] = 0u;
	}
}

static muyu_u32 muyu_read_be32(const muyu_u8 *p)
{
	return ((muyu_u32)p[0] << 24) |
	       ((muyu_u32)p[1] << 16) |
	       ((muyu_u32)p[2] << 8) |
	       (muyu_u32)p[3];
}

static muyu_u64 muyu_read_be64(const muyu_u8 *p)
{
	return ((muyu_u64)muyu_read_be32(p) << 32) |
	       (muyu_u64)muyu_read_be32(p + 4u);
}

static int muyu_stage_is_ours(muyu_u8 val)
{
	return val >= MUYU_STAGE_STAGE0 && val <= MUYU_STAGE_XNU;
}

static int muyu_valid_pair_rel(muyu_u8 rel)
{
	return rel == MUYU_GUARD_REL_REQUEST ||
	       rel == MUYU_GUARD_REL_LAUNCHER ||
	       rel == MUYU_GUARD_REL_MACOS ||
	       rel == MUYU_GUARD_REL_LINUX;
}

static int muyu_is_request_target(unsigned target)
{
	return target >= MUYU_REQ_ANDROID && target <= MUYU_REQ_FASTBOOT;
}

/* ---- Primitives ---- */

muyu_u32 muyu_crc32(const muyu_u8 *data, muyu_size len)
{
	muyu_u32 crc = 0xFFFFFFFFu;
	muyu_size i;
	unsigned bit;

	if (!data && len > 0u) {
		return 0u;
	}
	for (i = 0u; i < len; ++i) {
		crc ^= (muyu_u32)data[i];
		for (bit = 0u; bit < 8u; ++bit) {
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
		}
	}
	return ~crc;
}

muyu_u8 muyu_sat_inc_u8(muyu_u8 value)
{
	if (value < MUYU_GUARD_ATTEMPT_CAP) {
		return (muyu_u8)(value + 1u);
	}
	return (muyu_u8)MUYU_GUARD_ATTEMPT_CAP;
}

int muyu_ct_memeq(const muyu_u8 *a, const muyu_u8 *b, muyu_size len)
{
	volatile muyu_u8 diff = 0u;
	muyu_size i;

	if (!a || !b) {
		return 0;
	}
	for (i = 0u; i < len; ++i) {
		diff = (muyu_u8)(diff | (muyu_u8)(a[i] ^ b[i]));
	}
	return (diff == 0u) ? 1 : 0;
}

/* ---- Snapshot helpers ---- */

void muyu_guard_snapshot_seal(struct muyu_guard_snapshot *snap)
{
	unsigned i;

	if (!snap) {
		return;
	}
	snap->magic = MUYU_GUARD_MAGIC;
	snap->version = MUYU_GUARD_VERSION;
	for (i = 0u; i < 7u; ++i) {
		snap->reserved[i] = 0u;
	}
	snap->crc32 = muyu_crc32((const muyu_u8 *)snap, MUYU_GUARD_SNAPSHOT_BODY);
}

void muyu_guard_snapshot_init(struct muyu_guard_snapshot *snap, int has_prev)
{
	if (!snap) {
		return;
	}
	muyu_zero_bytes((muyu_u8 *)snap, sizeof(*snap));
	snap->flags = has_prev ? MUYU_GF_HAS_PREV : 0u;
	snap->active_slot = MUYU_SLOT_PRIMARY;
	muyu_guard_snapshot_seal(snap);
}

void muyu_guard_snapshot_reset_safe(struct muyu_guard_snapshot *snap, int has_prev)
{
	if (!snap) {
		return;
	}
	muyu_zero_bytes((muyu_u8 *)snap, sizeof(*snap));
	snap->flags = (has_prev ? MUYU_GF_HAS_PREV : 0u) |
	              MUYU_GF_CLEAR_ERR | MUYU_GF_FORCE_MENU;
	snap->active_slot = MUYU_SLOT_PRIMARY;
	muyu_guard_snapshot_seal(snap);
}

int muyu_guard_snapshot_valid(const struct muyu_guard_snapshot *snap)
{
	unsigned i;

	if (!snap) {
		return 0;
	}
	if (snap->magic != MUYU_GUARD_MAGIC || snap->version != MUYU_GUARD_VERSION) {
		return 0;
	}
	if ((snap->flags & ~MUYU_GF_ALL_MASK) != 0u) {
		return 0;
	}
	if (snap->launcher > MUYU_GUARD_ATTEMPT_CAP ||
	    snap->boot_bin > MUYU_GUARD_ATTEMPT_CAP ||
	    snap->macos > MUYU_GUARD_ATTEMPT_CAP ||
	    snap->linux_os > MUYU_GUARD_ATTEMPT_CAP) {
		return 0;
	}
	if (snap->active_slot != MUYU_SLOT_PRIMARY &&
	    snap->active_slot != MUYU_SLOT_PREV) {
		return 0;
	}
	for (i = 0u; i < 7u; ++i) {
		if (snap->reserved[i] != 0u) {
			return 0;
		}
	}
	return muyu_crc32((const muyu_u8 *)snap, MUYU_GUARD_SNAPSHOT_BODY) == snap->crc32;
}

/* ---- Value/complement pair storage helpers ---- */

enum muyu_guard_err muyu_guard_pair_read(
	const struct muyu_guard_io *io,
	muyu_u8 rel,
	muyu_u8 *val_out,
	int *was_present_out)
{
	muyu_u8 b0 = 0u;
	muyu_u8 b1 = 0u;

	if (val_out) {
		*val_out = 0u;
	}
	if (was_present_out) {
		*was_present_out = 0;
	}
	if (!io || !io->read8 || !val_out || !muyu_valid_pair_rel(rel)) {
		return MUYU_ERR_ARG;
	}
	if (io->read8(io->ctx, rel, &b0) != 0 ||
	    io->read8(io->ctx, (muyu_u8)(rel + 1u), &b1) != 0) {
		return MUYU_ERR_IO;
	}
	if (b0 == 0u && b1 == 0u) {
		*val_out = 0u;
		if (was_present_out) {
			*was_present_out = 0;
		}
		return MUYU_OK;
	}
	if ((muyu_u8)(b0 ^ b1) != 0xFFu) {
		return MUYU_ERR_UNPAIRED;
	}
	*val_out = b0;
	if (was_present_out) {
		*was_present_out = 1;
	}
	return MUYU_OK;
}

enum muyu_guard_err muyu_guard_pair_write(
	const struct muyu_guard_io *io,
	muyu_u8 rel,
	muyu_u8 val,
	int clear_when_zero)
{
	muyu_u8 reg0;
	muyu_u8 reg1;
	muyu_u8 b0;
	muyu_u8 b1;
	muyu_u8 rb0;
	muyu_u8 rb1;

	/* Require both read8 and write8 so read-back verification cannot be skipped. */
	if (!io || !io->read8 || !io->write8 || !muyu_valid_pair_rel(rel)) {
		return MUYU_ERR_ARG;
	}
	reg0 = rel;
	reg1 = (muyu_u8)(rel + 1u);

	if (clear_when_zero && val == 0u) {
		/* Zero value byte first so a torn clear never forms a valid pair. */
		b0 = 0u;
		b1 = 0u;
		if (io->write8(io->ctx, reg0, b0) != 0 ||
		    io->write8(io->ctx, reg1, b1) != 0) {
			return MUYU_ERR_IO;
		}
	} else {
		/* Write complement byte first so a torn write never forms a valid pair. */
		b0 = val;
		b1 = (muyu_u8)(~val);
		if (io->write8(io->ctx, reg1, b1) != 0 ||
		    io->write8(io->ctx, reg0, b0) != 0) {
			return MUYU_ERR_IO;
		}
	}

	rb0 = (muyu_u8)(~b0);
	rb1 = (muyu_u8)(~b1);
	if (io->read8(io->ctx, reg0, &rb0) != 0 ||
	    io->read8(io->ctx, reg1, &rb1) != 0) {
		return MUYU_ERR_IO;
	}
	if (rb0 != b0 || rb1 != b1) {
		return MUYU_ERR_READBACK;
	}
	return MUYU_OK;
}

enum muyu_guard_err muyu_guard_clear_counters(const struct muyu_guard_io *io)
{
	enum muyu_guard_err err;

	if (!io || !io->read8 || !io->write8) {
		return MUYU_ERR_ARG;
	}
	err = muyu_guard_pair_write(io, MUYU_GUARD_REL_LAUNCHER, 0u, 1);
	if (err != MUYU_OK) {
		return err;
	}
	err = muyu_guard_pair_write(io, MUYU_GUARD_REL_MACOS, 0u, 1);
	if (err != MUYU_OK) {
		return err;
	}
	return muyu_guard_pair_write(io, MUYU_GUARD_REL_LINUX, 0u, 1);
}

enum muyu_guard_err muyu_guard_stage_write(
	const struct muyu_guard_io *stage_io,
	muyu_u8 stage)
{
	muyu_u8 cur = 0u;
	muyu_u8 prev = 0u;
	muyu_u8 rb = 0u;
	int rotate = 0;

	if (!stage_io || !stage_io->read8 || !stage_io->write8 ||
	    !muyu_stage_is_ours(stage)) {
		return MUYU_ERR_ARG;
	}
	if (stage_io->read8(stage_io->ctx, 0u, &cur) != 0 ||
	    stage_io->read8(stage_io->ctx, 1u, &prev) != 0) {
		return MUYU_ERR_IO;
	}
	if ((cur != MUYU_STAGE_NONE && !muyu_stage_is_ours(cur)) ||
	    (prev != MUYU_STAGE_NONE && !muyu_stage_is_ours(prev))) {
		return MUYU_ERR_FOREIGN_STAGE;
	}
	rotate = (stage == MUYU_STAGE_STAGE0) ||
	         (cur != MUYU_STAGE_NONE && stage < cur);
	if (rotate) {
		rb = (muyu_u8)(~cur);
		if (stage_io->write8(stage_io->ctx, 1u, cur) != 0 ||
		    stage_io->read8(stage_io->ctx, 1u, &rb) != 0) {
			return MUYU_ERR_IO;
		}
		if (rb != cur) {
			return MUYU_ERR_READBACK;
		}
	}
	rb = (muyu_u8)(~stage);
	if (stage_io->write8(stage_io->ctx, 0u, stage) != 0 ||
	    stage_io->read8(stage_io->ctx, 0u, &rb) != 0) {
		return MUYU_ERR_IO;
	}
	if (rb != stage) {
		return MUYU_ERR_READBACK;
	}
	return MUYU_OK;
}

/* ---- Launcher protection and boot guard state machine ---- */

static enum muyu_terminal_mode muyu_terminal_for_vbus(enum muyu_vbus_state vbus)
{
	return (vbus == MUYU_VBUS_ABSENT) ? MUYU_TERM_SHUTDOWN : MUYU_TERM_FASTBOOT;
}

static void muyu_init_step_out(struct muyu_guard_step_out *out)
{
	out->action = MUYU_ACT_PAUSE_MENU;
	out->err = MUYU_OK;
	out->terminal = MUYU_TERM_NONE;
	out->snapshot_bad = 0;
	out->request_target = MUYU_REQ_NONE;
}

static enum muyu_guard_action muyu_select_macos_action(
	const struct muyu_guard_snapshot *snap)
{
	int has_prev = (snap->flags & MUYU_GF_HAS_PREV) != 0u;
	muyu_u8 max_mb;

	if ((snap->flags & (MUYU_GF_CLEAR_ERR | MUYU_GF_FORCE_MENU)) != 0u) {
		return MUYU_ACT_PAUSE_MENU;
	}
	if (!has_prev) {
		max_mb = (snap->boot_bin >= snap->macos) ? snap->boot_bin : snap->macos;
		return (max_mb >= MUYU_GUARD_MAX_ATTEMPTS)
			? MUYU_ACT_PAUSE_MENU
			: MUYU_ACT_BOOT_PRIMARY;
	}
	if (snap->macos >= MUYU_GUARD_MAX_PREV_TOTAL) {
		return MUYU_ACT_PAUSE_MENU;
	}
	if (snap->boot_bin >= MUYU_GUARD_MAX_ATTEMPTS) {
		return MUYU_ACT_BOOT_PREV;
	}
	return MUYU_ACT_BOOT_PRIMARY;
}

static enum muyu_guard_err muyu_persist_darwin_counters(
	const struct muyu_guard_io *io,
	const struct muyu_guard_snapshot *snap)
{
	enum muyu_guard_err err;
	muyu_u8 packed;

	if (!io) {
		return MUYU_OK;
	}
	err = muyu_guard_pair_write(io, MUYU_GUARD_REL_LAUNCHER, snap->launcher, 1);
	if (err != MUYU_OK) {
		return err;
	}
	packed = (muyu_u8)(((snap->boot_bin & 0x0Fu) << 4) | (snap->macos & 0x0Fu));
	return muyu_guard_pair_write(io, MUYU_GUARD_REL_MACOS, packed, 1);
}

void muyu_guard_launcher_plan(
	muyu_u8 prior_launcher_attempts,
	enum muyu_vbus_state vbus,
	struct muyu_launcher_plan *out)
{
	if (!out) {
		return;
	}
	out->try_primary = (prior_launcher_attempts < MUYU_GUARD_MAX_ATTEMPTS) ? 1 : 0;
	out->try_prev = (prior_launcher_attempts < MUYU_GUARD_MAX_PREV_TOTAL) ? 1 : 0;
	out->terminal = muyu_terminal_for_vbus(vbus);
	out->on_timeout = (((unsigned)prior_launcher_attempts + 1u) >= MUYU_GUARD_MAX_ATTEMPTS)
		? MUYU_ACT_TERMINAL
		: MUYU_ACT_COLD_RESET;
}

void muyu_guard_launcher_timeout(
	struct muyu_guard_snapshot *snap,
	enum muyu_vbus_state vbus,
	const struct muyu_guard_io *io,
	struct muyu_guard_step_out *out)
{
	struct muyu_launcher_plan plan;
	muyu_u8 next_launcher;
	enum muyu_guard_err err;

	if (!out) {
		return;
	}
	muyu_init_step_out(out);
	if (!muyu_guard_snapshot_valid(snap)) {
		out->snapshot_bad = 1;
		out->err = MUYU_ERR_CORRUPT;
		out->action = MUYU_ACT_PAUSE_MENU;
		return;
	}

	muyu_guard_launcher_plan(snap->launcher, vbus, &plan);
	next_launcher = muyu_sat_inc_u8(snap->launcher);
	if (io) {
		err = muyu_guard_pair_write(io, MUYU_GUARD_REL_LAUNCHER, next_launcher, 1);
		if (err != MUYU_OK) {
			snap->flags |= MUYU_GF_CLEAR_ERR;
			snap->flags &= ~MUYU_GF_HEALTHY_SEEN;
			muyu_guard_snapshot_seal(snap);
			out->err = err;
			out->action = MUYU_ACT_TERMINAL;
			out->terminal = plan.terminal;
			return;
		}
	}
	snap->launcher = next_launcher;
	snap->flags &= ~MUYU_GF_HEALTHY_SEEN;
	muyu_guard_snapshot_seal(snap);

	out->action = plan.on_timeout;
	if (plan.on_timeout == MUYU_ACT_TERMINAL) {
		out->terminal = plan.terminal;
	}
}

void muyu_guard_step(
	struct muyu_guard_snapshot *snap,
	enum muyu_guard_event event,
	const struct muyu_guard_input *in,
	const struct muyu_guard_io *io,
	struct muyu_guard_step_out *out)
{
	enum muyu_vbus_state vbus = in ? in->vbus : MUYU_VBUS_UNKNOWN;
	int have_android = in ? (in->have_android != 0) : 0;
	enum muyu_guard_err err;
	enum muyu_guard_action act;
	struct muyu_launcher_plan plan;
	int has_prev;

	if (!out) {
		return;
	}
	muyu_init_step_out(out);

	/* Fail closed on any invalid/corrupt snapshot before mutating state. */
	if (!muyu_guard_snapshot_valid(snap)) {
		out->snapshot_bad = 1;
		out->err = MUYU_ERR_CORRUPT;
		out->action = MUYU_ACT_PAUSE_MENU;
		return;
	}

	has_prev = (snap->flags & MUYU_GF_HAS_PREV) != 0u;

	switch (event) {
	case MUYU_EV_STAGE0_ENTER:
		act = muyu_select_macos_action(snap);
		if (act == MUYU_ACT_BOOT_PREV) {
			snap->active_slot = MUYU_SLOT_PREV;
		} else if (act == MUYU_ACT_BOOT_PRIMARY) {
			snap->active_slot = MUYU_SLOT_PRIMARY;
		}
		muyu_guard_snapshot_seal(snap);
		out->action = act;
		break;

	case MUYU_EV_UEFI_LAUNCH_PRIMARY:
		if ((snap->flags & (MUYU_GF_CLEAR_ERR | MUYU_GF_FORCE_MENU)) != 0u) {
			out->action = MUYU_ACT_PAUSE_MENU;
			break;
		}
		muyu_guard_launcher_plan(snap->launcher, vbus, &plan);
		if (!plan.try_primary) {
			out->action = MUYU_ACT_TERMINAL;
			out->terminal = plan.terminal;
			break;
		}
		act = muyu_select_macos_action(snap);
		if (act == MUYU_ACT_PAUSE_MENU) {
			out->action = MUYU_ACT_PAUSE_MENU;
			break;
		}
		snap->launcher = muyu_sat_inc_u8(snap->launcher);
		snap->active_slot = (act == MUYU_ACT_BOOT_PREV)
			? MUYU_SLOT_PREV
			: MUYU_SLOT_PRIMARY;
		snap->flags &= ~MUYU_GF_HEALTHY_SEEN;
		if (io) {
			err = muyu_guard_pair_write(io, MUYU_GUARD_REL_LAUNCHER, snap->launcher, 1);
			if (err != MUYU_OK) {
				snap->flags |= MUYU_GF_CLEAR_ERR;
				muyu_guard_snapshot_seal(snap);
				out->err = err;
				out->action = MUYU_ACT_PAUSE_MENU;
				break;
			}
		}
		muyu_guard_snapshot_seal(snap);
		out->action = act;
		break;

	case MUYU_EV_DARWIN_PRE_EXIT_OK:
		snap->launcher = 0u;
		if (snap->active_slot == MUYU_SLOT_PREV) {
			if (snap->boot_bin < MUYU_GUARD_MAX_ATTEMPTS) {
				snap->boot_bin = MUYU_GUARD_MAX_ATTEMPTS;
			}
			act = MUYU_ACT_BOOT_PREV;
		} else {
			snap->boot_bin = muyu_sat_inc_u8(snap->boot_bin);
			act = MUYU_ACT_BOOT_PRIMARY;
		}
		snap->macos = muyu_sat_inc_u8(snap->macos);
		snap->flags &= ~MUYU_GF_HEALTHY_SEEN;
		err = muyu_persist_darwin_counters(io, snap);
		if (err != MUYU_OK) {
			snap->flags |= MUYU_GF_CLEAR_ERR;
			muyu_guard_snapshot_seal(snap);
			out->err = err;
			out->action = MUYU_ACT_PAUSE_MENU;
			break;
		}
		muyu_guard_snapshot_seal(snap);
		out->action = act;
		break;

	case MUYU_EV_DARWIN_PRIMARY_FAIL:
		snap->launcher = 0u;
		if (snap->boot_bin < MUYU_GUARD_MAX_ATTEMPTS) {
			snap->boot_bin = MUYU_GUARD_MAX_ATTEMPTS;
		}
		snap->flags &= ~MUYU_GF_HEALTHY_SEEN;
		if (has_prev && snap->macos < MUYU_GUARD_MAX_PREV_TOTAL) {
			snap->macos = muyu_sat_inc_u8(snap->macos);
			snap->active_slot = MUYU_SLOT_PREV;
			act = MUYU_ACT_BOOT_PREV;
		} else {
			snap->macos = muyu_sat_inc_u8(snap->macos);
			act = MUYU_ACT_PAUSE_MENU;
		}
		err = muyu_persist_darwin_counters(io, snap);
		if (err != MUYU_OK) {
			snap->flags |= MUYU_GF_CLEAR_ERR;
			muyu_guard_snapshot_seal(snap);
			out->err = err;
			out->action = MUYU_ACT_PAUSE_MENU;
			break;
		}
		muyu_guard_snapshot_seal(snap);
		out->action = act;
		break;

	case MUYU_EV_DARWIN_PREV_FAIL:
		snap->launcher = 0u;
		if (snap->boot_bin < MUYU_GUARD_MAX_ATTEMPTS) {
			snap->boot_bin = MUYU_GUARD_MAX_ATTEMPTS;
		}
		snap->macos = muyu_sat_inc_u8(snap->macos);
		snap->active_slot = MUYU_SLOT_PREV;
		snap->flags &= ~MUYU_GF_HEALTHY_SEEN;
		err = muyu_persist_darwin_counters(io, snap);
		if (err != MUYU_OK) {
			snap->flags |= MUYU_GF_CLEAR_ERR;
			out->err = err;
		}
		muyu_guard_snapshot_seal(snap);
		out->action = MUYU_ACT_PAUSE_MENU;
		break;

	case MUYU_EV_BOOT_HEALTHY:
		/* Never report healthy without read-back verified zeroing. */
		err = muyu_guard_clear_counters(io);
		if (err != MUYU_OK) {
			snap->flags |= MUYU_GF_CLEAR_ERR;
			snap->flags &= ~MUYU_GF_HEALTHY_SEEN;
			muyu_guard_snapshot_seal(snap);
			out->err = err;
			out->action = MUYU_ACT_PAUSE_MENU;
			break;
		}
		snap->launcher = 0u;
		snap->boot_bin = 0u;
		snap->macos = 0u;
		snap->linux_os = 0u;
		snap->active_slot = MUYU_SLOT_PRIMARY;
		snap->flags &= ~MUYU_GF_CLEAR_ERR;
		snap->flags |= MUYU_GF_HEALTHY_SEEN;
		muyu_guard_snapshot_seal(snap);
		out->action = MUYU_ACT_NONE;
		break;

	case MUYU_EV_USER_REQUEST_ANDROID:
		if (!have_android || !muyu_is_request_target(MUYU_REQ_ANDROID)) {
			out->err = MUYU_ERR_RANGE;
			out->action = MUYU_ACT_PAUSE_MENU;
			break;
		}
		if (io) {
			err = muyu_guard_pair_write(io, MUYU_GUARD_REL_REQUEST, MUYU_REQ_ANDROID, 0);
			if (err != MUYU_OK) {
				snap->flags |= MUYU_GF_CLEAR_ERR;
				snap->flags &= ~MUYU_GF_HEALTHY_SEEN;
				muyu_guard_snapshot_seal(snap);
				out->err = err;
				out->action = MUYU_ACT_PAUSE_MENU;
				break;
			}
			err = muyu_guard_pair_write(io, MUYU_GUARD_REL_LAUNCHER, 0u, 1);
			if (err != MUYU_OK) {
				snap->flags |= MUYU_GF_CLEAR_ERR;
				snap->flags &= ~MUYU_GF_HEALTHY_SEEN;
				muyu_guard_snapshot_seal(snap);
				out->err = err;
				out->action = MUYU_ACT_PAUSE_MENU;
				break;
			}
		}
		snap->launcher = 0u;
		muyu_guard_snapshot_seal(snap);
		out->request_target = MUYU_REQ_ANDROID;
		out->action = MUYU_ACT_HANDOFF_ANDROID;
		break;

	case MUYU_EV_USER_REQUEST_FASTBOOT:
		if (io) {
			err = muyu_guard_pair_write(io, MUYU_GUARD_REL_REQUEST, MUYU_REQ_FASTBOOT, 0);
			if (err != MUYU_OK) {
				snap->flags |= MUYU_GF_CLEAR_ERR;
				snap->flags &= ~MUYU_GF_HEALTHY_SEEN;
				muyu_guard_snapshot_seal(snap);
				out->err = err;
				out->action = MUYU_ACT_PAUSE_MENU;
				break;
			}
		}
		out->request_target = MUYU_REQ_FASTBOOT;
		out->action = MUYU_ACT_TERMINAL;
		out->terminal = MUYU_TERM_FASTBOOT;
		break;

	case MUYU_EV_SDAM_IO_ERROR:
		snap->flags |= MUYU_GF_CLEAR_ERR;
		snap->flags &= ~MUYU_GF_HEALTHY_SEEN;
		muyu_guard_snapshot_seal(snap);
		out->err = MUYU_ERR_IO;
		out->action = MUYU_ACT_PAUSE_MENU;
		break;

	default:
		out->err = MUYU_ERR_ARG;
		out->action = MUYU_ACT_PAUSE_MENU;
		break;
	}
}

/* ---- macos_nvram dual-slot boot_guard bridge (boot/guard/boot_guard.h) ---- */

static muyu_u8 muyu_clamp_attempt(boot_guard_u8 val)
{
	return val > MUYU_GUARD_ATTEMPT_CAP ? (muyu_u8)MUYU_GUARD_ATTEMPT_CAP : (muyu_u8)val;
}

enum muyu_guard_err muyu_guard_nvram_load(
	struct muyu_guard_snapshot *snap,
	const struct boot_guard_io *nvram)
{
	struct boot_guard g;

	if (!snap || !nvram || !nvram->read) {
		return MUYU_ERR_ARG;
	}
	if (!muyu_guard_snapshot_valid(snap)) {
		return MUYU_ERR_CORRUPT;
	}
	boot_guard_read(nvram, &g);
	snap->launcher = muyu_clamp_attempt(g.launcher);
	snap->boot_bin = muyu_clamp_attempt(g.boot_bin);
	snap->macos    = muyu_clamp_attempt(g.macos);
	snap->linux_os = muyu_clamp_attempt(g.linux_os);
	if ((snap->flags & MUYU_GF_HAS_PREV) != 0u && snap->boot_bin >= MUYU_GUARD_MAX_ATTEMPTS) {
		snap->active_slot = MUYU_SLOT_PREV;
	} else {
		snap->active_slot = MUYU_SLOT_PRIMARY;
	}
	muyu_guard_snapshot_seal(snap);
	return MUYU_OK;
}

enum muyu_guard_err muyu_guard_nvram_save(
	const struct muyu_guard_snapshot *snap,
	const struct boot_guard_io *nvram)
{
	struct boot_guard g;

	if (!snap || !nvram || !nvram->read || !nvram->write) {
		return MUYU_ERR_ARG;
	}
	if (!muyu_guard_snapshot_valid(snap)) {
		return MUYU_ERR_CORRUPT;
	}
	g.launcher = (boot_guard_u8)snap->launcher;
	g.boot_bin = (boot_guard_u8)snap->boot_bin;
	g.macos    = (boot_guard_u8)snap->macos;
	g.linux_os = (boot_guard_u8)snap->linux_os;
	return boot_guard_write(nvram, &g) == 0 ? MUYU_OK : MUYU_ERR_IO;
}

enum muyu_guard_err muyu_guard_nvram_boot_healthy(
	struct muyu_guard_snapshot *snap,
	const struct boot_guard_io *nvram)
{
	struct boot_guard_state st;

	if (!snap || !nvram || !nvram->read || !nvram->write) {
		return MUYU_ERR_ARG;
	}
	if (!muyu_guard_snapshot_valid(snap)) {
		return MUYU_ERR_CORRUPT;
	}
	if (boot_guard_clear(nvram) != 0) {
		snap->flags |= MUYU_GF_CLEAR_ERR;
		snap->flags &= ~MUYU_GF_HEALTHY_SEEN;
		muyu_guard_snapshot_seal(snap);
		return MUYU_ERR_IO;
	}
	boot_guard_load(nvram, &st);
	if (st.slot < 0 ||
	    st.g.launcher != 0u || st.g.boot_bin != 0u ||
	    st.g.macos != 0u || st.g.linux_os != 0u) {
		snap->flags |= MUYU_GF_CLEAR_ERR;
		snap->flags &= ~MUYU_GF_HEALTHY_SEEN;
		muyu_guard_snapshot_seal(snap);
		return MUYU_ERR_READBACK;
	}
	snap->launcher = 0u;
	snap->boot_bin = 0u;
	snap->macos    = 0u;
	snap->linux_os = 0u;
	snap->active_slot = MUYU_SLOT_PRIMARY;
	snap->flags &= ~MUYU_GF_CLEAR_ERR;
	snap->flags |= MUYU_GF_HEALTHY_SEEN;
	muyu_guard_snapshot_seal(snap);
	return MUYU_OK;
}

/* ---- AVB footer + AVB0 vbmeta + AvbHashDescriptor verifier ---- */

static int muyu_avb_alg_match(const muyu_u8 field[32], const char *name, muyu_size name_len)
{
	muyu_size i;

	if (name_len >= 32u) {
		return 0;
	}
	for (i = 0u; i < name_len; ++i) {
		if (field[i] != (muyu_u8)name[i]) {
			return 0;
		}
	}
	return field[name_len] == 0u;
}

static int muyu_avb_bytes_contain(const muyu_u8 *buf, muyu_size len, muyu_u8 needle)
{
	muyu_size i;

	for (i = 0u; i < len; ++i) {
		if (buf[i] == needle) {
			return 1;
		}
	}
	return 0;
}

enum muyu_avb_err muyu_avb_verify_image(
	const muyu_u8 *data,
	muyu_size image_size,
	const struct muyu_avb_hash_cb *hash_cb,
	struct muyu_avb_info *info_out)
{
	const muyu_u8 *footer;
	const muyu_u8 *vb;
	muyu_u64 footer_start;
	muyu_u32 fver_major;
	muyu_u32 fver_minor;
	muyu_u64 orig_size;
	muyu_u64 vb_off;
	muyu_u64 vb_size;
	muyu_u64 auth_size;
	muyu_u64 aux_size;
	muyu_u32 alg;
	muyu_u64 desc_off;
	muyu_u64 desc_size;
	muyu_u64 rollback_index;
	muyu_u32 flags;
	muyu_u32 rollback_loc;
	muyu_u64 pos;
	muyu_u64 end;
	muyu_u32 prop_count = 0u;
	int seen_hash_desc = 0;
	int partition_is_boot = 0;
	enum muyu_avb_hash_alg hash_alg = MUYU_AVB_HASH_SHA256;

	if (!data || !hash_cb || !hash_cb->compute) {
		return MUYU_AVB_ERR_ARG;
	}
	if (info_out) {
		muyu_zero_bytes((muyu_u8 *)info_out, sizeof(*info_out));
	}
	if (image_size < MUYU_AVB_FOOTER_BYTES) {
		return MUYU_AVB_ERR_TRUNCATED;
	}

	footer_start = (muyu_u64)(image_size - MUYU_AVB_FOOTER_BYTES);
	footer = data + footer_start;
	if (footer[0] != 'A' || footer[1] != 'V' || footer[2] != 'B' || footer[3] != 'f') {
		return MUYU_AVB_ERR_FOOTER_MAGIC;
	}

	fver_major = muyu_read_be32(footer + 4u);
	fver_minor = muyu_read_be32(footer + 8u);
	orig_size  = muyu_read_be64(footer + 12u);
	vb_off     = muyu_read_be64(footer + 20u);
	vb_size    = muyu_read_be64(footer + 28u);

	/* Overflow-free footer bounds checks. */
	if (orig_size == 0u ||
	    orig_size > vb_off ||
	    vb_size < MUYU_AVB_HEADER_BYTES ||
	    vb_off > footer_start ||
	    vb_size > (footer_start - vb_off)) {
		return MUYU_AVB_ERR_FOOTER_BOUNDS;
	}
	if (orig_size > (muyu_u64)(~(muyu_size)0)) {
		return MUYU_AVB_ERR_FOOTER_BOUNDS;
	}

	vb = data + vb_off;
	if (vb[0] != 'A' || vb[1] != 'V' || vb[2] != 'B' || vb[3] != '0') {
		return MUYU_AVB_ERR_VBMETA_MAGIC;
	}

	auth_size      = muyu_read_be64(vb + 12u);
	aux_size       = muyu_read_be64(vb + 20u);
	alg            = muyu_read_be32(vb + 28u);
	desc_off       = muyu_read_be64(vb + 96u);
	desc_size      = muyu_read_be64(vb + 104u);
	rollback_index = muyu_read_be64(vb + 112u);
	flags          = muyu_read_be32(vb + 120u);
	rollback_loc   = muyu_read_be32(vb + 124u);

	/* Overflow-free vbmeta section bounds checks. */
	if (auth_size > (vb_size - MUYU_AVB_HEADER_BYTES) ||
	    aux_size > ((vb_size - MUYU_AVB_HEADER_BYTES) - auth_size)) {
		return MUYU_AVB_ERR_VBMETA_BOUNDS;
	}
	if ((desc_off & 7u) != 0u || (desc_size & 7u) != 0u) {
		return MUYU_AVB_ERR_DESC_ALIGN;
	}
	if (desc_off > aux_size || desc_size > (aux_size - desc_off)) {
		return MUYU_AVB_ERR_DESC_BOUNDS;
	}

	pos = MUYU_AVB_HEADER_BYTES + auth_size + desc_off;
	end = pos + desc_size;

	while (pos < end) {
		muyu_u64 tag;
		muyu_u64 num_bytes;
		const muyu_u8 *body;

		if ((end - pos) < 16u) {
			return MUYU_AVB_ERR_TRUNCATED;
		}
		tag = muyu_read_be64(vb + pos);
		num_bytes = muyu_read_be64(vb + pos + 8u);
		pos += 16u;

		if ((num_bytes & 7u) != 0u) {
			return MUYU_AVB_ERR_DESC_ALIGN;
		}
		if (num_bytes > (end - pos)) {
			return MUYU_AVB_ERR_DESC_BOUNDS;
		}
		body = vb + pos;
		pos += num_bytes;

		if (tag == MUYU_AVB_TAG_PROPERTY) {
			muyu_u64 klen;
			muyu_u64 vlen;
			muyu_u64 rem;
			muyu_u64 kend;
			muyu_u64 vend;

			if (num_bytes < 16u) {
				return MUYU_AVB_ERR_PROP_INVALID;
			}
			klen = muyu_read_be64(body);
			vlen = muyu_read_be64(body + 8u);
			if (klen == 0u || klen > (num_bytes - 16u)) {
				return MUYU_AVB_ERR_PROP_INVALID;
			}
			rem = (num_bytes - 16u) - klen;
			if (rem < 2u || vlen > (rem - 2u)) {
				return MUYU_AVB_ERR_PROP_INVALID;
			}
			kend = 16u + klen;
			vend = kend + 1u + vlen;
			if (body[kend] != 0u || body[vend] != 0u) {
				return MUYU_AVB_ERR_PROP_INVALID;
			}
			if (muyu_avb_bytes_contain(body + 16u, (muyu_size)klen, 0u) ||
			    muyu_avb_bytes_contain(body + 16u, (muyu_size)klen, (muyu_u8)':') ||
			    muyu_avb_bytes_contain(body + kend + 1u, (muyu_size)vlen, 0u)) {
				return MUYU_AVB_ERR_PROP_INVALID;
			}
			++prop_count;
		} else if (tag == MUYU_AVB_TAG_HASH) {
			muyu_u64 img_len;
			muyu_u32 nlen;
			muyu_u32 slen;
			muyu_u32 dlen;
			muyu_u64 avail;
			muyu_u64 nend;
			muyu_u64 send;
			muyu_size expected_len;
			muyu_u8 computed[MUYU_AVB_SHA512_BYTES];
			muyu_size computed_len = 0u;

			if (seen_hash_desc) {
				return MUYU_AVB_ERR_DUP_HASH_DESC;
			}
			if (num_bytes < MUYU_AVB_HASH_HDR_MIN) {
				return MUYU_AVB_ERR_HASH_DESC;
			}
			seen_hash_desc = 1;

			img_len = muyu_read_be64(body);
			if (muyu_avb_alg_match(body + 8u, "sha256", 6u)) {
				hash_alg = MUYU_AVB_HASH_SHA256;
				expected_len = MUYU_AVB_SHA256_BYTES;
			} else if (muyu_avb_alg_match(body + 8u, "sha512", 6u)) {
				hash_alg = MUYU_AVB_HASH_SHA512;
				expected_len = MUYU_AVB_SHA512_BYTES;
			} else {
				return MUYU_AVB_ERR_HASH_ALG;
			}

			nlen = muyu_read_be32(body + 40u);
			slen = muyu_read_be32(body + 44u);
			dlen = muyu_read_be32(body + 48u);
			avail = num_bytes - MUYU_AVB_HASH_HDR_MIN;

			if (img_len != orig_size || nlen == 0u ||
			    (muyu_u64)nlen > avail ||
			    (muyu_u64)slen > (avail - (muyu_u64)nlen) ||
			    (muyu_u64)dlen > ((avail - (muyu_u64)nlen) - (muyu_u64)slen)) {
				return MUYU_AVB_ERR_HASH_DESC;
			}
			if ((muyu_size)dlen != expected_len) {
				return MUYU_AVB_ERR_DIGEST_LEN;
			}

			nend = MUYU_AVB_HASH_HDR_MIN + (muyu_u64)nlen;
			send = nend + (muyu_u64)slen;

			partition_is_boot = (nlen == 4u &&
			                     body[MUYU_AVB_HASH_HDR_MIN + 0u] == 'b' &&
			                     body[MUYU_AVB_HASH_HDR_MIN + 1u] == 'o' &&
			                     body[MUYU_AVB_HASH_HDR_MIN + 2u] == 'o' &&
			                     body[MUYU_AVB_HASH_HDR_MIN + 3u] == 't');

			muyu_zero_bytes(computed, sizeof(computed));
			if (hash_cb->compute(hash_cb->ctx,
			                     hash_alg,
			                     body + nend,
			                     (muyu_size)slen,
			                     data,
			                     (muyu_size)orig_size,
			                     computed,
			                     sizeof(computed),
			                     &computed_len) != 0) {
				return MUYU_AVB_ERR_HASH_FAIL;
			}
			if (computed_len != expected_len) {
				return MUYU_AVB_ERR_DIGEST_LEN;
			}
			if (!muyu_ct_memeq(computed, body + send, expected_len)) {
				return MUYU_AVB_ERR_DIGEST_MISMATCH;
			}
		}
	}

	if (!seen_hash_desc) {
		return MUYU_AVB_ERR_NO_HASH_DESC;
	}
	if (!partition_is_boot) {
		return MUYU_AVB_ERR_PARTITION;
	}

	if (info_out) {
		info_out->footer_version_major = fver_major;
		info_out->footer_version_minor = fver_minor;
		info_out->original_size = orig_size;
		info_out->partition_size = (muyu_u64)image_size;
		info_out->vbmeta_offset = vb_off;
		info_out->vbmeta_size = vb_size;
		info_out->algorithm = alg;
		info_out->rollback_index = rollback_index;
		info_out->rollback_index_location = rollback_loc;
		info_out->flags = flags;
		info_out->hash_alg = hash_alg;
		info_out->prop_count = prop_count;
	}
	return MUYU_AVB_OK;
}
