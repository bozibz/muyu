// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// MuyuCameraConfig.h - Clean-room CoreMediaIO camera discovery metadata and
// 50/60 Hz anti-banding preference/locale helper for Xiaomi Pad 7 Pro (muyu).
#pragma once

#include <stdint.h>
#include <stddef.h>
#include "MuyuCameraABI.h"

#ifdef __cplusplus
extern "C" {
#endif

// Preserve the board identity independently of the built-in transport type.
#define kMuyuTransportBuiltIn    0x626c746eu /* 'bltn' / kIOAudioDeviceTransportTypeBuiltIn */
#define kMuyuCameraProviderName  "Muyu Camera"
#define kMuyuCameraManufacturer  "Xiaomi Pad 7 Pro"
#define kMuyuCameraDeviceModel   "Xiaomi Pad 7 Pro"
#define kMuyuCameraExtensionId   "org.muyu.camera.extension"

typedef struct {
    const char *name;
    const char *deviceUUID;
    const char *streamUUID;
    uint32_t    sensor;
    uint32_t    transportType;
    int         canBeDefaultInput;
} MuyuCameraDeviceMeta;

enum { kMuyuCameraDeviceCount = 2 };

// Advertise the built-in transport for both sensors.
// Front Camera is default-eligible; Back Camera is selectable in every app.
static const MuyuCameraDeviceMeta kMuyuCameraDevices[kMuyuCameraDeviceCount] = {
    {
        "Front Camera",
        "4D555955-5C82-40C5-9001-000000000001",
        "4D555955-5C82-40C5-9002-000000000001",
        kMuyuCameraFront,
        kMuyuTransportBuiltIn,
        1,
    },
    {
        "Back Camera",
        "4D555955-5C82-40C5-9001-000000000002",
        "4D555955-5C82-40C5-9002-000000000002",
        kMuyuCameraRear,
        kMuyuTransportBuiltIn,
        0,
    },
};

static inline char muyuAsciiUpper(char c)
{
    return (c >= 'a' && c <= 'z') ? (char)(c - ('a' - 'A')) : c;
}

// Resolve 50/60 Hz anti-banding frequency from an optional explicit preference
// (0, 50, or 60) and a 2-letter ISO-3166 country code.
// Regions on 60 Hz AC mains return 60; all other/unknown regions default to 50 Hz.
static inline uint32_t muyuAntiBandingFromPref(int64_t prefVal, int hasPref, const char *countryCode)
{
    if (hasPref && (prefVal == 0 || prefVal == 50 || prefVal == 60)) {
        return (uint32_t)prefVal;
    }
    if (countryCode && countryCode[0] != '\0' && countryCode[1] != '\0' && countryCode[2] == '\0') {
        const char c0 = muyuAsciiUpper(countryCode[0]);
        const char c1 = muyuAsciiUpper(countryCode[1]);
        static const char kCountries60Hz[][3] = {
            "US", "CA", "MX", "TW", "KR", "PH", "BR", "CO", "PE", "VE", "SA",
            "PA", "CR", "DO", "EC", "GT", "HN", "NI", "PR", "SV", "TT", "JM",
            "BS", "BB", "BM", "BZ", "GY", "SR", "GU", "VI", "AS", "MP", "FM",
            "MH", "PW",
        };
        const size_t n = sizeof(kCountries60Hz) / sizeof(kCountries60Hz[0]);
        for (size_t i = 0; i < n; ++i) {
            if (kCountries60Hz[i][0] == c0 && kCountries60Hz[i][1] == c1) {
                return 60u;
            }
        }
    }
    return 50u;
}

#ifdef __cplusplus
}
#endif
