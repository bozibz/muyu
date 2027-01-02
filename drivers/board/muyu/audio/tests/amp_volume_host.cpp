// SPDX-License-Identifier: BSD-3-Clause
// Pure arithmetic tests for the AW88261. No ACF, I2C or audio I/O.
#include "Aw88261Volume.h"
#include "SpeakerMix.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

using Volume = muyuaudio::Aw88261Volume;

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        exit(1); \
    } \
} while (0)

static_assert(Volume::encode(0) == 0);
static_assert(Volume::encode(720) == 0x3c0);
static_assert(Volume::encode(UINT_MAX) == 0x3c0);
static_assert(Volume::decode(0xffff) == 783);
static_assert(Volume::replace(0xffff, 24) == 0xfc18);
static_assert(Volume::canonical(0xffc0) && !Volume::canonical(0xffff));
static_assert(muyuaudio::muyu_clamp_atten((1ull << 32) + 24) == 384);
static_assert(muyuaudio::muyu_clamp_atten(UINT64_MAX) == 384);

static void historyAndBoundaries() {
    // Music's ACF initial value, the current default, the previous default,
    // the diagnostic preset and the upper limit of the public control.
    CHECK(Volume::encode(0x11) == 0x11);
    CHECK(Volume::encode(0x18) == 0x18);
    CHECK(Volume::encode(0x60) == 0x80);
    CHECK(Volume::encode(0x100) == 0x150);
    CHECK(Volume::encode(0x180) == 0x200);
    CHECK(Volume::decode(0x60) == 80 && Volume::decode(0x180) == 288);

    // Writing linear steps directly made attenuation *decrease* at 63 -> 64.
    CHECK(Volume::decode(0x3f) == 63 && Volume::decode(0x40) == 48);
    CHECK(!Volume::canonical(0x3f) && Volume::canonical(0x40));
    CHECK(Volume::encode(47) == 47 && Volume::encode(48) == 0x40);
    CHECK(Volume::encode(63) == 0x4f && Volume::encode(64) == 0x50);
    CHECK(Volume::encode(719) == 0x3af && Volume::encode(721) == 0x3c0);
    CHECK(!Volume::canonical(0x3c1) && !Volume::canonical(0x3ff));
    CHECK(Volume::replace(0xabff, UINT_MAX) == 0xabc0);
}

static void allRegisterValues() {
    unsigned valid = 0;
    for (unsigned raw = 0; raw <= UINT16_MAX; ++raw) {
        const auto reg = uint16_t(raw);
        const unsigned coarse = (raw >> 6) & 15u;
        const unsigned fine = raw & 63u;
        const unsigned steps = 48 * coarse + fine;
        const bool expected = fine < 48 && (coarse < 15 || fine == 0);
        CHECK(Volume::decode(reg) == steps);
        CHECK(Volume::canonical(reg) == expected);
        const auto normalized = Volume::replace(reg, steps);
        CHECK((normalized & 0xfc00u) == (raw & 0xfc00u));
        CHECK(Volume::canonical(normalized));
        CHECK((normalized == reg) == expected);
        CHECK(Volume::decode(normalized) == (steps > 720 ? 720 : steps));
        valid += expected;
    }
    CHECK(valid == 64u * 721u);
}

static void allStepValues() {
    unsigned previous = 0;
    for (unsigned steps = 0; steps <= UINT16_MAX; ++steps) {
        const unsigned encoded = Volume::encode(steps);
        const unsigned expected = steps > 720 ? 720 : steps;
        CHECK(encoded <= 0x3c0 && Volume::canonical(uint16_t(encoded)));
        CHECK(Volume::decode(uint16_t(encoded)) == expected);
        if (steps) CHECK(steps <= 720 ? encoded > previous : encoded == previous);
        previous = encoded;
        for (unsigned high = 0; high < 64; ++high) {
            const auto reg = uint16_t((high << 10) | ((steps * 23 + high) & 0x3ff));
            CHECK(Volume::replace(reg, steps) == ((high << 10) | encoded));
        }
    }
    CHECK(Volume::encode(0x10000u) == 0x3c0);
    CHECK(Volume::encode(UINT_MAX - 1u) == 0x3c0);
}

int main() {
    historyAndBoundaries();
    allRegisterValues();
    allStepValues();
    puts("AW88261 volume: register domain, step saturation, monotonicity and high bits PASS");
    return 0;
}
