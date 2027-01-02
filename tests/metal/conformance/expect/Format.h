// SPDX-License-Identifier: BSD-2-Clause-Patent
// What the bits of a texel or a vertex attribute mean (Metal Shading Language specification, 7.7 "Texture addressing and conversion rules").
#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace expect {

enum class Kind : uint8_t { Unorm, Snorm, Uint, Sint, Float, Srgb, ExtendedRange, SharedExponent };

struct Channel {
    uint8_t offset = 0, bits = 0;                          // of the little-endian texel; no bits: absent, reads as 0, or 1 for alpha
};

struct Format {
    const char *name;
    uint8_t bytes;
    Kind kind;                                             // Srgb: of the colour channels, alpha is Unorm
    Channel channel[4];                                    // red, green, blue, alpha
};

using Texel = std::array<double, 4>;

inline double linearFromSrgb(double x) { return x <= 0.04045 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4); }
inline double srgbFromLinear(double x) { return x <= 0.0031308 ? x * 12.92 : 1.055 * std::pow(x, 1 / 2.4) - 0.055; }

inline uint64_t bitsAt(const uint8_t *texel, Channel channel) {
    uint64_t value = 0;
    for (int bit = channel.bits; bit--;)
        value = value << 1 | (texel[(channel.offset + bit) / 8] >> (channel.offset + bit) % 8 & 1);
    return value;
}

inline void setBits(uint8_t *texel, Channel channel, uint64_t value) {
    for (int bit = 0; bit < channel.bits; bit++) {
        uint8_t mask = uint8_t(1 << (channel.offset + bit) % 8);
        uint8_t &byte = texel[(channel.offset + bit) / 8];
        byte = value >> bit & 1 ? byte | mask : byte & ~mask;
    }
}

// 32-, 16-, 11- and 10-bit floating point; the last two have no sign.
inline double floatFromBits(uint64_t value, int bits) {
    if (bits == 32) {
        uint32_t word = uint32_t(value);
        float single;
        std::memcpy(&single, &word, 4);
        return single;
    }
    int mantissaBits = bits == 16 ? 10 : bits - 5;
    int exponent = int(value >> mantissaBits & 31);
    double mantissa = double(value & ((1u << mantissaBits) - 1)) / (1 << mantissaBits);
    double magnitude = exponent == 31 ? (mantissa ? NAN : INFINITY)
                     : exponent       ? std::ldexp(1 + mantissa, exponent - 15)
                                      : std::ldexp(mantissa, -14);
    return bits == 16 && value >> 15 ? -magnitude : magnitude;
}

// Of a value the format holds exactly.
inline uint64_t bitsFromFloat(double value, int bits) {
    if (bits == 32) {
        float single = float(value);
        uint32_t word;
        std::memcpy(&word, &single, 4);
        return word;
    }
    int mantissaBits = bits == 16 ? 10 : bits - 5;
    uint64_t sign = bits == 16 && std::signbit(value) ? 1u << 15 : 0;
    value = std::fabs(value);
    if (!value) return sign;
    int exponent = std::ilogb(value);
    if (exponent < -14) return sign | uint64_t(std::ldexp(value, 14 + mantissaBits));
    uint64_t mantissa = uint64_t(std::ldexp(value, mantissaBits - exponent)) - (uint64_t(1) << mantissaBits);
    return sign | uint64_t(exponent + 15) << mantissaBits | mantissa;
}

inline Texel decode(const Format &format, const uint8_t *texel) {
    Texel result{0, 0, 0, 1};
    if (format.kind == Kind::SharedExponent) {             // nine bits of mantissa each, five of exponent, bias 15
        double scale = std::ldexp(1, int(bitsAt(texel, {27, 5})) - 15 - 9);
        for (int i = 0; i < 3; i++) result[i] = double(bitsAt(texel, format.channel[i])) * scale;
        return result;
    }
    for (int i = 0; i < 4; i++) {
        Channel channel = format.channel[i];
        if (!channel.bits) continue;
        uint64_t raw = bitsAt(texel, channel);
        uint64_t half = uint64_t(1) << (channel.bits - 1);
        double top = double(half - 1) * 2 + 1, integer = raw & half ? double(raw) - double(half) * 2 : double(raw);
        switch (format.kind) {
        case Kind::Unorm: result[i] = double(raw) / top; break;
        case Kind::Srgb: result[i] = i < 3 ? linearFromSrgb(double(raw) / top) : double(raw) / top; break;
        case Kind::Snorm: result[i] = std::fmax(integer / double(half - 1), -1); break;
        case Kind::Uint: result[i] = double(raw); break;
        case Kind::Sint: result[i] = integer; break;
        case Kind::Float: result[i] = floatFromBits(raw, channel.bits); break;
        case Kind::ExtendedRange: result[i] = (double(raw) - 384) / 510; break;
        case Kind::SharedExponent: break;
        }
    }
    return result;
}

inline double clamped(double value, double low, double high) { return std::fmin(std::fmax(value, low), high); }

// Rounds normalized values to the nearest; a floating-point format must hold the value exactly. Not for SharedExponent.
inline void encode(const Format &format, Texel value, uint8_t *texel) {
    std::memset(texel, 0, format.bytes);
    for (int i = 0; i < 4; i++) {
        Channel channel = format.channel[i];
        if (!channel.bits) continue;
        double half = std::ldexp(1, channel.bits - 1), top = half * 2 - 1, x = value[i];
        double raw = 0;
        switch (format.kind) {
        case Kind::Unorm: raw = std::round(clamped(x, 0, 1) * top); break;
        case Kind::Srgb: raw = std::round((i < 3 ? srgbFromLinear(clamped(x, 0, 1)) : clamped(x, 0, 1)) * top); break;
        case Kind::Snorm: raw = std::round(clamped(x, -1, 1) * (half - 1)); break;
        case Kind::Uint: raw = clamped(x, 0, top); break;
        case Kind::Sint: raw = clamped(x, -half, half - 1); break;
        case Kind::ExtendedRange: raw = std::round(clamped(x * 510 + 384, 0, top)); break;
        case Kind::Float: setBits(texel, channel, bitsFromFloat(x, channel.bits)); continue;
        case Kind::SharedExponent: continue;
        }
        setBits(texel, channel, uint64_t(int64_t(raw)));
    }
}

}  // namespace expect
