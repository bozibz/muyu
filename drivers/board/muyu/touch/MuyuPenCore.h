/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C11 Xiaomi Focus Pen model, Digitizer state machine, and SPI raw capture helper
 * for muyu (SM8635).
 *
 * Hardware parameters verified live on Android (SM8635 / muyu live FDT + dmesg + sysfs):
 *   - Touch IC: Novatek NT36532E (Cascade), live Host-DL CSOT THP FW:
 *       PID=0x598F, fw_ver=0x11, fw_type=0x01 (0x5981 is only early pre-DL cached string)
 *       abs_x_max=32000, abs_y_max=21360, 40x60 matrix, 240 Hz (~4.1 ms) stylus report rate
 *       Xiaomi HTC/THP raw-frame mode (o81_nova_csot_thp_config.ini, novatek-mp-criteria-598F@0)
 *   - NVTCapacitivePenM80p: ABS_X 0..21359, ABS_Y 0..31999, PRESSURE 0..8191,
 *                           TILT_X/Y -60..60 deg, DISTANCE 0..1, BTN_DIGI, BTN_TOUCH
 *   - NVTCapacitivePenP81c: PRESSURE 0..16383, ABS_BRAKE 0..360
 *   - Live NT36532E nvt_set_extend_custom_cmd commands verified in dmesg:
 *       sub_cmd=0x04: nvt_xm_htc_set_stylus_enable (val=1 enable + nvt_set_pen_switch(1),
 *                     val=0 disable when charging or BT off)
 *       sub_cmd=0x19: NVT_CMD_IDLE_BASELINE (val=1, mode:1071, idle baseline update)
 *       sub_cmd=0x01: NVT_CMD_SCAN_MODE (val=2, ACTIVE_DOZE)
 *       sub_cmd=0x11: nvt_xm_htc_set_gesture_dbclk (val=0 on suspend)
 *       sub_cmd=0x1B: pre-deep-sleep gesture command (val=0 before nvt_enable_gesture_mode)
 *   - BLE side (Xiaomi Focus Pen): standard HID-over-GATT (0x1812) + Battery (0x180F)
 *       Side button scan codes: 0x07004b (PageUp), 0x07004e (PageDown), 0x07006e (F19)
 *   - Wireless charging (pmic_glink:qcom,battery_charger):
 *       PEN_HALL3 / PEN_HALL4 are active-low (0 = magnet near/docked, 1 = far; live docked
 *       pen reads pen_hall3=0, pen_hall4=1), PEN_PLACE_ERR, PEN_SOC (0..100, 255=unknown),
 *       REVERSE_PEN_CHG_STATE (0=off, 4=active charging, 2=charge done/docked standby).
 *
 * PenPacket.h models the statically verified O81 CSOT layout. The separate
 * muyu-pen-decode opt-in is experimental until live SPI, GATT and application
 * events have been compared. MuyuPenSpiCapture remains a diagnostic only. */
#ifndef MUYU_PEN_CORE_H
#define MUYU_PEN_CORE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Live-verified axis bounds (NVTCapacitivePenM80p / P81c). */
#define MUYU_PEN_X_MAX                      21359u
#define MUYU_PEN_Y_MAX                      31999u
#define MUYU_PEN_PRESSURE_M80P_MAX          8191u
#define MUYU_PEN_PRESSURE_P81C_MAX          16383u
#define MUYU_PEN_TILT_MIN_DEG               (-60)
#define MUYU_PEN_TILT_MAX_DEG               60
#define MUYU_PEN_BRAKE_MAX_DEG              360u

/* Live-verified NT36532E Host-DL THP firmware identity (post-download; 0x5981 is pre-DL cache). */
#define MUYU_PEN_NVT_PID_LIVE               0x598Fu
#define MUYU_PEN_NVT_FW_VER_LIVE            0x11u
#define MUYU_PEN_NVT_FW_TYPE_LIVE           0x01u

/* Live-verified NT36532E extend custom commands (nvt_set_extend_custom_cmd):
 *   0x04: nvt_xm_htc_set_stylus_enable (1 = enable + nvt_set_pen_switch(1), 0 = disable)
 *   0x19: NVT_CMD_IDLE_BASELINE (val=1, mode:1071; NOT stylus enable)
 *   0x01: NVT_CMD_SCAN_MODE (val=2, ACTIVE_DOZE; NOT stylus enable)
 *   0x11: nvt_xm_htc_set_gesture_dbclk (val=0 on suspend)
 *   0x1B: pre-deep-sleep gesture command (val=0 before nvt_enable_gesture_mode) */
#define MUYU_PEN_NVT_SUBCMD_STYLUS_ENABLE   0x04u
#define MUYU_PEN_NVT_VAL_STYLUS_DISABLE     0u
#define MUYU_PEN_NVT_VAL_STYLUS_ENABLE      1u
#define MUYU_PEN_NVT_SUBCMD_IDLE_BASELINE   0x19u
#define MUYU_PEN_NVT_VAL_IDLE_BASELINE      1u
#define MUYU_PEN_NVT_SUBCMD_SCAN_MODE       0x01u
#define MUYU_PEN_NVT_VAL_SCAN_ACTIVE_DOZE   2u
#define MUYU_PEN_NVT_SUBCMD_GESTURE_DBCLK   0x11u
#define MUYU_PEN_NVT_SUBCMD_PRE_DEEP_SLEEP  0x1Bu

/* Live-verified active-low Hall sensor polarity (pen_hall3 / pen_hall4):
 * 0 = magnet near (pen docked), 1 = far (pen absent). */
#define MUYU_PEN_HALL_NEAR                  0u
#define MUYU_PEN_HALL_FAR                   1u

/* Live-verified pmic_glink REVERSE_PEN_CHG_STATE transitions (muyu dmesg/sysfs):
 *   0: off / disconnected (pen_charge_connect=0)
 *   4: active wireless reverse charging (reverse_chg_mode=1, pen_charge_connect=1)
 *   2: charge complete / docked standby (reverse_chg_mode=0, pen_charge_connect=1) */
#define MUYU_PEN_REV_CHG_STATE_OFF          0u
#define MUYU_PEN_REV_CHG_STATE_DONE         2u
#define MUYU_PEN_REV_CHG_STATE_CHARGING     4u

/* Live-verified Xiaomi Focus Pen BLE HID consumer/keyboard scan codes (page 0x07). */
#define MUYU_PEN_BLE_SCAN_PAGEUP            0x07004bu
#define MUYU_PEN_BLE_SCAN_PAGEDOWN          0x07004eu
#define MUYU_PEN_BLE_SCAN_F19               0x07006eu

/* Default palm-suppression tail after the pen leaves proximity (ms). */
#define MUYU_PEN_PALM_TAIL_MS               250u

/* Opt-in boot-arg name (default 0 until raw NT36532E SPI stylus frames are verified). */
#define MUYU_PEN_BOOT_ARG                   "muyu-pen"

/* Bounded SPI raw pen packet diagnostic capture parameters. */
#define MUYU_PEN_CAPTURE_MAX_FRAMES         8u
#define MUYU_PEN_CAPTURE_HDR_BYTES          16u
#define MUYU_PEN_CAPTURE_PAYLOAD_BYTES      48u

typedef enum {
    MUYU_PEN_MODEL_M80P = 0,
    MUYU_PEN_MODEL_P81C = 1,
} MuyuPenModel;

typedef struct {
    uint32_t raw_x;
    uint32_t raw_y;
    uint32_t raw_pressure;
    int32_t  tilt_x_deg;
    int32_t  tilt_y_deg;
    uint32_t brake_deg;
    uint8_t  in_range;
    uint8_t  tip_down;
    uint8_t  distance;
    MuyuPenModel model;
} MuyuPenRawSample;

typedef struct {
    uint16_t x_norm;        /* 0..32767 normalized Digitizer X */
    uint16_t y_norm;        /* 0..32767 normalized Digitizer Y */
    uint16_t pressure_norm; /* 0..32767 normalized tip pressure */
    int8_t   tilt_x_deg;    /* -60..60 */
    int8_t   tilt_y_deg;    /* -60..60 */
    uint8_t  in_range;      /* 1 = hovering or touching */
    uint8_t  tip_switch;    /* 1 = touching (pressure > 0 or tip_down) */
} MuyuPenHidReport;

typedef struct {
    uint64_t last_in_range_ms;
    uint8_t  ever_seen;
    uint8_t  active;
} MuyuPenPalmState;

/* Action returned by the pen-proximity palm-rejection gate (ported from erhai 26b350e7 + tail window):
 *   ALLOW    - pen is not suppressing fingers and no unlifted palm/fingers remain from pen proximity
 *   CANCEL   - pen entered proximity while fingers were down; cancel in-progress finger touches now
 *   SUPPRESS - suppress all finger touches while pen is in range, within tail_ms, or until all fingers lift */
typedef enum {
    MUYU_PEN_PALM_ALLOW    = 0,
    MUYU_PEN_PALM_CANCEL   = 1,
    MUYU_PEN_PALM_SUPPRESS = 2,
} MuyuPenPalmAction;

typedef struct {
    MuyuPenPalmState state;
    uint8_t          wait_for_lift;   /* 1 once fingers were seen/cancelled during suppression; clears at count == 0 */
    uint8_t          fingers_cancelled;
    uint64_t         cancel_count;
    uint64_t         suppressed_frames;
} MuyuPenPalmGate;

typedef enum {
    MUYU_PEN_CHG_DETACHED   = 0,
    MUYU_PEN_CHG_ATTACHED   = 1,
    MUYU_PEN_CHG_MISALIGNED = 2,
    MUYU_PEN_CHG_CHARGING   = 3,
    MUYU_PEN_CHG_DONE       = 4, /* charge complete / docked standby (REVERSE_PEN_CHG_STATE=2) */
} MuyuPenChargeStatus;

typedef struct {
    uint8_t  hall3;         /* active-low: 0 = near/docked, 1 = far */
    uint8_t  hall4;         /* active-low: 0 = near/docked, 1 = far */
    uint8_t  place_err;
    uint8_t  soc_raw;       /* 0..100, or 255 = unknown/unreported */
    uint32_t reverse_state; /* firmware REVERSE_PEN_CHG_STATE (0=off, 4=charging, 2=done/standby) */
} MuyuPenChargeSnapshot;

/* A bounded diagnostic sample. event[] and payload[] belong to the same SPI transaction. */
#define MUYU_PEN_CAPTURE_EVENT_BYTES 80u
#define MUYU_PEN_CAPTURE_DUMP_BYTES  6144u
typedef struct {
    uint32_t seq;
    uint16_t frame_counter;
    uint16_t first_nonzero_off;
    uint16_t capture_off;
    uint16_t nonzero_count;
    uint8_t  frame_type;
    uint8_t  data_type;
    uint8_t  hdr_len;
    uint8_t  payload_len;
    uint8_t  hdr_bytes[MUYU_PEN_CAPTURE_HDR_BYTES];
    uint8_t  payload[MUYU_PEN_CAPTURE_PAYLOAD_BYTES];
    uint8_t  event[MUYU_PEN_CAPTURE_EVENT_BYTES];
    uint8_t  event_len;
    uint8_t  fw_ver;
    uint8_t  fw_type;
    uint16_t fw_pid;
    uint64_t timestamp_ns;
} MuyuPenSpiCaptureFrame;

/* Bounded, zero-allocation raw SPI pen packet ring (default unarmed / 0 overhead). */
typedef struct {
    uint8_t  armed;
    uint8_t  limit;
    uint8_t  count;
    uint8_t  include_controls;
    uint32_t changed;
    uint32_t invalid;
    uint32_t total_seen;
    uint32_t skipped_zero;
    MuyuPenSpiCaptureFrame frames[MUYU_PEN_CAPTURE_MAX_FRAMES];
} MuyuPenSpiCapture;

static inline uint16_t muyu_pen_scale_u16(uint32_t val, uint32_t max_val)
{
    if (max_val == 0u) return 0u;
    if (val >= max_val) return 32767u;
    return (uint16_t)(((uint64_t)val * 32767ull + (uint64_t)(max_val / 2u)) / (uint64_t)max_val);
}

static inline int8_t muyu_pen_clamp_tilt(int32_t deg)
{
    if (deg < MUYU_PEN_TILT_MIN_DEG) return (int8_t)MUYU_PEN_TILT_MIN_DEG;
    if (deg > MUYU_PEN_TILT_MAX_DEG) return (int8_t)MUYU_PEN_TILT_MAX_DEG;
    return (int8_t)deg;
}

static inline int muyu_pen_normalize(const MuyuPenRawSample *in, MuyuPenHidReport *out)
{
    if (!in || !out) return -1;
    const uint32_t p_max = (in->model == MUYU_PEN_MODEL_P81C)
                               ? MUYU_PEN_PRESSURE_P81C_MAX
                               : MUYU_PEN_PRESSURE_M80P_MAX;
    const uint8_t active = (in->in_range || in->tip_down) ? 1u : 0u;
    const uint8_t tip = (in->tip_down && in->distance == 0u) ? 1u : 0u;
    out->x_norm = muyu_pen_scale_u16(in->raw_x, MUYU_PEN_X_MAX);
    out->y_norm = muyu_pen_scale_u16(in->raw_y, MUYU_PEN_Y_MAX);
    out->pressure_norm = tip ? muyu_pen_scale_u16(in->raw_pressure, p_max) : 0u;
    out->tilt_x_deg = muyu_pen_clamp_tilt(in->tilt_x_deg);
    out->tilt_y_deg = muyu_pen_clamp_tilt(in->tilt_y_deg);
    out->in_range = active;
    out->tip_switch = tip;
    return 0;
}

static inline void muyu_pen_palm_update(MuyuPenPalmState *st, uint8_t pen_active, uint64_t now_ms)
{
    if (!st) return;
    st->active = pen_active ? 1u : 0u;
    if (pen_active) {
        st->ever_seen = 1u;
        st->last_in_range_ms = now_ms;
    }
}

/* Returns 1 when finger touch contacts should be suppressed to prevent palm jitter. */
static inline int muyu_pen_should_suppress_finger(const MuyuPenPalmState *st,
                                                  uint64_t now_ms, uint32_t tail_ms)
{
    if (!st) return 0;
    if (st->active) return 1;
    if (!st->ever_seen || now_ms < st->last_in_range_ms) return 0;
    return (now_ms - st->last_in_range_ms) < (uint64_t)tail_ms ? 1 : 0;
}

static inline void muyu_pen_palm_gate_reset(MuyuPenPalmGate *g)
{
    if (!g) return;
    g->state.last_in_range_ms = 0u;
    g->state.ever_seen = 0u;
    g->state.active = 0u;
    g->wait_for_lift = 0u;
    g->fingers_cancelled = 0u;
    g->cancel_count = 0u;
    g->suppressed_frames = 0u;
}

/* Notify the palm gate that a valid pen proximity state arrived. */
static inline void muyu_pen_palm_gate_pen(MuyuPenPalmGate *g, uint8_t pen_active, uint64_t now_ms)
{
    if (!g) return;
    muyu_pen_palm_update(&g->state, pen_active, now_ms);
    if (!pen_active) {
        /* Allow a subsequent pen arrival to emit a fresh CANCEL if fingers somehow became active later. */
        g->fingers_cancelled = 0u;
    }
}

/* A zero output count can also mean a noise spike or a provisional
 * contact. Only a confirmed quiet matrix proves that all fingers lifted. */
static inline MuyuPenPalmAction muyu_pen_palm_gate_observe(MuyuPenPalmGate *g,
                                                           unsigned finger_count,
                                                           int had_active_touches,
                                                           int confirmed_clear,
                                                           uint64_t now_ms,
                                                           uint32_t tail_ms)
{
    if (!g) return MUYU_PEN_PALM_ALLOW;
    const int suppress_window = muyu_pen_should_suppress_finger(&g->state, now_ms, tail_ms);
    if (suppress_window) {
        if (finger_count > 0u || had_active_touches) {
            g->wait_for_lift = 1u;
        } else if (confirmed_clear) {
            /* The controller can go silent after this lift. Remember it
             * even if the tail has not elapsed, while still suppressing
             * this frame and any new contacts within the tail. */
            g->wait_for_lift = 0u;
        }
        if (had_active_touches && !g->fingers_cancelled) {
            g->fingers_cancelled = 1u;
            ++g->cancel_count;
            ++g->suppressed_frames;
            return MUYU_PEN_PALM_CANCEL;
        }
        if (finger_count > 0u) {
            ++g->suppressed_frames;
        }
        return MUYU_PEN_PALM_SUPPRESS;
    }
    /* Suppression window (pen active + tail) has ended. Per erhai 26b350e7, contacts that were
     * down during pen proximity stay suppressed until ALL fingers lift (finger_count == 0). */
    g->fingers_cancelled = 0u;
    if (g->wait_for_lift) {
        if (finger_count == 0u && confirmed_clear) {
            g->wait_for_lift = 0u;
            return MUYU_PEN_PALM_ALLOW;
        }
        ++g->suppressed_frames;
        return MUYU_PEN_PALM_SUPPRESS;
    }
    return MUYU_PEN_PALM_ALLOW;
}

/* A caller with an authoritative count can confirm a release directly.
 * The synthetic cancellation on pen entry always has active touches. */
static inline MuyuPenPalmAction muyu_pen_palm_gate_step(MuyuPenPalmGate *g,
                                                        unsigned finger_count,
                                                        int had_active_touches,
                                                        uint64_t now_ms,
                                                        uint32_t tail_ms)
{
    return muyu_pen_palm_gate_observe(g, finger_count, had_active_touches,
                                      !finger_count && !had_active_touches, now_ms, tail_ms);
}

static inline MuyuPenChargeStatus muyu_pen_classify_charge(const MuyuPenChargeSnapshot *s)
{
    /* Active-low Hall sensors: detached only when BOTH hall3 and hall4 read far (non-zero).
     * Live docked Focus Pen reads pen_hall3=0, pen_hall4=1. */
    if (!s || (s->hall3 != MUYU_PEN_HALL_NEAR && s->hall4 != MUYU_PEN_HALL_NEAR)) {
        return MUYU_PEN_CHG_DETACHED;
    }
    if (s->place_err) return MUYU_PEN_CHG_MISALIGNED;
    switch (s->reverse_state) {
    case MUYU_PEN_REV_CHG_STATE_CHARGING:
        return MUYU_PEN_CHG_CHARGING;
    case MUYU_PEN_REV_CHG_STATE_DONE:
        return MUYU_PEN_CHG_DONE;
    case MUYU_PEN_REV_CHG_STATE_OFF:
    default:
        return MUYU_PEN_CHG_ATTACHED;
    }
}

static inline int muyu_pen_soc_valid(uint8_t soc_raw)
{
    return soc_raw <= 100u ? 1 : 0;
}

/* ---- SPI raw pen packet capture diagnostic helpers ---- */

static inline void muyu_pen_capture_reset(MuyuPenSpiCapture *cap)
{
    if (!cap) return;
    memset(cap, 0, sizeof(*cap));
}

/* Arm capture for the first 1..MUYU_PEN_CAPTURE_MAX_FRAMES samples,
 * or disarm (0) and clear any previous capture. */
static inline void muyu_pen_capture_arm(MuyuPenSpiCapture *cap, unsigned max_frames)
{
    if (!cap) return;
    muyu_pen_capture_reset(cap);
    if (max_frames == 0u) {
        return;
    }
    if (max_frames > MUYU_PEN_CAPTURE_MAX_FRAMES) {
        max_frames = MUYU_PEN_CAPTURE_MAX_FRAMES;
    }
    cap->armed = 1u;
    cap->limit = (uint8_t)max_frames;
}

static inline int muyu_pen_capture_wants_frame(const MuyuPenSpiCapture *cap)
{
    return cap != NULL && cap->armed != 0u && cap->count < cap->limit && cap->limit <= MUYU_PEN_CAPTURE_MAX_FRAMES;
}

/* Full-frame diagnostics retain all-zero windows too. */
static inline int muyu_pen_capture_append(MuyuPenSpiCapture *cap,
                                          uint16_t frame_counter,
                                          uint8_t frame_type,
                                          uint8_t data_type,
                                          const uint8_t *hdr_slice,
                                          size_t hdr_len,
                                          const uint8_t *payload,
                                          size_t payload_len,
                                          int keep_zero)
{
    if (!cap || !cap->armed || cap->count >= cap->limit || cap->count >= MUYU_PEN_CAPTURE_MAX_FRAMES ||
        !payload || payload_len == 0u) {
        return 0;
    }
    ++cap->total_seen;
    size_t first_nz = payload_len;
    size_t nz_count = 0u;
    for (size_t i = 0u; i < payload_len; ++i) {
        if (payload[i] != 0u) {
            if (first_nz == payload_len) {
                first_nz = i;
            }
            ++nz_count;
        }
    }
    if (!keep_zero && nz_count == 0u) {
        ++cap->skipped_zero;
        return 0;
    }

    MuyuPenSpiCaptureFrame *slot = &cap->frames[cap->count];
    memset(slot, 0, sizeof(*slot));
    slot->seq = (uint32_t)(cap->count + 1u);
    slot->frame_counter = frame_counter;
    slot->frame_type = frame_type;
    slot->data_type = data_type;
    slot->first_nonzero_off = first_nz > 0xffffu ? 0xffffu : (uint16_t)first_nz;
    slot->nonzero_count = nz_count > 0xffffu ? 0xffffu : (uint16_t)nz_count;

    if (hdr_slice && hdr_len > 0u) {
        const size_t hcopy = hdr_len < MUYU_PEN_CAPTURE_HDR_BYTES ? hdr_len : MUYU_PEN_CAPTURE_HDR_BYTES;
        memcpy(slot->hdr_bytes, hdr_slice, hcopy);
        slot->hdr_len = (uint8_t)hcopy;
    }

    /* Capture from offset 0 when non-zero data appears within the opening window so exact low offsets
     * are preserved directly; otherwise anchor the window at first_nz so deep payload data is never missed. */
    const size_t cap_off = !nz_count || first_nz < MUYU_PEN_CAPTURE_PAYLOAD_BYTES ? 0u : first_nz;
    const size_t avail = payload_len - cap_off;
    const size_t pcopy = avail < MUYU_PEN_CAPTURE_PAYLOAD_BYTES ? avail : MUYU_PEN_CAPTURE_PAYLOAD_BYTES;
    slot->capture_off = cap_off > 0xffffu ? 0xffffu : (uint16_t)cap_off;
    slot->payload_len = (uint8_t)pcopy;
    memcpy(slot->payload, payload + cap_off, pcopy);

    ++cap->count;
    if (cap->count >= cap->limit) {
        cap->armed = 0u;
    }
    return 1;
}

/* Legacy payload-only probes retain the skip-zero contract. */
static inline int muyu_pen_capture_record(MuyuPenSpiCapture *cap, uint16_t counter,
                                         uint8_t type, uint8_t data_type, const uint8_t *hdr,
                                         size_t hdr_len, const uint8_t *payload, size_t len)
{
    return muyu_pen_capture_append(cap, counter, type, data_type, hdr, hdr_len, payload, len, 0);
}

/* Format captured raw SPI pen packets as a compact multi-line hex dump for sysctl / dmesg output.
 * Always NUL-terminates `buf` when `size > 0`; returns bytes written (excluding NUL). */
static inline size_t muyu_pen_capture_format(const MuyuPenSpiCapture *cap, char *buf, size_t size)
{
    if (!buf || size == 0u) {
        return 0u;
    }
    if (!cap) {
        buf[0] = '\0';
        return 0u;
    }
    size_t pos = 0u;
    int n = snprintf(buf, size, "armed=%u captured=%u/%u seen=%u zero=%u changed=%u invalid=%u controls=%u",
                     (unsigned)cap->armed, (unsigned)cap->count, (unsigned)cap->limit,
                     cap->total_seen, cap->skipped_zero, cap->changed, cap->invalid, (unsigned)cap->include_controls);
    if (n < 0) {
        buf[0] = '\0';
        return 0u;
    }
    pos = ((size_t)n < size) ? (size_t)n : (size - 1u);

    for (unsigned i = 0u; i < cap->count && pos + 1u < size; ++i) {
        const MuyuPenSpiCaptureFrame *f = &cap->frames[i];
        n = snprintf(buf + pos, size - pos,
                     "\n#%u c=%u t=%u dt=0x%02x nz=%u first=0x%x off=0x%x hdr=",
                     f->seq, (unsigned)f->frame_counter, (unsigned)f->frame_type,
                     (unsigned)f->data_type, (unsigned)f->nonzero_count,
                     (unsigned)f->first_nonzero_off, (unsigned)f->capture_off);
        if (n < 0) break;
        pos += ((size_t)n < (size - pos)) ? (size_t)n : (size - pos - 1u);

        for (unsigned h = 0u; h < f->hdr_len && pos + 1u < size; ++h) {
            n = snprintf(buf + pos, size - pos, "%02x", (unsigned)f->hdr_bytes[h]);
            if (n < 0) break;
            pos += ((size_t)n < (size - pos)) ? (size_t)n : (size - pos - 1u);
        }
        if (pos + 1u < size) {
            n = snprintf(buf + pos, size - pos, " pay=");
            if (n > 0) {
                pos += ((size_t)n < (size - pos)) ? (size_t)n : (size - pos - 1u);
            }
        }
        for (unsigned b = 0u; b < f->payload_len && pos + 1u < size; ++b) {
            n = snprintf(buf + pos, size - pos, "%02x", (unsigned)f->payload[b]);
            if (n < 0) break;
            pos += ((size_t)n < (size - pos)) ? (size_t)n : (size - pos - 1u);
        }
        if (f->event_len && pos + 1u < size) {
            n = snprintf(buf + pos, size - pos, " ns=%llu pid=%04x fw=%02x event=",
                         (unsigned long long)f->timestamp_ns, (unsigned)f->fw_pid, (unsigned)f->fw_ver);
            if (n < 0) break;
            pos += ((size_t)n < size - pos) ? (size_t)n : size - pos - 1u;
            for (unsigned j = 0; j < f->event_len && j < sizeof f->event && pos + 1u < size; ++j) {
                n = snprintf(buf + pos, size - pos, "%02x", (unsigned)f->event[j]);
                if (n < 0) break;
                pos += ((size_t)n < size - pos) ? (size_t)n : size - pos - 1u;
            }
        }
    }
    buf[pos] = '\0';
    return pos;
}

#ifdef __cplusplus
}
#endif

#endif /* MUYU_PEN_CORE_H */
