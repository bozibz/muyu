// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "SoundWire.h"

namespace muyucapture {

bool prepareWcd(SoundWire &bus);
bool setWcdCapture(SoundWire &bus, bool enable, unsigned adcGain = 0xffu);

} // namespace muyucapture
