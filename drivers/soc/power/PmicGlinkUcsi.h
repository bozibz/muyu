// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable PMIC GLINK ("PMIC_RTR_ADSP_APPS") protocol multiplexer for owners:
//   - 0x800c (PAN): USB-C Port Altmode Notifications (PAN_ENABLE, PAN_NOTIFY, PAN_ACK)
//   - 0x800b (UCSI): Full UCSI state machine via pianoucsi::Client
//   - 0x800a (MCA / BATTMGR): Optional battery & charging manager via muyupower::MuyuBattmgrClient
// No I/O, no locks, no allocation; driven synchronously by MuyuAdspGlink or offline tests.
#pragma once
#include <stdint.h>
#include "PmicSnapshot.h"
#include "PianoUsbcArbiter.h"
#include "Ucsi.h"
#include "UcsiClient.h"
#if defined(MUYU_POWER_GLINK)
#include "MuyuBattmgrClient.h"
#endif

namespace muyuadsp {

constexpr uint32_t kEvBattery = 1u << 16;

constexpr uint32_t kOwnerMca = 0x800au;
constexpr uint32_t kOwnerUcsi = pianoucsi::kOwner;     // 0x800b
constexpr uint32_t kOwnerPan = pianoucsi::kOwnerPort;  // 0x800c

constexpr uint32_t kPanOpWrite = 0x15u;
constexpr uint32_t kPanOpNotify = pianoucsi::kOpPortNotify;  // 0x16
constexpr uint32_t kPanCmdEnable = 0x10u;
constexpr uint32_t kPanCmdAck = 0x11u;
constexpr uint32_t kPanRequestBytes = 24u;
constexpr unsigned kPanMaxPorts = 3u;
constexpr uint32_t kPanReplyTimeoutMs = 2000u;
constexpr uint32_t kPanSendRetryMs = 20u;

struct TxRequest {
  uint32_t length = 0;
  uint8_t data[pianoucsi::kMaxRequest] = {};
};

class PmicGlinkUcsi {
 public:
  ConnectorEpoch connector;
  uint32_t generation = 0;
  bool channelUp = false;
  bool panEnabled = false;
  bool panSilent = false;
  bool panSeen = false;
  uint64_t panAtMs = 0;
  pianoucsi::PortNotification pan;
  uint8_t panOrientation = 0;
  pianoucsi::Client ucsi;
#if defined(MUYU_POWER_GLINK)
  muyupower::MuyuBattmgrClient battmgr;

  void setPowerConfig(const muyupower::BattmgrConfig &cfg)
  {
    battmgr.configure(cfg);
  }
#endif

  uint32_t panNotifies = 0;
  uint32_t panAcks = 0;
  uint32_t mcaMessages = 0;
  uint32_t txCount = 0;
  uint32_t rxCount = 0;
  bool usbRoleMonitor = false;
  uint64_t nextRoleRefreshMs = 0;
  uint32_t ucsiStatusSeq = 0;
  uint64_t ucsiStatusAtMs = 0;

  void onChannelState(bool up, uint64_t nowMs)
  {
    resetSession();
    ++connector.id;
    connector.connected = false;
    channelUp = up;
#if defined(MUYU_POWER_GLINK)
    battmgr.onChannelState(up, nowMs);
#endif
    if (!up) return;
    ++generation;
    panEnableQueued_ = true;
    pumpPan(nowMs);
  }

  uint32_t receive(const uint8_t *data, uint32_t length, uint64_t nowMs)
  {
    if (!channelUp || !data || length < pianoucsi::kHeader) return 0;
    ++rxCount;
    const uint32_t owner = pianoucsi::get32(data);
    uint32_t events = 0;
    if (owner == kOwnerPan) {
      receivePan(data, length, nowMs);
      events |= ucsi.takeEvents();
      syncBattmgrPortHint(events, nowMs);
      return events;
    }
    if (owner == kOwnerUcsi) {
      if (ucsiStarted_) {
        ucsi.receive(data, length, nowMs);
        events |= ucsi.takeEvents();
        events = handleUcsiEvents(events, nowMs);
        maybeStartBattmgrDrSwap();
      }
      return events;
    }
    if (owner == kOwnerMca) {
      ++mcaMessages;
#if defined(MUYU_POWER_GLINK)
      if (battmgr.config.enabled && battmgr.receive(data, length, nowMs)) {
        maybeStartBattmgrDrSwap();
        return kEvBattery;
      }
#endif
      return 0;
    }
    return 0;
  }

  uint32_t tick(uint64_t nowMs)
  {
    if (!channelUp) return 0;
    uint32_t events = 0;
    if (panInFlight_ && panDue_ && nowMs >= panDue_) {
      panInFlight_ = false;
      panDue_ = 0;
      if (panCmd_ == kPanCmdEnable && !panEnabled) {
        panSilent = true;
        maybeStartUcsi(nowMs);
      }
    }
    pumpPan(nowMs);
    if (ucsiStarted_) {
      ucsi.tick(nowMs);
      events |= ucsi.takeEvents();
      events = handleUcsiEvents(events, nowMs);
      if (usbRoleMonitor && nowMs >= nextRoleRefreshMs)
        nextRoleRefreshMs = nowMs + (ucsi.requestStatus() ? 1000 : 100);
    }
#if defined(MUYU_POWER_GLINK)
    if (battmgr.config.enabled && battmgr.tick(nowMs)) {
      events |= kEvBattery;
    }
    maybeStartBattmgrDrSwap();
#endif
    return events;
  }

  bool takeRequest(TxRequest &out, uint64_t nowMs)
  {
    if (!channelUp) return false;
    pumpPan(nowMs);
    if (panOutboxFull_ && nowMs >= panHoldUntil_) {
      out.length = kPanRequestBytes;
      for (uint32_t i = 0; i < kPanRequestBytes; ++i) out.data[i] = panOutbox_[i];
      lastTaken_ = LastTaken::pan;
      return true;
    }
#if defined(MUYU_POWER_GLINK)
    auto tryUcsi = [&]() {
      if (!ucsiStarted_) return false;
      pianoucsi::Request ureq;
      if (!ucsi.take(ureq, nowMs)) return false;
      out.length = ureq.length;
      for (uint32_t i = 0; i < ureq.length; ++i) out.data[i] = ureq.data[i];
      lastTaken_ = LastTaken::ucsi;
      return true;
    };
    auto tryBattmgr = [&]() {
      if (!battmgr.config.enabled) return false;
      uint32_t len = 0;
      if (!battmgr.takeRequest(out.data, pianoucsi::kMaxRequest, len, nowMs)) return false;
      out.length = len;
      lastTaken_ = LastTaken::battmgr;
      return true;
    };
    if (preferBattmgr_) {
      if (tryBattmgr()) {
        preferBattmgr_ = false;
        return true;
      }
      if (tryUcsi()) {
        preferBattmgr_ = true;
        return true;
      }
    } else {
      if (tryUcsi()) {
        preferBattmgr_ = true;
        return true;
      }
      if (tryBattmgr()) {
        preferBattmgr_ = false;
        return true;
      }
    }
#else
    if (ucsiStarted_) {
      pianoucsi::Request ureq;
      if (ucsi.take(ureq, nowMs)) {
        out.length = ureq.length;
        for (uint32_t i = 0; i < ureq.length; ++i) out.data[i] = ureq.data[i];
        lastTaken_ = LastTaken::ucsi;
        return true;
      }
    }
#endif
    return false;
  }

  void requestSent(bool ok, uint64_t nowMs)
  {
    const LastTaken which = lastTaken_;
    lastTaken_ = LastTaken::none;
    if (ok) ++txCount;
    if (which == LastTaken::pan) {
      if (!ok) {
        panHoldUntil_ = nowMs + kPanSendRetryMs;
        return;
      }
      panOutboxFull_ = false;
      panInFlight_ = true;
      panCmd_ = panOutboxCmd_;
      panDue_ = nowMs + kPanReplyTimeoutMs;
      if (panCmd_ == kPanCmdAck) ++panAcks;
    } else if (which == LastTaken::ucsi && ucsiStarted_) {
      ucsi.sent(ok, nowMs);
    }
#if defined(MUYU_POWER_GLINK)
    else if (which == LastTaken::battmgr && battmgr.config.enabled) {
      battmgr.requestSent(ok, nowMs);
    }
#endif
    pumpPan(nowMs);
  }

  bool requestDockHost(uint64_t epoch, uint64_t now)
  {
    if (ucsiStatusInvalidated_ ||
        !connector.maySwap(epoch, ucsiStatusAtMs, now, ucsi.status.powerMode) ||
        ucsi.phase != pianoucsi::Phase::ready || ucsi.busy() ||
        !requestRole(pianoucsi::setUor(pianoucsi::kConnector, true, true))) return false;
    connector.swapped = epoch;
    return true;
  }

  bool requestRole(uint64_t ucsiControl)
  {
    return channelUp && ucsiStarted_ && ucsi.request(ucsiControl);
  }

  void setUsbRoleMonitor(bool enabled, uint64_t nowMs)
  {
    usbRoleMonitor = enabled;
    nextRoleRefreshMs = enabled ? nowMs : 0;
  }

  uint64_t deadline(uint64_t nowMs) const
  {
    if (!channelUp) return 0;
    uint64_t d = 0;
    const auto earliest = [&d](uint64_t t) {
      if (t && (!d || t < d)) d = t;
    };
    if (panOutboxFull_) earliest(panHoldUntil_ ? panHoldUntil_ : (nowMs ? nowMs : 1));
    else if (panInFlight_ && panDue_) earliest(panDue_);
    if (ucsiStarted_) earliest(ucsi.deadline());
    if (usbRoleMonitor && ucsiStarted_) earliest(nextRoleRefreshMs ? nextRoleRefreshMs : nowMs);
#if defined(MUYU_POWER_GLINK)
    if (battmgr.config.enabled) earliest(battmgr.deadline(nowMs));
#endif
    return d;
  }

  PmicGlinkSnapshot snapshot() const
  {
    PmicGlinkSnapshot s;
    s.epoch = connector.id;
    s.generation = generation;
    s.ucsiStatusSeq = ucsiStatusSeq;
    s.ucsiStatusAtMs = ucsiStatusAtMs;
    s.channelUp = channelUp;
    s.panEnabled = panEnabled;
    s.panSilent = panSilent;
    s.panSeen = panSeen;
    s.panOrientation = panOrientation;
    s.panMux = panSeen ? pan.mux : 0;
    s.panSvid = panSeen ? pan.svid : 0;
    s.panDp = panSeen && pan.svid == pianoucsi::kSvidDp ? pan.dp : 0;
    s.ucsiReady = ucsiStarted_ && ucsi.phase == pianoucsi::Phase::ready;
    s.ucsiFailed = ucsiStarted_ && ucsi.phase == pianoucsi::Phase::failed;
    s.ucsiVersion = ucsi.version;
    const bool statusValid = ucsi.status.valid && !ucsiStatusInvalidated_;
    s.ucsiConnected = s.ucsiReady && statusValid && ucsi.status.connected;
    s.ucsiProvider = s.ucsiConnected && ucsi.status.provider;
    s.ucsiPartnerType = statusValid ? ucsi.status.partnerType : 0;
    s.ucsiPowerMode = statusValid ? ucsi.status.powerMode : 0;
    if (s.ucsiConnected && ucsi.status.orientation >= 0) {
      s.ucsiOrientation = ucsi.status.orientation == 0 ? 1u : 2u;
    }
    if (statusValid) {
      s.ucsiStatusBytes = 16;
      for (unsigned i = 0; i < 16; ++i) s.ucsiStatusRaw[i] = ucsi.status.raw[i];
    }
    s.effectiveOrientation = s.ucsiOrientation ? s.ucsiOrientation : s.panOrientation;
    s.panNotifies = panNotifies;
    s.panAcks = panAcks;
    s.ucsiNotifies = ucsi.count.notifies;
    s.ucsiCommands = ucsi.count.commands;
    s.ucsiErrors = ucsi.count.errors + ucsi.count.timeouts;
    s.mcaMessages = mcaMessages;
    s.txCount = txCount;
    s.rxCount = rxCount;
    return s;
  }

 private:
  enum class LastTaken : uint8_t { none, pan, ucsi, battmgr };

  // Defer publishing connector status if a connector change arrived while polling the
  // final command-only ACK (erhai 068bb634): UcsiClient has already transitioned to
  // Step::change (GET_CONNECTOR_STATUS) to re-read the updated connector state.
  uint32_t handleUcsiEvents(uint32_t events, uint64_t nowMs)
  {
    const bool connChangedDuringAck =
        (ucsi.currentStep() == pianoucsi::Step::change) ||
        ((events & pianoucsi::kEvUserDone) != 0u &&
         ucsi.userCommand == pianoucsi::kGetConnectorStatus &&
         !(ucsi.cci & pianoucsi::kCciBusy) &&
         pianoucsi::cciConnector(ucsi.cci) != 0u);

    if ((events & pianoucsi::kEvStatus) && connChangedDuringAck) {
      ucsiStatusInvalidated_ = true;
      events &= ~pianoucsi::kEvStatus;
      return events;
    }
    if ((events & pianoucsi::kEvReady) && ucsi.currentStep() == pianoucsi::Step::change) {
      ucsiStatusInvalidated_ = true;
      return events;
    }
    if (events & (pianoucsi::kEvReady | pianoucsi::kEvStatus)) {
      ucsiStatusInvalidated_ = false;
      noteUCSIStatus(events, nowMs);
      syncBattmgrPortHint(events, nowMs);
    }
    return events;
  }

  void noteUCSIStatus(uint32_t events, uint64_t nowMs)
  {
    if (events & (pianoucsi::kEvReady | pianoucsi::kEvStatus)) {
      // A new PAN may precede GET_CONNECTOR_STATUS, including an intervening
      // disconnected poll. Never carry one across a confirmed detach or reset.
      const bool attached = connector.connected;
      const int oldCC = connector.orientation;
      connector.commit(ucsi.status);
      const bool pendingExpired = !attached && (nowMs < panAtMs || nowMs - panAtMs > 3000);
      const bool flipped = oldCC >= 0 && connector.orientation >= 0 && oldCC != connector.orientation;
      if ((attached && !connector.connected) || pendingExpired ||
          (attached && flipped && panOrientation != connector.orientation + 1)) {
        panSeen = false;
        panOrientation = 0;
      }
      ++ucsiStatusSeq;
      ucsiStatusAtMs = nowMs;
    }
  }

  void syncBattmgrPortHint(uint32_t events, uint64_t nowMs)
  {
#if defined(MUYU_POWER_GLINK)
    if (!battmgr.config.enabled) return;
    if (events & (pianoucsi::kEvReady | pianoucsi::kEvStatus)) {
      muyupower::PortHint hint;
      hint.known = ucsi.status.valid;
      hint.connected = ucsi.status.valid && ucsi.status.connected;
      hint.sink = hint.connected && !ucsi.status.provider;
      hint.pd = hint.connected && (ucsi.status.powerMode == pianoucsi::kModePd);
      hint.powerMode = ucsi.status.powerMode;
      hint.partnerType = ucsi.status.partnerType;
      hint.rdo = ucsi.status.rdo;
      battmgr.setPortHint(hint, nowMs);
    }
#else
    (void)events;
    (void)nowMs;
#endif
  }

  void maybeStartBattmgrDrSwap()
  {
#if defined(MUYU_POWER_GLINK)
    if (battmgr.config.enabled && ucsiStarted_ && ucsi.phase == pianoucsi::Phase::ready &&
        !ucsi.busy() && battmgr.takeDrSwapToHost()) {
      if (connector.swapped != connector.id && ucsi.request(pianoucsi::setUor(pianoucsi::kConnector, true, true)))
        connector.swapped = connector.id;
    }
#endif
  }

  bool panEnableQueued_ = false;
#if defined(MUYU_POWER_GLINK)
  bool preferBattmgr_ = false;
#endif
  uint8_t panAckMask_ = 0;
  bool panOutboxFull_ = false;
  uint8_t panOutbox_[kPanRequestBytes] = {};
  uint8_t panOutboxCmd_ = 0;
  uint64_t panHoldUntil_ = 0;
  bool panInFlight_ = false;
  uint8_t panCmd_ = 0;
  uint64_t panDue_ = 0;
  bool ucsiStarted_ = false;
  bool ucsiStatusInvalidated_ = false;
  LastTaken lastTaken_ = LastTaken::none;

  void resetSession()
  {
    channelUp = false;
    panEnabled = false;
    panSilent = false;
    panSeen = false;
    pan = pianoucsi::PortNotification();
    panOrientation = 0;
    panEnableQueued_ = false;
    panAckMask_ = 0;
    panOutboxFull_ = false;
    panOutboxCmd_ = 0;
    panHoldUntil_ = 0;
    panInFlight_ = false;
    panCmd_ = 0;
    panDue_ = 0;
    ucsiStarted_ = false;
    ucsiStatusInvalidated_ = false;
    ucsiStatusAtMs = 0;
    ucsiStatusSeq = 0;
    nextRoleRefreshMs = usbRoleMonitor ? 1 : 0;
    lastTaken_ = LastTaken::none;
    ucsi.stop();
  }

  static uint8_t orientTo12(int o) { return o == 0 ? 1u : o == 1 ? 2u : 0u; }

  void maybeStartUcsi(uint64_t nowMs)
  {
    if (!channelUp || ucsiStarted_ || (!panEnabled && !panSilent)) return;
    ucsiStarted_ = true;
    ucsi.start(generation, nowMs);
  }

  void buildPanWrite(uint32_t cmd, uint32_t arg)
  {
    for (uint32_t i = 0; i < kPanRequestBytes; ++i) panOutbox_[i] = 0;
    pianoucsi::put32(panOutbox_, kOwnerPan);
    pianoucsi::put32(panOutbox_ + 4, pianoucsi::kTypeRequest);
    pianoucsi::put32(panOutbox_ + 8, kPanOpWrite);
    pianoucsi::put32(panOutbox_ + 12, cmd);
    pianoucsi::put32(panOutbox_ + 16, arg);
    panOutboxFull_ = true;
    panOutboxCmd_ = static_cast<uint8_t>(cmd);
    panHoldUntil_ = 0;
  }

  void pumpPan(uint64_t nowMs)
  {
    (void)nowMs;
    if (!channelUp || panOutboxFull_ || panInFlight_) return;
    if (panEnableQueued_) {
      panEnableQueued_ = false;
      buildPanWrite(kPanCmdEnable, 0u);
      return;
    }
    for (unsigned p = 0; p < kPanMaxPorts; ++p) {
      if ((panAckMask_ >> p) & 1u) {
        panAckMask_ = static_cast<uint8_t>(panAckMask_ & ~(1u << p));
        buildPanWrite(kPanCmdAck, p);
        return;
      }
    }
  }

  void receivePan(const uint8_t *data, uint32_t length, uint64_t nowMs)
  {
    const uint32_t opcode = pianoucsi::get32(data + 8) & 0xffu;
    if (opcode == kPanOpWrite) {
      if (!panInFlight_) return;
      panInFlight_ = false;
      panDue_ = 0;
      if (panCmd_ == kPanCmdEnable && !panEnabled) {
        panEnabled = true;
        maybeStartUcsi(nowMs);
      }
      pumpPan(nowMs);
      return;
    }
    if (opcode == kPanOpNotify && length >= 13 && data[12] < kPanMaxPorts) {
      ++panNotifies;
      panAckMask_ |= static_cast<uint8_t>(1u << data[12]);
      const pianoucsi::PortNotification p = pianoucsi::decodePort(data, length);
      if (length == 32 && p.ok && p.port == 0) {
        panSeen = true;
        panAtMs = nowMs;
        pan = p;
        panOrientation = p.mux == pianoucsi::kMuxNone ? 0u : orientTo12(pianoucsi::portOrientation(p.orientation));
      }
      pumpPan(nowMs);
    }
  }
};

}  // namespace muyuadsp
