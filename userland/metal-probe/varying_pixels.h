// SPDX-License-Identifier: BSD-2-Clause-Patent
// CPU reference for the three 16x16 RGBA32Float fragment exports.
#pragma once
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace muyu::varying {
constexpr unsigned side = 16, count = side * side, channels = 4;
using Pixel = std::array<uint32_t, channels>;
constexpr unsigned rowBytes = side * sizeof(Pixel), imageBytes = side * rowBytes;
static_assert(rowBytes == 256);
enum class Pattern { Direct, Swizzle, Gradient };

constexpr Pixel expected(Pattern pattern, unsigned column) {
    // The other two values are the largest finite half and exactly one half.
    if (pattern == Pattern::Direct) return {0x7f800000, 0x477fe000, 0xff800000, 0x3f000000};
    if (pattern == Pattern::Swizzle) return {0x7f800000, 0xff800000, 0x477fe000, 0x3f000000};
    // Across a triangle twice the image width, the half input rises by
    // three ULPs. Pixel centers never land on a tie. Preserve the float lane.
    const unsigned ulps = (3 * (2 * column + 1) + 2 * side) / (4 * side);
    return {0x3f800000u + (ulps << 13), 0x3f800800, 0x3e800000, 0x3f800000};
}

struct Check {
    unsigned mismatches = 0;
    std::array<unsigned, channels> errors{};
    unsigned first = count;
    Pixel wanted{}, actual{};
    unsigned controls = 0, controlErrors = 0;
    unsigned infinity = 0, halfMax = 0, floatMax = 0, other = 0;
    unsigned floatErrors = 0, truncErrors = 0, nonfinite = 0;
    double errorSum = 0, absoluteSum = 0, squareSum = 0, maximum = 0;
    std::array<uint32_t, side> firstRow{};
    unsigned differsFromFirstRow = 0;
};

inline Check check(Pattern pattern, const void *bytes) {
    Check result;
    for (unsigned i = 0; i < count; ++i) {
        const Pixel want = expected(pattern, i % side);
        Pixel got;
        std::memcpy(got.data(), static_cast<const uint8_t *>(bytes) + i * sizeof(Pixel), sizeof(Pixel));
        // Keep the historical bitwise comparison below. Measure the finite
        // gradient against exact pixel-center interpolation separately.
        for (unsigned c = 0; c < channels; ++c) {
            if (pattern == Pattern::Gradient && c == 0) {
                const unsigned x = i % side;
                if (i < side) result.firstRow[x] = got[c];
                else result.differsFromFirstRow += result.firstRow[x] != got[c];
                const unsigned numerator = 3 * (2 * x + 1);
                const float linear = 1.f + float(numerator) / (4 * side * 1024);
                const uint32_t truncated = 0x3f800000u + ((numerator / (4 * side)) << 13);
                result.floatErrors += got[c] != std::bit_cast<uint32_t>(linear);
                result.truncErrors += got[c] != truncated;
                const double delta = double(std::bit_cast<float>(got[c])) - linear;
                if (!std::isfinite(delta)) { ++result.nonfinite; continue; }
                result.errorSum += delta;
                result.absoluteSum += std::abs(delta);
                result.squareSum += delta * delta;
                if (std::abs(delta) > result.maximum) result.maximum = std::abs(delta);
            } else if ((want[c] & 0x7fffffffu) == 0x7f800000u) {
                // Remove only the expected sign. A wrong-sign result is always other.
                switch (got[c] ^ (want[c] & 0x80000000u)) {
                    case 0x7f800000u: ++result.infinity; break;
                    case 0x477fe000u: ++result.halfMax; break;
                    case 0x7f7fffffu: ++result.floatMax; break;
                    default: ++result.other; break;
                }
            } else {
                ++result.controls;
                result.controlErrors += want[c] != got[c];
            }
        }
        if (want == got) continue;
        if (result.mismatches == 0) {
            result.first = i;
            result.wanted = want;
            result.actual = got;
        }
        ++result.mismatches;
        for (unsigned c = 0; c < channels; ++c) result.errors[c] += want[c] != got[c];
    }
    return result;
}
} // namespace muyu::varying
