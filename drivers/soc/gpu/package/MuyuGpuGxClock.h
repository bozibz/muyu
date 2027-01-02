// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++20 post-ACD GX clock measurement helpers for Adreno 735 (SM8635 cliffs).
// Zero IOKit/stdio dependencies so ASan/UBSan host tests exercise the exact kernel math and guards.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace muyu_gpu_gx_clock {

// Verified A7xx/A735 GX-domain cycle counter (matches NativeGpuPerfCounters.h slot 13):
//   - RBBM_PERFCTR_CNTL (0x0500) bit 0 = 1 enables RBBM performance counters.
//   - CP_PERFCTR_CP_SEL_13 (0x08dd) = 0 selects PERF_CP_ALWAYS_COUNT (GX core clock cycles).
//   - RBBM_PERFCTR_CP_13_LO (0x031a) / _HI (0x031b) accumulate GX cycles (48-bit/64-bit).
// Do NOT confuse with CP_ALWAYS_ON_COUNTER (0x0980/0x0981) or GMU_ALWAYS_ON_COUNTER
// (0x1f888/0x1f889), which tick at fixed 19.2 MHz XO rather than post-ACD GX frequency.
static constexpr uint32_t kRegRbbmPerfctrCntl = 0x0500u;
static constexpr uint32_t kRegCpPerfctrSel13 = 0x08ddu;
static constexpr uint32_t kValCpAlwaysCount = 0u;
static constexpr uint32_t kRegRbbmPerfctrCp13Lo = 0x031au;
static constexpr uint32_t kRegRbbmPerfctrCp13Hi = 0x031bu;

static constexpr uint32_t kDefaultSampleWindowMs = 8u;
static constexpr uint32_t kMaxPlausibleGxMhz = 3000u; // 3.0 GHz upper sanity bound (exact 3 cycles/ns)
static constexpr uint64_t kMask48 = (UINT64_C(1) << 48) - 1ull;

// Matches muyuGpuTurnipCanReadGx() power-state MMIO guard without requiring IOKit headers on host.
inline bool canReadGx(bool suspended, bool cx_on, bool gx_on)
{
    return !suspended && cx_on && gx_on;
}

inline uint64_t maxPlausibleCycles(uint64_t dtNs)
{
    constexpr uint64_t kCyclesPerNs = kMaxPlausibleGxMhz / 1000u;
    if (dtNs > (UINT64_MAX - 1000ull) / kCyclesPerNs)
        return UINT64_MAX;
    return dtNs * kCyclesPerNs + 1000ull;
}

// Stable hi/lo/hi 64-bit counter read to prevent 32-bit half-word tearing across LO->HI carry.
template <class ReadReg>
inline bool readPerfCounter64(ReadReg readReg, uint32_t loReg, uint64_t *out, unsigned retries = 4u)
{
    if (!out)
        return false;
    *out = 0ull;
    for (unsigned attempt = 0u; attempt < retries; ++attempt) {
        const uint32_t hi1 = readReg(loReg + 1u);
        const uint32_t lo = readReg(loReg);
        const uint32_t hi2 = readReg(loReg + 1u);
        if (hi1 == hi2) {
            *out = (uint64_t(hi2) << 32) | uint64_t(lo);
            return true;
        }
    }
    return false;
}

// Guarded GX cycle counter read: NEVER touches GX MMIO when !canReadGx(suspended, cx_on, gx_on).
// Caller must invoke this under its GX power/restart lock; allowArmSelector should be true on t0
// and false on t1 so a mid-window reset or selector clobber invalidates the sample cleanly.
template <class ReadReg, class WriteReg>
inline bool readGxAlwaysCountGuarded(bool suspended, bool cx_on, bool gx_on,
                                     ReadReg readReg, WriteReg writeReg,
                                     bool allowArmSelector, uint64_t *cyclesOut)
{
    if (!cyclesOut)
        return false;
    *cyclesOut = 0ull;
    if (!canReadGx(suspended, cx_on, gx_on))
        return false;
    const uint32_t cntl = readReg(kRegRbbmPerfctrCntl);
    if ((cntl & 1u) == 0u) {
        if (!allowArmSelector)
            return false;
        writeReg(kRegRbbmPerfctrCntl, cntl | 1u);
        if ((readReg(kRegRbbmPerfctrCntl) & 1u) == 0u)
            return false;
    }
    if (readReg(kRegCpPerfctrSel13) != kValCpAlwaysCount) {
        if (!allowArmSelector)
            return false;
        writeReg(kRegCpPerfctrSel13, kValCpAlwaysCount);
        if (readReg(kRegCpPerfctrSel13) != kValCpAlwaysCount)
            return false;
    }
    return readPerfCounter64(readReg, kRegRbbmPerfctrCp13Lo, cyclesOut);
}

// Compute GX cycle delta across [c0, c1] over dtNs, handling 32-bit, 48-bit (A7xx RBBM width),
// and 64-bit wraps while rejecting hardware counter resets (e.g. IFPC collapse) or bus garbage.
inline bool computeGxCycleDelta(uint64_t c0, uint64_t c1, uint64_t dtNs, uint64_t *deltaOut)
{
    if (!deltaOut)
        return false;
    *deltaOut = 0ull;
    if (dtNs == 0ull)
        return false;
    if (c1 == c0)
        return true;

    const uint64_t maxCycles = maxPlausibleCycles(dtNs);
    if (c1 > c0) {
        const uint64_t delta = c1 - c0;
        if (delta > maxCycles)
            return false;
        *deltaOut = delta;
        return true;
    }

    // c1 < c0: distinguish genuine wraparound (32-bit, 48-bit, or 64-bit) from counter reset.
    if ((c0 >> 32) == 0ull && (c1 >> 32) == 0ull) {
        const uint64_t wrap32 = uint64_t(uint32_t(c1) - uint32_t(c0));
        if (wrap32 <= maxCycles) {
            *deltaOut = wrap32;
            return true;
        }
    }
    if ((c0 >> 48) == 0ull && (c1 >> 48) == 0ull) {
        const uint64_t wrap48 = (c1 - c0) & kMask48;
        if (wrap48 <= maxCycles) {
            *deltaOut = wrap48;
            return true;
        }
    }
    const uint64_t wrap64 = c1 - c0;
    if (wrap64 <= maxCycles) {
        *deltaOut = wrap64;
        return true;
    }
    return false;
}

// Pure 64-bit rounded GX MHz calculation (avoids __uint128_t division / ___udivti3 in arm64e kexts).
inline uint32_t computeGxMhz(uint64_t c0, uint64_t c1, uint64_t dtNs, bool *validOut = nullptr)
{
    if (validOut)
        *validOut = false;
    uint64_t delta = 0ull;
    if (!computeGxCycleDelta(c0, c1, dtNs, &delta))
        return 0u;
    if (delta == 0ull) {
        if (validOut)
            *validOut = true;
        return 0u;
    }
    uint64_t mhz = 0ull;
    const uint64_t halfDt = dtNs / 2ull;
    if (delta <= (UINT64_MAX - halfDt) / 1000ull) {
        mhz = (delta * 1000ull + halfDt) / dtNs;
    } else {
        const uint64_t dtUs = dtNs / 1000ull;
        if (dtUs == 0ull)
            return 0u;
        const uint64_t halfUs = dtUs / 2ull;
        mhz = (delta <= UINT64_MAX - halfUs) ? ((delta + halfUs) / dtUs) : (delta / dtUs);
    }
    if (mhz > kMaxPlausibleGxMhz)
        return 0u;
    if (validOut)
        *validOut = true;
    return uint32_t(mhz);
}

// Convert 19.2 MHz XO busy tick delta over dtNs to clamped busy % (0..100).
// 1 XO tick = 1000 / 19.2 ns = 625 / 12 ns.
inline uint32_t computeXoBusyPct(uint64_t xo0, uint64_t xo1, uint64_t dtNs)
{
    if (dtNs == 0ull || xo1 <= xo0)
        return 0u;
    const uint64_t dTicks = xo1 - xo0;
    const uint64_t busyNs = (dTicks <= UINT64_MAX / 625ull)
        ? ((dTicks * 625ull) / 12ull)
        : dtNs;
    if (busyNs >= dtNs)
        return 100u;
    const uint64_t pct = (busyNs <= UINT64_MAX / 100ull)
        ? ((busyNs * 100ull + dtNs / 2ull) / dtNs)
        : (busyNs / (dtNs / 100ull ? dtNs / 100ull : 1ull));
    return pct > 100ull ? 100u : uint32_t(pct);
}

struct GxClockSample {
    uint32_t gx_mhz = 0u;
    uint32_t vote_level = 0u;
    uint32_t vote_mhz = 0u;
    uint32_t acd_mode = 1u;
    uint32_t acd_word = 0u;
    uint32_t busy_pct = 0u;
    uint32_t gx_on = 0u;
};

struct GxClockSnapshot {
    uint64_t now_ns = 0ull;
    uint64_t cycles = 0ull;
    uint64_t xo_busy_ticks = 0ull;
    uint32_t epoch = 0u;
    uint32_t vote_level = 0u;
    uint32_t vote_mhz = 0u;
    uint32_t acd_mode = 1u;
    uint32_t acd_word = 0u;
};

struct GxClockSampleOps {
    void *cookie = nullptr;
    // Populate metadata (vote_level, vote_mhz, acd_mode, acd_word) even when GX is parked.
    void (*readMeta)(void *cookie, GxClockSample *out) = nullptr;
    // Take a guarded GX counter snapshot. Must return false without MMIO if !canReadGx().
    bool (*snapshot)(void *cookie, bool allowArmSelector, GxClockSnapshot *out) = nullptr;
    // Sleep between t0 and t1 with NO locks held.
    void (*sleepMs)(void *cookie, uint32_t ms) = nullptr;
};

inline GxClockSample sampleGxClock(const GxClockSampleOps &ops,
                                   uint32_t windowMs = kDefaultSampleWindowMs)
{
    GxClockSample out{};
    if (ops.readMeta)
        ops.readMeta(ops.cookie, &out);
    if (!ops.snapshot || !ops.sleepMs)
        return out;

    GxClockSnapshot s0{};
    if (!ops.snapshot(ops.cookie, true, &s0))
        return out;

    ops.sleepMs(ops.cookie, windowMs ? windowMs : kDefaultSampleWindowMs);

    GxClockSnapshot s1{};
    if (!ops.snapshot(ops.cookie, false, &s1)) {
        if (ops.readMeta)
            ops.readMeta(ops.cookie, &out);
        out.gx_mhz = 0u;
        out.busy_pct = 0u;
        out.gx_on = 0u;
        return out;
    }

    out.vote_level = s1.vote_level;
    out.vote_mhz = s1.vote_mhz;
    out.acd_mode = s1.acd_mode;
    out.acd_word = s1.acd_word;

    if (s1.epoch != s0.epoch || s1.now_ns <= s0.now_ns) {
        out.gx_mhz = 0u;
        out.busy_pct = 0u;
        out.gx_on = 0u;
        return out;
    }

    const uint64_t dtNs = s1.now_ns - s0.now_ns;
    bool valid = false;
    const uint32_t mhz = computeGxMhz(s0.cycles, s1.cycles, dtNs, &valid);
    out.gx_on = valid ? 1u : 0u;
    out.gx_mhz = valid ? mhz : 0u;
    out.busy_pct = valid ? computeXoBusyPct(s0.xo_busy_ticks, s1.xo_busy_ticks, dtNs) : 0u;
    return out;
}

namespace fmt {

inline void appendStr(char *buf, size_t size, size_t &pos, const char *s)
{
    if (!buf || !size || !s)
        return;
    while (*s && pos + 1u < size)
        buf[pos++] = *s++;
}

inline void appendU32(char *buf, size_t size, size_t &pos, uint32_t v)
{
    if (!buf || !size)
        return;
    char tmp[10];
    unsigned n = 0u;
    if (!v) {
        tmp[n++] = '0';
    } else {
        while (v) {
            tmp[n++] = char('0' + (v % 10u));
            v /= 10u;
        }
    }
    while (n && pos + 1u < size)
        buf[pos++] = tmp[--n];
}

inline void appendHex32(char *buf, size_t size, size_t &pos, uint32_t v)
{
    if (!buf || !size)
        return;
    static constexpr char kHex[] = "0123456789abcdef";
    char tmp[8];
    unsigned n = 0u;
    if (!v) {
        tmp[n++] = '0';
    } else {
        while (v) {
            tmp[n++] = kHex[v & 0xfu];
            v >>= 4;
        }
    }
    while (n && pos + 1u < size)
        buf[pos++] = tmp[--n];
}

inline void appendKv(char *buf, size_t size, size_t &pos, const char *key, uint32_t v, bool space)
{
    if (space)
        appendStr(buf, size, pos, " ");
    appendStr(buf, size, pos, key);
    appendStr(buf, size, pos, "=");
    appendU32(buf, size, pos, v);
}

inline void appendHexKv(char *buf, size_t size, size_t &pos, const char *key, uint32_t v, bool space)
{
    if (space)
        appendStr(buf, size, pos, " ");
    appendStr(buf, size, pos, key);
    appendStr(buf, size, pos, "=0x");
    appendHex32(buf, size, pos, v);
}

} // namespace fmt

// Format machdep.muyu_gpu_gx_mhz output (returns bytes written excluding NUL).
inline size_t formatGxClockSample(const GxClockSample &s, char *buf, size_t size)
{
    if (!buf || !size)
        return 0u;
    size_t pos = 0u;
    fmt::appendKv(buf, size, pos, "gx_mhz", s.gx_mhz, false);
    fmt::appendKv(buf, size, pos, "vote_level", s.vote_level, true);
    fmt::appendKv(buf, size, pos, "vote_mhz", s.vote_mhz, true);
    fmt::appendKv(buf, size, pos, "acd_mode", s.acd_mode, true);
    fmt::appendHexKv(buf, size, pos, "acd_word", s.acd_word, true);
    fmt::appendKv(buf, size, pos, "busy_pct", s.busy_pct, true);
    fmt::appendKv(buf, size, pos, "gx_on", s.gx_on, true);
    buf[pos] = '\0';
    return pos;
}

} // namespace muyu_gpu_gx_clock
