// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

namespace muyucapture {

// Invoked after capture PRM clocks are held; owner is the owning IOService.
int captureHardwareOn(void *owner);
// Only the explicit, exclusive mic self-test selects either of these actions.
// Both retain the standard DP1 and DMA channel layout.
int captureTestAmic1(void *owner);
int captureTestAmic5(void *owner);
int captureHardwareOff(void *owner);
void setCaptureHardwareGain(int adcGain, int decGain);
void setCaptureHardwareEnabled(bool enabled);
bool isCaptureHardwareEnabled();
void captureHardwareOnDspReconnect(void *owner);

} // namespace muyucapture
