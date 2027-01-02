// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "Ucsi.h"

namespace muyuadsp {
// Serialized by the PMIC owner. A PAN can precede the first connected status.
struct ConnectorEpoch {
  uint64_t id = 1, swapped = 0;
  bool connected = false, provider = false;
  uint8_t partner = 0;
  int orientation = -1;
  bool commit(const pianoucsi::ConnectorStatus &s)
  {
    const bool attached = s.valid && s.connected;
    const bool changed = connected && (!attached || provider != s.provider || partner != s.partnerType ||
        (orientation >= 0 && s.orientation >= 0 && orientation != s.orientation));
    if (changed) ++id;
    connected = attached;
    partner = s.partnerType;
    provider = s.provider;
    orientation = s.orientation;
    return changed || !attached;
  }
  bool maySwap(uint64_t expected, uint64_t stamp, uint64_t now, uint8_t powerMode) const
  {
    return expected == id && swapped != id && connected && !provider && partner == pianoucsi::kPartnerDfp &&
           powerMode == pianoucsi::kModePd && stamp && now >= stamp && now - stamp <= 3000;
  }
};
} // namespace muyuadsp
