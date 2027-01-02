// SPDX-License-Identifier: BSD-2-Clause-Patent
// HCI synchronous voice parameters. Setup and Accept use a shared 57-byte
// suffix, after the ACL handle or the peer address. Offsets in this file
// are relative to that suffix, not to H4 or a native ABI struct.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace sm8750bt {

struct BtScoFormat {
  static constexpr uint32_t kRadioBytes = 8000u;
  static constexpr uint16_t kNbBytes = 16000u, kWbBytes = 32000u;
  static constexpr uint16_t kEncodedFrame = 60u;
  static constexpr uint32_t kSlotUs = 625u;
  static constexpr unsigned kSetup = 59, kAccept = 63;
  enum class Path : uint8_t { unknown, cvsdPcm, msbcPcm, transparent, lc3, external, other };
  uint16_t latencyMs = 0;
  uint16_t packetTypes = 0;
  uint8_t effort = 0;
  Path path = Path::unknown;
  bool translated = false;
  bool passive = false;

  static uint16_t word(const uint8_t *b) { return uint16_t(b[0]) | uint16_t(b[1]) << 8; }
  static uint32_t dword(const uint8_t *b) { return word(b) | uint32_t(word(b + 2)) << 16; }
  static bool standard(const uint8_t *b, uint8_t format) { return b[0] == format && !dword(b + 1); }
  static const char *label(Path path)
  {
    switch (path) {
    case Path::cvsdPcm:
      return "cvsd-pcm";
    case Path::msbcPcm:
      return "msbc-pcm";
    case Path::transparent:
      return "transparent";
    case Path::lc3:
      return "lc3";
    case Path::external:
      return "external";
    case Path::other:
      return "other";
    default:
      return "unknown";
    }
  }
  // Legacy CVSD sends zero codec-frame bytes. The pinned Android enhanced
  // table uses 60 for both directions. Neither is a host PCM packet size.
  static BtScoFormat inspect(const uint8_t *p, size_t size, bool accept, bool translated = false)
  {
    BtScoFormat out;
    out.translated = translated;
    out.passive = accept;
    if (!p || size != (accept ? kAccept : kSetup)) return out;
    const auto *b = p + (accept ? 6 : 2);
    out.latencyMs = word(b + 52);
    out.packetTypes = word(b + 54);
    out.effort = b[56];
    out.path = Path::other;
    if (b[48] || b[49]) {
      out.path = Path::external;
      return out;
    }
    // Test the two radio and two host directions separately. No timing
    // inference from the codec number, packet type or one direction alone.
    if (b[50] || b[51] || dword(b) != kRadioBytes || dword(b + 4) != kRadioBytes) return out;
    const auto tx = b[8];
    if (!standard(b + 8, tx) || !standard(b + 13, tx)) return out;
    const uint32_t input = dword(b + 22), output = dword(b + 26);
    if (input != output) return out;
    if (tx == 6) {
      out.path = Path::lc3; // identified only, never enable SWB or repack as mSBC
      return out;
    }
    if (tx == 3 && standard(b + 30, 3) && standard(b + 35, 3) && input == kRadioBytes) {
      // Transparent can carry more than one codec. A 60-byte frame and
      // Air_Mode 03 do not establish HFP codec negotiation.
      out.path = Path::transparent;
      return out;
    }
    if (!standard(b + 30, 4) || !standard(b + 35, 4) || word(b + 40) != 16 || word(b + 42) != 16 ||
        b[44] != 2 || b[45] != 2 || b[46] || b[47])
      return out;
    const auto frame = word(b + 18);
    if (frame != word(b + 20)) return out;
    if (tx == 2 && input == kNbBytes && (frame == 0 || frame == kEncodedFrame)) out.path = Path::cvsdPcm;
    if (tx == 5 && input == kWbBytes && frame == kEncodedFrame) out.path = Path::msbcPcm;
    return out;
  }
  uint16_t pcmBytesPerSecond() const
  {
    if (path == Path::cvsdPcm) return kNbBytes;
    if (path == Path::msbcPcm) return kWbBytes;
    return 0;
  }
  bool matches(uint8_t linkType, uint8_t airMode) const
  {
    if (path == Path::cvsdPcm) return airMode == 2 && (linkType == 0 || linkType == 2);
    if (path == Path::msbcPcm || path == Path::transparent || path == Path::lc3)
      return linkType == 2 && airMode == 3;
    return false;
  }
};
static_assert(sizeof(BtScoFormat) == 8, "H4 trial parsing copies the pending command FIFOs");

} // namespace sm8750bt
