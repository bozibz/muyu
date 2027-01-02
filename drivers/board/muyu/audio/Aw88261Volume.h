// SPDX-License-Identifier: BSD-3-Clause
// AW88261 (PID 0x2113) register 0x05, bits 9:0. The low field has
// six storage bits but rolls over after 48 attenuation steps.
#pragma once
#include <stdint.h>

namespace muyuaudio {

struct Aw88261Volume {
    static constexpr unsigned kStepsPerCoarse = 48;
    static constexpr unsigned kMaxSteps = 720;
    static constexpr uint16_t kMask = 0x03ff;

    // Absolute attenuation, independent of the ALSA profile-relative control.
    // Power and hardware mute are separate controls in register 0x04.
    static constexpr uint16_t encode(unsigned steps) {
        const unsigned value = steps > kMaxSteps ? kMaxSteps : steps;
        return uint16_t(((value / kStepsPerCoarse) << 6) | (value % kStepsPerCoarse));
    }

    // Decode the stored value as-is, even for noncanonical readback.
    static constexpr uint16_t decode(uint16_t reg) {
        return uint16_t(((reg & kMask) >> 6) * kStepsPerCoarse + (reg & 0x3fu));
    }

    static constexpr uint16_t replace(uint16_t reg, unsigned steps) {
        return uint16_t((reg & ~kMask) | encode(steps));
    }

    static constexpr bool canonical(uint16_t reg) {
        const unsigned steps = decode(reg);
        return steps <= kMaxSteps && (reg & kMask) == encode(steps);
    }
};

}  // namespace muyuaudio
