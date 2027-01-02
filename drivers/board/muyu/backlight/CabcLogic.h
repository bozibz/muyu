// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable MIPI DCS Content Adaptive Brightness Control (CABC) encoder & state machine.
// Default-OFF; zero IOKit dependencies so ASan/UBSan host unit tests exercise exact logic.
//
// IMPORTANT (CP2 hardware verification required):
//   - Standard MIPI DCS commands modeled here:
//       0x55 (WRCABC / Write Content Adaptive Brightness Control): 0=off, 1=ui, 2=still
//       0x53 (WRCTRLD / Write Control Display): BCTRL(bit5) | DD(bit3) | BL(bit2)
//       0x51 (WRDISBV / Write Display Brightness): 12-bit DBV awareness only; on Xiaomi Pad 7 Pro
//            (muyu, CSOT O81), panel brightness is normally driven by dual KTZ8866 over I2C
//            (regs 0x04/0x05/0x08), NOT via DCS 0x51.
//   - Exact CSOT O81 (mdss_dsi_o81_42_02_0b_dualdsi_dsc_vid) acceptance of DCS 0x55/0x53/0x51
//     must be verified on live hardware at CP2 before enabling CABC dispatch in PianoDpu.
#pragma once

#include <stdint.h>

namespace muyubacklight {
namespace cabc {

constexpr uint8_t kDcsWriteDisplayBrightness = 0x51u;
constexpr uint8_t kDcsWriteControlDisplay = 0x53u;
constexpr uint8_t kDcsWritePowerSave = 0x55u;

constexpr uint8_t kCtrlDisplayBctrl = 1u << 5; // 0x20: Brightness control block on/off
constexpr uint8_t kCtrlDisplayDd = 1u << 3;    // 0x08: Display dimming on/off
constexpr uint8_t kCtrlDisplayBl = 1u << 2;    // 0x04: Backlight control on/off

constexpr uint16_t kMaxDcsBrightness12 = 0x0fffu;

// Supported CABC modes (WRCABC DCS 0x55 parameter). Default is Off (0).
// Two active modes are exposed: Ui (1) and Still (2). Moving (3) is intentionally omitted.
enum class Mode : uint8_t {
  Off = 0u,
  Ui = 1u,
  Still = 2u,
};

inline bool isValidMode(int value)
{
  return value >= int(Mode::Off) && value <= int(Mode::Still);
}

inline bool parseMode(int value, Mode *out)
{
  if (!out || !isValidMode(value)) return false;
  *out = static_cast<Mode>(value);
  return true;
}

inline const char *modeName(Mode mode)
{
  switch (mode) {
    case Mode::Off: return "off";
    case Mode::Ui: return "ui";
    case Mode::Still: return "still";
  }
  return "invalid";
}

struct Cmd2 {
  uint8_t bytes[2] = {};
};

struct Cmd3 {
  uint8_t bytes[3] = {};
};

// Encodes MIPI DCS 0x55 (WRCABC) short write with 1 parameter (data type 0x15).
inline Cmd2 encodePowerSave(Mode mode)
{
  return {{kDcsWritePowerSave, static_cast<uint8_t>(mode)}};
}

// Encodes MIPI DCS 0x53 (WRCTRLD) short write with 1 parameter (data type 0x15).
inline Cmd2 encodeControlDisplay(bool backlightOn, bool dimming, bool bctrl)
{
  uint8_t v = 0u;
  if (bctrl) v |= kCtrlDisplayBctrl;
  if (dimming) v |= kCtrlDisplayDd;
  if (backlightOn) v |= kCtrlDisplayBl;
  return {{kDcsWriteControlDisplay, v}};
}

// Encodes MIPI DCS 0x51 (WRDISBV) 12-bit brightness payload (awareness helper;
// CSOT O81 on muyu uses dual KTZ8866 I2C 0x04/0x05 instead of DCS 0x51).
inline Cmd3 encodeBrightness12(uint16_t dbv, bool bigEndian = true)
{
  const uint16_t clamped = dbv > kMaxDcsBrightness12 ? kMaxDcsBrightness12 : dbv;
  const uint8_t hi = uint8_t((clamped >> 8) & 0x0fu);
  const uint8_t lo = uint8_t(clamped & 0xffu);
  return bigEndian ? Cmd3{{kDcsWriteDisplayBrightness, hi, lo}}
                   : Cmd3{{kDcsWriteDisplayBrightness, lo, hi}};
}

struct State {
  Mode requested = Mode::Off;
  Mode applied = Mode::Off;
  uint8_t controlDisplay = 0u;
  uint16_t brightnessAwareness = 0u;
  uint32_t transitions = 0u;
  uint32_t failures = 0u;
  bool panelVerified = false; // Must be verified on live CSOT O81 hardware at CP2.
  bool dirty = false;

  bool enabled() const { return requested != Mode::Off; }

  // Requests a new CABC mode. Returns true if a DCS 0x55 update is needed.
  bool request(Mode next)
  {
    if (!isValidMode(int(next))) return false;
    requested = next;
    if (next == applied && !dirty) return false;
    dirty = true;
    return true;
  }

  void markApplied(Mode mode, bool ok)
  {
    if (!isValidMode(int(mode))) return;
    if (ok) {
      applied = mode;
      dirty = (requested != applied);
      ++transitions;
    } else {
      ++failures;
      dirty = true;
    }
  }
};

} // namespace cabc
} // namespace muyubacklight
