// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure freestanding helpers for platform calendar floor clamping and synthetic IORTC publication.
// Clean-room reference: ArmDTPlatform 9089404 (getGMTTimeOfDay >= kernel build date) &
// 6efa85b (publish IORTC immediately when /arm-io/rtc is absent to avoid 30s IOKitInitializeTime wait).
// NOTE: Wiring into IODTPlatformExpert requires patching external ArmDTPlatform in tools/build-support/kernel.py.
#pragma once

#include <stdint.h>

namespace muyu_platform {

constexpr uint64_t kSecondsPerDay = 86400ULL;

// Parse kernel version string:
//   "Darwin Kernel Version 27.3.0: Fri Oct 30 02:01:13 PDT 2026; root:..."
// Returns seconds since 1970-01-01 00:00:00 UTC of that wall-clock date, or 0 if unrecognized.
inline uint64_t versionSeconds(const char *text)
{
    if (!text) return 0;
    static const char kMonths[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const char *p = text;
    while (*p && !(p[0] == ':' && p[1] == ' ')) ++p;
    if (!*p) return 0;
    p += 2;
    while (*p && *p != ' ') ++p;  // weekday
    if (*p != ' ') return 0;
    ++p;
    unsigned month = 12;
    for (unsigned i = 0; i < 12; ++i) {
        if (p[0] == kMonths[3 * i] && p[1] == kMonths[3 * i + 1] && p[2] == kMonths[3 * i + 2]) {
            month = i;
            break;
        }
    }
    if (month == 12 || p[3] != ' ') return 0;
    p += 4;
    auto number = [&p](unsigned limit) -> unsigned {
        unsigned value = 0, digits = 0;
        while (*p == ' ') ++p;
        while (*p >= '0' && *p <= '9' && digits < 4) {
            value = value * 10 + static_cast<unsigned>(*p - '0');
            ++p;
            ++digits;
        }
        return (digits && value <= limit) ? value : limit + 1;
    };
    const unsigned day = number(31);
    const unsigned hour = number(23);
    if (*p != ':') return 0;
    ++p;
    const unsigned minute = number(59);
    if (*p != ':') return 0;
    ++p;
    const unsigned second = number(60);
    while (*p == ' ') ++p;
    while (*p && *p != ' ') ++p;  // timezone name
    const unsigned year = number(9999);
    if (day < 1 || day > 31 || hour > 23 || minute > 59 || second > 60 || year < 2020 || year > 9999)
        return 0;
    // Days since 1970-01-01 of civil date (Howard Hinnant algorithm, months counted from March).
    const unsigned y = (month < 2) ? (year - 1) : year;
    const unsigned m = (month < 2) ? (month + 10) : (month - 2);
    const uint64_t era = y / 400;
    const uint64_t yoe = y - era * 400;
    const uint64_t doy = (153 * m + 2) / 5 + day - 1;
    const uint64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const uint64_t days = era * 146097 + doe - 719468;
    return days * kSecondsPerDay + hour * 3600ULL + minute * 60ULL + second;
}

// Compute GMT time-of-day clamped to >= (kernel build date - 1 day for build timezone).
inline uint64_t clampGmtTimeOfDay(bool hasRtc, uint64_t rtcSeconds, const char *versionText,
                                  uint64_t *floorOut = nullptr)
{
    uint64_t built = versionSeconds(versionText);
    if (built > kSecondsPerDay) built -= kSecondsPerDay;
    if (floorOut) *floorOut = built;
    if (hasRtc && rtcSeconds >= built) return rtcSeconds;
    return built;
}

// True when platform has no /arm-io/rtc DT node, so expert must publish "IORTC" immediately.
inline bool shouldPublishSyntheticIortc(bool hasArmIoRtcNode)
{
    return !hasArmIoRtcNode;
}

}  // namespace muyu_platform
