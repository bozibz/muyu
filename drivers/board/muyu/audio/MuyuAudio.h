// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>

namespace muyuaudio {

// OS4.0.4.0 live-fdt: i2c4, indexed by sound-channel, not TDM slot.
// Verified in landscape orientation (front camera centered at top, via slottest2):
// DTS pinctrl labels for 0x35/0x36/0x37 differ from physical placement.
constexpr uint32_t kGeniBase = 0x88c000;
struct Amp {
    const char *position;
    uint8_t address, resetGpio, irqGpio;
};
constexpr Amp kAmps[] = {
    {"top-left",     0x34,  30,  47},
    {"bottom-left",  0x35, 149,  69},
    {"top-right",    0x36, 123,  31},
    {"bottom-right", 0x37, 124, 129},
};

struct Register {
    uint16_t address, value;
};
struct Profile {
    uint8_t channel, id;
    Register registers[57];
};
struct Bank {
    Profile profiles[12];
    uint8_t monitor[4][180];
    uint32_t summary[4];
};

// Generated profile integrity only. The stock SHA gate and per-chip trim
// readback remain mandatory. Serialize explicitly to exclude ABI padding.
inline bool validCalibration(const Bank &bank, unsigned ch) {
    if (ch >= 4) return false;
    const auto &p = bank.profiles[ch];
    if (p.channel != ch || p.id != 0) return false;
    uint32_t hash = 2166136261u;
    auto add = [&](uint8_t b) { hash = (hash ^ b) * 16777619u; };
    add(p.channel);
    add(p.id);
    for (auto r : p.registers) {
        add(r.address);
        add(r.address >> 8);
        add(r.value);
        add(r.value >> 8);
    }
    for (auto b : bank.monitor[ch]) add(b);
    return hash == bank.summary[ch];
}

struct Survey {
    uint16_t id[4];
    uint8_t responded, matched;
};

// Caller owns the active bus and reset state. Read register zero only.
// Stock muyu aw882xx_read_chipid logged 0x2113 at all four addresses.
using Read16 = bool (*)(void *, uint8_t, uint8_t, uint16_t &);
inline Survey survey(void *bus, Read16 read) {
    Survey result{};
    if (!read) return result;
    for (unsigned i = 0; i < 4; ++i) {
        uint16_t id = 0;
        if (!read(bus, kAmps[i].address, 0, id)) continue;
        result.id[i] = id;
        result.responded |= 1u << i;
        if (id == 0x2113) result.matched |= 1u << i;
    }
    return result;
}

// No fallback to another channel or an assumed default profile.
inline const Profile *lookup(const Bank &bank, const Survey &s, unsigned channel, unsigned id) {
    if (s.responded != 15 || s.matched != 15 || channel >= 4) return nullptr;
    for (const auto &p : bank.profiles) {
        if (p.channel == channel && p.id == id) return &p;
    }
    return nullptr;
}

}  // namespace muyuaudio
