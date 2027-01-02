// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-C11 refresh-rate policy state machine for Xiaomi Pad 7 Pro (muyu) muyu-panel-rate.
// Ported from onepluspad-2pro-macos (erhai b72876d1):
//   - Holds the built-in panel at 120 Hz while the pen is in hand (or requested by policy)
//     using a temporary configuration so macOS preserves the user's permanent choice.
//   - Restores the user's previous refresh rate once the pen / policy hold is released.
//   - For newly seen display combinations, initializes the panel to preferred_hz (default 120 Hz)
//     once; subsequent user changes in System Settings remain theirs and update preferred_hz.
#ifndef MUYU_PANEL_RATE_POLICY_H
#define MUYU_PANEL_RATE_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MUYU_PANEL_RATE_DEFAULT_HZ    120.0
#define MUYU_PANEL_RATE_PEN_HZ        120.0
#define MUYU_PANEL_RATE_TOLERANCE_HZ  1.0

typedef enum {
    MUYU_PANEL_RATE_NONE          = 0,  /* no display configuration change required */
    MUYU_PANEL_RATE_SET_TEMP      = 1,  /* apply target_hz temporarily (kCGConfigureForAppOnly) */
    MUYU_PANEL_RATE_RESTORE       = 2,  /* restore user's permanent config (CGRestorePermanentDisplayConfiguration) */
    MUYU_PANEL_RATE_SET_PERMANENT = 3,  /* apply target_hz permanently (kCGConfigurePermanently) & mark topology seen */
} MuyuPanelRateAction;

typedef struct {
    double preferred_hz;     /* user's remembered rate across display topology changes */
    double pen_target_hz;    /* refresh rate held while pen is in hand or policy hold is active */
    bool   held_for_pen;     /* true when we temporarily lowered/changed rate for pen or policy */
    bool   pen_active;       /* latest pen-in-use state */
    bool   policy_hold;      /* latest policy-hold state */
    uint32_t temp_holds;     /* telemetry: count of temporary holds applied */
    uint32_t restores;       /* telemetry: count of restores issued */
    uint32_t permanent_sets; /* telemetry: count of first-seen topology rate sets */
} MuyuPanelRatePolicy;

static inline void muyu_panel_rate_init(MuyuPanelRatePolicy *p, double default_hz, double pen_hz)
{
    if (!p) {
        return;
    }
    p->preferred_hz = (default_hz > 0.0) ? default_hz : MUYU_PANEL_RATE_DEFAULT_HZ;
    p->pen_target_hz = (pen_hz > 0.0) ? pen_hz : MUYU_PANEL_RATE_PEN_HZ;
    p->held_for_pen = false;
    p->pen_active = false;
    p->policy_hold = false;
    p->temp_holds = 0u;
    p->restores = 0u;
    p->permanent_sets = 0u;
}

static inline bool muyu_panel_rate_matches(double current_hz, double target_hz)
{
    const double delta = current_hz - target_hz;
    return delta > -MUYU_PANEL_RATE_TOLERANCE_HZ && delta < MUYU_PANEL_RATE_TOLERANCE_HZ;
}

static inline bool muyu_panel_rate_mode_matches(size_t mode_w, size_t mode_pw, size_t mode_ph, double mode_hz,
                                                size_t cur_w, size_t cur_pw, size_t cur_ph, double target_hz)
{
    return mode_w == cur_w &&
           mode_pw == cur_pw &&
           mode_ph == cur_ph &&
           muyu_panel_rate_matches(mode_hz, target_hz);
}

/* Evaluate one settled display / pen-state tick.
 * When MUYU_PANEL_RATE_SET_TEMP is returned, the caller must invoke muyu_panel_rate_on_temp_applied(p, ok).
 * When MUYU_PANEL_RATE_SET_PERMANENT is returned, the caller may invoke muyu_panel_rate_on_permanent_applied(p, ok). */
static inline MuyuPanelRateAction muyu_panel_rate_step(MuyuPanelRatePolicy *p,
                                                       bool has_panel,
                                                       double current_hz,
                                                       bool topology_seen,
                                                       bool pen_in_use,
                                                       bool policy_hold,
                                                       double *out_target_hz)
{
    if (!p) {
        return MUYU_PANEL_RATE_NONE;
    }
    p->pen_active = pen_in_use;
    p->policy_hold = policy_hold;
    const bool want_hold = pen_in_use || policy_hold;

    if (has_panel && want_hold) {
        if (!muyu_panel_rate_matches(current_hz, p->pen_target_hz)) {
            if (out_target_hz) {
                *out_target_hz = p->pen_target_hz;
            }
            return MUYU_PANEL_RATE_SET_TEMP;
        }
        return MUYU_PANEL_RATE_NONE;
    }

    if (p->held_for_pen && !want_hold) {
        p->held_for_pen = false;
        ++p->restores;
        return MUYU_PANEL_RATE_RESTORE;
    }

    if (!has_panel || want_hold) {
        return MUYU_PANEL_RATE_NONE;
    }

    if (topology_seen) {
        if (current_hz > 0.0) {
            p->preferred_hz = current_hz;
        }
        return MUYU_PANEL_RATE_NONE;
    }

    if (out_target_hz) {
        *out_target_hz = p->preferred_hz;
    }
    return MUYU_PANEL_RATE_SET_PERMANENT;
}

static inline void muyu_panel_rate_on_temp_applied(MuyuPanelRatePolicy *p, bool ok)
{
    if (!p || !ok) {
        return;
    }
    p->held_for_pen = true;
    ++p->temp_holds;
}

static inline void muyu_panel_rate_on_permanent_applied(MuyuPanelRatePolicy *p, bool ok)
{
    if (!p || !ok) {
        return;
    }
    ++p->permanent_sets;
}

#ifdef __cplusplus
}
#endif

#endif /* MUYU_PANEL_RATE_POLICY_H */
