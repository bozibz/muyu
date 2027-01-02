// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable HDR10 PQ / HLG / BT.2020 / Display P3 / BT.709 / BT.601 CICP color passthrough.
// Ref: GuangYiDing/OPPO-Pad-Mini-macOS-Release QcomIrisColor.h (9658720, BSD-2-Clause-Patent).
//
// Maps between:
//   - Qualcomm Iris HFI_PROP_SIGNAL_COLOR_INFO (0x03000155) packed 32-bit word
//   - ISO/IEC 23091-2 CICP & ISO/MP4/QuickTime colr (nclx / nclc) atom
//   - Apple CoreVideo / IOSurfaceProperties color keys & pixel format FourCCs
// Zero kernel dependencies; host-testable.
#pragma once
#include <stdint.h>

namespace pianovideo {
namespace color {

// ISO/IEC 23091-2 (CICP) colour_primaries / transfer_characteristics / matrix_coeffs.
constexpr uint16_t kCicpPrimBt709      = 1u;
constexpr uint16_t kCicpPrimUnspec     = 2u;
constexpr uint16_t kCicpPrimSmpte170m  = 6u;
constexpr uint16_t kCicpPrimBt2020     = 9u;
constexpr uint16_t kCicpPrimDisplayP3  = 12u; // SMPTE EG 432-1 (Display P3, D65)

constexpr uint16_t kCicpXferBt709      = 1u;
constexpr uint16_t kCicpXferUnspec     = 2u;
constexpr uint16_t kCicpXferSmpte170m  = 6u;
constexpr uint16_t kCicpXferSrgb       = 13u;
constexpr uint16_t kCicpXferBt2020_10  = 14u;
constexpr uint16_t kCicpXferBt2020_12  = 15u;
constexpr uint16_t kCicpXferPq         = 16u; // SMPTE ST 2084 (HDR10 PQ)
constexpr uint16_t kCicpXferHlg        = 18u; // ARIB STD-B67 / ITU-R BT.2100 HLG

constexpr uint16_t kCicpMatrixBt709    = 1u;
constexpr uint16_t kCicpMatrixUnspec   = 2u;
constexpr uint16_t kCicpMatrixBt470bg  = 5u;
constexpr uint16_t kCicpMatrixSmpte170 = 6u;
constexpr uint16_t kCicpMatrixBt2020   = 9u;

struct Cicp {
  uint16_t primaries = 0;
  uint16_t transfer = 0;
  uint16_t matrix = 0;
  bool fullRange = false;
  bool valid = false;

  constexpr bool operator==(const Cicp &o) const {
    return primaries == o.primaries && transfer == o.transfer &&
           matrix == o.matrix && fullRange == o.fullRange && valid == o.valid;
  }
  constexpr bool operator!=(const Cicp &o) const { return !(*this == o); }
};

struct AppleColor {
  const char *ycbcrMatrix = nullptr;       // IOSurfaceYCbCrMatrix
  const char *colorPrimaries = nullptr;    // IOSurfaceColorPrimaries
  const char *transferFunction = nullptr;  // IOSurfaceTransferFunction
  bool fullRange = false;
  bool valid = false;
};

constexpr bool isDescribedCode(uint16_t code) {
  return code != 0u && code != 2u; // 0 = reserved/absent, 2 = unspecified
}

// Unpack HFI_PROP_SIGNAL_COLOR_INFO (0x03000155):
//   bits[7:0]   = matrix_coeffs (CICP)
//   bits[15:8]  = transfer_characteristics (CICP)
//   bits[23:16] = colour_primaries (CICP)
//   bit 24      = colour_description_present_flag
//   bit 25      = video_full_range_flag
constexpr Cicp unpackHfiSignalColorInfo(uint32_t hfiWord) {
  Cicp c{};
  const uint16_t matrix    = uint16_t(hfiWord & 0xffu);
  const uint16_t transfer  = uint16_t((hfiWord >> 8) & 0xffu);
  const uint16_t primaries = uint16_t((hfiWord >> 16) & 0xffu);
  const bool described     = ((hfiWord >> 24) & 1u) != 0u;
  const bool fullRange     = ((hfiWord >> 25) & 1u) != 0u;

  c.fullRange = fullRange;
  if (!described && primaries == 0u && transfer == 0u && matrix == 0u) {
    c.valid = fullRange;
    return c;
  }
  c.primaries = primaries;
  c.transfer = transfer;
  c.matrix = matrix;
  c.valid = isDescribedCode(primaries) || isDescribedCode(transfer) || isDescribedCode(matrix) || fullRange;
  return c;
}

// Pack CICP color info into HFI_PROP_SIGNAL_COLOR_INFO (0x03000155) wire word.
constexpr uint32_t packHfiSignalColorInfo(const Cicp &c) {
  const bool described = isDescribedCode(c.primaries) || isDescribedCode(c.transfer) || isDescribedCode(c.matrix);
  return (uint32_t(c.matrix & 0xffu)) |
         (uint32_t(c.transfer & 0xffu) << 8) |
         (uint32_t(c.primaries & 0xffu) << 16) |
         (described ? (1u << 24) : 0u) |
         (c.fullRange ? (1u << 25) : 0u);
}

// Parse ISO/IEC 14496-12 / QuickTime 'colr' atom body:
//   - 'nclx' (11 bytes): 4B type + u16 primaries + u16 transfer + u16 matrix + u8 (full_range_flag << 7)
//   - 'nclc' (10 bytes): 4B type + u16 primaries + u16 transfer + u16 matrix (limited range)
inline bool parseColrAtom(const uint8_t *body, uint32_t size, Cicp &out) {
  out = Cicp{};
  if (!body || size < 10u) return false;
  const uint32_t kind = (uint32_t(body[0]) << 24) | (uint32_t(body[1]) << 16) |
                        (uint32_t(body[2]) << 8) | uint32_t(body[3]);
  const bool isNclx = (kind == 0x6e636c78u); // 'nclx'
  const bool isNclc = (kind == 0x6e636c63u); // 'nclc'
  if (!isNclx && !isNclc) return false;
  if (isNclx && size < 11u) return false;
  out.primaries = uint16_t((uint16_t(body[4]) << 8) | body[5]);
  out.transfer  = uint16_t((uint16_t(body[6]) << 8) | body[7]);
  out.matrix    = uint16_t((uint16_t(body[8]) << 8) | body[9]);
  out.fullRange = isNclx && ((body[10] & 0x80u) != 0u);
  out.valid = isDescribedCode(out.primaries) || isDescribedCode(out.transfer) ||
              isDescribedCode(out.matrix) || out.fullRange;
  return out.valid;
}

// Merge container colr metadata with live bitstream HFI_PROP_SIGNAL_COLOR_INFO:
// prefer described bitstream fields, falling back per-component to container colr.
constexpr Cicp mergeColor(const Cicp &container, const Cicp &bitstream) {
  Cicp m{};
  m.primaries = isDescribedCode(bitstream.primaries) ? bitstream.primaries : container.primaries;
  m.transfer  = isDescribedCode(bitstream.transfer)  ? bitstream.transfer  : container.transfer;
  m.matrix    = isDescribedCode(bitstream.matrix)    ? bitstream.matrix    : container.matrix;
  m.fullRange = bitstream.valid ? bitstream.fullRange : container.fullRange;
  m.valid = isDescribedCode(m.primaries) || isDescribedCode(m.transfer) ||
            isDescribedCode(m.matrix) || m.fullRange;
  return m;
}

// Map CICP color metadata to Apple CoreVideo / IOSurfaceProperties string constants (macOS 27).
constexpr AppleColor toAppleColor(const Cicp &c) {
  AppleColor a{};
  a.fullRange = c.fullRange;
  if (!c.valid) return a;

  switch (c.primaries) {
  case kCicpPrimBt2020:    a.colorPrimaries = "ITU_R_2020"; break;
  case kCicpPrimDisplayP3: a.colorPrimaries = "P3_D65"; break;
  case kCicpPrimBt709:     a.colorPrimaries = "ITU_R_709_2"; break;
  case kCicpPrimSmpte170m: a.colorPrimaries = "SMPTE_C"; break;
  default: break;
  }

  switch (c.matrix) {
  case kCicpMatrixBt2020:   a.ycbcrMatrix = "ITU_R_2020"; break;
  case kCicpMatrixBt709:    a.ycbcrMatrix = "ITU_R_709_2"; break;
  case kCicpMatrixBt470bg:
  case kCicpMatrixSmpte170: a.ycbcrMatrix = "ITU_R_601_4"; break;
  default: break;
  }

  switch (c.transfer) {
  case kCicpXferPq:        a.transferFunction = "SMPTE_ST_2084_PQ"; break;
  case kCicpXferHlg:       a.transferFunction = "ITU_R_2100_HLG"; break;
  case kCicpXferSrgb:      a.transferFunction = "IEC_sRGB"; break;
  case kCicpXferBt709:
  case kCicpXferSmpte170m:
  case kCicpXferBt2020_10:
  case kCicpXferBt2020_12: a.transferFunction = "ITU_R_709_2"; break;
  default: break;
  }

  a.valid = (a.ycbcrMatrix != nullptr || a.colorPrimaries != nullptr ||
             a.transferFunction != nullptr || a.fullRange);
  return a;
}

// Select CoreVideo pixel format FourCC ('x420'/'xf20' for 10-bit P010, '420v'/'420f' for 8-bit NV12).
constexpr uint32_t applePixelFormat(bool tenBit, bool fullRange) {
  if (tenBit) {
    return fullRange ? 0x78663230u /* 'xf20' */ : 0x78343230u /* 'x420' */;
  }
  return fullRange ? 0x34323066u /* '420f' */ : 0x34323076u /* '420v' */;
}

constexpr bool isHdrTransfer(uint16_t transfer) {
  return transfer == kCicpXferPq || transfer == kCicpXferHlg;
}

}  // namespace color
}  // namespace pianovideo
