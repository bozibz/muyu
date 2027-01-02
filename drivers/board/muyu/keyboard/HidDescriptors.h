// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 xiaomipad7pro-macos contributors.
//
// HID 1.11 report descriptors for the Xiaomi Pad 7 Pro (muyu) Nanosic WN8030
// magnetic keyboard cover:
//   - Generic keyboard + consumer control (I2C, HIDDefaultBehavior = true)
//   - Built-in Apple Multitouch trackpad (FIFO, VID=0, PID=0, Built-In = true,
//     Family ID 110, MTCompactV7 report 0x31 + 6 static device-property
//     Feature Reports matching AppleTopCaseDriverV2's Mac MTP MT personality)
//   - Legacy relative pointer descriptor retained for fallback/compatibility.
#ifndef MUYU_KEYBOARD_HID_DESCRIPTORS_H
#define MUYU_KEYBOARD_HID_DESCRIPTORS_H

#include <stddef.h>
#include <stdint.h>

namespace muyukb {

// Legacy non-Apple IDs (retained for fallback pointer descriptor tests).
constexpr uint32_t kHidVendorId = 0x1af4u;
constexpr uint32_t kHidKeyboardProductId = 0x4b42u;    // 'KB'
constexpr uint32_t kHidPointerProductId = 0x5450u;     // 'TP'
constexpr uint32_t kHidKeyboardLocationId = 0x4d4b4200u;
constexpr uint32_t kHidPointerLocationId = 0x4d545000u;

constexpr uint8_t kHidReportIdKeyboard = 1u;
constexpr uint8_t kHidReportIdConsumer = 2u;
constexpr uint8_t kHidReportIdPointer = 1u;

// Dual-device macOS cover identities:
// - Keyboard stays generic (non-Apple VID) so Apple's TopCase keyboard mapper
//   does not alter Xiaomi's key layout.
// - Trackpad uses Transport="FIFO", VID=0, PID=0, Built-In=true to match
//   AppleTopCaseDriverV2's Mac MTP MT personality (Family ID 110).
constexpr uint32_t kCoverKeyboardVendorId = 0x15d9u;
constexpr uint32_t kCoverKeyboardProductId = 0x00a3u;
constexpr const char *kCoverKeyboardTransport = "I2C";
constexpr const char *kCoverKeyboardProduct = "Xiaomi Keyboard";

constexpr uint32_t kCoverTrackpadVendorId = 0u;
constexpr uint32_t kCoverTrackpadProductId = 0u;
constexpr const char *kCoverTrackpadTransport = "FIFO";
constexpr const char *kCoverTrackpadProduct = "Apple Internal Keyboard / Trackpad";

constexpr uint8_t kCoverReportIdKeyboard = 0x05u;  // 9 bytes: id + mod + rsv + 6 keys
constexpr uint8_t kCoverReportIdConsumer = 0x06u;  // ID plus both WN8012 LE16 slots
constexpr uint8_t kCoverReportIdMtMouse = 0x02u;
// Host-only Digitizers/Input Mode. It is never forwarded to the MCU.
constexpr uint8_t kCoverReportIdMode = 0x30u;
constexpr uint8_t kMouseMode = 0u, kTouchpadMode = 3u;
constexpr unsigned kMouseBytes = 8u;  // ID, five buttons, signed LE16 X, Y and wheel
constexpr uint8_t kCoverReportIdMtCount = 0x3fu;
constexpr uint8_t kCoverReportIdMtCompactV7 = 0x31u;
constexpr uint8_t kCoverMtFamilyId = 0x6eu;        // 110

constexpr uint32_t kCoverKeyboardReportBytes = 9u;
constexpr uint32_t kCoverConsumerReportBytes = 5u;
constexpr uint32_t kCoverMaxKeyboardReportBytes = 21u;
constexpr uint32_t kCoverMtMaxReportBytes = 144u;

// Legacy keyboard + consumer descriptor (Report IDs 1, 2).
constexpr uint8_t kKeyboardDescriptor[] = {
    0x05, 0x01,        // Usage Page (Generic Desktop)
    0x09, 0x06,        // Usage (Keyboard)
    0xa1, 0x01,        // Collection (Application)
    0x85, kHidReportIdKeyboard,
    0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
    0x19, 0xe0,        //   Usage Minimum (Left Control)
    0x29, 0xe7,        //   Usage Maximum (Right GUI)
    0x15, 0x00,        //   Logical Minimum (0)
    0x25, 0x01,        //   Logical Maximum (1)
    0x75, 0x01,        //   Report Size (1)
    0x95, 0x08,        //   Report Count (8)
    0x81, 0x02,        //   Input (Data, Variable, Absolute)
    0x95, 0x01,        //   Report Count (1)
    0x75, 0x08,        //   Report Size (8)
    0x81, 0x01,        //   Input (Constant)
    0x95, 0x06,        //   Report Count (6)
    0x75, 0x08,        //   Report Size (8)
    0x15, 0x00,        //   Logical Minimum (0)
    0x26, 0xff, 0x00,  //   Logical Maximum (255)
    0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
    0x19, 0x00,        //   Usage Minimum (0)
    0x29, 0xff,        //   Usage Maximum (255)
    0x81, 0x00,        //   Input (Data, Array, Absolute)
    0xc0,              // End Collection

    0x05, 0x0c,        // Usage Page (Consumer)
    0x09, 0x01,        // Usage (Consumer Control)
    0xa1, 0x01,        // Collection (Application)
    0x85, kHidReportIdConsumer,
    0x15, 0x00,        //   Logical Minimum (0)
    0x26, 0xff, 0x03,  //   Logical Maximum (0x03ff)
    0x19, 0x00,        //   Usage Minimum (0)
    0x2a, 0xff, 0x03,  //   Usage Maximum (0x03ff)
    0x75, 0x10,        //   Report Size (16)
    0x95, 0x01,        //   Report Count (1)
    0x81, 0x00,        //   Input (Data, Array, Absolute)
    0xc0,              // End Collection
};

// macOS cover keyboard + Caps Lock LED output (Report ID 0x05) + Consumer (Report ID 0x06).
// The key array uses the stock logical range 0..0xa4.
constexpr uint8_t kCoverKeyboardDescriptor[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, kCoverReportIdKeyboard,
    0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x95, 0x01, 0x75, 0x08, 0x81, 0x03,
    0x05, 0x08, 0x19, 0x02, 0x29, 0x02, 0x95, 0x01, 0x75, 0x01, 0x91, 0x02,
    0x75, 0x07, 0x91, 0x03,
    0x05, 0x07, 0x19, 0x00, 0x2a, 0xa4, 0x00, 0x15, 0x00, 0x26, 0xa4, 0x00,
    0x95, 0x06, 0x75, 0x08, 0x81, 0x00,
    0xc0,
    0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x85, kCoverReportIdConsumer,
    0x19, 0x00, 0x2a, 0x80, 0x03, 0x15, 0x00, 0x26, 0x80, 0x03,
    0x75, 0x10, 0x95, 0x02, 0x81, 0x00,
    0xc0,
};

// Apple FIFO Multitouch trackpad descriptor (MTCompactV7 report 0x31 + 6 static Feature Reports).
constexpr uint8_t kTrackpadMtDescriptor[] = {
    // Mouse (0x01:0x02) matching Mac MTP MT DeviceUsagePairs.
    0x05, 0x01, 0x09, 0x02, 0xa1, 0x01,
    0x85, kCoverReportIdMtMouse, 0x09, 0x01, 0xa1, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x05, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x05, 0x81, 0x02,
    0x75, 0x03, 0x95, 0x01, 0x81, 0x03,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x16, 0x00, 0x80, 0x26, 0xff, 0x7f,
    0x75, 0x10, 0x95, 0x02, 0x81, 0x06,
    0x09, 0x38, 0x16, 0x00, 0x80, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x01, 0x81, 0x06,
    0xc0, 0xc0,

    // Digitizer Configuration, Input Mode (relative mouse / touchpad).
    0x05, 0x0d, 0x09, 0x0e, 0xa1, 0x01,
    0x85, kCoverReportIdMode, 0x09, 0x52, 0x15, 0x00, 0x25, 0x03,
    0x75, 0x08, 0x95, 0x01, 0xb1, 0x02, 0xc0,

    // Touch Pad (0x0d:0x05) contact count.
    0x05, 0x0d, 0x09, 0x05, 0xa1, 0x01,
    0x85, kCoverReportIdMtCount, 0x09, 0x54, 0x15, 0x00, 0x25, 0x0f,
    0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
    0xc0,

    // Apple Vendor Multitouch (0xff00:0x0c): MTCompactV7 (0x31) + 6 property Feature Reports.
    0x06, 0x00, 0xff, 0x09, 0x0c, 0xa1, 0x01,
    0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08,
    0x85, kCoverReportIdMtCompactV7, 0x09, 0x01, 0x95, 0x8f, 0x81, 0x02,
    0x85, 0xd1, 0x09, 0x01, 0x95, 0x01, 0xb1, 0x02,
    0x85, 0xd3, 0x09, 0x01, 0x95, 0x0e, 0xb1, 0x02,
    0x85, 0xd9, 0x09, 0x01, 0x95, 0x10, 0xb1, 0x02,
    0x85, 0xd0, 0x09, 0x01, 0x95, 0x0f, 0xb1, 0x02,
    0x85, 0xa1, 0x09, 0x01, 0x95, 0x06, 0xb1, 0x02,
    0x85, 0x7f, 0x09, 0x01, 0x95, 0x02, 0xb1, 0x02,
    0xc0,
};

// Static Apple Multitouch device-property Feature Reports (report ID + payload).
// Family ID 110 (0x6e) enables native macOS trackpad gestures via AppleTopCaseDriverV2.
constexpr uint8_t kMtFeatureD1[] = {0xd1, kCoverMtFamilyId};
constexpr uint8_t kMtFeatureD3[] = {
    0xd3, 0x01, 18, 26, 0x07, 0x95, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00,
};
// Surface geometry: Width=9350 (93.50 mm), Height=5550 (55.50 mm),
// minX=-4674, minY=0, maxX=+4674, maxY=+5550.
constexpr uint8_t kMtFeatureD9[] = {
    0xd9,
    0x86, 0x24, 0x00, 0x00,
    0xae, 0x15, 0x00, 0x00,
    0xbe, 0xed,
    0x00, 0x00,
    0x42, 0x12,
    0xae, 0x15,
};
constexpr uint8_t kMtFeatureD0[] = {
    0xd0, 0x02, 0x01, 0x00, 0x10, 0x01, 0x00, 0x1a, 0x00, 0x02, 0x10, 0x02, 0x01, 0x0c, 0x02, 0x00,
};
constexpr uint8_t kMtFeatureA1[] = {0xa1, 0x00, 0x00, 0x04, 0x00, 0x00, 0x02};
constexpr uint8_t kMtFeature7F[] = {0x7f, 0x00, 0x00};

inline bool lookupMtFeatureReport(uint8_t reportId, const uint8_t **outBytes, size_t *outLen) {
  const uint8_t *bytes = nullptr;
  size_t len = 0;
  switch (reportId) {
  case 0xd1u: bytes = kMtFeatureD1; len = sizeof(kMtFeatureD1); break;
  case 0xd3u: bytes = kMtFeatureD3; len = sizeof(kMtFeatureD3); break;
  case 0xd9u: bytes = kMtFeatureD9; len = sizeof(kMtFeatureD9); break;
  case 0xd0u: bytes = kMtFeatureD0; len = sizeof(kMtFeatureD0); break;
  case 0xa1u: bytes = kMtFeatureA1; len = sizeof(kMtFeatureA1); break;
  case 0x7fu: bytes = kMtFeature7F; len = sizeof(kMtFeature7F); break;
  default: return false;
  }
  if (outBytes) *outBytes = bytes;
  if (outLen) *outLen = len;
  return true;
}

// Legacy relative pointer descriptor (Report ID 1: 3 buttons + 5 pad + LE16 X + LE16 Y + i8 wheel + i8 pan = 8 bytes).
constexpr uint8_t kPointerDescriptor[] = {
    0x05, 0x01,        // Usage Page (Generic Desktop)
    0x09, 0x02,        // Usage (Mouse)
    0xa1, 0x01,        // Collection (Application)
    0x85, kHidReportIdPointer,
    0x09, 0x01,        //   Usage (Pointer)
    0xa1, 0x00,        //   Collection (Physical)
    0x05, 0x09,        //     Usage Page (Button)
    0x19, 0x01,        //     Usage Minimum (1)
    0x29, 0x03,        //     Usage Maximum (3)
    0x15, 0x00,        //     Logical Minimum (0)
    0x25, 0x01,        //     Logical Maximum (1)
    0x75, 0x01,        //     Report Size (1)
    0x95, 0x03,        //     Report Count (3)
    0x81, 0x02,        //     Input (Data, Variable, Absolute)
    0x75, 0x05,        //     Report Size (5)
    0x95, 0x01,        //     Report Count (1)
    0x81, 0x01,        //     Input (Constant)
    0x05, 0x01,        //     Usage Page (Generic Desktop)
    0x09, 0x30,        //     Usage (X)
    0x09, 0x31,        //     Usage (Y)
    0x16, 0x01, 0x80,  //     Logical Minimum (-32767)
    0x26, 0xff, 0x7f,  //     Logical Maximum (32767)
    0x75, 0x10,        //     Report Size (16)
    0x95, 0x02,        //     Report Count (2)
    0x81, 0x06,        //     Input (Data, Variable, Relative)
    0x09, 0x38,        //     Usage (Wheel)
    0x15, 0x81,        //     Logical Minimum (-127)
    0x25, 0x7f,        //     Logical Maximum (127)
    0x75, 0x08,        //     Report Size (8)
    0x95, 0x01,        //     Report Count (1)
    0x81, 0x06,        //     Input (Data, Variable, Relative)
    0x05, 0x0c,        //     Usage Page (Consumer)
    0x0a, 0x38, 0x02,  //     Usage (AC Pan)
    0x15, 0x81,        //     Logical Minimum (-127)
    0x25, 0x7f,        //     Logical Maximum (127)
    0x75, 0x08,        //     Report Size (8)
    0x95, 0x01,        //     Report Count (1)
    0x81, 0x06,        //     Input (Data, Variable, Relative)
    0xc0,              //   End Collection
    0xc0,              // End Collection
};

}  // namespace muyukb

#endif  // MUYU_KEYBOARD_HID_DESCRIPTORS_H
