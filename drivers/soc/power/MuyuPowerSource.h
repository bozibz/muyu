// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOService.h>
#include "MuyuBattmgrClient.h"

namespace muyupower {

// A USB-PD source draws on the battery even though the cable is attached.
enum class GaugePort : uint32_t { Unknown = 0, Detached = 1, Sink = 2, Source = 3 };

inline GaugePort gaugePort(const PortHint &hint)
{
    if (!hint.known) return GaugePort::Unknown;
    if (!hint.connected) return GaugePort::Detached;
    return hint.sink ? GaugePort::Sink : GaugePort::Source;
}

struct PublishOptions {
    bool emergencySleep = false;
    bool standbyGauge = false;
    GaugePort port = GaugePort::Unknown;
};

bool publishPowerSource(IOService *owner, const MuyuBatterySnapshot &snap, const PublishOptions &opts);
void invalidatePowerSource();
void wakePowerSource();

}  // namespace muyupower
