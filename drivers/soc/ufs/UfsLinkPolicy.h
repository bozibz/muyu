// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room UFS 4.0 / UFSHCI 4.0 / UniPro 2.0 link speed and WriteBooster policy helpers.
// Specifications referenced: JEDEC JESD220F (UFS 4.0), JESD223E (UFSHCI 4.0), MIPI UniPro 2.0.
// Pure freestanding header (no IOKit dependency) so host tests exercise every branch.
#pragma once

#include <stddef.h>
#include <stdint.h>
#if __has_include(<stdio.h>)
#include <stdio.h>
#endif

namespace ufs_link {

// UniPro 2.0 PA attributes (DME_GET = 0x01, DME_SET = 0x02, DME_PEER_GET = 0x03).
constexpr uint16_t kPaActiveTxDataLanes    = 0x1560;
constexpr uint16_t kPaConnectedTxDataLanes = 0x1561;
constexpr uint16_t kPaTxGear               = 0x1568;
constexpr uint16_t kPaTxTermination        = 0x1569;
constexpr uint16_t kPaHsSeries             = 0x156a;
constexpr uint16_t kPaPwrMode              = 0x1571;
constexpr uint16_t kPaActiveRxDataLanes    = 0x1580;
constexpr uint16_t kPaConnectedRxDataLanes = 0x1581;
constexpr uint16_t kPaRxGear               = 0x1583;
constexpr uint16_t kPaRxTermination        = 0x1584;
constexpr uint16_t kPaMaxRxHsGear          = 0x1587;
constexpr uint16_t kPaTxHsAdaptType        = 0x15d4;

constexpr uint32_t kPwrModeFast            = 0x11;   // RX=FAST_MODE(1), TX=FAST_MODE(1)
constexpr uint32_t kHsSeriesB              = 2;
constexpr uint32_t kAdaptInitial           = 1;      // PA_INITIAL_ADAPT (HS-G4/G5)
constexpr uint32_t kAdaptNo                = 3;      // PA_NO_ADAPT (<= HS-G3)
constexpr uint32_t kTargetGear5            = 5;
constexpr uint32_t kIsUpms                 = 1U << 4;

// UFS 3.1 / 4.0 WriteBooster Query IDNs (JESD220F §14.1.4).
constexpr uint8_t kQueryOpcodeReadDesc     = 0x01;
constexpr uint8_t kQueryOpcodeReadAttr     = 0x03;
constexpr uint8_t kQueryOpcodeReadFlag     = 0x05;
constexpr uint8_t kQueryOpcodeSetFlag      = 0x06;

constexpr uint8_t kDescIdnDevice           = 0x00;
constexpr uint8_t kDescIdnGeometry         = 0x07;
constexpr uint16_t kDeviceDescReadLen      = 0x59;   // through dNumSharedWriteBoosterBufferAllocUnits
constexpr uint16_t kGeometryDescReadLen    = 0x57;   // through bSupportedWriteBoosterBufferTypes

constexpr uint8_t kFlagWbEn                = 0x0e;   // fWriteBoosterEn
constexpr uint8_t kFlagWbFlushEn           = 0x0f;   // fWriteBoosterBufferFlushEn
constexpr uint8_t kFlagWbFlushHibernate    = 0x10;   // fWriteBoosterBufferFlushDuringHibernate

constexpr uint8_t kAttrWbFlushStatus       = 0x1c;   // bWBBufferFlushStatus
constexpr uint8_t kAttrWbAvailBufSize      = 0x1d;   // bAvailableWBBufferSize (0..10 -> 0..100%)
constexpr uint8_t kAttrWbLifeTimeEst       = 0x1e;   // bWBBufferLifeTimeEst
constexpr uint8_t kAttrWbCurBufSize        = 0x1f;   // dCurrentWBBufferSize (alloc units)

constexpr uint32_t kExtFeatWriteBooster    = 1U << 8; // dExtendedUFSFeaturesSupport bit 8
constexpr uint16_t kDeviceDescMinSpec31    = 0x0310U; // UFS 3.1
constexpr uint16_t kDeviceDescSpec22       = 0x0220U; // UFS 2.2
constexpr uint32_t kWbLifeTimeEol          = 0x0bU;   // JESD220E/F end-of-life sentinel

// Runtime-only WriteBooster flags permitted by JESD220E/F (never CLEAR_FLAG / WRITE_DESCRIPTOR).
static inline bool wbFlagAllowed (uint8_t idn)
{
  return idn == kFlagWbEn || idn == kFlagWbFlushEn || idn == kFlagWbFlushHibernate;
}

// Health guard (JESD220E/F): life 1..10 (< 0x0b), available 0..10 (10% units), current <= allocUnits.
static inline bool wbHealthValid (uint32_t life, uint32_t available, uint32_t current, uint32_t allocUnits)
{
  return life >= 1U && life < kWbLifeTimeEol && available <= 10U && current <= allocUnits;
}

enum : uint32_t {
  kValidTxGear       = 1U << 0,
  kValidTxActive     = 1U << 1,
  kValidTxConnected  = 1U << 2,
  kValidRxGear       = 1U << 3,
  kValidRxActive     = 1U << 4,
  kValidRxConnected  = 1U << 5,
  kValidPwrMode      = 1U << 6,
  kValidHsSeries     = 1U << 7,
  kValidTxTerm       = 1U << 8,
  kValidRxTerm       = 1U << 9,
  kValidAdapt        = 1U << 10,
  kValidLocalMaxGear = 1U << 11,
  kValidPeerMaxGear  = 1U << 12,
};

struct UfsLinkState {
  uint32_t validMask = 0;
  uint32_t txGear = 0;
  uint32_t txActiveLanes = 0;
  uint32_t txConnectedLanes = 0;
  uint32_t rxGear = 0;
  uint32_t rxActiveLanes = 0;
  uint32_t rxConnectedLanes = 0;
  uint32_t pwrMode = 0;
  uint32_t hsSeries = 0;
  uint32_t txTerm = 0;
  uint32_t rxTerm = 0;
  uint32_t adaptType = 0;
  uint32_t localMaxRxHsGear = 0;
  uint32_t peerMaxRxHsGear = 0;

  bool has (uint32_t bit) const { return (validMask & bit) != 0; }
};

struct UfsWbState {
  bool probed = false;
  bool devDescValid = false;
  bool supported = false;
  bool enabled = false;
  bool flushEn = false;
  bool flushDuringHibernate = false;
  bool preserveUserSpace = false;
  uint16_t specVersion = 0;         // bcdDevice / wSpecVersion (e.g. 0x0400 = UFS 4.0)
  uint32_t bufferType = 0;          // 0 = LU-dedicated, 1 = shared
  uint32_t sharedAllocUnits = 0;    // dNumSharedWriteBoosterBufferAllocUnits
  uint32_t maxAllocUnits = 0;       // dWriteBoosterBufferMaxNAllocUnits
  uint32_t currentBufSize = 0;      // dCurrentWBBufferSize (alloc units)
  uint32_t availUnits = 0;          // bAvailableWBBufferSize (0..10)
  uint32_t lifeTimeEst = 0;         // bWBBufferLifeTimeEst
  uint32_t flushStatus = 0;         // bWBBufferFlushStatus
  uint32_t extFeatures = 0;         // dExtendedUFSFeaturesSupport
  uint32_t flagsValid = 0;          // bit0=en, bit1=flushEn, bit2=flushHib
  uint32_t attrsValid = 0;          // bit0=flushStatus, bit1=avail, bit2=life, bit3=curSize

  uint32_t availPct () const { return availUnits <= 10 ? availUnits * 10U : 100U; }
};

static inline uint32_t be32 (const uint8_t *p)
{
  return (uint32_t (p[0]) << 24) | (uint32_t (p[1]) << 16) | (uint32_t (p[2]) << 8) | p[3];
}

// Bounds-checked Device Descriptor decode (JESD220E/F Table 14.4).
static inline void decodeDeviceDescWb (const uint8_t *desc, uint32_t len, UfsWbState &wb)
{
  if (!desc || len < kDeviceDescReadLen || len > 255U) return;
  if (desc[0] < kDeviceDescReadLen || desc[0] > len || desc[1] != kDescIdnDevice) return;
  const uint16_t version = static_cast<uint16_t> ((uint32_t (desc[0x10]) << 8) | desc[0x11]);
  if (version < kDeviceDescMinSpec31 && version != kDeviceDescSpec22) return;
  wb.devDescValid = true;
  wb.specVersion = version;
  wb.extFeatures = be32 (desc + 0x4f);
  wb.supported = (wb.extFeatures & kExtFeatWriteBooster) != 0;
  wb.preserveUserSpace = desc[0x53] == 1U;
  wb.bufferType = desc[0x54];
  wb.sharedAllocUnits = be32 (desc + 0x55);
}

// Bounds-checked Geometry Descriptor decode (JESD220F Table 14.12).
static inline void decodeGeometryDescWb (const uint8_t *geo, uint32_t len, UfsWbState &wb)
{
  if (!geo || len < 0x53 || geo[1] != kDescIdnGeometry) return;
  wb.maxAllocUnits = be32 (geo + 0x4f);
}

static inline bool wbDescriptorEligible (const UfsWbState &wb)
{
  return wb.devDescValid &&
         wb.supported &&
         wb.bufferType == 1U &&
         wb.preserveUserSpace &&
         wb.sharedAllocUnits != 0U;
}

static inline bool wbHealthAttrsValid (const UfsWbState &wb)
{
  constexpr uint32_t kNeedAttrs = (1U << 1) | (1U << 2) | (1U << 3);  // avail, life, current
  return (wb.attrsValid & kNeedAttrs) == kNeedAttrs &&
         wbHealthValid (wb.lifeTimeEst, wb.availUnits, wb.currentBufSize, wb.sharedAllocUnits);
}

static inline bool wbCanEnable (const UfsWbState &wb, const char **why)
{
  if (!wb.probed) { *why = "WriteBooster not probed"; return false; }
  if (!wb.devDescValid) { *why = "invalid or unsupported UFS device descriptor"; return false; }
  if (!wb.supported) { *why = "WriteBooster unsupported by device"; return false; }
  if (wb.enabled) { *why = "already enabled"; return false; }
  if (wb.bufferType != 1U) {
    *why = "WriteBooster buffer is not shared (type != 1)";
    return false;
  }
  if (!wb.preserveUserSpace) {
    *why = "WriteBooster preserve-user-space is not enabled";
    return false;
  }
  if (wb.sharedAllocUnits == 0U) {
    *why = "shared WriteBooster buffer has zero allocation units";
    return false;
  }
  if ((wb.attrsValid & ((1U << 1) | (1U << 2) | (1U << 3))) != ((1U << 1) | (1U << 2) | (1U << 3))) {
    *why = "WriteBooster health attributes unavailable";
    return false;
  }
  if (!wbHealthValid (wb.lifeTimeEst, wb.availUnits, wb.currentBufSize, wb.sharedAllocUnits)) {
    *why = "WriteBooster health/lifetime check refused";
    return false;
  }
  *why = "";
  return true;
}

struct Gear5Plan {
  bool needed = false;
  bool allowed = false;
  uint32_t targetTxGear = 0;
  uint32_t targetRxGear = 0;
  uint32_t targetTxLanes = 0;
  uint32_t targetRxLanes = 0;
  const char *why = "";
};

static inline Gear5Plan planGear5 (const UfsLinkState &cur)
{
  Gear5Plan p;
  constexpr uint32_t kNeed = kValidTxGear | kValidRxGear | kValidTxActive | kValidRxActive |
                             kValidTxConnected | kValidRxConnected | kValidPwrMode | kValidHsSeries |
                             kValidLocalMaxGear | kValidPeerMaxGear;
  if ((cur.validMask & kNeed) != kNeed) {
    p.why = "missing PA attributes for HS-Gear5 check";
    return p;
  }
  if (!cur.txConnectedLanes || !cur.rxConnectedLanes) {
    p.why = "no connected data lanes";
    return p;
  }
  const uint32_t txLanes = cur.txConnectedLanes < 2 ? cur.txConnectedLanes : 2;
  const uint32_t rxLanes = cur.rxConnectedLanes < 2 ? cur.rxConnectedLanes : 2;
  if (cur.txGear == kTargetGear5 && cur.rxGear == kTargetGear5 &&
      cur.txActiveLanes == txLanes && cur.rxActiveLanes == rxLanes &&
      cur.pwrMode == kPwrModeFast && cur.hsSeries == kHsSeriesB) {
    p.needed = false;
    p.allowed = false;
    p.why = "already at HS-Gear5 Series B FAST_MODE";
    return p;
  }
  if (cur.localMaxRxHsGear < kTargetGear5 || cur.peerMaxRxHsGear < kTargetGear5) {
    p.why = cur.localMaxRxHsGear < kTargetGear5 ? "host PA_MAXRXHSGEAR < 5" : "peer PA_MAXRXHSGEAR < 5";
    return p;
  }
  p.needed = true;
  p.allowed = true;
  p.targetTxGear = kTargetGear5;
  p.targetRxGear = kTargetGear5;
  p.targetTxLanes = txLanes;
  p.targetRxLanes = rxLanes;
  p.why = "upgrade to HS-Gear5 Series B FAST_MODE";
  return p;
}

// Port for probeLinkState / negotiateGear5:
//   bool dmeGet (uint16_t attr, uint32_t *val, bool peer);
//   bool dmeSet (uint16_t attr, uint32_t val, uint32_t follow);
template <class Port>
static inline void probeLinkState (Port &port, UfsLinkState &out)
{
  out = UfsLinkState {};
  struct Entry { uint16_t attr; bool peer; uint32_t bit; uint32_t *dst; };
  const Entry items[] = {
    { kPaTxGear,               false, kValidTxGear,       &out.txGear },
    { kPaActiveTxDataLanes,    false, kValidTxActive,     &out.txActiveLanes },
    { kPaConnectedTxDataLanes, false, kValidTxConnected,  &out.txConnectedLanes },
    { kPaRxGear,               false, kValidRxGear,       &out.rxGear },
    { kPaActiveRxDataLanes,    false, kValidRxActive,     &out.rxActiveLanes },
    { kPaConnectedRxDataLanes, false, kValidRxConnected,  &out.rxConnectedLanes },
    { kPaPwrMode,              false, kValidPwrMode,      &out.pwrMode },
    { kPaHsSeries,             false, kValidHsSeries,     &out.hsSeries },
    { kPaTxTermination,        false, kValidTxTerm,       &out.txTerm },
    { kPaRxTermination,        false, kValidRxTerm,       &out.rxTerm },
    { kPaTxHsAdaptType,        false, kValidAdapt,        &out.adaptType },
    { kPaMaxRxHsGear,          false, kValidLocalMaxGear, &out.localMaxRxHsGear },
    { kPaMaxRxHsGear,          true,  kValidPeerMaxGear,  &out.peerMaxRxHsGear },
  };
  for (unsigned i = 0; i < sizeof (items) / sizeof (items[0]); ++i) {
    uint32_t v = 0;
    if (port.dmeGet (items[i].attr, &v, items[i].peer)) {
      *items[i].dst = v;
      out.validMask |= items[i].bit;
    }
  }
}

template <class Port>
static inline bool restoreLinkState (Port &port, const UfsLinkState &saved)
{
  bool ok = true;
  if (saved.has (kValidTxTerm))   ok = port.dmeSet (kPaTxTermination, saved.txTerm, 0) && ok;
  if (saved.has (kValidRxTerm))   ok = port.dmeSet (kPaRxTermination, saved.rxTerm, 0) && ok;
  if (saved.has (kValidHsSeries)) ok = port.dmeSet (kPaHsSeries, saved.hsSeries, 0) && ok;
  if (saved.has (kValidTxGear))   ok = port.dmeSet (kPaTxGear, saved.txGear, 0) && ok;
  if (saved.has (kValidRxGear))   ok = port.dmeSet (kPaRxGear, saved.rxGear, 0) && ok;
  if (saved.has (kValidTxActive)) ok = port.dmeSet (kPaActiveTxDataLanes, saved.txActiveLanes, 0) && ok;
  if (saved.has (kValidRxActive)) ok = port.dmeSet (kPaActiveRxDataLanes, saved.rxActiveLanes, 0) && ok;
  if (saved.has (kValidAdapt))    ok = port.dmeSet (kPaTxHsAdaptType, saved.adaptType, 0) && ok;
  else if (saved.has (kValidTxGear)) ok = port.dmeSet (kPaTxHsAdaptType, saved.txGear >= 4 ? kAdaptInitial : kAdaptNo, 0) && ok;
  if (saved.has (kValidPwrMode))  ok = port.dmeSet (kPaPwrMode, saved.pwrMode, kIsUpms) && ok;
  return ok;
}

// Negotiates HS-Gear5 Series B FAST_MODE with full rollback on any failure or readback mismatch.
// Returns true iff the link was upgraded (upgraded=true) and verified via readback.
// When already at HS-Gear5 or safely refused, returns false with *upgraded=false and *why set.
template <class Port>
static inline bool negotiateGear5 (Port &port, const UfsLinkState &saved, UfsLinkState &after,
                                   bool *upgraded, bool *rolledBack, const char **why)
{
  *upgraded = false;
  *rolledBack = false;
  after = saved;
  const Gear5Plan plan = planGear5 (saved);
  if (!plan.allowed) {
    *why = plan.why;
    return false;
  }
  const bool setOk =
    port.dmeSet (kPaTxTermination, 1U, 0) &&
    port.dmeSet (kPaRxTermination, 1U, 0) &&
    port.dmeSet (kPaHsSeries, kHsSeriesB, 0) &&
    port.dmeSet (kPaTxGear, plan.targetTxGear, 0) &&
    port.dmeSet (kPaRxGear, plan.targetRxGear, 0) &&
    port.dmeSet (kPaActiveTxDataLanes, plan.targetTxLanes, 0) &&
    port.dmeSet (kPaActiveRxDataLanes, plan.targetRxLanes, 0) &&
    port.dmeSet (kPaTxHsAdaptType, kAdaptInitial, 0) &&
    port.dmeSet (kPaPwrMode, kPwrModeFast, kIsUpms);
  if (!setOk) {
    *rolledBack = restoreLinkState (port, saved);
    probeLinkState (port, after);
    *why = "DME_SET power mode change to HS-Gear5 failed";
    return false;
  }
  probeLinkState (port, after);
  if (after.txGear != plan.targetTxGear || after.rxGear != plan.targetRxGear ||
      after.txActiveLanes != plan.targetTxLanes || after.rxActiveLanes != plan.targetRxLanes ||
      after.pwrMode != kPwrModeFast || after.hsSeries != kHsSeriesB) {
    *rolledBack = restoreLinkState (port, saved);
    probeLinkState (port, after);
    *why = "HS-Gear5 readback mismatch";
    return false;
  }
  *upgraded = true;
  *why = "upgraded to HS-Gear5 Series B FAST_MODE";
  return true;
}

// Port for probeAndEnableWb:
//   bool readDesc (uint8_t idn, uint8_t index, uint8_t selector, uint8_t *out, uint32_t cap, uint32_t *outLen);
//   bool readFlag (uint8_t idn, uint8_t index, uint32_t *val);
//   bool readAttr (uint8_t idn, uint8_t index, uint32_t *val);
//   bool setFlag  (uint8_t idn, uint8_t index);
template <class Port>
static inline void probeAndEnableWb (Port &port, bool enable, UfsWbState &wb, bool *changed, const char **why)
{
  wb = UfsWbState {};
  *changed = false;
  *why = "";
  uint8_t desc[256] = {};
  uint32_t len = 0;
  if (port.readDesc (kDescIdnDevice, 0, 0, desc, kDeviceDescReadLen, &len)) {
    decodeDeviceDescWb (desc, len, wb);
    wb.probed = true;
  }
  if (!wb.devDescValid || !wb.supported) {
    *why = !wb.probed ? "WriteBooster not probed"
         : !wb.devDescValid ? "invalid or unsupported UFS device descriptor"
         : "WriteBooster unsupported by device";
    return;
  }
  len = 0;
  if (port.readDesc (kDescIdnGeometry, 0, 0, desc, kGeometryDescReadLen, &len)) {
    decodeGeometryDescWb (desc, len, wb);
  }
  uint32_t v = 0;
  if (port.readFlag (kFlagWbEn, 0, &v) && v <= 1U) { wb.enabled = v != 0; wb.flagsValid |= 1U << 0; }
  if (port.readFlag (kFlagWbFlushEn, 0, &v) && v <= 1U) { wb.flushEn = v != 0; wb.flagsValid |= 1U << 1; }
  if (port.readFlag (kFlagWbFlushHibernate, 0, &v) && v <= 1U) { wb.flushDuringHibernate = v != 0; wb.flagsValid |= 1U << 2; }
  if (port.readAttr (kAttrWbFlushStatus, 0, &v)) { wb.flushStatus = v; wb.attrsValid |= 1U << 0; }
  if (port.readAttr (kAttrWbAvailBufSize, 0, &v)) { wb.availUnits = v; wb.attrsValid |= 1U << 1; }
  if (port.readAttr (kAttrWbLifeTimeEst, 0, &v)) { wb.lifeTimeEst = v; wb.attrsValid |= 1U << 2; }
  if (port.readAttr (kAttrWbCurBufSize, 0, &v)) { wb.currentBufSize = v; wb.attrsValid |= 1U << 3; }

  if (!enable) return;
  if (!wb.enabled) {
    if (!wbCanEnable (wb, why)) return;
  } else {
    *why = "already enabled";
    if (!wbDescriptorEligible (wb) || !wbHealthAttrsValid (wb)) return;
  }
  if ((wb.flagsValid & 0x07U) != 0x07U) {
    *why = "WriteBooster runtime flags unavailable";
    return;
  }
  // Runtime-only flags 0x0e -> 0x10 -> 0x0f (JESD220E/F; ShengUfs WriteBooster.h).
  // Existing true flags are preserved; CLEAR_FLAG and WRITE_DESCRIPTOR are never emitted.
  static constexpr uint8_t kOrder[3] = { kFlagWbEn, kFlagWbFlushHibernate, kFlagWbFlushEn };
  static constexpr unsigned kBit[3]  = { 0U, 2U, 1U };
  bool *const dst[3] = { &wb.enabled, &wb.flushDuringHibernate, &wb.flushEn };
  for (unsigned i = 0; i < 3U; ++i) {
    const uint8_t idn = kOrder[i];
    if (*dst[i]) continue;
    if (!wbFlagAllowed (idn)) {
      *why = "disallowed WriteBooster flag";
      return;
    }
    if (!port.setFlag (idn, 0)) {
      *why = idn == kFlagWbEn ? "SET FLAG fWriteBoosterEn refused" : "SET FLAG WriteBooster flush refused";
      return;
    }
    if (!port.readFlag (idn, 0, &v) || v != 1U) {
      *why = idn == kFlagWbEn ? "fWriteBoosterEn did not read back 1" : "WriteBooster flush flag did not read back 1";
      return;
    }
    *dst[i] = true;
    wb.flagsValid |= 1U << kBit[i];
    if (idn == kFlagWbEn) *changed = true;
  }
  if (port.readAttr (kAttrWbAvailBufSize, 0, &v)) { wb.availUnits = v; wb.attrsValid |= 1U << 1; }
  if (!port.readAttr (kAttrWbCurBufSize, 0, &v) || v == 0U || v > wb.sharedAllocUnits) {
    *why = "dCurrentWBBufferSize invalid after enable";
    return;
  }
  wb.currentBufSize = v;
  wb.attrsValid |= 1U << 3;
  if (*changed) *why = "WriteBooster enabled";
}

static inline int formatLinkSummary (char *buf, size_t cap, const UfsLinkState &link, const UfsWbState &wb)
{
  return snprintf (buf, cap,
                   "HS-G%u/%u L%u(%u)/%u(%u) pm=%02x s=%u maxG=%u/%u wb=%s%s avail=%u%% type=%u cur=%u",
                   link.txGear, link.rxGear,
                   link.txActiveLanes, link.txConnectedLanes,
                   link.rxActiveLanes, link.rxConnectedLanes,
                   link.pwrMode, link.hsSeries,
                   link.localMaxRxHsGear, link.peerMaxRxHsGear,
                   wb.supported ? "sup" : "no",
                   wb.enabled ? ":on" : ":off",
                   wb.availPct (), wb.bufferType, wb.currentBufSize);
}

}  // namespace ufs_link
