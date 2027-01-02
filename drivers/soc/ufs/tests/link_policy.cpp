// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan tests for UfsLinkPolicy.h (PA gear/lane probing, HS-Gear5 negotiation
// & rollback, WriteBooster descriptor decode & enable) and multi-descriptor UNMAP (RootUnmap.h).
#include "../UfsLinkPolicy.h"
#include "../RootUnmap.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

namespace {

struct FakeLinkPort {
  std::map<uint16_t, uint32_t> local;
  std::map<uint16_t, uint32_t> peer;
  std::vector<std::pair<uint16_t, uint32_t>> setLog;
  bool failPwrModeSet = false;
  bool ignoreGear5Apply = false;
  uint32_t lastFollow = 0;

  void seed (uint32_t gear = 4, uint32_t lanes = 2, uint32_t maxLocal = 5, uint32_t maxPeer = 5)
  {
    local[ufs_link::kPaTxGear] = gear;
    local[ufs_link::kPaRxGear] = gear;
    local[ufs_link::kPaActiveTxDataLanes] = lanes;
    local[ufs_link::kPaConnectedTxDataLanes] = 2;
    local[ufs_link::kPaActiveRxDataLanes] = lanes;
    local[ufs_link::kPaConnectedRxDataLanes] = 2;
    local[ufs_link::kPaPwrMode] = ufs_link::kPwrModeFast;
    local[ufs_link::kPaHsSeries] = ufs_link::kHsSeriesB;
    local[ufs_link::kPaTxTermination] = 1;
    local[ufs_link::kPaRxTermination] = 1;
    local[ufs_link::kPaTxHsAdaptType] = gear >= 4 ? ufs_link::kAdaptInitial : ufs_link::kAdaptNo;
    local[ufs_link::kPaMaxRxHsGear] = maxLocal;
    peer[ufs_link::kPaMaxRxHsGear] = maxPeer;
  }

  bool dmeGet (uint16_t attr, uint32_t *val, bool isPeer)
  {
    auto &m = isPeer ? peer : local;
    auto it = m.find (attr);
    if (it == m.end ()) return false;
    *val = it->second;
    return true;
  }

  bool dmeSet (uint16_t attr, uint32_t val, uint32_t follow)
  {
    setLog.push_back ({ attr, val });
    lastFollow = follow;
    if (attr == ufs_link::kPaPwrMode && val == ufs_link::kPwrModeFast && failPwrModeSet) {
      failPwrModeSet = false;
      return false;
    }
    if (ignoreGear5Apply && (attr == ufs_link::kPaTxGear || attr == ufs_link::kPaRxGear) && val == 5) {
      return true;  // hardware silently keeps old gear -> readback must catch mismatch & roll back
    }
    local[attr] = val;
    return true;
  }
};

struct FakeWbPort {
  uint8_t devDesc[ufs_link::kDeviceDescReadLen] = {};
  uint8_t geoDesc[ufs_link::kGeometryDescReadLen] = {};
  uint32_t devDescLen = ufs_link::kDeviceDescReadLen;
  uint32_t geoDescLen = ufs_link::kGeometryDescReadLen;
  bool failDevDesc = false;
  std::map<uint8_t, uint32_t> flags;
  std::map<uint8_t, uint32_t> attrs;
  bool refuseSetFlag = false;
  bool ignoreSetFlagEffect = false;
  unsigned readDescGeoCalls = 0;
  unsigned readFlagCalls = 0;
  unsigned readAttrCalls = 0;
  unsigned setFlagCalls = 0;
  std::vector<uint8_t> setFlagLog;

  void seedSupported (bool enabled = false, uint32_t type = 1, uint32_t sharedUnits = 256, uint32_t curSize = 256)
  {
    devDesc[0] = ufs_link::kDeviceDescReadLen;
    devDesc[1] = ufs_link::kDescIdnDevice;
    // wSpecVersion = 0x0400 (UFS 4.0) big-endian at offset 0x10..0x11
    devDesc[0x10] = 0x04;
    devDesc[0x11] = 0x00;
    // dExtendedUFSFeaturesSupport bit 8 (0x100) big-endian at offset 0x4f..0x52
    devDesc[0x51] = 0x01;
    devDesc[0x53] = 1;  // preserve user space
    devDesc[0x54] = static_cast<uint8_t> (type);
    devDesc[0x55] = static_cast<uint8_t> (sharedUnits >> 24);
    devDesc[0x56] = static_cast<uint8_t> (sharedUnits >> 16);
    devDesc[0x57] = static_cast<uint8_t> (sharedUnits >> 8);
    devDesc[0x58] = static_cast<uint8_t> (sharedUnits);

    geoDesc[0] = ufs_link::kGeometryDescReadLen;
    geoDesc[1] = ufs_link::kDescIdnGeometry;
    geoDesc[0x51] = 0x02;
    geoDesc[0x52] = 0x00;  // 512 max alloc units

    flags[ufs_link::kFlagWbEn] = enabled ? 1U : 0U;
    flags[ufs_link::kFlagWbFlushEn] = 0U;
    flags[ufs_link::kFlagWbFlushHibernate] = 0U;
    attrs[ufs_link::kAttrWbFlushStatus] = 0U;
    attrs[ufs_link::kAttrWbAvailBufSize] = 10U;  // 100%
    attrs[ufs_link::kAttrWbLifeTimeEst] = 1U;
    attrs[ufs_link::kAttrWbCurBufSize] = curSize;
  }

  bool readDesc (uint8_t idn, uint8_t, uint8_t, uint8_t *out, uint32_t cap, uint32_t *outLen)
  {
    if (idn == ufs_link::kDescIdnDevice) {
      if (failDevDesc) return false;
      const uint32_t n = devDescLen < cap ? devDescLen : cap;
      memcpy (out, devDesc, n);
      *outLen = n;
      return true;
    }
    if (idn == ufs_link::kDescIdnGeometry) {
      ++readDescGeoCalls;
      const uint32_t n = geoDescLen < cap ? geoDescLen : cap;
      memcpy (out, geoDesc, n);
      *outLen = n;
      return true;
    }
    return false;
  }
  bool readFlag (uint8_t idn, uint8_t, uint32_t *val)
  {
    ++readFlagCalls;
    auto it = flags.find (idn);
    if (it == flags.end ()) return false;
    *val = it->second;
    return true;
  }
  bool readAttr (uint8_t idn, uint8_t, uint32_t *val)
  {
    ++readAttrCalls;
    auto it = attrs.find (idn);
    if (it == attrs.end ()) return false;
    *val = it->second;
    return true;
  }
  bool setFlag (uint8_t idn, uint8_t)
  {
    ++setFlagCalls;
    setFlagLog.push_back (idn);
    if (refuseSetFlag) return false;
    if (!ignoreSetFlagEffect) flags[idn] = 1U;
    return true;
  }
};

void testGear5NegotiationAndRefusals ()
{
  // Happy path: HS-G4 1-lane -> HS-G5 2-lane Series B FAST_MODE.
  {
    FakeLinkPort p;
    p.seed (4, 1, 5, 5);
    ufs_link::UfsLinkState before, after;
    ufs_link::probeLinkState (p, before);
    bool upgraded = false, rolledBack = false;
    const char *why = "";
    assert (ufs_link::negotiateGear5 (p, before, after, &upgraded, &rolledBack, &why));
    assert (upgraded && !rolledBack);
    assert (after.txGear == 5 && after.rxGear == 5);
    assert (after.txActiveLanes == 2 && after.rxActiveLanes == 2);
    assert (after.pwrMode == ufs_link::kPwrModeFast && after.hsSeries == ufs_link::kHsSeriesB);
    assert (p.lastFollow == ufs_link::kIsUpms);
  }

  // Already at HS-Gear5 2-lane Series B -> no DME_SET emitted.
  {
    FakeLinkPort p;
    p.seed (5, 2, 5, 5);
    ufs_link::UfsLinkState before, after;
    ufs_link::probeLinkState (p, before);
    bool upgraded = false, rolledBack = false;
    const char *why = "";
    assert (!ufs_link::negotiateGear5 (p, before, after, &upgraded, &rolledBack, &why));
    assert (!upgraded && p.setLog.empty ());
  }

  // Host or peer max gear < 5 -> refused safely without touching link.
  {
    FakeLinkPort p;
    p.seed (4, 2, 4, 5);
    ufs_link::UfsLinkState before, after;
    ufs_link::probeLinkState (p, before);
    bool upgraded = false, rolledBack = false;
    const char *why = "";
    assert (!ufs_link::negotiateGear5 (p, before, after, &upgraded, &rolledBack, &why));
    assert (!upgraded && p.setLog.empty ());

    p.seed (4, 2, 5, 4);
    ufs_link::probeLinkState (p, before);
    assert (!ufs_link::negotiateGear5 (p, before, after, &upgraded, &rolledBack, &why));
    assert (!upgraded && p.setLog.empty ());
  }

  // PA_PWRMODE failure -> rolls back cleanly to saved HS-G4 1-lane.
  {
    FakeLinkPort p;
    p.seed (4, 1, 5, 5);
    p.failPwrModeSet = true;
    ufs_link::UfsLinkState before, after;
    ufs_link::probeLinkState (p, before);
    bool upgraded = false, rolledBack = false;
    const char *why = "";
    assert (!ufs_link::negotiateGear5 (p, before, after, &upgraded, &rolledBack, &why));
    assert (!upgraded && rolledBack);
    assert (after.txGear == 4 && after.rxGear == 4 && after.txActiveLanes == 1);
  }

  // Readback mismatch -> rolls back cleanly to saved HS-G4.
  {
    FakeLinkPort p;
    p.seed (4, 2, 5, 5);
    p.ignoreGear5Apply = true;
    ufs_link::UfsLinkState before, after;
    ufs_link::probeLinkState (p, before);
    bool upgraded = false, rolledBack = false;
    const char *why = "";
    assert (!ufs_link::negotiateGear5 (p, before, after, &upgraded, &rolledBack, &why));
    assert (!upgraded && rolledBack);
    assert (after.txGear == 4 && after.rxGear == 4);
  }
}

void testWriteBoosterProbeAndEnable ()
{
  // Probe-only (enable=false): never issues SET FLAG.
  {
    FakeWbPort wp;
    wp.seedSupported (false);
    ufs_link::UfsWbState wb;
    bool changed = false;
    const char *why = "";
    ufs_link::probeAndEnableWb (wp, false, wb, &changed, &why);
    assert (wb.probed && wb.supported && !wb.enabled);
    assert (wb.bufferType == 1 && wb.sharedAllocUnits == 256 && wb.maxAllocUnits == 512);
    assert (wb.availPct () == 100 && wb.lifeTimeEst == 1 && wb.currentBufSize == 256);
    assert (!changed && wp.setFlagCalls == 0);
  }

  // Enable happy path: sets runtime flags strictly in 0x0e -> 0x10 -> 0x0f order.
  {
    FakeWbPort wp;
    wp.seedSupported (false);
    ufs_link::UfsWbState wb;
    bool changed = false;
    const char *why = "";
    ufs_link::probeAndEnableWb (wp, true, wb, &changed, &why);
    assert (changed && wb.enabled && wb.flushDuringHibernate && wb.flushEn);
    assert (wp.setFlagCalls == 3);
    assert (wp.setFlagLog.size () == 3);
    assert (wp.setFlagLog[0] == ufs_link::kFlagWbEn);
    assert (wp.setFlagLog[1] == ufs_link::kFlagWbFlushHibernate);
    assert (wp.setFlagLog[2] == ufs_link::kFlagWbFlushEn);
  }

  // Flag allowlist rejects non-runtime IDNs.
  {
    assert (ufs_link::wbFlagAllowed (0x0eU));
    assert (ufs_link::wbFlagAllowed (0x0fU));
    assert (ufs_link::wbFlagAllowed (0x10U));
    assert (!ufs_link::wbFlagAllowed (0x00U));
    assert (!ufs_link::wbFlagAllowed (0x0dU));
    assert (!ufs_link::wbFlagAllowed (0x11U));
  }

  // JESD220E/F lifetime & safety refusals: life 0 / >=0x0b, preserveUserSpace != 1, bufferType != 1,
  // available > 10, current > sharedAllocUnits, old specVersion (<0x0310 and !=0x0220).
  {
    auto checkRefused = [] (auto mutate) {
      FakeWbPort wp;
      wp.seedSupported (false);
      mutate (wp);
      ufs_link::UfsWbState wb;
      bool changed = false;
      const char *why = "";
      ufs_link::probeAndEnableWb (wp, true, wb, &changed, &why);
      assert (!changed && !wb.enabled && wp.setFlagCalls == 0);
    };
    checkRefused ([] (FakeWbPort &wp) { wp.attrs[ufs_link::kAttrWbLifeTimeEst] = 0U; });
    checkRefused ([] (FakeWbPort &wp) { wp.attrs[ufs_link::kAttrWbLifeTimeEst] = 0x0bU; });
    checkRefused ([] (FakeWbPort &wp) { wp.attrs[ufs_link::kAttrWbLifeTimeEst] = 0x0cU; });
    checkRefused ([] (FakeWbPort &wp) { wp.attrs[ufs_link::kAttrWbAvailBufSize] = 11U; });
    checkRefused ([] (FakeWbPort &wp) { wp.attrs[ufs_link::kAttrWbCurBufSize] = 257U; });
    checkRefused ([] (FakeWbPort &wp) { wp.devDesc[0x53] = 0U; });  // preserveUserSpace == 0
    checkRefused ([] (FakeWbPort &wp) { wp.devDesc[0x53] = 2U; });  // preserveUserSpace != 1
    checkRefused ([] (FakeWbPort &wp) { wp.devDesc[0x54] = 0U; });  // LU-dedicated (not shared)
    checkRefused ([] (FakeWbPort &wp) { wp.devDesc[0x10] = 0x03U; wp.devDesc[0x11] = 0x00U; });  // UFS 3.0
  }

  // Already enabled with unhealthy lifetime does NOT touch flush flags.
  {
    FakeWbPort wp;
    wp.seedSupported (true);
    wp.attrs[ufs_link::kAttrWbLifeTimeEst] = 0x0bU;
    ufs_link::UfsWbState wb;
    bool changed = false;
    const char *why = "";
    ufs_link::probeAndEnableWb (wp, true, wb, &changed, &why);
    assert (!changed && wb.enabled && wp.setFlagCalls == 0);
  }

  // Already enabled and healthy sets only missing runtime flags (0x10 -> 0x0f).
  {
    FakeWbPort wp;
    wp.seedSupported (true);
    ufs_link::UfsWbState wb;
    bool changed = false;
    const char *why = "";
    ufs_link::probeAndEnableWb (wp, true, wb, &changed, &why);
    assert (!changed && wb.enabled && wb.flushDuringHibernate && wb.flushEn);
    assert (wp.setFlagLog.size () == 2);
    assert (wp.setFlagLog[0] == ufs_link::kFlagWbFlushHibernate);
    assert (wp.setFlagLog[1] == ufs_link::kFlagWbFlushEn);
  }

  // Refused when zero buffer allocated.
  {
    FakeWbPort wp;
    wp.seedSupported (false, 1, 0, 0);
    ufs_link::UfsWbState wb;
    bool changed = false;
    const char *why = "";
    ufs_link::probeAndEnableWb (wp, true, wb, &changed, &why);
    assert (!changed && !wb.enabled && wp.setFlagCalls == 0);
  }

  // Refused when short/unsupported Device Descriptor, or WriteBooster unsupported bit:
  // zero geometry desc, readFlag, readAttr, or setFlag ops must be issued (both enable=false and true).
  {
    for (int enableInt = 0; enableInt <= 1; ++enableInt) {
      const bool enable = enableInt != 0;

      // Device descriptor read failure (probed=false, devDescValid=false, supported=false).
      {
        FakeWbPort wp;
        wp.seedSupported (false);
        wp.failDevDesc = true;
        ufs_link::UfsWbState wb;
        bool changed = false;
        const char *why = "";
        ufs_link::probeAndEnableWb (wp, enable, wb, &changed, &why);
        assert (!wb.probed && !wb.devDescValid && !wb.supported && !wb.enabled && !changed);
        assert (wp.readDescGeoCalls == 0 && wp.readFlagCalls == 0 &&
                wp.readAttrCalls == 0 && wp.setFlagCalls == 0);
        assert (why && strcmp (why, "WriteBooster not probed") == 0);
      }

      // Short Device Descriptor (probed=true, devDescValid=false, supported=false).
      {
        FakeWbPort wp;
        wp.seedSupported (false);
        wp.devDescLen = 0x20;
        ufs_link::UfsWbState wb;
        bool changed = false;
        const char *why = "";
        ufs_link::probeAndEnableWb (wp, enable, wb, &changed, &why);
        assert (wb.probed && !wb.devDescValid && !wb.supported && !wb.enabled && !changed);
        assert (wp.readDescGeoCalls == 0 && wp.readFlagCalls == 0 &&
                wp.readAttrCalls == 0 && wp.setFlagCalls == 0);
        assert (why && strcmp (why, "invalid or unsupported UFS device descriptor") == 0);
      }

      // Unsupported spec version UFS 3.0 (probed=true, devDescValid=false, supported=false).
      {
        FakeWbPort wp;
        wp.seedSupported (false);
        wp.devDesc[0x10] = 0x03U;
        wp.devDesc[0x11] = 0x00U;
        ufs_link::UfsWbState wb;
        bool changed = false;
        const char *why = "";
        ufs_link::probeAndEnableWb (wp, enable, wb, &changed, &why);
        assert (wb.probed && !wb.devDescValid && !wb.supported && !wb.enabled && !changed);
        assert (wp.readDescGeoCalls == 0 && wp.readFlagCalls == 0 &&
                wp.readAttrCalls == 0 && wp.setFlagCalls == 0);
        assert (why && strcmp (why, "invalid or unsupported UFS device descriptor") == 0);
      }

      // Valid Device Descriptor but WriteBooster bit clear (devDescValid=true, supported=false).
      {
        FakeWbPort wp;
        wp.seedSupported (false);
        wp.devDesc[0x51] = 0x00U;  // clear dExtendedUFSFeaturesSupport bit 8
        ufs_link::UfsWbState wb;
        bool changed = false;
        const char *why = "";
        ufs_link::probeAndEnableWb (wp, enable, wb, &changed, &why);
        assert (wb.probed && wb.devDescValid && !wb.supported && !wb.enabled && !changed);
        assert (wp.readDescGeoCalls == 0 && wp.readFlagCalls == 0 &&
                wp.readAttrCalls == 0 && wp.setFlagCalls == 0);
        assert (why && strcmp (why, "WriteBooster unsupported by device") == 0);
      }
    }
  }

  // Ignored SET FLAG readback stays 0 and changed=false.
  {
    FakeWbPort wp;
    wp.seedSupported (false);
    wp.ignoreSetFlagEffect = true;
    ufs_link::UfsWbState wb;
    bool changed = false;
    const char *why = "";
    ufs_link::probeAndEnableWb (wp, true, wb, &changed, &why);
    assert (!changed && !wb.enabled);
  }

  // Summary formatting sanity.
  {
    FakeLinkPort p;
    p.seed (5, 2, 5, 5);
    ufs_link::UfsLinkState link;
    ufs_link::probeLinkState (p, link);
    ufs_link::UfsWbState wb;
    wb.supported = true;
    wb.enabled = true;
    wb.availUnits = 8;
    wb.bufferType = 1;
    wb.currentBufSize = 256;
    char buf[192];
    const int n = ufs_link::formatLinkSummary (buf, sizeof (buf), link, wb);
    assert (n > 0 && strstr (buf, "HS-G5/5 L2(2)/2(2)") && strstr (buf, "wb=sup:on avail=80%"));
  }
}

void testMultiDescriptorUnmap ()
{
  constexpr uint64_t kFloor = 1000, kEnd = 50000;
  UfsUnmapDesc descs[4] = {
    { 1000, 16 },
    { 2048, 32 },
    { 10000, 64 },
    { 49990, 10 },
  };
  uint8_t cdb[10];
  uint8_t list[kUfsUnmapHeaderBytes + 4 * kUfsUnmapDescBytes];
  const uint32_t bytes = ufsUnmapCommandMulti (cdb, list, descs, 4);
  assert (bytes == 8 + 4 * 16);

  unsigned count = 0;
  uint64_t total = 0;
  assert (ufsUnmapAllowedMulti (cdb, list, bytes, kFloor, kEnd, 4, &count, &total));
  assert (count == 4 && total == 122);
  // Reject if maxDescs too low.
  assert (!ufsUnmapAllowedMulti (cdb, list, bytes, kFloor, kEnd, 3, &count, &total));
  // Verify every descriptor decodes cleanly.
  for (unsigned k = 0; k < 4; ++k) {
    uint64_t lba = 0;
    uint32_t blk = 0;
    ufsUnmapReadDesc (list, k, &lba, &blk);
    assert (lba == descs[k].lba && blk == descs[k].blocks);
  }
  // Tamper descriptor 2 to exceed kEnd -> rejected.
  descs[2] = { kEnd - 5, 10 };
  ufsUnmapCommandMulti (cdb, list, descs, 4);
  assert (!ufsUnmapAllowedMulti (cdb, list, bytes, kFloor, kEnd, 4, &count, &total));
  // Tamper descriptor 0 below floor -> rejected.
  descs[2] = { 10000, 64 };
  descs[0] = { kFloor - 1, 2 };
  ufsUnmapCommandMulti (cdb, list, descs, 4);
  assert (!ufsUnmapAllowedMulti (cdb, list, bytes, kFloor, kEnd, 4, &count, &total));
  // Tamper reserved byte in descriptor 3 -> rejected.
  descs[0] = { 1000, 16 };
  ufsUnmapCommandMulti (cdb, list, descs, 4);
  list[kUfsUnmapHeaderBytes + 3 * kUfsUnmapDescBytes + 15] = 1;
  assert (!ufsUnmapAllowedMulti (cdb, list, bytes, kFloor, kEnd, 4, &count, &total));
}

}  // namespace

int main ()
{
  testGear5NegotiationAndRefusals ();
  testWriteBoosterProbeAndEnable ();
  testMultiDescriptorUnmap ();
  std::puts ("ufs-link-policy: all tests passed");
  return 0;
}
