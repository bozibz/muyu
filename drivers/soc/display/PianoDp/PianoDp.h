// SPDX-License-Identifier: BSD-2-Clause-Patent
// Public C interface for the SM8635 (muyu) USB-C DisplayPort Alt-Mode driver.
// Opt-in via boot-arg `piano-dp=1..3` (default 0 = completely inert).
#ifndef PIANO_DP_H
#define PIANO_DP_H

#include <stddef.h>
#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

struct PianoDpTiming {
    uint32_t pixel_clock_khz;
    uint16_t h_active;
    uint16_t h_blank;
    uint16_t h_front_porch;
    uint16_t h_sync_width;
    uint16_t v_active;
    uint16_t v_blank;
    uint16_t v_front_porch;
    uint16_t v_sync_width;
    uint16_t refresh_hz;
    uint8_t  h_sync_neg;
    uint8_t  v_sync_neg;
    uint8_t  preferred;
};

struct PianoDpUbwc {
    uint8_t  active;
    uint32_t pixel_offset;
    uint32_t pixel_pitch;
    uint32_t flag_pitch;
    uint32_t total_bytes;
};

typedef void (*PianoDpHotplugCb)(bool connected, void *ctx);

void piano_dp_probe(void);
uint32_t piano_dp_level(void);

// PMIC GLINK AltMode (0x800c PAN) & UCSI (0x800b SET_UOR) hooks.
uint32_t piano_dp_altmode_start(uint8_t out[24]);
uint32_t piano_dp_altmode_receive(const uint8_t *data, uint32_t length, uint8_t out[24]);
bool piano_dp_altmode_is_acked(void);
void piano_dp_altmode_note_sent(uint32_t retries);
void piano_dp_altmode_reset_link(void);
uint32_t piano_dp_ucsi_build_set_uor_dfp(uint8_t out[64]);

// Diagnostics & manual control (0=none, 1=reprobe, 2=diag, 3=teardown, 4=tpg_on, 5=tpg_off).
size_t piano_dp_format_report(char *out, size_t capacity);
int piano_dp_control(int set, int value);

// External display bridge hooks (used by PianoExternalDisplay when piano-dp=3).
bool piano_dp_is_ready(void);
bool piano_dp_is_active(void);
unsigned piano_dp_get_edid(uint8_t *out, unsigned max_bytes);
unsigned piano_dp_get_modes(struct PianoDpTiming *out, unsigned max_modes);
bool piano_dp_get_active_mode(struct PianoDpTiming *out);
bool piano_dp_get_resume_mode(struct PianoDpTiming *out);
bool piano_dp_set_mode(const struct PianoDpTiming *mode, bool enable_tpg);
void piano_dp_get_identity(char mfg_out[4], uint16_t *prod_out, uint8_t *w_cm_out,
                           uint8_t *h_cm_out, char name_out[16]);
void piano_dp_set_hotplug_cb(PianoDpHotplugCb cb, void *ctx);
uint32_t piano_dp_max_pclk_khz(void);

// DPU 10.0.1 CTL_1/INTF_0 scanout pipeline hooks.
bool piano_dp_dpu_start(const struct PianoDpTiming *mode, uint32_t iova, uint32_t stride, bool solid_black);
bool piano_dp_dpu_flip(uint32_t iova, uint32_t stride, uint32_t width, uint32_t height, bool solid_black);
bool piano_dp_dpu_flip_ubwc(uint32_t iova, uint32_t stride, uint32_t width, uint32_t height,
                            bool solid_black, const struct PianoDpUbwc *ubwc);
void piano_dp_dpu_stop(void);
uint32_t piano_dp_dpu_frame_count(void);
bool piano_dp_dpu_flush_pending(void);
bool piano_dp_dpu_is_active(void);
// Non-destructive TOP0 INTR_STATUS INTF_0 sticky underrun latch telemetry (sqlsec 049a950).
bool piano_dp_dpu_underrun_latched(void);
uint32_t piano_dp_dpu_underrun_samples(void);
bool piano_dp_ubwc_covers_c(uint32_t total_bytes, uint32_t pixel_offset,
                            uint32_t pixel_pitch, uint32_t flag_pitch,
                            uint32_t width, uint32_t height);
int piano_dp_find_mode_c(const struct PianoDpTiming *modes, unsigned count,
                         const struct PianoDpTiming *want);

// Power management / sleep quiesce.
bool piano_dp_set_sink_power(bool on);
void piano_dp_sleep_quiesce(void);
void piano_dp_sleep_wake(void);

#ifdef __cplusplus
}
#endif

#endif  // PIANO_DP_H
