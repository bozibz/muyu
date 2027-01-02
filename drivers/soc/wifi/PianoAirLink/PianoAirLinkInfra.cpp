// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shadow IO80211InfraProtocol for PianoAirLinkController.
// Never registers a BSD interface, Skywalk channel, or IORegistry service so
// PianoWifi80211 retains exclusive ownership of en0.
#include "PianoAirLinkInfra.h"
#include "PianoWifiRadio.h"

namespace {

// Exported non-virtual setter in 26C5035r IO80211Family (sets _ivars->_role).
extern "C" void appleSetInterfaceRole(IO80211SkywalkInterface *iface, unsigned int role)
    __asm__("__ZN23IO80211SkywalkInterface16setInterfaceRoleEj");

// Non-virtual in 26C5035r IO80211Family: names itself after getBSDInterface() once and keeps that name.
extern "C" const char *appleBSDName(IO80211SkywalkInterface *iface)
    __asm__("__ZN23IO80211SkywalkInterface10getBSDNameEv");

constexpr unsigned int kInfraInterfaceRole = 1u;

}  // namespace

OSDefineMetaClassAndStructors(PianoAirLinkInfra, IO80211InfraProtocol)

bool PianoAirLinkInfra::initShadow(IO80211Controller *controller)
{
  if (!controller) return false;
  if (!IO80211InfraInterface::init()) return false;
  __atomic_store_n(&controller_, controller, __ATOMIC_RELEASE);
  appleSetInterfaceRole(this, kInfraInterfaceRole);
  return true;
}

void PianoAirLinkInfra::detachShadow()
{
  __atomic_store_n(&controller_, static_cast<IO80211Controller *>(nullptr), __ATOMIC_RELEASE);
}

// en0 belongs to PianoWifiEthernet. The shadow lends its ifnet to the naming call only, so no Skywalk
// path (reportLinkStatus, enable, setLinkLayerAddress) can reach en0 through the shadow.
bool PianoAirLinkInfra::adoptBSDName(const char *name)
{
  ifnet_t ifp = nullptr;
  if (ifnet_find_by_name(name, &ifp) != 0) return false;
  namingIfnet_ = ifp;
  const bool named = strcmp(appleBSDName(this), name) == 0;
  namingIfnet_ = nullptr;
  ifnet_release(ifp);
  return named;
}

__ifnet *PianoAirLinkInfra::getBSDInterface() const
{
  return namingIfnet_;
}

void PianoAirLinkInfra::free()
{
  detachShadow();
  IO80211InfraInterface::free();
}

void PianoAirLinkInfra::postMessage(unsigned int, void *, unsigned long, bool) {}

void PianoAirLinkInfra::postMessageOutOfOrder(unsigned int, void *, unsigned long, bool) {}

IO80211LinkState PianoAirLinkInfra::linkState()
{
  // Binary-verified 26C5035r IO80211InfraInterface::setLinkStateInternal: 1 = down, 2 = up.
  return static_cast<IO80211LinkState>(getAssocState() ? 2u : 1u);
}

void PianoAirLinkInfra::setScanningState(unsigned int, bool, apple80211_scan_data *, int) {}

void PianoAirLinkInfra::setDataPathState(bool) {}

IO80211Controller *PianoAirLinkInfra::getController()
{
  return __atomic_load_n(&controller_, __ATOMIC_ACQUIRE);
}

IOReturn PianoAirLinkInfra::updateLinkParameters(apple80211_interface_availability *)
{
  return kIOReturnSuccess;
}

void PianoAirLinkInfra::updateInterfaceCoexRiskPct(unsigned long long) {}

void PianoAirLinkInfra::setLQM(unsigned long long) {}

void PianoAirLinkInfra::updateLinkStatus() {}

void PianoAirLinkInfra::updateLinkStatusGated() {}

bool PianoAirLinkInfra::getAssocState()
{
  if (!getController()) return false;
  piano_wifi_sta_state sta{};
  return piano_wifi_awdl_get_sta_state(&sta) == 0 && sta.associated != 0u;
}

IOReturn PianoAirLinkInfra::setMacAddress(mloAddrArray &)
{
  return kIOReturnUnsupported;
}

IOReturn PianoAirLinkInfra::getCHANNEL(apple80211_channel_data *out)
{
  if (!out) return kIOReturnBadArgument;
  if (!getController()) return kIOReturnNotReady;
  piano_wifi_sta_state sta{};
  if (piano_wifi_awdl_get_sta_state(&sta) != 0) return kIOReturnNotReady;
  return piano_airlink::fillInfraChannelData(out, 16u, sta) ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn PianoAirLinkInfra::getOP_MODE(apple80211_opmode_data *out)
{
  if (!out) return kIOReturnBadArgument;
  return piano_airlink::fillOpModeData(out, 8u) ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn PianoAirLinkInfra::getSUPPORTED_CHANNELS(apple80211_sup_channel_data *out)
{
  if (!out) return kIOReturnBadArgument;
  return piano_airlink::fillSupportedChannels(reinterpret_cast<uint8_t *>(out),
                                              piano_airlink::kSupportedChannelsMinBytes)
             ? kIOReturnSuccess
             : kIOReturnBadArgument;
}

IOReturn PianoAirLinkInfra::getHW_SUPPORTED_CHANNELS(apple80211_sup_channel_data *out)
{
  return getSUPPORTED_CHANNELS(out);
}

IOReturn PianoAirLinkInfra::getHT_CAPABILITY(apple80211_ht_capability *out)
{
  if (!out) return kIOReturnBadArgument;
  return piano_airlink::fillHtCapability(out, 32u, getController() != nullptr)
             ? kIOReturnSuccess
             : kIOReturnNotReady;
}

IOReturn PianoAirLinkInfra::getVHT_CAPABILITY(apple80211_vht_capability *out)
{
  if (!out) return kIOReturnBadArgument;
  return piano_airlink::fillVhtCapability(out, 18u, getController() != nullptr)
             ? kIOReturnSuccess
             : kIOReturnNotReady;
}

IOReturn PianoAirLinkInfra::getCHANNELS_INFO(apple80211_channels_info *out)
{
  if (!out) return kIOReturnBadArgument;
  return piano_airlink::fillChannelsInfo(reinterpret_cast<uint8_t *>(out),
                                         piano_airlink::kChannelsInfoBytes)
             ? kIOReturnSuccess
             : kIOReturnBadArgument;
}

IOReturn PianoAirLinkInfra::getCOUNTRY_CHANNELS_INFO(apple80211_channels_info *out)
{
  return getCHANNELS_INFO(out);
}

IOReturn PianoAirLinkInfra::getSIB_COEX_STATUS(apple80211_sib_coex_status *out)
{
  if (!out) return kIOReturnBadArgument;
  return piano_airlink::fillSibCoexStatus(out, 8u) ? kIOReturnSuccess : kIOReturnBadArgument;
}

#include "AppleInfraStubsDef26C5035r.inc"
