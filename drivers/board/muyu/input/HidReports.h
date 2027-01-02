// SPDX-License-Identifier: BSD-2-Clause-Patent
// The HID devices PianoInput publishes:
//   buttons  a pure Consumer Control device (0x0C / 0x01): Power (0x30), Volume Increment (0xE9),
//            Volume Decrement (0xEA), one bit each in a 1-byte report with no Report ID and no
//            Keyboard collection (so macOS IOHIDEventDriver handles keys directly without triggering
//            Keyboard Setup Assistant).
// Descriptor written from the USB HID 1.11 specification and HID Usage Tables (Consumer Page 0x0C).
#ifndef MUYU_INPUT_HID_REPORTS_H
#define MUYU_INPUT_HID_REPORTS_H
#include <stdint.h>

namespace pianoinput {

enum class Kind : uint8_t { buttons };

// Vendor 6900 (0x1AF4), Product 20546 (0x5042 'PB') matched by PianoInput.json's codeless IOHIDEventDriver personality.
constexpr uint32_t kVendorId = 0x1af4u;
constexpr uint32_t kProductButtons = 0x5042u;

enum : uint8_t {
  kKeyPower = 1u << 0,
  kKeyVolumeUp = 1u << 1,
  kKeyVolumeDown = 1u << 2,
  kKeysAll = 7u,
};

constexpr uint8_t kButtonsDescriptor[] = {
  0x05, 0x0c,         // Usage Page (Consumer)
  0x09, 0x01,         // Usage (Consumer Control)
  0xa1, 0x01,         // Collection (Application)
  0x15, 0x00,         //   Logical Minimum (0)
  0x25, 0x01,         //   Logical Maximum (1)
  0x75, 0x01,         //   Report Size (1)
  0x95, 0x03,         //   Report Count (3)
  0x09, 0x30,         //   Usage (Power)             bit 0
  0x09, 0xe9,         //   Usage (Volume Increment)  bit 1
  0x09, 0xea,         //   Usage (Volume Decrement)  bit 2
  0x81, 0x02,         //   Input (Data, Variable, Absolute)
  0x95, 0x05,         //   Report Count (5)
  0x81, 0x01,         //   Input (Constant): padding to a byte
  0xc0,               // End Collection
};
constexpr unsigned kButtonsReportBytes = 1u;

struct DeviceInfo {
  const char *product;
  uint32_t productId, usagePage, usage;
  const uint8_t *descriptor;
  unsigned descriptorBytes;
};

constexpr DeviceInfo kDevices[] = {
  {"Muyu Buttons", kProductButtons, 0x0cu, 0x01u, kButtonsDescriptor, sizeof(kButtonsDescriptor)},
};

inline const DeviceInfo &deviceInfo(Kind kind) { return kDevices[unsigned(kind)]; }

inline const char *keyName(uint8_t bit)
{
  return bit == kKeyPower ? "power" : bit == kKeyVolumeUp ? "vol+" : bit == kKeyVolumeDown ? "vol-" : "?";
}

}  // namespace pianoinput
#endif
