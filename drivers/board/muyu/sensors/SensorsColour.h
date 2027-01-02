/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 xiaomipad7pro-macos contributors. */
/*
 * CIE 1931 XYZ and chromaticity helpers for True Tone ambient light sensing:
 *   - Planckian radiator CIE 1960 (u, v) -> CIE 1931 (x, y) & XYZ (Y in lux)
 *     from correlated colour temperature (1000..15000 K), ported from erhai
 *     Sm8750Sensors/SensorsColour.h (59fa96f7, BSD-2-Clause-Patent), using
 *     M. Krystek, "An algorithm to calculate correlated colour temperature",
 *     Color Research & Application 10 (1985) 38-40.
 *   - Linear RGB -> CIE 1931 XYZ and McCamy (1992) CIE XYZ -> CCT conversion,
 *     plus multi-channel QSH "rgb" / "cct" payload decoder supporting both
 *     ADSP-calibrated CCT streams (Sensortek stk_stk3bcx / stk37600) and
 *     calibrated R/G/B[/C] irradiance streams (Qualcomm sns_rgb.proto).
 *
 * Freestanding C11/C++20 header: zero <math.h>, zero allocation, NaN/Inf-safe.
 */
#ifndef SENSORS_COLOUR_H
#define SENSORS_COLOUR_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SENSORS_COLOUR_CCT_MIN_K     1000.0
#define SENSORS_COLOUR_CCT_MAX_K     15000.0
#define SENSORS_COLOUR_CCT_DEFAULT_K 6500.0

enum {
    SENSORS_RGB_LAYOUT_AUTO   = 0u,
    SENSORS_RGB_LAYOUT_CCT0   = 1u, /* data[0] = calibrated CCT (K) */
    SENSORS_RGB_LAYOUT_RGB012 = 2u, /* data[0..2] = calibrated linear R, G, B */
    SENSORS_RGB_LAYOUT_CCT3   = 3u, /* data[3] = calibrated CCT (K) */
    SENSORS_RGB_LAYOUT_CCT4   = 4u, /* data[4] = calibrated CCT (K) */
    SENSORS_RGB_LAYOUT_CCT5   = 5u, /* data[5] = calibrated CCT (K) */
};

enum {
    SENSORS_RGB_SRC_NONE = 0u,
    SENSORS_RGB_SRC_CCT  = 1u, /* explicit ADSP-calibrated CCT -> Planckian XYZ */
    SENSORS_RGB_SRC_RGB  = 2u, /* calibrated R/G/B -> CIE XYZ + McCamy CCT */
};

typedef struct {
    int valid;
    uint32_t source;       /* SENSORS_RGB_SRC_* */
    double kelvin;         /* correlated colour temperature in Kelvin (1000..15000) */
    double xyz_unit[3];    /* CIE 1931 XYZ normalized to Y = 1.0 */
    int has_lux;           /* 1 if payload also carried a calibrated lux value */
    double lux;            /* optional lux from payload */
} SensorsQshRgbDecoded;

static inline int sensors_colour_is_finite(double x)
{
    return ((x - x) == 0.0) ? 1 : 0;
}

static inline double sensors_colour_f32_bits_to_double(uint32_t bits)
{
    float v = 0.0f;
    memcpy(&v, &bits, sizeof(v));
    return (double)v;
}

static inline int sensors_colour_kelvin_valid(double kelvin)
{
    return (sensors_colour_is_finite(kelvin) &&
            kelvin >= SENSORS_COLOUR_CCT_MIN_K &&
            kelvin <= SENSORS_COLOUR_CCT_MAX_K) ? 1 : 0;
}

static inline double sensors_colour_clamp_kelvin(double kelvin)
{
    if (!sensors_colour_is_finite(kelvin)) return SENSORS_COLOUR_CCT_DEFAULT_K;
    if (kelvin < SENSORS_COLOUR_CCT_MIN_K) return SENSORS_COLOUR_CCT_MIN_K;
    if (kelvin > SENSORS_COLOUR_CCT_MAX_K) return SENSORS_COLOUR_CCT_MAX_K;
    return kelvin;
}

/* Krystek (1985) CIE 1960 UCS (u, v) coordinates on the Planckian locus. */
static inline void sensors_colour_uv(double kelvin, double uv[2])
{
    if (!uv) return;
    const double t = sensors_colour_clamp_kelvin(kelvin);
    const double t2 = t * t;
    uv[0] = (0.860117757 + 1.54118254e-4 * t + 1.28641212e-7 * t2) /
            (1.0 + 8.42420235e-4 * t + 7.08145163e-7 * t2);
    uv[1] = (0.317398726 + 4.22806245e-5 * t + 4.20481691e-8 * t2) /
            (1.0 - 2.89741816e-5 * t + 1.61456053e-7 * t2);
}

/* CIE 1931 chromaticity (x, y) on the Planckian locus at the given Kelvin. */
static inline void sensors_colour_xy(double kelvin, double xy[2])
{
    double uv[2];
    if (!xy) return;
    sensors_colour_uv(kelvin, uv);
    const double denom = 2.0 * uv[0] - 8.0 * uv[1] + 4.0;
    xy[0] = (3.0 * uv[0]) / denom;
    xy[1] = (2.0 * uv[1]) / denom;
}

/* CIE 1931 XYZ, Y in lux, of light known by its illuminance and colour temperature
 * on the Planckian locus (Krystek 1985, matching erhai 59fa96f7). */
static inline void sensors_colour_xyz(double kelvin, double lux, double xyz[3])
{
    double uv[2];
    if (!xyz) return;
    const double l = (sensors_colour_is_finite(lux) && lux > 0.0) ? lux : 0.0;
    sensors_colour_uv(kelvin, uv);
    xyz[0] = l * 1.5 * uv[0] / uv[1];
    xyz[1] = l;
    xyz[2] = l * (4.0 - uv[0] - 10.0 * uv[1]) / (2.0 * uv[1]);
}

/* Scale a Y=1.0 normalized CIE 1931 XYZ triple to the requested illuminance (lux). */
static inline void sensors_colour_scale_xyz(const double xyz_unit[3], double lux, double xyz_out[3])
{
    if (!xyz_unit || !xyz_out) return;
    const double l = (sensors_colour_is_finite(lux) && lux > 0.0) ? lux : 0.0;
    xyz_out[0] = sensors_colour_is_finite(xyz_unit[0]) ? (xyz_unit[0] * l) : 0.0;
    xyz_out[1] = sensors_colour_is_finite(xyz_unit[1]) ? (xyz_unit[1] * l) : 0.0;
    xyz_out[2] = sensors_colour_is_finite(xyz_unit[2]) ? (xyz_unit[2] * l) : 0.0;
}

/* McCamy (1992) correlated colour temperature (Kelvin) from CIE 1931 XYZ.
 * Returns 0.0 when XYZ is invalid, non-positive, or far outside white-illuminant chromaticity. */
static inline double sensors_colour_xyz_to_cct(double x, double y, double z)
{
    if (!sensors_colour_is_finite(x) || !sensors_colour_is_finite(y) || !sensors_colour_is_finite(z)) {
        return 0.0;
    }
    if (x < 0.0 || y <= 0.0 || z < 0.0) return 0.0;
    const double sum = x + y + z;
    if (!sensors_colour_is_finite(sum) || sum <= 1e-12) return 0.0;
    const double cx = x / sum;
    const double cy = y / sum;
    /* Restrict to plausible white/Planckian illuminant chromaticities (1000..15000 K). */
    if (cx < 0.24 || cx > 0.66 || cy < 0.24 || cy > 0.45) return 0.0;
    const double denom = 0.1858 - cy;
    if (denom > -1e-6 && denom < 1e-6) return 0.0;
    const double n = (cx - 0.3320) / denom;
    const double cct = ((449.0 * n + 3525.0) * n + 6823.3) * n + 5520.33;
    if (!sensors_colour_is_finite(cct) || cct < 800.0 || cct > 20000.0) return 0.0;
    return sensors_colour_clamp_kelvin(cct);
}

/* Convert calibrated linear RGB (sRGB / Rec. 709 D65 primaries) to CIE 1931 XYZ
 * scaled so Y == lux, and compute McCamy CCT. Returns 1 on valid white-illuminant
 * RGB, 0 on negative/zero/NaN/out-of-gamut input. */
static inline int sensors_colour_rgb_to_xyz(double r, double g, double b, double lux,
                                            double xyz[3], double *out_cct)
{
    if (xyz) {
        xyz[0] = 0.0;
        xyz[1] = 0.0;
        xyz[2] = 0.0;
    }
    if (out_cct) *out_cct = 0.0;
    if (!sensors_colour_is_finite(r) || !sensors_colour_is_finite(g) || !sensors_colour_is_finite(b)) {
        return 0;
    }
    if (r < 0.0 || g < 0.0 || b < 0.0) return 0.0;
    const double x0 = 0.4124564 * r + 0.3575761 * g + 0.1804375 * b;
    const double y0 = 0.2126729 * r + 0.7151522 * g + 0.0721750 * b;
    const double z0 = 0.0193339 * r + 0.1191920 * g + 0.9503041 * b;
    if (!sensors_colour_is_finite(y0) || y0 <= 1e-9) return 0;
    const double cct = sensors_colour_xyz_to_cct(x0, y0, z0);
    if (!sensors_colour_kelvin_valid(cct)) return 0;
    if (xyz) {
        const double l = (sensors_colour_is_finite(lux) && lux > 0.0) ? lux : 0.0;
        const double scale = l / y0;
        xyz[0] = x0 * scale;
        xyz[1] = l;
        xyz[2] = z0 * scale;
    }
    if (out_cct) *out_cct = cct;
    return 1;
}

static inline int sensors_colour_emit_cct_decoded(double kelvin, SensorsQshRgbDecoded *out)
{
    if (!out || !sensors_colour_kelvin_valid(kelvin)) return 0;
    out->valid = 1;
    out->source = SENSORS_RGB_SRC_CCT;
    out->kelvin = kelvin;
    sensors_colour_xyz(kelvin, 1.0, out->xyz_unit);
    return 1;
}

static inline int sensors_colour_emit_rgb_decoded(double r, double g, double b,
                                                  SensorsQshRgbDecoded *out)
{
    double cct = 0.0;
    if (!out) return 0;
    if (!sensors_colour_rgb_to_xyz(r, g, b, 1.0, out->xyz_unit, &cct)) return 0;
    out->valid = 1;
    out->source = SENSORS_RGB_SRC_RGB;
    out->kelvin = cct;
    return 1;
}

/* Decode up to 8 float32 channels from a QSH "rgb" / "cct" STD_SENSOR_EVENT (1025).
 * Supports explicit layout override (SENSORS_RGB_LAYOUT_*) or AUTO detection covering:
 *   - Sensortek stk_stk3bcx / stk37600 CCT-first payloads ([CCT, ...])
 *   - Standard Qualcomm sns_rgb.proto calibrated linear RGB ([R, G, B] / [R, G, B, C])
 *   - Extended RGB + explicit ADSP-calibrated CCT ([R, G, B, CCT] / [R, G, B, C, W, CCT])
 * Returns 1 on valid colour extraction, 0 if invalid/dark/unusable. */
static inline int sensors_colour_decode_qsh_rgb(const uint32_t *data_bits, uint32_t count,
                                                uint32_t layout_mode, SensorsQshRgbDecoded *out)
{
    double d[8];
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (!data_bits || count == 0u) return 0;

    const uint32_t n = count > 8u ? 8u : count;
    for (uint32_t i = 0u; i < n; ++i) {
        d[i] = sensors_colour_f32_bits_to_double(data_bits[i]);
    }

    switch (layout_mode) {
    case SENSORS_RGB_LAYOUT_CCT0:
        return sensors_colour_emit_cct_decoded(d[0], out);
    case SENSORS_RGB_LAYOUT_RGB012:
        if (n < 3u) return 0;
        return sensors_colour_emit_rgb_decoded(d[0], d[1], d[2], out);
    case SENSORS_RGB_LAYOUT_CCT3:
        if (n < 4u) return 0;
        return sensors_colour_emit_cct_decoded(d[3], out);
    case SENSORS_RGB_LAYOUT_CCT4:
        if (n < 5u) return 0;
        return sensors_colour_emit_cct_decoded(d[4], out);
    case SENSORS_RGB_LAYOUT_CCT5:
        if (n < 6u) return 0;
        return sensors_colour_emit_cct_decoded(d[5], out);
    case SENSORS_RGB_LAYOUT_AUTO:
    default:
        break;
    }

    /* 1- or 2-float event: [CCT] or [CCT, lux]. */
    if (n < 3u) {
        if (!sensors_colour_emit_cct_decoded(d[0], out)) return 0;
        if (n == 2u && sensors_colour_is_finite(d[1]) && d[1] >= 0.0 && d[1] <= 1e7) {
            out->has_lux = 1;
            out->lux = d[1];
        }
        return 1;
    }

    /* CCT-first payload (e.g. Sensortek stk3bcx/stk37600: d[0]=CCT in K, d[1..3]=norm/irrad):
     * physical white ambient light never has R > 4x G and R > 4x B while R is 1000..15000. */
    if (sensors_colour_kelvin_valid(d[0])) {
        const int g_pos = (sensors_colour_is_finite(d[1]) && d[1] > 0.0);
        const int b_pos = (sensors_colour_is_finite(d[2]) && d[2] > 0.0);
        if (!g_pos || !b_pos || (d[0] > 4.0 * d[1] && d[0] > 4.0 * d[2])) {
            return sensors_colour_emit_cct_decoded(d[0], out);
        }
    }

    /* Extended [R, G, B, CCT] or [R, G, B, C, W, CCT] where explicit CCT >> R+G+B
     * (prevents mistaking a broadband Clear channel ~ R+G+B for a Kelvin value). */
    if (sensors_colour_is_finite(d[0]) && sensors_colour_is_finite(d[1]) && sensors_colour_is_finite(d[2]) &&
        d[0] >= 0.0 && d[1] >= 0.0 && d[2] >= 0.0) {
        const double rgb_sum = d[0] + d[1] + d[2];
        if (n >= 4u && sensors_colour_kelvin_valid(d[3]) && d[3] > 2.5 * rgb_sum) {
            return sensors_colour_emit_cct_decoded(d[3], out);
        }
        if (n >= 6u && sensors_colour_kelvin_valid(d[5]) && d[5] > 2.5 * rgb_sum) {
            return sensors_colour_emit_cct_decoded(d[5], out);
        }
    }

    /* Standard calibrated linear RGB ([R, G, B] or [R, G, B, C, ...]). */
    if (sensors_colour_emit_rgb_decoded(d[0], d[1], d[2], out)) {
        return 1;
    }

    /* Fallback: if d[0] itself is a valid Kelvin reading, use it. */
    return sensors_colour_emit_cct_decoded(d[0], out);
}

#ifdef __cplusplus
}
#endif

#endif /* SENSORS_COLOUR_H */
