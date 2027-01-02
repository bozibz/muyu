// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../varying_pixels.h"
#include <bit>
#include <cassert>
#include <cstdio>
#include <limits>

int main() {
    using namespace muyu::varying;
    static_assert(side == 16 && imageBytes == 4096);
    const auto bits = [](float x) { return std::bit_cast<uint32_t>(x); };
    const float inf = std::numeric_limits<float>::infinity();
    const float max = std::numeric_limits<float>::max();
    std::array<Pixel, count> data;
    for (auto pattern : {Pattern::Direct, Pattern::Swizzle, Pattern::Gradient}) {
        for (unsigned i = 0; i < count; ++i) {
            const float x = 1 + 3.f * (float(i % side) + .5f) / (2 * side * 1024);
            if (pattern == Pattern::Gradient)
                data[i] = {bits(float(_Float16(x))), bits(1 + 0x1p-12f), bits(.25f), bits(1.f)};
            else {
                data[i] = {bits(inf), bits(65504.f), bits(-inf), bits(.5f)};
                if (pattern == Pattern::Swizzle) std::swap(data[i][1], data[i][2]);
            }
        }
        const auto original = check(pattern, data.data());
        assert(original.mismatches == 0 && original.controlErrors == 0);
        if (pattern == Pattern::Gradient) {
            assert(original.controls == count * 3 && original.floatErrors == count && original.truncErrors == 96);
            assert(original.maximum == 31. / 65536 && !original.nonfinite && !original.differsFromFirstRow);
        } else assert(original.controls == count * 2 && original.infinity == count * 2 && !original.other);
        data.back()[1] ^= 1;
        auto result = check(pattern, data.data());
        assert(result.first == count - 1 && result.mismatches == 1 && result.errors[1] == 1);
        assert(result.actual[1] == (result.wanted[1] ^ 1));
        data.back()[1] ^= 1;
        // Model the old fold, which exposed float interpolation on widening.
        for (unsigned i = 0; i < count; ++i) {
            if (pattern == Pattern::Gradient)
                data[i][0] = bits(1 + 3.f * (float(i % side) + .5f) / (2 * side * 1024));
            else {
                data[i][0] = bits(max);
                data[i][pattern == Pattern::Direct ? 2 : 1] = bits(-max);
            }
        }
        result = check(pattern, data.data());
        assert(result.first == 0 && result.mismatches == count && result.errors[0] == count);
        if (pattern == Pattern::Gradient) {
            assert(!result.floatErrors && result.maximum == 0 && result.absoluteSum == 0 && !result.controlErrors);
            for (unsigned i = 0; i < count; ++i) data[i][0] = bits(i % side < 11 ? 1.f : 1 + 0x1p-10f);
            result = check(pattern, data.data());
            assert(result.mismatches == 96 && result.first == 5 && !result.truncErrors && result.floatErrors == count);
            assert(result.maximum == 63. / 65536 && result.errorSum == -result.absoluteSum);
            data.back()[0] = bits(inf);
            result = check(pattern, data.data());
            assert(result.nonfinite == 1 && result.differsFromFirstRow == 1);
        } else {
            assert(result.floatMax == count * 2 && !result.other);
            for (auto &pixel : data) {
                pixel[0] = bits(65504.f);
                pixel[pattern == Pattern::Direct ? 2 : 1] = bits(-65504.f);
            }
            assert(check(pattern, data.data()).halfMax == count * 2);
            data[0][0] = bits(-65504.f);
            assert(check(pattern, data.data()).other == 1);
        }
        std::memset(data.data(), 0xa5, sizeof data);
        assert(check(pattern, data.data()).mismatches == count);
    }
    std::puts("PASS varying pixels: 768 exact, channel errors, old widening and untouched readback");
}
