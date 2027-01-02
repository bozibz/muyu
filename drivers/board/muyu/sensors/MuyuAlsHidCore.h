/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C11 ambient light sensor HID event helpers for macOS CoreBrightness:
 *   - AppleVendor ALS (UsagePage 0xFF00 / Usage 0x04, EventType 12)
 *   - CoreBrightness.framework property constants aligned with UniXNU/QcomQshSensors
 *     (ALSSensorType=8, SensorLocation=0x0101, Placement=1, Orientation=1,
 *      100/99/250 ms integration times, SensorPropertySupported=1)
 *   - Full 32-bit non-negative HBM lux ceiling (0..0x7fffffff, no 100k cap)
 *   - Broadband raw ADC -> ch0 channel derivation (ch1..ch3 = 0)
 *   - Report-interval clamping, s2idle-aware dispatch filtering with wake replay,
 *     copyMatchingEvent predicate, and built-in display container UUID derivation.
 * Zero floating-point arithmetic (-mgeneral-regs-only safe) and zero kernel dependencies. */
#ifndef MUYU_ALS_HID_CORE_H
#define MUYU_ALS_HID_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MUYU_ALS_HID_USAGE_PAGE_APPLE_VENDOR    0xff00u
#define MUYU_ALS_HID_USAGE_ALS                  0x0004u
#define MUYU_ALS_HID_EVENT_TYPE_ALS             12u

/* CoreBrightness.framework & AppleEmbeddedHIDKeys.h verified property values:
 * - ALSSensorType = 8: accepted by CBALSNode::useCopyEventOnDisplayWake (mask 0xb00)
 *   and CBALSTelemetry::setALSService:; with "crgb" = 1, CoreBrightness enables True
 *   Tone and consumes kIOHIDEventColorSpaceXYZ + ColorTemperature + Illuminance fields;
 *   without "crgb", falls back to standard lux-only type-12 events.
 * - Placement = 1 (kIOHIDPlacementTypeTop), Orientation = 1 (kIOHIDOrientationTypeNorth).
 * - SensorLocation = 0x0101 (front ALS in CBColorFilter::isFrontALS:).
 * - Integration times = 100 / 99 / 250 ms (100000 / 99000 / 250000 us).
 * - SensorPropertySupported = 1 (kSensorPropertyReportInterval). */
#define MUYU_ALS_HID_SENSOR_TYPE                8u
#define MUYU_ALS_HID_CRGB_SUPPORTED             1u
#define MUYU_ALS_HID_CCT_MIN_K                  1000u
#define MUYU_ALS_HID_CCT_MAX_K                  15000u
#define MUYU_ALS_HID_CCT_DEFAULT_K              6500u
#define MUYU_ALS_HID_PLACEMENT_FRONT            1u
#define MUYU_ALS_HID_ORIENTATION_NORTH          1u
#define MUYU_ALS_HID_LOCATION_FRONT             0x0101u
#define MUYU_ALS_HID_FAST_INTEGRATION_US        100000u
#define MUYU_ALS_HID_SUPER_FAST_INTEGRATION_US  99000u
#define MUYU_ALS_HID_SLOW_INTEGRATION_US        250000u
#define MUYU_ALS_HID_SENSOR_PROP_REPORT_INT     1u

/* Non-negative signed-32-bit ceiling matching IOHIDEventGetIntegerValue() — preserves
 * full QSH ambient_light dynamic range for direct-sunlight HBM without 100k clipping. */
#define MUYU_ALS_HID_MAX_VALUE                  0x7fffffffu
#define MUYU_ALS_HID_MAX_LUX                    MUYU_ALS_HID_MAX_VALUE
#define MUYU_ALS_HID_DEFAULT_INTERVAL_US        250000u
#define MUYU_ALS_HID_MIN_INTERVAL_US            50000u
#define MUYU_ALS_HID_MAX_INTERVAL_US            5000000u
#define MUYU_ALS_HID_LUX_DEADBAND_MIN           2u
#define MUYU_ALS_HID_LUX_DEADBAND_DIV           20u
#define MUYU_ALS_HID_CCT_DEADBAND_K             60u

typedef struct {
    uint32_t ch0;
    uint32_t ch1;
    uint32_t ch2;
    uint32_t ch3;
} MuyuAlsChannels;

typedef struct {
    uint32_t report_interval_us;
    uint32_t last_lux;
    uint32_t last_cct_k;
    uint64_t last_dispatch_ms;
    uint8_t  has_dispatched;
    uint8_t  last_has_color;
    uint8_t  suspended;
} MuyuAlsHidFilter;

static inline uint32_t muyu_als_clamp_value(uint32_t v)
{
    return v > MUYU_ALS_HID_MAX_VALUE ? MUYU_ALS_HID_MAX_VALUE : v;
}

static inline uint32_t muyu_als_lux_to_mlux(uint32_t lux)
{
    const uint32_t max_lux = UINT32_MAX / 1000u;
    return lux > max_lux ? (max_lux * 1000u) : (lux * 1000u);
}

static inline uint32_t muyu_als_mlux_to_lux(uint32_t mlux)
{
    const uint64_t rounded = ((uint64_t)mlux + 500ull) / 1000ull;
    return rounded > MUYU_ALS_HID_MAX_VALUE ? MUYU_ALS_HID_MAX_VALUE : (uint32_t)rounded;
}

static inline uint32_t muyu_als_clamp_report_interval_us(uint32_t us)
{
    if (us == 0u) return MUYU_ALS_HID_DEFAULT_INTERVAL_US;
    if (us < MUYU_ALS_HID_MIN_INTERVAL_US) return MUYU_ALS_HID_MIN_INTERVAL_US;
    if (us > MUYU_ALS_HID_MAX_INTERVAL_US) return MUYU_ALS_HID_MAX_INTERVAL_US;
    return us;
}

/* Maps QSH sns_ambient_light.proto (data[0] = calibrated lux, data[1] = raw_adc) to
 * IOHIDAmbientLightSensorEventData channels (ch0..ch3) without 16-bit/32-bit overflow.
 * ch0 carries broadband raw_adc when reported, falling back to calibrated lux when
 * raw_adc is absent and lux > 0; ch1..ch3 remain 0. */
static inline void muyu_als_derive_channels(uint32_t lux, uint32_t raw_adc, MuyuAlsChannels *out)
{
    if (!out) return;
    out->ch0 = 0u;
    out->ch1 = 0u;
    out->ch2 = 0u;
    out->ch3 = 0u;
    if (raw_adc > 0u) {
        out->ch0 = muyu_als_clamp_value(raw_adc);
    } else if (lux > 0u) {
        out->ch0 = muyu_als_clamp_value(lux);
    }
}

static inline uint32_t muyu_als_clamp_cct_k(uint32_t cct_k)
{
    if (cct_k == 0u) return 0u;
    if (cct_k < MUYU_ALS_HID_CCT_MIN_K) return MUYU_ALS_HID_CCT_MIN_K;
    if (cct_k > MUYU_ALS_HID_CCT_MAX_K) return MUYU_ALS_HID_CCT_MAX_K;
    return cct_k;
}

static inline int muyu_als_should_publish_crgb(int truetone_enabled, int rgb_available)
{
    return (truetone_enabled != 0 && rgb_available != 0) ? 1 : 0;
}

/* Pure-C11 publication gate for CoreBrightness "crgb" property.
 * Never publishes crgb=1 at startup/probe or on QSH "rgb" SUID discovery alone;
 * crgb stays 0 until the first valid decoded "rgb" sample arrives, and reverts
 * to 0 immediately on fallback. */
typedef struct {
    uint8_t truetone_enabled;
    uint8_t has_valid_rgb_sample;
    uint8_t crgb_published;
    int8_t  prop_state; /* 0 = awaiting-rgb/disabled, 1 = active-rgb, -1 = fallback-lux-only */
} MuyuAlsCrgbGate;

static inline void muyu_als_crgb_gate_init(MuyuAlsCrgbGate *g, int truetone_enabled)
{
    if (!g) return;
    g->truetone_enabled = truetone_enabled ? 1u : 0u;
    g->has_valid_rgb_sample = 0u;
    g->crgb_published = 0u;
    g->prop_state = 0;
}

/* Record QSH "rgb" SUID discovery or absence.
 * Finding the SUID does NOT publish crgb=1 (waits for first valid sample).
 * Absence transitions to fallback-lux-only and clears crgb.
 * Returns 1 if IORegistry property state changed, 0 otherwise. */
static inline int muyu_als_crgb_gate_on_suid(MuyuAlsCrgbGate *g, int found)
{
    if (!g || !g->truetone_enabled) return 0;
    if (found) return 0;
    g->has_valid_rgb_sample = 0u;
    g->crgb_published = 0u;
    if (g->prop_state == -1) return 0;
    g->prop_state = -1;
    return 1;
}

/* Record an incoming "rgb" sample decode outcome (sample_valid != 0 iff valid CCT/XYZ).
 * Flips crgb from 0 to 1 on the first valid sample. Returns 1 iff property state changed. */
static inline int muyu_als_crgb_gate_on_sample(MuyuAlsCrgbGate *g, int sample_valid)
{
    if (!g || !g->truetone_enabled || !sample_valid) return 0;
    g->has_valid_rgb_sample = 1u;
    g->crgb_published = 1u;
    if (g->prop_state == 1) return 0;
    g->prop_state = 1;
    return 1;
}

/* Record RGB stream failure/fallback: clears crgb back to 0.
 * Returns 1 iff property state changed. */
static inline int muyu_als_crgb_gate_on_fallback(MuyuAlsCrgbGate *g)
{
    if (!g || !g->truetone_enabled) return 0;
    g->has_valid_rgb_sample = 0u;
    g->crgb_published = 0u;
    if (g->prop_state == -1) return 0;
    g->prop_state = -1;
    return 1;
}

static inline int muyu_als_crgb_gate_is_published(const MuyuAlsCrgbGate *g)
{
    return (g && g->truetone_enabled && g->has_valid_rgb_sample && g->crgb_published) ? 1 : 0;
}

static inline void muyu_als_hid_filter_init(MuyuAlsHidFilter *f, uint32_t interval_us)
{
    if (!f) return;
    f->report_interval_us = muyu_als_clamp_report_interval_us(interval_us);
    f->last_lux = 0u;
    f->last_cct_k = 0u;
    f->last_dispatch_ms = 0u;
    f->has_dispatched = 0u;
    f->last_has_color = 0u;
    f->suspended = 0u;
}

static inline void muyu_als_hid_filter_set_interval(MuyuAlsHidFilter *f, uint32_t interval_us)
{
    if (!f) return;
    f->report_interval_us = muyu_als_clamp_report_interval_us(interval_us);
}

static inline void muyu_als_hid_filter_set_suspended(MuyuAlsHidFilter *f, int suspended)
{
    if (!f) return;
    const uint8_t next = suspended ? 1u : 0u;
    if (f->suspended && !next) {
        /* Force the first sample after s2idle resume through to CoreBrightness. */
        f->has_dispatched = 0u;
    }
    f->suspended = next;
}

static inline int muyu_als_hid_filter_exceeds_deadband(const MuyuAlsHidFilter *f, uint32_t lux,
                                                       uint8_t color_on, uint32_t cct)
{
    const uint32_t dlux = (lux >= f->last_lux) ? (lux - f->last_lux) : (f->last_lux - lux);
    const uint32_t lux_step = f->last_lux / MUYU_ALS_HID_LUX_DEADBAND_DIV;
    const uint32_t lux_thresh = lux_step > MUYU_ALS_HID_LUX_DEADBAND_MIN
                                    ? lux_step
                                    : MUYU_ALS_HID_LUX_DEADBAND_MIN;
    if (dlux >= lux_thresh) return 1;
    if (color_on) {
        const uint32_t dcct = (cct >= f->last_cct_k) ? (cct - f->last_cct_k) : (f->last_cct_k - cct);
        if (dcct >= MUYU_ALS_HID_CCT_DEADBAND_K) return 1;
    }
    return 0;
}

/* Returns 1 when a HID ALS event (with optional True Tone colour temperature)
 * should be dispatched to IOHIDEventService clients: never while suspended;
 * immediately on first valid sample, display-wake force_replay, or colour
 * availability transitions; otherwise only when lux changes by at least
 * max(2, last_lux / 20) (5%) or CCT changes by at least 60 K, rate-limited by
 * report_interval_us. Flat lux & CCT never trigger periodic re-dispatch. */
static inline int muyu_als_hid_filter_accept_color(MuyuAlsHidFilter *f, uint32_t lux,
                                                   int has_color, uint32_t cct_k,
                                                   uint64_t now_ms, int force_replay)
{
    if (!f || f->suspended) return 0;
    lux = muyu_als_clamp_value(lux);
    const uint8_t color_on = (has_color != 0 && cct_k != 0u) ? 1u : 0u;
    const uint32_t cct = color_on ? muyu_als_clamp_cct_k(cct_k) : 0u;
    if (!f->has_dispatched ||
        force_replay != 0 ||
        color_on != f->last_has_color) {
        f->has_dispatched = 1u;
        f->last_lux = lux;
        f->last_has_color = color_on;
        f->last_cct_k = cct;
        f->last_dispatch_ms = now_ms;
        return 1;
    }
    if (!muyu_als_hid_filter_exceeds_deadband(f, lux, color_on, cct)) {
        return 0;
    }
    const uint64_t min_ms = ((uint64_t)f->report_interval_us + 999ull) / 1000ull;
    if (now_ms >= f->last_dispatch_ms && (now_ms - f->last_dispatch_ms) < min_ms) {
        return 0;
    }
    f->has_dispatched = 1u;
    f->last_lux = lux;
    f->last_has_color = color_on;
    f->last_cct_k = cct;
    f->last_dispatch_ms = now_ms;
    return 1;
}

/* Returns remaining milliseconds to defer a rate-limited significant change so
 * an on-change sensor stream still settles after report_interval_us, or 0 when
 * no deferred dispatch is needed (suspended, flat/within deadband, or ready). */
static inline uint32_t muyu_als_hid_filter_defer_ms(const MuyuAlsHidFilter *f, uint32_t lux,
                                                    int has_color, uint32_t cct_k,
                                                    uint64_t now_ms)
{
    if (!f || f->suspended || !f->has_dispatched) return 0u;
    lux = muyu_als_clamp_value(lux);
    const uint8_t color_on = (has_color != 0 && cct_k != 0u) ? 1u : 0u;
    const uint32_t cct = color_on ? muyu_als_clamp_cct_k(cct_k) : 0u;
    if (color_on != f->last_has_color) return 0u;
    if (!muyu_als_hid_filter_exceeds_deadband(f, lux, color_on, cct)) return 0u;
    const uint64_t min_ms = ((uint64_t)f->report_interval_us + 999ull) / 1000ull;
    if (now_ms < f->last_dispatch_ms) return 0u;
    const uint64_t elapsed = now_ms - f->last_dispatch_ms;
    if (elapsed >= min_ms) return 0u;
    const uint64_t rem = min_ms - elapsed;
    return rem > UINT32_MAX ? UINT32_MAX : (uint32_t)rem;
}

static inline int muyu_als_hid_filter_accept_ex(MuyuAlsHidFilter *f, uint32_t lux,
                                                uint64_t now_ms, int force_replay)
{
    return muyu_als_hid_filter_accept_color(f, lux, 0, 0u, now_ms, force_replay);
}

static inline int muyu_als_hid_filter_accept(MuyuAlsHidFilter *f, uint32_t lux, uint64_t now_ms)
{
    return muyu_als_hid_filter_accept_ex(f, lux, now_ms, 0);
}

/* Matching predicate for IOHIDEventService::copyMatchingEvent(OSDictionary *matching).
 * Accepts NULL matching dict, matching dict without EventType, or EventType == 12 (ALS). */
static inline int muyu_als_matching_accepts(int has_event_type, uint32_t event_type)
{
    return (!has_event_type || event_type == MUYU_ALS_HID_EVENT_TYPE_ALS) ? 1 : 0;
}

/* Derives the built-in display container UUID via FNV-1a(seed + "builtin-display-container"). */
static inline void muyu_als_format_container_uuid(uint64_t seed, char out[37])
{
    static const char label[] = "builtin-display-container";
    static const char hex[] = "0123456789ABCDEF";
    uint8_t u[16];
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned i = 0; i < 8u; ++i) {
        h = (h ^ ((seed >> (8u * i)) & 0xffu)) * 0x100000001b3ull;
    }
    for (unsigned half = 0; half < 2u; ++half) {
        for (unsigned k = 0; label[k]; ++k) {
            h = (h ^ (uint8_t)label[k]) * 0x100000001b3ull;
        }
        h = (h ^ (uint64_t)half) * 0x100000001b3ull;
        for (unsigned i = 0; i < 8u; ++i) {
            u[half * 8u + i] = (uint8_t)(h >> (8u * i));
        }
    }
    u[6] = (uint8_t)((u[6] & 0x0fu) | 0x50u);
    u[8] = (uint8_t)((u[8] & 0x3fu) | 0x80u);
    static const uint8_t dash_after[16] = { 0, 0, 0, 1, 0, 1, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0 };
    unsigned p = 0u;
    for (unsigned i = 0; i < 16u; ++i) {
        out[p++] = hex[(u[i] >> 4) & 0xfu];
        out[p++] = hex[u[i] & 0xfu];
        if (dash_after[i]) out[p++] = '-';
    }
    out[p] = '\0';
}

#ifdef __cplusplus
}
#endif

#endif /* MUYU_ALS_HID_CORE_H */
