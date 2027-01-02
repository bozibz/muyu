// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable dual-KTZ8866 backlight state machine for Xiaomi Pad 7 Pro (muyu, SM8635).
// Hardware protocol matched to stock msm_drm.ko ktz_update_status:
//   - Only writes registers 0x04 (LSB bits 2:0), 0x05 (MSB bits 10:3), and 0x08 (BL_EN bit 6 | sink mask).
//   - Never writes 0x01, 0x02, 0x03, 0x09 (LCD bias), 0x11, or 0x15.
#pragma once

#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

namespace muyubacklight {

constexpr uint8_t kRegDevId = 0x01u;
constexpr uint8_t kRegCfg1 = 0x02u;
constexpr uint8_t kRegCfg2 = 0x03u;
constexpr uint8_t kRegBrtLsb = 0x04u;
constexpr uint8_t kRegBrtMsb = 0x05u;
constexpr uint8_t kRegBlEn = 0x08u;
constexpr uint8_t kRegLcdBias1 = 0x09u;
constexpr uint8_t kRegFlags = 0x0fu;
constexpr uint8_t kBlEnBit = 0x40u;

struct LampState {
  unsigned code = 0u;
  uint8_t blEn = 0u;

  bool on() const { return (blEn & kBlEnBit) != 0u && (blEn & 0x3fu) != 0u; }
  // Clearing BL_EN bit 6 disables the KTZ8866 boost/sinks while preserving brightness code for 0x14 off-ramp.
  bool fullyOff() const { return (blEn & kBlEnBit) == 0u; }
};

// Enforce strict ordering: acquire SharedI2cLock -> mux TLMM pins -> run unlocked I2C op ->
// restore TLMM pins -> release SharedI2cLock. Never touches TLMM pins if lock acquisition fails.
template <class Lock, class Mux, class Op>
inline bool withLockedMux(Mux &&mux, Op &&op)
{
  Lock guard;
  if (!guard) return false;
  mux.enter();
  const bool ok = op();
  mux.exit();
  return ok;
}

struct PolicyState {
  enum class RequestKind { DisplayPower, Blank, Target, SystemAwake };

  bool ready = false;
  bool displayPower = false;
  bool systemAwake = true;
  bool policyBlank = false;
  unsigned target = 0u;
  uint64_t seq = 0u;
  uint64_t appliedSeq = 0u;
  bool appliedOk = true;
  uint32_t sleepSeq = 0u;

  bool wantOn() const { return ready && systemAwake && displayPower && !policyBlank && target != 0u; }
  unsigned wantCode() const { return wantOn() ? target : 0u; }

  // Records a request and reports whether a new I2C sync is needed when coalescing is enabled.
  // Unchanged effective hardware targets are coalesced if already cleanly applied or in flight,
  // while failed applies (appliedOk == false) and forced synchronous calls still trigger a sync.
  bool updateRequest(RequestKind kind, unsigned value, bool forceSync = false)
  {
    const bool prevOn = wantOn();
    const unsigned prevCode = wantCode();
    switch (kind) {
      case RequestKind::DisplayPower:
        displayPower = value != 0u;
        if (displayPower) policyBlank = false;
        break;
      case RequestKind::Blank:
        policyBlank = value != 0u;
        break;
      case RequestKind::Target:
        target = value;
        break;
      case RequestKind::SystemAwake:
        systemAwake = value != 0u;
        break;
    }
    const bool nextOn = wantOn();
    const unsigned nextCode = wantCode();
    if (!forceSync && nextOn == prevOn && nextCode == prevCode && (seq != appliedSeq || appliedOk)) {
      return false;
    }
    ++seq;
    return true;
  }
};

template <class Io>
inline bool readLampState(Io &io, unsigned i, LampState &s)
{
  uint8_t lo = 0u, hi = 0u;
  if (!io.read(i, kRegBlEn, s.blEn) || !io.read(i, kRegBrtLsb, lo) || !io.read(i, kRegBrtMsb, hi)) {
    return false;
  }
  s.code = (unsigned(hi) << 3) | (lo & 7u);
  return true;
}

template <class Io>
inline bool applyLamps(Io &io, unsigned code, bool on, uint8_t kSinks, LampState out[2])
{
  LampState initial[2]{};
  if (!readLampState(io, 0u, initial[0]) || !readLampState(io, 1u, initial[1])) {
    return false;
  }

  const unsigned clamped = code > 2047u ? 2047u : code;
  const unsigned actual = on ? clamped : 0u;
  const bool wantOn = on && actual != 0u;
  const uint8_t wantBlEn = wantOn ? uint8_t(kBlEnBit | kSinks) : uint8_t(kSinks);

  if (wantOn) {
    // Pass 1: program brightness registers on BOTH ICs before enabling BL_EN on either IC
    // (eliminates transient half-panel brightness mismatch on wake/step).
    for (unsigned i = 0u; i < 2u; ++i) {
      const bool turningOn = !initial[i].on();
      if (turningOn || initial[i].code != actual) {
        if (!io.write(i, kRegBrtLsb, uint8_t(actual & 7u)) ||
            !io.write(i, kRegBrtMsb, uint8_t(actual >> 3))) {
          return false;
        }
      }
    }
    // Pass 2: enable BL_EN on both ICs after both brightness codes are programmed.
    for (unsigned i = 0u; i < 2u; ++i) {
      const bool turningOn = !initial[i].on();
      if (turningOn || initial[i].blEn != wantBlEn) {
        if (!io.write(i, kRegBlEn, wantBlEn)) {
          return false;
        }
      }
    }
  } else {
    // Clear BL_EN bit 6 ONLY on display off; do NOT write code=0 so KTZ8866 hardware 0x14
    // smooth off-ramp fades out cleanly instead of snapping dark.
    for (unsigned i = 0u; i < 2u; ++i) {
      if (initial[i].blEn != wantBlEn) {
        if (!io.write(i, kRegBlEn, wantBlEn)) {
          return false;
        }
      }
    }
  }

  bool complete = true;
  for (unsigned i = 0u; i < 2u; ++i) {
    if (!readLampState(io, i, out[i])) {
      complete = false;
      continue;
    }
    if (out[i].blEn != wantBlEn) {
      complete = false;
    }
    if (wantOn && out[i].code != actual) {
      complete = false;
    }
  }
  return complete;
}

template <class Io, class NextDesired, class OnApplied>
inline bool syncLamps(Io &io, uint8_t kSinks, NextDesired &&nextDesired, OnApplied &&onApplied,
                      LampState readback[2], unsigned maxRetries = 2u)
{
  bool lastOk = false;
  for (;;) {
    bool ready = false, on = false;
    unsigned code = 0u;
    uint64_t seq = 0u;
    nextDesired(ready, code, on, seq);
    if (!ready) {
      return false;
    }
    bool done = false;
    for (unsigned attempt = 0u; attempt <= maxRetries; ++attempt) {
      done = applyLamps(io, code, on, kSinks, readback);
      if (done) {
        break;
      }
      bool r2 = false, on2 = false;
      unsigned c2 = 0u;
      uint64_t seq2 = 0u;
      nextDesired(r2, c2, on2, seq2);
      if (!r2 || seq2 != seq) {
        break;
      }
      if (attempt < maxRetries) {
        if constexpr (requires(Io &x) { x.recover(); }) {
          io.recover();
        }
      }
    }
    onApplied(seq, done, code, on, readback);
    lastOk = done;

    bool rNext = false, onNext = false;
    unsigned cNext = 0u;
    uint64_t seqNext = 0u;
    nextDesired(rNext, cNext, onNext, seqNext);
    if (!rNext || seqNext == seq) {
      break;
    }
  }
  return lastOk;
}

template <class Point>
inline unsigned nearestIndex(const Point *table, unsigned count, uint32_t value, bool byCode)
{
  if (!table || count == 0u) return 0u;
  unsigned first = 0u, last = count - 1u;
  auto at = [&](unsigned n) -> uint32_t { return byCode ? uint32_t(table[n].code) : table[n].nits; };
  if (value <= at(first)) return first;
  if (value >= at(last)) return last;
  while (last - first > 1u) {
    const unsigned mid = (first + last) / 2u;
    if (at(mid) < value) first = mid;
    else last = mid;
  }
  return (value - at(first)) <= (at(last) - value) ? first : last;
}

// Map a macOS brightness request (16.16 fixed-point nits, >= 0) to a full 11-bit KTZ8866 code
// via piecewise-linear interpolation across the calibration table (eliminates ~8-code quantization
// banding from 256-entry nearest-index lookup).
// At the slider's bottom macOS asks for 0 nits; clamp to table[0].code (the panel's lowest
// non-blank lit level) instead of 0 so a tablet without brightness keys never traps the user
// on a black screen. Turning the display off is an explicit displayPower / policyBlank request.
template <class Point>
inline bool codeForNits(const Point *table, unsigned count, int64_t value, unsigned &outCode)
{
  if (!table || count == 0u || value < 0) return false;
  const uint32_t clamped = value > INT32_MAX ? uint32_t(INT32_MAX) : uint32_t(value);
  if (count == 1u || clamped <= table[0].nits) {
    outCode = table[0].code;
    return true;
  }
  const unsigned lastIdx = count - 1u;
  if (clamped >= table[lastIdx].nits) {
    outCode = table[lastIdx].code;
    return true;
  }
  unsigned lo = 0u, hi = lastIdx;
  while (hi - lo > 1u) {
    const unsigned mid = (lo + hi) / 2u;
    if (table[mid].nits <= clamped) lo = mid;
    else hi = mid;
  }
  const uint32_t loNits = table[lo].nits;
  const uint32_t hiNits = table[hi].nits;
  const unsigned loCode = table[lo].code;
  const unsigned hiCode = table[hi].code;
  if (hiNits <= loNits || hiCode <= loCode) {
    outCode = loCode;
    return true;
  }
  const uint64_t spanNits = uint64_t(hiNits - loNits);
  const uint64_t num = uint64_t(clamped - loNits) * uint64_t(hiCode - loCode) + (spanNits / 2u);
  outCode = loCode + unsigned(num / spanNits);
  if (outCode > hiCode) outCode = hiCode;
  return true;
}

// Inverse piecewise-linear interpolation: map an 11-bit panel code to 16.16 fixed-point nits.
template <class Point>
inline uint32_t nitsForCode(const Point *table, unsigned count, unsigned code)
{
  if (!table || count == 0u || code == 0u) return 0u;
  if (count == 1u || code <= table[0].code) return table[0].nits;
  const unsigned lastIdx = count - 1u;
  if (code >= table[lastIdx].code) return table[lastIdx].nits;
  unsigned lo = 0u, hi = lastIdx;
  while (hi - lo > 1u) {
    const unsigned mid = (lo + hi) / 2u;
    if (table[mid].code <= code) lo = mid;
    else hi = mid;
  }
  const unsigned loCode = table[lo].code;
  const unsigned hiCode = table[hi].code;
  const uint32_t loNits = table[lo].nits;
  const uint32_t hiNits = table[hi].nits;
  if (hiCode <= loCode || hiNits <= loNits) return loNits;
  const uint64_t spanCode = uint64_t(hiCode - loCode);
  const uint64_t num = uint64_t(code - loCode) * uint64_t(hiNits - loNits) + (spanCode / 2u);
  return loNits + uint32_t(num / spanCode);
}

template <class Point>
inline unsigned stepTarget(const Point *table, unsigned count, unsigned currentCode, int delta, unsigned steps = 16u)
{
  if (!table || count == 0u) return 0u;
  if (delta == 0) return currentCode ? currentCode : table[0].code;
  const unsigned maxIdx = count - 1u;
  const unsigned stride = (steps && maxIdx >= steps) ? (maxIdx / steps) : 1u;
  const int curIdx = currentCode ? int(nearestIndex(table, count, currentCode, true)) : 0;
  int nextIdx = curIdx + delta * int(stride);
  if (nextIdx < 0) nextIdx = 0;
  if (nextIdx > int(maxIdx)) nextIdx = int(maxIdx);
  return table[unsigned(nextIdx)].code;
}

inline bool sleepBlankConfirmed(bool syncOk, const LampState s[2])
{
  return syncOk && s[0].fullyOff() && s[1].fullyOff();
}

inline const char *sleepCancelReason(bool syncOk, const LampState s[2])
{
  if (sleepBlankConfirmed(syncOk, s)) return nullptr;
  return !syncOk ? "backlight off sync failed" : "BL_EN did not clear";
}

inline void formatSleepLine(char *buf, size_t cap, uint32_t sleepSeq, bool readOk, const LampState s[2])
{
  if (!buf || !cap) return;
  const bool off = sleepBlankConfirmed(readOk, s);
  snprintf(buf, cap,
           "MuyuBacklight: sleep #%u: lamps %s (code %u/%u, bl_en 0x%x/0x%x)",
           sleepSeq, off ? "off" : "ON", s[0].code, s[1].code, unsigned(s[0].blEn), unsigned(s[1].blEn));
}

}  // namespace muyubacklight
