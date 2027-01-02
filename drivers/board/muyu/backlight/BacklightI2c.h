// SPDX-License-Identifier: BSD-2-Clause-Patent
// Unlocked software bit-banged I2C master for MuyuBacklight (dual KTZ8866).
// Caller MUST hold pianoaudio::SharedI2cLock across TLMM pin mux -> transfer -> TLMM pin restore
// so GPIO 52/53 muxing never races shared I2C users and SharedI2cLock is never acquired recursively.
#pragma once

#include <stdint.h>

namespace muyubacklight {

struct LineIo {
  void *ctx;
  void (*sda)(void *ctx, bool release);
  void (*scl)(void *ctx, bool release);
  bool (*readSda)(void *ctx);
  bool (*readScl)(void *ctx);
  void (*delayUs)(void *ctx, unsigned us);
};

enum class I2c : uint8_t { ok, nackAddress, nackData, busBusy, stretchTimeout };

class BitI2c {
 public:
  void configure(const LineIo &io, unsigned halfUs, unsigned stretchUs)
  {
    io_ = io;
    half_ = halfUs;
    stretch_ = stretchUs;
  }

  unsigned failedByte = 0;

  // Frees a bus a device holds (SDA low): up to nine clocks until SDA is released, then a STOP.
  // Caller holds SharedI2cLock and has already muxed the pins open-drain.
  bool recoverUnlocked()
  {
    io_.sda(io_.ctx, true);
    for (unsigned i = 0; i < 9 && !io_.readSda(io_.ctx); ++i) {
      io_.scl(io_.ctx, false);
      wait();
      if (!sclHigh()) return false;
      wait();
    }
    if (!stop()) return false;
    return io_.readSda(io_.ctx) && io_.readScl(io_.ctx);
  }

  // START, address+W, bytes, STOP. Caller holds SharedI2cLock and pin mux.
  I2c writeUnlocked(uint8_t address, const uint8_t *bytes, unsigned n)
  {
    return runUnlocked(address, bytes, n, nullptr, 0);
  }

  // START, address+W, register bytes, repeated START, address+R, n bytes, STOP.
  // Caller holds SharedI2cLock and pin mux.
  I2c writeReadUnlocked(uint8_t address, const uint8_t *w, unsigned wn, uint8_t *r, unsigned rn)
  {
    return runUnlocked(address, w, wn, r, rn);
  }

 private:
  I2c runUnlocked(uint8_t address, const uint8_t *w, unsigned wn, uint8_t *r, unsigned rn)
  {
    if ((!io_.readSda(io_.ctx) || !io_.readScl(io_.ctx)) && !recoverUnlocked()) return I2c::busBusy;
    const I2c result = transfer(address, w, wn, r, rn);
    const bool stopped = stop();
    io_.delayUs(io_.ctx, 2u * half_ + 4u);  // bus free time
    if (result == I2c::ok && !stopped) return I2c::stretchTimeout;
    return result;
  }

  I2c transfer(uint8_t address, const uint8_t *w, unsigned wn, uint8_t *r, unsigned rn)
  {
    I2c e = I2c::ok;
    failedByte = 0;
    if (wn || !rn) {
      if (!start()) return I2c::busBusy;
      if (!writeByte(uint8_t(address << 1), &e)) return e != I2c::ok ? e : I2c::nackAddress;
      for (unsigned i = 0; i < wn; ++i) {
        if (!writeByte(w[i], &e)) {
          failedByte = i + 1;
          return e != I2c::ok ? e : I2c::nackData;
        }
      }
    }
    if (!rn) return I2c::ok;
    if (!start()) return I2c::busBusy;  // (repeated) START
    if (!writeByte(uint8_t((address << 1) | 1u), &e)) return e != I2c::ok ? e : I2c::nackAddress;
    for (unsigned i = 0; i < rn; ++i) {
      if (!readByte(&r[i], i + 1 < rn, &e)) return e;
    }
    return I2c::ok;
  }

  void wait() { io_.delayUs(io_.ctx, half_); }

  bool sclHigh()
  {
    io_.scl(io_.ctx, true);
    for (unsigned waited = 0; !io_.readScl(io_.ctx); waited += 5u) {
      if (waited >= stretch_) return false;
      io_.delayUs(io_.ctx, 5u);
    }
    return true;
  }

  // START or repeated START: SDA falls while SCL is high; leaves SCL low.
  bool start()
  {
    io_.sda(io_.ctx, true);
    wait();
    if (!sclHigh()) return false;
    wait();
    if (!io_.readSda(io_.ctx)) return false;  // someone else holds SDA
    io_.sda(io_.ctx, false);
    wait();
    io_.scl(io_.ctx, false);
    wait();
    return true;
  }

  // STOP: pull SCL low BEFORE driving SDA low so SDA falling never generates a spurious START.
  bool stop()
  {
    io_.scl(io_.ctx, false);
    wait();
    io_.sda(io_.ctx, false);
    wait();
    const bool high = sclHigh();
    wait();
    io_.sda(io_.ctx, true);
    wait();
    return high;
  }

  // One bit, SCL low on entry and exit; returns SDA as sampled while SCL was high.
  bool bit(bool release, I2c *e)
  {
    io_.sda(io_.ctx, release);
    wait();
    if (!sclHigh()) {
      *e = I2c::stretchTimeout;
      return false;
    }
    wait();
    const bool level = io_.readSda(io_.ctx);
    io_.scl(io_.ctx, false);
    return level;
  }

  bool writeByte(uint8_t byte, I2c *e)
  {
    for (int i = 7; i >= 0; --i) {
      bit(((byte >> i) & 1u) != 0u, e);
      if (*e != I2c::ok) return false;
    }
    const bool nack = bit(true, e);
    return *e == I2c::ok && !nack;
  }

  bool readByte(uint8_t *byte, bool ack, I2c *e)
  {
    uint8_t v = 0;
    for (int i = 0; i < 8; ++i) {
      v = uint8_t((v << 1) | (bit(true, e) ? 1u : 0u));
      if (*e != I2c::ok) return false;
    }
    bit(!ack, e);
    *byte = v;
    return *e == I2c::ok;
  }

  LineIo io_ = {};
  unsigned half_ = 5u, stretch_ = 20000u;
};

}  // namespace muyubacklight
