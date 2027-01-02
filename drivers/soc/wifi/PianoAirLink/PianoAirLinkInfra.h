// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shadow macOS 27.3 (26C5035r) IO80211InfraProtocol attached privately as
// PianoAirLinkController's _primaryInterface so IO80211AWDLPeerManager can
// query country code, 5 GHz channel table, HT/VHT capabilities, SIB coex
// status, and live PianoWifi en0 STA channel without creating a BSD en*
// interface or registering in IORegistry.
#pragma once

#include "AppleInfraProtocol26C5035r.h"
#include "PianoAirLinkState.h"

#include <net/kpi_interface.h>

class IO80211Controller;

#define PIANO_INFRA_IMPL_getCHANNEL 1
#define PIANO_INFRA_IMPL_getOP_MODE 1
#define PIANO_INFRA_IMPL_getSUPPORTED_CHANNELS 1
#define PIANO_INFRA_IMPL_getHW_SUPPORTED_CHANNELS 1
#define PIANO_INFRA_IMPL_getHT_CAPABILITY 1
#define PIANO_INFRA_IMPL_getVHT_CAPABILITY 1
#define PIANO_INFRA_IMPL_getCHANNELS_INFO 1
#define PIANO_INFRA_IMPL_getCOUNTRY_CHANNELS_INFO 1
#define PIANO_INFRA_IMPL_getSIB_COEX_STATUS 1

class PianoAirLinkInfra : public IO80211InfraProtocol {
  OSDeclareDefaultStructors(PianoAirLinkInfra)

public:
  // Non-virtual lifecycle helpers invoked on PianoAirLinkController::start()/stop().
  bool initShadow(IO80211Controller *controller);
  void detachShadow();
  // Takes the name of the station interface, which getVIRTUAL_IF_PARENT reports as awdl0's parent.
  bool adoptBSDName(const char *name);

  // Overridden IOSkywalkNetworkInterface / IO80211SkywalkInterface / IO80211InfraInterface slots
  // (22, 293, 366, 367, 381, 382, 383, 385, 386, 387, 388, 389, 390, 439).
  void free() override;
  __ifnet *getBSDInterface() const override;
  void postMessage(unsigned int, void *, unsigned long, bool) override;
  void postMessageOutOfOrder(unsigned int, void *, unsigned long, bool) override;
  IO80211LinkState linkState() override;
  void setScanningState(unsigned int, bool, apple80211_scan_data *, int) override;
  void setDataPathState(bool) override;
  IO80211Controller *getController() override;
  IOReturn updateLinkParameters(apple80211_interface_availability *) override;
  void updateInterfaceCoexRiskPct(unsigned long long) override;
  void setLQM(unsigned long long) override;
  void updateLinkStatus() override;
  void updateLinkStatusGated() override;
  bool getAssocState() override;

  // Inherited pure virtual from IO80211InfraInterface (slot 483).
  IOReturn setMacAddress(mloAddrArray &addrs) override;

  // Implemented IO80211InfraProtocol pure virtuals consumed by IO80211AWDLPeerManager.
  IOReturn getCHANNEL(apple80211_channel_data *out) override;
  IOReturn getOP_MODE(apple80211_opmode_data *out) override;
  IOReturn getSUPPORTED_CHANNELS(apple80211_sup_channel_data *out) override;
  IOReturn getHW_SUPPORTED_CHANNELS(apple80211_sup_channel_data *out) override;
  IOReturn getHT_CAPABILITY(apple80211_ht_capability *out) override;
  IOReturn getVHT_CAPABILITY(apple80211_vht_capability *out) override;
  IOReturn getCHANNELS_INFO(apple80211_channels_info *out) override;
  IOReturn getCOUNTRY_CHANNELS_INFO(apple80211_channels_info *out) override;
  IOReturn getSIB_COEX_STATUS(apple80211_sib_coex_status *out) override;

  // Remaining IO80211InfraProtocol pure virtuals default to kIOReturnUnsupported.
#include "AppleInfraStubsDecl26C5035r.inc"

private:
  IO80211Controller *controller_ = nullptr;
  ifnet_t namingIfnet_ = nullptr;  // set only inside adoptBSDName()
};
