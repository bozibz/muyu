// SPDX-License-Identifier: BSD-2-Clause-Patent
// Freestanding SM8635 (muyu) UFS interconnect bandwidth voting helper.
//
// Bandwidth tiers are decoded from the archived SM8635 (muyu) live Android FDT
// ufshc_mem: ufshc@1d84000 `qcom,ufs-bus-bw,vectors-KBps` (path0 = ufs-ddr avg KB/s,
// peak=0 in DT) and match Linux ufs-qcom.c (HS-G5 L2 = 5,836,800 KB/s):
//   MIN         :         0 KB/s
//   HS_RA_G1_L1 :   127,796 KB/s    HS_RB_G1_L1 :   149,422 KB/s
//   HS_RA_G1_L2 :   255,591 KB/s    HS_RB_G1_L2 :   298,189 KB/s
//   HS_RA_G2_L1 :   255,591 KB/s    HS_RB_G2_L1 :   298,189 KB/s
//   HS_RA_G2_L2 :   511,181 KB/s    HS_RB_G2_L2 :   596,378 KB/s
//   HS_R{A,B}_G3: 1,492,582 KB/s    (L1 and L2 identical in FDT)
//   HS_R{A,B}_G4: 2,915,200 KB/s    (L1 and L2 identical in FDT)
//   HS_R{A,B}_G5: 5,836,800 KB/s    (L2; L1 not listed -> conservatively capped to G4)
//   MAX         : 7,643,136 KB/s
//
// Hardware gap note: live MuyuThermal MC0/SH0 unit scaling, runtime negotiated HS gear
// (with native-ufs-gear5=0 vs =1), and LLCC (llcc_needed=false vs vendor cpu-ufs path)
// 待对照 muyu 实时 FDT/厂商模块核实.
#pragma once

#include <stdint.h>

#include "../../common/power/MuyuBusArbiter.h"
#include "UfsLinkPolicy.h"

namespace ufs_bus {

static constexpr uint64_t kHsG1L1RaKbps = 127796ull;
static constexpr uint64_t kHsG1L1RbKbps = 149422ull;
static constexpr uint64_t kHsG1L2RaKbps = 255591ull;
static constexpr uint64_t kHsG1L2RbKbps = 298189ull;
static constexpr uint64_t kHsG2L1RaKbps = 255591ull;
static constexpr uint64_t kHsG2L1RbKbps = 298189ull;
static constexpr uint64_t kHsG2L2RaKbps = 511181ull;
static constexpr uint64_t kHsG2L2RbKbps = 596378ull;
static constexpr uint64_t kHsG3Kbps     = 1492582ull;
static constexpr uint64_t kHsG4Kbps     = 2915200ull;
static constexpr uint64_t kHsG5L2Kbps   = 5836800ull;
static constexpr uint64_t kMaxKbps      = 7643136ull;

// Conservative safe default prior to link probe (or if gear cannot be verified): HS-G4.
static constexpr uint64_t kDefaultKbps  = kHsG4Kbps;

static inline uint64_t ddrKbpsForLink (const ufs_link::UfsLinkState &link)
{
  uint32_t gear = 0u;
  if ((link.validMask & ufs_link::kValidTxGear) && link.txGear > gear) gear = link.txGear;
  if ((link.validMask & ufs_link::kValidRxGear) && link.rxGear > gear) gear = link.rxGear;
  if (gear == 0u) return kDefaultKbps;

  uint32_t lanes = 0u;
  if ((link.validMask & ufs_link::kValidTxActive) && link.txActiveLanes > lanes) lanes = link.txActiveLanes;
  if ((link.validMask & ufs_link::kValidRxActive) && link.rxActiveLanes > lanes) lanes = link.rxActiveLanes;
  if (lanes == 0u) lanes = 2u;

  const bool rateB = ((link.validMask & ufs_link::kValidHsSeries) != 0u) &&
                     (link.hsSeries == ufs_link::kHsSeriesB);

  if (gear >= 5u) return lanes == 1u ? kHsG4Kbps : kHsG5L2Kbps;
  if (gear == 4u) return kHsG4Kbps;
  if (gear == 3u) return kHsG3Kbps;
  if (gear == 2u) {
    if (lanes == 1u) return rateB ? kHsG2L1RbKbps : kHsG2L1RaKbps;
    return rateB ? kHsG2L2RbKbps : kHsG2L2RaKbps;
  }
  if (lanes == 1u) return rateB ? kHsG1L1RbKbps : kHsG1L1RaKbps;
  return rateB ? kHsG1L2RbKbps : kHsG1L2RaKbps;
}

static inline uint64_t clampOverrideKbps (uint32_t overrideKbps, const ufs_link::UfsLinkState &link)
{
  if (overrideKbps == 0u) return ddrKbpsForLink (link);
  return static_cast<uint64_t> (overrideKbps) > kMaxKbps ? kMaxKbps : static_cast<uint64_t> (overrideKbps);
}

struct VoteState {
  bool enabled = true;
  uint64_t activeKbps = kDefaultKbps;
  uint32_t desired = 0u;       // 1 = active vote, 0 = released to 0
  uint32_t sent = 0u;          // last successfully delivered state
  uint32_t forceRelease = 0u;  // set on quiesce/suspend to bypass cooldown & guarantee 0
  uint32_t sending = 0u;       // serialized sender flag (lock-free drain loop)
  uint64_t lastSentKbps = 0ull;
  uint64_t lastFailTick = 0ull;
  uint64_t votesUp = 0ull;
  uint64_t votesDown = 0ull;
  uint64_t sendErrors = 0ull;
};

// Synchronizes MUYU_BUS_CLIENT_UFS with `active` outside any spinlock.
// Port:
//   uint64_t now();
//   uint64_t retryCooldownTicks();
//   bool sendVote(uint32_t client, uint64_t avgKbps, uint64_t peakKbps, bool llccNeeded, bool active);
//
// Guarantees:
//   - Zero IPC/lock contention on steady-state fast path (already active or already idle).
//   - Serialized transitions with drain loop so concurrent begin/end never lose a release to 0.
//   - `force = true` with `active = false` bypasses retry cooldown and always emits a 0 release.
template <class Port>
static inline void sync (Port &port, VoteState &st, bool active, bool force = false)
{
  const bool enabled = __atomic_load_n (&st.enabled, __ATOMIC_ACQUIRE);
  const uint64_t cfgKbps = __atomic_load_n (&st.activeKbps, __ATOMIC_RELAXED);
  const uint32_t want = (enabled && active && cfgKbps != 0ull) ? 1u : 0u;

  __atomic_store_n (&st.desired, want, __ATOMIC_SEQ_CST);
  if (force && want == 0u) {
    __atomic_store_n (&st.forceRelease, 1u, __ATOMIC_SEQ_CST);
  } else {
    // Fast path: already in the desired state with matching bandwidth.
    const uint32_t curSent = __atomic_load_n (&st.sent, __ATOMIC_ACQUIRE);
    if (curSent == want && (want == 0u || __atomic_load_n (&st.lastSentKbps, __ATOMIC_RELAXED) == cfgKbps) &&
        __atomic_load_n (&st.forceRelease, __ATOMIC_RELAXED) == 0u) {
      return;
    }
  }

  for (;;) {
    if (__atomic_exchange_n (&st.sending, 1u, __ATOMIC_ACQ_REL) != 0u) {
      return;  // Active sender will re-check desired/forceRelease before exiting.
    }
    bool hadFail = false;
    for (;;) {
      const uint32_t d = __atomic_load_n (&st.desired, __ATOMIC_SEQ_CST);
      const uint32_t s = __atomic_load_n (&st.sent, __ATOMIC_ACQUIRE);
      const uint32_t f = __atomic_exchange_n (&st.forceRelease, 0u, __ATOMIC_SEQ_CST);
      const uint64_t targetKbps = d ? __atomic_load_n (&st.activeKbps, __ATOMIC_RELAXED) : 0ull;
      const uint64_t prevKbps = __atomic_load_n (&st.lastSentKbps, __ATOMIC_RELAXED);
      if (d == s && (d == 0u || targetKbps == prevKbps) && f == 0u) {
        break;
      }
      const uint64_t now = port.now ();
      if (f == 0u && st.lastFailTick != 0ull) {
        const uint64_t cool = port.retryCooldownTicks ();
        if (now >= st.lastFailTick && (now - st.lastFailTick) < cool) {
          hadFail = true;
          break;
        }
      }
      const bool isUp = (d != 0u) && (targetKbps != 0ull);
      // llcc_needed=false: UFS DMA traverses ufs-ddr (MC0); matches existing arbiter tests.
      const bool ok = port.sendVote (MUYU_BUS_CLIENT_UFS, targetKbps, targetKbps, false, isUp);
      if (ok) {
        __atomic_store_n (&st.lastSentKbps, targetKbps, __ATOMIC_RELAXED);
        __atomic_store_n (&st.sent, isUp ? 1u : 0u, __ATOMIC_RELEASE);
        st.lastFailTick = 0ull;
        if (isUp) __atomic_fetch_add (&st.votesUp, 1ull, __ATOMIC_RELAXED);
        else __atomic_fetch_add (&st.votesDown, 1ull, __ATOMIC_RELAXED);
      } else {
        st.lastFailTick = now ? now : 1ull;
        __atomic_fetch_add (&st.sendErrors, 1ull, __ATOMIC_RELAXED);
        hadFail = true;
        break;
      }
    }
    __atomic_store_n (&st.sending, 0u, __ATOMIC_SEQ_CST);

    const uint32_t dAfter = __atomic_load_n (&st.desired, __ATOMIC_SEQ_CST);
    const uint32_t sAfter = __atomic_load_n (&st.sent, __ATOMIC_SEQ_CST);
    const uint32_t fAfter = __atomic_load_n (&st.forceRelease, __ATOMIC_SEQ_CST);
    if (fAfter != 0u) continue;
    if (dAfter == sAfter || hadFail) return;
  }
}

}  // namespace ufs_bus

// Freestanding SM8635 (muyu) UFS CPU iowait boost client state machine.
// Mirrors ufs_bus::sync() lock-free drain-loop + cooldown + forceRelease guarantees
// for MuyuThermal's "muyu-storage-boost" platform function.
namespace ufs_cpu_boost {

struct BoostState {
  bool enabled = true;
  uint32_t desired = 0u;       // 1 = boost engaged, 0 = released
  uint32_t sent = 0u;          // last successfully delivered state
  uint32_t forceRelease = 0u;  // bypass cooldown on quiesce/suspend/stop
  uint32_t sending = 0u;       // serialized sender flag (lock-free drain loop)
  uint64_t lastSentTick = 0ull;
  uint64_t lastFailTick = 0ull;
  uint64_t boostsUp = 0ull;
  uint64_t boostsDown = 0ull;
  uint64_t refreshes = 0ull;
  uint64_t sendErrors = 0ull;
};

// Port:
//   uint64_t now();
//   uint64_t retryCooldownTicks();
//   uint64_t refreshIntervalTicks();  // 0 disables periodic lease refresh
//   bool sendBoost(bool active);
template <class Port>
static inline void sync (Port &port, BoostState &st, bool active, bool force = false)
{
  const bool enabled = __atomic_load_n (&st.enabled, __ATOMIC_ACQUIRE);
  const uint32_t want = (enabled && active) ? 1u : 0u;

  __atomic_store_n (&st.desired, want, __ATOMIC_SEQ_CST);
  if (force && want == 0u) {
    __atomic_store_n (&st.forceRelease, 1u, __ATOMIC_SEQ_CST);
  } else {
    const uint32_t curSent = __atomic_load_n (&st.sent, __ATOMIC_ACQUIRE);
    if (curSent == want && __atomic_load_n (&st.forceRelease, __ATOMIC_RELAXED) == 0u) {
      if (want == 0u) return;
      const uint64_t refresh = port.refreshIntervalTicks ();
      const uint64_t last = __atomic_load_n (&st.lastSentTick, __ATOMIC_RELAXED);
      const uint64_t now = port.now ();
      if (refresh == 0ull || (now >= last && (now - last) < refresh)) return;
    }
  }

  for (;;) {
    if (__atomic_exchange_n (&st.sending, 1u, __ATOMIC_ACQ_REL) != 0u) {
      return;
    }
    bool hadFail = false;
    for (;;) {
      const uint32_t d = __atomic_load_n (&st.desired, __ATOMIC_SEQ_CST);
      const uint32_t s = __atomic_load_n (&st.sent, __ATOMIC_ACQUIRE);
      const uint32_t f = __atomic_exchange_n (&st.forceRelease, 0u, __ATOMIC_SEQ_CST);
      const uint64_t now = port.now ();
      const uint64_t refresh = port.refreshIntervalTicks ();
      const uint64_t last = __atomic_load_n (&st.lastSentTick, __ATOMIC_RELAXED);
      const bool needRefresh = (d != 0u && s != 0u && refresh != 0ull && now >= last && (now - last) >= refresh);
      if (d == s && f == 0u && !needRefresh) {
        break;
      }
      const uint64_t failTick = __atomic_load_n (&st.lastFailTick, __ATOMIC_RELAXED);
      if (f == 0u && failTick != 0ull) {
        const uint64_t cool = port.retryCooldownTicks ();
        if (now >= failTick && (now - failTick) < cool) {
          hadFail = true;
          break;
        }
      }
      const bool isUp = (d != 0u);
      const bool ok = port.sendBoost (isUp);
      if (ok) {
        __atomic_store_n (&st.lastSentTick, now ? now : 1ull, __ATOMIC_RELAXED);
        __atomic_store_n (&st.sent, isUp ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n (&st.lastFailTick, 0ull, __ATOMIC_RELAXED);
        if (isUp) {
          if (needRefresh) __atomic_fetch_add (&st.refreshes, 1ull, __ATOMIC_RELAXED);
          else __atomic_fetch_add (&st.boostsUp, 1ull, __ATOMIC_RELAXED);
        } else {
          __atomic_fetch_add (&st.boostsDown, 1ull, __ATOMIC_RELAXED);
        }
      } else {
        __atomic_store_n (&st.lastFailTick, now ? now : 1ull, __ATOMIC_RELAXED);
        __atomic_fetch_add (&st.sendErrors, 1ull, __ATOMIC_RELAXED);
        hadFail = true;
        break;
      }
    }
    __atomic_store_n (&st.sending, 0u, __ATOMIC_SEQ_CST);

    const uint32_t dAfter = __atomic_load_n (&st.desired, __ATOMIC_SEQ_CST);
    const uint32_t sAfter = __atomic_load_n (&st.sent, __ATOMIC_SEQ_CST);
    const uint32_t fAfter = __atomic_load_n (&st.forceRelease, __ATOMIC_SEQ_CST);
    if (fAfter != 0u) continue;
    if (dAfter == sAfter || hadFail) return;
  }
}

}  // namespace ufs_cpu_boost
