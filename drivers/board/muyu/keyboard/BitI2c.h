// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 xiaomipad7pro-macos contributors.
//
// Open-drain software I2C master for the Nanosic WN8030 keyboard cover bus
// (muyu: GPIO12 SDA / GPIO13 SCL). Drives a line low or releases it to its
// pull-up — never drives high. Supports clock stretching, repeated-START
// register reads, and 9-clock bus recovery.
#ifndef MUYU_KEYBOARD_BIT_I2C_H
#define MUYU_KEYBOARD_BIT_I2C_H

#include <stddef.h>
#include <stdint.h>

#ifdef KERNEL
#include <PianoSharedI2cLock.h>
#endif

namespace muyukb {

struct LineIo {
  void *ctx = nullptr;
  void (*sda)(void *ctx, bool release) = nullptr;
  void (*scl)(void *ctx, bool release) = nullptr;
  bool (*readSda)(void *ctx) = nullptr;
  bool (*readScl)(void *ctx) = nullptr;
  void (*delayUs)(void *ctx, unsigned us) = nullptr;
};

enum class I2cStatus : uint8_t {
  ok = 0,
  notConfigured,
  busBusy,
  stretchTimeout,
  nackAddress,
  nackData,
  lockFailed,
};

inline const char *i2cStatusName(I2cStatus s) {
  switch (s) {
  case I2cStatus::ok: return "ok";
  case I2cStatus::notConfigured: return "not configured";
  case I2cStatus::busBusy: return "bus held low";
  case I2cStatus::stretchTimeout: return "clock stretch timeout";
  case I2cStatus::nackAddress: return "no ack (address)";
  case I2cStatus::nackData: return "no ack (data)";
  case I2cStatus::lockFailed: return "lock failed";
  }
  return "unknown";
}

class BitI2c {
 public:
  void configure(const LineIo &io, unsigned halfBitUs = 2u, unsigned stretchTimeoutUs = 5000u) {
    io_ = io;
    halfUs_ = halfBitUs < 1u ? 1u : (halfBitUs > 50u ? 50u : halfBitUs);
    stretchUs_ = stretchTimeoutUs < 10u ? 10u : stretchTimeoutUs;
    failedByte = 0;
  }

  unsigned failedByte = 0;

  bool recover() {
#ifdef KERNEL
    pianoaudio::SharedI2cLock guard;
    if (!guard) return false;
#endif
    return recoverLocked();
  }

  I2cStatus write(uint8_t addr7, const uint8_t *data, size_t len) {
#ifdef KERNEL
    pianoaudio::SharedI2cLock guard;
    if (!guard) return I2cStatus::lockFailed;
#endif
    return writeLocked(addr7, data, len);
  }

  I2cStatus read(uint8_t addr7, uint8_t *out, size_t len) {
#ifdef KERNEL
    pianoaudio::SharedI2cLock guard;
    if (!guard) return I2cStatus::lockFailed;
#endif
    return readLocked(addr7, out, len);
  }

  I2cStatus readReg(uint8_t addr7, uint8_t reg, uint8_t *out, size_t len) {
#ifdef KERNEL
    pianoaudio::SharedI2cLock guard;
    if (!guard) return I2cStatus::lockFailed;
#endif
    return readRegLocked(addr7, reg, out, len);
  }

 private:
  LineIo io_{};
  unsigned halfUs_ = 2u;
  unsigned stretchUs_ = 5000u;

  bool ready() const {
    return io_.sda && io_.scl && io_.readSda && io_.readScl && io_.delayUs;
  }

  void delay() const { io_.delayUs(io_.ctx, halfUs_); }

  bool waitSclHigh() const {
    io_.scl(io_.ctx, true);
    unsigned waited = 0;
    while (!io_.readScl(io_.ctx)) {
      if (waited >= stretchUs_) return false;
      io_.delayUs(io_.ctx, 1u);
      ++waited;
    }
    return true;
  }

  I2cStatus start() const {
    io_.sda(io_.ctx, true);
    if (!waitSclHigh()) return I2cStatus::stretchTimeout;
    delay();
    if (!io_.readSda(io_.ctx)) return I2cStatus::busBusy;
    io_.sda(io_.ctx, false);
    delay();
    io_.scl(io_.ctx, false);
    delay();
    return I2cStatus::ok;
  }

  I2cStatus restart() const {
    io_.sda(io_.ctx, true);
    delay();
    if (!waitSclHigh()) return I2cStatus::stretchTimeout;
    delay();
    if (!io_.readSda(io_.ctx)) return I2cStatus::busBusy;
    io_.sda(io_.ctx, false);
    delay();
    io_.scl(io_.ctx, false);
    delay();
    return I2cStatus::ok;
  }

  bool stop() const {
    io_.sda(io_.ctx, false);
    delay();
    const bool ok = waitSclHigh();
    delay();
    io_.sda(io_.ctx, true);
    delay();
    return ok;
  }

  I2cStatus sendByte(uint8_t value, bool isAddress) const {
    for (int bit = 7; bit >= 0; --bit) {
      io_.sda(io_.ctx, ((value >> bit) & 1u) != 0);
      delay();
      if (!waitSclHigh()) return I2cStatus::stretchTimeout;
      delay();
      io_.scl(io_.ctx, false);
    }
    io_.sda(io_.ctx, true);
    delay();
    if (!waitSclHigh()) return I2cStatus::stretchTimeout;
    const bool acked = !io_.readSda(io_.ctx);
    delay();
    io_.scl(io_.ctx, false);
    if (!acked) return isAddress ? I2cStatus::nackAddress : I2cStatus::nackData;
    return I2cStatus::ok;
  }

  I2cStatus recvByte(uint8_t *out, bool sendAck) const {
    uint8_t v = 0;
    io_.sda(io_.ctx, true);
    for (int bit = 7; bit >= 0; --bit) {
      delay();
      if (!waitSclHigh()) return I2cStatus::stretchTimeout;
      if (io_.readSda(io_.ctx)) v = static_cast<uint8_t>(v | (1u << bit));
      delay();
      io_.scl(io_.ctx, false);
    }
    io_.sda(io_.ctx, !sendAck);
    delay();
    if (!waitSclHigh()) return I2cStatus::stretchTimeout;
    delay();
    io_.scl(io_.ctx, false);
    io_.sda(io_.ctx, true);
    *out = v;
    return I2cStatus::ok;
  }

  bool recoverLocked() {
    if (!ready()) return false;
    io_.sda(io_.ctx, true);
    io_.scl(io_.ctx, true);
    delay();
    for (unsigned i = 0; i < 9u && !io_.readSda(io_.ctx); ++i) {
      io_.scl(io_.ctx, false);
      delay();
      if (!waitSclHigh()) return false;
      delay();
    }
    const bool stopped = stop();
    return stopped && io_.readSda(io_.ctx) && io_.readScl(io_.ctx);
  }

  I2cStatus writeLocked(uint8_t addr7, const uint8_t *data, size_t len) {
    failedByte = 0;
    if (!ready()) return I2cStatus::notConfigured;
    I2cStatus st = start();
    if (st != I2cStatus::ok) {
      stop();
      return st;
    }
    st = sendByte(static_cast<uint8_t>(addr7 << 1), true);
    if (st != I2cStatus::ok) {
      stop();
      return st;
    }
    for (size_t i = 0; i < len; ++i) {
      st = sendByte(data[i], false);
      if (st != I2cStatus::ok) {
        failedByte = static_cast<unsigned>(i);
        stop();
        return st;
      }
    }
    if (!stop()) return I2cStatus::stretchTimeout;
    return I2cStatus::ok;
  }

  I2cStatus readLocked(uint8_t addr7, uint8_t *out, size_t len) {
    failedByte = 0;
    if (!ready()) return I2cStatus::notConfigured;
    if (len > 0 && !out) return I2cStatus::notConfigured;
    I2cStatus st = start();
    if (st != I2cStatus::ok) {
      stop();
      return st;
    }
    st = sendByte(static_cast<uint8_t>((addr7 << 1) | 1u), true);
    if (st != I2cStatus::ok) {
      stop();
      return st;
    }
    for (size_t i = 0; i < len; ++i) {
      st = recvByte(&out[i], i + 1u < len);
      if (st != I2cStatus::ok) {
        failedByte = static_cast<unsigned>(i);
        stop();
        return st;
      }
    }
    if (!stop()) return I2cStatus::stretchTimeout;
    return I2cStatus::ok;
  }

  I2cStatus readRegLocked(uint8_t addr7, uint8_t reg, uint8_t *out, size_t len) {
    failedByte = 0;
    if (!ready()) return I2cStatus::notConfigured;
    if (len > 0 && !out) return I2cStatus::notConfigured;
    I2cStatus st = start();
    if (st != I2cStatus::ok) {
      stop();
      return st;
    }
    st = sendByte(static_cast<uint8_t>(addr7 << 1), true);
    if (st != I2cStatus::ok) {
      stop();
      return st;
    }
    st = sendByte(reg, false);
    if (st != I2cStatus::ok) {
      stop();
      return st;
    }
    st = restart();
    if (st != I2cStatus::ok) {
      stop();
      return st;
    }
    st = sendByte(static_cast<uint8_t>((addr7 << 1) | 1u), true);
    if (st != I2cStatus::ok) {
      stop();
      return st;
    }
    for (size_t i = 0; i < len; ++i) {
      st = recvByte(&out[i], i + 1u < len);
      if (st != I2cStatus::ok) {
        failedByte = static_cast<unsigned>(i);
        stop();
        return st;
      }
    }
    if (!stop()) return I2cStatus::stretchTimeout;
    return I2cStatus::ok;
  }
};

}  // namespace muyukb

#endif  // MUYU_KEYBOARD_BIT_I2C_H
