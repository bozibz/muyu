// SPDX-License-Identifier: BSD-2-Clause-Patent
// Frame arrival / late-frame histogram telemetry and opt-in adaptive early_done completion mode
// for NativeGopDisplay. Ported cleanly from Snapintosh/SnapAdreno src/AdrenoDisplayEarlyDone.h (MIT).
//
// Modes (boot-arg native-gop-display-early-done, runtime sysctl machdep.native_gop_display_early_done):
//   0 (default): off — preserve existing completion semantics (telemetry still records read-only).
//   1: always — complete safe copy-mode layer-0 swaps immediately (holding screen until next VBL tick).
//   2: adaptive — engage early completion for holdMs after each late frame (default 500 ms).
//
// Portable (no kernel headers): tested by tests/gop_host.cpp.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

namespace gopearly {

enum Mode : uint32_t {
  kModeOff = 0,
  kModeAlways = 1,
  kModeAdaptive = 2,
};

constexpr unsigned kArrivalBins = 9;   // 2 ms buckets: [0,2), [2,4), ..., [14,16), [16+) ms
constexpr unsigned kLateBins = 4;      // [0,2), [2,4), [4,8), [8+) ms
constexpr uint32_t kDefaultHoldMs = 500;
constexpr uint32_t kMinHoldMs = 50;
constexpr uint32_t kMaxHoldMs = 10000;

struct State {
  uint32_t mode = kModeOff;
  uint64_t period = 0;      // one refresh in caller's time units (ns)
  uint64_t hold = 0;        // adaptive engagement hold duration in caller's time units (ns)
  uint64_t ms = 1000000ull; // one millisecond in caller's time units
  uint64_t lastTick = 0;
  uint32_t tickMissed = 0;
  uint64_t until = 0;

  // Current reporting window
  uint64_t early = 0, late = 0, engages = 0, arrivals = 0, ahead = 0;
  uint64_t arr[kArrivalBins] = {};
  uint64_t lat[kLateBins] = {};

  // Cumulative totals (for read-only sysctl / IORegistry inspection)
  uint64_t totalEarly = 0, totalLate = 0, totalEngages = 0, totalArrivals = 0, totalAhead = 0;
  uint64_t totalArr[kArrivalBins] = {};
  uint64_t totalLat[kLateBins] = {};

  void init(uint32_t m, uint64_t periodUnits, uint64_t holdUnits, uint64_t msUnits = 1000000ull)
  {
    *this = State{};
    mode = m <= kModeAdaptive ? m : kModeOff;
    period = periodUnits;
    hold = holdUnits;
    ms = msUnits ? msUnits : 1;
  }

  void setMode(uint32_t m)
  {
    mode = m <= kModeAdaptive ? m : kModeOff;
    if (mode != kModeAdaptive)
      until = 0;
  }

  void resetTiming()
  {
    lastTick = 0;
    tickMissed = 0;
    until = 0;
  }

  bool active(uint64_t now) const
  {
    if (mode == kModeAlways)
      return true;
    return mode == kModeAdaptive && until != 0 && now < until;
  }

  // Called on every proceeding VBL tick (not an arrival re-arm).
  // hadFrame: a frame was on screen for the refresh ending at this tick.
  // served: a layer-0 swap started or stayed queued for this tick.
  void onTick(uint64_t now, bool hadFrame, bool served)
  {
    lastTick = now;
    tickMissed = (hadFrame && !served) ? 1u : 0u;
  }

  // Called when a layer-0 swap is first seen pending outside a VBL tick.
  // alone: true when it is the only pending swap (otherwise WindowServer is already ahead).
  // Returns true if the arrival was classified as a late frame.
  bool onArrival(uint64_t now, bool alone)
  {
    if (!alone) {
      ++ahead;
      ++totalAhead;
      return false;
    }
    if (!lastTick || now < lastTick)
      return false;
    const uint64_t d = now - lastTick;
    const uint64_t twoMs = 2ull * ms;
    uint64_t bin = d / twoMs;
    if (bin >= kArrivalBins)
      bin = kArrivalBins - 1;
    ++arrivals;
    ++totalArrivals;
    ++arr[bin];
    ++totalArr[bin];

    const bool isLate = tickMissed && period && d < period;
    tickMissed = 0;  // count at most one late frame per missed tick
    if (!isLate)
      return false;

    const unsigned lbin = d < 2ull * ms ? 0u : d < 4ull * ms ? 1u : d < 8ull * ms ? 2u : 3u;
    ++late;
    ++totalLate;
    ++lat[lbin];
    ++totalLat[lbin];

    if (mode == kModeAdaptive) {
      if (!active(now)) {
        ++engages;
        ++totalEngages;
      }
      until = now + hold;
    }
    return true;
  }

  void completed()
  {
    ++early;
    ++totalEarly;
  }

  void nextWindow()
  {
    early = late = engages = arrivals = ahead = 0;
    memset(arr, 0, sizeof arr);
    memset(lat, 0, sizeof lat);
  }

  int formatSummary(char *buf, size_t cap, uint64_t now, bool totals) const
  {
    const uint64_t e = totals ? totalEarly : early;
    const uint64_t l = totals ? totalLate : late;
    const uint64_t g = totals ? totalEngages : engages;
    const uint64_t rv = totals ? totalArrivals : arrivals;
    const uint64_t ah = totals ? totalAhead : ahead;
    const uint64_t *a = totals ? totalArr : arr;
    const uint64_t *lt = totals ? totalLat : lat;
    return snprintf(buf, cap,
                    "mode=%u on=%d early=%llu late=%llu eng=%llu arrivals=%llu ahead=%llu "
                    "arr=%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu lat=%llu/%llu/%llu/%llu",
                    mode, active(now) ? 1 : 0,
                    (unsigned long long)e, (unsigned long long)l, (unsigned long long)g,
                    (unsigned long long)rv, (unsigned long long)ah,
                    (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2],
                    (unsigned long long)a[3], (unsigned long long)a[4], (unsigned long long)a[5],
                    (unsigned long long)a[6], (unsigned long long)a[7], (unsigned long long)a[8],
                    (unsigned long long)lt[0], (unsigned long long)lt[1],
                    (unsigned long long)lt[2], (unsigned long long)lt[3]);
  }
};

}  // namespace gopearly
