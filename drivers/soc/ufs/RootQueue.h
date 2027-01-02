// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro @ 2438556c77c90c22c7b76e57eb8b40c44b35f1af, package/NativeUfs/RootQueue.h
// leozhang, 2026-11-18: video: dispose output surface references without stopping the task client
// Root queue takeover; shared with the host fault-injection harness.
// UniXNU-piano: the SM8750 link handling (MCQ guard, auto-hibernate off, Hibern8 exit, no interrupt aggregation) is UniXNU-Odin3's
// (modules/Pagani/drivers/NativeUfs, BSD-2, blu-sharky); the request list address keeps ShengUfs b11de87's gUtrlPhys.
static bool hostWaitRegister (unsigned offset, uint32_t mask, uint32_t value, unsigned timeoutMs = 100)
{
  uint64_t deadline;
  clock_interval_to_deadline (timeoutMs, kMillisecondScale, &deadline);
  do {
    if ((read32 (gHost.hc, offset) & mask) == value) return true;
#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
    // Early boot has no scheduler wakeup guarantee for IODelay.
#if defined(__aarch64__)
    __asm__ volatile ("yield");
#endif
#else
    IODelay (10);
#endif
  } while (mach_absolute_time () < deadline);
  return false;
}

static bool hostStopQueue (const char **why)
{
  // A legacy UTRL cannot take over an active UFS 4.x MCQ engine.
  if ((read32 (gHost.hc, 0x00) & 0x40000000U) && (read32 (gHost.hc, 0x300) & 1)) {
    *why = "MCQ active; legacy takeover refused";
    return false;
  }
  // Confirm the firmware has no active transfer/task before changing its
  // request list or the storage stream's SMMU routing.
  if (!(read32 (gHost.hc, 0x34) & 1) || (read32 (gHost.hc, 0x30) & 0x0f) != 0x0f) {
    recordTransport (kIOReturnNotReady, 15);
    *why = "controller not ready for takeover";
    return false;
  }
  if (read32 (gHost.hc, 0x58) || read32 (gHost.hc, 0x78)) {
    recordTransport (kIOReturnBusy, 15);
    *why = "firmware request outstanding";
    return false;
  }
  if (read32 (gHost.hc, 0x20) & kUfsFatalStatus) {
    recordTransport (kIOReturnIOError, 15);
    *why = "firmware controller error";
    return false;
  }
  hostWrite (0x24, 0);
  hostWrite (0x60, 0);
  if (!hostWaitRegister (0x60, 1, 0)) {
    recordTransport (kIOReturnTimeout, 15);
    *why = "request list stop";
    return false;
  }
  return true;
}

// The request list's physical address: its own page when the port gave it one (RootTransportLayout.h), else region A's offset 0.
static uint64_t gUtrlPhys = 0;

#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
// UniXNU-piano: DME_HIBERNATE_ENTER (0x17, RootPower.h's system sleep) completes as DME_HIBERNATE_EXIT (0x18) does, with UHES (IS
// bit 6) where the exit has UHXS (bit 5), and the same HCS.UPMCRS = PWR_LOCAL check; 0x18 and DME_GET (0x01) are unchanged.
static bool hostLinkCommand (uint32_t command, uint32_t argument, const char **why, uint32_t *result = nullptr)
{
  ufsDiagStore (gRootDiagnostic.linkCommand, command);
  ufsDiagStore (gRootDiagnostic.linkResult, 0xffffffffU);
  uint32_t linkStatus = read32 (gHost.hc, 0x20);
  ufsDiagStore (gRootDiagnostic.linkStatus, linkStatus);
  if (!hostWaitRegister (0x30, 8, 8)) {
    recordTransport (kIOReturnTimeout, 15);
    *why = "UIC command not ready";
    return false;
  }
  const uint32_t linkBit = command == 0x18 ? 0x20 : command == 0x17 ? 0x40 : 0;
  const uint32_t completion = 0x400 | linkBit;
  // Suppress Auto-Hibern8 UHES/UHXS error handling while a manual DME_HIBERNATE_ENTER/EXIT UIC command owns those bits.
  struct ManualHibern8Guard {
    bool active;
    explicit ManualHibern8Guard (bool on) : active (on) { if (active) hostManualHibern8Notify (true); }
    ~ManualHibern8Guard () { if (active) hostManualHibern8Notify (false); }
  } manualGuard (linkBit != 0);
  hostWrite (0x20, completion); // Clear stale completion, preserving error bits.
  hostWrite (0x94, argument);
  hostWrite (0x98, 0);
  hostWrite (0x9c, 0);
  hostWrite (0x90, command);
  bool done = hostWaitRegister (0x20, 0x400, 0x400);
  const uint32_t linkResult = read32 (gHost.hc, 0x98) & 0xff;
  ufsDiagStore (gRootDiagnostic.linkResult, linkResult);
  // UHXS (UHES) may arrive after UCCS; allow the link transition its own bounded wait.
  if (done && !linkResult && linkBit &&
      !(read32 (gHost.hc, 0x20) & (kUfsFatalStatus | 4))) {
    done = hostWaitRegister (0x20, linkBit, linkBit, 500);
  }
  linkStatus = read32 (gHost.hc, 0x20);
  ufsDiagStore (gRootDiagnostic.linkStatus, linkStatus);
  if (result) *result = linkResult;
  if (!done || (!result && linkResult) || (linkStatus & (kUfsFatalStatus | 4)) ||
      (linkBit && ((read32 (gHost.hc, 0x30) >> 8) & 7) != 1)) {
    recordTransport (done ? kIOReturnIOError : kIOReturnTimeout, 15);
    // Clear any latched manual Hibern8 completion bit before ~ManualHibern8Guard() unmasks UHES/UHXS.
    if (linkBit) hostWrite (0x20, linkBit);
    *why = "UIC link command failed";
    return false;
  }
  hostWrite (0x20, completion);
  return true;
}

static bool hostWakeLink (const char **why)
{
  ufsDiagStore (gRootDiagnostic.stage, "link state");
  // Keep the link awake between the state query and the first transfer.
  const uint32_t linkAhit = read32 (gHost.hc, 0x18);
  ufsDiagStore (gRootDiagnostic.linkAhit, linkAhit);
  if (linkAhit) hostWrite (0x18, 0);
  if (read32 (gHost.hc, 0x18)) {
    recordTransport (kIOReturnIOError, 15);
    *why = "auto hibernation disable";
    return false;
  }
  // A local M-PHY state alone cannot establish that the peer is reachable.
  // Read PA_PWRMode at the peer before issuing the first NOP OUT.
  constexpr uint32_t peerAttribute = 0x1571U << 16;
  uint32_t result;
  if (!hostLinkCommand (0x03, peerAttribute, why, &result)) return false;
  if (!result) return true;
  rootStage ("Hibern8 exit");
  if (!hostLinkCommand (0x18, 0, why) || !hostLinkCommand (0x03, peerAttribute, why, &result)) return false;
  if (result) {
    *why = "peer silent after Hibern8 exit";
    return false;
  }
  return true;
}
#endif

static bool hostStartQueue (const char **why)
{
#if defined(NATIVE_UFS_SM8635) && NATIVE_UFS_SM8635
  if (!hostWakeLink (why)) return false;
  // Single-slot polling must not inherit firmware's completion aggregation policy.
  gRootDiagnostic.iacrBefore = read32 (gHost.hc, 0x4c);
  hostWrite (0x4c, 0);
  gRootDiagnostic.iacr = read32 (gHost.hc, 0x4c);
  if (gRootDiagnostic.iacr & 0x80000000U) {
    recordTransport (kIOReturnIOError, 15);
    *why = "interrupt aggregation disable";
    return false;
  }
#endif
  const uint64_t list = gUtrlPhys ? gUtrlPhys : gHost.phys;
  hostWrite (0x50, static_cast<uint32_t> (list));
  hostWrite (0x54, static_cast<uint32_t> (list >> 32));
  if (read32 (gHost.hc, 0x50) != uint32_t (list) ||
      read32 (gHost.hc, 0x54) != uint32_t (list >> 32)) {
    recordTransport (kIOReturnIOError, 15);
    *why = "request list address";
    return false;
  }
  gRootDiagnostic.isBefore = read32 (gHost.hc, 0x20);
  hostWrite (0x20, gRootDiagnostic.isBefore);
  hostWrite (0x60, 1);
  if (!hostWaitRegister (0x60, 1, 1) || !hostWaitRegister (0x30, 3, 3)) {
    recordTransport (kIOReturnTimeout, 15);
    *why = "request list ready";
    return false;
  }
  return true;
}
