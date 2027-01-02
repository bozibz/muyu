// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 xiaomipad7pro-macos contributors.
//
// Clean-room Nanosic WN8030 (nanosic,803) protocol codec, Hall sensor state
// machine, and fail-safe polling planner for Xiaomi Pad 7 Pro (muyu).
// Pure header, zero I/O, zero heap allocation, host-testable under ASan/UBSan.
#ifndef MUYU_KEYBOARD_WN8030_PROTOCOL_H
#define MUYU_KEYBOARD_WN8030_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>
#include "KeyboardBoardMuyu.h"

namespace muyukb {

// ---- Wire constants ----
constexpr uint8_t kRegBoot = 0x5cu;
constexpr uint8_t kRegRuntime = 0x4cu;
constexpr uint8_t kBootIdExpected = 0xc8u;
constexpr uint8_t kFrameMagic = 0x57u;
constexpr unsigned kFrameBytes = 68u;
constexpr unsigned kReportAreaBytes = 64u;
constexpr unsigned kMaxReports = 4u;
constexpr unsigned kTouchpadBytes = 21u;
constexpr unsigned kContactBytes = 6u;
static_assert(2 + 3*kContactBytes + 1 == kTouchpadBytes);
static_assert(3 + kReportAreaBytes + 1 == kFrameBytes);
constexpr unsigned kCommandPayloadBytes = 66u;
constexpr unsigned kCommandWireBytes = 67u;
constexpr unsigned kRomHeaderWireBytes = 66u;
constexpr unsigned kRomDataWireBytes = 513u;
constexpr unsigned kRomDataChunkBytes = 503u;
constexpr uint32_t kImageHeaderOffset = 0x7fc0u;
constexpr uint32_t kImageCodeOffset = 0x8000u;
constexpr uint32_t kImageMaxCodeBytes = 0x10000u;

enum : uint8_t {
  kRomCmdId = 0x04u,
  kRomCmdState = 0x05u,
  kRomCmdHeader = 0x06u,
  kRomCmdData = 0x07u,
  kRomCmdVerify = 0x08u,
  kRomCmdBoot = 0x09u,
};

enum : uint8_t {
  kRomStateIdle = 0u,
  kRomStateHeader = 1u,
  kRomStateVerified = 3u,
};

// Frame report IDs inside the 68-byte runtime frame.
enum : uint8_t {
  kReportEnd = 0x00u,
  kReportMouse = 0x02u,       // 8 bytes
  kReportKeyboard = 0x05u,    // 9 bytes
  kReportConsumer = 0x06u,    // 5 bytes
  kReportTouchpad = 0x19u,    // 21 bytes on O81
  kReportVendor16 = 0x22u,    // 16 bytes
  kReportVendor32 = 0x23u,    // 32 bytes
  kReportVendorTail24 = 0x24u,
  kReportVendorTail26 = 0x26u,
};

// Vendor sub-commands & event kinds (verified against Nanosic WN8030 protocol).
enum : uint8_t {
  kCmdTouchpadEnable = 0x21u,  // Touchpad enable/disable (0 or 1)
  kCmdBacklight = 0x23u,       // Keyboard backlight brightness (0..100)
  kCmdKeyboardPower = 0x25u,   // Keep awake (1)
  kCmdIndicator = 0x2eu,       // LED indicator command (Caps Lock / Mic Mute)
  kCmdCapsLed = kCmdIndicator, // Caps Lock LED (kLedCapsOn=0xfd / kLedCapsOff=0xfc)
  kCmdMicLed = kCmdIndicator,  // Mic Mute LED (kLedMicOn=0xf7 / kLedMicOff=0xf3)
  kCmdQueryAttach = 0xa1u,
  kVendorAttach = 0xa2u,
  kVendorAccel = 0x64u,
  kVendorAck = 0xf0u,
};

// Checksum helper: 8-bit wrapping sum over [data, data + len).
inline uint8_t sum8(const uint8_t *data, size_t len) {
  uint8_t s = 0;
  for (size_t i = 0; i < len; ++i) s = static_cast<uint8_t>(s + data[i]);
  return s;
}

inline uint32_t readLe32(const uint8_t *p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline uint16_t readLe16(const uint8_t *p) {
  return static_cast<uint16_t>(uint16_t(p[0]) | (uint16_t(p[1]) << 8));
}

inline void writeLe16(uint8_t *p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v & 0xffu);
  p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
}

inline void writeLe32(uint8_t *p, uint32_t v) {
  writeLe16(p, v);
  writeLe16(p + 2u, v >> 16);
}

inline void writeBe32(uint8_t *p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}

// ---- Boot ROM packet builders ----
struct FirmwareHeader {
  uint32_t codeSize = 0;
  uint32_t codeSum = 0;
  bool valid = false;
};

// The keyboard itself also has a NANO IC image. Only the O81 bridge image
// belongs on this RAM loader path. These sums check layout and corruption.
inline FirmwareHeader parseFirmwareImage(const uint8_t *image, size_t len) {
  FirmwareHeader out;
  if (!image || len < kImageCodeOffset) return out;
  const uint8_t *h = image + kImageHeaderOffset;
  static constexpr char kMagic[7] = {'N', 'A', 'N', 'O', ' ', 'I', 'C'};
  static constexpr char kModel[7] = {'X', 'M', '_', 'O', '8', '1', '_'};
  for (size_t i = 0; i < sizeof(kMagic); ++i) {
    if (h[i] != static_cast<uint8_t>(kMagic[i]) ||
        h[31u + i] != static_cast<uint8_t>(kModel[i])) return out;
  }
  if (readLe16(h + 7u) != 0x8030u || readLe32(h + 25u) != 0x32061260u ||
      h[63] != sum8(h, 63u)) return out;
  const uint32_t codeSize = readLe32(h + 48u);
  const uint32_t expectedSum = readLe32(h + 52u);
  if (codeSize == 0 || codeSize > kImageMaxCodeBytes || (codeSize & 3u) != 0u ||
      kImageCodeOffset + codeSize != len) {
    return out;
  }
  uint32_t sum = 0;
  for (uint32_t i = 0; i < codeSize; ++i) sum += image[kImageCodeOffset + i];
  if (sum != expectedSum) return out;
  out.codeSize = codeSize;
  out.codeSum = expectedSum;
  out.valid = true;
  return out;
}

enum class BridgeSource : uint8_t { none, staged, embedded, embeddedInactive, invalid };

struct BridgeSelection {
  BridgeSource source;
  const uint8_t *bytes;
  size_t size;
};

// A staged image has priority. A rejected or incomplete staged image must
// never silently select another build. Embedding alone does not arm the ROM.
inline BridgeSelection selectBridgeImage(const uint8_t *staged, size_t stagedSize,
                                         const uint8_t *embedded, size_t embeddedSize, bool useEmbedded) {
  const bool explicitImage = staged || stagedSize;
  const uint8_t *data = explicitImage ? staged : embedded;
  const size_t size = explicitImage ? stagedSize : embeddedSize;
  if (!data && !size) return {BridgeSource::none, nullptr, 0};
  if (!parseFirmwareImage(data, size).valid) return {BridgeSource::invalid, nullptr, 0};
  if (!explicitImage && !useEmbedded) return {BridgeSource::embeddedInactive, nullptr, 0};
  return {explicitImage ? BridgeSource::staged : BridgeSource::embedded, data, size};
}

inline void buildRomCmd(uint8_t cmd, uint8_t out[2]) {
  out[0] = kRegBoot;
  out[1] = cmd;
}

// Formats the 66-byte WN8030 Boot ROM header command:
// {0x5c, 0x06, "NANO IC", chip 0x8140, src 0x2345, dst 0x40, codeSize, entry, pid/vid, version,
//  ..., code 32-bit word sum @ c+53, sum8(c+1..c+63) @ c+64}.
inline bool buildRomHeaderPacket(const uint8_t *image, size_t len, uint8_t out[kRomHeaderWireBytes]) {
  const FirmwareHeader header = parseFirmwareImage(image, len);
  if (!out || !header.valid) return false;
  const uint8_t *h = image + kImageHeaderOffset;
  const uint32_t codeSize = header.codeSize;
  for (size_t i = 0; i < kRomHeaderWireBytes; ++i) out[i] = 0;
  out[0] = kRegBoot;
  uint8_t *c = out + 1u;
  c[0] = kRomCmdHeader;
  for (size_t i = 0; i < 7u; ++i) c[1u + i] = h[i];
  writeLe16(c + 8u, 0x8140u);
  writeLe32(c + 10u, 0x2345u);
  writeLe32(c + 14u, 0x40u);
  writeLe32(c + 18u, codeSize);
  for (size_t i = 0; i < 4u; ++i) c[22u + i] = h[21u + i];  // entry point
  for (size_t i = 0; i < 4u; ++i) c[26u + i] = h[25u + i];  // product & vendor id
  c[30] = h[29];
  c[31] = h[30];                                            // version
  uint32_t wordSum = 0;
  for (uint32_t i = 0; i < codeSize; i += 4u) {
    wordSum += readLe32(image + kImageCodeOffset + i);
  }
  writeLe32(c + 53u, wordSum);
  c[64] = sum8(c + 1u, 63u);
  return true;
}

inline size_t buildRomDataPacket(const uint8_t *chunk, size_t chunkLen, uint32_t offset,
                                 uint8_t out[kRomDataWireBytes]) {
  if (!chunk || chunkLen == 0 || chunkLen > kRomDataChunkBytes) return 0;
  for (size_t i = 0; i < kRomDataWireBytes; ++i) out[i] = 0;
  out[0] = kRegBoot;
  out[1] = kRomCmdData;
  writeBe32(out + 2u, offset);
  writeBe32(out + 6u, static_cast<uint32_t>(chunkLen));
  for (size_t i = 0; i < chunkLen; ++i) out[10u + i] = chunk[i];
  return kRomDataWireBytes;
}

// ---- Runtime command builder ----
// Bus write after stripping the Android service prefix (aa 42).
// [reg=0x4c, 0x32, 0x00, 0x4e, 0x31, 0x80, 0x38, cmd, 0x01, val, sum8(bytes 3..9), zeros...]
inline void buildRuntimeCommand(uint8_t cmd, uint8_t value, uint8_t out[kCommandWireBytes]) {
  for (unsigned i = 0; i < kCommandWireBytes; ++i) out[i] = 0;
  out[0] = kRegRuntime;
  out[1] = 0x32u;
  out[2] = 0x00u;
  out[3] = 0x4eu;
  out[4] = 0x31u;
  out[5] = 0x80u;
  out[6] = 0x38u;
  out[7] = cmd;
  out[8] = 0x01u;
  out[9] = value;
  out[10] = sum8(out + 3u, 7u);
}

struct ControlCommand {
  uint8_t cmd = 0;
  uint8_t value = 0;
};

inline bool validRuntimeCommand(uint8_t cmd, uint8_t value) {
  switch (cmd) {
    case kCmdQueryAttach:
    case kCmdKeyboardPower: return value == 1;
    case kCmdTouchpadEnable: return value <= 1;
    case kCmdIndicator: return value == 0xfd || value == 0xfc || value == 0xf7 || value == 0xf3;
    case kCmdBacklight: return value <= 100;
    default: return false;
  }
}

// Optional accessory features must be selected by the caller.
//   1. Keyboard power on (0x25 = 1)
//   2. Caps Lock indicator (0x2e = 0xfd / 0xfc)
//   3. Touchpad enable (0x21 = touchpad, skipped if touchpad == 2)
//   4. Optional Mic Mute indicator off (0x2e = 0xf3)
//   5. Backlight level (0x23 = 0..100, skipped if backlight > 100)
inline unsigned buildAttachCommands(bool capsOn, uint32_t touchpad, uint32_t backlight,
                                    ControlCommand out[5], bool micLight = false) {
  unsigned n = 0;
  out[n++] = ControlCommand{kCmdKeyboardPower, 1u};
  out[n++] = ControlCommand{kCmdCapsLed, static_cast<uint8_t>(capsOn ? 0xfdu : 0xfcu)};
  if (touchpad <= 1u) {
    out[n++] = ControlCommand{kCmdTouchpadEnable, static_cast<uint8_t>(touchpad & 0xffu)};
  }
  if (micLight) out[n++] = ControlCommand{kCmdMicLed, 0xf3u};
  if (backlight <= 100u) {
    out[n++] = ControlCommand{kCmdBacklight, static_cast<uint8_t>(backlight)};
  }
  return n;
}

// ---- Decoded reports ----
struct KeyboardReport {
  uint8_t modifiers = 0;
  uint8_t keys[6] = {};
};

struct ConsumerReport {
  uint16_t usage = 0;
  uint16_t secondUsage = 0; // WN8012 supplies two words. The stock HID sink exposes one.
};

struct MouseReport {
  uint8_t buttons = 0;
  int16_t dx = 0;
  int16_t dy = 0;
  int16_t wheel = 0;
};

struct TouchpadFinger {
  bool tip = false;
  bool inRange = false;
  bool valid = false;
  uint8_t id = 0;
  uint16_t x = 0;
  uint16_t y = 0;
};

struct TouchpadReport {
  uint8_t buttons = 0;
  uint8_t count = 0;
  TouchpadFinger fingers[3] = {};
};

enum class Attachment : uint8_t { unknown, ready, removed, pogoFault, transportFault, overCurrent, rejected };
enum class BridgeStatus : uint8_t {
  success = 0, unsupported = 1, disconnected = 2, busy = 3, sendFailed = 4
};
enum class ReplyKind : uint8_t { bridge, effect };
struct ControlReply {
  ReplyKind kind{};
  uint8_t cmd = 0, value = 0;
};

struct VendorEvent {
  uint8_t kind = 0;
  uint8_t len = 0;
  uint8_t ackCmd = 0;
  uint8_t ackStatus = 0;
  bool hasAttach = false;
  bool attached = false;
  bool isAck = false;
  bool sumOk = false;
  Attachment attachment = Attachment::unknown;
  uint8_t status = 0;
  uint8_t replyCount = 0;
  ControlReply replies[kMaxReports]{};
};

struct FrameInput {
  uint8_t order[kMaxReports]{}, inputCount = 0;
  bool mixedPointers = false;
  bool hasKeyboard = false;
  bool hasConsumer = false;
  bool hasMouse = false;
  bool hasTouchpad = false;
  bool hasContinuation = false;
  TouchpadReport continuation{};
  bool errorRollOver = false;
  KeyboardReport keyboard{};
  ConsumerReport consumer{};
  MouseReport mouse{};
  TouchpadReport touchpad{};
  bool activeReport() const {
    return (hasKeyboard && !errorRollOver) || hasConsumer || hasTouchpad || hasMouse;
  }
  bool activity() const {
    if (hasKeyboard && !errorRollOver) {
      if (keyboard.modifiers) return true;
      for (auto key : keyboard.keys) if (key) return true;
    }
    if (hasConsumer && (consumer.usage || consumer.secondUsage)) return true;
    if (hasMouse && (mouse.buttons || mouse.dx || mouse.dy || mouse.wheel)) return true;
    if (hasTouchpad) {
      if (touchpad.buttons) return true;
      for (const auto &f : touchpad.fingers) if (f.tip) return true;
    }
    return false;
  }
};

struct FrameResult : FrameInput {
  bool validHeader = false;
  bool frameSumOk = false;
  bool idleMarker = false;
  bool readAgain = false;
  uint8_t seq = 0;
  uint8_t frameType = 0;
  bool hasVendor = false;
  bool malformed = false;
  uint8_t reports = 0, extra = 0;
  FrameInput following[kMaxReports-1]{};
  VendorEvent vendor{};
  uint8_t truncatedReports = 0;
  uint8_t unknownReports = 0;

  // No prefix of a damaged frame may reach HID or change the link.
  bool usable() const {
    return validHeader && (frameSumOk || idleMarker) && !malformed && !truncatedReports &&
           !unknownReports && (!hasVendor || vendor.sumOk);
  }
  FrameInput &part(unsigned i) { return i ? following[i-1] : static_cast<FrameInput &>(*this); }
  bool anyInput() const {
    if (activeReport()) return true;
    for (unsigned n=0; n<extra; ++n) if (following[n].activeReport()) return true;
    return false;
  }
  bool anyActivity() const {
    if (activity()) return true;
    for (unsigned n=0; n<extra; ++n) if (following[n].activity()) return true;
    return false;
  }
};

inline bool isKnownFrameType(uint8_t t) {
  return t == 0x00u || t == 0x39u || t == 0x4au || t == 0x5bu || t == 0x6cu;
}

inline unsigned reportSize(uint8_t id, unsigned /*remaining*/) {
  switch (id) {
  case kReportMouse: return 8u;
  case kReportKeyboard: return 9u;
  case kReportConsumer: return 5u;
  case kReportTouchpad: return kTouchpadBytes;
  case kReportVendor16: return 16u;
  case kReportVendor32: return 32u;
  case kReportVendorTail24:
  case kReportVendorTail26: return kReportAreaBytes;
  default: return 0u;
  }
}

inline bool isErrorRollOverReport(const uint8_t *keys) {
  for (unsigned i = 0; i < 6u; ++i)
    if (keys[i] >= 1u && keys[i] <= 3u) return true;  // rollover, POSTFail, ErrorUndefined
  return false;
}

// Control reports reaching the Nano service begin at their report ID.
// Do not shift offsets by the Android socket prefix or the kernel's p+2
// pointer used by its internal attachment observer.
inline bool parseVendor(VendorEvent &v, const uint8_t *p, unsigned sz) {
  if (!p || sz < 7u || (p[0] != kReportVendor16 && p[0] != kReportVendor32 &&
      p[0] != kReportVendorTail24 && p[0] != kReportVendorTail26) ||
      sz != reportSize(p[0],sz) || p[3] != 0x80u || (p[1] != 0x30u && p[1] != 0x31u)) return false;
  const uint8_t op = p[4], length = p[5];
  const unsigned end = 6u + length;
  if (end >= sz || sum8(p, end) != p[end]) return false;
  // Other version and status channels can share the transfer. They cannot
  // confirm a command or impersonate a keyboard connection.
  if (p[2] != 0x38u && !(p[1] == 0x30 && (p[2] == 0x18 || p[2] == 0x39 || p[2] == 0x40)))
    return false;
  if (!v.sumOk) { v.kind = op; v.len = length; }
  if (p[1] != 0x31) { v.sumOk = true; return true; }
  if (op == kVendorAttach) {
    if (p[0] != kReportVendor32 || length != 13 || v.attachment != Attachment::unknown) return false;
    if (p[6] != 1 || p[7] || p[8] != 0xff || p[18] > 1) {
      v.attachment = Attachment::rejected;
      v.sumOk = true;
      return true;
    }
    v.status = p[9];
    v.hasAttach = true;
    const uint8_t bits = p[9] & 0x63u;
    if (p[18]) v.attachment = Attachment::overCurrent;
    else if (bits == 0x23u) v.attachment = Attachment::ready;
    else if (bits == 0x43u) v.attachment = Attachment::pogoFault;
    else if ((bits & 3u) == 1u) v.attachment = Attachment::transportFault;
    else v.attachment = Attachment::removed;
    v.attached = v.attachment == Attachment::ready;
  } else if (op == kVendorAck) {
    if (p[0] != kReportVendor16 || length != 2u || v.replyCount >= kMaxReports) return false;
    v.isAck = true;
    v.ackCmd = p[6];
    v.ackStatus = p[7];
    v.replies[v.replyCount++] = {ReplyKind::bridge, p[6], p[7]};
  } else if (op == kCmdTouchpadEnable || op == kCmdBacklight ||
             op == kCmdIndicator || op == kCmdKeyboardPower) {
    if (p[0] != kReportVendor16 || length != 1u || v.replyCount >= kMaxReports) return false;
    v.replies[v.replyCount++] = {ReplyKind::effect, op, p[6]};
  }
  v.sumOk = true;
  return true;
}

inline unsigned reportCount(uint8_t type) {
  switch (type) {
    case 0x39: return 1;
    case 0x4a: return 2;
    case 0x5b: return 3;
    case 0x6c: return 4;
    default: return 0;
  }
}

// Decode a whole fixed-length transfer before dispatch. Repeated input
// reports (e.g. press followed by release) retain their order. A frame
// carrying both relative and absolute reports still selects a single sink.
inline FrameResult parseFrame(const uint8_t *frame, const KeyboardReport *prevKeyboard,
                               size_t length = kFrameBytes) {
  FrameResult r;
  if (!frame || length != kFrameBytes || (frame[0] & 0x7fu) != kFrameMagic) return r;
  r.seq = frame[1];
  r.frameType = frame[2];
  if (!isKnownFrameType(r.frameType)) return r;
  r.validHeader = true;
  r.frameSumOk = (sum8(frame + 2u, 65u) == frame[67]);
  if (!r.frameType) {
    // O81 V209 uses a separate idle buffer (00 00 33, zero tail).
    // Neither an empty report nor a stray byte can authorize HID input.
    r.idleMarker = frame[3] == 0 && frame[4] == 0x33;
    if (frame[3] || (!r.idleMarker && frame[4])) r.malformed = true;
    for (unsigned i = 5; i < kFrameBytes; ++i) if (frame[i]) r.malformed = true;
    return r;
  }
  if (!r.frameSumOk) return r;
  const unsigned expected = reportCount(r.frameType);
  unsigned pos = 3u;
  bool relative = false, absolute = false;
  FrameInput *f = &r;
  KeyboardReport held = prevKeyboard ? *prevKeyboard : KeyboardReport{};
  while (pos < kFrameBytes-1) {
    const uint8_t id = frame[pos];
    if (id == kReportEnd) break;
    const unsigned remaining = kFrameBytes - 1u - pos;
    const unsigned sz = reportSize(id, remaining);
    if (sz == 0u) { ++r.unknownReports; break; }
    if (sz > remaining) { ++r.truncatedReports; break; }
    if (r.reports == kMaxReports) { r.malformed = true; break; }
    ++r.reports;
    const uint8_t *p = frame + pos;
    if ((id == kReportKeyboard && f->hasKeyboard) || (id == kReportConsumer && f->hasConsumer) ||
        (id == kReportMouse && f->hasMouse) || (id == kReportTouchpad && f->hasTouchpad)) {
      if (r.extra >= kMaxReports-1) { r.malformed = true; break; }
      f = &r.following[r.extra++];
    }
    if (id == kReportKeyboard || id == kReportConsumer || id == kReportMouse || id == kReportTouchpad)
      f->order[f->inputCount++] = id;
    if (id == kReportKeyboard) {
      f->hasKeyboard = true;
      if (isErrorRollOverReport(p + 3u)) {
        f->errorRollOver = true;
        f->keyboard = held;
      } else {
        f->keyboard.modifiers = p[1];
        for (unsigned k = 0; k < 6u; ++k) {
          if (p[3u+k] > 0xa4u) r.malformed = true;
          f->keyboard.keys[k] = p[3u+k];
        }
        held = f->keyboard;
      }
    } else if (id == kReportConsumer) {
      f->hasConsumer = true;
      f->consumer.usage = readLe16(p + 1u);
      f->consumer.secondUsage = readLe16(p + 3u);
      if (f->consumer.usage > 0x380u || f->consumer.secondUsage > 0x380u) r.malformed = true;
    } else if (id == kReportMouse) {
      relative = true;
      f->hasMouse = true;
      f->mouse.buttons = p[1] & 0x1fu;
      f->mouse.dx = static_cast<int16_t>(readLe16(p + 2u));
      f->mouse.dy = static_cast<int16_t>(readLe16(p + 4u));
      f->mouse.wheel = static_cast<int16_t>(readLe16(p + 6u));
    } else if (id == kReportTouchpad) {
      absolute = true;
      TouchpadReport &tp = f->touchpad;
      f->hasTouchpad = true;
      tp.buttons = p[1] & 3u;
      tp.count = p[20];
      if (tp.count > 3u) r.malformed = true;
      uint32_t ids = 0;
      for (unsigned j=0; j<3; ++j) {
        const auto *slot = p + 2u + j*kContactBytes;
        const uint8_t flags = slot[0];
        const uint16_t x = readLe16(slot+2);
        const uint16_t y = readLe16(slot+4);
        // Unused lift slots can contain old coordinates. Never turn an
        // out-of-range active sample into a click on a clamped edge.
        // WN8012 stores ID in the high nibble, V209 expands it to one
        // byte (file offsets 0x87de, 0x11f5c respectively).
        if (j < tp.count) {
          if (slot[1] > 15u || (ids & (1u << slot[1]))) r.malformed = true;
          else ids |= 1u << slot[1];
        }
        if ((flags & 1u) && (!(flags & 2u) || j >= tp.count || x > kTouchpadMaxX || y > kTouchpadMaxY))
          r.malformed = true;
        tp.fingers[j] = {(flags & 1u) != 0, (flags & 2u) != 0, (flags & 4u) != 0, slot[1], x, y};
      }
    } else if (!parseVendor(r.vendor,p,sz)) {
      r.malformed = true;
    } else {
      r.hasVendor = true;
    }
    pos += sz;
  }
  if (r.reports != expected) r.malformed = true;
  if (relative && absolute) for (unsigned n=0; n<=r.extra; ++n) r.part(n).mixedPointers = true;
  // V209 clears the transfer before assembling it. Do not accept data
  // hidden behind an early end marker or a legacy 27-byte contact stride.
  for (; pos < kFrameBytes-1; ++pos) if (frame[pos]) r.malformed = true;
  r.readAgain = r.usable() && r.reports;
  return r;
}

// ---- Relative pointer synthesizer from absolute touchpad reports ----
struct PointerDelta {
  bool valid = false;
  uint8_t buttons = 0;
  int16_t dx = 0;
  int16_t dy = 0;
  int8_t wheel = 0;
  int8_t pan = 0;
};

class TouchpadPointer {
 public:
  void reset() {
    havePrev_ = false;
    prevId_ = 0;
    prevX_ = 0;
    prevY_ = 0;
  }

  PointerDelta update(const TouchpadReport &tp) {
    PointerDelta out;
    out.buttons = tp.buttons & 0x07u;
    const TouchpadFinger *active = nullptr;
    for (unsigned i = 0; i < tp.count && i < 3u; ++i) {
      if (tp.fingers[i].tip && tp.fingers[i].valid) {
        active = &tp.fingers[i];
        break;
      }
    }
    if (!active) {
      havePrev_ = false;
      out.valid = true;
      return out;
    }
    if (havePrev_ && active->id == prevId_) {
      int32_t dx = static_cast<int32_t>(active->x) - static_cast<int32_t>(prevX_);
      int32_t dy = static_cast<int32_t>(active->y) - static_cast<int32_t>(prevY_);
      if (dx > 256) dx = 256;
      if (dx < -256) dx = -256;
      if (dy > 256) dy = 256;
      if (dy < -256) dy = -256;
      out.dx = static_cast<int16_t>(dx);
      out.dy = static_cast<int16_t>(dy);
    }
    prevId_ = active->id;
    prevX_ = active->x;
    prevY_ = active->y;
    havePrev_ = true;
    out.valid = true;
    return out;
  }

 private:
  bool havePrev_ = false;
  uint8_t prevId_ = 0;
  uint16_t prevX_ = 0;
  uint16_t prevY_ = 0;
};

// ---- Hall sensor debounce state machine (active-low GPIO99 lid / GPIO100 table) ----
struct HallDebounce {
  bool initialized = false;
  bool closed = false;
  bool candidate = false;
  uint32_t stableCount = 0;
  uint32_t requiredSamples = 2u;
  bool readable = false;

  // Raw GPIO reads can return all ones with an unavailable TLMM bank.
  // Break a partly confirmed edge and never turn that into an open lid.
  bool observe(uint32_t word) {
    const bool wasReadable = readable;
    if (word == UINT32_MAX) {
      candidate = closed;
      stableCount = 0;
      readable = false;
      return wasReadable;
    }
    const bool high = (word & kTlmmIoInBit) != 0;
    const bool changed = update(high);
    if (changed || closed == !high) readable = true;
    return changed || readable != wasReadable;
  }

  // Raw high means open for an active-low Hall. A one-sample threshold
  // takes the edge immediately, including the first candidate after a gap.
  bool update(bool rawLevelHigh) {
    const bool sampleClosed = !rawLevelHigh;
    const uint32_t threshold = requiredSamples ? requiredSamples : 1u;
    if (!initialized) {
      initialized = true;
      closed = candidate = sampleClosed;
      stableCount = threshold;
      return true;
    }
    if (sampleClosed == closed) {
      candidate = closed;
      stableCount = threshold;
      return false;
    }
    if (sampleClosed != candidate) {
      candidate = sampleClosed;
      stableCount = 1u;
    } else if (stableCount < threshold) {
      ++stableCount;
    }
    if (stableCount < threshold) return false;
    closed = candidate;
    return true;
  }
};

// ---- Fail-safe poll / backoff planner ----
// When no physical keyboard is attached or the MCU never ACKs, the planner backs off
// to parked mode (zero polling wakeups, zero error spam).
enum class LinkState : uint8_t {
  disabled = 0,
  probing,
  absentParked,   // No physical keyboard detected — zero polling wakeups, zero spam.
  detachedIdle,   // MCU alive, cover detached.
  attachedIdle,   // Cover attached, no recent input.
  attachedActive, // Cover attached, reports flowing.
  sleeping,       // System in s2idle.
  recovering,
  waitingFirmware,
};

struct PollPlan {
  static constexpr uint32_t kActiveMs = 4u;
  static constexpr uint32_t kActiveHoldMs = 350u;
  static constexpr uint32_t kIdleMs = 30u;
  static constexpr uint32_t kDetachedMs = 200u;
  static constexpr uint32_t kMaxProbeErrors = 3u;
  static constexpr unsigned kMaxReadAgainDrain = 8u;

  LinkState state = LinkState::disabled;
  uint32_t consecutiveProbeErrors = 0;
  uint32_t lastInputMs = 0;
  bool hasLastInput = false;
  bool absentLogged = false;

  void reset(bool enabled) {
    state = enabled ? LinkState::probing : LinkState::disabled;
    consecutiveProbeErrors = 0;
    lastInputMs = 0;
    hasLastInput = false;
    absentLogged = false;
  }

  // Returns true only on the single transition to absentParked so caller logs once.
  bool noteProbeFailure() {
    if (state == LinkState::absentParked || state == LinkState::disabled) return false;
    if (++consecutiveProbeErrors >= kMaxProbeErrors) {
      state = LinkState::absentParked;
      hasLastInput = false;
      if (!absentLogged) {
        absentLogged = true;
        return true;
      }
    }
    return false;
  }

  void noteMcuAlive(bool attached, bool hadInput, uint32_t nowMs = 0u) {
    consecutiveProbeErrors = 0;
    refreshActivity(attached, hadInput, nowMs);
  }

  void refreshActivity(bool attached, bool hadInput, uint32_t nowMs) {
    if (!attached) {
      hasLastInput = false;
      state = LinkState::detachedIdle;
    } else if (hadInput) {
      lastInputMs = nowMs;
      hasLastInput = true;
      state = LinkState::attachedActive;
    } else if (hasLastInput && (nowMs - lastInputMs) < kActiveHoldMs) {
      state = LinkState::attachedActive;
    } else {
      hasLastInput = false;
      state = LinkState::attachedIdle;
    }
  }

  void noteSleep(bool sleep) {
    if (sleep) {
      hasLastInput = false;
      state = LinkState::sleeping;
    } else if (state == LinkState::sleeping) {
      state = absentLogged ? LinkState::absentParked : LinkState::probing;
    }
  }

  // Returns 0 when no periodic polling wakeup should be scheduled (disabled/absent/sleeping).
  uint32_t nextPollMs() const {
    switch (state) {
    case LinkState::attachedActive: return kActiveMs;
    case LinkState::attachedIdle: return kIdleMs;
    case LinkState::detachedIdle: return kDetachedMs;
    case LinkState::probing: return kDetachedMs;
    case LinkState::recovering:
    case LinkState::waitingFirmware: return 0u;  // explicit retry deadline or firmware notification
    case LinkState::disabled:
    case LinkState::absentParked:
    case LinkState::sleeping: return 0u;
    }
    return 0u;
  }

  bool shouldEmitErrorLog() const {
    return state != LinkState::absentParked && state != LinkState::disabled &&
           consecutiveProbeErrors < kMaxProbeErrors;
  }
};

// ---- TLMM / GENI I2C IRQ constants (qupv3_se3_i2c @ 0x00a8c000, gpio116 irq_pin) ----
constexpr uint32_t kGeniIrqStatusOffset = 0x610u;
constexpr uint32_t kGeniIrqEnableSetOffset = 0x614u;
constexpr uint32_t kGeniIrqClearOffset = 0x618u;
constexpr uint32_t kTlmmIntrEnableBit = (1u << 0);
constexpr uint32_t kTlmmIntrRawStatusEnableBit = (1u << 4);

constexpr uint8_t kLedCapsOn = 0xfdu;
constexpr uint8_t kLedCapsOff = 0xfcu;
constexpr uint8_t kLedMicOn = 0xf7u;
constexpr uint8_t kLedMicOff = 0xf3u;

// ---- Cover HID report packers (Report ID 0x05 keyboard, 0x06 consumer) ----
inline void packCoverKeyboardReport(const KeyboardReport &kb, uint8_t out[9]) {
  out[0] = kReportKeyboard;
  out[1] = kb.modifiers;
  out[2] = 0u;
  for (unsigned i = 0; i < 6u; ++i) out[3u + i] = kb.keys[i];
}

inline void packCoverConsumerReport(const ConsumerReport &c, uint8_t out[5]) {
  out[0] = kReportConsumer;
  writeLe16(out + 1, c.usage);
  writeLe16(out + 3, c.secondUsage);
}

// Tracks currently pressed keyboard keys, consumer usage, and mouse buttons so
// s2idle sleep and cover detach cleanly emit release reports with zero stuck keys.
struct KeyStateTracker {
  KeyboardReport keyboard{};
  ConsumerReport consumer{};
  uint8_t mouseButtons = 0;
  bool dirty = false;

  bool hasHeldInput() const {
    if (keyboard.modifiers || consumer.usage || consumer.secondUsage || mouseButtons) return true;
    for (unsigned i = 0; i < 6u; ++i) {
      if (keyboard.keys[i] != 0) return true;
    }
    return false;
  }

  void onKeyboard(const KeyboardReport &r) {
    keyboard = r;
    dirty = true;
  }

  void onConsumer(const ConsumerReport &r) {
    consumer = r;
    dirty = true;
  }

  void onMouse(const MouseReport &r) {
    mouseButtons = r.buttons;
    dirty = true;
  }

  // Returns true if any non-zero input was held and released.
  bool buildReleaseReports(uint8_t kbOut[9], uint8_t consumerOut[5]) {
    const bool wasHeld = hasHeldInput();
    keyboard = KeyboardReport{};
    consumer = ConsumerReport{};
    mouseButtons = 0;
    dirty = false;
    packCoverKeyboardReport(keyboard, kbOut);
    packCoverConsumerReport(consumer, consumerOut);
    return wasHeld;
  }
};

// ---- Clean-room MTCompactV7 (report 0x31) contact frame assembler ----
// Maps muyu touchpad geometry (X: 0..3199, Y: 0..2135) into AppleTopCaseDriverV2
// Family ID 110 MTCompactV7 signed 13-bit coordinates with Y inversion, palm
// lifting, 1..8 finger PTP hybrid staging, stable slot IDs 1..15, jump retirement
// after > 60 ms pauses, and 4-byte empty convergence frame on last contact lift.
constexpr uint8_t kMtReportId = 0x31u;
constexpr unsigned kMtSlots = 15u;
constexpr unsigned kMtMaxFingers = 8u;
constexpr unsigned kMtMaxReportBytes = 144u;
constexpr unsigned kMtMaxOutFrames = 3u;
constexpr int32_t kMtJumpCounts = 300;
constexpr uint32_t kMtStageTimeoutMs = 8u;
constexpr uint32_t kMtPointerGapMs = 60u;

struct MtFinger {
  uint8_t contactId = 0;
  uint16_t x = 0;
  uint16_t y = 0;
};

struct MtSlot {
  bool active = false;
  bool touching = false;
  uint8_t contactId = 0;
  uint16_t x = 0;
  uint16_t y = 0;
};

struct MtBatch {
  unsigned count = 0;
  uint32_t length[kMtMaxOutFrames] = {};
  uint8_t data[kMtMaxOutFrames][kMtMaxReportBytes] = {};
};

class MtTracker {
 public:
  bool keepLoneContact = true;
  uint32_t reports = 0;
  uint32_t sent = 0;
  uint32_t restarts = 0;
  uint32_t palmsLifted = 0;

  void reset() { *this = MtTracker{}; }

  // Scales a raw muyu touchpad report into MTCompactV7 contact frame(s).
  unsigned processTouchpad(const TouchpadReport &raw, uint32_t nowMs, MtBatch &out) {
    out.count = 0;
    ++reports;

    // Count touching contacts for lone-contact unconfident finger preservation.
    unsigned touching = 0;
    for (unsigned i = 0; i < 3u; ++i) {
      if (raw.fingers[i].tip) ++touching;
    }

    MtFinger pkt[3] = {};
    uint8_t pktCount = 0;
    for (unsigned i = 0; i < 3u; ++i) {
      const TouchpadFinger &f = raw.fingers[i];
      if (!f.tip) continue;
      bool confident = f.valid;
      if (!confident) {
        bool trackedActive = false;
        for (unsigned s = 0; s < kMtSlots; ++s) {
          if (slots_[s].active && slots_[s].touching && slots_[s].contactId == f.id) {
            trackedActive = true;
            break;
          }
        }
        if ((keepLoneContact && touching == 1u) || trackedActive) {
          confident = true;
        } else {
          ++palmsLifted;
          continue;
        }
      }
      uint16_t cx = f.x > kTouchpadMaxX ? kTouchpadMaxX : f.x;
      uint16_t cy = f.y > kTouchpadMaxY ? kTouchpadMaxY : f.y;
      // Invert Y so origin matches Apple trackpad convention (bottom-left -> top-left hinge).
      cy = static_cast<uint16_t>(kTouchpadMaxY - cy);
      stageAdd(pkt, pktCount, f.id, cx, cy);
    }

    const uint8_t rawButtons = raw.buttons;
    const uint8_t count = raw.count;

    // Handle continuation packets for 4..8 finger hybrid PTP reports.
    if (stagedPacketsLeft_ > 0) {
      if (count == 0 && pktCount > 0 && (nowMs - stagedAtMs_) <= kMtStageTimeoutMs) {
        stagedButtons_ = rawButtons; // last physical switch sample owns the click
        for (uint8_t i = 0; i < pktCount; ++i) {
          stageAdd(staged_, stagedCount_, pkt[i].contactId, pkt[i].x, pkt[i].y);
        }
        --stagedPacketsLeft_;
        if (stagedPacketsLeft_ == 0) {
          if (stagedCount_ == stagedExpected_) commitFrame(staged_, stagedCount_, stagedButtons_, nowMs, out);
          else releaseAll(nowMs, out);
          stagedCount_ = 0;
          stagedButtons_ = 0;
        }
        return out.count;
      }
      stagedPacketsLeft_ = 0;
      // Never publish a partial contact group when its continuation was lost.
      stagedCount_ = 0;
      stagedButtons_ = 0;
    }

    if (count == 0 && pktCount > 0) return out.count;

    if (count > 3u && pktCount > 0) {
      const uint8_t capped = count > kMtMaxFingers ? static_cast<uint8_t>(kMtMaxFingers) : count;
      stagedCount_ = 0;
      for (uint8_t i = 0; i < pktCount; ++i) {
        stageAdd(staged_, stagedCount_, pkt[i].contactId, pkt[i].x, pkt[i].y);
      }
      stagedButtons_ = rawButtons;
      stagedAtMs_ = nowMs;
      stagedExpected_ = capped;
      stagedPacketsLeft_ = static_cast<uint8_t>((capped - 1u) / 3u);
      return out.count;
    }

    commitFrame(pkt, pktCount, rawButtons, nowMs, out);
    return out.count;
  }

  // Emits lift frames (state 7) for any active contacts + 4-byte empty convergence frame,
  // clearing all slots and staged packets so no ghost fingers survive sleep or detach.
  unsigned releaseAll(uint32_t nowMs, MtBatch &out) {
    out.count = 0;
    stagedCount_ = 0;
    stagedPacketsLeft_ = 0;
    stagedButtons_ = 0;
    MtFinger empty[1] = {};
    const bool hadActive = (fingersDown_ != 0) || (buttons_ != 0);
    commitFrame(empty, 0, 0, nowMs, out);
    if (!hadActive) out.count = 0;
    return out.count;
  }

  uint8_t activeContacts() const { return fingersDown_; }
  bool buttonDown() const { return buttons_ != 0; }
  bool staged() const { return stagedPacketsLeft_ != 0; }
  bool expired(uint32_t now) const { return staged() && now - stagedAtMs_ > kMtStageTimeoutMs; }

 private:
  MtSlot slots_[kMtSlots] = {};
  MtFinger staged_[kMtMaxFingers] = {};
  uint8_t stagedCount_ = 0, stagedExpected_ = 0;
  uint8_t stagedPacketsLeft_ = 0;
  uint8_t stagedButtons_ = 0;
  uint32_t stagedAtMs_ = 0;
  uint8_t buttons_ = 0;
  uint8_t fingersDown_ = 0;
  bool tsStarted_ = false;
  uint16_t retiredLast_ = 0;
  uint32_t atMs_ = 0;
  uint32_t lastTs21_ = 0;

  static void stageAdd(MtFinger *list, uint8_t &count, uint8_t id, uint16_t x, uint16_t y) {
    for (uint8_t i = 0; i < count; ++i) {
      if (list[i].contactId == id) {
        list[i].x = x;
        list[i].y = y;
        return;
      }
    }
    if (count < kMtMaxFingers) {
      list[count].contactId = id;
      list[count].x = x;
      list[count].y = y;
      ++count;
    }
  }

  uint32_t nextTs21(uint32_t targetMs) {
    if (!tsStarted_) {
      tsStarted_ = true;
      lastTs21_ = targetMs;
    } else if (static_cast<int32_t>(targetMs - lastTs21_) <= 0) {
      lastTs21_ += 1u;
    } else {
      lastTs21_ = targetMs;
    }
    return lastTs21_ & 0x1fffffu;
  }

  static void packHeader(uint8_t out[4], uint8_t button, uint32_t ts21) {
    const uint32_t hdr = (uint32_t(button & 1u)) | ((ts21 & 0x1fffffu) << 3);
    out[0] = kMtReportId;
    out[1] = static_cast<uint8_t>(hdr & 0xffu);
    out[2] = static_cast<uint8_t>((hdr >> 8) & 0xffu);
    out[3] = static_cast<uint8_t>((hdr >> 16) & 0xffu);
  }

  static void packContact(uint8_t c[9], uint16_t x, uint16_t y, uint8_t cstate,
                          uint8_t pressure, uint8_t slotId) {
    const uint32_t cx = x > kTouchpadMaxX ? kTouchpadMaxX : x;
    const uint32_t cy = y > kTouchpadMaxY ? kTouchpadMaxY : y;
    // Scale muyu coordinates (0..3199, 0..2135) into MTCompactV7 signed 13-bit surface range.
    const int32_t rawX = static_cast<int32_t>((cx * 4674u + (kTouchpadMaxX / 2u)) / kTouchpadMaxX) - 2337;
    const int32_t rawY = static_cast<int32_t>((cy * 2775u + (kTouchpadMaxY / 2u)) / kTouchpadMaxY) - 2500;
    const uint32_t ux = static_cast<uint32_t>(rawX) & 0x1fffu;
    const uint32_t uy = static_cast<uint32_t>(rawY) & 0x1fffu;
    c[0] = static_cast<uint8_t>(ux & 0xffu);
    c[1] = static_cast<uint8_t>(((ux >> 8) & 0x1fu) | ((uy & 0x07u) << 5));
    c[2] = static_cast<uint8_t>((uy >> 3) & 0xffu);
    c[3] = static_cast<uint8_t>(((uy >> 11) & 0x03u) | (2u << 2) | ((uint32_t(cstate) & 0x07u) << 5));
    if (cstate == 7u) {
      c[4] = 0; c[5] = 0; c[6] = 0; c[7] = 0;
    } else {
      c[4] = 100u; c[5] = 100u; c[6] = 30u; c[7] = pressure;
    }
    // Angle = 4 (none) in bits [7:5], slot ID 1..15 in bits [3:0].
    c[8] = static_cast<uint8_t>((slotId & 0x0fu) | (4u << 5));
  }

  void commitFrame(const MtFinger *fingers, uint8_t nfingers, uint8_t rawButtons,
                   uint32_t frameMs, MtBatch &out) {
    // Land before clicking: when the first scan already has the switch
    // down, the host must see the complete contact set before that edge.
    if (!buttons_ && !fingersDown_ && nfingers && (rawButtons & 3u))
      commitOne(fingers, nfingers, 0u, frameMs, out);
    commitOne(fingers, nfingers, rawButtons, frameMs, out);
  }

  void commitOne(const MtFinger *fingers, uint8_t nfingers, uint8_t rawButtons,
                 uint32_t frameMs, MtBatch &out) {
    const uint8_t button = (rawButtons & 3u) ? 1u : 0u;
    const bool hadFingers = (fingersDown_ != 0);
    const bool paused = hadFingers && ((frameMs - atMs_) > kMtPointerGapMs);
    atMs_ = frameMs;

    uint8_t matchedSlot[kMtSlots] = {};
    uint8_t retiredSlot[kMtSlots] = {};
    int fingerSlot[kMtMaxFingers];
    for (uint8_t i = 0; i < nfingers && i < kMtMaxFingers; ++i) fingerSlot[i] = -1;

    for (uint8_t i = 0; i < nfingers && i < kMtMaxFingers; ++i) {
      for (unsigned s = 0; s < kMtSlots; ++s) {
        if (!slots_[s].active || matchedSlot[s] || retiredSlot[s]) continue;
        if (slots_[s].contactId != fingers[i].contactId) continue;
        const int32_t dx = int32_t(fingers[i].x) - int32_t(slots_[s].x);
        const int32_t dy = int32_t(fingers[i].y) - int32_t(slots_[s].y);
        const int32_t dist = (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);
        if (paused && dist > kMtJumpCounts) {
          retiredSlot[s] = 1u;
          ++restarts;
        } else {
          matchedSlot[s] = 1u;
          fingerSlot[i] = static_cast<int>(s);
        }
        break;
      }
    }
    for (unsigned s = 0; s < kMtSlots; ++s) {
      if (slots_[s].active && !matchedSlot[s]) retiredSlot[s] = 1u;
    }

    uint16_t usedMask = 0;
    for (unsigned s = 0; s < kMtSlots; ++s) {
      if (matchedSlot[s] || retiredSlot[s]) usedMask |= static_cast<uint16_t>(1u << s);
    }

    if (out.count >= kMtMaxOutFrames) return;
    uint8_t *frame = out.data[out.count];
    unsigned nrecords = 0;
    bool hadRetired = false;

    for (unsigned s = 0; s < kMtSlots; ++s) {
      if (!retiredSlot[s]) continue;
      packContact(frame + 4u + 9u * nrecords, slots_[s].x, slots_[s].y, 7u, 0u, static_cast<uint8_t>(s + 1u));
      ++nrecords;
      hadRetired = true;
      slots_[s].active = false;
      slots_[s].touching = false;
    }

    bool primaryAssigned = false;
    for (uint8_t i = 0; i < nfingers && i < kMtMaxFingers; ++i) {
      int slot = fingerSlot[i];
      uint8_t cstate = 4u;
      if (slot < 0) {
        // Avoid reusing a slot lifted on the previous frame unless no other slot is free.
        for (unsigned pass = 0; pass < 2u && slot < 0; ++pass) {
          const uint16_t avoid = static_cast<uint16_t>(usedMask | (pass ? 0u : retiredLast_));
          for (unsigned s = 0; s < kMtSlots; ++s) {
            if ((avoid & static_cast<uint16_t>(1u << s)) == 0) {
              slot = static_cast<int>(s);
              usedMask |= static_cast<uint16_t>(1u << s);
              break;
            }
          }
        }
        if (slot < 0) continue;
        cstate = 3u;
        slots_[slot].active = true;
        slots_[slot].contactId = fingers[i].contactId;
      }
      slots_[slot].touching = true;
      slots_[slot].x = fingers[i].x;
      slots_[slot].y = fingers[i].y;
      const uint8_t pressure = (button && !primaryAssigned) ? 100u : 10u;
      primaryAssigned = true;
      packContact(frame + 4u + 9u * nrecords, fingers[i].x, fingers[i].y, cstate,
                  pressure, static_cast<uint8_t>(slot + 1));
      ++nrecords;
    }

    unsigned activeNow = 0;
    for (unsigned s = 0; s < kMtSlots; ++s) {
      if (slots_[s].active) ++activeNow;
    }
    fingersDown_ = static_cast<uint8_t>(activeNow);

    if (nrecords == 0 && button == buttons_) return;
    buttons_ = button;
    uint16_t retiredMask = 0;
    for (unsigned s = 0; s < kMtSlots; ++s) {
      if (retiredSlot[s]) retiredMask |= static_cast<uint16_t>(1u << s);
    }
    retiredLast_ = retiredMask;

    packHeader(frame, button, nextTs21(frameMs));
    out.length[out.count] = 4u + 9u * nrecords;
    ++out.count;
    ++sent;

    if (hadRetired && activeNow == 0 && button == 0 && out.count < kMtMaxOutFrames) {
      uint8_t *empty = out.data[out.count];
      packHeader(empty, 0u, nextTs21(lastTs21_ + 1u));
      out.length[out.count] = 4u;
      ++out.count;
      ++sent;
      retiredLast_ = 0;
    }
  }
};

// ---- WN8030 RAM firmware upload helper (callback-driven, host-testable) ----
enum class FwUploadStatus : uint8_t {
  ok = 0,
  invalidImage,
  badRomId,
  ioError,
  headerRejected,
  verifyRejected,
  aborted,
};

struct FirmwareUploadOps {
  void *ctx = nullptr;
  bool (*writeBytes)(void *ctx, const uint8_t *data, size_t len) = nullptr;
  bool (*readBootByte)(void *ctx, uint8_t *out) = nullptr;
  bool (*shouldAbort)(void *ctx) = nullptr;
};

inline FwUploadStatus uploadWn8030Firmware(const uint8_t *image, size_t imageLen,
                                           const FirmwareUploadOps &ops) {
  if (!ops.writeBytes || !ops.readBootByte) return FwUploadStatus::ioError;
  const FirmwareHeader hdr = parseFirmwareImage(image, imageLen);
  if (!hdr.valid) return FwUploadStatus::invalidImage;

  auto aborted = [&]() { return ops.shouldAbort && ops.shouldAbort(ops.ctx); };
  auto queryState = [&](uint8_t &stateOut) -> bool {
    uint8_t cmd[2] = {};
    buildRomCmd(kRomCmdState, cmd);
    return ops.writeBytes(ops.ctx, cmd, sizeof(cmd)) && ops.readBootByte(ops.ctx, &stateOut);
  };

  if (aborted()) return FwUploadStatus::aborted;

  uint8_t idCmd[2] = {};
  uint8_t bootId = 0;
  buildRomCmd(kRomCmdId, idCmd);
  if (!ops.writeBytes(ops.ctx, idCmd, sizeof(idCmd)) || !ops.readBootByte(ops.ctx, &bootId)) {
    return FwUploadStatus::ioError;
  }
  if (bootId != kBootIdExpected) return FwUploadStatus::badRomId;

  uint8_t hdrPkt[kRomHeaderWireBytes] = {};
  if (!buildRomHeaderPacket(image, imageLen, hdrPkt)) return FwUploadStatus::invalidImage;
  if (!ops.writeBytes(ops.ctx, hdrPkt, sizeof(hdrPkt))) return FwUploadStatus::ioError;

  uint8_t state = 0;
  if (!queryState(state)) return FwUploadStatus::ioError;
  if (state != kRomStateHeader) return FwUploadStatus::headerRejected;

  uint32_t offset = 0;
  uint8_t dataPkt[kRomDataWireBytes] = {};
  while (offset < hdr.codeSize) {
    if (aborted()) return FwUploadStatus::aborted;
    const uint32_t rem = hdr.codeSize - offset;
    const size_t chunkLen = rem < kRomDataChunkBytes ? rem : kRomDataChunkBytes;
    const size_t pktLen = buildRomDataPacket(image + kImageCodeOffset + offset, chunkLen, offset, dataPkt);
    if (pktLen == 0) return FwUploadStatus::invalidImage;
    if (!ops.writeBytes(ops.ctx, dataPkt, pktLen)) return FwUploadStatus::ioError;
    offset += static_cast<uint32_t>(chunkLen);
  }

  if (aborted()) return FwUploadStatus::aborted;
  uint8_t verifyCmd[2] = {};
  buildRomCmd(kRomCmdVerify, verifyCmd);
  if (!ops.writeBytes(ops.ctx, verifyCmd, sizeof(verifyCmd))) return FwUploadStatus::ioError;
  if (!queryState(state)) return FwUploadStatus::ioError;
  if (state != kRomStateVerified) return FwUploadStatus::verifyRejected;

  if (aborted()) return FwUploadStatus::aborted;
  uint8_t bootCmd[2] = {};
  buildRomCmd(kRomCmdBoot, bootCmd);
  if (!ops.writeBytes(ops.ctx, bootCmd, sizeof(bootCmd))) return FwUploadStatus::ioError;
  return FwUploadStatus::ok;
}

// ---- s2idle suspend/resume recovery coordinator ----
// Parks IRQ (GPIO116) & sleep_pin (GPIO98) on sleep, releases held keys/MT contacts,
// and cleanly re-syncs WN8030 + Hall state on wake without stranding either.
struct SleepResumeState {
  bool sleepPinAsserted = false;
  bool irqArmed = false;
  bool needsResync = false;
  bool wasMcuAlive = false;
  uint32_t sleepCycles = 0;
  uint32_t resyncCount = 0;
  uint32_t stuckKeyReleases = 0;
  uint32_t resetPulses = 0;

  // Returns the TLMM GPIO_IN_OUT value for sleep_pin (GPIO98): 0 = sleep, kTlmmIoOutBit = awake.
  uint32_t sleepPinIoLevel() const { return sleepPinIoOut(sleepPinAsserted); }

  // Returns true if any held keyboard/consumer/touchpad state had to be released.
  bool enterSleep(bool mcuAlive, KeyStateTracker &keys, MtTracker &mt, uint32_t nowMs,
                  uint8_t kbRel[9], uint8_t consRel[5], MtBatch &mtRel, PollPlan &poll) {
    wasMcuAlive = mcuAlive;
    irqArmed = false;
    sleepPinAsserted = true;
    needsResync = mcuAlive;
    ++sleepCycles;
    poll.noteSleep(true);

    const bool hadKeys = keys.buildReleaseReports(kbRel, consRel);
    const unsigned mtFrames = mt.releaseAll(nowMs, mtRel);
    if (hadKeys || mtFrames > 0) {
      ++stuckKeyReleases;
      return true;
    }
    return false;
  }

  // Returns true if the caller must pulse reset_pin (GPIO127) and re-sync WN8030.
  bool exitSleep(bool rawLidHigh, bool rawTableHigh, HallDebounce &lid, HallDebounce &table,
                 PollPlan &poll) {
    sleepPinAsserted = false;
    // Re-anchor Hall debouncers directly to fresh post-wake pin levels so lid/tablet
    // state can never stay stranded across s2idle.
    lid.initialized = false;
    table.initialized = false;
    lid.update(rawLidHigh);
    table.update(rawTableHigh);
    poll.noteSleep(false);
    return needsResync && wasMcuAlive;
  }

  void beginResetPulse() { ++resetPulses; }

  void completeResync(bool ok, PollPlan &poll) {
    needsResync = false;
    if (ok) {
      irqArmed = true;
      ++resyncCount;
      poll.noteMcuAlive(false, false);
    } else {
      irqArmed = false;
      poll.noteProbeFailure();
    }
  }
};

// ---- RPMh VRM power rail state machine (ldob23 1.8 V DVDD before ldob22 3.3 V VDD) ----
// Pure header, callback-driven so host tests verify power sequencing, idempotency, partial-failure
// rollback, and strict zero-touch behavior when muyu-keyboard=0.
constexpr uint32_t kVrmRegVoltage = 0x0u;
constexpr uint32_t kVrmRegEnable = 0x4u;
constexpr uint32_t kVrmRegMode = 0x8u;
constexpr uint32_t kVrmModeHpm = 7u;

struct VrmCmd {
  uint32_t addr = 0;
  uint32_t data = 0;
  uint32_t wait = 1u;
};

enum class PowerRailStatus : uint8_t {
  ok = 0,
  disabled,
  lookupFailed,
  voteFailed,
};

struct KeyboardVrmOps {
  void *ctx = nullptr;
  bool (*resolveRail)(void *ctx, const char *name, uint32_t *addrOut) = nullptr;
  bool (*writeBatch)(void *ctx, const VrmCmd *cmds, unsigned count) = nullptr;
};

struct KeyboardPowerRails {
  static constexpr unsigned kRailCount = 2u;

  bool enabled = false;
  bool resolved = false;
  // powered means that at least one vote might still be held. Only
  // ready() means both rails were positively acknowledged and usable.
  bool powered = false;
  uint32_t onMask = 0, unconfirmed = 0, firstError = 0;
  enum Phase : uint32_t { Lookup = 1, Enable, Rollback, Disable };
  bool ready() const { return onMask == 3u && !unconfirmed; }
  void failed(Phase phase, unsigned rail) {
    if (!firstError) firstError = (uint32_t(phase) << 8) | (rail + 1u);
  }
  uint32_t railAddr[kRailCount] = {};
  uint32_t powerOnCount = 0;
  uint32_t powerOffCount = 0;
  uint32_t voteBatches = 0;
  uint32_t rollbacks = 0;

  static const char *railName(unsigned idx) {
    // Power-up order: DVDD 1.8 V (ldob23) first, then VDD 3.3 V (ldob22).
    return idx == 0u ? kDvddRailName : kVddRailName;
  }

  static uint32_t railMillivolts(unsigned idx) {
    return idx == 0u ? kDvddMillivolts : kVddMillivolts;
  }

  void reset(bool driverEnabled) {
    enabled = driverEnabled;
    resolved = false;
    powered = false;
    onMask = unconfirmed = firstError = 0;
    railAddr[0] = 0u;
    railAddr[1] = 0u;
    powerOnCount = 0u;
    powerOffCount = 0u;
    voteBatches = 0u;
    rollbacks = 0u;
  }

  // Idempotent power-on: skipped completely when disabled (muyu-keyboard=0) or already powered.
  PowerRailStatus powerOn(const KeyboardVrmOps &ops) {
    if (!enabled) return PowerRailStatus::disabled;
    if (ready()) return PowerRailStatus::ok;
    if (powered && powerOff(ops) != PowerRailStatus::ok) return PowerRailStatus::voteFailed;
    if (!ops.resolveRail || !ops.writeBatch) {
      failed(Lookup, 0);
      return PowerRailStatus::lookupFailed;
    }

    if (!resolved) {
      uint32_t addrs[kRailCount] = {};
      for (unsigned i = 0; i < kRailCount; ++i) {
        if (!ops.resolveRail(ops.ctx, railName(i), &addrs[i]) || addrs[i] == 0u) {
          failed(Lookup, i);
          return PowerRailStatus::lookupFailed;
        }
      }
      railAddr[0] = addrs[0];
      railAddr[1] = addrs[1];
      resolved = true;
    }

    for (unsigned i = 0; i < kRailCount; ++i) {
      const VrmCmd batch[3] = {
          {railAddr[i] + kVrmRegMode, kVrmModeHpm, 1u},
          {railAddr[i] + kVrmRegVoltage, railMillivolts(i), 1u},
          {railAddr[i] + kVrmRegEnable, 1u, 1u},
      };
      ++voteBatches;
      if (!ops.writeBatch(ops.ctx, batch, 3u)) {
        // A timed-out batch may have executed its final enable. Try to
        // retract it before the earlier rail, in the normal reverse order.
        failed(Enable, i);
        unconfirmed |= 1u << i;
        powered = true;
        (void)release(ops, Rollback);
        return PowerRailStatus::voteFailed;
      }
      onMask |= 1u << i;
      powered = true;
    }

    ++powerOnCount;
    return PowerRailStatus::ok;
  }

  PowerRailStatus release(const KeyboardVrmOps &ops, Phase phase) {
    if (!enabled || !powered) return PowerRailStatus::ok;
    for (unsigned i = kRailCount; i > 0u; --i) {
      const unsigned rail = i - 1u;
      const uint32_t bit = 1u << rail;
      if (!((onMask | unconfirmed) & bit)) continue;
      const VrmCmd cmd{railAddr[rail] + kVrmRegEnable, 0u, 1u};
      if (phase == Rollback) ++rollbacks;
      if (ops.writeBatch) ++voteBatches;
      if (!ops.writeBatch || !ops.writeBatch(ops.ctx, &cmd, 1u)) {
        failed(phase, rail);
        unconfirmed |= bit;
        // Lower-power rails are still required while the previous off
        // is unconfirmed. Never report successful cleanup on the next call.
        return PowerRailStatus::voteFailed;
      }
      unconfirmed &= ~bit;
      onMask &= ~bit;
    }
    powered = false;
    if (phase == Disable) ++powerOffCount;
    return PowerRailStatus::ok;
  }

  PowerRailStatus powerOff(const KeyboardVrmOps &ops) { return release(ops, Disable); }
};

// ---- Fail-safe bring-up & on-demand firmware upload coordinator ----
enum class BringupOutcome : uint8_t {
  disabled = 0,          // muyu-keyboard=0: zero HW access, zero VRM votes
  absentParked,          // No WN8030 responded; VRM rails powered off cleanly
  romAwaitingFirmware,   // Boot ROM 0xc8 alive, no firmware image staged yet
  fwUploadedAndRunning,  // Boot ROM 0xc8 took firmware image and entered runtime
  fwUploadFailed,        // Boot ROM 0xc8 responded but firmware upload failed
  runtimeAlreadyAlive,   // MCU already running runtime firmware (register 0x4c alive)
  aborted,               // Quit requested during bring-up
};

struct KeyboardBringupOps {
  void *ctx = nullptr;
  bool (*probeBootRom)(void *ctx, uint8_t *bootIdOut) = nullptr;
  bool (*probeRuntime)(void *ctx) = nullptr;
  FwUploadStatus (*uploadFirmware)(void *ctx, const uint8_t *image, size_t len) = nullptr;
  bool (*shouldAbort)(void *ctx) = nullptr;
  void (*delayMs)(void *ctx, uint32_t ms) = nullptr;
};

struct KeyboardBringupResult {
  BringupOutcome outcome = BringupOutcome::disabled;
  PowerRailStatus railStatus = PowerRailStatus::disabled;
  FwUploadStatus uploadStatus = FwUploadStatus::ok;
  uint8_t bootId = 0;
  uint32_t probeErrors = 0;
};

inline KeyboardBringupResult runKeyboardBringup(uint32_t mode,
                                                bool voteRails,
                                                const uint8_t *fwImage,
                                                size_t fwImageLen,
                                                KeyboardPowerRails &rails,
                                                const KeyboardVrmOps &vrmOps,
                                                PollPlan &poll,
                                                const KeyboardBringupOps &ops) {
  KeyboardBringupResult res{};
  const bool enabled = (mode != 0u);
  // The ROM may still be powered while awaiting an on-demand image.
  if (rails.enabled != (enabled && voteRails)) rails.reset(enabled && voteRails);
  poll.reset(enabled);
  if (!enabled) {
    res.outcome = BringupOutcome::disabled;
    res.railStatus = PowerRailStatus::disabled;
    return res;
  }

  auto aborted = [&]() { return ops.shouldAbort && ops.shouldAbort(ops.ctx); };
  if (aborted()) {
    res.outcome = BringupOutcome::aborted;
    return res;
  }

  if (voteRails) {
    res.railStatus = rails.powerOn(vrmOps);
  } else {
    res.railStatus = PowerRailStatus::disabled;
  }

  if (voteRails && res.railStatus != PowerRailStatus::ok) {
    poll.state = LinkState::absentParked;
    poll.absentLogged = true;
    res.outcome = BringupOutcome::absentParked;
    return res;
  }

  bool romAlive = false;
  bool runtimeAlive = false;
  for (uint32_t attempt = 0; attempt < PollPlan::kMaxProbeErrors; ++attempt) {
    if (aborted()) {
      (void)rails.powerOff(vrmOps);
      res.outcome = BringupOutcome::aborted;
      return res;
    }
    uint8_t id = 0;
    if (ops.probeBootRom && ops.probeBootRom(ops.ctx, &id) && id == kBootIdExpected) {
      romAlive = true;
      res.bootId = id;
      break;
    }
    if (ops.probeRuntime && ops.probeRuntime(ops.ctx)) {
      runtimeAlive = true;
      break;
    }
    ++res.probeErrors;
    if (poll.noteProbeFailure()) {
      (void)rails.powerOff(vrmOps);
      res.outcome = BringupOutcome::absentParked;
      return res;
    }
    if (ops.delayMs) ops.delayMs(ops.ctx, 20u);
  }

  if (runtimeAlive) {
    poll.noteMcuAlive(false, false);
    res.outcome = BringupOutcome::runtimeAlreadyAlive;
    return res;
  }

  if (!romAlive) {
    (void)rails.powerOff(vrmOps);
    res.outcome = BringupOutcome::absentParked;
    return res;
  }

  if (!fwImage || fwImageLen == 0u) {
    poll.state = LinkState::waitingFirmware;
    res.outcome = BringupOutcome::romAwaitingFirmware;
    return res;
  }

  if (!ops.uploadFirmware) {
    res.uploadStatus = FwUploadStatus::ioError;
    res.outcome = BringupOutcome::fwUploadFailed;
    return res;
  }

  res.uploadStatus = ops.uploadFirmware(ops.ctx, fwImage, fwImageLen);
  if (res.uploadStatus != FwUploadStatus::ok) {
    if (res.uploadStatus == FwUploadStatus::aborted) {
      (void)rails.powerOff(vrmOps);
      res.outcome = BringupOutcome::aborted;
    } else {
      res.outcome = BringupOutcome::fwUploadFailed;
    }
    return res;
  }

  // A successful Boot command only means that the bootloader accepted the write.
  for (uint32_t i = 0; i < PollPlan::kMaxProbeErrors; ++i) {
    if (ops.delayMs) ops.delayMs(ops.ctx, i == 0 ? 50u : 20u);
    if (aborted()) {
      (void)rails.powerOff(vrmOps);
      res.outcome = BringupOutcome::aborted;
      return res;
    }
    if (ops.probeRuntime && ops.probeRuntime(ops.ctx)) {
      poll.noteMcuAlive(false, false);
      res.outcome = BringupOutcome::fwUploadedAndRunning;
      return res;
    }
    ++res.probeErrors;
    poll.noteProbeFailure();
  }
  res.uploadStatus = FwUploadStatus::ioError;
  res.outcome = BringupOutcome::fwUploadFailed;
  return res;
}

}  // namespace muyukb

#endif  // MUYU_KEYBOARD_WN8030_PROTOCOL_H
