// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++20 Qualcomm AOP cmd-db ARC/BCM auxiliary table parser for SM8635 (muyu).
// Zero IOKit/kernel headers so host ASan+UBSan unit tests exercise the exact parser code.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace muyu_rpmh {

static constexpr uint32_t kCmdDbMagic = 0x0c0330dbu;
static constexpr size_t kCmdDbHeaderBytes = 144u;
static constexpr uint16_t kCmdDbSlvArc = 3u;
static constexpr uint16_t kCmdDbSlvVrm = 4u;
static constexpr uint16_t kCmdDbSlvBcm = 5u;
static constexpr unsigned kCmdDbMaxArcLevels = 16u;

struct ArcAux {
    uint32_t addr = 0;
    uint16_t levels[kCmdDbMaxArcLevels] = {};
    uint8_t count = 0;
    bool found = false;
};

struct BcmAux {
    char name[9] = {};
    uint32_t addr = 0;
    uint32_t unit = 0;
    uint16_t width = 0;
    uint8_t vcd = 0;
};

static inline uint16_t rd16(const uint8_t *p) {
    return uint16_t(uint16_t(p[0]) | (uint16_t(p[1]) << 8));
}

static inline uint32_t rd32(const uint8_t *p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
           (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

static inline void copyEntryName(const uint8_t raw[8], char out[9]) {
    unsigned len = 0;
    while (len < 8u && raw[len] != 0u) {
        out[len] = static_cast<char>(raw[len]);
        ++len;
    }
    out[len] = '\0';
}

static inline bool entryNameMatches(const uint8_t raw[8], const char *name) {
    if (!name)
        return false;
    uint8_t target[8] = {};
    size_t i = 0;
    for (; i < 8u && name[i] != '\0'; ++i)
        target[i] = static_cast<uint8_t>(name[i]);
    if (name[i] != '\0')
        return false;
    return memcmp(raw, target, 8u) == 0;
}

static inline bool parseArcResource(const uint8_t *db, size_t dbBytes, const char *name, ArcAux &out) {
    out = ArcAux{};
    if (!db || !name || dbBytes < kCmdDbHeaderBytes)
        return false;
    if (rd32(db + 4u) != kCmdDbMagic)
        return false;

    for (unsigned s = 0; s < 8u; ++s) {
        const uint8_t *r = db + 8u + 16u * s;
        const uint16_t slvId = rd16(r + 0u);
        const uint16_t hdrOff = rd16(r + 2u);
        const uint16_t dataOff = rd16(r + 4u);
        const uint16_t cnt = rd16(r + 6u);
        if (slvId != kCmdDbSlvArc || cnt == 0u)
            continue;

        const size_t entBase = kCmdDbHeaderBytes + size_t(hdrOff);
        const size_t entBytes = size_t(cnt) * 24u;
        if (entBase > dbBytes || entBytes > dbBytes - entBase)
            continue;

        for (uint16_t k = 0; k < cnt; ++k) {
            const uint8_t *e = db + entBase + size_t(k) * 24u;
            if (!entryNameMatches(e, name))
                continue;

            const uint32_t addr = rd32(e + 16u);
            const uint16_t auxLen = rd16(e + 20u);
            const uint16_t auxOff = rd16(e + 22u);
            out.addr = addr;
            out.found = (addr != 0u);

            const size_t auxPos = kCmdDbHeaderBytes + size_t(dataOff) + size_t(auxOff);
            if (auxLen >= 2u && auxPos <= dbBytes && size_t(auxLen) <= dbBytes - auxPos) {
                unsigned n = unsigned(auxLen) / 2u;
                if (n > kCmdDbMaxArcLevels)
                    n = kCmdDbMaxArcLevels;
                uint8_t actual = 0;
                for (unsigned j = 0; j < n; ++j) {
                    const uint16_t v = rd16(db + auxPos + size_t(j) * 2u);
                    if (j > 0u && v == 0u)
                        break;
                    out.levels[j] = v;
                    actual = static_cast<uint8_t>(j + 1u);
                }
                out.count = actual;
            }
            return out.found;
        }
    }
    return false;
}

static inline int findArcHlvl(const ArcAux &arc, uint16_t minVlvl, uint16_t maxAcceptableVlvl) {
    if (!arc.found || arc.count == 0u)
        return -1;
    if (minVlvl == 0u)
        return 0;
    for (unsigned j = 1u; j < unsigned(arc.count); ++j) {
        if (arc.levels[j] >= minVlvl && arc.levels[j] <= maxAcceptableVlvl)
            return static_cast<int>(j);
    }
    return -1;
}

static inline unsigned parseBcmRange(const uint8_t *db, size_t dbBytes, uint32_t minAddr,
                                     uint32_t maxAddr, BcmAux *out, unsigned maxOut) {
    if (!db || !out || maxOut == 0u || dbBytes < kCmdDbHeaderBytes)
        return 0u;
    if (rd32(db + 4u) != kCmdDbMagic)
        return 0u;

    unsigned written = 0u;
    for (unsigned s = 0; s < 8u && written < maxOut; ++s) {
        const uint8_t *r = db + 8u + 16u * s;
        const uint16_t slvId = rd16(r + 0u);
        const uint16_t hdrOff = rd16(r + 2u);
        const uint16_t dataOff = rd16(r + 4u);
        const uint16_t cnt = rd16(r + 6u);
        if (slvId != kCmdDbSlvBcm || cnt == 0u)
            continue;

        const size_t entBase = kCmdDbHeaderBytes + size_t(hdrOff);
        const size_t entBytes = size_t(cnt) * 24u;
        if (entBase > dbBytes || entBytes > dbBytes - entBase)
            continue;

        for (uint16_t k = 0; k < cnt && written < maxOut; ++k) {
            const uint8_t *e = db + entBase + size_t(k) * 24u;
            const uint32_t addr = rd32(e + 16u);
            if (addr < minAddr || addr > maxAddr)
                continue;

            const uint16_t auxLen = rd16(e + 20u);
            const uint16_t auxOff = rd16(e + 22u);
            BcmAux b{};
            copyEntryName(e, b.name);
            b.addr = addr;

            const size_t auxPos = kCmdDbHeaderBytes + size_t(dataOff) + size_t(auxOff);
            if (auxLen >= 8u && auxPos <= dbBytes && size_t(auxLen) <= dbBytes - auxPos) {
                const uint8_t *aux = db + auxPos;
                b.unit = rd32(aux + 0u);
                b.width = rd16(aux + 4u);
                b.vcd = aux[6u];
            }
            out[written++] = b;
        }
    }
    return written;
}

static constexpr uint32_t kBcmCommitBit = 0x40000000u;
static constexpr uint32_t kBcmValidBit = 0x20000000u;
static constexpr uint32_t kBcmVoteMax = 0x3fffu;
static constexpr uint32_t kBcmXShift = 14u;
static constexpr uint32_t kBcmReleaseWord = kBcmCommitBit;

static inline bool findBcmByName(const BcmAux *bcms, unsigned count, const char *name, BcmAux &out) {
    out = BcmAux{};
    if (!bcms || !name)
        return false;
    for (unsigned i = 0; i < count; ++i) {
        if (strcmp(bcms[i].name, name) == 0 && bcms[i].addr != 0u && bcms[i].unit != 0u) {
            out = bcms[i];
            return true;
        }
    }
    return false;
}

static inline uint32_t bcmDivCeilClamped(uint64_t bps, uint32_t unit) {
    if (bps == 0u || unit == 0u)
        return 0u;
    const uint64_t u = uint64_t(unit);
    const uint64_t q = bps / u;
    const uint64_t r = bps % u;
    const uint64_t v = q + (r != 0u ? 1u : 0u);
    return v > kBcmVoteMax ? kBcmVoteMax : static_cast<uint32_t>(v);
}

// Dynamically encode an RPMh BCM command word from live cmd-db BcmAux (unit in B/s).
// Zero avg+peak encodes COMMIT-only release (0x40000000 when commit=true).
// Non-zero encodes COMMIT | VALID | (min(0x3fff, ceil(avgBps / unit)) << 14) | min(0x3fff, ceil(peakBps / unit)).
static inline uint32_t encodeBcmVoteBps(const BcmAux &bcm, uint64_t avgBps, uint64_t peakBps,
                                        bool commit = true) {
    if (bcm.addr == 0u || bcm.unit == 0u)
        return 0u;
    if (avgBps == 0u && peakBps == 0u)
        return commit ? kBcmCommitBit : 0u;
    const uint32_t x = bcmDivCeilClamped(avgBps, bcm.unit);
    const uint32_t y = bcmDivCeilClamped(peakBps, bcm.unit);
    return (commit ? kBcmCommitBit : 0u) | kBcmValidBit | (x << kBcmXShift) | y;
}

static inline uint32_t encodeBcmVoteKbps(const BcmAux &bcm, uint64_t avgKbps, uint64_t peakKbps,
                                         bool commit = true) {
    const uint64_t avgBps = (avgKbps > UINT64_MAX / 1000ull) ? UINT64_MAX : (avgKbps * 1000ull);
    const uint64_t peakBps = (peakKbps > UINT64_MAX / 1000ull) ? UINT64_MAX : (peakKbps * 1000ull);
    return encodeBcmVoteBps(bcm, avgBps, peakBps, commit);
}

} // namespace muyu_rpmh
