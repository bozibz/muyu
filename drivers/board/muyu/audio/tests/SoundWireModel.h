// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <vector>

namespace muyupcm {
struct HostMmioBus {
    uint32_t (*rd)(void *ctx, unsigned off) = nullptr;
    void (*wr)(void *ctx, unsigned off, uint32_t val) = nullptr;
    void *ctx = nullptr;
};
struct Mmio {
    HostMmioBus *bus = nullptr;
    uintptr_t base = 0;
    bool open(uint64_t, unsigned) { return false; }  // Only explicitly supplied regions are available.
    void close() {}
    uint32_t read(unsigned off) const { return bus ? bus->rd(bus->ctx, off) : 0u; }
    void write(unsigned off, uint32_t val) const {
        if (bus) bus->wr(bus->ctx, off, val);
    }
};
inline uint64_t gHostNowMs = 1000u;
inline uint64_t nowMs() { return gHostNowMs; }
} // namespace muyupcm

inline void IOSleep(unsigned ms) { muyupcm::gHostNowMs += ms; }
inline void IODelay(unsigned us) {
    if (us >= 1000u) muyupcm::gHostNowMs += us / 1000u;
}

struct MockSdwState {
    uint32_t activeBank = 0, latchFault = 0, ignoreWriteReg = ~0u;
    uint32_t ctrl = 0;
    uint32_t linkStatus = 0;
    uint32_t irqStatus = 0;
    uint32_t mcpCfg = 0;
    uint64_t devId1 = 0;
    uint32_t masterDp[2][4] = {};
    uint8_t slaveRegs[0x4000] = {};
    std::vector<uint32_t> readFifo;

    static uint32_t rd(void *ctx, unsigned off) {
        auto *s = static_cast<MockSdwState *>(ctx);
        if (off == 0x0000u) return 0x02000000u;
        if (off == 0x0100u) return 16u << 10;
        if (off == 0x1048u) return s->mcpCfg;
        if (off == 0x104cu) return s->activeBank;
        if (off == 0x1090u) return 1u << 2; // slave 1 attached
        if (off == 0x0538u) return __builtin_bswap32(uint32_t(s->devId1 >> 16));
        if (off == 0x053cu) return uint32_t(__builtin_bswap16(uint16_t(s->devId1 & 0xffffu)));
        if (off == 0x5000u) return s->irqStatus;
        if (off == 0x5050u) return uint32_t(s->readFifo.size()) << 16;
        if (off == 0x5040u) {
            if (s->readFifo.empty()) return 0u;
            const uint32_t v = s->readFifo.front();
            s->readFifo.erase(s->readFifo.begin());
            return v;
        }
        if (off == 0x5064u) return s->linkStatus;
        if (off >= 0x1124u && off < 0x1500u) {
            const unsigned rel = off - 0x1124u;
            const unsigned port = rel / 0x100u;
            const unsigned inPort = rel % 0x100u;
            const unsigned bank = inPort / 0x40u;
            const unsigned reg = (inPort % 0x40u) / 4u;
            if (port == 1u && bank < 2u && reg < 4u) return s->masterDp[bank][reg];
        }
        return 0u;
    }

    static void wr(void *ctx, unsigned off, uint32_t val) {
        auto *s = static_cast<MockSdwState *>(ctx);
        if (off == 0x0004u) {
            s->ctrl = val;
            if (val == 3u) s->linkStatus = 1u;
            return;
        }
        if (off == 0x1048u) {
            s->mcpCfg = val;
            return;
        }
        if (off == 0x5008u) {
            s->irqStatus &= ~val;
            return;
        }
        if (off == 0x5020u) {
            const unsigned data = (val >> 24) & 0xffu;
            const unsigned target = (val >> 20) & 0xfu;
            const unsigned reg = val & 0xffffu;
            if (target == 15u && (reg == 0x60u || reg == 0x70u)) {
                s->activeBank = (reg == 0x70u) ? 1u : 0u;
                if (s->latchFault && (s->masterDp[s->activeBank][0] >> 24)) {
                    const unsigned reg = s->latchFault;
                    s->latchFault = 0;
                    if (reg == 0xffffu) return;
                    if (reg >= 0x1224u) s->masterDp[s->activeBank][(reg - 0x1224u) / 4u] ^= 1u;
                    else s->slaveRegs[reg + 16u * s->activeBank] ^= 1u;
                }
                s->irqStatus |= 1u << 10;
            } else if (reg < sizeof(s->slaveRegs) && reg != s->ignoreWriteReg) {
                s->slaveRegs[reg] = uint8_t(data);
            }
            return;
        }
        if (off == 0x5024u) {
            const unsigned id = (val >> 16) & 0xfu;
            const unsigned reg = val & 0xffffu;
            const uint8_t d = (reg < sizeof(s->slaveRegs)) ? s->slaveRegs[reg] : 0u;
            s->readFifo.push_back((id << 8) | d);
            return;
        }
        if (off >= 0x1124u && off < 0x1500u) {
            const unsigned rel = off - 0x1124u;
            const unsigned port = rel / 0x100u;
            const unsigned inPort = rel % 0x100u;
            const unsigned bank = inPort / 0x40u;
            const unsigned reg = (inPort % 0x40u) / 4u;
            if (port == 1u && bank < 2u && reg < 4u) s->masterDp[bank][reg] = val;
        }
    }
};
