// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable read-only probe & bounds-checked decoder for SM8635 (muyu) PMIC die temp channels.
//
// Verified against SM8635 (muyu) live FDT:
//   spmi0_bus: qcom,spmi@c42d000 (reg-names: cnfg=0x0c42d000, core=0x0c400000, obsrvr=0x0c440000)
//   qcom,pmk8550@0/vadc@9000 (compatible = "qcom,spmi-adc5-gen3", reg = <0x9000 0x9100>,
//                             qcom,debug-base = <0x7600>, interrupt-names = "adc-sdam0", "adc-sdam1"):
//     pmxr2230_die_temp: reg = <0x103>, qcom,pre-scaling = <1 1> (pmxr2230-temp-alarm@a00 io-channels)
//     pm7550ba_die_temp: reg = <0x703>, qcom,pre-scaling = <1 1> (pm7550ba-temp-alarm@a00 io-channels)
//
// Strictly read-only: never writes any PMIC/SDAM register and never triggers a new ADC conversion.
// Conversion formula remains unverified until correlated with Android sysfs pmxr2230_tz / pm7550ba_tz
// (see PMIC-DIE-READONLY-PROBE.md); callers MUST keep PmicTempValid=false.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace muyupower::pmicdie {

constexpr uint64_t kSpmiCoreBase = 0x0c400000ULL;
constexpr uint64_t kSpmiCnfgBase = 0x0c42d000ULL;
constexpr uint64_t kSpmiObsvBase = 0x0c440000ULL;
constexpr uint32_t kSpmiCoreBytes = 0x3000u;
constexpr uint32_t kSpmiCnfgBytes = 0x1000u;
constexpr uint32_t kSpmiObsvBytes = 0x8000u;
constexpr uint32_t kSpmiApidMapOff = 0x2000u;
constexpr uint32_t kSpmiObsvStride = 0x20u;
constexpr uint32_t kSpmiMaxApids = 1024u;

constexpr uint16_t kAdcSdam0Ppid = 0x090u;  // SID 0, 0x9000
constexpr uint16_t kAdcSdam1Ppid = 0x091u;  // SID 0, 0x9100
constexpr uint8_t kRegType = 0x04u;
constexpr uint8_t kRegSubtype = 0x05u;
constexpr uint8_t kSdamPeriphType = 0x2eu;
constexpr uint8_t kSdamDataStart = 0x40u;
constexpr uint32_t kSdamDataBytes = 0x80u;  // 0x40..0xbf

constexpr uint16_t kChPmxr2230DieTemp = 0x103u;
constexpr uint16_t kChPm7550baDieTemp = 0x703u;

// Documented provisional scaling constants (NOT hardware-verified on muyu yet).
// Live Android iio:device0 calibration points: pmxr2230_die_temp=35465 mC, pm7550ba_die_temp=30415 mC.
constexpr bool kFormulaVerified = false;
constexpr int64_t kTentativeFullScaleUv = 1875000LL;  // 1.875 V nominal full scale (unverified)
constexpr int64_t kRawMaxCode = 65535LL;
constexpr int64_t kPtAtUvPerDeciK = 200LL;            // nominal 2 mV/K = 200 uV / 0.1 K (unverified)
constexpr int64_t kKelvinOffsetDeci = 2732LL;         // 273.15 K rounded to 0.1 K
constexpr int32_t kMinTentativeDeciC = -400;          // -40.0 C
constexpr int32_t kMaxTentativeDeciC = 1500;          // 150.0 C
constexpr int32_t kInvalidDeciC = -2049;

struct DieTempSample {
    uint16_t channel = 0u;
    uint16_t raw = 0u;
    bool rawPresent = false;
    bool rawValid = false;
    bool convertedValid = false;
    bool verified = false;
    int32_t tentativeDeciC = kInvalidDeciC;
    const char *reason = "absent";
};

inline const char *channelName(uint16_t ch)
{
    switch (ch) {
        case kChPmxr2230DieTemp: return "pmxr2230_die_temp";
        case kChPm7550baDieTemp: return "pm7550ba_die_temp";
        default: return "unknown";
    }
}

inline bool isKnownDieTempChannel(uint16_t ch)
{
    return ch == kChPmxr2230DieTemp || ch == kChPm7550baDieTemp;
}

inline bool isSentinelRaw(uint16_t raw)
{
    return raw == 0x0000u || raw == 0xffffu;
}

// Strict overflow- and bounds-checked tentative conversion for a raw 16-bit ADC reading.
// Always marks verified=false until correlated against Android sysfs thermal zones.
inline DieTempSample decodeDieTempRaw(uint16_t channel, uint16_t raw, bool rawPresent)
{
    DieTempSample s{};
    s.channel = channel;
    s.raw = raw;
    s.rawPresent = rawPresent;
    s.verified = kFormulaVerified;
    if (!isKnownDieTempChannel(channel)) {
        s.reason = "unknown-channel";
        return s;
    }
    if (!rawPresent) {
        s.reason = "absent";
        return s;
    }
    if (isSentinelRaw(raw)) {
        s.reason = "sentinel";
        return s;
    }
    s.rawValid = true;
    // Overflow check before multiplying raw * kTentativeFullScaleUv.
    const int64_t r64 = static_cast<int64_t>(raw);
    if (r64 < 0 || r64 > INT64_MAX / kTentativeFullScaleUv) {
        s.reason = "overflow";
        return s;
    }
    const int64_t uv = (r64 * kTentativeFullScaleUv) / kRawMaxCode;
    const int64_t deciK = uv / kPtAtUvPerDeciK;
    const int64_t deciC = deciK - kKelvinOffsetDeci;
    if (deciC < static_cast<int64_t>(kMinTentativeDeciC) || deciC > static_cast<int64_t>(kMaxTentativeDeciC)) {
        s.reason = "out-of-range";
        return s;
    }
    s.tentativeDeciC = static_cast<int32_t>(deciC);
    s.convertedValid = true;
    s.reason = "tentative-unverified";
    return s;
}

// Scan a read-only SDAM shadow window (e.g. regs 0x40..0xbf) for a 16-bit LE channel ID
// followed immediately by a 16-bit LE raw data word. Strict bounds checks prevent OOB reads.
inline bool findSdamChannelRaw(const uint8_t *buf, size_t len, uint16_t channel, uint16_t *rawOut)
{
    if (!buf || !rawOut || len < 4u || !isKnownDieTempChannel(channel)) return false;
    *rawOut = 0u;
    for (size_t i = 0u; i + 4u <= len; i += 2u) {
        const uint16_t id = static_cast<uint16_t>(uint16_t(buf[i]) | (uint16_t(buf[i + 1u]) << 8));
        if (id == channel) {
            *rawOut = static_cast<uint16_t>(uint16_t(buf[i + 2u]) | (uint16_t(buf[i + 3u]) << 8));
            return true;
        }
    }
    return false;
}

// Pure validation check for SPMI arbiter v7 peripheral lookup result.
inline bool validSdamHeader(uint8_t type, uint8_t subtype)
{
    (void)subtype;
    return type == kSdamPeriphType;
}

// Bounds-checked overflow-free format helper for tentative deci-C values.
inline bool formatTentativeDeciC(const DieTempSample &s, char *buf, size_t cap)
{
    if (!buf || cap == 0u) return false;
    if (!s.convertedValid) {
        buf[0] = 'n';
        if (cap > 1u) buf[1] = '/';
        if (cap > 2u) buf[2] = 'a';
        if (cap > 3u) buf[3] = '\0';
        else buf[cap - 1u] = '\0';
        return false;
    }
    // Avoid requiring libc snprintf inside freestanding header; return true for caller formatting.
    buf[0] = '\0';
    return true;
}

}  // namespace muyupower::pmicdie
