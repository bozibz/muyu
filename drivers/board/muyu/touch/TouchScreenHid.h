// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standard HID 1.11 multi-touch Touch Screen (Digitizer page 0x0D / Touch Screen 0x04) for macOS 27.3
// on Xiaomi Pad 7 Pro (muyu): physical panel 239.0 x 163.0 mm (2390 x 1630 tenths of mm).
// Adapted from onepluspad-2pro-macos (drivers/board/erhai/touch/TouchScreenHid.h).
#ifndef MUYU_TOUCH_SCREEN_HID_H
#define MUYU_TOUCH_SCREEN_HID_H

#include <stdint.h>

namespace muyutouch {

// Vendor 0x1af4 / Product 0x5453 ('TS') matches MuyuTouch.json's IOHIDEventDriver personality.
// Never use Apple's vendor ID or "Apple" manufacturer string, or AppleMultitouchHIDService would claim it.
constexpr uint32_t kScreenVendorId = 0x1af4;
constexpr uint32_t kScreenProductId = 0x5453;
constexpr uint32_t kScreenLocationId = 0x4d545300;   // 'MTS\0'
constexpr unsigned kScreenSlots = 8;
constexpr unsigned kScreenSlotBytes = 6;
constexpr unsigned kScreenReportBytes = 1 + kScreenSlots * kScreenSlotBytes;   // 49
constexpr uint8_t kScreenReportId = 1;
constexpr int32_t kScreenMax = 32767;
constexpr int32_t kScreenPhysW = 2390;   // 239.0 mm (matches NativeGopDisplay 239x163 mm)
constexpr int32_t kScreenPhysH = 1630;   // 163.0 mm

constexpr uint8_t kPageGenericDesktop = 0x01;
constexpr uint8_t kPageDigitizer = 0x0d;
constexpr uint8_t kUsageX = 0x30;
constexpr uint8_t kUsageY = 0x31;
constexpr uint8_t kUsageTouchScreen = 0x04;
constexpr uint8_t kUsageFinger = 0x22;
constexpr uint8_t kUsageInRange = 0x32;
constexpr uint8_t kUsageUntouch = 0x34;
constexpr uint8_t kUsageTipSwitch = 0x42;
constexpr uint8_t kUsageTouchValid = 0x47;
constexpr uint8_t kUsageContactId = 0x51;
constexpr uint8_t kSlotTip = 0x01;
constexpr uint8_t kSlotInRange = 0x02;
constexpr uint8_t kSlotValid = 0x04;
constexpr uint8_t kSlotUntouch = 0x08;

// HID 1.11 short-item prefix tags (size bits [1:0] ORed in by makeScreenDescriptor).
constexpr uint8_t kHidUsagePage = 0x04;
constexpr uint8_t kHidUsage = 0x08;
constexpr uint8_t kHidLogicalMin = 0x14;
constexpr uint8_t kHidLogicalMax = 0x24;
constexpr uint8_t kHidPhysicalMin = 0x34;
constexpr uint8_t kHidPhysicalMax = 0x44;
constexpr uint8_t kHidUnitExp = 0x54;
constexpr uint8_t kHidUnit = 0x64;
constexpr uint8_t kHidReportSize = 0x74;
constexpr uint8_t kHidInput = 0x80;
constexpr uint8_t kHidReportId = 0x84;
constexpr uint8_t kHidReportCount = 0x94;
constexpr uint8_t kHidCollection = 0xa0;
constexpr uint8_t kHidEndCollection = 0xc0;

struct ScreenDescriptor {
    uint8_t bytes[768];
    unsigned length;
};

constexpr ScreenDescriptor makeScreenDescriptor(int32_t physW = kScreenPhysW, int32_t physH = kScreenPhysH)
{
    ScreenDescriptor d = {};
    unsigned n = 0;
    auto item = [&](uint8_t tag, int32_t value, unsigned size) {
        d.bytes[n++] = static_cast<uint8_t>(tag | size);
        for (unsigned i = 0; i < size; ++i) {
            d.bytes[n++] = static_cast<uint8_t>(static_cast<uint32_t>(value) >> (8 * i));
        }
    };
    item(kHidUsagePage, kPageDigitizer, 1);
    item(kHidUsage, kUsageTouchScreen, 1);
    item(kHidCollection, 0x01, 1);         // Application
    item(kHidReportId, kScreenReportId, 1);
    for (unsigned s = 0; s < kScreenSlots; ++s) {
        item(kHidUsagePage, kPageDigitizer, 1);
        item(kHidUsage, kUsageFinger, 1);
        item(kHidCollection, 0x02, 1);     // Logical
        item(kHidUnit, 0, 1);              // Unit (none)
        item(kHidUnitExp, 0, 1);           // Unit Exponent (0)
        item(kHidPhysicalMin, 0, 1);       // Physical 0..0 (= logical)
        item(kHidPhysicalMax, 0, 1);
        item(kHidUsage, kUsageTipSwitch, 1);
        item(kHidUsage, kUsageInRange, 1);
        item(kHidUsage, kUsageTouchValid, 1);
        item(kHidUsage, kUsageUntouch, 1);
        item(kHidLogicalMin, 0, 1);
        item(kHidLogicalMax, 1, 1);
        item(kHidReportSize, 1, 1);
        item(kHidReportCount, 4, 1);
        item(kHidInput, 0x02, 1);          // Data, Variable, Absolute
        item(kHidReportCount, 4, 1);
        item(kHidInput, 0x03, 1);          // Constant, Variable (4-bit padding)
        item(kHidUsage, kUsageContactId, 1);
        item(kHidLogicalMax, 255, 2);
        item(kHidReportSize, 8, 1);
        item(kHidReportCount, 1, 1);
        item(kHidInput, 0x02, 1);          // Data, Variable, Absolute
        item(kHidUsagePage, kPageGenericDesktop, 1);
        item(kHidLogicalMax, kScreenMax, 2);
        item(kHidUnit, 0x11, 1);           // SI linear: cm
        item(kHidUnitExp, 0x0e, 1);        // -2: 0.1 mm
        item(kHidReportSize, 16, 1);
        item(kHidReportCount, 1, 1);
        item(kHidPhysicalMax, physW, 2);
        item(kHidUsage, kUsageX, 1);
        item(kHidInput, 0x02, 1);          // Data, Variable, Absolute
        item(kHidPhysicalMax, physH, 2);
        item(kHidUsage, kUsageY, 1);
        item(kHidInput, 0x02, 1);          // Data, Variable, Absolute
        d.bytes[n++] = kHidEndCollection;  // End Logical Collection
    }
    d.bytes[n++] = kHidEndCollection;      // End Application Collection
    d.length = n;
    return d;
}

constexpr ScreenDescriptor kScreenDescriptor = makeScreenDescriptor();
static_assert(kScreenDescriptor.length < sizeof kScreenDescriptor.bytes, "descriptor buffer");

struct ScreenSlot {
    uint8_t flags;      // kSlotTip | kSlotInRange | kSlotValid | kSlotUntouch
    uint8_t contact;    // 0: empty
    uint16_t x;         // 0..32767
    uint16_t y;
};

inline uint16_t screenScale(int32_t v, int32_t size)
{
    if (size < 2) {
        return 0;
    }
    if (v < 0) {
        v = 0;
    }
    if (v > size - 1) {
        v = size - 1;
    }
    return static_cast<uint16_t>(static_cast<int64_t>(v) * kScreenMax / (size - 1));
}

inline bool screenUuidValid(const char *u)
{
    if (!u) {
        return false;
    }
    for (unsigned i = 0; i < 36; ++i) {
        const char c = u[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') {
                return false;
            }
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return false;
        }
    }
    return u[36] == 0;
}

inline unsigned screenReport(const ScreenSlot slots[kScreenSlots], uint8_t out[kScreenReportBytes])
{
    out[0] = kScreenReportId;
    for (unsigned s = 0; s < kScreenSlots; ++s) {
        uint8_t *p = out + 1 + s * kScreenSlotBytes;
        p[0] = static_cast<uint8_t>(slots[s].flags & 0x0f);
        p[1] = slots[s].contact;
        p[2] = static_cast<uint8_t>(slots[s].x);
        p[3] = static_cast<uint8_t>(slots[s].x >> 8);
        p[4] = static_cast<uint8_t>(slots[s].y);
        p[5] = static_cast<uint8_t>(slots[s].y >> 8);
    }
    return kScreenReportBytes;
}

}  // namespace muyutouch

#endif
