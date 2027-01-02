// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-C11 BLE stylus session state machine for Xiaomi Pad 7 Pro (muyu) Focus Pen.
// Ported from onepluspad-2pro-macos (erhai 00e7d461, cd65174b, a6c403d9) with clean-room
// separation of standard Bluetooth SIG GATT services vs unverified vendor GATT UUIDs:
//   - Standard GATT services (Bluetooth SIG assigned numbers, live-verified on Android Z64):
//       HID-over-GATT:      0x1812
//       Battery Service:    0x180F  (Battery Level characteristic: 0x2A19)
//       Device Information: 0x180A  (Firmware Revision String: 0x2A26)
//   - Xiaomi Focus Pen proprietary vendor GATT service/command UUIDs & command payloads:
//       待对照 muyu 实时 FDT/厂商模块核实 — NEVER fabricated here; supplied dynamically via
//       MuyuPenVendorProfile only once verified on live hardware.
//   - Anti-status-echo invariant (erhai a6c403d9): incoming status/idle/resting notifications
//     MUST NEVER be echoed back to the pen (doing so can instruct the pen to stop reporting).
#ifndef MUYU_STYLUS_PEN_SESSION_H
#define MUYU_STYLUS_PEN_SESSION_H

#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Standard Bluetooth SIG assigned GATT UUIDs. */
#define MUYU_PEN_GATT_HID_SERVICE        "1812"
#define MUYU_PEN_GATT_BATTERY_SERVICE    "180F"
#define MUYU_PEN_GATT_BATTERY_LEVEL      "2A19"
#define MUYU_PEN_GATT_DEVICE_INFO        "180A"
#define MUYU_PEN_GATT_FW_REVISION        "2A26"
#define MUYU_PEN_GATT_PNP_ID             "2A50"
#define MUYU_PEN_GATT_REPORT_MAP         "2A4B"

#define MUYU_PEN_PNP_BYTES 7u
#define MUYU_PEN_MAX_REPORT_MAP 512u

/* Scan types use 1/2. MuyuPenModel's 0/1 values are a different domain. */
#define MUYU_PEN_SCAN_OFF                0
#define MUYU_PEN_SCAN_M80P               1
#define MUYU_PEN_SCAN_P81C               2
#define MUYU_PEN_SCAN_MAX                2
#define MUYU_PEN_PREFS_NOTICE            "org.muyu.pen.preferences-changed"

#define MUYU_PEN_MAX_CMD_BYTES           16u
#define MUYU_PEN_MAX_TX_OPS              4u

typedef struct {
    uint8_t size;
    uint8_t bytes[MUYU_PEN_MAX_CMD_BYTES];
} MuyuPenCmdFrame;

/* Configurable vendor GATT profile.
 * All fields default to empty/zero (待对照 muyu 实时 FDT/厂商模块核实): while unconfigured,
 * the session still handles standard BLE connect, Device Info (0x180A/0x2A26), Battery
 * (0x180F/0x2A19), and HID-over-GATT (0x1812) without emitting any unverified vendor frames. */
typedef struct {
    char            service_uuid[40];       /* 待对照 muyu 实时 FDT/厂商模块核实 */
    char            command_char_uuid[40];  /* 待对照 muyu 实时 FDT/厂商模块核实 */
    MuyuPenCmdFrame cmd_activate;           /* optional undocked/activate command */
    MuyuPenCmdFrame cmd_lifted;             /* optional lifted notification command */
    MuyuPenCmdFrame cmd_docked;             /* optional docked/sleep command */
    uint8_t         status_prefix_len;      /* prefix bytes identifying a status/resting notify */
    uint8_t         status_prefix[8];       /* byte at [status_prefix_len]: 0 = resting, non-zero = active */
} MuyuPenVendorProfile;

typedef enum {
    MUYU_PEN_TX_NONE          = 0,
    MUYU_PEN_TX_READ_FIRMWARE = 1,
    MUYU_PEN_TX_READ_BATTERY  = 2,
    MUYU_PEN_TX_WRITE_VENDOR  = 3,
} MuyuPenTxKind;

typedef struct {
    MuyuPenTxKind   kind;
    MuyuPenCmdFrame frame;
} MuyuPenTxOp;

typedef struct {
    unsigned    count;
    MuyuPenTxOp ops[MUYU_PEN_MAX_TX_OPS];
} MuyuPenTxBatch;

typedef enum {
    MUYU_PEN_NOTIFY_BATTERY  = 0,
    MUYU_PEN_NOTIFY_FIRMWARE = 1,
    MUYU_PEN_NOTIFY_STATUS   = 2,
} MuyuPenNotifyKind;

typedef struct {
    bool     docked;
    bool     linked;
    bool     configured;
    bool     rests;               /* true when pen reports resting/idle on desk */
    int      scan_type;           /* 0 = unknown/off, 1 = M80p, 2 = P81c */
    int      battery_pct;         /* -1 = unknown, 0..100 from GATT 0x180F / 0x2A19 */
    char     firmware[32];        /* UTF-8 firmware revision from GATT 0x180A / 0x2A26 */
    uint32_t status_notifications;
    uint32_t battery_updates;
    uint32_t echo_suppressed;     /* anti-echo counter (erhai a6c403d9) */
} MuyuPenSession;

static inline void muyu_pen_vendor_profile_init(MuyuPenVendorProfile *p)
{
    if (!p) {
        return;
    }
    memset(p, 0, sizeof(*p));
}

static inline bool muyu_pen_vendor_configured(const MuyuPenVendorProfile *p)
{
    return p != NULL && p->service_uuid[0] != '\0' && p->command_char_uuid[0] != '\0';
}

static inline void muyu_pen_session_init(MuyuPenSession *s)
{
    if (!s) {
        return;
    }
    memset(s, 0, sizeof(*s));
    s->battery_pct = -1;
}

static inline bool muyu_pen_is_candidate(const char *name)
{
    static const char *const kKnown[] = {
        "Xiaomi Focus Pen",
        "Xiaomi Smart Pen",
        "Focus Pen",
    };
    if (!name || !name[0]) {
        return false;
    }
    for (unsigned i = 0u; i < sizeof(kKnown) / sizeof(kKnown[0]); ++i) {
        if (strncasecmp(name, kKnown[i], strlen(kKnown[i])) == 0) {
            return true;
        }
    }
    return false;
}

static inline int muyu_pen_parse_battery_level(const uint8_t *bytes, size_t len)
{
    if (!bytes || len < 1u) {
        return -1;
    }
    if (bytes[0] > 100u) {
        return -1;
    }
    return (int)bytes[0];
}

static inline int muyu_pen_infer_scan_type(const char *fw_rev)
{
    if (!fw_rev || !fw_rev[0]) {
        return MUYU_PEN_SCAN_OFF;
    }
    /* Firmware is only a consistency check; an arbitrary version is not a model. */
    if (strncasecmp(fw_rev, "P81C", 4) == 0 &&
        (!fw_rev[4] || !isalnum((unsigned char)fw_rev[4]))) return MUYU_PEN_SCAN_P81C;
    if (strncasecmp(fw_rev, "M80P", 4) == 0 &&
        (!fw_rev[4] || !isalnum((unsigned char)fw_rev[4]))) return MUYU_PEN_SCAN_M80P;
    return MUYU_PEN_SCAN_OFF;
}

/* No imported VID/PID table: use a paired peripheral's verified PnP ID *and*
 * exact HID report map. An unrelated HID, stale remembered name, or conflicting
 * firmware token cannot arm the panel. */
static inline bool muyu_pen_identity_matches(bool paired_id_matches, int model, int firmware_hint,
                                            const uint8_t *expected_id, size_t expected_id_len,
                                            const uint8_t *expected_map, size_t expected_len,
                                            const uint8_t *observed_id, size_t observed_id_len,
                                            const uint8_t *observed_map, size_t observed_len)
{
    if (!paired_id_matches || model < 1 || model > MUYU_PEN_SCAN_MAX ||
        (firmware_hint && firmware_hint != model) || !expected_id || !observed_id ||
        expected_id_len != MUYU_PEN_PNP_BYTES || observed_id_len != expected_id_len ||
        (expected_id[0] != 1 && expected_id[0] != 2) ||
        !expected_map || !observed_map || expected_len < 2 || expected_len > MUYU_PEN_MAX_REPORT_MAP ||
        expected_len != observed_len) return false;
    return !memcmp(expected_id, observed_id, expected_id_len) &&
           !memcmp(expected_map, observed_map, expected_len);
}

/* Retry intent survives revalidation, unlike the current HID session. It is
 * only granted after descriptor verification, and never grants input. */
typedef struct {
    uint64_t generation;
    unsigned attempts;
    bool eligible;
    bool pending;
} MuyuPenReconnect;

static inline void muyu_pen_reconnect_reset(MuyuPenReconnect *s, bool verified)
{
    ++s->generation;
    s->attempts = 0;
    s->eligible = verified;
    s->pending = false;
}

static inline unsigned muyu_pen_reconnect_schedule(MuyuPenReconnect *s, bool same_identity, bool radio_on)
{
    if (!same_identity || !radio_on) {
        muyu_pen_reconnect_reset(s, false);
        return 0;
    }
    if (!s->eligible || s->pending || s->attempts >= 4u) return 0;
    s->pending = true;
    ++s->generation;
    return 500u << s->attempts++;
}

static inline bool muyu_pen_reconnect_take(MuyuPenReconnect *s, uint64_t generation,
                                           bool same_identity, bool radio_on)
{
    if (generation != s->generation || !s->pending) return false;
    s->pending = false;
    if (!same_identity || !radio_on) {
        muyu_pen_reconnect_reset(s, false);
        return false;
    }
    return s->eligible;
}

/* A successful setter alone cannot confirm the request. The driver may be
 * absent or disabled. Deactivate first, and never set in-use after a failed
 * type change. A readback only verifies the driver properties, not SPI. */
typedef bool (*MuyuPenProperty)(void *context, bool in_use_key, int value);
static inline bool muyu_pen_sync_request(void *ctx, MuyuPenProperty read_matches, MuyuPenProperty write_and_check,
                                          bool same_session, int model, bool active)
{
    if (!write_and_check || model < 0 || model > MUYU_PEN_SCAN_MAX || (!model && active)) return false;
    // A duplicate notification within one confirmed generation must not send
    // a false transition. A new link must retire even a matching old request.
    if (same_session && read_matches && read_matches(ctx, false, model) &&
        read_matches(ctx, true, active ? 1 : 0)) return true;
    if (!write_and_check(ctx, true, 0) || !write_and_check(ctx, false, model)) return false;
    if (active && !write_and_check(ctx, true, 1)) {
        (void)write_and_check(ctx, true, 0);
        return false;
    }
    return true;
}

static inline void muyu_pen_batch_add(MuyuPenTxBatch *out, MuyuPenTxKind kind, const MuyuPenCmdFrame *frame)
{
    if (!out || out->count >= MUYU_PEN_MAX_TX_OPS) {
        return;
    }
    MuyuPenTxOp *op = &out->ops[out->count++];
    memset(op, 0, sizeof(*op));
    op->kind = kind;
    if (frame && frame->size > 0u && frame->size <= MUYU_PEN_MAX_CMD_BYTES) {
        op->frame = *frame;
    }
}

static inline MuyuPenTxBatch muyu_pen_session_activate(MuyuPenSession *s, const MuyuPenVendorProfile *profile)
{
    MuyuPenTxBatch out;
    memset(&out, 0, sizeof(out));
    if (!s || !s->linked || !muyu_pen_vendor_configured(profile)) {
        return out;
    }
    if (s->docked) {
        if (profile->cmd_docked.size > 0u) {
            muyu_pen_batch_add(&out, MUYU_PEN_TX_WRITE_VENDOR, &profile->cmd_docked);
        }
    } else {
        if (profile->cmd_activate.size > 0u) {
            muyu_pen_batch_add(&out, MUYU_PEN_TX_WRITE_VENDOR, &profile->cmd_activate);
        }
        if (profile->cmd_lifted.size > 0u) {
            muyu_pen_batch_add(&out, MUYU_PEN_TX_WRITE_VENDOR, &profile->cmd_lifted);
        }
    }
    return out;
}

/* BLE peripheral connected and GATT discovery completed. */
static inline MuyuPenTxBatch muyu_pen_session_on_connect(MuyuPenSession *s,
                                                         int remembered_type,
                                                         bool has_fw_char,
                                                         bool has_battery_char)
{
    MuyuPenTxBatch out;
    memset(&out, 0, sizeof(out));
    if (!s) {
        return out;
    }
    s->linked = true;
    s->configured = false;
    s->rests = false;
    s->scan_type = (remembered_type >= 0 && remembered_type <= MUYU_PEN_SCAN_MAX)
                       ? remembered_type
                       : MUYU_PEN_SCAN_OFF;
    s->firmware[0] = '\0';
    if (has_fw_char) {
        muyu_pen_batch_add(&out, MUYU_PEN_TX_READ_FIRMWARE, NULL);
    }
    if (has_battery_char) {
        muyu_pen_batch_add(&out, MUYU_PEN_TX_READ_BATTERY, NULL);
    }
    return out;
}

/* Configure session after reading firmware revision (or NULL if characteristic unavailable). */
static inline MuyuPenTxBatch muyu_pen_session_on_configure(MuyuPenSession *s,
                                                           const char *fw_rev,
                                                           const MuyuPenVendorProfile *profile)
{
    MuyuPenTxBatch out;
    memset(&out, 0, sizeof(out));
    if (!s) {
        return out;
    }
    if (fw_rev && fw_rev[0]) {
        const int inferred = muyu_pen_infer_scan_type(fw_rev);
        if (inferred > 0) {
            s->scan_type = inferred;
            snprintf(s->firmware, sizeof(s->firmware), "%s", fw_rev);
        }
    }
    s->configured = s->linked;
    return muyu_pen_session_activate(s, profile);
}

/* Magnetic dock / charger attachment transition. */
static inline MuyuPenTxBatch muyu_pen_session_on_dock(MuyuPenSession *s,
                                                      bool docked,
                                                      const MuyuPenVendorProfile *profile)
{
    MuyuPenTxBatch out;
    memset(&out, 0, sizeof(out));
    if (!s) {
        return out;
    }
    s->docked = docked;
    s->rests = false;
    return muyu_pen_session_activate(s, profile);
}

/* BLE disconnect: preserves remembered scan_type & firmware for seamless reconnect. */
static inline void muyu_pen_session_on_disconnect(MuyuPenSession *s)
{
    if (!s) {
        return;
    }
    s->linked = false;
    s->configured = false;
    s->rests = false;
    s->battery_pct = -1;
}

/* Handle an incoming GATT notification (battery, firmware, or vendor status).
 * CRITICAL INVARIANT (erhai a6c403d9): NEVER echo incoming status notifications back to the pen!
 * Returning an empty MuyuPenTxBatch guarantees status-echo disable loops cannot occur. */
static inline MuyuPenTxBatch muyu_pen_session_on_notify(MuyuPenSession *s,
                                                        MuyuPenNotifyKind kind,
                                                        const uint8_t *bytes,
                                                        size_t len,
                                                        const MuyuPenVendorProfile *profile)
{
    MuyuPenTxBatch out;
    memset(&out, 0, sizeof(out));
    if (!s) {
        return out;
    }
    if (kind == MUYU_PEN_NOTIFY_BATTERY) {
        const int pct = muyu_pen_parse_battery_level(bytes, len);
        if (pct >= 0) {
            s->battery_pct = pct;
            ++s->battery_updates;
        }
        return out;
    }
    if (kind == MUYU_PEN_NOTIFY_FIRMWARE) {
        if (bytes && len > 0u) {
            char tmp[sizeof(s->firmware)];
            const size_t copy_len = len < (sizeof(tmp) - 1u) ? len : (sizeof(tmp) - 1u);
            memcpy(tmp, bytes, copy_len);
            tmp[copy_len] = '\0';
            const int inferred = muyu_pen_infer_scan_type(tmp);
            if (inferred > 0) {
                s->scan_type = inferred;
                snprintf(s->firmware, sizeof(s->firmware), "%s", tmp);
            }
        }
        return out;
    }
    if (kind == MUYU_PEN_NOTIFY_STATUS) {
        ++s->status_notifications;
        ++s->echo_suppressed;
        if (profile && bytes &&
            profile->status_prefix_len > 0u &&
            profile->status_prefix_len <= sizeof(profile->status_prefix) &&
            len > (size_t)profile->status_prefix_len &&
            memcmp(bytes, profile->status_prefix, profile->status_prefix_len) == 0) {
            s->rests = (bytes[profile->status_prefix_len] == 0u);
        }
        /* Always return empty batch: never answer or echo status reports (erhai a6c403d9). */
        return out;
    }
    return out;
}

/* Effective scan type: 0 while docked, otherwise user's explicit choice (>= 0) or auto (-1 -> session type). */
static inline int muyu_pen_effective_scan_type(bool docked, int user_choice, int session_type)
{
    if (docked) {
        return MUYU_PEN_SCAN_OFF;
    }
    if (user_choice >= 0) {
        return user_choice <= MUYU_PEN_SCAN_MAX ? user_choice : MUYU_PEN_SCAN_OFF;
    }
    return (session_type >= 0 && session_type <= MUYU_PEN_SCAN_MAX) ? session_type : MUYU_PEN_SCAN_OFF;
}

static inline bool muyu_pen_is_in_use(const MuyuPenSession *s, int effective_scan_type)
{
    return s != NULL && s->linked && s->configured && !s->docked && !s->rests &&
           effective_scan_type > 0 && effective_scan_type == s->scan_type;
}

static inline int muyu_pen_verified_scan(const MuyuPenSession *s, bool identity_verified,
                                         bool radio_enabled, int choice)
{
    if (!s || !identity_verified || !radio_enabled || !s->linked || !s->configured) return 0;
    const int type = muyu_pen_effective_scan_type(s->docked, choice, s->scan_type);
    return type == s->scan_type ? type : 0;
}

/* Only off permits a direct, fail-safe deactivation. The CLI never
 * activates or changes the model behind the agent's back. */
static inline bool muyu_pen_cli_deactivate(int choice)
{
    return choice == MUYU_PEN_SCAN_OFF;
}

typedef enum {
    MUYU_PEN_CLI_INVALID = 0,
    MUYU_PEN_CLI_STATUS  = 1,
    MUYU_PEN_CLI_ON      = 2,
    MUYU_PEN_CLI_OFF     = 3,
    MUYU_PEN_CLI_STATUS_RAW = 4,
} MuyuPenCliVerb;

typedef struct {
    MuyuPenCliVerb verb;
    int            choice;  /* -1 = auto, 0 = off, 1..MUYU_PEN_SCAN_MAX = explicit model */
} MuyuPenCliCmd;

static inline MuyuPenCliCmd muyu_pen_parse_cli(int argc, const char *const *argv)
{
    MuyuPenCliCmd cmd = {MUYU_PEN_CLI_INVALID, -1};
    if (argc < 2 || !argv || !argv[1]) {
        return cmd;
    }
    const char *verb = argv[1];
    if (argc == 3 && strcmp(verb, "status") == 0 && argv[2] && strcmp(argv[2], "--raw") == 0) {
        cmd.verb = MUYU_PEN_CLI_STATUS_RAW;
        return cmd;
    }
    if (argc == 2 && strcmp(verb, "status") == 0) {
        cmd.verb = MUYU_PEN_CLI_STATUS;
        return cmd;
    }
    if (argc == 2 && strcmp(verb, "off") == 0) {
        cmd.verb = MUYU_PEN_CLI_OFF;
        cmd.choice = 0;
        return cmd;
    }
    if (argc == 2 && strcmp(verb, "on") == 0) {
        cmd.verb = MUYU_PEN_CLI_ON;
        cmd.choice = -1;
        return cmd;
    }
    if (argc == 3 && strcmp(verb, "on") == 0 && argv[2] &&
        argv[2][0] >= '1' && argv[2][0] <= ('0' + MUYU_PEN_SCAN_MAX) && argv[2][1] == '\0') {
        cmd.verb = MUYU_PEN_CLI_ON;
        cmd.choice = argv[2][0] - '0';
        return cmd;
    }
    return cmd;
}

#ifdef __cplusplus
}
#endif

#endif /* MUYU_STYLUS_PEN_SESSION_H */
