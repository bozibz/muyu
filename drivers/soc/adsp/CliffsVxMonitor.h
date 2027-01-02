// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace muyuadsp {

// OS4.0.4.0 sys_pm_vx.ko, vx_suspend / vx_resume. The matching AOP
// also accepts RBSC (ELF file offsets 0x110ea..0x110fa, tag 0xaa).
// Both monitors return to the stock CXPC one-shot setting on wake.
// Mailbox consumption does not establish that the log is fresh.
struct CliffsVxMonitor {
  static constexpr uint32_t kBytes = 96;
  static constexpr char kMonitor[] = "{class: lpm_mon, type: cxpc, dur: 1000, flush: 5, ts_adj: 1}";
  static constexpr char kRbsc[] = "{class: lpm_mon, type: rbsc, dur: 1000, flush: 5, ts_adj: 1}";
  static constexpr char kOnce[] = "{class: lpm_mon, type: cxpc, dur: 1000, flush: 1, log_once: 1}";
  static_assert(sizeof(kMonitor) <= kBytes && sizeof(kRbsc) <= kBytes && sizeof(kOnce) <= kBytes,
                "cliffs monitor command size");

  bool enabled = false, pending = false, rbsc = false;
  uint32_t requests = 0, restores = 0, errors = 0;
  int enterRc = 0, exitRc = 0;

  // Called only on paired platform actions. On an uncertain start still
  // send the one-shot request when unwinding, including a sleep abort.
  template <class Send> void transition(bool entering, Send send)
  {
    if (!enabled || pending == entering || (entering && errors)) return;
    pending = entering;
    if (entering) {
      ++requests;
      enterRc = send(rbsc ? kRbsc : kMonitor, kBytes);
      if (enterRc) ++errors;
    } else {
      ++restores;
      exitRc = send(kOnce, kBytes);
      if (exitRc) ++errors;
    }
  }
};

}  // namespace muyuadsp
