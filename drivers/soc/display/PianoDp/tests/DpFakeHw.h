// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline hardware fixture split from DpFake.h for PianoDp host unit tests.
#pragma once
// Optional offline hardware fixture for PianoDp host unit tests (not pulled in by NativeGopDisplay).
#ifdef PIANO_DP_FAKE_HW
#include "../PianoDpCore.h"
#include <string.h>

namespace pianodp {

struct FakeDpHardware {
  static constexpr unsigned kMaxTrace = 64u;
  enum EventKind : uint8_t {
    EvNone = 0,
    EvHotplugOff = 1,
    EvHotplugOn = 2,
    EvDpuStart = 3,
    EvDpuStop = 4,
    EvLinkClkOff = 5,
    EvLinkClkOn = 6,
    EvPixelClkOff = 7,
    EvPhyOff = 8,
    EvSinkD3 = 9,
    EvAuxClkOff = 10,
    EvVotesOff = 11,
    EvAuxSwIsolate = 12,
    EvAuxSwL7Off = 13,
    EvUcsiSetUorDfp = 14,
  };

  EventKind trace[kMaxTrace]{};
  unsigned traceCount = 0u;
  void record(EventKind k) {
    if (traceCount < kMaxTrace) trace[traceCount++] = k;
  }
  void clearTrace() { traceCount = 0u; }
  int findEvent(EventKind k) const {
    for (unsigned i = 0; i < traceCount; ++i) {
      if (trace[i] == k) return static_cast<int>(i);
    }
    return -1;
  }

  // WCD9395 paged 16-bit I2C fake state (page 0x00..0x04)
  uint8_t wcdPage = 0u;
  uint8_t wcdPagedRegs[0x0500]{};
  uint32_t wcdPageWrites = 0u;
  uint32_t wcdWrites = 0u;
  uint32_t wcdDelayUsTotal = 0u;
  uint32_t wcdMaxSingleDelayUs = 0u;
  uint32_t wcdResetPulses = 0u;
  bool wcdResetAsserted = false;
  bool wcdSupplyOn = false;
  uint32_t wcdSupplyUv = 0u;
  bool wcdFailSupply = false;
  bool wcdFailI2c = false;
  bool wcdFailReset = false;
  bool wcdSawPreIsolate = false;
  bool wcdOverrideStatus1 = false;
  uint8_t wcdForcedStatus1 = 0u;

  // AUX / DPCD / EDID fake state
  uint8_t dpcd[16]{};
  uint8_t extCaps[16]{};
  uint8_t dscCaps[16]{};
  uint8_t fecCap = 0u;
  bool failExtCaps = false;
  bool failDscCaps = false;
  bool failFecCap = false;
  uint32_t extCapsReads = 0u;
  uint32_t dscCapsReads = 0u;
  uint32_t fecCapReads = 0u;
  uint32_t dscFecWrites = 0u;
  uint8_t sinkCount = 1u;
  uint8_t edid[512]{};
  unsigned edidBlocks = 1u;
  uint8_t edidSeg = 0u;
  uint8_t edidOffset = 0u;
  uint8_t trainPat = 0u;
  uint8_t powerState = 1u;
  uint32_t auxWrites = 0u;
  uint32_t auxReads = 0u;
  uint32_t edidAuxReads = 0u;
  bool     failEdidReads = false;
  bool     failEdidSegment = false;
  bool     failSinkCount = false;
  bool     downstreamChanged = false;
  uint8_t  lastDownspreadCtrl = 0xffu;
  uint32_t auxNackInject = 0u;
  uint32_t auxTimeoutInject = 0u;
  uint32_t auxDeferInject = 0u;

  // Scripted CR+EQ behavior
  uint32_t crPassAfterReads = 1u;
  uint32_t eqPassAfterReads = 1u;
  uint32_t statusReadCount = 0u;
  uint32_t forceFailRateAboveKhz = 0u; // e.g. 270000 to force HBR2 -> HBR fallback
  uint32_t forceFailLanesAbove = 0u;   // e.g. 2 to force 4 -> 2 lane fallback
  bool forceAlwaysCrFail = false;
  bool forceAlwaysEqFail = false;
  uint32_t denyDpcdAddress = 0xffffffffu;
  int denyDpcdValue = -1;
  uint8_t reqSwing = 0u;
  uint8_t reqPre = 0u;
  uint32_t trainedRateKhz = 0u;
  uint8_t trainedLanes = 0u;
  uint8_t lastTrainLaneSet = 0u;

  // QMP DP PHY v6.0.0 fake state
  uint8_t auxCfgVals[10]{};
  uint32_t auxCfgWriteCount = 0u;
  bool phyBiasOn = false;
  bool phyPllLocked = false;
  bool phyLanesOn = false;
  bool phyFailPllLock = false;
  bool phyFailSwing = false;
  uint32_t phyPowerOffCount = 0u;
  uint32_t phyLastRateKhz = 0u;
  uint8_t phyLastLanes = 0u;
  uint8_t phyLastSwing = 0u;
  uint8_t phyLastPre = 0u;

  // Votes / clocks fake state
  enum class RejectRelease { None, Pixel, Link, Phy, Aux, Mdss, Usb, Supplies, Switch };
  RejectRelease rejectRelease = RejectRelease::None;
  bool mdssGdscOn = false;
  bool usbGdscOn = false;
  bool phySuppliesOn = false;
  bool auxClkOn = false;
  bool linkClkOn = false;
  bool pixelClkOn = false;
  uint32_t lastPclkHalfKhz = 0u;
  uint32_t pixelClkFailures = 0u;
  uint32_t scanoutFailures = 0u;
  uint32_t ucsiSentCount = 0u;
  uint8_t ucsiLastMsg[kUcsiWriteMsgBytes]{};

  // Scanout / hotplug fake state
  bool dpuRunning = false;
  uint32_t dpuStarts = 0u;
  uint32_t dpuStops = 0u;
  uint32_t dpuFlips = 0u;
  uint32_t lastFlipIova = 0u;
  bool lastFlipUbwc = false;
  bool hotplugConnected = false;
  uint32_t hotplugEvents = 0u;

  void setValidDpcd14(uint8_t bwCode = 0x14u, uint8_t lanes = 4u, bool tps4 = true) {
    memset(dpcd, 0, sizeof(dpcd));
    dpcd[0] = 0x14u;
    dpcd[1] = bwCode;
    dpcd[2] = static_cast<uint8_t>(lanes | 0xc0u); // enhanced frame + TPS3
    dpcd[3] = tps4 ? 0x81u : 0x01u;                // TPS4 + downspread
    dpcd[14] = 0u;
  }

  static void checksum(uint8_t *p) {
    uint8_t sum = 0;
    for (unsigned i = 0; i < 127u; ++i) sum = static_cast<uint8_t>(sum + p[i]);
    p[127] = static_cast<uint8_t>(0u - sum);
  }

  void setVideoBlock(const uint8_t *svds, unsigned count, bool keepBaseDtd = false) {
    setValidEdid1080p60(true);
    if (!keepBaseDtd) memset(edid + 54u, 0, 18u);
    checksum(edid);
    if (count > 31u) count = 31u;
    uint8_t *x = edid + 128u;
    x[2] = static_cast<uint8_t>(9u + count);
    x[8] = static_cast<uint8_t>(0x40u | count);
    if (count) memcpy(x + 9u, svds, count);
    checksum(x);
  }

  void setValidEdid1080p60(bool withCeaAudio = false) {
    memset(edid, 0, sizeof(edid));
    static constexpr uint8_t kMagic[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    memcpy(edid, kMagic, 8u);
    // PNP ID "PNO" -> P=16, N=14, O=15 -> (16<<10)|(14<<5)|15 = 0x41cf
    edid[8] = 0x41u;
    edid[9] = 0xcfu;
    edid[10] = 0x34u;
    edid[11] = 0x12u;
    edid[21] = 53u; // cm
    edid[22] = 30u; // cm
    // DTD 0: 1920x1080@60 (148.5 MHz = 14850 * 10 kHz = 0x3a02)
    uint8_t *d = edid + 54u;
    d[0] = 0x02u; d[1] = 0x3au;
    d[2] = 0x80u; d[3] = 0x18u; d[4] = 0x71u; // hActive=1920, hBlank=280
    d[5] = 0x38u; d[6] = 0x2du; d[7] = 0x40u; // vActive=1080, vBlank=45
    d[8] = 0x58u; d[9] = 0x2cu; d[10] = 0x45u; d[11] = 0x00u; // hfp=88, hsw=44, vfp=4, vsw=5
    d[17] = 0x1eu; // +H +V
    // Monitor name descriptor at slot 1
    uint8_t *nm = edid + 72u;
    nm[3] = 0xfcu;
    static constexpr char kName[] = "PianoTestDP\n ";
    memcpy(nm + 5u, kName, 13u);

    edid[126] = withCeaAudio ? 1u : 0u;
    uint8_t sum = 0u;
    for (unsigned i = 0; i < 127u; ++i) sum = static_cast<uint8_t>(sum + edid[i]);
    edid[127] = static_cast<uint8_t>(0u - sum);

    edidBlocks = withCeaAudio ? 2u : 1u;
    if (withCeaAudio) {
      uint8_t *x = edid + 128u;
      x[0] = 0x02u; x[1] = 0x03u; x[2] = 0x08u; x[3] = 0x40u; // basic audio
      x[4] = (1u << 5) | 3u; // audio data block len 3
      x[5] = (1u << 3) | 1u; // LPCM 2ch
      x[6] = 0x04u;          // 48 kHz
      x[7] = 0x01u;
      uint8_t xsum = 0u;
      for (unsigned i = 0; i < 127u; ++i) xsum = static_cast<uint8_t>(xsum + x[i]);
      x[127] = static_cast<uint8_t>(0u - xsum);
    }
  }

  Wcd939xIo makeWcdIo() {
    Wcd939xIo io;
    io.ctx = this;
    io.i2cRead = [](void *c, uint8_t addr, uint8_t reg, uint8_t *out) -> int {
      auto *f = static_cast<FakeDpHardware *>(c);
      if (addr != board::kWcdUsbssI2cAddr || f->wcdFailI2c || !out) return -1;
      if (reg == wcd939x_reg::kPageSelect) {
        *out = f->wcdPage;
        return 0;
      }
      const uint16_t fullReg = static_cast<uint16_t>((static_cast<uint16_t>(f->wcdPage) << 8) | reg);
      if (fullReg == wcd939x_reg::kRegSwitchStatus1 && f->wcdOverrideStatus1) {
        *out = f->wcdForcedStatus1;
        return 0;
      }
      *out = (fullReg < sizeof(f->wcdPagedRegs)) ? f->wcdPagedRegs[fullReg] : 0u;
      return 0;
    };
    io.i2cWrite = [](void *c, uint8_t addr, uint8_t reg, uint8_t val) -> int {
      auto *f = static_cast<FakeDpHardware *>(c);
      if (addr != board::kWcdUsbssI2cAddr || f->wcdFailI2c) return -1;
      ++f->wcdWrites;
      if (reg == wcd939x_reg::kPageSelect) {
        f->wcdPage = val;
        ++f->wcdPageWrites;
        return 0;
      }
      const uint16_t fullReg = static_cast<uint16_t>((static_cast<uint16_t>(f->wcdPage) << 8) | reg);
      if (fullReg == wcd939x_reg::kRegSwitchSettingsEnable &&
          (f->wcdPagedRegs[fullReg] & wcd939x_reg::kEnSbuMask) &&
          !(val & wcd939x_reg::kEnSbuMask)) {
        f->wcdSawPreIsolate = true;
      }
      if (fullReg < sizeof(f->wcdPagedRegs)) f->wcdPagedRegs[fullReg] = val;
      if (fullReg == wcd939x_reg::kRegSwitchSettingsEnable || fullReg == wcd939x_reg::kRegSwitchSelect0) {
        const uint8_t en = f->wcdPagedRegs[wcd939x_reg::kRegSwitchSettingsEnable];
        const uint8_t sel = f->wcdPagedRegs[wcd939x_reg::kRegSwitchSelect0];
        const bool active = (en & wcd939x_reg::kEnDevice) != 0u &&
                            (en & wcd939x_reg::kEnSbuMask) == wcd939x_reg::kEnSbuMask;
        uint8_t st1 = wcd939x_reg::kStatus1SbuOpen;
        if (active) {
          st1 = ((sel & wcd939x_reg::kSelSbuFlipped) == wcd939x_reg::kSelSbuFlipped)
                    ? wcd939x_reg::kStatus1SbuFlipped
                    : wcd939x_reg::kStatus1SbuNormal;
        }
        // Preserve unrelated status bits (~0xcc) to test strict 0xcc masking on readback.
        f->wcdPagedRegs[wcd939x_reg::kRegSwitchStatus1] = static_cast<uint8_t>(st1 | 0x33u);
        if (fullReg == wcd939x_reg::kRegSwitchSettingsEnable && val == 0u) {
          f->record(EvAuxSwIsolate);
        }
      }
      return 0;
    };
    io.setSupply = [](void *c, bool on, uint32_t uv) -> int {
      auto *f = static_cast<FakeDpHardware *>(c);
      if (f->wcdFailSupply || (!on && f->rejectRelease == RejectRelease::Switch)) return -1;
      f->wcdSupplyOn = on;
      f->wcdSupplyUv = on ? uv : 0u;
      if (!on) f->record(EvAuxSwL7Off);
      return 0;
    };
    io.setReset = [](void *c, bool asserted) -> int {
      auto *f = static_cast<FakeDpHardware *>(c);
      if (f->wcdFailReset) return -1;
      if (asserted && !f->wcdResetAsserted) ++f->wcdResetPulses;
      f->wcdResetAsserted = asserted;
      return 0;
    };
    io.delayUs = [](void *c, uint32_t us) {
      auto *f = static_cast<FakeDpHardware *>(c);
      f->wcdDelayUsTotal += us;
      if (us > f->wcdMaxSingleDelayUs) f->wcdMaxSingleDelayUs = us;
    };
    return io;
  }

  AuxBus makeAuxBus() {
    AuxBus b;
    b.ctx = this;
    b.xfer = [](void *c, bool native, bool isRead, uint32_t addr,
                uint8_t *buf, uint8_t size, bool noStop) -> AuxStatus {
      auto *f = static_cast<FakeDpHardware *>(c);
      (void)noStop;
      if (!buf || !size || size > 16u) return AuxStatus::BadArg;
      if (f->auxTimeoutInject > 0u) { --f->auxTimeoutInject; return AuxStatus::Timeout; }
      if (f->auxDeferInject > 0u) { --f->auxDeferInject; return AuxStatus::Defer; }
      if (f->auxNackInject > 0u) { --f->auxNackInject; return AuxStatus::Nack; }

      if (!native) {
        if (!isRead && addr == 0x30u) {
          if (f->failEdidSegment) return AuxStatus::Nack;
          f->edidSeg = buf[0];
          return AuxStatus::Ok;
        }
        if (!isRead && addr == 0x50u) { f->edidOffset = buf[0]; return AuxStatus::Ok; }
        if (isRead && addr == 0x50u) {
          ++f->edidAuxReads;
          if (f->failEdidReads) return AuxStatus::Timeout;
          const unsigned start = static_cast<unsigned>(f->edidSeg) * 256u + f->edidOffset;
          if (start + size <= f->edidBlocks * 128u && start + size <= sizeof(f->edid)) {
            memcpy(buf, f->edid + start, size);
            return AuxStatus::Ok;
          }
          return AuxStatus::Nack;
        }
        return AuxStatus::Nack;
      }

      if (isRead) {
        ++f->auxReads;
        if (addr == kDpcdRev && size <= 16u) {
          memcpy(buf, f->dpcd, size);
          return AuxStatus::Ok;
        }
        if (addr == kDpcdExtCaps && size == 16u) {
          ++f->extCapsReads;
          if (f->failExtCaps) return AuxStatus::Nack;
          memcpy(buf, f->extCaps, 16u);
          return AuxStatus::Ok;
        }
        if (addr == kDpcdDscSupport && size == 16u) {
          ++f->dscCapsReads;
          if (f->failDscCaps) return AuxStatus::Nack;
          memcpy(buf, f->dscCaps, 16u);
          return AuxStatus::Ok;
        }
        if (addr == kDpcdFecCap && size == 1u) {
          ++f->fecCapReads;
          if (f->failFecCap) return AuxStatus::Nack;
          buf[0] = f->fecCap;
          return AuxStatus::Ok;
        }
        if (addr == kDpcdSinkCount) {
          if (f->failSinkCount) return AuxStatus::Nack;
          memset(buf, 0, size);
          buf[0] = f->sinkCount;
          if (size >= 8u && f->trainedLanes > 0u) {
            buf[2] = (f->trainedLanes >= 2u) ? 0x77u : 0x07u;
            buf[3] = (f->trainedLanes >= 4u) ? 0x77u : 0x00u;
            buf[4] = f->downstreamChanged ? 0x41u : 0x01u;
          }
          return AuxStatus::Ok;
        }
        if (addr == kDpcdLane01Status && size == 6u) {
          memset(buf, 0, 6u);
          ++f->statusReadCount;
          const bool badCfg =
              (f->forceFailRateAboveKhz && f->trainedRateKhz > f->forceFailRateAboveKhz) ||
              (f->forceFailLanesAbove && f->trainedLanes > f->forceFailLanesAbove);
          const uint8_t reqNibble = static_cast<uint8_t>((f->reqSwing & 3u) | ((f->reqPre & 3u) << 2));
          buf[4] = static_cast<uint8_t>(reqNibble | (reqNibble << 4));
          buf[5] = buf[4];

          const bool inCr = (f->trainPat == 0x21u);
          const bool inEq = (f->trainPat == 0x22u || f->trainPat == 0x23u || f->trainPat == 0x07u);
          if (inCr) {
            if (!badCfg && !f->forceAlwaysCrFail && f->statusReadCount >= f->crPassAfterReads) {
              buf[0] = (f->trainedLanes >= 2u) ? 0x11u : 0x01u;
              buf[1] = (f->trainedLanes >= 4u) ? 0x11u : 0x00u;
            }
          } else if (inEq) {
            buf[0] = (f->trainedLanes >= 2u) ? 0x11u : 0x01u;
            buf[1] = (f->trainedLanes >= 4u) ? 0x11u : 0x00u;
            if (!badCfg && !f->forceAlwaysEqFail && f->statusReadCount >= f->eqPassAfterReads) {
              buf[0] = (f->trainedLanes >= 2u) ? 0x77u : 0x07u;
              buf[1] = (f->trainedLanes >= 4u) ? 0x77u : 0x00u;
              buf[2] = 0x01u; // INTERLANE_ALIGN_DONE
            }
          }
          return AuxStatus::Ok;
        }
        return AuxStatus::Nack;
      }

      // Native DPCD write
      ++f->auxWrites;
      if (addr == f->denyDpcdAddress && (f->denyDpcdValue < 0 || f->denyDpcdValue == buf[0]))
        return AuxStatus::Nack;
      if ((addr >= kDpcdDscSupport && addr < kDpcdDscSupport + 16u) ||
          addr == kDpcdFecCap || addr == 0x00120u || addr == 0x00160u) {
        ++f->dscFecWrites;
      }
      if (addr == kDpcdLinkBwSet && size >= 2u) {
        f->trainedRateKhz = bwCodeToKhz(buf[0]);
        f->trainedLanes = buf[1] & 0x1fu;
        return AuxStatus::Ok;
      }
      if (addr == kDpcdTrainPatSet && size >= 1u) {
        f->trainPat = buf[0];
        f->statusReadCount = 0u;
        return AuxStatus::Ok;
      }
      if (addr == kDpcdTrainLane0Set && size >= 1u) {
        f->lastTrainLaneSet = buf[0];
        return AuxStatus::Ok;
      }
      if (addr == kDpcdDownspreadCtrl && size >= 1u) {
        f->lastDownspreadCtrl = buf[0];
        return AuxStatus::Ok;
      }
      if (addr == kDpcdSetPower && size >= 1u) {
        f->powerState = buf[0];
        if (buf[0] == 0x02u) f->record(EvSinkD3);
        return AuxStatus::Ok;
      }
      return AuxStatus::Ok;
    };
    return b;
  }

  QmpDpPhyOps makePhyOps() {
    QmpDpPhyOps o;
    o.ctx = this;
    o.writeAuxCfg = [](void *c, uint16_t off, uint8_t val) -> int {
      auto *f = static_cast<FakeDpHardware *>(c);
      for (size_t i = 0; i < board::kDpAuxCfgCount; ++i) {
        if (board::kDpAuxCfg[i].off == off) {
          f->auxCfgVals[i] = val;
          ++f->auxCfgWriteCount;
          return 0;
        }
      }
      return -1;
    };
    o.enableAuxBias = [](void *c, bool, bool) -> int {
      static_cast<FakeDpHardware *>(c)->phyBiasOn = true;
      return 0;
    };
    o.configurePll = [](void *c, uint32_t rate, uint8_t lanes, bool) -> int {
      auto *f = static_cast<FakeDpHardware *>(c);
      f->phyLastRateKhz = rate;
      f->phyLastLanes = lanes;
      return 0;
    };
    o.waitPllLock = [](void *c, uint32_t) -> int {
      auto *f = static_cast<FakeDpHardware *>(c);
      if (f->phyFailPllLock) return -1;
      f->phyPllLocked = true;
      return 0;
    };
    o.enableLanes = [](void *c, uint8_t, bool) -> int {
      static_cast<FakeDpHardware *>(c)->phyLanesOn = true;
      return 0;
    };
    o.setSwingPre = [](void *c, uint32_t, uint8_t v, uint8_t p) -> int {
      auto *f = static_cast<FakeDpHardware *>(c);
      if (f->phyFailSwing) return -1;
      f->phyLastSwing = v;
      f->phyLastPre = p;
      return 0;
    };
    o.powerOff = [](void *c, bool keepAux) -> int {
      auto *f = static_cast<FakeDpHardware *>(c);
      if (f->rejectRelease == RejectRelease::Phy) return -1;
      f->phyPllLocked = false;
      f->phyLanesOn = false;
      if (!keepAux) f->phyBiasOn = false;
      ++f->phyPowerOffCount;
      f->record(EvPhyOff);
      return 0;
    };
    return o;
  }

  VoteOps makeVoteOps() {
    VoteOps v;
    v.ctx = this;
    v.setMdssGdsc = [](void *c, bool on) -> int {
      auto *f = static_cast<FakeDpHardware *>(c);
      if (!on && f->rejectRelease == RejectRelease::Mdss) return -1;
      f->mdssGdscOn = on;
      if (!on) f->record(EvVotesOff);
      return 0;
    };
    v.setUsbPhyGdsc = [](void *c, bool on) -> int {
      auto *f = static_cast<FakeDpHardware *>(c);
      if (!on && f->rejectRelease == RejectRelease::Usb) return -1;
      f->usbGdscOn = on;
      return 0;
    };
    v.setPhySupplies = [](void *c, bool on) -> int {
      auto *f = static_cast<FakeDpHardware *>(c);
      if (!on && f->rejectRelease == RejectRelease::Supplies) return -1;
      f->phySuppliesOn = on;
      return 0;
    };
    v.setAuxClk = [](void *c, bool on) -> int {
      auto *f = static_cast<FakeDpHardware *>(c);
      if (!on && f->rejectRelease == RejectRelease::Aux) return -1;
      f->auxClkOn = on;
      if (!on) f->record(EvAuxClkOff);
      return 0;
    };
    v.setLinkClks = [](void *c, bool on) -> int {
      auto *f = static_cast<FakeDpHardware *>(c);
      if (!on && f->rejectRelease == RejectRelease::Link) return -1;
      f->linkClkOn = on;
      f->record(on ? EvLinkClkOn : EvLinkClkOff);
      return 0;
    };
    v.setPixelClk = [](void *c, uint32_t pclkHalfKhz, uint32_t) -> int {
      auto *f = static_cast<FakeDpHardware *>(c);
      if (!pclkHalfKhz && f->rejectRelease == RejectRelease::Pixel) return -1;
      if (pclkHalfKhz && f->pixelClkFailures) {
        --f->pixelClkFailures;
        return -1;
      }
      f->pixelClkOn = (pclkHalfKhz != 0u);
      f->lastPclkHalfKhz = pclkHalfKhz;
      if (!pclkHalfKhz) f->record(EvPixelClkOff);
      return 0;
    };
    v.sendUcsiSetUorDfp = [](void *c, const uint8_t msg[kUcsiWriteMsgBytes], uint32_t len) -> int {
      auto *f = static_cast<FakeDpHardware *>(c);
      if (len != kUcsiWriteMsgBytes) return -1;
      memcpy(f->ucsiLastMsg, msg, kUcsiWriteMsgBytes);
      ++f->ucsiSentCount;
      f->record(EvUcsiSetUorDfp);
      return 0;
    };
    return v;
  }

  ScanoutOps makeScanoutOps() {
    ScanoutOps s;
    s.ctx = this;
    s.start = [](void *c, const DpTiming &, const DpuPlan &, bool) -> bool {
      auto *f = static_cast<FakeDpHardware *>(c);
      f->dpuRunning = true;
      ++f->dpuStarts;
      f->record(EvDpuStart);
      if (f->scanoutFailures) {
        --f->scanoutFailures;
        return false;  // partial start: driver must undo the scanout
      }
      return true;
    };
    s.flip = [](void *c, uint32_t iova, uint32_t, bool, const UbwcDesc *ubwc) -> bool {
      auto *f = static_cast<FakeDpHardware *>(c);
      if (!f->dpuRunning) return false;
      f->lastFlipIova = iova;
      f->lastFlipUbwc = (ubwc && ubwc->active);
      ++f->dpuFlips;
      return true;
    };
    s.stop = [](void *c) {
      auto *f = static_cast<FakeDpHardware *>(c);
      f->dpuRunning = false;
      ++f->dpuStops;
      f->record(EvDpuStop);
    };
    return s;
  }

  static void hotplugCb(bool connected, void *c) {
    auto *f = static_cast<FakeDpHardware *>(c);
    f->hotplugConnected = connected;
    ++f->hotplugEvents;
    f->record(connected ? EvHotplugOn : EvHotplugOff);
  }
};

}  // namespace pianodp
#endif  // PIANO_DP_FAKE_HW
