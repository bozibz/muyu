// SPDX-License-Identifier: BSD-2-Clause-Patent
// Concrete macOS 27.3 (26C5035r) IO80211AWDLProtocol implementation for awdl0.
// Owns Skywalk 4-queue/2-pool datapath, MTU 1500 ifnet override, AWDL control
// state, action frame BPF tap RX injection, and PianoWifi radio bridge binding.
#pragma once

#include "AppleAwdlProtocol26C5035r.h"
#include "PianoAirLinkState.h"
#include "PianoSkywalkQueues.h"

#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOTimerEventSource.h>
#include <net/ethernet.h>

class IO80211Controller;
class IOWorkLoop;

class PianoAirLinkInterface : public IO80211AWDLProtocol {
  OSDeclareDefaultStructors(PianoAirLinkInterface)

public:
  // Non-virtual lifecycle helpers invoked on PianoAirLinkController's workLoop.
  IOReturn activate(IOService *controller, IOWorkLoop *loop, const uint8_t macBytes[6]);
  void retire();

  // Overridden IO80211SkywalkInterface / IO80211VirtualInterface slots (22, 272, 273, 445, 446, 492).
  void free() override;
  IOReturn enable(unsigned int flags) override;
  IOReturn disable(unsigned int flags) override;
  IOSkywalkPacketBufferPool *getTxPacketPool() override;
  IOSkywalkPacketBufferPool *getRxPacketPool() override;
  void configureIfnet() override;

  // Inherited pure virtual from IO80211VirtualInterface (slot 504).
  IOReturn setMacAddress(ether_addr &addr) override;

  // All 64 pure virtuals of IO80211AWDLProtocol (slots 521-584).
  IOReturn getSSID(apple80211_ssid_data *) override;
  IOReturn getCHANNEL(apple80211_channel_data *) override;
  IOReturn getBSSID(apple80211_bssid_data *) override;
  IOReturn getSTATE(apple80211_state_data *) override;
  IOReturn getAWDL_SYNC_PARAMS(apple80211_awdl_sync_params *) override;
  IOReturn getAWDL_SYNC_ENABLED(apple80211_awdl_sync_enabled *) override;
  IOReturn getAWDL_EXTENSION_STATE_MACHINE_PARAMETERS(apple80211_awdl_extension_state_machine_parameter *) override;
  IOReturn getAWDL_ELECTION_ID(apple80211_awdl_election_id *) override;
  IOReturn getAWDL_ELECTION_METRIC(apple80211_awdl_election_metric *) override;
  IOReturn getAWDL_SYNCHRONIZATION_CHANNEL_SEQUENCE(apple80211_awdl_sync_channel_sequence *) override;
  IOReturn getPEER_CACHE_MAXIMUM_SIZE(apple80211_peer_cache_maximum_size *) override;
  IOReturn getAWDL_MASTER_CHANNEL(apple80211_awdl_master_channel *) override;
  IOReturn getAWDL_SYNC_STATE(apple80211_awdl_sync_state *) override;
  IOReturn getAWDL_ELECTION_RSSI_THRESHOLDS(apple80211_awdl_election_rssi_thresholds *) override;
  IOReturn getAWDL_PRESENCE_MODE(apple80211_awdl_presence_mode *) override;
  IOReturn getAWDL_ELECTION_PARAMS(apple80211_awdl_election_params *) override;
  IOReturn getAWDL_DEVICE_CAPABILITIES(apple80211_awdl_device_capabilities *) override;
  IOReturn getAWDL_SECONDARY_MASTER_CHANNEL(apple80211_awdl_secondary_master_channel *) override;
  IOReturn getAWDL_AF_TX_MODE(apple80211_awdl_af_tx_mode *) override;
  IOReturn getAWDL_MIN_RATE(apple80211_awdl_min_rate *) override;
  IOReturn getAWDL_ENCRYPTION_TYPE(apple80211_encrypt *) override;
  IOReturn getAWDL_TXCAL_PERIOD(apple80211_awdl_txcal_period *) override;
  IOReturn getAWDL_DEV_STATS(apple80211_awdl_dev_stats *) override;
  IOReturn getAWDL_DFSP_CONFIG(apple80211_awdl_dfsp_config *) override;
  IOReturn getAWDL_CCA(apple80211_awdl_cca *) override;
  IOReturn getAWDL_AF_SECONDARY_PAYLOAD_CAPABILITIES(apple80211_awdl_cap *) override;
  IOReturn getLLW_PARAMS(apple80211_llw_params *) override;

  IOReturn setSSID(apple80211_ssid_data *) override;
  IOReturn setCHANNEL(apple80211_channel_data *) override;
  IOReturn setAWDL_SYNC_PARAMS(apple80211_awdl_sync_params *) override;
  IOReturn setAWDL_SYNC_ENABLED(apple80211_awdl_sync_enabled *) override;
  IOReturn setAWDL_EXTENSION_STATE_MACHINE_PARAMETERS(apple80211_awdl_extension_state_machine_parameter *) override;
  IOReturn setAWDL_ELECTION_ID(apple80211_awdl_election_id *) override;
  IOReturn setAWDL_BSSID(apple80211_awdl_bssid *) override;
  IOReturn setAWDL_ELECTION_METRIC(apple80211_awdl_election_metric *) override;
  IOReturn setAWDL_SYNCHRONIZATION_CHANNEL_SEQUENCE(apple80211_awdl_sync_channel_sequence *) override;
  IOReturn setAWDL_MASTER_CHANNEL(apple80211_awdl_master_channel *) override;
  IOReturn setAWDL_SYNC_STATE(apple80211_awdl_sync_state *) override;
  IOReturn setAWDL_ELECTION_RSSI_THRESHOLDS(apple80211_awdl_election_rssi_thresholds *) override;
  IOReturn setAWDL_PRESENCE_MODE(apple80211_awdl_presence_mode *) override;
  IOReturn setPEER_CACHE_CONTROL(apple80211_peer_cache_control *) override;
  IOReturn setAWDL_OOB_REQUEST(apple80211_awdl_oob_request *) override;
  IOReturn setAWDL_SYNC_FRAME_TEMPLATE(apple80211_awdl_sync_frame_template *) override;
  IOReturn setAWDL_ELECTION_PARAMS(apple80211_awdl_election_params *) override;
  IOReturn setAWDL_PEER_TRAFFIC_REGISTRATION(apple80211_awdl_peer_traffic_registration *) override;
  IOReturn setAWDL_SECONDARY_MASTER_CHANNEL(apple80211_awdl_secondary_master_channel *) override;
  IOReturn setAWDL_AF_TX_MODE(apple80211_awdl_af_tx_mode *) override;
  IOReturn setAWDL_MIN_RATE(apple80211_awdl_min_rate *) override;
  IOReturn setAWDL_ENCRYPTION_KEYS(apple80211_key *) override;
  IOReturn setAWDL_ENCRYPTION_TYPE(apple80211_encrypt *) override;
  IOReturn setAWDL_OOB_AUTO_REQUEST(apple80211_awdl_oob_request *) override;
  IOReturn setAWDL_TXCAL_PERIOD(apple80211_awdl_txcal_period *) override;
  IOReturn setAWDL_AWDL_ADVERTISERS(awdl_peer_advert_add *) override;
  IOReturn setAWDL_DFSP_CONFIG(apple80211_awdl_dfsp_config *) override;
  IOReturn setAWDL_DFSP_UCSA_CONFIG(apple80211_awdl_dfsp_ucsa_config *) override;
  IOReturn setCOMPANION_SKYWALK_IF_CREATE(apple80211_companion_skywalk_if_create *) override;
  IOReturn setAWDL_OOB_SEC_PAYLOAD_REQUEST(apple80211_awdl_af_sec_payload_request *) override;
  IOReturn setLLW_PARAMS(apple80211_llw_params *) override;
  IOReturn setTX_RATE(apple80211_tx_rate *) override;
  IOReturn setP2P_COEX_PROTECTION(apple80211_p2p_coex_protection *) override;
  IOReturn setPSF_DWELL(apple80211_awdl_psf_dwell_params *) override;
  IOReturn setAWDL_CONFIG(apple80211_awdl_config_request *) override;
  IOReturn setAWDL_RTG_PEER_STATS_CONFIG(apple80211_rtg_peer_stats_cfg *) override;
  IOReturn setAGGRESSIVE_EDCA(apple80211_aggressive_edca *) override;

private:
  static int onTxEthernet(void *context, const uint8_t *frame, uint32_t length);
  static void onRxDrain(OSObject *owner, IOInterruptEventSource *source, int count);
  static void onLinkRetry(OSObject *owner, IOTimerEventSource *timer);

  // Callbacks invoked on PianoWifi's ladder thread (never block or re-enter PianoWifi here).
  static void onRadioState(void *ctx, int ready, const uint8_t staMac[6]);
  static void onActionRx(void *ctx, const piano_wifi_awdl_rx_action *meta, const uint8_t *frame, uint32_t length);
  static void onDataRx(void *ctx, const piano_wifi_awdl_rx_data *meta, const uint8_t *payload, uint32_t length);
  static void onChannelChanged(void *ctx, uint32_t freqMhz, uint8_t channel, uint8_t bwMhz);
  static void onPeerState(void *ctx, const uint8_t mac[6], int active);

  void requestDatapathSync(bool resetLinkRetry = false);
  void syncQueuesAndLink();
  void pushRadioConfig(bool active = true);
  void pushSyncFrame();
  void pushMifFrame();
  void publishDiagnostics();
  void releaseRxResources();
  IOReturn failActivate(uint32_t stage, IOReturn status);

  IOService *controller_ = nullptr;
  IOWorkLoop *loop_ = nullptr;
  PianoSkywalkQueues queues_{};
  ether_addr mac_{};
  piano_airlink::State state_{};
  uint8_t actionTxScratch_[PIANO_WIFI_AWDL_MAX_ACTION]{};

  IOLock *rxLock_ = nullptr;
  piano_airlink::ActionRxRing *rxRing_ = nullptr;
  IOInterruptEventSource *rxWake_ = nullptr;
  IOTimerEventSource *linkRetryTimer_ = nullptr;
  piano_airlink::BoundedBackoffRetry linkRetry_{50u, 800u, 8u};

  uint32_t pendingRadioEvent_ = 0u;  // 0 = none, 1 = radio down, 2 = radio ready
  uint32_t linkRetryScheduled_ = 0u;
  uint32_t linkRetryFailed_ = 0u;
  uint32_t rxInjected_ = 0u;
  uint32_t rxMbufFail_ = 0u;
  uint32_t rxDataOk_ = 0u;
  uint32_t rxDataDrop_ = 0u;
  uint32_t txDataOk_ = 0u;
  uint32_t txDataDrop_ = 0u;
  uint32_t radioCfgPushed_ = 0u;
  uint32_t radioTplPushed_ = 0u;
  uint32_t radioMifPushed_ = 0u;
  uint32_t radioChannel_ = 0u;  // Last radio-reported channel (atomic, owned by PianoWifi callback)

  bool rxWakeAdded_ = false;
  bool linkRetryAdded_ = false;
  bool attached_ = false;
  bool registered_ = false;
  bool started_ = false;
  bool bsdUp_ = false;
  bool syncNeeded_ = false;
  bool linkRetryReset_ = false;
  bool queuesEnabled_ = false;
  bool linkReportedUp_ = false;
  bool radioAttached_ = false;
  bool radioReady_ = false;
  bool retiring_ = false;
  bool syncingHwAddr_ = false;
};
