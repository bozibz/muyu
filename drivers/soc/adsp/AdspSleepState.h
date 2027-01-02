// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "MuyuAdspHw.h"
#include "QcomSmp2p.h"

namespace muyuadsp {

// OS4.0.4.0 smp2p_sleepstate.ko uses mask 0x1000 at probe and on both
// PM notifications. The IRQ in sleepstate_see is an independent event.
// Only the AP-owned entry is written. Serialize transitions and teardown
// with gStateLock, before the SMP2P mapping or the IPCC doorbell can go away.
struct AdspSleepState {
  static constexpr uint32_t kAwake = 1u << 12;
  int slot = -1;
  uint32_t sleeps = 0, wakes = 0, errors = 0;
  bool pending = false;

  // Only called for a freshly initialized local table, before PAS starts
  // the DSP. The existing startup doorbell advertises both entries.
  bool advertise(QcomSmp2p &link, uint32_t bytes)
  {
    if (slot >= 0 || bytes < QCOM_SMP2P_ITEM_BYTES || !validTable(link) ||
        link.out[3] != (QCOM_SMP2P_MAX_ENTRIES | 1u << 16) || localSlot(link, "master-kernel") != 0)
      return false;
    const int index = qcom_smp2p_add_entry(&link, "sleepstate");
    if (index < 0 || !qcom_smp2p_update(&link, index, kAwake, kAwake)) return false;
    slot = index;
    return true;
  }

  bool valid(const QcomSmp2p &link) const
  {
    return slot >= 0 && validTable(link) && localSlot(link, "sleepstate") == slot;
  }

  bool awake(const QcomSmp2p &link) const
  {
    return valid(link) && (qcom_smp2p_out_value(&link, slot) & kAwake);
  }

  // Return true exactly when the caller owes the DSP one doorbell. A
  // cancelled suspend takes the same post-resume path as a real wake.
  bool transition(QcomSmp2p &link, bool entering, bool ready)
  {
    if (entering == pending) return false;
    if (!valid(link) || (entering && !ready)) {
      ++errors;
      return false;
    }
    if (!qcom_smp2p_update(&link, slot, kAwake, entering ? 0 : kAwake)) {
      ++errors;
      pending = entering;  // still repair an unexpectedly clear bit on wake
      return false;
    }
    pending = entering;
    if ((qcom_smp2p_out_value(&link, slot) & kAwake) != (entering ? 0u : kAwake)) ++errors;
    if (entering) ++sleeps;
    else ++wakes;
    return true;
  }

 private:
  static bool validTable(const QcomSmp2p &link)
  {
    // View our own item from the DSP's perspective for header validation.
    return link.local_pid == 0 && link.remote_pid == MUYU_ADSP_REMOTE_PID &&
           !qcom_smp2p_check_in(link.out, link.remote_pid, link.local_pid);
  }

  static int localSlot(const QcomSmp2p &link, const char *name)
  {
    QcomSmp2p view = {};
    view.in = link.out;
    return qcom_smp2p_find_in(&view, name);
  }
};

}  // namespace muyuadsp
