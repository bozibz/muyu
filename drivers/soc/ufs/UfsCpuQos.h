// SPDX-License-Identifier: BSD-2-Clause-Patent
// CPU exit-latency QoS hold while UFS commands are in flight.
// Mirrors Linux ufs-qcom's dev_pm_qos vote: keeps CPUs in WFI while I/O is active so
// interrupt-driven completions do not pay deep idle exit latencies (ret 129 us, cl5 1983 us),
// then releases the hold after a short idle linger so idle power is preserved.
//
// Port:
//   uint64_t now();
//   uint64_t ticks(uint32_t us);
//   int hold(uint32_t limitUs);     // < 0 if unavailable
//   void release(int handle);
//   bool wanted();                  // true while interrupt-mode commands are active
//   void arm(uint64_t delayTicks);  // one-shot timer calling ufsCpuQosTimer
//   void cancel();                  // cancel armed timer (quiesce / suspend)
//   void lock();
//   void unlock();
#pragma once
#include <stdint.h>

static constexpr uint32_t kUfsCpuQosLimitUs = 44U;      // < ret's 129 us exit -> WFI only while active
static constexpr uint32_t kUfsCpuQosLingerUs = 10000U;  // 10 ms idle linger before releasing hold

struct UfsCpuQos {
  uint32_t limitUs = kUfsCpuQosLimitUs;
  uint32_t lingerUs = kUfsCpuQosLingerUs;
  uint32_t inflight = 0;
  uint64_t lastIdle = 0;
  int handle = -1;
  bool armed = false;
  bool quiesced = false;
  uint64_t holds = 0;
  uint64_t releases = 0;
  uint64_t heldTicks = 0;
  uint64_t since = 0;
};

template <class Port>
static inline void ufsCpuQosTakeLocked (Port &port, UfsCpuQos &q)
{
  if (q.quiesced || __atomic_load_n (&q.handle, __ATOMIC_SEQ_CST) >= 0 || !q.limitUs || !port.wanted ()) return;
  const int h = port.hold (q.limitUs);
  if (h < 0) return;
  __atomic_store_n (&q.handle, h, __ATOMIC_SEQ_CST);
  ++q.holds;
  q.since = port.now ();
}

template <class Port>
static inline void ufsCpuQosGiveLocked (Port &port, UfsCpuQos &q)
{
  const int h = __atomic_load_n (&q.handle, __ATOMIC_SEQ_CST);
  if (h < 0) return;
  __atomic_store_n (&q.handle, -1, __ATOMIC_SEQ_CST);
  port.release (h);
  ++q.releases;
  const uint64_t t = port.now ();
  if (t > q.since) q.heldTicks += t - q.since;
}

// Command entered flight (thread context). Fast path: one atomic add + one atomic load.
template <class Port>
static inline void ufsCpuQosBegin (Port &port, UfsCpuQos &q)
{
  __atomic_add_fetch (&q.inflight, 1U, __ATOMIC_SEQ_CST);
  if (__atomic_load_n (&q.handle, __ATOMIC_SEQ_CST) >= 0 || !__atomic_load_n (&q.limitUs, __ATOMIC_RELAXED)) return;
  port.lock ();
  if (__atomic_load_n (&q.inflight, __ATOMIC_SEQ_CST) > 0) ufsCpuQosTakeLocked (port, q);
  port.unlock ();
}

// Command left flight (thread context). Last one arms the one-shot linger timer.
template <class Port>
static inline void ufsCpuQosEnd (Port &port, UfsCpuQos &q)
{
  if (__atomic_sub_fetch (&q.inflight, 1U, __ATOMIC_SEQ_CST)) return;
  __atomic_store_n (&q.lastIdle, port.now (), __ATOMIC_SEQ_CST);
  if (__atomic_load_n (&q.handle, __ATOMIC_SEQ_CST) < 0) return;
  if (!__atomic_exchange_n (&q.armed, true, __ATOMIC_SEQ_CST)) port.arm (port.ticks (q.lingerUs));
}

// One-shot linger timer: release once idle for lingerUs, else re-arm for remaining window.
template <class Port>
static inline void ufsCpuQosTimer (Port &port, UfsCpuQos &q)
{
  uint64_t rearmDelay = 0;
  port.lock ();
  __atomic_store_n (&q.armed, false, __ATOMIC_SEQ_CST);
  const uint64_t now = port.now (), linger = port.ticks (q.lingerUs);
  if (__atomic_load_n (&q.handle, __ATOMIC_SEQ_CST) >= 0 && !__atomic_load_n (&q.inflight, __ATOMIC_SEQ_CST)) {
    const uint64_t idle = __atomic_load_n (&q.lastIdle, __ATOMIC_SEQ_CST);
    if (now >= idle && now - idle >= linger) {
      ufsCpuQosGiveLocked (port, q);
      if (!q.quiesced && __atomic_load_n (&q.inflight, __ATOMIC_SEQ_CST)) ufsCpuQosTakeLocked (port, q);
    } else {
      rearmDelay = (idle > now) ? linger : (idle + linger - now);
      __atomic_store_n (&q.armed, true, __ATOMIC_SEQ_CST);
    }
  }
  port.unlock ();
  if (rearmDelay) port.arm (rearmDelay);
}

// Release immediately and suppress new holds during system sleep.
template <class Port>
static inline void ufsCpuQosQuiesce (Port &port, UfsCpuQos &q)
{
  port.lock ();
  q.quiesced = true;
  __atomic_store_n (&q.armed, false, __ATOMIC_SEQ_CST);
  ufsCpuQosGiveLocked (port, q);
  port.unlock ();
  port.cancel ();
}

// Allow holds again after resume.
template <class Port>
static inline void ufsCpuQosResume (Port &port, UfsCpuQos &q)
{
  port.lock ();
  q.quiesced = false;
  if (__atomic_load_n (&q.inflight, __ATOMIC_SEQ_CST)) ufsCpuQosTakeLocked (port, q);
  port.unlock ();
}
