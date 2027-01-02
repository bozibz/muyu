// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for RootCommands.h:
//   - ShengUfs PR #18 (e4bff38): gUfsProbing keeps UTRD/UCD cache maintenance active on non-snooping cold boots,
//     hostProbeSnoop detects mismatch without quarantining gHost, hostRestartQueue clears UTRLCLR + IS + verifies NOP.
//   - ShengUfs PR #22 (4d086a9): direct PRDT streaming into slot.ucd + kPrdtOffset (zero gSlotPrds, zero stack PRD),
//     iterative hostRead4k/hostWrite4k, overflow-safe PRDT validation, and physPages async retry preservation.
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

// Minimal XNU-free stubs required by RootTransportLayout.h, RootQueue.h, RootCommands.h.
using IOReturn = int;
using IOLock = int;
static constexpr IOReturn kIOReturnSuccess = 0;
static constexpr IOReturn kIOReturnBadArgument = -1;
static constexpr IOReturn kIOReturnNotWritable = -2;
static constexpr IOReturn kIOReturnNotReady = -3;
static constexpr IOReturn kIOReturnBusy = -4;
static constexpr IOReturn kIOReturnIOError = -5;
static constexpr IOReturn kIOReturnTimeout = -6;
static constexpr IOReturn kIOReturnUnsupported = -7;
static constexpr IOReturn kIOReturnError = -8;
static constexpr int kMicrosecondScale = 1;
static constexpr int kMillisecondScale = 1000;
static constexpr int THREAD_UNINT = 0;
static constexpr unsigned kUfsDmaGranule = 4096U;
static constexpr unsigned kUfsDmaGranuleMask = 4095U;

#ifndef NATIVE_UFS_DATA_WRITES
#define NATIVE_UFS_DATA_WRITES 1
#endif

#include "RootDiagnostics.h"
#include "RootTransportLayout.h"
#include "RootUnmap.h"
#include "TransferPoll.h"
#include "UfsAsyncQueue.h"
#include "UfsRetryQueue.h"
#include "WriteRangePolicy.h"

namespace {
struct UfsSlot;
struct UfsAsyncStoreReq;

enum class Fault { None, Timeout, Fatal, CheckCondition, Stop, Start, HighBase };

struct FakeHost {
  uintptr_t hc = 1;
  uint8_t *virt = nullptr;
  uint64_t phys = 0x8cb5e9000ULL;
  IOLock *lock = nullptr;
  bool ready = true;
  bool poisoned = false;
};

static FakeHost gHost;
static UfsRootDiagnostics gRootDiagnostic;
static UfsSlotDiagnostic gSlotDiag[kSlots];
static bool gCoherentDma = false;
static uint64_t gDmaLimit = 0x1000000000ULL;
static int gLockStorage = 0;

static std::array<uint8_t, kDmaBytes> gMem {};
static std::array<uint8_t, kDmaBytes> gDevice {};
static std::array<uint32_t, 0x400> gRegs {};
static Fault gFault = Fault::None;
static bool gSnoops = false;
static bool gStaleCommand = false;
static bool gUtrdCleaned = false;
static bool gUcdCleaned = false;
static bool gDataCleaned = false;
static bool gDataInvalidated = false;
static unsigned gUtrdCleanCount = 0;
static unsigned gUcdCleanCount = 0;
static unsigned gUtrdInvalCount = 0;
static unsigned gUcdInvalCount = 0;
static unsigned gDataCleanCount = 0;
static unsigned gDataInvalCount = 0;
static unsigned gPhysCleanCalls = 0;
static unsigned gPhysCivacCalls = 0;
static unsigned gPhysInvalCalls = 0;
static unsigned gDmaAddrCalls = 0;
static unsigned gRead58Calls = 0;
static unsigned gRead20Calls = 0;
static unsigned gRead58AtDoorbell = 0;
static unsigned gRead20AtDoorbell = 0;
static unsigned gDoorbellCount = 0;
static uint64_t gNow = 0;
static uint64_t gZeroCopyBaseVa = 0;
static uint64_t gZeroCopyBasePa = 0x900000000ULL;
static bool gForceBusyOnce = false;
static unsigned gBusyInjected = 0;
static bool gMockIrqMode = false;
static unsigned gAsyncSubmitCalls = 0;
static bool gMockClocksUp = true;
static bool gMockClockBlocked = false;
static bool gMockResumeOwner = false;
static unsigned gUnclockedMmioCount = 0;
static unsigned gAsyncSubmitDirectCalls = 0;
static void (*gOnSlotSleepHook) (void) = nullptr;

static void resetModel (Fault f = Fault::None);
static void rootStage (const char *) {}
static uint64_t mach_absolute_time () { return gNow; }
static void clock_interval_to_deadline (uint32_t interval, int scale, uint64_t *deadline)
{
  *deadline = gNow + uint64_t (interval) * uint64_t (scale);
}
static void IODelay (unsigned us) { gNow += us; }
static void IOLockLock (IOLock *) {}
static void IOLockUnlock (IOLock *) {}
static bool IOLockTryLock (IOLock *) { return true; }
static void IOLockSleep (IOLock *, void *, int)
{
  if (gOnSlotSleepHook) gOnSlotSleepHook ();
}
static void IOLockWakeup (IOLock *, void *, bool) {}
static bool hostInterruptMode () { return gMockIrqMode; }
static unsigned gWaitPolledCalls = 0;
static void hostWaitPolled (unsigned, uint64_t) { ++gWaitPolledCalls; gNow += 2; }
static bool hostRecoverEnabled () { return false; }
static bool hostRecoverOwner () { return false; }
static bool hostPowerClocksUp () { return gMockClocksUp; }
static inline bool hostPowerCanTouchMmio () { return gMockClocksUp && !gMockClockBlocked; }
static bool hostPowerResumeOwner () { return gMockResumeOwner; }
static bool hostRecoverFault (const char *) { return false; }
static bool hostAsyncRecovering () { return false; }
static bool hostAsyncPoisoned () { return false; }
static bool hostAsyncSubmit (const UfsSlot &, uint64_t, UfsAsyncCallback, void *)
{
  ++gAsyncSubmitCalls;
  return false;
}
static bool hostAsyncSubmitDirect (const UfsSlot &, uint64_t)
{
  ++gAsyncSubmitDirectCalls;
  return false;
}
static bool hostAsyncSubmitBatch (const UfsAsyncBatchItem *, unsigned) { return false; }
static void hostAsyncWaitDirect (unsigned, int *, uint32_t *, bool *) {}
static uint32_t hostFatalStatusMask () { return kUfsFatalStatus; }
static void hostAccountStoreOp (bool, uint64_t) {}
static uint64_t hostPerfNow () { return 0; }
static void hostPerfSpan (unsigned, uint64_t, uint64_t) {}
static void hostPerfDepth (int) {}
static void hostCpuQosBegin () {}
static void hostCpuQosEnd () {}
static bool hostScheduleStoreRetry (UfsAsyncStoreReq *, uint32_t) { return false; }
static IOReturn recordTransport (IOReturn r, uint32_t ocs, unsigned slotIndex = kSlots)
{
  if (slotIndex < kSlots) { gSlotDiag[slotIndex].result = uint32_t (r); gSlotDiag[slotIndex].ocs = ocs; }
  return r;
}
static void ufsDmaWmb () {}
static void ufsDmaRmb () {}
static void hostDmaCleanPhysTable (const uint32_t *, unsigned prds) { gPhysCleanCalls += prds; }
static void hostDmaCivacPhysTable (const uint32_t *, unsigned prds) { gPhysCivacCalls += prds; }
static void hostDmaInvalPhysTable (const uint32_t *, unsigned prds) { gPhysInvalCalls += prds; }
static uint64_t hostDmaAddress (const void *va)
{
  ++gDmaAddrCalls;
  const uint64_t p = reinterpret_cast<uintptr_t> (va);
  if (gZeroCopyBaseVa && p >= gZeroCopyBaseVa && p < gZeroCopyBaseVa + (4ULL << 20)) {
    return gZeroCopyBasePa + (p - gZeroCopyBaseVa);
  }
  if (p >= reinterpret_cast<uintptr_t> (gMem.data ()) && p < reinterpret_cast<uintptr_t> (gMem.data () + gMem.size ())) {
    return gHost.phys + (p - reinterpret_cast<uintptr_t> (gMem.data ()));
  }
  return 0;
}

static bool rangeIn (const void *ptr, size_t len, size_t off, size_t sz)
{
  const uintptr_t p = reinterpret_cast<uintptr_t> (ptr);
  const uintptr_t b = reinterpret_cast<uintptr_t> (gMem.data ()) + off;
  return p < b + sz && p + len > b;
}

static void cacheCivac (const void *start, size_t length)
{
  if (rangeIn (start, length, 0, kUcdOffset)) { gUtrdCleaned = true; ++gUtrdCleanCount; }
  else if (rangeIn (start, length, kUcdOffset, kUcdStride)) { gUcdCleaned = true; ++gUcdCleanCount; }
  else { gDataCleaned = true; ++gDataCleanCount; }
  const uintptr_t p = reinterpret_cast<uintptr_t> (start);
  const uintptr_t base = reinterpret_cast<uintptr_t> (gMem.data ());
  if (p >= base && p + length <= base + gMem.size ()) {
    std::memcpy (gDevice.data () + (p - base), start, length);
  }
}

static void cacheClean (const void *start, size_t length) { cacheCivac (start, length); }

static void cacheInvalidate (const void *start, size_t length)
{
  if (rangeIn (start, length, 0, kUcdOffset)) { ++gUtrdInvalCount; }
  else if (rangeIn (start, length, kUcdOffset, kUcdStride)) { ++gUcdInvalCount; }
  else { gDataInvalidated = true; ++gDataInvalCount; }
  const uintptr_t p = reinterpret_cast<uintptr_t> (start);
  const uintptr_t base = reinterpret_cast<uintptr_t> (gMem.data ());
  if (p >= base && p + length <= base + gMem.size ()) {
    std::memcpy (const_cast<void *> (start), gDevice.data () + (p - base), length);
  }
}

static uint32_t read32 (uintptr_t, unsigned offset)
{
  if (!gMockClocksUp || (gMockClockBlocked && !gMockResumeOwner)) ++gUnclockedMmioCount;
  if (offset == 0x58) ++gRead58Calls;
  else if (offset == 0x20) ++gRead20Calls;
  return gRegs.at (offset / 4);
}

static void handleDoorbell (uint32_t value)
{
  if (!gDoorbellCount) {
    gRead58AtDoorbell = gRead58Calls;
    gRead20AtDoorbell = gRead20Calls;
  }
  ++gDoorbellCount;
  if (gSnoops) std::memcpy (gDevice.data (), gMem.data (), gMem.size ());
  assert (value && !(value & (value - 1)));
  unsigned entry = 0;
  while ((value >> entry) != 1U) ++entry;
  const unsigned slot = entry / 2;
  const uint8_t *utrd = gDevice.data () + ufsSlotUtrdOffset (slot);
  if (!gSnoops && std::memcmp (utrd, gMem.data () + ufsSlotUtrdOffset (slot), 32) != 0) {
    gStaleCommand = true;
    return;
  }
  if (gFault == Fault::Timeout) return;
  if (gFault == Fault::Fatal) { gRegs[0x20 / 4] = 0x20000U; return; }
  gRegs[0x58 / 4] = 0;
  uint8_t *devUtrd = gDevice.data () + ufsSlotUtrdOffset (slot);
  uint8_t *devUcd = gDevice.data () + ufsSlotUcdOffset (slot);
  devUtrd[8] = 0;  // OCS = 0 (success)
  uint8_t *rsp = devUcd + kRspOffset;
  std::memset (rsp, 0, 64);
  const uint8_t type = devUcd[0];
  rsp[2] = devUcd[2];
  rsp[3] = devUcd[3];
  if (type == 0x00) {
    rsp[0] = 0x20;
  } else if (type == 0x01) {
    rsp[0] = 0x21;
    const uint8_t op = devUcd[16];
    if (gForceBusyOnce && gBusyInjected == 0) {
      ++gBusyInjected;
      rsp[7] = 0x08;  // SCSI BUSY -> triggers retry
    } else if (gFault == Fault::CheckCondition) {
      rsp[7] = 0x02;
    } else if (op == 0x28) {
      const uint32_t expected = (uint32_t (devUcd[12]) << 24) | (uint32_t (devUcd[13]) << 16) |
                                (uint32_t (devUcd[14]) << 8) | devUcd[15];
      const uint32_t prdtEntries = (uint32_t (devUtrd[28]) | (uint32_t (devUtrd[29]) << 8));
      const uint32_t *prdt = reinterpret_cast<const uint32_t *> (devUcd + kPrdtOffset);
      uint64_t total = 0;
      for (unsigned i = 0; i < prdtEntries; ++i) {
        const uint64_t addr = uint64_t (prdt[4 * i]) | (uint64_t (prdt[4 * i + 1]) << 32);
        const uint32_t len = prdt[4 * i + 3] + 1U;
        total += len;
        if (addr >= gHost.phys && addr + len <= gHost.phys + gDevice.size ()) {
          std::memset (gDevice.data () + (addr - gHost.phys), 0x7b, len);
        }
      }
      assert (total == expected);
    }
  }
  if (gSnoops) std::memcpy (gMem.data (), gDevice.data (), gMem.size ());
}

static void hostWrite (unsigned offset, uint32_t value)
{
  if (!gMockClocksUp || (gMockClockBlocked && !gMockResumeOwner)) ++gUnclockedMmioCount;
  if (offset == 0x20) {
    gRegs[0x20 / 4] &= ~value;
  } else if (offset == 0x5c) {
    gRegs[0x58 / 4] &= value;
  } else if (offset == 0x60 && ((gFault == Fault::Stop && !value) || (gFault == Fault::Start && value))) {
    // stuck run/stop
  } else if (offset == 0x54 && gFault == Fault::HighBase) {
    // failed UTRLBAU readback
  } else {
    gRegs.at (offset / 4) = value;
  }
  if (offset == 0x58 && value) handleDoorbell (value);
}

static unsigned storeMode () { return 2; }
#include "RootQueue.h"
#include "RootCommands.h"

static void resetModel (Fault f)
{
  gFault = f;
  gSnoops = gStaleCommand = false;
  gUtrdCleaned = gUcdCleaned = gDataCleaned = gDataInvalidated = false;
  gUtrdCleanCount = gUcdCleanCount = gUtrdInvalCount = gUcdInvalCount = gDataCleanCount = gDataInvalCount = 0;
  gPhysCleanCalls = gPhysCivacCalls = gPhysInvalCalls = gDoorbellCount = 0;
  gForceBusyOnce = false;
  gBusyInjected = 0;
  gMockClocksUp = true;
  gMockClockBlocked = false;
  gMockResumeOwner = false;
  gUnclockedMmioCount = 0;
  gNow = 0;
  gMem.fill (0);
  gDevice.fill (0);
  gRegs.fill (0);
  gRegs[0x34 / 4] = 1;
  gRegs[0x30 / 4] = 0x0f;
  gRegs[0x60 / 4] = 1;
  gCoherentDma = false;
  gUfsProbing = false;
  gZeroCopy = true;
  gPolledOutstanding = 0;
  gHost.virt = gMem.data ();
  gHost.lock = &gLockStorage;
  gHost.ready = true;
  gHost.poisoned = false;
  hostSlotGeometryRegionA (kRegionSlots);
  hostSlotsInit (kRegionSlots, gHost.lock);
  gAllowedData = { 1, 100000 };
  gStoreRegionFirst = 1;
  gStoreRegionBlocks = 100000;
}

static void testSnoopProbeAndRestartQueue ()
{
  std::array<uint8_t, 4096> ref {};
  ref.fill (0x7b);
  uint8_t *page = gMem.data () + ufsSlotDataOffset (0);
  const uint64_t pagePhys = gHost.phys + ufsSlotDataOffset (0);

  // 1. Snooping controller: probe returns true, gCoherentDma stays true, gUfsProbing cleared.
  resetModel ();
  gCoherentDma = true;
  gSnoops = true;
  assert (hostProbeSnoop (page, pagePhys, ref.data (), [] { return false; }));
  assert (gCoherentDma && !gUfsProbing && !gHost.poisoned);
  assert (std::memcmp (page, ref.data (), 4096) == 0);
  assert (gUtrdCleanCount == 3 && gUcdCleanCount == 3 && gUtrdInvalCount == 3 && gUcdInvalCount == 3);
  assert (gDataCleanCount == 0 && gDataInvalCount == 0);  // data buffer skipped maintenance!

  // 2. Non-snooping cold boot: UTRD/UCD maintenance stayed active -> NO stale command, NO quarantine!
  resetModel ();
  gCoherentDma = true;
  gSnoops = false;
  assert (!hostProbeSnoop (page, pagePhys, ref.data (), [] { return false; }));
  assert (!gCoherentDma && !gUfsProbing && !gStaleCommand && !gHost.poisoned);
  assert (gUtrdCleanCount > 0 && gUcdCleanCount > 0);
  assert (hostNop () == kIOReturnSuccess);
  std::array<uint8_t, 4096> out {};
  assert (hostRead4k (0, 1, 1, out.data ()) == kIOReturnSuccess);

  // 3. Check Condition during probe: returns false without poisoning.
  resetModel (Fault::CheckCondition);
  gCoherentDma = true;
  gSnoops = true;
  assert (!hostProbeSnoop (page, pagePhys, ref.data (), [] { return false; }));
  assert (!gCoherentDma && !gUfsProbing && !gHost.poisoned);

  // 4. Timeout & Fatal quarantine host -> hostRestartQueue clears UTRLCLR + IS + verifies NOP.
  for (Fault f : { Fault::Timeout, Fault::Fatal }) {
    resetModel (f);
    gCoherentDma = true;
    assert (!hostProbeSnoop (page, pagePhys, ref.data (), [] { return false; }));
    assert (gHost.poisoned && !gHost.ready && hostNop () != kIOReturnSuccess);
    gFault = Fault::None;
    bool swapped = false;
    const char *restartWhy = nullptr;
    assert (hostRestartQueue (&restartWhy, [&] {
      swapped = true;
      assert (!gRegs[0x60 / 4] && !gRegs[0x58 / 4] && gHost.poisoned);
    }));
    assert (swapped && !gHost.poisoned && gHost.ready && gRegs[0x60 / 4] == 1 && !(gRegs[0x20 / 4] & 0x20000U));
    assert (gPolledOutstanding == 0 && hostRead4k (0, 1, 1, out.data ()) == kIOReturnSuccess);
  }

  // 5. Still broken or Stop/Start/HighBase failure keeps quarantine latched.
  for (Fault f : { Fault::Timeout, Fault::Stop, Fault::Start, Fault::HighBase }) {
    resetModel (Fault::Timeout);
    gCoherentDma = true;
    assert (!hostProbeSnoop (page, pagePhys, ref.data (), [] { return false; }));
    gFault = f;
    const char *why = nullptr;
    assert (!hostRestartQueue (&why, [] {}) && gHost.poisoned && !gHost.ready);
  }
}

static void testDirectPrdtStreamingAndRetry ()
{
  resetModel ();
  gSnoops = true;
  // Direct zero-copy iterative read > kXferMax (384 blocks = 1.5 MiB -> 2 commands of 256 + 128 blocks).
  alignas (4096) static uint8_t zcBuf[384 * 4096];
  gZeroCopyBaseVa = reinterpret_cast<uintptr_t> (zcBuf);
  gZeroCopyBasePa = gHost.phys;  // inside fake device buffer range only for small check; use unaligned fallback below
  // Actually point fake ZC addresses outside gMem so handleDoorbell only checks PRDT sum cleanly.
  gZeroCopyBasePa = 0x900000000ULL;
  assert (hostRead4k (0, 10, 384, zcBuf) == kIOReturnSuccess);
  assert (gDoorbellCount == 2);  // 1 MiB + 0.5 MiB directly via slot.ucd + kPrdtOffset!

  // Direct zero-copy iterative write > kXferMax (384 blocks).
  gDoorbellCount = 0;
  assert (hostWrite4k (0, 10, 384, zcBuf, true) == kIOReturnSuccess);
  assert (gDoorbellCount == 2);

  // Staged unaligned read > kDataMax (40 blocks = 160 KiB -> 32 + 8 blocks) without recursion or stack PRD.
  gDoorbellCount = 0;
  assert (hostRead4k (0, 20, 40, zcBuf + 128) == kIOReturnSuccess);
  assert (gDoorbellCount == 2);

  // Overflow-safe validation of pre-populated PRDT in slot.ucd + kPrdtOffset when dataSynced=true.
  const UfsSlot slot = ufsSlot (0);
  assert (hostClearUcd (slot));
  uint32_t *table = reinterpret_cast<uint32_t *> (slot.ucd + kPrdtOffset);
  table[0] = 0x1000U;
  table[1] = 0x9U;
  table[2] = 0;
  table[3] = 0xffffffffU;  // would wrap +1 to 0 without dbc >= kPrdMax check!
  uint64_t deadline = 0;
  uint32_t ocs = 0;
  assert (hostPrepareTransfer (slot, 2, 4096, 1000, &deadline, &ocs, nullptr, 1, nullptr, true) == kIOReturnBadArgument);

  // hostStoreAsyncResubmit preserves table[0..3] for physPages retries.
  resetModel ();
  gSnoops = true;
  UfsAsyncStoreReq req {};
  req.slot = ufsSlot (0);
  req.pooled = false;
  req.write = false;
  req.physPages = true;
  req.dataBytes = 4096;
  req.prds = 1;
  req.cdb[0] = 0x28;
  req.cdb[8] = 1;
  uint32_t *t = reinterpret_cast<uint32_t *> (req.slot.ucd + kPrdtOffset);
  t[0] = 0x00001000U;
  t[1] = 0x00000009U;
  t[2] = 0U;
  t[3] = 4095U;
  hostStoreAsyncResubmit (&req);
  assert (t[0] == 0x00001000U && t[1] == 0x00000009U && t[2] == 0U && t[3] == 4095U);
  assert (gPhysCivacCalls == 1);
}

static void testLiveSlotQuarantine ()
{
  resetModel ();
  hostSlotsInit (4, &gLockStorage);  // normal pool: slots 0, 1, 2; panic slot: 3
  assert (gSlotPool.freeCount () == 3);
  assert (gQuarantinedMask == 0);

  bool pooled0 = false, pooled1 = false;
  const UfsSlot s0 = hostSlotTake (&pooled0);
  const UfsSlot s1 = hostSlotTake (&pooled1);
  assert (pooled0 && pooled1 && s0.index == 0 && s1.index == 1);
  assert (gSlotPool.freeCount () == 1);

  // Returning a live=true slot quarantines it instead of returning it to gSlotPool.
  hostSlotGive (s0, pooled0, true);
  assert (gQuarantinedMask == (1U << 0));
  assert (gSlotPool.freeCount () == 1);

  // Returning a normal slot frees it immediately.
  hostSlotGive (s1, pooled1, false);
  assert (gQuarantinedMask == (1U << 0));
  assert (gSlotPool.freeCount () == 2);

  // hostStoreAsyncFinish with live=true also quarantines the slot (s1 was freed so ctz picks slot 1).
  bool pooled2 = false;
  const UfsSlot s2 = hostSlotTake (&pooled2);
  assert (pooled2 && s2.index == 1);
  UfsAsyncStoreReq req {};
  req.slot = s2;
  req.pooled = pooled2;
  req.write = true;
  hostStoreAsyncFinish (&req, kIOReturnTimeout, true);
  assert (gQuarantinedMask == ((1U << 0) | (1U << 1)));
  assert (gSlotPool.freeCount () == 1);

  // Only a confirmed controller reset/halt releases quarantined slots back to gSlotPool.
  const unsigned released = hostSlotsReleaseQuarantined ();
  assert (released == 2);
  assert (gQuarantinedMask == 0);
  assert (gSlotPool.freeCount () == 3);
  assert (gSlotPool.isIdle ());
}

static void testPostSlotTakePolledFallbackAndFailClosedAsync ()
{
  resetModel ();
  gSnoops = true;
  hostSlotsInit (4, &gLockStorage);
  gAllowedData = { 0, 1024 };

  // 1. Fail-closed async submission helpers when !hostInterruptMode(): zero calls to hostAsyncSubmit*.
  gMockIrqMode = false;
  gAsyncSubmitCalls = 0;
  gAsyncSubmitDirectCalls = 0;
  uint64_t deadline = 0;
  uint32_t ocs = 15;
  assert (hostIssueAsync (ufsSlot (0), 2, 4096, 1000, &deadline, &ocs,
                          [] (void *, int, uint32_t, bool) {}, nullptr) == kIOReturnNotReady);
  assert (hostIssueAsyncDirect (ufsSlot (0), 2, 4096, 1000, &deadline, &ocs) == kIOReturnNotReady);
  assert (gAsyncSubmitCalls == 0 && gAsyncSubmitDirectCalls == 0);

  // 2. Thread enters hostStoreSubmitAsync() while hostInterruptMode() == true, parks inside
  //    hostSlotTake() because gHostHeld == true (s2idle suspend), and wakes AFTER
  //    hostPowerFallbackToPolled() cleared gIrqMode and released gHostHeld.
  //    Must release its slot, fall back to polled read/write + cb, and NEVER ring gAsyncEngine!
  gMockIrqMode = true;
  gHostHeld = true;
  gAsyncSubmitCalls = 0;
  gDoorbellCount = 0;
  gOnSlotSleepHook = [] () {
    // Simulates s2idle resume falling back to polled mode and releasing gHostHeld.
    gMockIrqMode = false;
    gHostHeld = false;
  };
  struct CbRec { unsigned calls = 0; int ok = 0; bool live = true; } cbRec;
  alignas (4096) uint8_t buf[4096] = {};
  const IOReturn rc = hostStoreSubmitAsync (
    false, false, 16, 1, buf,
    [] (void *ctx, int ok, bool live) {
      auto *r = static_cast<CbRec *> (ctx);
      ++r->calls;
      r->ok = ok;
      r->live = live;
    },
    &cbRec);
  gOnSlotSleepHook = nullptr;
  assert (rc == kIOReturnSuccess);
  assert (gAsyncSubmitCalls == 0);  // NEVER submitted to gAsyncEngine after IRQ fallback!
  assert (gDoorbellCount == 1);     // Completed via polled hostRead4k!
  assert (cbRec.calls == 1 && cbRec.ok == 1 && !cbRec.live);
  assert (gSlotPool.isIdle ());     // Pooled slot cleanly returned before polled fallback!
}

static void testBatchPolledFallbackWhenIrqModeDrops ()
{
  resetModel ();
  gSnoops = true;
  hostSlotsInit (8, &gLockStorage);
  gAllowedData = { 0, 16384 };

  // Simulate IRQ mode dropping cleanly between hostSlotTryTakeBatch() and hostAsyncSubmitBatch().
  // hostReadSegmentsBatch / hostTransferBatch4k must release batch slots and fall back to polled
  // serial I/O; hostStoreSubmitPagesBatchAsync must return -1 (fallback) instead of 0 (error).
  gMockIrqMode = true;
  gDoorbellCount = 0;
  // In root_commands.cpp, hostAsyncSubmitBatch always returns false unless overridden; dropping
  // gMockIrqMode inside a custom segment callback exercises the exact transition window.
  struct DropIrqSegments {
    uint64_t operator() (uint64_t at, uint64_t *len)
    {
      if (at >= 1024ULL * 1024ULL) gMockIrqMode = false;
      *len = 4096ULL;
      return 0x100000000ULL + at;
    }
  } segs;

  uint64_t doneBytes = 0;
  bool held = false;
  // 2 MiB (512 blocks = 2 x 1 MiB batch chunks).
  const IOReturn r1 = hostReadSegmentsBatch (0, 0, 512, segs, 0, 0x200000000ULL, &doneBytes, &held);
  assert (r1 == kIOReturnSuccess);
  assert (doneBytes == 512ULL * 4096ULL);
  assert (!held);
  assert (gDoorbellCount == 2);
  assert (gSlotPool.isIdle ());

  // hostStoreSubmitPagesBatchAsync: IRQ drops before hostAsyncSubmitBatch -> returns -1 (fallback) & frees slots.
  gMockIrqMode = true;
  const int r2 = hostStoreSubmitPagesBatchAsync (
    false, false, 0, 512, segs, 0,
    [] (void *, int, bool) {}, nullptr);
  assert (r2 == -1);
  assert (gSlotPool.isIdle ());
}

// Verify live DMA ownership propagation (erhai a00ceed1) from polling fallback to prevent post-timeout UAF.
static void testPollFallbackPropagatesLiveDma ()
{
  alignas (4096) static uint8_t alignedBuf[4096];
  std::memset (alignedBuf, 0, sizeof (alignedBuf));
  gZeroCopyBaseVa = reinterpret_cast<uintptr_t> (alignedBuf);
  gZeroCopyBasePa = 0x900000000ULL;
  gZeroCopy = true;
  gMockIrqMode = false;

  struct Outcome {
    bool called = false;
    int ok = -1;
    bool live = false;
  };
  auto cb = [] (void *ctx, int ok, bool live) {
    auto *o = static_cast<Outcome *> (ctx);
    o->called = true;
    o->ok = ok;
    o->live = live;
  };

  // 1) Aligned zero-copy READ timeout in polling fallback -> live=true.
  resetModel (Fault::Timeout);
  gMockIrqMode = false;
  Outcome rOut;
  assert (hostStoreSubmitAsync (false, false, 16, 1, alignedBuf, cb, &rOut) == kIOReturnSuccess);
  assert (rOut.called && rOut.ok == 0 && rOut.live);

  // 2) Aligned zero-copy WRITE timeout in polling fallback -> live=true.
  resetModel (Fault::Timeout);
  gMockIrqMode = false;
  Outcome wOut;
  assert (hostStoreSubmitAsync (true, true, 16, 1, alignedBuf, cb, &wOut) == kIOReturnSuccess);
  assert (wOut.called && wOut.ok == 0 && wOut.live);

  // 3) Unaligned (bounce-buffered via slot.data) READ timeout -> live=false (slot quarantined instead).
  alignas (4096) static uint8_t unalignedBacking[8192];
  resetModel (Fault::Timeout);
  gMockIrqMode = false;
  Outcome bOut;
  assert (hostStoreSubmitAsync (false, false, 16, 1, unalignedBacking + 128, cb, &bOut) == kIOReturnSuccess);
  assert (bOut.called && bOut.ok == 0 && !bOut.live);

  // 4) Clean READ in polling fallback -> ok=1, live=false; direct liveOut reset on success.
  resetModel (Fault::None);
  gMockIrqMode = false;
  bool liveFlag = true;
  assert (hostRead4k (0, 16, 1, alignedBuf, &liveFlag) == kIOReturnSuccess && !liveFlag);
  liveFlag = true;
  assert (hostWrite4k (0, 16, 1, alignedBuf, true, &liveFlag) == kIOReturnSuccess && !liveFlag);
  Outcome okOut;
  assert (hostStoreSubmitAsync (false, false, 16, 1, alignedBuf, cb, &okOut) == kIOReturnSuccess);
  assert (okOut.called && okOut.ok == 1 && !okOut.live);

  gZeroCopyBaseVa = 0;
}

static void testSinglePrdWalkAndSingleBusCheck ()
{
  alignas (4096) static uint8_t buf[16 * 4096];
  // 1) hostRead4k: exactly 1 hostDmaAddress() per page and 1 read32(0x58)/read32(0x20) before doorbell.
  resetModel (Fault::None);
  gSnoops = true;
  gMockIrqMode = false;
  gZeroCopyBaseVa = reinterpret_cast<uintptr_t> (buf);
  gZeroCopyBasePa = 0x900000000ULL;
  gDmaAddrCalls = gRead58Calls = gRead20Calls = gRead58AtDoorbell = gRead20AtDoorbell = gDoorbellCount = 0;
  assert (hostRead4k (0, 10, 16, buf) == kIOReturnSuccess);
  assert (gDoorbellCount == 1);
  assert (gDmaAddrCalls == 16);
  assert (gRead58AtDoorbell == 1 && gRead20AtDoorbell == 1);

  // 2) hostWrite4k: same single PRD walk + single pre-doorbell MMIO check.
  resetModel (Fault::None);
  gSnoops = true;
  gMockIrqMode = false;
  gDmaAddrCalls = gRead58Calls = gRead20Calls = gRead58AtDoorbell = gRead20AtDoorbell = gDoorbellCount = 0;
  assert (hostWrite4k (0, 10, 16, buf, true) == kIOReturnSuccess);
  assert (gDoorbellCount == 1);
  assert (gDmaAddrCalls == 16);
  assert (gRead58AtDoorbell == 1 && gRead20AtDoorbell == 1);

  // 3) hostReadSegments: segment callback invoked once per segment (not twice).
  resetModel (Fault::None);
  gSnoops = true;
  gMockIrqMode = false;
  unsigned segCalls = 0;
  auto segs = [&] (uint64_t off, uint64_t *len) -> uint64_t {
    ++segCalls;
    *len = 4 * 4096ULL;
    return 0x900000000ULL + off;
  };
  gRead58Calls = gRead20Calls = gRead58AtDoorbell = gRead20AtDoorbell = gDoorbellCount = 0;
  assert (hostReadSegments (0, 10, 16, segs, 0, gDmaLimit) == kIOReturnSuccess);
  assert (gDoorbellCount == 1 && segCalls == 4);
  assert (gRead58AtDoorbell == 1 && gRead20AtDoorbell == 1);

  // 4) hostReadSegments failure releases slot cleanly without calling hostDmaInvalPhysTable(0).
  resetModel (Fault::None);
  gPhysInvalCalls = 0;
  auto badSegs = [] (uint64_t, uint64_t *len) -> uint64_t {
    *len = 0;
    return 0;
  };
  assert (hostReadSegments (0, 10, 1, badSegs, 0, gDmaLimit) == kIOReturnIOError);
  assert (gPhysInvalCalls == 0);
  gZeroCopyBaseVa = 0;
}

static void testUnclockedMmioGuards ()
{
  // 1) Clocks down (!hostPowerClocksUp): hostClearUcd, hostPrepareTransfer, hostIssue, hostNop,
  //    hostRestartQueue, and HardwareTransferPort must perform ZERO HC MMIO and leave gHost unpoisoned.
  resetModel (Fault::None);
  gMockClocksUp = false;
  gMockClockBlocked = false;
  gMockResumeOwner = false;
  gRead58Calls = gRead20Calls = gDoorbellCount = gUnclockedMmioCount = 0;
  const UfsSlot slot = ufsSlot (0);
  uint64_t deadline = 0;
  uint32_t ocs = 0;

  assert (!hostClearUcd (slot));
  assert (hostPrepareTransfer (slot, 0, 0, 200000, &deadline, &ocs) == kIOReturnNotReady);
  assert (ocs == 15);
  assert (hostIssue (slot, 0, 0, 200000, &deadline, &ocs) == kIOReturnNotReady);
  assert (hostNop () == kIOReturnNotReady);
  assert (!gHost.poisoned && gHost.ready);

  HardwareTransferPort port = { slot, gNow + 1000, gNow };
  UfsTransferPoll pollState {};
  assert (port.doorbell () == 1U);
  assert ((port.interrupt () & hostFatalStatusMask ()) != 0U);
  assert (pollUfsTransfer (port, pollState, hostFatalStatusMask ()) == UfsTransferEnd::Fatal);

  const char *why = "";
  assert (!hostRestartQueue (&why, [] () {}));
  assert (std::strcmp (why, "controller clocks off") == 0);
  assert (gRead58Calls == 0 && gRead20Calls == 0 && gDoorbellCount == 0 && gUnclockedMmioCount == 0);

  // 2) Clocks up, but gPanicClockBlocked armed (non-resume caller): blocked with ZERO HC MMIO.
  resetModel (Fault::None);
  gMockClocksUp = true;
  gMockClockBlocked = true;
  gMockResumeOwner = false;
  gRead58Calls = gRead20Calls = gDoorbellCount = gUnclockedMmioCount = 0;
  assert (!hostClearUcd (slot));
  assert (hostPrepareTransfer (slot, 0, 0, 200000, &deadline, &ocs) == kIOReturnNotReady);
  assert (hostNop () == kIOReturnNotReady);
  assert (!gHost.poisoned && gHost.ready);
  assert (gRead58Calls == 0 && gRead20Calls == 0 && gDoorbellCount == 0 && gUnclockedMmioCount == 0);

  // 3) Active resume owner while gPanicClockBlocked is armed: allowed ONLY when clocks are up!
  gMockResumeOwner = true;
  assert (hostNop () == kIOReturnSuccess);
  assert (gDoorbellCount == 1 && gUnclockedMmioCount == 0);

  // Even the active resume owner is blocked if clocks drop!
  gMockClocksUp = false;
  gRead58Calls = gRead20Calls = gUnclockedMmioCount = 0;
  assert (!hostClearUcd (slot));
  assert (hostPrepareTransfer (slot, 0, 0, 200000, &deadline, &ocs) == kIOReturnNotReady);
  assert (hostNop () == kIOReturnNotReady);
  assert (gRead58Calls == 0 && gRead20Calls == 0 && gUnclockedMmioCount == 0);
}

}  // namespace

int main ()
{
  testSnoopProbeAndRestartQueue ();
  testDirectPrdtStreamingAndRetry ();
  testLiveSlotQuarantine ();
  testPostSlotTakePolledFallbackAndFailClosedAsync ();
  testBatchPolledFallbackWhenIrqModeDrops ();
  testPollFallbackPropagatesLiveDma ();
  testSinglePrdWalkAndSingleBusCheck ();
  testUnclockedMmioGuards ();
  std::puts ("root-commands: all host tests passed");
  return 0;
}
