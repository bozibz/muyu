// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro @ 2438556c77c90c22c7b76e57eb8b40c44b35f1af, package/NativeUfs/TransferPoll.h
// leozhang, 2026-11-18: video: dispose output surface references without stopping the task client
// Single-slot completion policy. Port supplies ordered MMIO, invalidate-only
// descriptor reads, a monotonic deadline and bounded pacing. No resubmission.
enum class UfsTransferEnd { Completed, Fatal, Timeout };
struct UfsTransferPoll {
  uint32_t polls = 0, doorbellSeen = 0, interruptSeen = 0, ocs = 15;
};
static constexpr uint32_t kUfsFatalStatus = 0x71880U;
static constexpr uint32_t kUfsHibern8Status = 0x60U;  // UFSHCD_UIC_HIBERN8_MASK: UHXS (bit 5) | UHES (bit 6)

// Linux drivers/ufs/core/ufshcd.c (ufshcd_is_auto_hibern8_error / ufshcd_is_saved_err_fatal):
// With Auto-Hibern8 active and no manual DME_HIBERNATE_ENTER/EXIT UIC command running,
// IS.UHES / IS.UHXS only assert on an autonomous Hibern8 failure and are fatal.
static constexpr uint32_t ufsFatalStatusMask (bool autoHibern8, bool manualHibern8)
{
  return kUfsFatalStatus | ((autoHibern8 && !manualHibern8) ? kUfsHibern8Status : 0U);
}

template <class Port>
static UfsTransferEnd pollUfsTransfer(Port &port, UfsTransferPoll &state, uint32_t fatalMask = kUfsFatalStatus)
{
  for (;;) {
    ++state.polls;
    uint32_t doorbell = port.doorbell();
    state.doorbellSeen |= doorbell;
    state.interruptSeen |= port.interrupt();
    if (state.interruptSeen & fatalMask) return UfsTransferEnd::Fatal;
    if (!(doorbell & 1)) {
      state.ocs = port.completedOcs();
      // A zero doorbell alone does not prove that this command was accepted.
      // Also allow a completion so fast that software never observes DB=1.
      if (state.ocs != 15) return UfsTransferEnd::Completed;
    }
    if (port.expired()) return UfsTransferEnd::Timeout;
    port.delay();
  }
}
