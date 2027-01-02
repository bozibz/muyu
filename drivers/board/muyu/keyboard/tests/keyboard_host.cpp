// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 xiaomipad7pro-macos contributors.
//
// Host ASan+UBSan unit tests for MuyuKeyboard (DTB constants, BitI2c,
// WN8030 frame parser/command builders, touchpad pointer, Hall debounce,
// fail-safe PollPlan, and HID descriptors).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "KeyboardBoardMuyu.h"
#include "BitI2c.h"
#include "CmdDb.h"
#include "HidDescriptors.h"
#include "KeyboardRuntime.h"

using namespace muyukb;

static int gFailures = 0;
#define CHECK(expr)                                                                 \
  do {                                                                              \
    if (!(expr)) {                                                                  \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);               \
      ++gFailures;                                                                  \
    }                                                                               \
  } while (0)

static void sealO81TestHeader(uint8_t *image) {
  uint8_t *h = image + kImageHeaderOffset;
  memcpy(h, "NANO IC", 7u);
  writeLe16(h + 7u, 0x8030u);
  writeLe32(h + 25u, 0x32061260u);
  memcpy(h + 31u, "XM_O81_", 7u);
  h[63] = sum8(h, 63u);
}

struct FakeI2cBus {
  bool sdaOutHigh = true;
  bool sclOutHigh = true;
  bool slavePullSdaLow = false;
  bool slaveHoldSclLow = false;
  unsigned stretchLeft = 0;
  bool busStuckLow = false;
  unsigned clockPulses = 0;
  bool prevScl = true;
  bool ackAddr = true;
  bool ackData = true;

  // Simple byte-level I2C slave responder for protocol test
  uint8_t rxBuf[64] = {};
  size_t rxLen = 0;
  uint8_t txBuf[64] = {};
  size_t txLen = 0;
  size_t txPos = 0;
  bool inFrame = false;
  bool isRead = false;
  uint8_t curByte = 0;
  int bitIdx = 0;
  bool bytePhaseAck = false;
  bool addrPhase = true;
  bool ackThisBit = false;
  bool slaveDriving = false;

  void onLineChange() {
    const bool sda = lineSda();
    const bool scl = lineScl();
    if (scl && !prevScl) {
      ++clockPulses;
      if (inFrame) {
        if (!bytePhaseAck) {
          if (!isRead) {
            curByte = static_cast<uint8_t>((curByte << 1) | (sda ? 1u : 0u));
            if (++bitIdx == 8) {
              bytePhaseAck = true;
              if (addrPhase) {
                isRead = (curByte & 1u) != 0;
                ackThisBit = ackAddr;
                if (isRead) txPos = 0;
              } else {
                if (rxLen < sizeof(rxBuf)) rxBuf[rxLen++] = curByte;
                ackThisBit = ackData;
              }
              curByte = 0;
              bitIdx = 0;
            }
          } else {
            if (++bitIdx == 8) {
              bytePhaseAck = true;
              bitIdx = 0;
            }
          }
        } else {
          // ACK bit sampled
          bytePhaseAck = false;
          if (addrPhase) {
            addrPhase = false;
          }
        }
      }
    }
    prevScl = scl;
  }

  bool lineSda() const {
    if (busStuckLow) return false;
    if (slavePullSdaLow) return false;
    return sdaOutHigh;
  }

  bool lineScl() const {
    if (slaveHoldSclLow) return false;
    return sclOutHigh;
  }
};

static void fakeSda(void *ctx, bool release) {
  auto *b = static_cast<FakeI2cBus *>(ctx);
  const bool oldSda = b->lineSda();
  b->sdaOutHigh = release;
  const bool newSda = b->lineSda();
  if (b->lineScl() && oldSda && !newSda) {
    // START / repeated START
    b->inFrame = true;
    b->addrPhase = true;
    b->isRead = false;
    b->bytePhaseAck = false;
    b->bitIdx = 0;
    b->curByte = 0;
    b->slavePullSdaLow = false;
  } else if (b->lineScl() && !oldSda && newSda) {
    // STOP
    b->inFrame = false;
    b->slavePullSdaLow = false;
  }
}

static void fakeScl(void *ctx, bool release) {
  auto *b = static_cast<FakeI2cBus *>(ctx);
  if (release && b->stretchLeft > 0) {
    --b->stretchLeft;
    b->slaveHoldSclLow = true;
  } else if (release) {
    b->slaveHoldSclLow = false;
  }
  b->sclOutHigh = release;
  if (!release) {
    // Falling edge: drive ACK or read bit
    b->slavePullSdaLow = false;
    if (b->inFrame && b->bytePhaseAck && (!b->isRead || b->addrPhase)) {
      b->slavePullSdaLow = b->ackThisBit;
    } else if (b->inFrame && b->isRead && !b->bytePhaseAck) {
      const uint8_t byte = (b->txPos < b->txLen) ? b->txBuf[b->txPos] : 0xffu;
      const bool bitHigh = ((byte >> (7 - b->bitIdx)) & 1u) != 0;
      b->slavePullSdaLow = !bitHigh;
      if (b->bitIdx == 7 && b->txPos < b->txLen) ++b->txPos;
    }
  }
  b->onLineChange();
}

static bool fakeReadSda(void *ctx) {
  return static_cast<FakeI2cBus *>(ctx)->lineSda();
}

static bool fakeReadScl(void *ctx) {
  auto *b = static_cast<FakeI2cBus *>(ctx)->slaveHoldSclLow ? static_cast<FakeI2cBus *>(ctx) : nullptr;
  if (b) {
    if (b->stretchLeft > 0) {
      --b->stretchLeft;
      return false;
    }
    b->slaveHoldSclLow = false;
  }
  return static_cast<FakeI2cBus *>(ctx)->lineScl();
}

static void fakeDelay(void *, unsigned) {}

static void testDtbConstants() {
  // Verify exact muyu-live-fdt.dtb facts (not SM8750/SM8550).
  CHECK(kQupSe3Base == 0x00a8c000ULL);
  CHECK(kQupSe3Size == 0x4000ULL);
  CHECK(kQupSe3GicSpi == 0x164u);
  CHECK(kQupSe3ClkFreqHz == 1000000u);
  CHECK(kGpioSda == 12u);
  CHECK(kGpioScl == 13u);
  CHECK(kI2cAddr == 0x4cu);
  CHECK(kGpioIrq == 116u);
  CHECK(kGpioReset == 127u);
  CHECK(kGpioStatus == 128u);
  CHECK(kGpioSleep == 98u);
  // Live nanodev sleep_pin (GPIO98) polarity: 1 = awake (kTlmmIoOutBit), 0 = sleep.
  CHECK(sleepPinIoOut(false) == kTlmmIoOutBit);
  CHECK(sleepPinIoOut(true) == 0u);
  CHECK(kGpioLidHall == 99u);
  CHECK(kGpioTableHall == 100u);
  CHECK(kVddMillivolts == 3300u);
  CHECK(kDvddMillivolts == 1800u);
  CHECK(kTlmmBase == kTlmmDtBase + 0x100000ULL);
  CHECK(tlmmCtlOffset(116u) == 116u * 0x1000u);
  CHECK(tlmmIoOffset(116u) == 116u * 0x1000u + 4u);
  CHECK(kTouchpadMaxX == 3199u);
  CHECK(kTouchpadMaxY == 2135u);
}

static void testBitI2c() {
  FakeI2cBus bus;
  LineIo io{&bus, fakeSda, fakeScl, fakeReadSda, fakeReadScl, fakeDelay};
  BitI2c i2c;
  i2c.configure(io, 1u, 100u);

  // Write with clock stretching
  bus.stretchLeft = 3;
  uint8_t cmd[2] = {kRegBoot, kRomCmdId};
  CHECK(i2c.write(kI2cAddr, cmd, sizeof(cmd)) == I2cStatus::ok);
  CHECK(bus.rxLen == 2 && bus.rxBuf[0] == kRegBoot && bus.rxBuf[1] == kRomCmdId);

  // Read register returning boot ID 0xc8
  bus.rxLen = 0;
  bus.txBuf[0] = kBootIdExpected;
  bus.txLen = 1;
  uint8_t id = 0;
  CHECK(i2c.readReg(kI2cAddr, kRegBoot, &id, 1u) == I2cStatus::ok);
  CHECK(id == kBootIdExpected);

  // Address NACK (absent keyboard)
  bus.ackAddr = false;
  CHECK(i2c.write(kI2cAddr, cmd, sizeof(cmd)) == I2cStatus::nackAddress);

  // Data NACK
  bus.ackAddr = true;
  bus.ackData = false;
  CHECK(i2c.write(kI2cAddr, cmd, sizeof(cmd)) == I2cStatus::nackData);
  CHECK(i2c.failedByte == 0);

  // Bus stuck low -> busBusy, then recover fails while still stuck, succeeds after clear.
  bus.busStuckLow = true;
  CHECK(i2c.write(kI2cAddr, cmd, sizeof(cmd)) == I2cStatus::busBusy);
  CHECK(!i2c.recover());
  bus.busStuckLow = false;
  CHECK(i2c.recover());

  // Unconfigured safety
  BitI2c empty;
  CHECK(empty.write(kI2cAddr, cmd, 2u) == I2cStatus::notConfigured);
}

static void testWn8030Protocol() {
  // Verified WN8030 command bytes (fixed from misaligned 0x21/0x25/0x2e/0x30).
  CHECK(kCmdTouchpadEnable == 0x21u);
  CHECK(kCmdBacklight == 0x23u);
  CHECK(kCmdKeyboardPower == 0x25u);
  CHECK(kCmdIndicator == 0x2eu);
  CHECK(kCmdCapsLed == 0x2eu);
  CHECK(kCmdMicLed == 0x2eu);

  // Runtime command framing & checksum across all 4 WN8030 control commands.
  const ControlCommand checkCmds[4] = {
      {kCmdKeyboardPower, 1u},
      {kCmdTouchpadEnable, 1u},
      {kCmdBacklight, 50u},
      {kCmdCapsLed, kLedCapsOn},
  };
  for (unsigned i = 0; i < 4u; ++i) {
    uint8_t cmdWire[kCommandWireBytes] = {};
    buildRuntimeCommand(checkCmds[i].cmd, checkCmds[i].value, cmdWire);
    CHECK(cmdWire[0] == kRegRuntime);
    CHECK(cmdWire[1] == 0x32u);
    CHECK(cmdWire[2] == 0x00u);
    CHECK(cmdWire[3] == 0x4eu);
    CHECK(cmdWire[4] == 0x31u);
    CHECK(cmdWire[5] == 0x80u);
    CHECK(cmdWire[6] == 0x38u);
    CHECK(cmdWire[7] == checkCmds[i].cmd);
    CHECK(cmdWire[8] == 0x01u);
    CHECK(cmdWire[9] == checkCmds[i].value);
    CHECK(cmdWire[10] == sum8(cmdWire + 3u, 7u));
  }

  // Attach command sequence ordering and optional skips.
  ControlCommand attach[5] = {};
  CHECK(buildAttachCommands(true, 1u, 50u, attach, true) == 5u);
  CHECK(attach[0].cmd == kCmdKeyboardPower && attach[0].value == 1u);
  CHECK(attach[1].cmd == kCmdCapsLed && attach[1].value == kLedCapsOn);
  CHECK(attach[2].cmd == kCmdTouchpadEnable && attach[2].value == 1u);
  CHECK(attach[3].cmd == kCmdMicLed && attach[3].value == kLedMicOff);
  CHECK(attach[4].cmd == kCmdBacklight && attach[4].value == 50u);
  CHECK(buildAttachCommands(false, 2u, 101u, attach, true) == 3u);
  CHECK(attach[1].cmd == kCmdCapsLed && attach[1].value == kLedCapsOff);
  CHECK(attach[2].cmd == kCmdMicLed && attach[2].value == kLedMicOff);

  // Firmware image validation
  uint8_t fw[kImageCodeOffset + 16] = {};
  fw[kImageHeaderOffset + 48] = 16;
  uint32_t s = 0;
  uint32_t wordSum = 0;
  for (uint32_t i = 0; i < 16; ++i) {
    fw[kImageCodeOffset + i] = static_cast<uint8_t>(i + 1);
    s += fw[kImageCodeOffset + i];
  }
  for (uint32_t i = 0; i < 16; i += 4u) {
    wordSum += readLe32(fw + kImageCodeOffset + i);
  }
  fw[kImageHeaderOffset + 52] = static_cast<uint8_t>(s);
  fw[kImageHeaderOffset + 53] = static_cast<uint8_t>(s >> 8);
  sealO81TestHeader(fw);
  FirmwareHeader hdr = parseFirmwareImage(fw, sizeof(fw));
  CHECK(hdr.valid && hdr.codeSize == 16 && hdr.codeSum == s);

  // Boot ROM header packet carries chip 0x8140, src 0x2345, dst 0x40, codeSize, wordSum, and sum8.
  uint8_t romHdr[kRomHeaderWireBytes] = {};
  CHECK(buildRomHeaderPacket(fw, sizeof(fw), romHdr));
  CHECK(romHdr[0] == kRegBoot && romHdr[1] == kRomCmdHeader);
  CHECK(memcmp(romHdr + 2u, "NANO IC", 7u) == 0);
  CHECK(readLe16(romHdr + 9u) == 0x8140u);
  CHECK(readLe32(romHdr + 11u) == 0x2345u);
  CHECK(readLe32(romHdr + 15u) == 0x40u);
  CHECK(readLe32(romHdr + 19u) == 16u);
  CHECK(readLe32(romHdr + 54u) == wordSum);
  CHECK(romHdr[65] == sum8(romHdr + 2u, 63u));

  // Non-word-aligned codeSize rejected.
  fw[kImageHeaderOffset + 48] = 15;
  sealO81TestHeader(fw);
  CHECK(!parseFirmwareImage(fw, sizeof(fw)).valid);
  CHECK(!buildRomHeaderPacket(fw, sizeof(fw), romHdr));
  fw[kImageHeaderOffset + 48] = 16;
  sealO81TestHeader(fw);

  // Corrupt checksum rejected
  fw[kImageCodeOffset] ^= 0xff;
  CHECK(!parseFirmwareImage(fw, sizeof(fw)).valid);

  uint8_t chunk[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
  uint8_t romData[kRomDataWireBytes] = {};
  CHECK(buildRomDataPacket(chunk, sizeof(chunk), 0x1020u, romData) == kRomDataWireBytes);
  CHECK(romData[0] == kRegBoot && romData[1] == kRomCmdData);
  CHECK(romData[2] == 0x00 && romData[3] == 0x00 && romData[4] == 0x10 && romData[5] == 0x20);
  CHECK(romData[9] == 10 && romData[10] == 1 && romData[19] == 10);
  CHECK(buildRomDataPacket(chunk, kRomDataChunkBytes + 1u, 0, romData) == 0);

  // Frame parser: keyboard + consumer + attach vendor + frame checksum
  uint8_t frame[kFrameBytes] = {};
  frame[0] = kFrameMagic;
  frame[1] = 0x07;
  frame[2] = 0x5b;
  // Keyboard report (9 bytes) at offset 3
  frame[3] = kReportKeyboard;
  frame[4] = 0x02;  // Left Shift
  frame[6] = 0x04;  // 'a'
  // Consumer report (5 bytes) at offset 12
  frame[12] = kReportConsumer;
  frame[13] = 0xe9; // Volume Up LE16
  frame[14] = 0x00;
  // A2 lives in a 32-byte report.
  frame[17] = kReportVendor32;
  frame[18] = 0x31;
  frame[19] = 0x38;
  frame[20] = 0x80;
  frame[21] = kVendorAttach;
  frame[22] = 13;
  frame[23] = 1;
  frame[25] = 0xff;
  frame[26] = 0x23;
  frame[36] = sum8(frame + 17, 19);
  frame[67] = sum8(frame + 2, 65);

  FrameResult r = parseFrame(frame, nullptr);
  CHECK(r.usable() && r.frameSumOk && r.readAgain && r.reports == 3);
  CHECK(r.hasKeyboard && r.keyboard.modifiers == 0x02 && r.keyboard.keys[0] == 0x04);
  CHECK(r.hasConsumer && r.consumer.usage == 0x00e9u);
  CHECK(r.hasVendor && r.vendor.hasAttach && r.vendor.attached && r.vendor.sumOk);

  // ErrorRollOver preserves previous keys
  uint8_t roFrame[kFrameBytes] = {};
  roFrame[0] = kFrameMagic;
  roFrame[2] = 0x39;
  roFrame[3] = kReportKeyboard;
  roFrame[6] = 0x01; // ErrorRollOver
  roFrame[67] = sum8(roFrame + 2, 65);
  FrameResult rr = parseFrame(roFrame, &r.keyboard);
  CHECK(rr.usable() && rr.hasKeyboard && rr.errorRollOver && rr.keyboard.keys[0] == 0x04);

  // Bad magic rejected
  uint8_t bad[kFrameBytes] = {};
  CHECK(!parseFrame(bad, nullptr).validHeader);

  // Truncated report counted cleanly (3 + 32 + 16 = 51; 16 remaining < 21 for touchpad)
  uint8_t trunc[kFrameBytes] = {};
  trunc[0] = kFrameMagic;
  trunc[2] = 0x5b;
  trunc[3] = kReportVendor32;
  trunc[35] = kReportVendor16;
  trunc[51] = kReportTouchpad; // needs 21, only 16 remaining
  trunc[67] = sum8(trunc + 2, 65);
  FrameResult rt = parseFrame(trunc, nullptr);
  CHECK(rt.validHeader && rt.truncatedReports == 1);

  // Touchpad limits & relative pointer synthesis
  uint8_t tpFrame[kFrameBytes] = {};
  tpFrame[0] = kFrameMagic;
  tpFrame[2] = 0x39;
  tpFrame[3] = kReportTouchpad;
  tpFrame[4] = 0x01; // left button
  tpFrame[5] = 0x07; // tip + inRange + valid
  tpFrame[6] = 0x01; // contact id 1
  tpFrame[7] = 100;  // X=100
  tpFrame[9] = 200; // Y=200
  tpFrame[23] = 1;   // count = 1
  tpFrame[67] = sum8(tpFrame + 2, 65);
  FrameResult tp1 = parseFrame(tpFrame, nullptr);
  CHECK(tp1.usable() && tp1.hasTouchpad && tp1.touchpad.count == 1 && tp1.touchpad.fingers[0].x == 100);

  TouchpadPointer ptr;
  PointerDelta d1 = ptr.update(tp1.touchpad);
  CHECK(d1.valid && d1.dx == 0 && d1.dy == 0 && d1.buttons == 1);

  // Move to X=150, Y=180
  tpFrame[7] = 150;
  tpFrame[9] = 180;
  tpFrame[67] = sum8(tpFrame + 2, 65);
  FrameResult tp2 = parseFrame(tpFrame, nullptr);
  PointerDelta d2 = ptr.update(tp2.touchpad);
  CHECK(d2.valid && d2.dx == 50 && d2.dy == -20);

  // Reject corrupt active samples without clamping to a clickable edge
  tpFrame[7] = 0xff;
  tpFrame[8] = 0xff;
  tpFrame[9] = 0xff;
  tpFrame[10] = 0xff;
  tpFrame[67] = sum8(tpFrame + 2, 65);
  FrameResult tp3 = parseFrame(tpFrame, nullptr);
  CHECK(!tp3.usable() && tp3.malformed);
}

static void testHallAndPollPlan() {
  HallDebounce lid;
  CHECK(lid.update(true) && !lid.closed);      // initial open
  CHECK(!lid.update(true) && !lid.closed);     // steady open
  CHECK(!lid.update(false) && !lid.closed);    // bounce 1
  CHECK(lid.update(false) && lid.closed);      // confirmed closed
  CHECK(!lid.update(true) && lid.closed);      // bounce 1
  CHECK(lid.update(true) && !lid.closed);      // confirmed open

  // Fail-safe PollPlan: default disabled -> 0 wakeup
  PollPlan p;
  CHECK(p.state == LinkState::disabled && p.nextPollMs() == 0u && !p.shouldEmitErrorLog());

  // Absent keyboard -> parks after kMaxProbeErrors, logs exactly once, 0 wakeups, 0 error spam
  p.reset(true);
  CHECK(p.state == LinkState::probing && p.nextPollMs() == PollPlan::kDetachedMs);
  CHECK(!p.noteProbeFailure());
  CHECK(!p.noteProbeFailure());
  CHECK(p.noteProbeFailure());   // single transition log
  CHECK(p.state == LinkState::absentParked);
  CHECK(p.nextPollMs() == 0u);
  CHECK(!p.shouldEmitErrorLog());
  CHECK(!p.noteProbeFailure());  // no repeat log!
  CHECK(!p.noteProbeFailure());

  // Sleep/wake stays parked if absent
  p.noteSleep(true);
  CHECK(p.nextPollMs() == 0u);
  p.noteSleep(false);
  CHECK(p.state == LinkState::absentParked && p.nextPollMs() == 0u);

  // Alive states & active-hold grace window (prevents 4 ms -> 30 ms drop on first idle poll)
  p.reset(true);
  p.noteMcuAlive(false, false, 100u);
  CHECK(p.nextPollMs() == PollPlan::kDetachedMs);
  p.noteMcuAlive(true, false, 200u);
  CHECK(p.nextPollMs() == PollPlan::kIdleMs);
  p.noteMcuAlive(true, true, 1000u);
  CHECK(p.nextPollMs() == PollPlan::kActiveMs);
  // Idle polls within kActiveHoldMs (350 ms) stay at 4 ms (250 Hz) instead of dropping to 30 ms!
  p.noteMcuAlive(true, false, 1004u);
  CHECK(p.state == LinkState::attachedActive && p.nextPollMs() == PollPlan::kActiveMs);
  p.noteMcuAlive(true, false, 1000u + PollPlan::kActiveHoldMs - 1u);
  CHECK(p.state == LinkState::attachedActive && p.nextPollMs() == PollPlan::kActiveMs);
  // Once grace expires, cleanly drops to 30 ms idle polling.
  p.noteMcuAlive(true, false, 1000u + PollPlan::kActiveHoldMs);
  CHECK(p.state == LinkState::attachedIdle && p.nextPollMs() == PollPlan::kIdleMs);
  // Detach clears active hold immediately.
  p.noteMcuAlive(true, true, 2000u);
  CHECK(p.nextPollMs() == PollPlan::kActiveMs);
  p.noteMcuAlive(false, false, 2010u);
  CHECK(p.nextPollMs() == PollPlan::kDetachedMs);
  p.noteMcuAlive(true, false, 2020u);
  CHECK(p.nextPollMs() == PollPlan::kIdleMs);
}

static void testHidDescriptors() {
  CHECK(kHidVendorId != 0x05acu); // Never spoof Apple VID
  CHECK(sizeof(kKeyboardDescriptor) > 20u);
  CHECK(sizeof(kPointerDescriptor) > 20u);
  CHECK(kKeyboardDescriptor[sizeof(kKeyboardDescriptor) - 1] == 0xc0u);
  CHECK(kPointerDescriptor[sizeof(kPointerDescriptor) - 1] == 0xc0u);
}

static void testMtCompactV7Descriptors() {
  // Generic keyboard. No dedicated power-key field is added.
  CHECK(kCoverKeyboardVendorId != 0x05acu);
  CHECK(kCoverKeyboardVendorId == 0x15d9u);
  CHECK(kCoverKeyboardProductId == 0x00a3u);
  CHECK(sizeof(kCoverKeyboardDescriptor) > 30u);
  CHECK(kCoverKeyboardDescriptor[sizeof(kCoverKeyboardDescriptor) - 1] == 0xc0u);
  for (size_t i = 0; i + 1 < sizeof(kCoverKeyboardDescriptor); ++i) {
    CHECK(!(kCoverKeyboardDescriptor[i] == 0x09u && kCoverKeyboardDescriptor[i + 1] == 0x66u));
  }
  // Parse the HID main items to catch an accidental return to the Android
  // one-word consumer descriptor, or moving the LED into the input array.
  unsigned bits = 0, count = 0, id = 0, page = 0, maximum = 0, input[256]{}, output[256]{};
  for (size_t i=0; i<sizeof(kCoverKeyboardDescriptor);) {
    const unsigned prefix = kCoverKeyboardDescriptor[i++];
    const unsigned width = (prefix & 3u) == 3 ? 4 : prefix & 3u;
    CHECK(width <= sizeof(kCoverKeyboardDescriptor) - i);
    if (width > sizeof(kCoverKeyboardDescriptor) - i) break;
    unsigned value = 0;
    for (unsigned j=0; j<width; ++j)
      value |= unsigned(kCoverKeyboardDescriptor[i++]) << (8*j);
    switch (prefix & ~3u) {
    case 0x04: page = value; break;
    case 0x24: maximum = value; break;
    case 0x74: bits = value; break;
    case 0x94: count = value; break;
    case 0x84: id = value; CHECK(id < 256); if (id >= 256) return; break;
    case 0x80:
      if (id == 6) CHECK(page == 0x0c && maximum == 0x380 && value == 0 && count == 2 && bits == 16);
      if (id == 5 && value == 0) CHECK(page == 7 && maximum == 0xa4 && count == 6 && bits == 8);
      input[id] += bits*count;
      break;
    case 0x90: CHECK(page == 8 && id == 5); output[id] += bits*count; break;
    }
  }
  CHECK(input[5] == 64 && output[5] == 8 && input[6] == 32 && output[6] == 0);
  CHECK(kCoverKeyboardReportBytes == input[5]/8 + 1 && kCoverConsumerReportBytes == input[6]/8 + 1);

  // Trackpad matches AppleTopCaseDriverV2 FIFO / Family ID 110 identity.
  CHECK(strcmp(kCoverTrackpadTransport, "FIFO") == 0);
  CHECK(kCoverTrackpadVendorId == 0u && kCoverTrackpadProductId == 0u);
  CHECK(kCoverMtFamilyId == 110u);
  CHECK(kTrackpadMtDescriptor[sizeof(kTrackpadMtDescriptor) - 1] == 0xc0u);

  // Verify all 6 static device-property Feature Reports and reject unknown IDs.
  const uint8_t ids[6] = {0xd1u, 0xd3u, 0xd9u, 0xd0u, 0xa1u, 0x7fu};
  const size_t lens[6] = {2u, 15u, 17u, 16u, 7u, 3u};
  for (unsigned i = 0; i < 6u; ++i) {
    const uint8_t *bytes = nullptr;
    size_t len = 0;
    CHECK(lookupMtFeatureReport(ids[i], &bytes, &len));
    CHECK(bytes != nullptr && len == lens[i] && bytes[0] == ids[i]);
  }
  CHECK(kMtFeatureD1[1] == kCoverMtFamilyId);
  const uint8_t *bad = nullptr;
  size_t badLen = 0;
  CHECK(!lookupMtFeatureReport(0xeeu, &bad, &badLen));
}

static int16_t decodeMtX(const uint8_t c[9]) {
  const uint32_t ux = uint32_t(c[0]) | (uint32_t(c[1] & 0x1fu) << 8);
  return static_cast<int16_t>((ux & 0x1000u) ? (int32_t(ux) - 0x2000) : int32_t(ux));
}

static int16_t decodeMtY(const uint8_t c[9]) {
  const uint32_t uy = (uint32_t(c[1]) >> 5) | (uint32_t(c[2]) << 3) | (uint32_t(c[3] & 0x03u) << 11);
  return static_cast<int16_t>((uy & 0x1000u) ? (int32_t(uy) - 0x2000) : int32_t(uy));
}

static void testMtTrackerContacts() {
  MtTracker mt;
  MtBatch batch{};

  // Single contact land at (0, kTouchpadMaxY) -> after Y inversion (0, 0) -> (-2337, -2500).
  TouchpadReport r{};
  r.count = 1;
  r.fingers[0] = TouchpadFinger{true, true, true, 1u, 0u, kTouchpadMaxY};
  CHECK(mt.processTouchpad(r, 100u, batch) == 1u);
  CHECK(batch.length[0] == 4u + 9u);
  CHECK(batch.data[0][0] == kMtReportId);
  CHECK(((batch.data[0][4 + 3] >> 5) & 0x7u) == 3u);  // state 3 = land
  const uint8_t firstSlot = batch.data[0][4 + 8] & 0x0fu;
  CHECK(firstSlot >= 1u && firstSlot <= 15u);
  CHECK(decodeMtX(batch.data[0] + 4) == -2337);
  CHECK(decodeMtY(batch.data[0] + 4) == -2500);

  // Move to (kTouchpadMaxX, 0) -> after Y inversion (3199, 2135) -> (+2337, +275).
  r.fingers[0].x = kTouchpadMaxX;
  r.fingers[0].y = 0u;
  CHECK(mt.processTouchpad(r, 110u, batch) == 1u);
  CHECK(((batch.data[0][4 + 3] >> 5) & 0x7u) == 4u);  // state 4 = tracking
  CHECK((batch.data[0][4 + 8] & 0x0fu) == firstSlot);
  CHECK(decodeMtX(batch.data[0] + 4) == 2337);
  CHECK(decodeMtY(batch.data[0] + 4) == 275);

  // Lift last finger -> state 7 lift frame + 4-byte empty convergence frame.
  TouchpadReport empty{};
  CHECK(mt.processTouchpad(empty, 120u, batch) == 2u);
  CHECK(batch.length[0] == 4u + 9u);
  CHECK(((batch.data[0][4 + 3] >> 5) & 0x7u) == 7u);
  CHECK(batch.length[1] == 4u && batch.data[1][0] == kMtReportId);
  CHECK(mt.activeContacts() == 0u);

  // Slot reuse avoidance: after frame lift without empty frame (e.g., button held or
  // direct replacement), new landing contact picks a different slot.
  r.fingers[0] = TouchpadFinger{true, true, true, 2u, 100u, 100u};
  CHECK(mt.processTouchpad(r, 130u, batch) == 1u);
  const uint8_t sA = batch.data[0][4 + 8] & 0x0fu;
  TouchpadReport rNew{};
  rNew.count = 1;
  rNew.fingers[0] = TouchpadFinger{true, true, true, 3u, 200u, 200u};
  CHECK(mt.processTouchpad(rNew, 140u, batch) == 1u);
  CHECK(batch.length[0] == 4u + 18u);  // 1 retired + 1 landing
  CHECK((batch.data[0][4 + 8] & 0x0fu) == sA);
  CHECK((batch.data[0][4 + 9 + 8] & 0x0fu) != sA);

  // Jump retirement after > 60 ms pause with distance > 300 counts.
  const uint32_t restartsBefore = mt.restarts;
  rNew.fingers[0].x = 1200u;
  rNew.fingers[0].y = 1000u;
  CHECK(mt.processTouchpad(rNew, 250u, batch) == 1u);
  CHECK(mt.restarts == restartsBefore + 1u);
  CHECK(batch.length[0] == 4u + 18u);

  // 4-finger PTP hybrid staging (count=4 + continuation count=0 within 8 ms).
  mt.reset();
  TouchpadReport p1{};
  p1.count = 4;
  p1.fingers[0] = TouchpadFinger{true, true, true, 10u, 100u, 100u};
  p1.fingers[1] = TouchpadFinger{true, true, true, 11u, 300u, 100u};
  p1.fingers[2] = TouchpadFinger{true, true, true, 12u, 500u, 100u};
  CHECK(mt.processTouchpad(p1, 300u, batch) == 0u);  // staged
  TouchpadReport p2{};
  p2.count = 0;
  p2.fingers[0] = TouchpadFinger{true, true, true, 13u, 700u, 100u};
  CHECK(mt.processTouchpad(p2, 304u, batch) == 1u);  // flushed 4 fingers
  CHECK(batch.length[0] == 4u + 9u * 4u);
  CHECK(mt.activeContacts() == 4u);

  // releaseAll emits lift frame + 4-byte empty convergence frame and clears all contacts.
  CHECK(mt.releaseAll(310u, batch) == 2u);
  CHECK(batch.length[0] == 4u + 9u * 4u);
  CHECK(batch.length[1] == 4u);
  CHECK(mt.activeContacts() == 0u);

  // Palm filtering: lone unconfident contact kept when keepLoneContact=true, lifted when false.
  mt.reset();
  TouchpadReport lonePalm{};
  lonePalm.count = 1;
  lonePalm.fingers[0] = TouchpadFinger{true, true, false, 20u, 500u, 500u};
  CHECK(mt.processTouchpad(lonePalm, 400u, batch) == 1u);
  CHECK(mt.activeContacts() == 1u);
  mt.reset();
  mt.keepLoneContact = false;
  CHECK(mt.processTouchpad(lonePalm, 410u, batch) == 0u);
  CHECK(mt.palmsLifted == 1u && mt.activeContacts() == 0u);
  // Two unconfident contacts lifted even with keepLoneContact=true.
  mt.reset();
  mt.keepLoneContact = true;
  TouchpadReport twoPalms{};
  twoPalms.count = 2;
  twoPalms.fingers[0] = TouchpadFinger{true, true, false, 21u, 400u, 400u};
  twoPalms.fingers[1] = TouchpadFinger{true, true, false, 22u, 800u, 400u};
  CHECK(mt.processTouchpad(twoPalms, 420u, batch) == 0u);
  CHECK(mt.palmsLifted == 2u && mt.activeContacts() == 0u);
}

static void testFirmwareUpload() {
  // Build valid image spanning 2 data chunks (503 + 17 = 520 bytes).
  constexpr uint32_t kCodeLen = kRomDataChunkBytes + 17u;
  uint8_t fw[kImageCodeOffset + kCodeLen] = {};
  fw[kImageHeaderOffset + 48] = static_cast<uint8_t>(kCodeLen & 0xffu);
  fw[kImageHeaderOffset + 49] = static_cast<uint8_t>((kCodeLen >> 8) & 0xffu);
  uint32_t s = 0;
  for (uint32_t i = 0; i < kCodeLen; ++i) {
    fw[kImageCodeOffset + i] = static_cast<uint8_t>((i * 7u + 3u) & 0xffu);
    s += fw[kImageCodeOffset + i];
  }
  fw[kImageHeaderOffset + 52] = static_cast<uint8_t>(s);
  fw[kImageHeaderOffset + 53] = static_cast<uint8_t>(s >> 8);
  fw[kImageHeaderOffset + 54] = static_cast<uint8_t>(s >> 16);
  fw[kImageHeaderOffset + 55] = static_cast<uint8_t>(s >> 24);
  sealO81TestHeader(fw);

  struct MockRom {
    uint8_t romId = kBootIdExpected;
    uint8_t headerState = kRomStateHeader;
    uint8_t verifyState = kRomStateVerified;
    uint8_t lastReply = 0;
    unsigned dataPackets = 0;
    bool sawBoot = false;
    int abortAtData = -1;
  } rom;

  FirmwareUploadOps ops{};
  ops.ctx = &rom;
  ops.writeBytes = [](void *p, const uint8_t *data, size_t len) -> bool {
    auto *m = static_cast<MockRom *>(p);
    if (len == 2 && data[0] == kRegBoot && data[1] == kRomCmdId) {
      m->lastReply = m->romId;
    } else if (len == kRomHeaderWireBytes && data[1] == kRomCmdHeader) {
      m->lastReply = m->headerState;
    } else if (len == kRomDataWireBytes && data[1] == kRomCmdData) {
      ++m->dataPackets;
    } else if (len == 2 && data[1] == kRomCmdVerify) {
      m->lastReply = m->verifyState;
    } else if (len == 2 && data[1] == kRomCmdBoot) {
      m->sawBoot = true;
    }
    return true;
  };
  ops.readBootByte = [](void *p, uint8_t *out) -> bool {
    *out = static_cast<MockRom *>(p)->lastReply;
    return true;
  };
  ops.shouldAbort = [](void *p) -> bool {
    auto *m = static_cast<MockRom *>(p);
    return m->abortAtData >= 0 && static_cast<int>(m->dataPackets) == m->abortAtData;
  };

  CHECK(uploadWn8030Firmware(fw, sizeof(fw), ops) == FwUploadStatus::ok);
  CHECK(rom.dataPackets == 2u && rom.sawBoot);

  rom = MockRom{};
  rom.romId = 0x11u;
  CHECK(uploadWn8030Firmware(fw, sizeof(fw), ops) == FwUploadStatus::badRomId);

  rom = MockRom{};
  rom.headerState = 0u;
  CHECK(uploadWn8030Firmware(fw, sizeof(fw), ops) == FwUploadStatus::headerRejected);

  rom = MockRom{};
  rom.verifyState = 0u;
  CHECK(uploadWn8030Firmware(fw, sizeof(fw), ops) == FwUploadStatus::verifyRejected);

  rom = MockRom{};
  rom.abortAtData = 1;
  CHECK(uploadWn8030Firmware(fw, sizeof(fw), ops) == FwUploadStatus::aborted);

  fw[kImageCodeOffset] ^= 0xffu;
  CHECK(uploadWn8030Firmware(fw, sizeof(fw), ops) == FwUploadStatus::invalidImage);
}

static void testSleepResumeRecovery() {
  PollPlan poll;
  poll.reset(true);
  poll.noteMcuAlive(true, true);

  HallDebounce lid, table;
  lid.update(true);    // open
  table.update(true);  // dock

  KeyStateTracker keys;
  KeyboardReport kb{};
  kb.modifiers = 0x08u;  // Left GUI
  kb.keys[0] = 0x04u;    // 'a'
  keys.onKeyboard(kb);
  keys.onConsumer(ConsumerReport{0x00e9u});
  keys.onMouse(MouseReport{0x01u, 0, 0, 0});
  CHECK(keys.hasHeldInput());

  MtTracker mt;
  TouchpadReport tp{};
  tp.count = 2;
  tp.fingers[0] = TouchpadFinger{true, true, true, 1u, 100u, 100u};
  tp.fingers[1] = TouchpadFinger{true, true, true, 2u, 300u, 300u};
  MtBatch tmp{};
  CHECK(mt.processTouchpad(tp, 1000u, tmp) == 1u);
  CHECK(mt.activeContacts() == 2u);

  SleepResumeState sr;
  sr.irqArmed = true;
  CHECK(sr.sleepPinIoLevel() == kTlmmIoOutBit);  // Awake: GPIO98 driven HIGH (1)
  uint8_t kbRel[9] = {};
  uint8_t consRel[kCoverConsumerReportBytes] = {};
  MtBatch mtRel{};
  const bool released = sr.enterSleep(true, keys, mt, 1050u, kbRel, consRel, mtRel, poll);
  CHECK(released);
  CHECK(!sr.irqArmed && sr.sleepPinAsserted && sr.needsResync);
  CHECK(sr.sleepPinIoLevel() == 0u);             // Sleep: GPIO98 driven LOW (0)
  CHECK(sr.sleepCycles == 1u && sr.stuckKeyReleases == 1u);
  CHECK(poll.state == LinkState::sleeping && poll.nextPollMs() == 0u);
  CHECK(!keys.hasHeldInput());
  CHECK(kbRel[0] == kReportKeyboard && kbRel[1] == 0u && kbRel[3] == 0u);
  CHECK(consRel[0] == kReportConsumer && consRel[1] == 0u && consRel[2] == 0u && !consRel[3] && !consRel[4]);
  CHECK(mtRel.count == 2u && mtRel.length[1] == 4u && mt.activeContacts() == 0u);

  // Simulate lid closing and folding into tablet mode during s2idle sleep.
  const bool needResync = sr.exitSleep(false, false, lid, table, poll);
  CHECK(needResync && !sr.sleepPinAsserted);
  CHECK(sr.sleepPinIoLevel() == kTlmmIoOutBit);  // Wake: GPIO98 driven HIGH (1)
  CHECK(lid.closed && table.closed);  // No stranded Hall state!

  sr.beginResetPulse();
  sr.completeResync(true, poll);
  CHECK(sr.resetPulses == 1u && sr.resyncCount == 1u && sr.irqArmed && !sr.needsResync);
  CHECK(poll.state == LinkState::detachedIdle);

  // Absent-parked keyboard stays parked across s2idle without reset pulse.
  PollPlan absentPoll;
  absentPoll.reset(true);
  absentPoll.noteProbeFailure();
  absentPoll.noteProbeFailure();
  absentPoll.noteProbeFailure();
  CHECK(absentPoll.state == LinkState::absentParked);
  SleepResumeState srAbsent;
  srAbsent.enterSleep(false, keys, mt, 2000u, kbRel, consRel, mtRel, absentPoll);
  CHECK(!srAbsent.exitSleep(true, true, lid, table, absentPoll));
  CHECK(!lid.closed && !table.closed);
  CHECK(absentPoll.state == LinkState::absentParked && absentPoll.nextPollMs() == 0u);
}

static void testPowerRailsAndZeroTouchDefault() {
  struct MockVrm {
    uint32_t resolveCalls = 0;
    uint32_t writeCalls = 0;
    bool failResolve = false;
    int failWriteOnCall = -1;
    uint32_t failureMask = 0;
    uint32_t lastAddrs[16] = {};
    uint32_t lastVals[16] = {};
    unsigned recorded = 0;
    uint8_t db[256] = {};

    MockVrm() {
      // Minimal valid cmd-db containing ldob22 (0x41600) and ldob23 (0x41700).
      db[4] = 0xdb; db[5] = 0x30; db[6] = 0x03; db[7] = 0x0c;  // magic 0x0c0330db
      db[8] = 0x04; db[9] = 0x00;                              // slave 0 id=VRM
      db[10] = 0x00; db[11] = 0x00;                            // header offset 0 -> byte 144
      db[14] = 0x02; db[15] = 0x00;                            // 2 entries
      // Entry 0: "ldob22" @ 0x41600
      memcpy(db + 144, "ldob22", 6);
      writeLe32(db + 144 + 16, 0x41600u);
      // Entry 1: "ldob23" @ 0x41700
      memcpy(db + 168, "ldob23", 6);
      writeLe32(db + 168 + 16, 0x41700u);
    }
  } vrm;

  KeyboardVrmOps vrmOps{};
  vrmOps.ctx = &vrm;
  vrmOps.resolveRail = [](void *p, const char *name, uint32_t *addrOut) -> bool {
    auto *m = static_cast<MockVrm *>(p);
    ++m->resolveCalls;
    if (m->failResolve) return false;
    return pianokeyboard::cmdDbFind(m->db, sizeof(m->db), name, addrOut) == 0;
  };
  vrmOps.writeBatch = [](void *p, const VrmCmd *cmds, unsigned count) -> bool {
    auto *m = static_cast<MockVrm *>(p);
    ++m->writeCalls;
    if ((m->writeCalls < 32 && (m->failureMask & (1u << m->writeCalls))) ||
        (m->failWriteOnCall >= 0 && static_cast<int>(m->writeCalls) == m->failWriteOnCall)) {
      return false;
    }
    for (unsigned i = 0; i < count && m->recorded < 16u; ++i) {
      m->lastAddrs[m->recorded] = cmds[i].addr;
      m->lastVals[m->recorded] = cmds[i].data;
      ++m->recorded;
    }
    return true;
  };

  // 1. muyu-keyboard=0 default: ZERO cmd-db lookups, ZERO VRM votes, ZERO I2C, ZERO FW upload!
  KeyboardPowerRails rails{};
  rails.reset(false);
  CHECK(rails.powerOn(vrmOps) == PowerRailStatus::disabled);
  CHECK(rails.powerOff(vrmOps) == PowerRailStatus::ok);
  CHECK(!rails.powered && vrm.resolveCalls == 0u && vrm.writeCalls == 0u);

  // 2. Power-on order (ldob23 1800 mV then ldob22 3300 mV) + strict power-on/off idempotency.
  rails.reset(true);
  CHECK(rails.powerOn(vrmOps) == PowerRailStatus::ok);
  CHECK(rails.powered && rails.powerOnCount == 1u && vrm.resolveCalls == 2u && vrm.writeCalls == 2u);
  CHECK(vrm.recorded == 6u);
  // First rail: ldob23 (0x41700): mode=7, mV=1800, enable=1
  CHECK(vrm.lastAddrs[0] == 0x41708u && vrm.lastVals[0] == kVrmModeHpm);
  CHECK(vrm.lastAddrs[1] == 0x41700u && vrm.lastVals[1] == kDvddMillivolts);
  CHECK(vrm.lastAddrs[2] == 0x41704u && vrm.lastVals[2] == 1u);
  // Second rail: ldob22 (0x41600): mode=7, mV=3300, enable=1
  CHECK(vrm.lastAddrs[3] == 0x41608u && vrm.lastVals[3] == kVrmModeHpm);
  CHECK(vrm.lastAddrs[4] == 0x41600u && vrm.lastVals[4] == kVddMillivolts);
  CHECK(vrm.lastAddrs[5] == 0x41604u && vrm.lastVals[5] == 1u);

  // Idempotent second powerOn does ZERO extra votes.
  CHECK(rails.powerOn(vrmOps) == PowerRailStatus::ok);
  CHECK(rails.powerOnCount == 1u && vrm.writeCalls == 2u);

  // Power-off in reverse order: ldob22 (0x41604=0) then ldob23 (0x41704=0).
  CHECK(rails.powerOff(vrmOps) == PowerRailStatus::ok);
  CHECK(!rails.powered && rails.powerOffCount == 1u && vrm.writeCalls == 4u);
  CHECK(vrm.lastAddrs[6] == 0x41604u && vrm.lastVals[6] == 0u);
  CHECK(vrm.lastAddrs[7] == 0x41704u && vrm.lastVals[7] == 0u);

  // Idempotent second powerOff does ZERO extra votes.
  CHECK(rails.powerOff(vrmOps) == PowerRailStatus::ok);
  CHECK(rails.powerOffCount == 1u && vrm.writeCalls == 4u);

  // 3. The failed batch may have taken effect. Withdraw its vote first.
  MockVrm vrmFail;
  vrmFail.failWriteOnCall = 2;
  vrmOps.ctx = &vrmFail;
  rails.reset(true);
  CHECK(rails.powerOn(vrmOps) == PowerRailStatus::voteFailed);
  CHECK(!rails.powered && rails.rollbacks == 2u && vrmFail.writeCalls == 4u);
  CHECK(vrmFail.recorded == 5u && vrmFail.lastAddrs[3] == 0x41604u && vrmFail.lastAddrs[4] == 0x41704u);
  CHECK(rails.firstError == ((KeyboardPowerRails::Enable << 8) | 2u));
  // Both enable and rollback fail. Never drop the supporting rail until
  // VDD is confirmed off. A second off is real work, not a no-op.
  MockVrm twice;
  twice.failureMask = (1u << 2) | (1u << 3) | (1u << 4);
  vrmOps.ctx = &twice;
  rails.reset(true);
  CHECK(rails.powerOn(vrmOps) == PowerRailStatus::voteFailed);
  CHECK(rails.powered && !rails.ready() && rails.onMask == 1 && rails.unconfirmed == 2);
  CHECK(rails.powerOff(vrmOps) == PowerRailStatus::voteFailed && twice.writeCalls == 4);
  CHECK(rails.firstError == ((KeyboardPowerRails::Enable << 8) | 2u));
  CHECK(rails.powerOff(vrmOps) == PowerRailStatus::ok && twice.writeCalls == 6);
  CHECK(!rails.powered && !rails.onMask && !rails.unconfirmed);
  MockVrm last;
  vrmOps.ctx = &last;
  rails.reset(true);
  CHECK(rails.powerOn(vrmOps) == PowerRailStatus::ok && rails.ready());
  last.failWriteOnCall = 4;
  CHECK(rails.powerOff(vrmOps) == PowerRailStatus::voteFailed);
  CHECK(rails.powered && !rails.ready() && rails.unconfirmed == 1 && rails.onMask == 1);
  CHECK(rails.powerOff(vrmOps) == PowerRailStatus::ok && last.writeCalls == 5);
  CHECK(!rails.powered && rails.firstError == ((KeyboardPowerRails::Disable << 8) | 1u));

  // 4. cmd-db failure fails closed with zero VRM writes.
  MockVrm vrmNoDb;
  vrmNoDb.failResolve = true;
  vrmOps.ctx = &vrmNoDb;
  rails.reset(true);
  CHECK(rails.powerOn(vrmOps) == PowerRailStatus::lookupFailed);
  CHECK(!rails.powered && vrmNoDb.writeCalls == 0u);

  // 5. Bring-up state machine: mode=0 default zero-touch vs mode=1 ROM/upload/runtime/absent paths.
  MockVrm vrmGood;
  vrmOps.ctx = &vrmGood;
  struct MockBringup {
    bool hasRom = false;
    bool hasRuntime = false;
    FwUploadStatus uploadResult = FwUploadStatus::ok;
    unsigned romProbes = 0;
    unsigned rtProbes = 0;
    unsigned uploads = 0;
  } mb;
  KeyboardBringupOps bOps{};
  bOps.ctx = &mb;
  bOps.probeBootRom = [](void *p, uint8_t *idOut) -> bool {
    auto *m = static_cast<MockBringup *>(p);
    ++m->romProbes;
    if (!m->hasRom) return false;
    if (idOut) *idOut = kBootIdExpected;
    return true;
  };
  bOps.probeRuntime = [](void *p) -> bool {
    auto *m = static_cast<MockBringup *>(p);
    ++m->rtProbes;
    return m->hasRuntime;
  };
  bOps.uploadFirmware = [](void *p, const uint8_t *, size_t) -> FwUploadStatus {
    auto *m = static_cast<MockBringup *>(p);
    ++m->uploads;
    return m->uploadResult;
  };

  PollPlan poll{};
  const uint8_t dummyFw[8] = {1, 2, 3, 4, 5, 6, 7, 8};

  // (a) muyu-keyboard=0: strict zero-touch (zero VRM, zero I2C, zero uploads).
  KeyboardBringupResult r0 = runKeyboardBringup(0u, true, dummyFw, sizeof(dummyFw), rails, vrmOps, poll, bOps);
  CHECK(r0.outcome == BringupOutcome::disabled && r0.railStatus == PowerRailStatus::disabled);
  CHECK(vrmGood.resolveCalls == 0u && vrmGood.writeCalls == 0u);
  CHECK(mb.romProbes == 0u && mb.rtProbes == 0u && mb.uploads == 0u);
  CHECK(poll.state == LinkState::disabled && poll.nextPollMs() == 0u);

  // (b) muyu-keyboard=1 with absent hardware: votes on, probes 3x, parks AND powers rails back OFF.
  KeyboardBringupResult rAbs = runKeyboardBringup(1u, true, dummyFw, sizeof(dummyFw), rails, vrmOps, poll, bOps);
  CHECK(rAbs.outcome == BringupOutcome::absentParked && rAbs.probeErrors == PollPlan::kMaxProbeErrors);
  CHECK(!rails.powered && rails.powerOnCount == 1u && rails.powerOffCount == 1u);
  CHECK(poll.state == LinkState::absentParked && poll.nextPollMs() == 0u);

  // (c) muyu-keyboard=1 with Boot ROM 0xc8 and NO firmware staged -> romAwaitingFirmware (rails remain on).
  mb = MockBringup{};
  mb.hasRom = true;
  KeyboardBringupResult rWait = runKeyboardBringup(1u, true, nullptr, 0u, rails, vrmOps, poll, bOps);
  CHECK(rWait.outcome == BringupOutcome::romAwaitingFirmware && rWait.bootId == kBootIdExpected);
  CHECK(rails.powered && mb.uploads == 0u);
  CHECK(poll.state == LinkState::waitingFirmware && !poll.nextPollMs());
  CHECK(rails.powerOff(vrmOps) == PowerRailStatus::ok && !rails.powered);

  // An accepted boot write alone does not prove that the runtime started.
  mb = MockBringup{};
  mb.hasRom = true;
  auto rMissing = runKeyboardBringup(1u, true, dummyFw, sizeof(dummyFw), rails, vrmOps, poll, bOps);
  CHECK(rMissing.outcome == BringupOutcome::fwUploadFailed);
  CHECK(mb.uploads == 1 && mb.rtProbes == PollPlan::kMaxProbeErrors);
  CHECK(poll.state == LinkState::absentParked && poll.nextPollMs() == 0);
  CHECK(rails.powerOff(vrmOps) == PowerRailStatus::ok);
  mb = MockBringup{};
  mb.hasRom = true;
  mb.hasRuntime = true;
  KeyboardBringupResult rUp = runKeyboardBringup(1u, true, dummyFw, sizeof(dummyFw), rails, vrmOps, poll, bOps);
  CHECK(rUp.outcome == BringupOutcome::fwUploadedAndRunning && rUp.uploadStatus == FwUploadStatus::ok);
  CHECK(rails.powered && mb.uploads == 1u && poll.state == LinkState::detachedIdle);

  // (e) muyu-keyboard=1 with MCU already running runtime firmware -> skips uploadFirmware() cleanly.
  mb = MockBringup{};
  mb.hasRuntime = true;
  KeyboardBringupResult rRt = runKeyboardBringup(1u, true, dummyFw, sizeof(dummyFw), rails, vrmOps, poll, bOps);
  CHECK(rRt.outcome == BringupOutcome::runtimeAlreadyAlive && mb.uploads == 0u);
  CHECK(rails.powered && poll.state == LinkState::detachedIdle);
}

#include "keyboard_runtime.inc"

int main() {
  testRuntimeService();
  testControlsAndWake();
  testPointerModes();
  testReleaseQueue();
  testFrameIntegrity();
  testDtbConstants();
  testBitI2c();
  testWn8030Protocol();
  testHallAndPollPlan();
  testHidDescriptors();
  testMtCompactV7Descriptors();
  testMtTrackerContacts();
  testFirmwareUpload();
  testSleepResumeRecovery();
  testPowerRailsAndZeroTouchDefault();
  if (gFailures == 0) {
    printf("PASS: MuyuKeyboard host tests (all checks passed)\n");
    return 0;
  }
  fprintf(stderr, "FAIL: %d check(s) failed\n", gFailures);
  return 1;
}
