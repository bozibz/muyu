// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include "../ClockFloor.h"
#include "../SmcStandIn.h"

int main()
{
    using namespace muyu_platform;
    using namespace muyu_smc;

    // 1. versionSeconds parsing (standard macOS 27.3 Darwin version string + single-digit day + leap day).
    const char *v1 = "Darwin Kernel Version 27.3.0: Fri Oct 30 02:01:13 PDT 2026; root:xnu-12377.121.6~1/DEVELOPMENT_ARM64_BCM2837";
    const uint64_t t1 = versionSeconds(v1);
    assert(t1 == 1793325673ULL);

    const char *vSingleDay = "Darwin Kernel Version 27.3.0: Sat Oct  3 00:00:00 UTC 2026; root:xnu";
    const uint64_t tSingle = versionSeconds(vSingleDay);
    assert(tSingle == 1790985600ULL);

    const char *vLeap = "Darwin Kernel Version 27.3.0: Thu Feb 29 12:30:45 UTC 2024; root:xnu";
    const uint64_t tLeap = versionSeconds(vLeap);
    assert(tLeap == 1709209845ULL);

    assert(versionSeconds(nullptr) == 0ULL);
    assert(versionSeconds("") == 0ULL);
    assert(versionSeconds("not a darwin version") == 0ULL);
    assert(versionSeconds("Darwin Kernel Version 1.0: Mon Xxx 01 00:00:00 UTC 2026") == 0ULL);
    assert(versionSeconds("Darwin Kernel Version 1.0: Mon Jan 01 00:00:00 UTC 1970") == 0ULL);

    // 2. clampGmtTimeOfDay floors calendar >= build date - 1 day.
    uint64_t floorVal = 0;
    const uint64_t clampedMissing = clampGmtTimeOfDay(false, 0, v1, &floorVal);
    assert(floorVal == t1 - kSecondsPerDay);
    assert(clampedMissing == t1 - kSecondsPerDay);

    const uint64_t clampedStale = clampGmtTimeOfDay(true, 1000ULL, v1, &floorVal);
    assert(clampedStale == t1 - kSecondsPerDay);

    const uint64_t future = t1 + 123456ULL;
    assert(clampGmtTimeOfDay(true, future, v1, &floorVal) == future);

    // 3. Synthetic IORTC publication when /arm-io/rtc node is absent.
    assert(shouldPublishSyntheticIortc(false));
    assert(!shouldPublishSyntheticIortc(true));

    // 4. AppleSMC MSHP=1 key protocol codec.
    uint8_t req[kSmcMinBytes]{};
    uint8_t resp[kSmcMinBytes]{};
    putLe32(req + kSmcKeyAt, kSmcKeyMshp);
    req[kSmcCommandAt] = kSmcCmdKeyInfo;
    assert(handleSmcKeyCall(req, sizeof(req), resp, sizeof(resp)));
    assert(resp[kSmcResultAt] == kSmcSuccess);
    assert(getLe32(resp + kSmcDataTypeAt) == kSmcTypeUi8);
    assert(resp[kSmcDataAttrAt] == kSmcAttrRead);
    assert(getLe32(resp + kSmcDataSizeAt) == 1u);
    assert(resp[kSmcBytesAt] == 0u);

    req[kSmcCommandAt] = kSmcCmdRead;
    assert(handleSmcKeyCall(req, sizeof(req), resp, sizeof(resp)));
    assert(resp[kSmcResultAt] == kSmcSuccess);
    assert(resp[kSmcBytesAt] == 1u);

    // Unknown key returns kSmcKeyNotFound (0x84).
    putLe32(req + kSmcKeyAt, 0x54433050u);  // 'TC0P'
    assert(handleSmcKeyCall(req, sizeof(req), resp, sizeof(resp)));
    assert(resp[kSmcResultAt] == kSmcKeyNotFound);
    assert(getLe32(resp + kSmcDataSizeAt) == 0u);
    assert(getLe32(resp + kSmcDataTypeAt) == 0u);

    // Malformed sizes rejected cleanly.
    assert(!handleSmcKeyCall(req, kSmcMinBytes - 1, resp, sizeof(resp)));
    assert(!handleSmcKeyCall(req, sizeof(req), resp, kSmcMaxBytes + 1));

    // Disabled when ADT /product has usb-c-smc-pwr.
    assert(shouldSkipSmcStandIn(true));
    assert(!shouldSkipSmcStandIn(false));

    std::printf("platform_helpers_host: all passed\n");
    return 0;
}
