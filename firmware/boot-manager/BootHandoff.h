/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Boot launcher, menu and DarwinBoot fallback policies over the Stage 0
 * handoff record (boot/stage0/handoff.h) and the boot guard counters
 * (boot/guard/boot_guard.h).
 *
 * Freestanding C11 / C++17 with no headers beyond those two, so the firmware
 * and the host tests compile the exact same logic.
 */
#ifndef ERHAI_BOOT_HANDOFF_H
#define ERHAI_BOOT_HANDOFF_H

#if defined(__has_include)
#  if __has_include("../../boot/stage0/handoff.h")
#    include "../../boot/stage0/handoff.h"
#  elif __has_include("stage0_handoff.h")
#    include "stage0_handoff.h"
#  else
#    include "../../../../package/UniXNUPkg/Library/UniXNULib/stage0_handoff.h"
#  endif
#else
#  include "stage0_handoff.h"
#endif

#if defined(__has_include)
#  if __has_include("../../boot/guard/boot_guard.h")
#    include "../../boot/guard/boot_guard.h"
#  elif __has_include("boot_guard.h")
#    include "boot_guard.h"
#  else
#    include "../../../../package/UniXNUPkg/Library/UniXNULib/boot_guard.h"
#  endif
#else
#  include "boot_guard.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* An entry or payload that failed this many times in a row is not retried automatically. */
#define BOOT_GUARD_PAUSE_ATTEMPTS    BOOT_GUARD_MAX_ATTEMPTS

/* "Install and update": the installer environment on the ESP (EFI/erhai-installer/), a Linux entry that is not
 * an installed system. It is never counted or paused, and it is where a paused macOS sends the menu. */
#define BOOT_INSTALLER_ENTRY         "installer"

/* Launcher (UniXNULaunchDxe) execution plan from prior `launcher_attempts`. */
enum boot_launcher_timeout {
    BOOT_LAUNCHER_COLD_RESET = 0, /* first failure waits 30 s then cold-resets */
    BOOT_LAUNCHER_TERMINAL   = 1  /* repeated failure waits 30 s then enters terminal state */
};

struct boot_launcher_plan {
    int                        try_primary; /* 1: attempt \EFI\UniXNU\UniXNU.efi */
    int                        try_prev;    /* 1: attempt \EFI\UniXNU\UniXNU.prev.efi */
    enum boot_launcher_timeout on_timeout;
};

static inline struct boot_launcher_plan boot_launcher_plan_for(stage0_u32 prior_launcher_attempts)
{
    struct boot_launcher_plan p;
    /* One boot adds 1 to launcher_attempts before reaching Stop(); on the 2nd consecutive
     * failure (`prior >= 1`, so `after >= 2`), Stop() enters the terminal state after 30 s. */
    p.try_primary = prior_launcher_attempts < BOOT_GUARD_PAUSE_ATTEMPTS;
    p.try_prev    = prior_launcher_attempts < (2U * BOOT_GUARD_PAUSE_ATTEMPTS);
    p.on_timeout  = ((prior_launcher_attempts + 1U) >= BOOT_GUARD_PAUSE_ATTEMPTS)
        ? BOOT_LAUNCHER_TERMINAL
        : BOOT_LAUNCHER_COLD_RESET;
    return p;
}

/* Terminal recovery state when no automatic boot path remains. */
enum boot_vbus_state {
    BOOT_VBUS_UNKNOWN = -1, /* no HLOS SPMI VBUS register or read failed -> Fastboot */
    BOOT_VBUS_ABSENT  = 0,  /* confirmed unplugged -> power off to avoid battery drain */
    BOOT_VBUS_PRESENT = 1   /* confirmed plugged -> Fastboot */
};

enum boot_terminal_action {
    BOOT_TERMINAL_FASTBOOT = 0,
    BOOT_TERMINAL_SHUTDOWN = 1
};

static inline enum boot_terminal_action boot_terminal_action_for(enum boot_vbus_state vbus)
{
    return (vbus == BOOT_VBUS_ABSENT) ? BOOT_TERMINAL_SHUTDOWN : BOOT_TERMINAL_FASTBOOT;
}

enum boot_launcher_outcome {
    BOOT_OUTCOME_COLD_RESET = 0,
    BOOT_OUTCOME_FASTBOOT   = 1,
    BOOT_OUTCOME_SHUTDOWN   = 2
};

static inline enum boot_launcher_outcome boot_launcher_timeout_outcome(
    stage0_u32 prior_launcher_attempts,
    enum boot_vbus_state vbus)
{
    struct boot_launcher_plan p = boot_launcher_plan_for(prior_launcher_attempts);
    if (p.on_timeout == BOOT_LAUNCHER_COLD_RESET) {
        return BOOT_OUTCOME_COLD_RESET;
    }
    return (boot_terminal_action_for(vbus) == BOOT_TERMINAL_SHUTDOWN)
        ? BOOT_OUTCOME_SHUTDOWN
        : BOOT_OUTCOME_FASTBOOT;
}

/* DarwinBoot bundle selection from the guard's `boot_bin` count. */
enum boot_darwin_bundle_choice {
    BOOT_DARWIN_TRY_PRIMARY = 0, /* load BOOT.BIN (fall back to BOOT.PREV.BIN on pre-exit error) */
    BOOT_DARWIN_USE_PREV    = 1  /* BOOT.BIN failed twice in a row; load BOOT.PREV.BIN directly */
};

static inline enum boot_darwin_bundle_choice boot_darwin_select_bundle(stage0_u32 boot_bin_attempts)
{
    return (boot_bin_attempts >= BOOT_GUARD_PAUSE_ATTEMPTS)
        ? BOOT_DARWIN_USE_PREV
        : BOOT_DARWIN_TRY_PRIMARY;
}

/*
 * Record a DarwinBoot launch right before ExitBootServices:
 *   - Clears `launcher` because UniXNU.efi reached OS handoff;
 *   - Increments `boot_bin` when booting primary BOOT.BIN, or latches it to
 *     at least BOOT_GUARD_PAUSE_ATTEMPTS when falling back to BOOT.PREV.BIN;
 *   - Increments `macos` on every macOS boot attempt.
 */
static inline int boot_darwin_record_attempt(const struct boot_guard_io *io, int used_prev)
{
    struct boot_guard_state st;
    struct boot_guard g;

    if (!io) {
        return -1;
    }
    boot_guard_load(io, &st);
    g = st.g;
    g.launcher = 0U;
    if (used_prev) {
        if (g.boot_bin < BOOT_GUARD_PAUSE_ATTEMPTS) {
            g.boot_bin = BOOT_GUARD_PAUSE_ATTEMPTS;
        }
    } else {
        g.boot_bin = boot_guard_inc(g.boot_bin);
    }
    g.macos = boot_guard_inc(g.macos);
    return boot_guard_store(io, &st, &g);
}

/* Result of applying the handoff record to the loaded menu configuration. */
struct boot_menu_decision {
    unsigned    default_index;
    int         menu_countdown_sec; /* <0 waits in the menu, 0 boots at once, >0 counts down */
    const char *notice;             /* NULL if none */
};

static inline int bh_str_eq(const char *a, const char *b)
{
    if (!a || !b) {
        return 0;
    }
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

/* Consecutive unconfirmed attempts of `entry_id` (macOS counts BOOT.BIN too; Android is not counted). */
static inline unsigned boot_entry_attempts(const char *entry_id, const struct boot_guard *guard)
{
    if (!entry_id || !guard) {
        return 0U;
    }
    if (bh_str_eq(entry_id, "macos")) {
        return guard->macos >= guard->boot_bin ? guard->macos : guard->boot_bin;
    }
    if (bh_str_eq(entry_id, "linux")) {
        return guard->linux_os;
    }
    return 0U;
}

/*
 * Whether `entry_id` has exhausted its automatic boot budget:
 *   - Linux pauses after 2 consecutive unconfirmed boots;
 *   - macOS without BOOT.PREV.BIN pauses after 2 consecutive unconfirmed boots;
 *   - macOS with BOOT.PREV.BIN lets DarwinBoot fall back on attempts 3..4 and
 *     pauses after 4 consecutive unconfirmed boots (2 on BOOT.BIN + 2 on BOOT.PREV.BIN);
 *   - Android is never counted and never paused here.
 */
static inline int boot_entry_should_pause(
    const char *entry_id,
    const struct boot_guard *guard,
    int has_macos_prev)
{
    if (!entry_id || !guard) {
        return 0;
    }
    if (bh_str_eq(entry_id, "macos") && has_macos_prev) {
        return guard->macos >= (2U * BOOT_GUARD_PAUSE_ATTEMPTS);
    }
    return boot_entry_attempts(entry_id, guard) >= BOOT_GUARD_PAUSE_ATTEMPTS;
}

static inline unsigned boot_entry_index(const char *const *entry_ids, unsigned entry_count, const char *id)
{
    for (unsigned i = 0U; i < entry_count; ++i) {
        if (bh_str_eq(entry_ids[i], id)) {
            return i;
        }
    }
    return entry_count;
}

static inline const char *boot_entry_pause_notice(const char *entry_id)
{
    if (bh_str_eq(entry_id, "macos")) {
        return "macOS failed twice in a row; automatic boot paused";
    }
    if (bh_str_eq(entry_id, "linux")) {
        return "Linux failed twice in a row; automatic boot paused";
    }
    return "Boot failed twice in a row; automatic boot paused";
}

static inline const char *boot_target_id(stage0_u32 target)
{
    switch (target) {
    case STAGE0_ID_MACOS:
        return "macos";
    case STAGE0_ID_LINUX:
        return "linux";
    case STAGE0_ID_ANDROID:
        return "android";
    default:
        return (const char *)0;
    }
}

/*
 * Whether UEFI should immediately execute ErhaiEnterFastboot() for a consumed
 * Stage 0 handoff record. Suppressed when the SDAM2 one-shot request could not
 * be cleared (avoiding a fastboot loop) or when the user held a volume key to
 * enter the boot menu.
 */
static inline int boot_handoff_wants_fastboot(const struct stage0_record *handoff)
{
    if (!handoff) {
        return 0;
    }
    if ((handoff->flags & STAGE0_HF_REQ_CLEAR_ERR) != 0U) {
        return 0;
    }
    if ((handoff->keys & STAGE0_KEY_VOL_MASK) != 0U ||
        (handoff->flags & STAGE0_HF_FORCE_MENU) != 0U) {
        return 0;
    }
    return handoff->target == STAGE0_ID_FASTBOOT;
}

static inline void boot_apply_request(
    struct boot_menu_decision *d,
    const char *const *entry_ids,
    unsigned entry_count,
    const struct stage0_record *handoff)
{
    int clear_err  = (handoff->flags & STAGE0_HF_REQ_CLEAR_ERR) != 0U;
    int force_menu = handoff->target == STAGE0_ID_MENU ||
                     (handoff->keys & STAGE0_KEY_VOL_MASK) != 0U ||
                     (handoff->flags & STAGE0_HF_FORCE_MENU) != 0U;

    if (clear_err) {
        d->menu_countdown_sec = -1;
        d->notice             = "One-shot request could not be cleared";
    } else {
        const char *wanted = boot_target_id(handoff->target);
        if (wanted) {
            unsigned found = entry_count;
            for (unsigned i = 0U; i < entry_count; ++i) {
                if (bh_str_eq(entry_ids[i], wanted)) {
                    found = i;
                    break;
                }
            }
            if (found < entry_count) {
                d->default_index      = found;
                d->menu_countdown_sec = force_menu ? -1 : 0;
            } else {
                d->menu_countdown_sec = -1;
                d->notice             = "Requested system is not installed";
            }
        } else if (force_menu) {
            d->menu_countdown_sec = -1;
        } else if (handoff->target == STAGE0_ID_FASTBOOT) {
            d->menu_countdown_sec = -1;
            d->notice             = "Fastboot request failed";
        }
    }
}

/*
 * Map (entries, configured default and countdown, the handoff record if
 * Stage 0 left one, the guard counters, and whether BOOT.PREV.BIN exists on
 * the ESP) to the effective default, countdown and notice.
 */
static inline struct boot_menu_decision boot_apply_handoff_policy_ex(
    const char *const *entry_ids,
    unsigned entry_count,
    unsigned current_default,
    int current_countdown_sec,
    const struct stage0_record *handoff,
    const struct boot_guard *guard,
    int has_macos_prev)
{
    struct boot_menu_decision d;
    d.default_index      = (entry_count > 0U && current_default < entry_count) ? current_default : 0U;
    d.menu_countdown_sec = current_countdown_sec;
    d.notice             = (const char *)0;

    if (handoff) {
        boot_apply_request(&d, entry_ids, entry_count, handoff);
    }
    if (guard && entry_count > 0U) {
        const char *chosen_id = entry_ids[d.default_index];
        if (boot_entry_should_pause(chosen_id, guard, has_macos_prev)) {
            unsigned installer = boot_entry_index(entry_ids, entry_count, BOOT_INSTALLER_ENTRY);
            d.menu_countdown_sec = -1;
            d.notice             = boot_entry_pause_notice(chosen_id);
            if (bh_str_eq(chosen_id, "macos") && installer < entry_count) {
                d.default_index = installer;
                d.notice        = "macOS failed twice in a row; Install and update selected";
            }
        } else if (bh_str_eq(chosen_id, "macos") && has_macos_prev &&
                   guard->boot_bin >= BOOT_GUARD_PAUSE_ATTEMPTS &&
                   d.notice == (const char *)0) {
            d.notice = "BOOT.BIN failed twice; loading previous BOOT.BIN";
        }
    }
    return d;
}

static inline struct boot_menu_decision boot_apply_handoff_policy(
    const char *const *entry_ids,
    unsigned entry_count,
    unsigned current_default,
    int current_countdown_sec,
    const struct stage0_record *handoff)
{
    return boot_apply_handoff_policy_ex(
        entry_ids, entry_count, current_default, current_countdown_sec, handoff, (const struct boot_guard *)0, 0);
}

/* Inputs observed by UEFI after driver injection to compute the installed-OS bitmap. */
struct boot_os_probe {
    int have_android;      /* Stage 0 STAGE0_HF_HAVE_ANDROID flag */
    int has_macos_ram;     /* embedded RAM Darwin bundle present in SEC handoff */
    int has_macos_bin;     /* ESP \EFI\DARWIN\BOOT.BIN readable */
    int has_macos_prev;    /* ESP \EFI\DARWIN\BOOT.PREV.BIN readable */
    int has_linux_part;    /* linux_rootfs partition handle present */
    int has_linux_kernel;  /* linux entry Path (vmlinuz) readable */
    int has_linux_initrd;  /* linux entry Initrd (initrd.img) readable */
    int has_linux_dtb;     /* linux entry Dtb (dtb) readable */
    int has_linux_cmdline; /* linux entry ArgsFile (cmdline) readable */
};

static inline stage0_u32 boot_compute_installed_os(const struct boot_os_probe *p)
{
    stage0_u32 mask = 0U;
    if (!p) {
        return 0U;
    }
    if (p->have_android) {
        mask |= STAGE0_OS_ANDROID;
    }
    if (p->has_macos_ram || p->has_macos_bin || p->has_macos_prev) {
        mask |= STAGE0_OS_MACOS;
    }
    if (p->has_linux_part && p->has_linux_kernel && p->has_linux_initrd &&
        p->has_linux_dtb && p->has_linux_cmdline) {
        mask |= STAGE0_OS_LINUX;
    }
    return mask;
}

static inline unsigned boot_entry_os_id(const char *entry_id)
{
    if (bh_str_eq(entry_id, "macos")) {
        return STAGE0_ID_MACOS;
    }
    if (bh_str_eq(entry_id, "linux")) {
        return STAGE0_ID_LINUX;
    }
    if (bh_str_eq(entry_id, "android")) {
        return STAGE0_ID_ANDROID;
    }
    return STAGE0_ID_NONE;
}

static inline int boot_entry_is_installed(const char *entry_id, stage0_u32 installed_os)
{
    unsigned os_id = boot_entry_os_id(entry_id);
    if (os_id == STAGE0_ID_NONE) {
        return 1;
    }
    return stage0_os_installed(installed_os, os_id);
}

/*
 * Filter `entry_ids[0..entry_count-1]` against `installed_os`, dropping any OS
 * entry whose bit is clear while keeping non-OS utility actions. Updates
 * `*default_index` to follow the original default if kept, or 0 if dropped.
 */
static inline unsigned boot_filter_installed_indices(
    const char *const *entry_ids,
    unsigned entry_count,
    stage0_u32 installed_os,
    unsigned *default_index,
    unsigned *keep_indices_out)
{
    unsigned out      = 0U;
    unsigned def      = (default_index != (unsigned *)0) ? *default_index : 0U;
    unsigned new_def  = 0U;
    int      def_kept = 0;

    for (unsigned i = 0U; i < entry_count; ++i) {
        if (!boot_entry_is_installed(entry_ids[i], installed_os)) {
            continue;
        }
        if (i == def) {
            new_def  = out;
            def_kept = 1;
        }
        if (keep_indices_out != (unsigned *)0) {
            keep_indices_out[out] = i;
        }
        ++out;
    }
    if (default_index != (unsigned *)0) {
        *default_index = def_kept ? new_def : 0U;
    }
    return out;
}

static inline int boot_entry_is_counted_os(const char *entry_id)
{
    return bh_str_eq(entry_id, "macos") ||
           bh_str_eq(entry_id, "linux");
}

static inline int boot_entry_is_bootable_os(
    const char *entry_id,
    unsigned index,
    stage0_u64 failed_mask,
    const struct boot_guard *guard,
    int has_macos_prev,
    stage0_u32 installed_os)
{
    unsigned os_id = boot_entry_os_id(entry_id);
    if (index < 64U && (failed_mask & (1ULL << index)) != 0ULL) {
        return 0;
    }
    if (bh_str_eq(entry_id, BOOT_INSTALLER_ENTRY)) {
        return 1;
    }
    if (os_id == STAGE0_ID_NONE) {
        return 0;
    }
    if (!stage0_os_installed(installed_os, os_id)) {
        return 0;
    }
    if (boot_entry_should_pause(entry_id, guard, has_macos_prev)) {
        return 0;
    }
    return 1;
}

enum boot_auto_kind {
    BOOT_AUTO_ENTRY    = 0,
    BOOT_AUTO_TERMINAL = 1
};

struct boot_auto_target {
    enum boot_auto_kind kind;
    unsigned            entry_index;
};

/*
 * Select the automatic boot target when countdown expires or resumes after an
 * idle menu wait: prefer `default_index` if it is an installed, bootable OS
 * (not failed this boot and not paused by cross-reset guard counters) or the
 * installer entry (not failed this boot), otherwise the first of those in menu
 * order, or terminal recovery when none remain.
 */
static inline struct boot_auto_target boot_select_auto_target(
    const char *const *entry_ids,
    unsigned entry_count,
    unsigned default_index,
    stage0_u64 failed_mask,
    const struct boot_guard *guard,
    int has_macos_prev,
    stage0_u32 installed_os)
{
    struct boot_auto_target out;
    out.kind        = BOOT_AUTO_TERMINAL;
    out.entry_index = 0U;

    if (!entry_ids || entry_count == 0U) {
        return out;
    }
    if (default_index < entry_count &&
        boot_entry_is_bootable_os(entry_ids[default_index], default_index, failed_mask,
                                  guard, has_macos_prev, installed_os)) {
        out.kind        = BOOT_AUTO_ENTRY;
        out.entry_index = default_index;
        return out;
    }
    for (unsigned i = 0U; i < entry_count; ++i) {
        if (boot_entry_is_bootable_os(entry_ids[i], i, failed_mask,
                                      guard, has_macos_prev, installed_os)) {
            out.kind        = BOOT_AUTO_ENTRY;
            out.entry_index = i;
            return out;
        }
    }
    return out;
}

enum boot_failure_action {
    BOOT_FAIL_MENU_FALLBACK = 0,
    BOOT_FAIL_COLD_RESET    = 1
};

static inline enum boot_failure_action boot_decide_after_failure(
    const char *entry_id,
    unsigned failed_index,
    unsigned default_index,
    int is_action_entry,
    int was_paused)
{
    if (!is_action_entry && !was_paused &&
        failed_index == default_index &&
        boot_entry_is_counted_os(entry_id)) {
        return BOOT_FAIL_COLD_RESET;
    }
    return BOOT_FAIL_MENU_FALLBACK;
}

static inline int boot_record_entry_failure(
    const struct boot_guard_io *io,
    const char *entry_id,
    int already_counted)
{
    if (!io || !entry_id || already_counted) {
        return 0;
    }
    if (bh_str_eq(entry_id, "linux")) {
        return boot_guard_note_linux(io) != 0U ? 0 : -1;
    }
    if (bh_str_eq(entry_id, "macos")) {
        struct boot_guard g;
        boot_guard_read(io, &g);
        int used_prev = (boot_darwin_select_bundle(g.boot_bin) == BOOT_DARWIN_USE_PREV) ? 1 : 0;
        return boot_darwin_record_attempt(io, used_prev);
    }
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* ERHAI_BOOT_HANDOFF_H */
