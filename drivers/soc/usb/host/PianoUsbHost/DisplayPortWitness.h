// SPDX-License-Identifier: BSD-2-Clause-Patent
// Port 0, Muyu. Observe the single PMIC owner without sending an additional
// PAN ACK, touching the AUX switch or assigning the QMP PHY to another client.
#pragma once
#include <stdint.h>
#include "PmicSnapshot.h"
#include "Ucsi.h"

namespace pianousbhost {

enum class SinkPhase : uint8_t {
  Stale, Detached, AwaitingPan, OtherMux, Invalid, HpdLow, HpdHigh
};

struct DisplayPortWitness {
  SinkPhase phase = SinkPhase::Stale;
  uint8_t cc = 0, mux = 0, lanes = 0, pin = 0;
  uint16_t svid = 0;
  bool hpd = false, lastIrq = false;
  uint64_t epoch = 0;
  uint32_t notices = 0;

  bool operator==(const DisplayPortWitness &) const = default;
  const char *name() const {
    switch (phase) {
      case SinkPhase::Stale: return "stale";
      case SinkPhase::Detached: return "detached";
      case SinkPhase::AwaitingPan: return "awaiting-pan";
      case SinkPhase::OtherMux: return "non-dp";
      case SinkPhase::Invalid: return "conflict";
      case SinkPhase::HpdLow: return "hpd-low";
      case SinkPhase::HpdHigh: return "hpd-high";
    }
    return "unknown";
  }
};

inline DisplayPortWitness displayPortWitness(const muyuadsp::PmicGlinkSnapshot &s, bool fresh) {
  using namespace pianoucsi;
  DisplayPortWitness v;
  v.epoch = s.epoch;
  v.notices = s.panNotifies;
  if (!fresh || !s.channelUp || !s.ucsiReady || s.ucsiFailed) return v;
  if (!s.ucsiConnected) {
    v.phase = SinkPhase::Detached;
    return v;
  }
  if (!s.panSeen) {
    v.phase = SinkPhase::AwaitingPan;
    return v;
  }
  v.svid = s.panSvid;
  v.mux = s.panMux;
  v.cc = s.panOrientation;
  if (s.panMux != kMuxDp4 && s.panMux != kMuxUsb3Dp) {
    v.phase = SinkPhase::OtherMux;
    return v;
  }
  v.phase = SinkPhase::Invalid;
  if (v.svid != kSvidDp || (v.cc != 1 && v.cc != 2) ||
      (s.ucsiOrientation && s.ucsiOrientation != v.cc)) return v;
  v.pin = s.panDp & 0x3fu;
  v.hpd = (s.panDp & 0x40u) != 0;
  v.lastIrq = (s.panDp & 0x80u) != 0;
  // Never infer HPD from the mux alone. A low indication can carry pin 0.
  if (!v.hpd) {
    v.phase = SinkPhase::HpdLow;
    return v;
  }
  if (s.panMux == kMuxDp4 && (v.pin == 3u || v.pin == 5u)) v.lanes = 4;
  if (s.panMux == kMuxUsb3Dp && v.pin == 4u) v.lanes = 2;
  if (v.lanes) v.phase = SinkPhase::HpdHigh;
  return v;
}
}  // namespace pianousbhost
