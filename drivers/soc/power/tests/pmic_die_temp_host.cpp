// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for SM8635 PMIC die temperature read-only probe & bounds/overflow checks.
#include "PmicDieTemp.h"
#include <cassert>
#include <cstdio>

using namespace muyupower::pmicdie;

int main()
{
    // Verified FDT constants (muyu-live-fdt.dtb).
    static_assert(kSpmiCoreBase == 0x0c400000ULL);
    static_assert(kSpmiCnfgBase == 0x0c42d000ULL);
    static_assert(kSpmiObsvBase == 0x0c440000ULL);
    static_assert(kAdcSdam0Ppid == 0x090u && kAdcSdam1Ppid == 0x091u);
    static_assert(kChPmxr2230DieTemp == 0x103u && kChPm7550baDieTemp == 0x703u);
    static_assert(!kFormulaVerified);

    assert(isKnownDieTempChannel(kChPmxr2230DieTemp));
    assert(isKnownDieTempChannel(kChPm7550baDieTemp));
    assert(!isKnownDieTempChannel(0x003u));
    assert(!isKnownDieTempChannel(0x203u));

    assert(validSdamHeader(kSdamPeriphType, 0x01u));
    assert(!validSdamHeader(0x00u, 0x01u));
    assert(!validSdamHeader(0xffu, 0x00u));

    // Unknown channel, absent, and sentinel rejection.
    {
        auto s = decodeDieTempRaw(0x999u, 0x5555u, true);
        assert(!s.rawValid && !s.convertedValid && !s.verified);
        s = decodeDieTempRaw(kChPmxr2230DieTemp, 0x5555u, false);
        assert(!s.rawValid && !s.convertedValid && !s.verified);
        s = decodeDieTempRaw(kChPmxr2230DieTemp, 0x0000u, true);
        assert(!s.rawValid && !s.convertedValid && !s.verified);
        s = decodeDieTempRaw(kChPm7550baDieTemp, 0xffffu, true);
        assert(!s.rawValid && !s.convertedValid && !s.verified);
    }

    // Out-of-range low (near 0 V -> -273 C) and high (near 1.875 V -> +664 C) rejected cleanly.
    {
        auto lo = decodeDieTempRaw(kChPmxr2230DieTemp, 0x0001u, true);
        assert(lo.rawValid && !lo.convertedValid && !lo.verified);
        auto hi = decodeDieTempRaw(kChPm7550baDieTemp, 0xfffeu, true);
        assert(hi.rawValid && !hi.convertedValid && !hi.verified);
    }

    // Plausible mid-range raw code (~616 mV -> ~308 K -> ~35 C tentative, still verified=false).
    {
        const uint16_t raw = 21530u;  // 21530 / 65535 * 1.875 V ≈ 0.6160 V -> 3080 deciK -> 348 deciC (34.8 C)
        auto s = decodeDieTempRaw(kChPmxr2230DieTemp, raw, true);
        assert(s.rawPresent && s.rawValid && s.convertedValid && !s.verified);
        assert(s.tentativeDeciC >= 340 && s.tentativeDeciC <= 360);
    }

    // Exact bounds checks: just below -40.0 C and just above 150.0 C.
    {
        // -40.0 C = 233.2 K -> 466400 uV -> raw ≈ 16301; 150.0 C = 423.2 K -> 846400 uV -> raw ≈ 29584
        auto sLo = decodeDieTempRaw(kChPmxr2230DieTemp, 16000u, true);
        assert(sLo.rawValid && !sLo.convertedValid);
        auto sHi = decodeDieTempRaw(kChPm7550baDieTemp, 30000u, true);
        assert(sHi.rawValid && !sHi.convertedValid);
        auto sOk = decodeDieTempRaw(kChPm7550baDieTemp, 22000u, true);
        assert(sOk.rawValid && sOk.convertedValid && !sOk.verified);
    }

    // SDAM shadow scanner bounds checks & channel extraction.
    {
        uint8_t tiny[3] = {0x03, 0x01, 0x12};
        uint16_t raw = 0u;
        assert(!findSdamChannelRaw(nullptr, 16u, kChPmxr2230DieTemp, &raw));
        assert(!findSdamChannelRaw(tiny, sizeof tiny, kChPmxr2230DieTemp, nullptr));
        assert(!findSdamChannelRaw(tiny, sizeof tiny, kChPmxr2230DieTemp, &raw));

        uint8_t sdam[16] = {};
        sdam[2] = 0x03u; sdam[3] = 0x01u; sdam[4] = 0x1au; sdam[5] = 0x54u;  // ch 0x103 -> 0x541a
        sdam[10] = 0x03u; sdam[11] = 0x07u; sdam[12] = 0x44u; sdam[13] = 0x55u;  // ch 0x703 -> 0x5544
        assert(findSdamChannelRaw(sdam, sizeof sdam, kChPmxr2230DieTemp, &raw) && raw == 0x541au);
        assert(findSdamChannelRaw(sdam, sizeof sdam, kChPm7550baDieTemp, &raw) && raw == 0x5544u);
        assert(!findSdamChannelRaw(sdam, sizeof sdam, 0x003u, &raw));
        // Tail truncation check: channel ID at last 2 bytes must NOT read past end.
        uint8_t trunc[6] = {0x00, 0x00, 0x00, 0x00, 0x03, 0x01};
        assert(!findSdamChannelRaw(trunc, sizeof trunc, kChPmxr2230DieTemp, &raw));
    }

    std::puts("pmic_die_temp_host: ALL PASSED");
    return 0;
}
