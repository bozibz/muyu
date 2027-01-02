// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "MuyuAudio.h"
#include "BitI2c.h"

namespace muyuaudio {

// TLMM cliffs. The caller maps GPIO44 and GPIO45 as adjacent 4 KiB pages.
struct AmpBus {
    volatile uint32_t *base;
    uint32_t ctl[6], initial[6], released[2], resetHigh[4];
    bool acquired;
    volatile uint32_t *reset[4];
    pianoaudio::BitI2c master;
    pianoaudio::I2c errors[4];

    volatile uint32_t *pin(unsigned i) { return i < 2 ? base + i * 1024 : reset[i - 2]; }

    static void store(volatile uint32_t *p, uint32_t v) {
        *p = v;
        __asm__ volatile("dsb sy" ::: "memory");
    }

    void drive(unsigned i, bool release) {
        // GPIO mux, retain pull and drive strength. Output latch stays low.
        store(pin(i), (ctl[i] & ~0x23cu) | (release ? 0u : 0x200u));
    }

    static bool read(void *ctx, uint8_t addr, uint8_t reg, uint16_t &value) {
        auto &bus = *static_cast<AmpBus *>(ctx);
        if (addr < 0x34 || addr > 0x37 || reg != 0) return false;
        uint8_t data[2] = {};
        auto &err = bus.errors[addr - 0x34];
        err = bus.master.writeRead(addr, &reg, 1, data, 2);
        if (err != pianoaudio::I2c::ok) return false;
        value = (uint16_t(data[0]) << 8) | data[1];
        return true;
    }

    bool probe(Survey &result, void (*delay)(void *, unsigned), bool pulse, bool hold = false) {
        const unsigned count = pulse ? 6 : 2;
        bool allowed = true;
        for (unsigned i = 0; i < count; ++i) {
            ctl[i] = pin(i)[0];
            initial[i] = pin(i)[1];
            // Reject island ownership, unrelated muxes and unknown driven lines.
            const unsigned mux = (ctl[i] >> 2) & 15u;
            // Only the board's GPIO149 reset was observed in eGPIO mode.
            const bool reset149 = i >= 2 && kAmps[i - 2].resetGpio == 149 && mux == 0u;
            if (((ctl[i] & 0x1800u) == 0x800u && !reset149) || mux > (i < 2 ? 1u : 0u)) {
                allowed = false;
            }
        }
        if (!allowed) return false;
        acquired = true;
        for (unsigned i = 0; i < 2; ++i) {
            drive(i, true);
            store(pin(i) + 1, 0);
        }
        if (pulse) {
            // Stock aw882xx_hw_reset: raw low for 1 ms, high for 2 ms.
            for (unsigned i = 2; i < count; ++i) {
                store(pin(i) + 1, 0);
                const unsigned egpio = (ctl[i] & 0x800u) ? 0x1000u : 0u;
                store(pin(i), ctl[i] | egpio | 0x200u);
            }
            delay(nullptr, 1000);
            for (unsigned i = 2; i < count; ++i) store(pin(i) + 1, 2);
            delay(nullptr, 2000);
            for (unsigned i = 2; i < count; ++i) resetHigh[i - 2] = pin(i)[1];
        }
        delay(nullptr, 10);
        released[0] = pin(0)[1];
        released[1] = pin(1)[1];
        const bool idle = (released[0] & released[1] & 1u) != 0;
        if (idle) {
            master.configure({this,
                              [](void *p, bool high) { static_cast<AmpBus *>(p)->drive(0, high); },
                              [](void *p, bool high) { static_cast<AmpBus *>(p)->drive(1, high); },
                              [](void *p) { return bool(static_cast<AmpBus *>(p)->pin(0)[1] & 1u); },
                              [](void *p) { return bool(static_cast<AmpBus *>(p)->pin(1)[1] & 1u); },
                              delay},
                             5, 500);
            result = survey(this, read);
        }
        if (!hold || !idle) restore(count);
        return idle;
    }

    void restore(unsigned count) {
        if (!acquired) return;
        acquired = false;
        for (unsigned i = 0; i < 2; ++i) drive(i, true);
        for (unsigned i = count; i-- > 0;) {
            if (i >= 2 && !(ctl[i] & 0x200u)) store(pin(i), ctl[i]);
            store(pin(i) + 1, initial[i] & 2u);
            store(pin(i), ctl[i]);
        }
    }
};

}  // namespace muyuaudio
