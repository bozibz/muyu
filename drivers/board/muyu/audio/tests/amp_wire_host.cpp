// SPDX-License-Identifier: BSD-3-Clause
// Exercise the production PlaybackAmpSet against four in-memory I2C endpoints.
// Presence of a privately generated MuyuAudioBank.h adds preset/recovery cases.
#include "PlaybackAmps.h"
#include <stdio.h>
#include <stdlib.h>

namespace {
using namespace muyuaudio;
using pianoaudio::I2c;

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        exit(1); \
    } \
} while (0)

enum class Fault {
    None, Preflight, RejectWrite, LostAck, RejectReadback, WrongLow, WrongHigh,
    IvStillEnabled, BadTrim,
};

struct FakeMaster {
    uint16_t regs[4][256]{};
    unsigned reads[4][256]{}, writes[4][256]{};
    unsigned failChannel = 4, rejectMute = 4, recoveries = 0;
    Fault fault = Fault::None;
    bool preflight = false;
    unsigned preflightMask = 0;

    static unsigned channel(uint8_t addr) {
        CHECK(addr >= 0x34 && addr <= 0x37);
        return addr - 0x34;
    }

    I2c writeRead(uint8_t addr, const uint8_t *src, unsigned len, uint8_t *dst, unsigned n) {
        const unsigned i = channel(addr);
        CHECK(src && dst && len == 1 && n == 2);
        const uint8_t reg = src[0];
        ++reads[i][reg];
        if (reg == 5) preflightMask |= 1u << i;
        uint16_t value = regs[i][reg];
        if (i == failChannel) {
            if (reg == 5) {
                if (fault == Fault::Preflight && !writes[i][5]) return I2c::nackAddress;
                if (writes[i][5]) {
                    if (fault == Fault::RejectReadback) return I2c::stretchTimeout;
                    if (fault == Fault::WrongLow) value ^= 1;
                    if (fault == Fault::WrongHigh) value ^= 0x8000;
                }
            }
            if (reg == 8 && fault == Fault::IvStillEnabled) value |= 0x40;
            if (reg == 0x50 && fault == Fault::BadTrim) value ^= 1;
        }
        dst[0] = uint8_t(value >> 8);
        dst[1] = uint8_t(value);
        return I2c::ok;
    }

    I2c write(uint8_t addr, const uint8_t *src, unsigned n) {
        const unsigned i = channel(addr);
        CHECK(src && n == 3);
        const uint8_t reg = src[0];
        const uint16_t value = (uint16_t(src[1]) << 8) | src[2];
        ++writes[i][reg];
        if (preflight && reg == 5) CHECK(preflightMask == 15);
        if (reg == 4 && i == rejectMute) return I2c::nackData;
        if (reg == 5 && i == failChannel && fault == Fault::RejectWrite) return I2c::nackData;
        if (reg == 0) {
            CHECK(value == 0x55aa);
            regs[i][1] = 0x11;
        }
        regs[i][reg] = value;
        if (reg == 5 && i == failChannel && fault == Fault::LostAck) return I2c::nackData;
        return I2c::ok;
    }

    bool recover() { ++recoveries; return true; }
};

struct FakeBus {
    FakeMaster master{};
    bool acquired = true;
    unsigned pins[6][2]{};
    unsigned restores = 0;
    unsigned *pin(unsigned i) {
        CHECK(i < 6);
        return pins[i];
    }
    void store(unsigned *p, unsigned value) { *p = value; }
    void restore(unsigned count) {
        CHECK(count == 6);
        acquired = false;
        ++restores;
    }
};

using Amps = PlaybackAmpSet<FakeBus>;
constexpr uint16_t high[] = {0x0400, 0x4800, 0x9000, 0xfc00};
void delay(void *, unsigned) {}

void init(Amps &amps, bool configured = true) {
    amps.ids.matched = amps.ids.responded = 15;
    amps.configured = amps.audible = configured;
    auto &m = amps.bus.master;
    m.preflight = configured;
    for (unsigned i = 0; i < 4; ++i) {
        amps.ids.id[i] = 0x2113;
        m.regs[i][1] = 0x11;
        m.regs[i][4] = 0x3240;
        m.regs[i][5] = high[i] | 0x18;
        m.regs[i][0x22] = 25;
        // Deliberately distinct signed trims in the two duplicated fields.
        m.regs[i][0x78] = 0x3ff;
        m.regs[i][0x7c] = uint16_t(0x3ff - i);
        m.regs[i][0x79] = uint16_t(i + 1);
        m.regs[i][0x7d] = 0x3ff;
    }
}

uint16_t expectedCode(unsigned requested) {
    const unsigned steps = requested < 24 ? 24 : (requested > 384 ? 384 : requested);
    return uint16_t((steps / 48) * 64 + steps % 48);
}

void levels() {
    Amps amps{};
    init(amps);
    auto &m = amps.bus.master;
    auto checkLevel = [&](unsigned steps) {
        const auto code = expectedCode(steps);
        bool uncertain = true;
        m.preflightMask = 0;
        CHECK(amps.setAtten(uint16_t(steps), &uncertain));
        CHECK(!uncertain && !amps.volumeUncertain && amps.audible && m.preflightMask == 15);
        for (unsigned i = 0; i < 4; ++i) {
            CHECK(m.regs[i][5] == (high[i] | code));
            CHECK(!m.writes[i][4] && !m.writes[i][8] && !m.writes[i][0x50]);
        }
    };
    for (unsigned steps = 0; steps <= 385; ++steps) checkLevel(steps);
    checkLevel(0x3ff);
    checkLevel(UINT16_MAX);
    checkLevel(64);
    m.regs[2][5] = high[2] | 0x3f;
    const unsigned before = m.writes[0][5], changed = m.writes[2][5];
    checkLevel(64);
    CHECK(m.writes[0][5] == before && m.writes[2][5] == changed + 1);
}

void preflightFailures() {
    for (unsigned bad = 0; bad < 4; ++bad) {
        Amps amps{};
        init(amps);
        auto &m = amps.bus.master;
        m.fault = Fault::Preflight;
        m.failChannel = bad;
        bool uncertain = true;
        CHECK(!amps.setAtten(48, &uncertain));
        CHECK(!uncertain && !amps.volumeUncertain && amps.audible);
        CHECK(amps.failedChannel == bad && amps.failedRegister == 5);
        for (unsigned i = 0; i < 4; ++i) {
            CHECK(!m.writes[i][5] && !m.writes[i][4]);
            CHECK(m.regs[i][5] == (high[i] | 0x18));
        }
        m.fault = Fault::None;
        CHECK(amps.setAtten(48, &uncertain) && !uncertain);
        for (unsigned i = 0; i < 4; ++i) CHECK(m.regs[i][5] == (high[i] | 0x40));
    }
}

void uncertainWrites() {
    constexpr Fault failures[] = {Fault::RejectWrite, Fault::LostAck, Fault::RejectReadback,
                                  Fault::WrongLow, Fault::WrongHigh};
    for (auto failure : failures) for (unsigned bad = 0; bad < 4; ++bad) {
        // Include a second failure on every possible mute attempt. A failed
        // channel must not prevent a best-effort mute on any other endpoint.
        for (unsigned mute = 0; mute <= 4; ++mute) {
            Amps amps{};
            init(amps);
            auto &m = amps.bus.master;
            m.fault = failure;
            m.failChannel = bad;
            m.rejectMute = mute;
            bool uncertain = false;
            CHECK(!amps.setAtten(96, &uncertain));
            CHECK(uncertain && amps.volumeUncertain && !amps.audible);
            CHECK(amps.failedChannel == bad && amps.failedRegister == 5);
            for (unsigned i = 0; i < 4; ++i) {
                CHECK(m.writes[i][5] == unsigned(i <= bad));
                CHECK(m.writes[i][4] == 1);
                if (i != mute) CHECK((m.regs[i][4] & 0x4100) == 0x4100);
            }
            m.rejectMute = m.failChannel = 4;
            m.fault = Fault::None;
            CHECK(!amps.setAtten(24, &uncertain) && uncertain);
            CHECK(amps.checkHealth() == Amps::HealthResult::HardFault);
            CHECK(!amps.unmute() && !amps.audible);
            bool hard = false;
            CHECK(!amps.recover(delay, 24, 0, &hard) && hard);
            CHECK(amps.muteOnly());
            CHECK(!amps.powerMuted(delay));
            for (unsigned i = 0; i < 4; ++i) {
                CHECK(amps.safeControl(i, 0) == 0x4103);
                CHECK(amps.isolateIv(i));
                CHECK(m.writes[i][5] == unsigned(i <= bad));
                CHECK((m.regs[i][4] & 0x4103) == 0x4103);
            }
            amps.shutdown();
            CHECK(!amps.configured && !amps.audible && !amps.bus.acquired);
            CHECK(amps.bus.restores == 1);
            CHECK(!amps.setAtten(24, &uncertain));
        }
    }
}

void ordinaryMuteFailures() {
    for (unsigned bad = 0; bad < 4; ++bad) {
        Amps amps{};
        init(amps);
        auto &m = amps.bus.master;
        m.rejectMute = bad;
        CHECK(!amps.muteOnly());
        for (unsigned i = 0; i < 4; ++i) {
            CHECK(m.writes[i][4] == 1);
            if (i != bad) CHECK((m.regs[i][4] & 0x4100) == 0x4100);
        }
    }
}

#if __has_include(<MuyuAudioBank.h>)
void verifyPreset(const Amps &amps, unsigned steps, unsigned passes) {
    const auto &m = amps.bus.master;
    constexpr unsigned slotByChannel[] = {2, 0, 1, 3};
    CHECK(amps.configured && !amps.volumeUncertain);
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(m.writes[i][0] == passes && m.writes[i][0x50] == passes);
        CHECK(m.regs[i][0x50] == 8192u * (999u - i) / (1001u + i));
        CHECK((m.regs[i][5] & 0x3ffu) == expectedCode(steps));
        CHECK((m.regs[i][8] & 0x40u) == 0);
        CHECK(((m.regs[i][7] >> 8) & 3u) == slotByChannel[i]);
    }
}

void privatePreset() {
    Amps amps{};
    init(amps, false);
    auto &m = amps.bus.master;
    CHECK(amps.preset(delay, 96));
    verifyPreset(amps, 96, 1);
    CHECK(amps.powerMuted(delay) && amps.unmute());
    m.regs[2][1] = 0;  // transient status prompts a new preset
    bool hard = true;
    CHECK(amps.recover(delay, 384, 0, &hard) && !hard && amps.audible);
    verifyPreset(amps, 384, 2);
    m.failChannel = 2;
    m.fault = Fault::LostAck;
    CHECK(!amps.setAtten(63) && amps.volumeUncertain);
    amps.shutdown();
    amps.bus.acquired = true;
    m.fault = Fault::None;
    CHECK(amps.preset(delay, 63));
    verifyPreset(amps, 63, 3);
    CHECK(amps.powerMuted(delay) && amps.unmute());

    constexpr Fault failures[] = {Fault::IvStillEnabled, Fault::BadTrim,
                                  Fault::WrongLow, Fault::RejectReadback};
    for (auto fault : failures) for (unsigned bad = 0; bad < 4; ++bad) {
        Amps broken{};
        init(broken, false);
        broken.bus.master.fault = fault;
        broken.bus.master.failChannel = bad;
        CHECK(!broken.preset(delay, 48) && !broken.configured && !broken.audible);
        CHECK(!broken.unmute());
        const unsigned expected = fault == Fault::IvStillEnabled ? 8 :
                                  fault == Fault::BadTrim ? 0x50 : 5;
        CHECK(broken.failedChannel == bad && broken.failedRegister == expected);
        if (fault == Fault::IvStillEnabled) {
            CHECK((broken.ivFaults & (1u << bad)) != 0);
        }
    }
}
#endif
}  // namespace

int main() {
    levels();
    preflightFailures();
    uncertainWrites();
    ordinaryMuteFailures();
#if __has_include(<MuyuAudioBank.h>)
    privatePreset();
    puts("AW88261 fake bus: four-channel updates, failure isolation, preset and recovery PASS");
#else
    puts("AW88261 fake bus: four-channel updates and failure isolation PASS");
#endif
    return 0;
}
