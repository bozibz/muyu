// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>

namespace muyuaudio {

// Serialized by the ADSP GLINK worker. SM8635 live DT spf_core port 3.
// APPS -> ADSP APM GET_SPF_STATE, little endian on arm64.
struct AudioGpr {
    uint32_t token = 0, attempts = 0;
    uint64_t deadline = 0, next = 0;
    bool waiting = false, ready = false;

    void state(bool up, uint64_t now) {
        waiting = ready = false;
        attempts = 0;
        deadline = up ? now + 15000 : 0;
        next = now + 100;
    }

    static uint32_t word(const uint8_t *p) {
        return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
    }

    bool receive(const uint8_t *p, uint32_t n, uint64_t now, uint32_t &status) {
        if (!waiting || now >= deadline || n < 28 || word(p) != ((n << 8) | 0x60u) ||
            word(p + 4) != 0x203 || word(p + 8) != 1 || word(p + 12) != 3 ||
            word(p + 16) != token) {
            return false;
        }
        const auto op = word(p + 20);
        if (op == 0x02001007) {
            status = word(p + 24);
            ready = status == 1;
        } else if (op == 0x02001005 && n >= 32 && word(p + 24) == 0x01001021) {
            status = word(p + 28);
            if (!status) return true;  // ACK alone doesn't establish readiness
        } else {
            return false;
        }
        waiting = false;
        if (ready) deadline = 0;
        next = now + 200;
        return true;
    }
};

}  // namespace muyuaudio
