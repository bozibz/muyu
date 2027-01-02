// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOService.h>
#include "PmicSnapshot.h"

// Boot-lifetime compatibility surface. USB retains its audio provider and properties.
void muyu_power_bind_host(IOService *host);
void muyu_power_host_ready();
void muyu_power_port_snapshot(muyuadsp::PmicGlinkSnapshot *out);
void muyu_power_set_usb_role_monitor(bool enabled);
IOReturn muyu_power_properties(OSDictionary *dict);
bool muyu_power_request_dock_host(uint64_t epoch);
