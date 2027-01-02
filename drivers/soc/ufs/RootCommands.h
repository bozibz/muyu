// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro @ 2438556c77c90c22c7b76e57eb8b40c44b35f1af, package/NativeUfs/RootCommands.h
// Non-snooping coherence probe hardening ported from UniXNU/ShengUfs PR #18 (e4bff38, huanmeng).
// Direct PRDT streaming into slot.ucd + kPrdtOffset ported from UniXNU/ShengUfs PR #22 (4d086a9, rpone).
// leozhang, 2026-11-18: video: dispose output surface references without stopping the task client
// Shared production command path. Included inside the root transport namespace.
// The host harness replaces only MMIO, DMA synchronization, clock and lock primitives.
// UniXNU-piano: timing of the command path for native-ufs-perf=1 (the port's hostPerfNow/hostPerfSpan/hostPerfDepth; hostPerfNow is 0
// and the others return at once while it is off, so nothing here changes what a command does). Kinds of span:
enum : unsigned {
  kUfsPerfTake,        // waiting for a command slot
  kUfsPerfClean,       // the data buffer's clean and invalidate before the doorbell
  kUfsPerfDevice,      // doorbell to the completion seen (the device's time plus the poll's granularity)
  kUfsPerfInval,       // the data buffer's invalidate after the completion
  kUfsPerfSlotCopy,    // memcpy out of the slot's data area (a read that did not qualify for zero copy)
  kUfsPerfCommand,     // one hostRead4k command through the slot's data area, retries included
  kUfsPerfCommandZc,   // one hostRead4k command straight into the caller's buffer (zero copy)
  kUfsPerfCommandDirect,   // one hostReadPrd command into a window client's physical pages (native-ufs-direct)
  kUfsPerfCommandKinds
};
// One command slot (RootTransportLayout.h): its request list entry, command descriptor and data area.
struct UfsSlot {
  unsigned index;
  uint32_t entry, bit;     // request list entry and its doorbell bit
  uint8_t *utrd, *ucd, *data;
  uint64_t ucdPhys, dataPhys;
};
// The geometry of every slot, set once at bring-up (hostSlotGeometry), and the request list's form: in a cached region (each entry
// cleaned and invalidated by its own line) or on its own write-combined page (no cache maintenance).
static UfsSlot gSlotGeom[kSlots];
static bool gListUncached = false;
// Set while the coherence snoop proof runs (hostProbeSnoop): only the data buffer skips cache
// maintenance. The request list entry (UTRD), command descriptor (UCD), and response keep theirs
// so the probe's own commands work on a controller that turns out not to snoop.
static bool gUfsProbing = false;
static int8_t gEntrySlot[32] = { -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                                 -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 };
// Doorbell bits of polled commands rung and not yet seen complete (bring-up/panic only).
static volatile uint32_t gPolledOutstanding = 0;

static void hostSlotGeometry (unsigned index, uint8_t *utrd, uint32_t entry, uint8_t *ucd, uint64_t ucdPhys, uint8_t *data,
                              uint64_t dataPhys)
{
  UfsSlot &slot = gSlotGeom[index];
  slot.index = index; slot.entry = entry; slot.bit = 1U << entry;
  slot.utrd = utrd; slot.ucd = ucd; slot.data = data; slot.ucdPhys = ucdPhys; slot.dataPhys = dataPhys;
  gEntrySlot[entry] = static_cast<int8_t> (index);
}

// Slots 0..count-1 of region A with the request list at its offset 0 (entry 2s).
static void hostSlotGeometryRegionA (unsigned count)
{
  for (unsigned e = 0; e < 32; ++e) gEntrySlot[e] = -1;
  gListUncached = false;
  for (unsigned s = 0; s < count && s < kRegionSlots; ++s)
    hostSlotGeometry (s, gHost.virt + ufsSlotUtrdOffset (s), ufsSlotEntry (s), gHost.virt + ufsSlotUcdOffset (s),
                      gHost.phys + ufsSlotUcdOffset (s), gHost.virt + ufsSlotDataOffset (s), gHost.phys + ufsSlotDataOffset (s));
}

static UfsSlot ufsSlot (unsigned index) { return gSlotGeom[index]; }

// Guard HC MMIO against unclocked/clock-blocked accesses (s8e fb543ba).
// Normal callers require hostPowerCanTouchMmio(); the active resume or recovery owner thread
// may run polled bring-up/link-exit commands only while clocks are confirmed up.
static inline bool hostCommandCanTouchMmio (void)
{
  if (hostPowerCanTouchMmio ()) return true;
  return (hostRecoverOwner () || hostPowerResumeOwner ()) && hostPowerClocksUp ();
}

// Polled completion port used only during early bring-up (before IRQ attach) and panic.
struct HardwareTransferPort {
  const UfsSlot &slot;
  uint64_t deadline;
  uint64_t started;
  uint32_t doorbell () { return hostCommandCanTouchMmio () ? ((read32 (gHost.hc, 0x58) & slot.bit) ? 1U : 0U) : 1U; }
  uint32_t interrupt () { return hostCommandCanTouchMmio () ? read32 (gHost.hc, 0x20) : hostFatalStatusMask (); }
  uint32_t completedOcs () {
    if (gCoherentDma && !gUfsProbing) {
      ufsDmaRmb ();
    } else if (!gListUncached || gUfsProbing) {
      cacheInvalidate (reinterpret_cast<const uint8_t *> (reinterpret_cast<uintptr_t> (slot.utrd) & ~uintptr_t (63)), 64);
    }
#if defined(__aarch64__)
    else __asm__ volatile ("dmb oshld" ::: "memory");
#endif
    return *reinterpret_cast<volatile uint32_t *> (slot.utrd + 8) & 0xff;
  }
  bool expired () { return mach_absolute_time () >= deadline; }
  void delay () { hostWaitPolled (slot.index, started); }
};

static void putBe32 (uint8_t *at, uint32_t value)
{
  at[0] = static_cast<uint8_t> (value >> 24);
  at[1] = static_cast<uint8_t> (value >> 16);
  at[2] = static_cast<uint8_t> (value >> 8);
  at[3] = static_cast<uint8_t> (value);
}

static uint32_t loadBe32 (const uint8_t *at)
{
  return (uint32_t (at[0]) << 24) | (uint32_t (at[1]) << 16) | (uint32_t (at[2]) << 8) | at[3];
}

// Issue the UPIU already placed in the slot's command descriptor through its request list entry. `direction` is
// the UTRD data direction (0 none, 1 from host, 2 to host). Direction 1 is reachable only through hostWrite4k, which
// confines it to the persistent store window. Returns the overall command status
// (0 = completed) in *ocs. Timeout/fatal status quarantines the allocation. Commands of different slots run concurrently:
// each touches only its own entry, descriptor and data area, and rings only its own doorbell bit (writing 0 bits has no effect).
// hostSubmit's halves: hostIssue rings the doorbell (*deadline: when the command times out); hostAwait polls for its completion.
// One caller may have commands of several slots outstanding between them.
// Zero copy (Linux ufshcd and Apple's storage drivers DMA straight into the request's pages): a physical region description table
// built from the caller's buffer (hostBuildPrds) instead of the slot's data area. Up to kMaxPrds entries of up to 256 KiB each, at most
// kXferMax per command; the caller's buffer gets the cache maintenance the data area otherwise gets.
struct UfsPrd { uint64_t addr; uint32_t bytes; };
static constexpr unsigned kMaxPrds = (kUcdStride - kPrdtOffset) / 16;
static constexpr uint32_t kXferMax = 1U << 20, kPrdMax = 256U << 10;
static bool gZeroCopy = true;

// Published only after the complete LUN 0 GPT and root manifest have been validated.
static PartitionRange gAllowedData;
static uint64_t gStoreRegionFirst, gStoreRegionBlocks;
static PartitionRange gAllowedLog;
static PartitionRange gAllowedEsp;
static bool gEspWriteEnabled = false;
static unsigned storeMode ();
#if NATIVE_UFS_DATA_WRITES
static uint64_t gLogRegionFirst, gLogRegionBlocks;
static bool hostWriteRangeAllowed (uint64_t lba, uint32_t blocks)
{
  const UfsWritePolicy policy = {
    storeMode (),
    gAllowedData, gStoreRegionFirst, gStoreRegionBlocks,
    gAllowedLog, gLogRegionFirst, gLogRegionBlocks,
    gAllowedEsp, gEspWriteEnabled,
  };
  return ufsWriteRangeAllowed (policy, lba, blocks);
}
#endif
// The first window block UNMAP may touch (the store's page area; native_ufs_store_unmap_open), 0 while unmap is off.
static uint64_t gStoreUnmapFloor;
static uint32_t gStoreUnmapMax;
static uint32_t gStoreUnmapMaxDescs;

static unsigned hostBuildPrdsToTable (const void *buffer, uint64_t bytes, uint32_t *table);

static IOReturn hostPrepareTransfer (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, uint32_t timeoutUs, uint64_t *deadline,
                                     uint32_t *ocs, const UfsPrd *prd = nullptr, unsigned prds = 0, const void *buffer = nullptr,
                                     bool dataSynced = false, bool skipBusCheck = false, bool prdtReady = false)
{
  *ocs = 15;
  if (!hostCommandCanTouchMmio ()) return recordTransport (kIOReturnNotReady, *ocs, slot.index);
  // Check the final UPIU before filling the transfer descriptor or ringing the doorbell. WRITE(10) and UNMAP are the only commands
  // that change the medium, and both only inside the open store window.
  if (direction == 1 || (slot.ucd[0] == 1 && (slot.ucd[16] == 0x2a || slot.ucd[16] == 0x42))) {
#if NATIVE_UFS_DATA_WRITES
    const uint8_t *cdb = slot.ucd + 16;
    if (slot.ucd[0] != 1 || slot.ucd[1] != 0x20 || slot.ucd[2] != 0 || direction != 1)
      return kIOReturnNotWritable;
    if (cdb[0] == 0x42) {
      // UNMAP (RootUnmap.h): its blocks are named in the parameter list, which is sent from the slot's data area (never a caller's
      // pages: what is checked here is what the controller sends), and EVERY descriptor must lie in the window's page area.
      const unsigned maxDescs = gStoreUnmapMaxDescs ? gStoreUnmapMaxDescs : 1U;
      unsigned descCount = 0;
      uint64_t totalBlocks = 0;
      if (storeMode () != 2 || prds || !gStoreUnmapFloor ||
          !ufsUnmapAllowedMulti (cdb, slot.data, dataBytes, gStoreRegionFirst + gStoreUnmapFloor,
                                 gStoreRegionFirst + gStoreRegionBlocks, maxDescs, &descCount, &totalBlocks) ||
          (gStoreUnmapMax && totalBlocks > gStoreUnmapMax)) return kIOReturnNotWritable;
      for (unsigned k = 0; k < descCount; ++k) {
        uint64_t dLba = 0;
        uint32_t dBlocks = 0;
        ufsUnmapReadDesc (slot.data, k, &dLba, &dBlocks);
        if (!gAllowedData.contains (dLba, dBlocks)) return kIOReturnNotWritable;
      }
    } else {
      const uint64_t lba = (uint32_t (cdb[2]) << 24) | (uint32_t (cdb[3]) << 16) |
                           (uint32_t (cdb[4]) << 8) | cdb[5];
      const uint32_t blocks = (uint32_t (cdb[7]) << 8) | cdb[8];
      if (cdb[0] != 0x2a || dataBytes != blocks * 4096U || !hostWriteRangeAllowed (lba, blocks))
        return kIOReturnNotWritable;
      if (ufsWriteRequiresFua (gAllowedLog, lba, blocks) && !(cdb[1] & 0x08))
        return kIOReturnNotWritable;
    }
#else
    return kIOReturnNotWritable;
#endif
  }
  if (prds > kMaxPrds || (prds && !buffer && !dataSynced) || (dataSynced && (!prds || buffer || (direction != 1 && direction != 2))))
    return kIOReturnBadArgument;
  if (!timeoutUs || dataBytes > (prds ? kXferMax : kDataMax) || (dataBytes & 3) ||
      (dataBytes ? (direction != 1 && direction != 2) : direction != 0)) return kIOReturnBadArgument;
  if (!hostRecoverOwner () && (gHost.poisoned || hostAsyncPoisoned ())) return kIOReturnNotReady;
  if (!hostRecoverOwner () && hostAsyncRecovering ()) return kIOReturnNotReady;
  if (!skipBusCheck) {
    if (read32 (gHost.hc, 0x58) & slot.bit) {
      if (hostRecoverEnabled () && !hostRecoverOwner ()) {
        if (hostRecoverFault ("slot doorbell already set before prepare") || hostAsyncRecovering ()) return kIOReturnNotReady;
      }
      gHost.poisoned = true;
      gHost.ready = false;
      return recordTransport (kIOReturnBusy, *ocs, slot.index);
    }
    if (read32 (gHost.hc, 0x20) & hostFatalStatusMask ()) {
      if (hostRecoverEnabled () && !hostRecoverOwner ()) {
        if (hostRecoverFault ("fatal status before prepare") || hostAsyncRecovering ()) return kIOReturnNotReady;
      }
      gHost.poisoned = true;
      gHost.ready = false;
      return recordTransport (kIOReturnIOError, *ocs, slot.index);
    }
  }
  ufsDiagInc (gRootDiagnostic.command);
  const uint32_t upiuType = slot.ucd[0];
  UfsSlotDiagnostic &sd = gSlotDiag[slot.index];
  sd.type = upiuType;
  sd.lun = slot.ucd[2];
  sd.opcode = slot.ucd[upiuType == 1 ? 16 : 12];
  sd.scsi = 0xffff;
  sd.response = 0;
  sd.protocol = 0;
  sd.residual = 0;
  sd.sense = 0;
  sd.ocs = 0x0f;
  uint8_t *utrd = slot.utrd;
  uint64_t ucdPhys = slot.ucdPhys;
  if (!utrd || !ucdPhys) return kIOReturnBadArgument;
  uint32_t *words = reinterpret_cast<uint32_t *> (utrd);
  for (unsigned index = 0; index < 8; index++) {
    words[index] = 0;
  }
  // I (bit 24): the completion sets IS.UTRCS and raises the interrupt (UFSHCI UTRD dword 0; Linux ufshcd UTP_REQ_DESC_INT_CMD).
  words[0] = 0x10000000U | (direction << 25) | (hostInterruptMode () ? 1U << 24 : 0U);
  words[2] = 0x0fU;
  words[4] = static_cast<uint32_t> (ucdPhys);
  words[5] = static_cast<uint32_t> (ucdPhys >> 32);
  words[6] = (512U >> 2) | ((kRspOffset >> 2) << 16);
  const unsigned entries = dataBytes ? (prds ? prds : 1U) : 0U;
  words[7] = entries | ((kPrdtOffset >> 2) << 16);
  if (dataBytes) {
    uint32_t *table = reinterpret_cast<uint32_t *> (slot.ucd + kPrdtOffset);
    if (prds && !prd && !dataSynced && !prdtReady) {
      if (hostBuildPrdsToTable (buffer, dataBytes, table) != prds) return kIOReturnBadArgument;
    } else if (prds && !prd && dataSynced) {
      uint64_t sum = 0;
      for (unsigned i = 0; i < entries; ++i) {
        const uint64_t address = uint64_t (table[4 * i]) | (uint64_t (table[4 * i + 1]) << 32);
        const uint32_t dbc = table[4 * i + 3];
        if (dbc >= kPrdMax || ((dbc + 1U) & 3U) || (address & 3U)) return kIOReturnBadArgument;
        sum += dbc + 1U;
      }
      if (sum != dataBytes) return kIOReturnBadArgument;
    } else if (prds && !prd && prdtReady) {
      // PRDT already streamed directly into slot.ucd + kPrdtOffset by hostBuildPrdsToTable().
    } else {
      uint64_t sum = 0;
      for (unsigned i = 0; i < entries; ++i) {
        const uint64_t address = prds ? prd[i].addr : slot.dataPhys;
        const uint32_t bytes = prds ? prd[i].bytes : dataBytes;
        if (!bytes || bytes > kPrdMax || (bytes & 3) || (address & 3)) return kIOReturnBadArgument;
        table[4 * i] = static_cast<uint32_t> (address);
        table[4 * i + 1] = static_cast<uint32_t> (address >> 32);
        table[4 * i + 2] = 0;
        table[4 * i + 3] = bytes - 1;
        sum += bytes;
      }
      if (sum != dataBytes) return kIOReturnBadArgument;
    }
  }
  if (!gCoherentDma || gUfsProbing) {
    if (!gListUncached || gUfsProbing) cacheCivac (slot.utrd, 32);
    cacheCivac (slot.ucd, kPrdtOffset + 16 * (entries ? entries : 1U));
  }
  if (gCoherentDma || gUfsProbing) {
    ufsDmaWmb ();
  } else if (dataBytes && !dataSynced) {
    const uint64_t cleanStart = hostPerfNow ();
    if (direction == 1) cacheClean (prds ? buffer : slot.data, dataBytes);
    else cacheCivac (prds ? buffer : slot.data, dataBytes);
    hostPerfSpan (kUfsPerfClean, cleanStart, dataBytes);
  }
  clock_interval_to_deadline (timeoutUs, kMicrosecondScale, deadline);
  return kIOReturnSuccess;
}

static IOReturn hostIssueAsyncDirect (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, uint32_t timeoutUs, uint64_t *deadline,
                                      uint32_t *ocs, const UfsPrd *prd = nullptr, unsigned prds = 0, const void *buffer = nullptr,
                                      bool dataSynced = false, bool skipBusCheck = false, bool prdtReady = false)
{
  if (!hostInterruptMode ()) return kIOReturnNotReady;
  IOReturn prep = hostPrepareTransfer (slot, direction, dataBytes, timeoutUs, deadline, ocs, prd, prds, buffer, dataSynced, skipBusCheck, prdtReady);
  if (prep != kIOReturnSuccess) return prep;
  if (!hostAsyncSubmitDirect (slot, *deadline)) return recordTransport (kIOReturnNotReady, *ocs, slot.index);
  hostPerfDepth (1);
  return kIOReturnSuccess;
}

static IOReturn hostIssueAsync (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, uint32_t timeoutUs, uint64_t *deadline,
                                uint32_t *ocs, UfsAsyncCallback cb, void *ctx, const UfsPrd *prd = nullptr, unsigned prds = 0,
                                const void *buffer = nullptr, bool dataSynced = false, bool skipBusCheck = false, bool prdtReady = false)
{
  if (!hostInterruptMode ()) return kIOReturnNotReady;
  IOReturn prep = hostPrepareTransfer (slot, direction, dataBytes, timeoutUs, deadline, ocs, prd, prds, buffer, dataSynced, skipBusCheck, prdtReady);
  if (prep != kIOReturnSuccess) return prep;
  if (!hostAsyncSubmit (slot, *deadline, cb, ctx)) return recordTransport (kIOReturnNotReady, *ocs, slot.index);
  hostPerfDepth (1);
  return kIOReturnSuccess;
}

static IOReturn hostIssue (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, uint32_t timeoutUs, uint64_t *deadline,
                           uint32_t *ocs, const UfsPrd *prd = nullptr, unsigned prds = 0, const void *buffer = nullptr,
                           bool dataSynced = false, bool skipBusCheck = false, bool prdtReady = false)
{
  IOReturn prep = hostPrepareTransfer (slot, direction, dataBytes, timeoutUs, deadline, ocs, prd, prds, buffer, dataSynced, skipBusCheck, prdtReady);
  if (prep != kIOReturnSuccess) return prep;
  if (!hostCommandCanTouchMmio ()) return recordTransport (kIOReturnNotReady, *ocs, slot.index);
  hostWrite (0x20, 1);  // Polled bring-up / panic path: acknowledge completion only; preserve error evidence.
  __atomic_or_fetch (&gPolledOutstanding, slot.bit, __ATOMIC_RELEASE);
  hostWrite (0x58, slot.bit);
  hostPerfDepth (1);
  return kIOReturnSuccess;
}

static IOReturn hostCompleteTransfer (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, int asyncStatus, uint32_t ocsVal, bool isLive,
                                      uint32_t *ocs, const void *buffer = nullptr, bool dataSynced = false, bool *live = nullptr)
{
  hostPerfDepth (-1);
  *ocs = ocsVal;
  UfsSlotDiagnostic &sd = gSlotDiag[slot.index];
  sd.ocs = ocsVal;
  if (isLive) {
    if (live) *live = true;
    if (!hostRecoverEnabled () || hostRecoverOwner ()) {
      gHost.poisoned = true;
      gHost.ready = false;
    }
    const IOReturn err = asyncStatus == kUfsAsyncTimeout ? kIOReturnTimeout : kIOReturnIOError;
    return recordTransport (err, *ocs, slot.index);
  }
  if (gCoherentDma && !gUfsProbing) {
    ufsDmaRmb ();
  } else {
    cacheInvalidate (slot.ucd, kPrdtOffset);
    if (gUfsProbing) {
      ufsDmaRmb ();
    } else if (direction == 2 && dataBytes && !dataSynced) {
      const uint64_t invalidateStart = hostPerfNow ();
      cacheInvalidate (buffer ? buffer : slot.data, dataBytes);
      hostPerfSpan (kUfsPerfInval, invalidateStart, dataBytes);
    }
  }
  sd.response = loadBe32 (slot.ucd + kRspOffset);
  return recordTransport ((asyncStatus == kUfsAsyncOk && *ocs == 0) ? kIOReturnSuccess : kIOReturnIOError, *ocs, slot.index);
}

// *live (when given): set when this command was rung and did not complete (a timeout or a transfer error): the controller may still
// own its data pages. The only such case; a refusal before the doorbell or a completed command with a bad response leaves it false.
static IOReturn hostAwait (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, uint64_t deadline, uint32_t *ocs,
                           const void *buffer = nullptr, bool dataSynced = false, bool *live = nullptr)
{
  HardwareTransferPort port = { slot, deadline, mach_absolute_time () };
  UfsTransferPoll state;
  const uint64_t deviceStart = hostPerfNow ();
  UfsTransferEnd end = pollUfsTransfer (port, state, hostFatalStatusMask ());
  hostPerfSpan (kUfsPerfDevice, deviceStart, dataBytes);
  if (end == UfsTransferEnd::Completed) __atomic_and_fetch (&gPolledOutstanding, ~slot.bit, __ATOMIC_RELEASE);
  UfsSlotDiagnostic &sd = gSlotDiag[slot.index];
  sd.polls = state.polls;
  sd.dbSeen = state.doorbellSeen;
  sd.isSeen = state.interruptSeen;
  const int asyncStatus = end == UfsTransferEnd::Completed ? kUfsAsyncOk
                        : end == UfsTransferEnd::Timeout ? kUfsAsyncTimeout : kUfsAsyncFatal;
  return hostCompleteTransfer (slot, direction, dataBytes, asyncStatus, state.ocs, end != UfsTransferEnd::Completed, ocs, buffer, dataSynced, live);
}

static IOReturn hostSubmit (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, uint32_t timeoutUs, uint32_t *ocs,
                            const UfsPrd *prd = nullptr, unsigned prds = 0, const void *buffer = nullptr, bool dataSynced = false,
                            bool *live = nullptr, bool skipBusCheck = false, bool prdtReady = false)
{
  uint64_t deadline = 0;
  if (hostInterruptMode ()) {
    hostCpuQosBegin ();
    const uint64_t deviceStart = hostPerfNow ();
    IOReturn result = hostIssueAsyncDirect (slot, direction, dataBytes, timeoutUs, &deadline, ocs, prd, prds, buffer, dataSynced, skipBusCheck, prdtReady);
    if (result != kIOReturnSuccess) {
      hostCpuQosEnd ();
      return result;
    }
    int waitStatus = kUfsAsyncIoError;
    uint32_t waitOcs = kUfsOcsInvalid;
    bool waitLive = false;
    hostAsyncWaitDirect (slot.index, &waitStatus, &waitOcs, &waitLive);
    hostCpuQosEnd ();
    hostPerfSpan (kUfsPerfDevice, deviceStart, dataBytes);
    return hostCompleteTransfer (slot, direction, dataBytes, waitStatus, waitOcs, waitLive, ocs, prds ? buffer : nullptr, dataSynced, live);
  }
  IOReturn result = hostIssue (slot, direction, dataBytes, timeoutUs, &deadline, ocs, prd, prds, buffer, dataSynced, skipBusCheck, prdtReady);
  return result != kIOReturnSuccess ? result : hostAwait (slot, direction, dataBytes, deadline, ocs, prds ? buffer : nullptr, dataSynced, live);
}

static bool hostClearUcd (const UfsSlot &slot)
{
  if (!hostCommandCanTouchMmio ()) return false;
  if (!hostRecoverOwner () && (gHost.poisoned || hostAsyncPoisoned ())) return false;
  if (!hostRecoverOwner () && hostAsyncRecovering ()) return false;
  // Check before touching the command/response area, not just before ringing.
  if (read32 (gHost.hc, 0x58) & slot.bit) {
    if (hostRecoverEnabled () && !hostRecoverOwner ()) {
      if (hostRecoverFault ("slot doorbell already set before clear")) {
        return !hostAsyncRecovering () && !gHost.poisoned && !hostAsyncPoisoned ();
      }
      if (hostAsyncRecovering ()) return false;
    }
    gHost.poisoned = true;
    gHost.ready = false;
    recordTransport (kIOReturnBusy, 15, slot.index);
    return false;
  }
  if (read32 (gHost.hc, 0x20) & hostFatalStatusMask ()) {
    if (hostRecoverEnabled () && !hostRecoverOwner ()) {
      if (hostRecoverFault ("fatal status before clear")) {
        return !hostAsyncRecovering () && !gHost.poisoned && !hostAsyncPoisoned ();
      }
      if (hostAsyncRecovering ()) return false;
    }
    gHost.poisoned = true;
    gHost.ready = false;
    recordTransport (kIOReturnIOError, 15, slot.index);
    return false;
  }
  uint32_t *words = reinterpret_cast<uint32_t *> (slot.ucd);
  for (unsigned index = 0; index < (kPrdtOffset + 16) / 4; index++) {
    words[index] = 0;
  }
  return true;
}

static void hostPrepareRequeue (unsigned index)
{
  const UfsSlot &slot = gSlotGeom[index];
  reinterpret_cast<volatile uint32_t *> (slot.utrd)[2] = 0x0fU;
  memset (slot.ucd + kRspOffset, 0, kPrdtOffset - kRspOffset);
  if (gCoherentDma && !gUfsProbing) {
    ufsDmaWmb ();
  } else {
    if (!gListUncached || gUfsProbing) cacheCivac (slot.utrd, 32);
    cacheCivac (slot.ucd + kRspOffset, kPrdtOffset - kRspOffset);
  }
}

static IOReturn hostProtocolError (uint32_t reason, unsigned slotIndex = kSlots)
{
  uint32_t ocs = 0x0f;
  if (slotIndex < kSlots) {
    gSlotDiag[slotIndex].protocol = reason;
    ocs = gSlotDiag[slotIndex].ocs;
  } else {
    ufsDiagStore (gRootDiagnostic.protocol, reason);
    ocs = ufsDiagLoad (gRootDiagnostic.ocs);
  }
  gHost.ready = false;
  gHost.poisoned = true;
  return recordTransport (kIOReturnIOError, ocs, slotIndex);
}

// Validate a completed response before interpreting zero-filled status bytes.
// Protocol codes: 1 type, 2 task tag, 3 LUN, 4 length/EHS, 5 query echo,
// 6 short/overrun transfer, 7 nonzero NOP result.
static IOReturn hostResponseHeader (const UfsSlot &slot, uint8_t type, uint8_t lun, uint8_t tag)
{
  const uint8_t *rsp = slot.ucd + kRspOffset;
  if (rsp[0] != type) return hostProtocolError (1, slot.index);
  if (rsp[3] != tag) return hostProtocolError (2, slot.index);
  if (rsp[2] != lun) return hostProtocolError (3, slot.index);
  unsigned length = (unsigned (rsp[10]) << 8) | rsp[11];
  if (rsp[8] || length > 512 - 32) return hostProtocolError (4, slot.index);
  return kIOReturnSuccess;
}

// Bring-up commands (NOP, query, the wake-up SCSI commands) run on slot 0 before any other command can start.
static IOReturn hostNop (void)
{
  const UfsSlot slot = ufsSlot (0);
  if (!hostClearUcd (slot)) return kIOReturnNotReady;
  slot.ucd[3] = 1;
  uint32_t ocs = 15;
  IOReturn result = hostSubmit (slot, 0, 0, 200000, &ocs, nullptr, 0, nullptr, false, nullptr, true);
  if (result != kIOReturnSuccess) return result;
  result = hostResponseHeader (slot, 0x20, 0, 1);
  if (result != kIOReturnSuccess) return result;
  const uint8_t *rsp = slot.ucd + kRspOffset;
  if (rsp[10] || rsp[11]) return hostProtocolError (4, slot.index);
  if (rsp[6] || rsp[7]) return hostProtocolError (7, slot.index);
  return kIOReturnSuccess;
}

// Run a SCSI command. direction 0: no data, 1: host -> device from the DMA data area (already filled by the caller), 2: device
// -> host into the DMA data area. Callers other than hostWrite4k never pass direction 1.
// The task tag is the slot's request list entry, unique among the commands in flight. hostScsiIssue builds and rings the command,
// hostScsiAwait waits for it and checks its response; hostScsiDir runs both.
static IOReturn hostScsiPrepare (const UfsSlot &slot, uint8_t lun, const uint8_t *cdb, unsigned cdbLength, unsigned direction,
                                 uint32_t dataBytes, unsigned prds, uint32_t *scsiStatus)
{
  *scsiStatus = 0xffff;
  if (!cdb || !cdbLength || cdbLength > 16 || dataBytes > (prds ? kXferMax : kDataMax) || direction > 2 ||
      (dataBytes & 3) || (dataBytes ? !direction : direction)) return kIOReturnBadArgument;
  if (!hostClearUcd (slot)) return kIOReturnNotReady;
  uint8_t *ucd = slot.ucd;
  const uint8_t tag = static_cast<uint8_t> (slot.entry);
  ucd[0] = 0x01;                      // COMMAND UPIU
  ucd[1] = direction == 2 ? 0x40 : direction == 1 ? 0x20 : 0x00;   // R: data in, W: data out
  ucd[2] = lun;
  ucd[3] = tag;
  putBe32 (ucd + 12, dataBytes);
  for (unsigned index = 0; index < cdbLength; index++) {
    ucd[16 + index] = cdb[index];
  }
  return kIOReturnSuccess;
}

static IOReturn hostScsiCheckResponse (const UfsSlot &slot, uint8_t lun, uint32_t dataBytes, uint32_t *scsiStatus,
                                       uint32_t *got = nullptr, uint32_t *outSense = nullptr)
{
  *scsiStatus = 0xffff;
  if (outSense) *outSense = 0;
  const uint8_t tag = static_cast<uint8_t> (slot.entry);
  IOReturn status = hostResponseHeader (slot, 0x21, lun, tag);
  if (status != kIOReturnSuccess) return status;
  const uint8_t *rsp = slot.ucd + kRspOffset;
  const uint32_t scsi = (uint32_t (rsp[6]) << 8) | rsp[7];
  const uint32_t residual = loadBe32 (rsp + 12);
  *scsiStatus = scsi;
  UfsSlotDiagnostic &sd = gSlotDiag[slot.index];
  sd.scsi = scsi;
  sd.residual = residual;
  uint32_t senseCode = 0;
  unsigned length = (unsigned (rsp[10]) << 8) | rsp[11];
  if (length) {
    unsigned senseLength = (unsigned (rsp[32]) << 8) | rsp[33];
    if (length < 2 || senseLength > length - 2) return hostProtocolError (4, slot.index);
    const uint8_t *sense = rsp + 34;
    if (senseLength >= 14 && ((sense[0] & 0x7f) == 0x70 || (sense[0] & 0x7f) == 0x71))
      senseCode = (uint32_t (sense[2] & 15) << 16) | (uint32_t (sense[12]) << 8) | sense[13];
    else if (senseLength >= 4 && ((sense[0] & 0x7f) == 0x72 || (sense[0] & 0x7f) == 0x73))
      senseCode = (uint32_t (sense[1] & 15) << 16) | (uint32_t (sense[2]) << 8) | sense[3];
    sd.sense = senseCode;
  }
  if (outSense) *outSense = senseCode;
  // Response UPIU flags: bit 6 O (overflow), bit 5 U (underflow); the residual counts the bytes not transferred.
  const bool shortAnswer = got && (rsp[1] & 0x60) == 0x20 && residual && residual <= dataBytes;
  if (!scsi && ((rsp[1] & 0x60) || residual) && !shortAnswer) return hostProtocolError (6, slot.index);
  if (got) *got = shortAnswer ? dataBytes - residual : dataBytes;
  IOReturn result = scsi == 0 ? kIOReturnSuccess : kIOReturnNotReady;
  sd.result = static_cast<uint32_t> (result);
  if (result != kIOReturnSuccess) {
    ufsDiagPublishSlot (gRootDiagnostic, sd);
  }
  return result;
}

static IOReturn hostScsiDir (const UfsSlot &slot, uint8_t lun, const uint8_t *cdb, unsigned cdbLength, unsigned direction,
                             uint32_t dataBytes, uint32_t timeoutUs, uint32_t *scsiStatus,
                             const UfsPrd *prd = nullptr, unsigned prds = 0, const void *buffer = nullptr, bool dataSynced = false,
                             bool *live = nullptr, uint32_t *got = nullptr, uint32_t *outSense = nullptr)
{
  IOReturn status = hostScsiPrepare (slot, lun, cdb, cdbLength, direction, dataBytes, prds, scsiStatus);
  if (status != kIOReturnSuccess) return status;
  uint32_t ocs = 0xf;
  status = hostSubmit (slot, direction ? direction : 0U, dataBytes, timeoutUs, &ocs, prd, prds, buffer, dataSynced, live, true);
  if (status != kIOReturnSuccess) return status;
  return hostScsiCheckResponse (slot, lun, dataBytes, scsiStatus, got, outSense);
}

// The original read-only entry point: data, when present, always flows device -> host.
static IOReturn hostScsi (uint8_t lun, const uint8_t *cdb, unsigned cdbLength, bool toHost, uint32_t dataBytes,
                          uint32_t timeoutUs, uint32_t *scsiStatus)
{
  if (dataBytes && !toHost) { *scsiStatus = 0xffff; return kIOReturnBadArgument; }
  return hostScsiDir (ufsSlot (0), lun, cdb, cdbLength, dataBytes ? 2U : 0U, dataBytes, timeoutUs, scsiStatus);
}

// Query read request (opcode 0x03 READ ATTRIBUTE / 0x05 READ FLAG). Returns the value field.
static IOReturn hostQueryReadOn (const UfsSlot &slot, uint8_t opcode, uint8_t idn, uint32_t *value, uint8_t index = 0, uint8_t selector = 0)
{
  if (!value || (opcode != 3 && opcode != 5)) return kIOReturnBadArgument;
  if (!hostClearUcd (slot)) return kIOReturnNotReady;
  uint8_t *ucd = slot.ucd;
  ucd[0] = 0x16;                      // QUERY REQUEST
  ucd[3] = 1;
  ucd[5] = 0x01;                      // standard read request (header dword 1, byte 1)
  ucd[12] = opcode;
  ucd[13] = idn;
  ucd[14] = index;
  ucd[15] = selector;
  uint32_t ocs = 0xf;
  IOReturn status = hostSubmit (slot, 0, 0, 200000, &ocs, nullptr, 0, nullptr, false, nullptr, true);
  if (status != kIOReturnSuccess) {
    return status;
  }
  status = hostResponseHeader (slot, 0x36, 0, 1);
  if (status != kIOReturnSuccess) return status;
  const uint8_t *rsp = ucd + kRspOffset;
  if (rsp[10] || rsp[11]) return hostProtocolError (4, slot.index);
  if (rsp[12] != opcode || rsp[13] != idn || rsp[14] != index || rsp[15] != selector) return hostProtocolError (5, slot.index);
  if (rsp[6] != 0) {
    ufsDiagStore (gRootDiagnostic.result, static_cast<uint32_t> (kIOReturnError));
    return kIOReturnError;
  }
  *value = loadBe32 (rsp + 20);
  return kIOReturnSuccess;
}

static IOReturn hostQueryRead (uint8_t opcode, uint8_t idn, uint32_t *value, uint8_t index = 0, uint8_t selector = 0)
{
  return hostQueryReadOn (ufsSlot (0), opcode, idn, value, index, selector);
}

// Query SET FLAG (opcode 0x06) on a caller-selected slot (bring-up slot 0 or recovery slot).
static IOReturn hostQuerySetFlagOn (const UfsSlot &slot, uint8_t idn, uint8_t index = 0, uint8_t selector = 0)
{
  if (!hostClearUcd (slot)) return kIOReturnNotReady;
  uint8_t *ucd = slot.ucd;
  ucd[0] = 0x16;                      // QUERY REQUEST
  ucd[3] = 1;
  ucd[5] = 0x81;                      // standard write request
  ucd[12] = 0x06;                     // SET FLAG
  ucd[13] = idn;
  ucd[14] = index;
  ucd[15] = selector;
  uint32_t ocs = 0xf;
  IOReturn status = hostSubmit (slot, 0, 0, 200000, &ocs, nullptr, 0, nullptr, false, nullptr, true);
  if (status != kIOReturnSuccess) return status;
  status = hostResponseHeader (slot, 0x36, 0, 1);
  if (status != kIOReturnSuccess) return status;
  const uint8_t *rsp = ucd + kRspOffset;
  if (rsp[10] || rsp[11]) return hostProtocolError (4, slot.index);
  if (rsp[12] != 0x06 || rsp[13] != idn || rsp[14] != index || rsp[15] != selector) return hostProtocolError (5, slot.index);
  if (rsp[6] != 0) return kIOReturnError;
  return kIOReturnSuccess;
}

static IOReturn hostQuerySetFlag (uint8_t idn, uint8_t index = 0, uint8_t selector = 0)
{
  return hostQuerySetFlagOn (ufsSlot (0), idn, index, selector);
}

// Query READ DESCRIPTOR (opcode 0x01) on a caller-selected slot (bring-up slot 0 or recovery slot).
static IOReturn hostQueryReadDescOn (const UfsSlot &slot, uint8_t idn, uint8_t index, uint8_t selector, uint8_t *out, uint32_t cap, uint32_t *outLen)
{
  if (!out || !outLen || !cap || cap > 256) return kIOReturnBadArgument;
  *outLen = 0;
  if (!hostClearUcd (slot)) return kIOReturnNotReady;
  uint8_t *ucd = slot.ucd;
  ucd[0] = 0x16;                      // QUERY REQUEST
  ucd[3] = 1;
  ucd[5] = 0x01;                      // standard read request
  ucd[12] = 0x01;                     // READ DESCRIPTOR
  ucd[13] = idn;
  ucd[14] = index;
  ucd[15] = selector;
  ucd[18] = static_cast<uint8_t> (cap >> 8);
  ucd[19] = static_cast<uint8_t> (cap & 0xff);
  uint32_t ocs = 0xf;
  IOReturn status = hostSubmit (slot, 0, 0, 200000, &ocs, nullptr, 0, nullptr, false, nullptr, true);
  if (status != kIOReturnSuccess) return status;
  status = hostResponseHeader (slot, 0x36, 0, 1);
  if (status != kIOReturnSuccess) return status;
  const uint8_t *rsp = ucd + kRspOffset;
  if (rsp[12] != 0x01 || rsp[13] != idn || rsp[14] != index || rsp[15] != selector) return hostProtocolError (5, slot.index);
  if (rsp[6] != 0) return kIOReturnError;
  uint32_t segLen = (uint32_t (rsp[10]) << 8) | rsp[11];
  if (segLen > 512 - 32) return hostProtocolError (4, slot.index);
  if (segLen > cap) segLen = cap;
  if (segLen) memcpy (out, rsp + 32, segLen);
  *outLen = segLen;
  return kIOReturnSuccess;
}

static IOReturn hostQueryReadDesc (uint8_t idn, uint8_t index, uint8_t selector, uint8_t *out, uint32_t cap, uint32_t *outLen)
{
  return hostQueryReadDescOn (ufsSlot (0), idn, index, selector, out, cap, outLen);
}

// ---- Command slots ------------------------------------------------------------------------------------------------
// UfsSlotPool manages the 31 normal data slots (0..30) and reserves slot 31 for the panic path.
static UfsSlotPool gSlotPool;
static IOLock *gSlotLock = nullptr;
// With the pool empty, takers queue in arrival order and a freed slot goes straight to the oldest of them (no thread can be passed over).
struct UfsSlotWaiter { UfsSlotWaiter *next; int slot; };
static UfsSlotWaiter *gSlotWaitHead = nullptr, *gSlotWaitTail = nullptr;
// Set once by the panic path (native_ufs_log_panic). Commands only poll (TransferPoll.h), so they also run with interrupts masked.
static bool gHostPanic = false;
// Queue hold for system sleep (RootPower.h, native-ufs-suspend=1; under gSlotLock).
static bool gHostHeld = false;
static uint64_t gHoldWaits = 0;
// Slots quarantined after a timeout/error with live=true (controller may still own the UTRD/PRDT/data).
// Kept out of gSlotPool and waiter handoff until a confirmed controller reset or halt releases them.
static uint32_t gQuarantinedMask = 0;

static void hostSlotsInit (unsigned count, IOLock *lock)
{
  gSlotPool.init (count);
  gSlotLock = lock;
  __atomic_store_n (&gQuarantinedMask, 0U, __ATOMIC_RELEASE);
}

// Returns the slot to use; *pooled says whether it must be given back.
static UfsSlot hostSlotTake (bool *pooled)
{
  *pooled = false;
  if (gHostPanic) {
    if (gSlotPool.count > 1) return ufsSlot (gSlotPool.allocPanic ());
    for (unsigned tries = 0; tries < 200000; tries++) {
      if (IOLockTryLock (gSlotLock)) {
        const int idx = gSlotPool.tryAlloc (false);
        IOLockUnlock (gSlotLock);
        if (idx >= 0) { *pooled = true; break; }
      }
      IODelay (1);
    }
    return ufsSlot (0);
  }
  IOLockLock (gSlotLock);
  while (gHostHeld) {
    ++gHoldWaits;
    IOLockSleep (gSlotLock, &gHostHeld, THREAD_UNINT);
  }
  unsigned index;
  const int got = gSlotPool.tryAlloc (false);
  if (got >= 0) {
    index = static_cast<unsigned> (got);
  } else {
    ++gSlotPool.waits;
    UfsSlotWaiter waiter = { nullptr, -1 };
    if (gSlotWaitTail) gSlotWaitTail->next = &waiter; else gSlotWaitHead = &waiter;
    gSlotWaitTail = &waiter;
    while (waiter.slot < 0) IOLockSleep (gSlotLock, &waiter, THREAD_UNINT);
    index = static_cast<unsigned> (waiter.slot);
    if (++gSlotPool.busy > gSlotPool.peak) gSlotPool.peak = gSlotPool.busy;
  }
  IOLockUnlock (gSlotLock);
  *pooled = true;
  return ufsSlot (index);
}

static void hostSlotReleaseLocked (unsigned index)
{
  if (UfsSlotWaiter *waiter = gSlotWaitHead) {
    if (gSlotPool.busy) --gSlotPool.busy;
    gSlotWaitHead = waiter->next;
    if (!gSlotWaitHead) gSlotWaitTail = nullptr;
    waiter->slot = static_cast<int> (index);
    IOLockWakeup (gSlotLock, waiter, true);
  } else {
    gSlotPool.free (index);
  }
}

static void hostSlotQuarantine (const UfsSlot &slot, bool pooled)
{
  if (!pooled || slot.index >= kUfsMaxSlots) return;
  if (gHostPanic) {
    __atomic_fetch_or (&gQuarantinedMask, 1U << slot.index, __ATOMIC_RELEASE);
    return;
  }
  IOLockLock (gSlotLock);
  __atomic_fetch_or (&gQuarantinedMask, 1U << slot.index, __ATOMIC_RELEASE);
  IOLockUnlock (gSlotLock);
}

static void hostSlotGive (const UfsSlot &slot, bool pooled, bool live = false)
{
  if (!pooled) return;
  if (live) { hostSlotQuarantine (slot, pooled); return; }
  if (gHostPanic) { gSlotPool.free (slot.index); return; }   // no sleeper wakes in a panic
  IOLockLock (gSlotLock);
  hostSlotReleaseLocked (slot.index);
  IOLockUnlock (gSlotLock);
}

// Reclaim slots quarantined after live=true timeouts/errors once a controller reset or halt confirms
// hardware no longer owns any UTRD.
static unsigned hostSlotsReleaseQuarantined (void)
{
  if (!gSlotLock) return 0;
  unsigned released = 0;
  IOLockLock (gSlotLock);
  uint32_t mask = __atomic_exchange_n (&gQuarantinedMask, 0U, __ATOMIC_ACQ_REL);
  while (mask) {
    const unsigned idx = static_cast<unsigned> (__builtin_ctz (mask));
    mask &= ~(1U << idx);
    hostSlotReleaseLocked (idx);
    ++released;
  }
  IOLockUnlock (gSlotLock);
  return released;
}

// Atomic non-blocking batch take of `wanted` normal slots; returns false if held, waiters exist, or < wanted free.
static bool hostSlotTryTakeBatch (unsigned wanted, unsigned *outSlots)
{
  if (gHostPanic || !wanted) return false;
  IOLockLock (gSlotLock);
  const bool ok = !gHostHeld && !gSlotWaitHead && gSlotPool.tryAllocBatch (wanted, outSlots, false);
  IOLockUnlock (gSlotLock);
  return ok;
}

// Direct PRDT streaming writes straight into slot.ucd + kPrdtOffset (eliminating per-slot 4 KiB
// gSlotPrds staging buffer, ported from UniXNU/ShengUfs PR #22 4d086a9).

// A command the device refused for now: BUSY (0x08) or TASK SET FULL (0x28), as when more commands are queued than it accepts.
// Async completions MUST use hostIsRetryable() + delayed thread_call (never IODelay inside a completion worker); synchronous
// callers may use hostRetryable().
static constexpr unsigned kBusyRetries = kUfsBusyRetries;
static bool hostIsRetryable (IOReturn status, uint32_t scsi, unsigned attempt)
{
  return ufsStatusRetryable (status == kIOReturnNotReady, scsi, attempt);
}
static bool hostRetryable (IOReturn status, uint32_t scsi, unsigned attempt)
{
  if (!hostIsRetryable (status, scsi, attempt)) return false;
  IODelay (ufsRetryDelayUs (attempt));
  return true;
}

// The PRDT of a buffer for zero copy: its pages' DMA addresses (hostDmaAddress, supplied by the port; 0 = not reachable), adjacent
// pages merged. Writes directly to hardware PRDT `table` (slot.ucd + kPrdtOffset) when non-null; validates without storing when null.
// Returns 0 when the buffer does not qualify (not page aligned, a partial page, longer than kXferMax, an unreachable page, more
// than kMaxPrds entries): the caller then uses the slot's data area.
static unsigned hostBuildPrdsToTable (const void *buffer, uint64_t bytes, uint32_t *table)
{
  if (!gZeroCopy || (reinterpret_cast<uintptr_t> (buffer) & kUfsDmaGranuleMask) || !bytes || (bytes & kUfsDmaGranuleMask) || bytes > kXferMax) return 0;
  unsigned count = 0;
  uint64_t prevAddr = 0;
  uint32_t prevBytes = 0;
  for (uint64_t at = 0; at < bytes; at += kUfsDmaGranule) {
    const uint64_t address = hostDmaAddress (static_cast<const uint8_t *> (buffer) + at);
    if (!address || (address & kUfsDmaGranuleMask)) return 0;
    if (count && prevAddr + prevBytes == address && prevBytes + kUfsDmaGranule <= kPrdMax) {
      prevBytes += kUfsDmaGranule;
      if (table) table[4 * (count - 1) + 3] = prevBytes - 1;
    } else {
      if (count == kMaxPrds) return 0;
      prevAddr = address;
      prevBytes = kUfsDmaGranule;
      if (table) {
        table[4 * count] = static_cast<uint32_t> (address);
        table[4 * count + 1] = static_cast<uint32_t> (address >> 32);
        table[4 * count + 2] = 0;
        table[4 * count + 3] = kUfsDmaGranule - 1U;
      }
      ++count;
    }
  }
  return count;
}

// Read `blocks` 4096-byte blocks of LUN `lun` starting at `lba` into dst: iterative (no staging PRD array or recursion)
// so deep APFS/VFS call chains stay well inside the 16 KiB kernel stack.
static IOReturn hostRead4k (uint8_t lun, uint64_t lba, uint32_t blocks, void *dst, bool *liveOut = nullptr)
{
  if (liveOut) *liveOut = false;
  if (!gHost.ready || !dst || !ufsRangeFitsRead10 (lba, blocks)) {
    return kIOReturnBadArgument;
  }
  uint32_t done = 0;
  while (done < blocks) {
    const uint32_t rem = blocks - done;
    uint32_t chunk = rem > kXferMax / 4096 ? kXferMax / 4096 : rem;
    uint8_t *curDst = static_cast<uint8_t *> (dst) + uint64_t (done) * 4096;
    const uint64_t curLba = lba + done;
    bool pooled;
    const uint64_t takeStart = hostPerfNow ();
    const UfsSlot slot = hostSlotTake (&pooled);
    hostPerfSpan (kUfsPerfTake, takeStart, 0);
    const uint64_t commandStart = hostPerfNow ();
    uint32_t *table = reinterpret_cast<uint32_t *> (slot.ucd + kPrdtOffset);
    gSlotDiag[slot.index].lba = curLba;
    uint8_t cdb[10] = { 0x28, 0, uint8_t (curLba >> 24), uint8_t (curLba >> 16), uint8_t (curLba >> 8), uint8_t (curLba),
                        0, uint8_t (chunk >> 8), uint8_t (chunk), 0 };
    uint32_t scsi = 0;
    unsigned prds = 0;
    IOReturn status;
    bool cmdLive = false;
    for (unsigned attempt = 0;; ++attempt) {
      status = hostScsiPrepare (slot, lun, cdb, 10, 2, chunk * 4096U, 1U, &scsi);
      if (status == kIOReturnSuccess) {
        prds = hostBuildPrdsToTable (curDst, uint64_t (chunk) * 4096, table);
        if (!prds && chunk > kDataMax / 4096) {
          chunk = kDataMax / 4096;
          cdb[7] = uint8_t (chunk >> 8);
          cdb[8] = uint8_t (chunk);
          status = hostScsiPrepare (slot, lun, cdb, 10, 2, chunk * 4096U, 1U, &scsi);
          if (status == kIOReturnSuccess) prds = hostBuildPrdsToTable (curDst, uint64_t (chunk) * 4096, table);
        }
      }
      if (status == kIOReturnSuccess) {
        uint32_t ocs = 0xf;
        status = hostSubmit (slot, 2U, chunk * 4096U, kUfsScsiTimeoutUs, &ocs, nullptr, prds, prds ? curDst : nullptr, false, &cmdLive, true, prds != 0);
        if (status == kIOReturnSuccess) status = hostScsiCheckResponse (slot, lun, chunk * 4096U, &scsi);
      }
      if (cmdLive || !hostRetryable (status, scsi, attempt)) break;
    }
    if (status == kIOReturnSuccess && !prds) {
      const uint64_t copyStart = hostPerfNow ();
      memcpy (curDst, slot.data, chunk * 4096U);
      hostPerfSpan (kUfsPerfSlotCopy, copyStart, chunk * 4096U);
    }
    hostSlotGive (slot, pooled, cmdLive);
    if (cmdLive && prds && liveOut) *liveOut = true;
    hostPerfSpan (prds ? kUfsPerfCommandZc : kUfsPerfCommand, commandStart, chunk * 4096U);
    if (status != kIOReturnSuccess) return status;
    done += chunk;
  }
  return kIOReturnSuccess;
}

// UniXNU-piano, native-ufs-direct=1: a window read DMAs straight into the client's pages. hostPrdsFromSegmentsToTable builds the PRDT of
// `bytes` at `offset` of a client buffer from its physical segments (segments(at, &length): the address of byte `at` and how many bytes
// follow contiguously; 0: none). It qualifies only when every segment starts on a page and every piece is whole pages (so the caller's
// cache maintenance never shares a line with other data), every address is below `limit` (the stream's reach) and the table fits
// kMaxPrds entries of at most kPrdMax; 0 otherwise (the caller then reads through its bounce). Adjacent segments merge.
// When `table` is non-null, writes directly into hardware PRDT (slot.ucd + kPrdtOffset); when null, validates without storing.
template <class Segments>
static unsigned hostPrdsFromSegmentsToTable (Segments &segments, uint64_t offset, uint64_t bytes, uint32_t *table, uint64_t limit)
{
  if (!bytes || (bytes & kUfsDmaGranuleMask) || bytes > kXferMax) return 0;
  unsigned count = 0;
  uint64_t prevAddr = 0;
  uint32_t prevBytes = 0;
  for (uint64_t at = 0; at < bytes;) {
    uint64_t length = 0;
    const uint64_t address = segments (offset + at, &length);
    if (!address || (address & kUfsDmaGranuleMask) || length < kUfsDmaGranule) return 0;
    if (length > bytes - at) length = bytes - at;
    if ((length & kUfsDmaGranuleMask) || address >= limit || limit - address < length) return 0;
    for (uint64_t done = 0; done < length;) {
      const uint64_t piece = length - done;
      if (count && prevAddr + prevBytes == address + done && prevBytes < kPrdMax) {
        const uint64_t room = kPrdMax - prevBytes, take = piece < room ? piece : room;
        prevBytes += static_cast<uint32_t> (take);
        if (table) table[4 * (count - 1) + 3] = prevBytes - 1U;
        done += take;
      } else {
        if (count == kMaxPrds) return 0;
        const uint64_t take = piece < kPrdMax ? piece : kPrdMax;
        prevAddr = address + done;
        prevBytes = static_cast<uint32_t> (take);
        if (table) {
          table[4 * count] = static_cast<uint32_t> (prevAddr);
          table[4 * count + 1] = static_cast<uint32_t> (prevAddr >> 32);
          table[4 * count + 2] = 0;
          table[4 * count + 3] = prevBytes - 1U;
        }
        ++count;
        done += take;
      }
    }
    at += length;
  }
  return count;
}

// Forward declaration of async batch cap used by synchronous multi-slot pipelines below.
static constexpr unsigned kMaxBatchCmds = 8;

// READ(10) of `blocks` 4096-byte blocks straight into physical segments described by `segments` at `baseOffset`.
// Streams PRDT directly into slot.ucd + kPrdtOffset (zero gSlotPrds, zero stack array) and physmap cache clean/invalidate.
template <class Segments>
static IOReturn hostReadSegments (uint8_t lun, uint64_t lba, uint32_t blocks, Segments &segments, uint64_t baseOffset,
                                  uint64_t limit, bool *live = nullptr)
{
  if (live) *live = false;
  if (!gHost.ready || !ufsRangeFitsRead10 (lba, blocks) || blocks > kXferMax / 4096)
    return kIOReturnBadArgument;
  const uint32_t dataBytes = blocks * 4096U;
  bool pooled;
  const uint64_t takeStart = hostPerfNow ();
  const UfsSlot slot = hostSlotTake (&pooled);
  hostPerfSpan (kUfsPerfTake, takeStart, 0);
  const uint64_t commandStart = hostPerfNow ();
  uint32_t *table = reinterpret_cast<uint32_t *> (slot.ucd + kPrdtOffset);
  gSlotDiag[slot.index].lba = lba;
  uint8_t cdb[10] = { 0x28, 0, uint8_t (lba >> 24), uint8_t (lba >> 16), uint8_t (lba >> 8), uint8_t (lba),
                      0, uint8_t (blocks >> 8), uint8_t (blocks), 0 };
  uint32_t scsi = 0;
  unsigned prds = 0;
  IOReturn status;
  bool cmdLive = false;
  for (unsigned attempt = 0;; ++attempt) {
    status = hostScsiPrepare (slot, lun, cdb, 10, 2, dataBytes, 1U, &scsi);
    if (status == kIOReturnSuccess) {
      prds = hostPrdsFromSegmentsToTable (segments, baseOffset, dataBytes, table, limit);
      if (!prds) {
        status = kIOReturnIOError;
      } else {
        hostDmaCivacPhysTable (table, prds);
        uint32_t ocs = 0xf;
        status = hostSubmit (slot, 2U, dataBytes, kUfsScsiTimeoutUs, &ocs, nullptr, prds, nullptr, true, &cmdLive, true);
        if (status == kIOReturnSuccess) status = hostScsiCheckResponse (slot, lun, dataBytes, &scsi);
      }
    }
    if (cmdLive || !hostRetryable (status, scsi, attempt)) break;
  }
  if (live) *live = cmdLive;
  if (!cmdLive && prds) hostDmaInvalPhysTable (table, prds);
  hostSlotGive (slot, pooled, cmdLive);
  hostPerfSpan (kUfsPerfCommandDirect, commandStart, dataBytes);
  return status;
}

// Pipelined multi-slot READ(10) of `totalBlocks` straight into physical segments described by `segments`.
// Submits up to kMaxBatchCmds x kXferMax (1 MiB) commands with a single combined doorbell write,
// waits for every submitted command via zero-hop direct IRQ wakeups, and strictly preserves
// contiguous prefix reporting (*doneBytes) and live-DMA hold (*held).
template <class Segments>
static IOReturn hostReadSegmentsBatch (uint8_t lun, uint64_t baseLba, uint32_t totalBlocks, Segments &segments,
                                       uint64_t baseOffset, uint64_t limit, uint64_t *doneBytes, bool *held = nullptr)
{
  if (doneBytes) *doneBytes = 0;
  if (held) *held = false;
  if (!gHost.ready || !ufsRangeFitsRead10 (baseLba, totalBlocks)) return kIOReturnBadArgument;
  const uint32_t maxBlocks = kXferMax / 4096;
  uint64_t done = 0;
  while (done < totalBlocks) {
    const uint32_t left = totalBlocks - static_cast<uint32_t> (done);
    unsigned batchCmds = (left + maxBlocks - 1U) / maxBlocks;
    if (batchCmds > kMaxBatchCmds) batchCmds = kMaxBatchCmds;
    unsigned slotIdx[kMaxBatchCmds];
    if (batchCmds <= 1 || !hostInterruptMode () || !hostSlotTryTakeBatch (batchCmds, slotIdx)) {
      const uint32_t chunk = left > maxBlocks ? maxBlocks : left;
      bool cmdLive = false;
      const IOReturn st = hostReadSegments (lun, baseLba + done, chunk, segments, baseOffset + done * 4096ULL, limit, &cmdLive);
      if (st != kIOReturnSuccess) {
        if (held && cmdLive) *held = true;
        if (doneBytes) *doneBytes = done * 4096ULL;
        return st;
      }
      done += chunk;
      continue;
    }
    unsigned prdCounts[kMaxBatchCmds];
    uint32_t chunkBlocks[kMaxBatchCmds];
    UfsAsyncBatchItem items[kMaxBatchCmds];
    uint32_t offBlocks = 0;
    unsigned prepared = 0;
    IOReturn prepErr = kIOReturnSuccess;
    for (unsigned c = 0; c < batchCmds; ++c) {
      const uint32_t n = (left - offBlocks) > maxBlocks ? maxBlocks : (left - offBlocks);
      chunkBlocks[c] = n;
      const uint64_t segOff = baseOffset + (done + offBlocks) * 4096ULL;
      const UfsSlot slot = ufsSlot (slotIdx[c]);
      uint32_t *table = reinterpret_cast<uint32_t *> (slot.ucd + kPrdtOffset);
      const uint64_t lba = baseLba + done + offBlocks;
      gSlotDiag[slot.index].lba = lba;
      uint8_t cdb[10] = { 0x28, 0, uint8_t (lba >> 24), uint8_t (lba >> 16), uint8_t (lba >> 8), uint8_t (lba),
                          0, uint8_t (n >> 8), uint8_t (n), 0 };
      uint32_t scsi = 0xffff, ocs = 15;
      uint64_t deadline = 0;
      prepErr = hostScsiPrepare (slot, lun, cdb, 10, 2, n * 4096U, 1U, &scsi);
      if (prepErr == kIOReturnSuccess) {
        prdCounts[c] = hostPrdsFromSegmentsToTable (segments, segOff, uint64_t (n) * 4096ULL, table, limit);
        if (!prdCounts[c]) {
          prepErr = kIOReturnIOError;
        } else {
          hostDmaCivacPhysTable (table, prdCounts[c]);
          prepErr = hostPrepareTransfer (slot, 2, n * 4096U, kUfsScsiTimeoutUs, &deadline, &ocs, nullptr, prdCounts[c], nullptr, true, true);
        }
      }
      if (prepErr != kIOReturnSuccess) break;
      items[c] = { slot.index, slot.entry, deadline, true, nullptr, nullptr };
      ++prepared;
      offBlocks += n;
    }
    if (prepErr != kIOReturnSuccess || prepared != batchCmds) {
      for (unsigned j = 0; j < batchCmds; ++j) hostSlotGive (ufsSlot (slotIdx[j]), true);
      if (doneBytes) *doneBytes = done * 4096ULL;
      return prepErr;
    }
    const uint64_t deviceStart = hostPerfNow ();
    hostCpuQosBegin ();
    if (!hostAsyncSubmitBatch (items, batchCmds)) {
      hostCpuQosEnd ();
      for (unsigned j = 0; j < batchCmds; ++j) hostSlotGive (ufsSlot (slotIdx[j]), true);
      if (!hostInterruptMode () && !gHost.poisoned && !hostAsyncPoisoned ()) {
        const uint32_t chunk = left > maxBlocks ? maxBlocks : left;
        bool cmdLive = false;
        const IOReturn st = hostReadSegments (lun, baseLba + done, chunk, segments, baseOffset + done * 4096ULL, limit, &cmdLive);
        if (st != kIOReturnSuccess) {
          if (held && cmdLive) *held = true;
          if (doneBytes) *doneBytes = done * 4096ULL;
          return st;
        }
        done += chunk;
        continue;
      }
      if (doneBytes) *doneBytes = done * 4096ULL;
      return kIOReturnNotReady;
    }
    for (unsigned c = 0; c < batchCmds; ++c) hostPerfDepth (1);
    IOReturn statuses[kMaxBatchCmds];
    bool lives[kMaxBatchCmds];
    uint32_t scsis[kMaxBatchCmds];
    bool anyLive = false;
    uint32_t totalBatchBytes = 0;
    for (unsigned c = 0; c < batchCmds; ++c) {
      const UfsSlot slot = ufsSlot (slotIdx[c]);
      const uint32_t bytes = chunkBlocks[c] * 4096U;
      totalBatchBytes += bytes;
      int waitStatus = kUfsAsyncIoError;
      uint32_t waitOcs = kUfsOcsInvalid;
      bool waitLive = false;
      hostAsyncWaitDirect (slot.index, &waitStatus, &waitOcs, &waitLive);
      uint32_t ocs = 15;
      lives[c] = false;
      scsis[c] = 0xffff;
      statuses[c] = hostCompleteTransfer (slot, 2, bytes, waitStatus, waitOcs, waitLive, &ocs, nullptr, true, &lives[c]);
      if (lives[c]) anyLive = true;
      else hostDmaInvalPhysTable (reinterpret_cast<const uint32_t *> (slot.ucd + kPrdtOffset), prdCounts[c]);
      if (statuses[c] == kIOReturnSuccess) {
        statuses[c] = hostScsiCheckResponse (slot, lun, bytes, &scsis[c]);
      }
      hostSlotGive (slot, true, lives[c]);
    }
    hostCpuQosEnd ();
    hostPerfSpan (kUfsPerfDevice, deviceStart, totalBatchBytes);
    hostPerfSpan (kUfsPerfCommandDirect, deviceStart, totalBatchBytes);
    offBlocks = 0;
    for (unsigned c = 0; c < batchCmds; ++c) {
      if (statuses[c] != kIOReturnSuccess && !lives[c] && !anyLive && hostIsRetryable (statuses[c], scsis[c], 0)) {
        bool retryLive = false;
        statuses[c] = hostReadSegments (lun, baseLba + done + offBlocks, chunkBlocks[c], segments,
                                        baseOffset + (done + offBlocks) * 4096ULL, limit, &retryLive);
        if (retryLive) { lives[c] = true; anyLive = true; }
      }
      if (statuses[c] != kIOReturnSuccess) {
        if (held && anyLive) *held = true;
        if (doneBytes) *doneBytes = (done + offBlocks) * 4096ULL;
        return statuses[c];
      }
      offBlocks += chunkBlocks[c];
    }
    done += offBlocks;
  }
  if (doneBytes) *doneBytes = done * 4096ULL;
  return kIOReturnSuccess;
}

// WRITE(10) of `blocks` 4096-byte blocks straight from physical segments described by `segments` at `baseOffset`.
// Enforces the exact same window and FUA checks as hostPrepareTransfer / hostWrite4k.
template <class Segments>
static IOReturn hostWriteSegments (uint8_t lun, uint64_t lba, uint32_t blocks, Segments &segments, uint64_t baseOffset,
                                   uint64_t limit, bool fua = true, bool *live = nullptr)
{
  if (live) *live = false;
#if !NATIVE_UFS_DATA_WRITES
  (void) lun; (void) lba; (void) blocks; (void) segments; (void) baseOffset; (void) limit; (void) fua;
  return kIOReturnNotWritable;
#else
  if (!gHost.ready || !ufsRangeFitsRead10 (lba, blocks) || blocks > kXferMax / 4096 || lun != 0 ||
      !(gAllowedData.contains (lba, blocks) || gAllowedLog.contains (lba, blocks) ||
        (gEspWriteEnabled && gAllowedEsp.contains (lba, blocks)))) {
    return kIOReturnBadArgument;
  }
  if (ufsWriteRequiresFua (gAllowedLog, lba, blocks) && !fua) return kIOReturnNotWritable;
  const uint32_t dataBytes = blocks * 4096U;
  bool pooled;
  const UfsSlot slot = hostSlotTake (&pooled);
  uint32_t *table = reinterpret_cast<uint32_t *> (slot.ucd + kPrdtOffset);
  gSlotDiag[slot.index].lba = lba;
  uint8_t cdb[10] = { 0x2a, uint8_t (fua ? 0x08 : 0), uint8_t (lba >> 24), uint8_t (lba >> 16), uint8_t (lba >> 8), uint8_t (lba),
                      0, uint8_t (blocks >> 8), uint8_t (blocks), 0 };
  uint32_t scsi = 0;
  unsigned prds = 0;
  IOReturn status;
  bool cmdLive = false;
  for (unsigned attempt = 0;; ++attempt) {
    status = hostScsiPrepare (slot, 0, cdb, 10, 1, dataBytes, 1U, &scsi);
    if (status == kIOReturnSuccess) {
      prds = hostPrdsFromSegmentsToTable (segments, baseOffset, dataBytes, table, limit);
      if (!prds) {
        status = kIOReturnIOError;
      } else {
        hostDmaCleanPhysTable (table, prds);
        uint32_t ocs = 0xf;
        status = hostSubmit (slot, 1U, dataBytes, kUfsScsiTimeoutUs, &ocs, nullptr, prds, nullptr, true, &cmdLive, true);
        if (status == kIOReturnSuccess) status = hostScsiCheckResponse (slot, 0, dataBytes, &scsi);
      }
    }
    if (cmdLive || !hostRetryable (status, scsi, attempt)) break;
  }
  if (live) *live = cmdLive;
  hostSlotGive (slot, pooled, cmdLive);
  return status;
#endif
}

// ---- Persistent store and log windows ------------------------------------------------------------------------------
// WRITE(10) of `blocks` 4096-byte blocks from src to lba on LUN 0; iterative (no staging PRD array or recursion).
static IOReturn hostWrite4k (uint8_t lun, uint64_t lba, uint32_t blocks, const void *src, bool fua = true, bool *liveOut = nullptr)
{
  if (liveOut) *liveOut = false;
#if !NATIVE_UFS_DATA_WRITES
  (void) lun; (void) lba; (void) blocks; (void) src; (void) fua;
  return kIOReturnNotWritable;
#else
  if (!gHost.ready || !src || !ufsRangeFitsRead10 (lba, blocks) || lun != 0 ||
      !(gAllowedData.contains (lba, blocks) || gAllowedLog.contains (lba, blocks) ||
        (gEspWriteEnabled && gAllowedEsp.contains (lba, blocks)))) {
    return kIOReturnBadArgument;
  }
  uint32_t done = 0;
  while (done < blocks) {
    const uint32_t rem = blocks - done;
    uint32_t chunk = rem > kXferMax / 4096 ? kXferMax / 4096 : rem;
    const uint8_t *curSrc = static_cast<const uint8_t *> (src) + uint64_t (done) * 4096;
    const uint64_t curLba = lba + done;
    bool pooled;
    const UfsSlot slot = hostSlotTake (&pooled);
    uint32_t *table = reinterpret_cast<uint32_t *> (slot.ucd + kPrdtOffset);
    gSlotDiag[slot.index].lba = curLba;
    uint8_t cdb[10] = { 0x2a, uint8_t (fua ? 0x08 : 0), uint8_t (curLba >> 24), uint8_t (curLba >> 16), uint8_t (curLba >> 8), uint8_t (curLba),
                        0, uint8_t (chunk >> 8), uint8_t (chunk), 0 };
    uint32_t scsi = 0;
    unsigned prds = 0;
    IOReturn status;
    bool cmdLive = false;
    for (unsigned attempt = 0;; ++attempt) {
      status = hostScsiPrepare (slot, 0, cdb, 10, 1, chunk * 4096U, 1U, &scsi);
      if (status == kIOReturnSuccess) {
        prds = hostBuildPrdsToTable (curSrc, uint64_t (chunk) * 4096, table);
        if (!prds && chunk > kDataMax / 4096) {
          chunk = kDataMax / 4096;
          cdb[7] = uint8_t (chunk >> 8);
          cdb[8] = uint8_t (chunk);
          status = hostScsiPrepare (slot, 0, cdb, 10, 1, chunk * 4096U, 1U, &scsi);
          if (status == kIOReturnSuccess) prds = hostBuildPrdsToTable (curSrc, uint64_t (chunk) * 4096, table);
        }
      }
      if (status == kIOReturnSuccess) {
        if (!prds && attempt == 0) memcpy (slot.data, curSrc, chunk * 4096U);
        uint32_t ocs = 0xf;
        status = hostSubmit (slot, 1U, chunk * 4096U, kUfsScsiTimeoutUs, &ocs, nullptr, prds, prds ? curSrc : nullptr, false, &cmdLive, true, prds != 0);
        if (status == kIOReturnSuccess) status = hostScsiCheckResponse (slot, 0, chunk * 4096U, &scsi);
      }
      if (cmdLive || !hostRetryable (status, scsi, attempt)) break;
    }
    hostSlotGive (slot, pooled, cmdLive);
    if (cmdLive && prds && liveOut) *liveOut = true;
    if (status != kIOReturnSuccess) return status;
    done += chunk;
  }
  return kIOReturnSuccess;
#endif
}

// Synchronous pipelined multi-slot READ(10)/WRITE(10) for large virtually contiguous zero-copy buffers.
// Splits `totalBlocks` into up to kMaxBatchCmds x kXferMax (1 MiB) commands, submits each batch with a
// single combined doorbell write, and waits for every command via zero-hop primary-IRQ wakeups before
// returning. Falls back cleanly to serial hostRead4k/hostWrite4k when ineligible or slots are contended.
static IOReturn hostTransferBatch4k (bool write, bool fua, uint8_t lun, uint64_t baseLba, uint32_t totalBlocks, void *buf)
{
  if (!gHost.ready || !buf || !ufsRangeFitsRead10 (baseLba, totalBlocks)) return kIOReturnBadArgument;
  if (write) {
#if !NATIVE_UFS_DATA_WRITES
    (void) fua;
    return kIOReturnNotWritable;
#else
    if (lun != 0 || !(gAllowedData.contains (baseLba, totalBlocks) || gAllowedLog.contains (baseLba, totalBlocks) ||
                      (gEspWriteEnabled && gAllowedEsp.contains (baseLba, totalBlocks)))) {
      return kIOReturnBadArgument;
    }
    if (ufsWriteRequiresFua (gAllowedLog, baseLba, totalBlocks) && !fua) return kIOReturnNotWritable;
#endif
  }
  const uint32_t maxBlocks = kXferMax / 4096;
  const uint32_t dir = write ? 1U : 2U;
  uint32_t done = 0;
  while (done < totalBlocks) {
    const uint32_t left = totalBlocks - done;
    unsigned batchCmds = (left + maxBlocks - 1U) / maxBlocks;
    if (batchCmds > kMaxBatchCmds) batchCmds = kMaxBatchCmds;
    unsigned slotIdx[kMaxBatchCmds];
    if (batchCmds <= 1 || !hostInterruptMode () || !hostSlotTryTakeBatch (batchCmds, slotIdx)) {
      const uint32_t chunk = left > maxBlocks ? maxBlocks : left;
      void *ptr = static_cast<uint8_t *> (buf) + uint64_t (done) * 4096ULL;
      const IOReturn st = write ? hostWrite4k (lun, baseLba + done, chunk, ptr, fua)
                                : hostRead4k (lun, baseLba + done, chunk, ptr);
      if (st != kIOReturnSuccess) return st;
      done += chunk;
      continue;
    }
    unsigned prdCounts[kMaxBatchCmds];
    uint32_t chunkBlocks[kMaxBatchCmds];
    void *chunkBufs[kMaxBatchCmds];
    UfsAsyncBatchItem items[kMaxBatchCmds];
    uint32_t offBlocks = 0;
    bool allZc = true;
    IOReturn prepErr = kIOReturnSuccess;
    for (unsigned c = 0; c < batchCmds; ++c) {
      const uint32_t n = (left - offBlocks) > maxBlocks ? maxBlocks : (left - offBlocks);
      chunkBlocks[c] = n;
      chunkBufs[c] = static_cast<uint8_t *> (buf) + uint64_t (done + offBlocks) * 4096ULL;
      const UfsSlot slot = ufsSlot (slotIdx[c]);
      uint32_t *table = reinterpret_cast<uint32_t *> (slot.ucd + kPrdtOffset);
      const uint64_t lba = baseLba + done + offBlocks;
      gSlotDiag[slot.index].lba = lba;
      uint8_t cdb[10] = { uint8_t (write ? 0x2a : 0x28), uint8_t ((write && fua) ? 0x08 : 0),
                          uint8_t (lba >> 24), uint8_t (lba >> 16), uint8_t (lba >> 8), uint8_t (lba),
                          0, uint8_t (n >> 8), uint8_t (n), 0 };
      uint32_t scsi = 0xffff, ocs = 15;
      uint64_t deadline = 0;
      prepErr = hostScsiPrepare (slot, lun, cdb, 10, dir, n * 4096U, 1U, &scsi);
      if (prepErr != kIOReturnSuccess) break;
      prdCounts[c] = hostBuildPrdsToTable (chunkBufs[c], uint64_t (n) * 4096ULL, table);
      if (!prdCounts[c]) { allZc = false; break; }
      prepErr = hostPrepareTransfer (slot, dir, n * 4096U, kUfsScsiTimeoutUs, &deadline, &ocs,
                                     nullptr, prdCounts[c], chunkBufs[c], false, true, true);
      if (prepErr != kIOReturnSuccess) break;
      items[c] = { slot.index, slot.entry, deadline, true, nullptr, nullptr };
      offBlocks += n;
    }
    if (!allZc) {
      for (unsigned j = 0; j < batchCmds; ++j) hostSlotGive (ufsSlot (slotIdx[j]), true);
      const uint32_t chunk = left > maxBlocks ? maxBlocks : left;
      void *ptr = static_cast<uint8_t *> (buf) + uint64_t (done) * 4096ULL;
      const IOReturn st = write ? hostWrite4k (lun, baseLba + done, chunk, ptr, fua)
                                : hostRead4k (lun, baseLba + done, chunk, ptr);
      if (st != kIOReturnSuccess) return st;
      done += chunk;
      continue;
    }
    if (prepErr != kIOReturnSuccess) {
      for (unsigned j = 0; j < batchCmds; ++j) hostSlotGive (ufsSlot (slotIdx[j]), true);
      return prepErr;
    }
    const uint64_t deviceStart = hostPerfNow ();
    hostCpuQosBegin ();
    if (!hostAsyncSubmitBatch (items, batchCmds)) {
      hostCpuQosEnd ();
      for (unsigned j = 0; j < batchCmds; ++j) hostSlotGive (ufsSlot (slotIdx[j]), true);
      if (!hostInterruptMode () && !gHost.poisoned && !hostAsyncPoisoned ()) {
        const uint32_t chunk = left > maxBlocks ? maxBlocks : left;
        void *ptr = static_cast<uint8_t *> (buf) + uint64_t (done) * 4096ULL;
        const IOReturn st = write ? hostWrite4k (lun, baseLba + done, chunk, ptr, fua)
                                  : hostRead4k (lun, baseLba + done, chunk, ptr);
        if (st != kIOReturnSuccess) return st;
        done += chunk;
        continue;
      }
      return kIOReturnNotReady;
    }
    for (unsigned c = 0; c < batchCmds; ++c) hostPerfDepth (1);
    IOReturn statuses[kMaxBatchCmds];
    bool lives[kMaxBatchCmds];
    uint32_t scsis[kMaxBatchCmds];
    bool anyLive = false;
    uint32_t totalBatchBytes = 0;
    for (unsigned c = 0; c < batchCmds; ++c) {
      const UfsSlot slot = ufsSlot (slotIdx[c]);
      const uint32_t bytes = chunkBlocks[c] * 4096U;
      totalBatchBytes += bytes;
      int waitStatus = kUfsAsyncIoError;
      uint32_t waitOcs = kUfsOcsInvalid;
      bool waitLive = false;
      hostAsyncWaitDirect (slot.index, &waitStatus, &waitOcs, &waitLive);
      uint32_t ocs = 15;
      lives[c] = false;
      scsis[c] = 0xffff;
      statuses[c] = hostCompleteTransfer (slot, dir, bytes, waitStatus, waitOcs, waitLive, &ocs, chunkBufs[c], false, &lives[c]);
      if (lives[c]) anyLive = true;
      if (statuses[c] == kIOReturnSuccess) {
        statuses[c] = hostScsiCheckResponse (slot, lun, bytes, &scsis[c]);
      }
      hostSlotGive (slot, true, lives[c]);
    }
    hostCpuQosEnd ();
    hostPerfSpan (kUfsPerfDevice, deviceStart, totalBatchBytes);
    offBlocks = 0;
    for (unsigned c = 0; c < batchCmds; ++c) {
      if (statuses[c] != kIOReturnSuccess && !lives[c] && !anyLive && hostIsRetryable (statuses[c], scsis[c], 0)) {
        statuses[c] = write ? hostWrite4k (lun, baseLba + done + offBlocks, chunkBlocks[c], chunkBufs[c], fua)
                            : hostRead4k (lun, baseLba + done + offBlocks, chunkBlocks[c], chunkBufs[c]);
      }
      if (statuses[c] != kIOReturnSuccess) return statuses[c];
      offBlocks += chunkBlocks[c];
    }
    done += offBlocks;
  }
  return kIOReturnSuccess;
}

// SYNCHRONIZE CACHE(10) for LUN 0 on `slot` (based on lenzhang/UniXNU-xiaomipad8pro 223b22cc).
static IOReturn hostSyncOn (const UfsSlot &slot, uint32_t timeoutUs = kUfsScsiTimeoutUs, bool retry = true, bool *live = nullptr)
{
  uint8_t cdb[10] = { 0x35 };
  uint32_t scsi = 0;
  IOReturn status;
  bool cmdLive = false;
  for (unsigned attempt = 0;; ++attempt) {
    status = hostScsiDir (slot, 0, cdb, 10, 0, 0, timeoutUs, &scsi, nullptr, 0, nullptr, false, &cmdLive);
    if (cmdLive || !retry || !hostRetryable (status, scsi, attempt)) break;
  }
  if (live) *live = cmdLive;
  return status;
}

static IOReturn hostSyncCache (void)
{
  if (!gHost.ready || gHost.poisoned || hostAsyncPoisoned ()) return kIOReturnNotReady;
  bool pooled;
  const UfsSlot slot = hostSlotTake (&pooled);
  bool cmdLive = false;
  const IOReturn status = hostSyncOn (slot, kUfsScsiTimeoutUs, true, &cmdLive);
  hostSlotGive (slot, pooled, cmdLive);
  return status;
}

// Non-blocking asynchronous READ(10)/WRITE(10) on LUN 0: submitter rings the doorbell and
// returns immediately; completion callback runs on a deferred delivery thread and frees the slot.
// Zero per-command heap allocation: public callback and accounting state live directly in gAsyncStoreReqs[slot].
using UfsStorePublicCb = void (*) (void *ctx, int ok, bool live);

struct UfsAsyncStoreReq {
  UfsSlot slot;
  bool pooled = false;
  bool write = false;
  bool fua = false;
  bool physPages = false;
  uint32_t dataBytes = 0;
  unsigned prds = 0;
  void *buffer = nullptr;
  uint8_t cdb[10] = {};
  unsigned attempt = 0;
  uint64_t deviceStart = 0;
  uint64_t storeT0 = 0;
  uint64_t retryAt = 0;
  UfsAsyncStoreReq *nextRetry = nullptr;
  UfsStorePublicCb cb = nullptr;
  void *ctx = nullptr;
};
static UfsAsyncStoreReq gAsyncStoreReqs[kSlots];
static bool hostScheduleStoreRetry (UfsAsyncStoreReq *req, uint32_t delayUs);

static void hostStoreAsyncFinish (UfsAsyncStoreReq *req, IOReturn status, bool live)
{
  if (status == kIOReturnSuccess && !req->write && !req->physPages && !req->prds) {
    memcpy (req->buffer, req->slot.data, req->dataBytes);
  }
  hostAccountStoreOp (req->write, req->storeT0);
  hostCpuQosEnd ();
  UfsStorePublicCb cb = req->cb;
  void *ctx = req->ctx;
  const UfsSlot slot = req->slot;
  const bool pooled = req->pooled;
  hostSlotGive (slot, pooled, live);
  if (cb) cb (ctx, status == kIOReturnSuccess ? 1 : 0, live);
}

static void hostStoreAsyncComplete (void *rawCtx, int asyncStatus, uint32_t ocsVal, bool isLive)
{
  auto *req = static_cast<UfsAsyncStoreReq *> (rawCtx);
  hostPerfSpan (kUfsPerfDevice, req->deviceStart, req->dataBytes);
  const uint32_t dir = req->write ? 1U : 2U;
  uint32_t ocs = 15;
  bool live = false;
  IOReturn status = hostCompleteTransfer (req->slot, dir, req->dataBytes, asyncStatus, ocsVal, isLive, &ocs,
                                          (!req->physPages && req->prds) ? req->buffer : nullptr, req->physPages, &live);
  if (!req->write && req->physPages && !live) {
    hostDmaInvalPhysTable (reinterpret_cast<const uint32_t *> (req->slot.ucd + kPrdtOffset), req->prds);
  }
  uint32_t scsi = 0xffff;
  if (status == kIOReturnSuccess) {
    status = hostScsiCheckResponse (req->slot, 0, req->dataBytes, &scsi);
  }
  // Never busy-wait (IODelay) inside the shared completion delivery worker: defer BUSY/TASK SET FULL retries.
  if (hostIsRetryable (status, scsi, req->attempt)) {
    const uint32_t delayUs = ufsRetryDelayUs (req->attempt);
    ++req->attempt;
    if (hostScheduleStoreRetry (req, delayUs)) return;
    status = kIOReturnIOError;
  }
  hostStoreAsyncFinish (req, status, live);
}

static void hostStoreAsyncResubmit (UfsAsyncStoreReq *req)
{
  const uint32_t dir = req->write ? 1U : 2U;
  uint32_t *table = reinterpret_cast<uint32_t *> (req->slot.ucd + kPrdtOffset);
  unsigned prds = req->prds;
  uint32_t scsi = 0xffff, ocs = 15;
  // hostClearUcd zeroes slot.ucd[0 .. kPrdtOffset + 16); preserve PRDT entry 0 when retrying
  // a physPages command whose hardware PRDT is already resident in slot.ucd + kPrdtOffset.
  uint32_t savedPrd0[4] = {};
  const bool keepPrdt = req->physPages && prds > 0;
  if (keepPrdt) {
    for (unsigned w = 0; w < 4; ++w) savedPrd0[w] = table[w];
  }
  if (hostScsiPrepare (req->slot, 0, req->cdb, 10, dir, req->dataBytes, prds ? 1U : 0U, &scsi) == kIOReturnSuccess) {
    if (keepPrdt) {
      for (unsigned w = 0; w < 4; ++w) table[w] = savedPrd0[w];
      if (!req->write) hostDmaCivacPhysTable (table, prds);
    } else if (prds) {
      prds = hostBuildPrdsToTable (req->buffer, req->dataBytes, table);
    }
    if (!req->prds || prds) {
      uint64_t deadline = 0;
      req->deviceStart = hostPerfNow ();
      if (hostIssueAsync (req->slot, dir, req->dataBytes, kUfsScsiTimeoutUs, &deadline, &ocs,
                          hostStoreAsyncComplete, req, nullptr, prds,
                          (!req->physPages && prds) ? req->buffer : nullptr, req->physPages,
                          true, !req->physPages && prds > 0) == kIOReturnSuccess) {
        return;
      }
    }
  }
  hostStoreAsyncFinish (req, kIOReturnIOError, false);
}

static IOReturn hostStoreSubmitAsync (bool write, bool fua, uint64_t lba, uint32_t blocks, void *buf,
                                      UfsStorePublicCb cb, void *ctx)
{
  if (!gHost.ready || gHost.poisoned || hostAsyncPoisoned ()) return kIOReturnNotReady;
  if (!cb || !buf || !ufsRangeFitsRead10 (lba, blocks) || blocks > kXferMax / 4096) return kIOReturnBadArgument;
  if (write) {
#if !NATIVE_UFS_DATA_WRITES
    return kIOReturnNotWritable;
#else
    if (!gAllowedData.contains (lba, blocks)) return kIOReturnNotWritable;
#endif
  }
  const uint32_t dataBytes = blocks * 4096U;
  auto runPolledFallback = [&] () -> IOReturn {
    const uint64_t t0 = mach_absolute_time ();
    bool live = false;
    IOReturn status = write ? hostWrite4k (0, lba, blocks, buf, fua, &live) : hostRead4k (0, lba, blocks, buf, &live);
    hostAccountStoreOp (write, t0);
    cb (ctx, status == kIOReturnSuccess ? 1 : 0, live);
    return kIOReturnSuccess;
  };
  if (!hostInterruptMode ()) return runPolledFallback ();
  bool pooled = false;
  const UfsSlot slot = hostSlotTake (&pooled);
  // Re-check after hostSlotTake(): a thread parked on gHostHeld during s2idle may wake after
  // hostPowerFallbackToPolled() disabled IRQ mode; release the slot and run polled I/O instead.
  if (!hostInterruptMode ()) {
    hostSlotGive (slot, pooled);
    return runPolledFallback ();
  }
  UfsAsyncStoreReq &req = gAsyncStoreReqs[slot.index];
  req.slot = slot;
  req.pooled = pooled;
  req.write = write;
  req.fua = fua;
  req.physPages = false;
  req.dataBytes = dataBytes;
  req.prds = 0;
  req.buffer = buf;
  req.attempt = 0;
  req.storeT0 = mach_absolute_time ();
  req.cb = cb;
  req.ctx = ctx;
  req.cdb[0] = write ? 0x2a : 0x28;
  req.cdb[1] = (write && fua) ? 0x08 : 0x00;
  req.cdb[2] = static_cast<uint8_t> (lba >> 24);
  req.cdb[3] = static_cast<uint8_t> (lba >> 16);
  req.cdb[4] = static_cast<uint8_t> (lba >> 8);
  req.cdb[5] = static_cast<uint8_t> (lba);
  req.cdb[6] = 0;
  req.cdb[7] = static_cast<uint8_t> (blocks >> 8);
  req.cdb[8] = static_cast<uint8_t> (blocks);
  req.cdb[9] = 0;
  gSlotDiag[slot.index].lba = lba;
  uint32_t scsi = 0xffff, ocs = 15;
  uint64_t deadline = 0;
  IOReturn status = hostScsiPrepare (slot, 0, req.cdb, 10, write ? 1U : 2U, dataBytes, 1U, &scsi);
  if (status != kIOReturnSuccess) {
    hostSlotGive (slot, pooled);
    return status;
  }
  const unsigned prds = hostBuildPrdsToTable (buf, dataBytes, reinterpret_cast<uint32_t *> (slot.ucd + kPrdtOffset));
  // Single-command async requires zero-copy PRDs beyond kDataMax; report Unsupported so
  // callers fall back to the chunked synchronous path instead of flagging a store error.
  if (!prds && dataBytes > kDataMax) {
    hostSlotGive (slot, pooled);
    return kIOReturnUnsupported;
  }
  req.prds = prds;
  if (write && !prds) memcpy (slot.data, buf, dataBytes);
  hostCpuQosBegin ();
  req.deviceStart = hostPerfNow ();
  status = hostIssueAsync (slot, write ? 1U : 2U, dataBytes, kUfsScsiTimeoutUs, &deadline, &ocs,
                           hostStoreAsyncComplete, &req, nullptr, prds, prds ? buf : nullptr, false, true, prds != 0);
  if (status != kIOReturnSuccess) {
    hostCpuQosEnd ();
    hostSlotGive (slot, pooled);
    return status;
  }
  return kIOReturnSuccess;
}

// Reserve and validate the complete batch before issuing commands. A later
// failure leaves a submitted prefix whose callbacks still own client pages.
// Splits `totalBlocks` uniformly into commands of up to kXferMax (1 MiB, up to 256 PRDs each).
// Returns:
//   -1 : refused before any doorbell (slots busy, segments unaligned/unreachable, > kMaxBatchCmds); caller falls back cleanly
//    0 : transport/bounds error before any doorbell
//   >0 : number of sub-commands submitted (each will invoke `cb` once)
template <class Segments>
static int hostStoreSubmitPagesBatchAsync (bool write, bool fua, uint64_t baseLba, uint32_t totalBlocks,
                                           Segments &segments, uint64_t baseOffset,
                                           UfsStorePublicCb cb, void *ctx)
{
  if (!gHost.ready || gHost.poisoned || hostAsyncPoisoned ()) return 0;
  if (!cb || !ufsRangeFitsRead10 (baseLba, totalBlocks)) return 0;
  if (write) {
#if !NATIVE_UFS_DATA_WRITES
    return 0;
#else
    if (!gAllowedData.contains (baseLba, totalBlocks)) return 0;
#endif
  }
  if (!hostInterruptMode () || !gDmaLimit) return -1;
  const uint32_t maxBlocks = kXferMax / 4096;
  const unsigned numCmds = (totalBlocks + maxBlocks - 1U) / maxBlocks;
  if (numCmds > kMaxBatchCmds) return -1;

  unsigned slotIdx[kMaxBatchCmds];
  if (!hostSlotTryTakeBatch (numCmds, slotIdx)) return -1;

  unsigned prdCounts[kMaxBatchCmds];
  uint32_t chunkBlocks[kMaxBatchCmds];
  // Validate and prepare every chunk in a single PRD pass before ringing any doorbell so the
  // entire batch submits atomically via one combined UTRLDBR write (zero partial prefixes).
  uint32_t doneBlocks = 0;
  const uint32_t dir = write ? 1U : 2U;
  UfsAsyncBatchItem items[kMaxBatchCmds];
  const uint64_t storeT0 = mach_absolute_time ();
  const uint64_t deviceStart = hostPerfNow ();
  for (unsigned c = 0; c < numCmds; ++c) {
    const UfsSlot slot = ufsSlot (slotIdx[c]);
    const uint32_t n = (totalBlocks - doneBlocks) > maxBlocks ? maxBlocks : (totalBlocks - doneBlocks);
    chunkBlocks[c] = n;
    const uint32_t dataBytes = n * 4096U;
    const uint64_t lba = baseLba + doneBlocks;
    const uint64_t segOff = baseOffset + uint64_t (doneBlocks) * 4096ULL;
    uint32_t *table = reinterpret_cast<uint32_t *> (slot.ucd + kPrdtOffset);

    UfsAsyncStoreReq &req = gAsyncStoreReqs[slot.index];
    req.slot = slot;
    req.pooled = true;
    req.write = write;
    req.fua = fua;
    req.physPages = true;
    req.dataBytes = dataBytes;
    req.prds = 0;
    req.buffer = nullptr;
    req.attempt = 0;
    req.storeT0 = storeT0;
    req.deviceStart = deviceStart;
    req.cb = cb;
    req.ctx = ctx;
    req.cdb[0] = write ? 0x2a : 0x28;
    req.cdb[1] = (write && fua) ? 0x08 : 0x00;
    req.cdb[2] = static_cast<uint8_t> (lba >> 24);
    req.cdb[3] = static_cast<uint8_t> (lba >> 16);
    req.cdb[4] = static_cast<uint8_t> (lba >> 8);
    req.cdb[5] = static_cast<uint8_t> (lba);
    req.cdb[6] = 0;
    req.cdb[7] = static_cast<uint8_t> (n >> 8);
    req.cdb[8] = static_cast<uint8_t> (n);
    req.cdb[9] = 0;
    gSlotDiag[slot.index].lba = lba;

    uint32_t scsi = 0xffff, ocs = 15;
    uint64_t deadline = 0;
    IOReturn status = hostScsiPrepare (slot, 0, req.cdb, 10, dir, dataBytes, 1U, &scsi);
    if (status == kIOReturnSuccess) {
      prdCounts[c] = hostPrdsFromSegmentsToTable (segments, segOff, dataBytes, table, gDmaLimit);
      if (!prdCounts[c]) {
        for (unsigned j = 0; j < numCmds; ++j) {
          gAsyncStoreReqs[slotIdx[j]].cb = nullptr;
          gAsyncStoreReqs[slotIdx[j]].ctx = nullptr;
          hostSlotGive (ufsSlot (slotIdx[j]), true);
        }
        return -1;
      }
      req.prds = prdCounts[c];
      if (write) hostDmaCleanPhysTable (table, prdCounts[c]);
      else hostDmaCivacPhysTable (table, prdCounts[c]);
      status = hostPrepareTransfer (slot, dir, dataBytes, kUfsScsiTimeoutUs, &deadline, &ocs, nullptr, prdCounts[c], nullptr, true, true);
    }
    if (status != kIOReturnSuccess) {
      for (unsigned j = 0; j < numCmds; ++j) {
        gAsyncStoreReqs[slotIdx[j]].cb = nullptr;
        gAsyncStoreReqs[slotIdx[j]].ctx = nullptr;
        hostSlotGive (ufsSlot (slotIdx[j]), true);
      }
      return status == kIOReturnUnsupported ? -1 : 0;
    }
    items[c] = { slot.index, slot.entry, deadline, false, hostStoreAsyncComplete, &req };
    doneBlocks += n;
  }

  for (unsigned c = 0; c < numCmds; ++c) hostCpuQosBegin ();
  if (!hostAsyncSubmitBatch (items, numCmds)) {
    for (unsigned c = 0; c < numCmds; ++c) {
      hostCpuQosEnd ();
      gAsyncStoreReqs[slotIdx[c]].cb = nullptr;
      gAsyncStoreReqs[slotIdx[c]].ctx = nullptr;
      hostSlotGive (ufsSlot (slotIdx[c]), true);
    }
    return (!hostInterruptMode () && !gHost.poisoned && !hostAsyncPoisoned ()) ? -1 : 0;
  }
  for (unsigned c = 0; c < numCmds; ++c) hostPerfDepth (1);
  return static_cast<int> (numCmds);
}

// UNMAP (RootUnmap.h) of 1..kUfsUnmapMaxBatchDescs descriptors on LUN 0; hostPrepareTransfer confines every descriptor
// to the store window's page area. Timeout matches Linux sd.c (SD_TIMEOUT, 30 s).
static constexpr uint32_t kUnmapTimeoutUs = 30000000;
static IOReturn hostUnmapMulti4k (const UfsUnmapDesc *descs, unsigned count, uint32_t *scsi, uint32_t *outSense = nullptr)
{
  *scsi = 0xffff;
  if (outSense) *outSense = 0;
#if !NATIVE_UFS_DATA_WRITES
  (void) descs; (void) count;
  return kIOReturnNotWritable;
#else
  if (!gHost.ready || !descs || !count || count > kUfsUnmapMaxBatchDescs) return kIOReturnBadArgument;
  bool pooled;
  const UfsSlot slot = hostSlotTake (&pooled);
  gSlotDiag[slot.index].lba = descs[0].lba;
  uint8_t cdb[10];
  const uint32_t listBytes = ufsUnmapCommandMulti (cdb, slot.data, descs, count);
  IOReturn status;
  bool cmdLive = false;
  for (unsigned attempt = 0;; ++attempt) {
    status = hostScsiDir (slot, 0, cdb, 10, 1, listBytes, kUnmapTimeoutUs, scsi, nullptr, 0, nullptr, false, &cmdLive, nullptr, outSense);
    if (cmdLive || !hostRetryable (status, *scsi, attempt)) break;
  }
  hostSlotGive (slot, pooled, cmdLive);
  return status;
#endif
}

static IOReturn hostUnmap4k (uint64_t lba, uint32_t blocks, uint32_t *scsi, uint32_t *outSense = nullptr)
{
  if (!blocks) {
    if (scsi) *scsi = 0xffff;
    if (outSense) *outSense = 0;
    return kIOReturnBadArgument;
  }
  const UfsUnmapDesc desc = { lba, blocks };
  return hostUnmapMulti4k (&desc, 1, scsi, outSense);
}

#if NATIVE_UFS_DATA_WRITES   // only native_ufs_store_unmap_open's probe uses it
// A command that reads at most `bytes` (a multiple of 4, at most kDataMax) into dst on a pooled slot, taking a short answer:
// *got the bytes received. For the run-time probes (READ CAPACITY(16), INQUIRY); BUSY is retried as for reads.
static IOReturn hostScsiReadShort (uint8_t lun, const uint8_t *cdb, unsigned cdbLength, uint32_t bytes, void *dst, uint32_t *got,
                                   uint32_t *scsi)
{
  *got = 0;
  *scsi = 0xffff;
  if (!gHost.ready || !dst || !bytes || bytes > kDataMax || (bytes & 3)) return kIOReturnBadArgument;
  bool pooled;
  const UfsSlot slot = hostSlotTake (&pooled);
  IOReturn status;
  bool cmdLive = false;
  for (unsigned attempt = 0;; ++attempt) {
    status = hostScsiDir (slot, lun, cdb, cdbLength, 2, bytes, 1000000, scsi, nullptr, 0, nullptr, false, &cmdLive, got);
    if (cmdLive || !hostRetryable (status, *scsi, attempt)) break;
  }
  if (status == kIOReturnSuccess) memcpy (dst, slot.data, *got);
  else *got = 0;
  hostSlotGive (slot, pooled, cmdLive);
  return status;
}
#endif

// Ported from UniXNU/ShengUfs PR #18 (e4bff38, huanmeng):
// Stop the queue, let `setUp` swap what it uses (request list, SMMU CBAR), start it again and prove it with a NOP.
// Bring-up only (single-threaded, polled, after coherence probe). Clears any stuck doorbell via UTRLCLR (0 clears a bit)
// and acknowledges IS; keeps host quarantined unless every step and the NOP succeed.
template <class SetUp>
static bool hostRestartQueue (const char **why, SetUp setUp)
{
  gHost.ready = false;
  gHost.poisoned = true;
  if (!hostCommandCanTouchMmio ()) {
    recordTransport (kIOReturnNotReady, 15);
    *why = "controller clocks off";
    return false;
  }
  const uint32_t stuck = read32 (gHost.hc, 0x58);
  if (stuck) {
    hostWrite (0x5c, ~stuck);
    if (!hostWaitRegister (0x58, 0xffffffffU, 0)) {
      recordTransport (kIOReturnTimeout, 15);
      *why = "request list clear";
      return false;
    }
  }
  hostWrite (0x20, read32 (gHost.hc, 0x20));
  __atomic_store_n (&gPolledOutstanding, 0U, __ATOMIC_RELEASE);
  if (!hostStopQueue (why)) return false;
  setUp ();
  if (!hostStartQueue (why)) return false;
  gHost.poisoned = false;
  gHost.ready = true;
  if (hostNop () != kIOReturnSuccess) {
    gHost.ready = false;
    gHost.poisoned = true;
    *why = "NOP OUT after a queue restart";
    return false;
  }
  return true;
}

// Ported from UniXNU/ShengUfs PR #18 (e4bff38, huanmeng):
// Prove that the controller's DMA snoops CPU caches: read LBA 1 three times into a page (`probe`, one 4 KiB page at `phys`)
// whose cache lines the CPU has just dirtied, keeping UTRD/UCD cache maintenance active (gUfsProbing = true) while skipping
// only data-buffer maintenance. Returns true iff all 3 rounds match `ref` without fault or poisoning.
// On a non-snooping cold boot, the probe commands still reach the controller cleanly and return false WITHOUT quarantining gHost.
template <class Faulted>
static bool hostProbeSnoop (uint8_t *probe, uint64_t phys, const uint8_t *ref, Faulted faulted)
{
  const uint8_t fills[3] = { 0x5A, 0xA5, 0x3C };
  bool ok = true;
  const bool prevCoherent = gCoherentDma;
  gCoherentDma = false;
  gUfsProbing = true;
  for (unsigned r = 0; ok && r < 3; ++r) {
    memset (probe, fills[r], kUfsDmaGranule);
    ufsDmaWmb ();
    const UfsPrd prd = { phys, kUfsDmaGranule };
    bool pooled = false;
    const UfsSlot slot = hostSlotTake (&pooled);
    const uint8_t cdb[10] = { 0x28, 0, 0, 0, 0, 1, 0, 0, 1, 0 };
    uint32_t scsi = 0;
    bool cmdLive = false;
    const IOReturn st = hostScsiDir (slot, 0, cdb, 10, 2U, kUfsDmaGranule, 1000000U, &scsi, &prd, 1U, probe, false, &cmdLive);
    hostSlotGive (slot, pooled, cmdLive);
    if (cmdLive || st != kIOReturnSuccess || scsi != 0 || faulted () || memcmp (probe, ref, kUfsDmaGranule) != 0) ok = false;
  }
  gUfsProbing = false;
  if (!ok) cacheCivac (probe, kUfsDmaGranule);
  gCoherentDma = ok && prevCoherent && !gHost.poisoned;
  return gCoherentDma;
}
