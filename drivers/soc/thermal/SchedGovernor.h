// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: onepluspad-2pro-macos commit 9cf8c02 (drivers/soc/thermal/Governor.h)
//
// Scheduler-driven CPU demand governor for SM8635 (cliffs / muyu) 3-domain EPSS.
//
// The cores of a domain share one clock, so the domain must run fast enough
// for the most demanding task on any of its cores. Busy time per core over a
// sampling window loses a task that moves between cores: a thread that never
// stops running but hops between two cores leaves each of them partly idle,
// and the window says neither core needs the clock. The demand has to follow
// the task. The scheduler reports every context switch to the performance
// controller (sched_perfcontrol csw), with the thread's own controller state;
// from those on-core intervals each thread keeps a utilisation that travels
// with it, as Linux PELT does (kernel/sched/pelt.c): geometric decay with a
// 32 ms half-life, running time adds, waiting and sleeping time decays.
// In addition, each core maintains decaying per-CPU runqueue busy utilisation
// across multi-thread handoffs (effective_util = max(cpu_rq_util, thread_util))
// so rapid WindowServer / Metal / worker context switches do not reset core
// demand, plus a decaying interactive activity floor and 200 ms input boost
// to each domain's efficiency knee, strictly subordinate to MuyuThermal's
// thermal and power profile ceilings and SM8635 APC1 SRB=1 rules.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace muyu_thermal::governor {

constexpr unsigned kFracBits = 30;
constexpr uint64_t kOneFrac = uint64_t(1) << kFracBits;
constexpr uint32_t kUtilOne = 1u << 20;   // thread utilisation 1.0
constexpr uint32_t kSlotOne = 1u << 10;   // per-core snapshot 1.0

// erhai (SM8750) baseline interactive / input-boost constants (preserved for verbatim erhai unit tests).
constexpr uint32_t kInteractiveFloorKhz = 1689600;
constexpr uint32_t kInteractiveThreshold = 512;
constexpr uint32_t kInteractiveMax = 1024;
constexpr uint32_t kHandoffBoost = 384;
constexpr uint32_t kRapidWakeBoost = 256;
constexpr uint32_t kInputBoostFloorPerfKhz = 2400000;
constexpr uint32_t kInputBoostFloorPrimeKhz = 2438400;
constexpr uint32_t kInputBoostDurationMs = 200;

// SM8635 (cliffs) silicon-verified OPP bounds and interactive input-boost efficiency-knee defaults:
// - dom0 (E-A520, cpu 0..2, 15 OPPs, L_VAL 16..105): min=307.2 MHz, input boost=idx 9 (1478.4 MHz @ 704 mV, below +96 mV cliff), max=2016.0 MHz
// - dom1 (P-A720, cpu 3..6, 20 OPPs, L_VAL 20..146): min=384.0 MHz, input boost=idx 13 (2073.6 MHz @ 800 mV knee), max=2803.2 MHz
// - dom2 (Prime-X4, cpu 7,   18 OPPs, L_VAL 32..157): min=614.4 MHz, input boost=idx 12 (2304.0 MHz @ 800 mV knee), max=3014.4 MHz
// Interactive/background knees (APC1 SRB=1 safe):
// - dom0: idx 8 = 1344 MHz @ 676 mV (bg), idx 9 = 1478.4 MHz @ 704 mV (interactive knee)
// - dom1: idx 9 = 1593.6 MHz @ 704 mV (SRB=1 safe bg/handoff floor)
// - dom2: idx 6 = 1324.8 MHz @ 660 mV (bg), idx 8 = 1651.2 MHz @ 704 mV (handoff floor)
// Input-boost targets are strictly subordinate to thermal/power-profile ceilings (ds.maxLevel / thermalCapKhz)
// and are gated off when thermal band >= 1 or on low-power/low-battery profiles.
constexpr uint32_t kSm8635MinOppKhz[3] = {307200u, 384000u, 614400u};
constexpr uint32_t kSm8635MaxOppKhz[3] = {2016000u, 2803200u, 3014400u};
constexpr uint32_t kSm8635InputBoostKhz[3] = {1478400u, 2073600u, 2304000u};
constexpr uint32_t kSm8635InputBoostDurationMs = 200u;
constexpr uint32_t kSm8635InteractiveFloorKhz[3] = {1478400u, 1593600u, 1651200u};
constexpr uint32_t kSm8635BgSrbCapKhz[3] = {1344000u, 1593600u, 1324800u};

// Parse comma-separated "e,p,x" input-boost target frequencies in kHz.
// Each domain allows 0 (disables input-boost floor for that domain) or [minKhz[d], maxKhz[d]].
// Leaves `out` unmodified on parse or validation failure.
inline bool parseInputBoostKhz(const char *str, uint32_t out[3],
                               const uint32_t minKhz[3] = kSm8635MinOppKhz,
                               const uint32_t maxKhz[3] = kSm8635MaxOppKhz)
{
  if (!str || !out || !minKhz || !maxKhz) return false;
  auto isSpace = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  const char *p = str;
  while (isSpace(*p)) ++p;
  uint32_t parsed[3] = {};
  for (unsigned d = 0; d < 3u; ++d) {
    while (*p == ' ' || *p == '\t') ++p;
    if (*p < '0' || *p > '9') return false;
    uint64_t val = 0;
    while (*p >= '0' && *p <= '9') {
      val = val * 10ull + uint64_t(*p - '0');
      if (val > UINT32_MAX) return false;
      ++p;
    }
    if (val != 0ull && (val < uint64_t(minKhz[d]) || val > uint64_t(maxKhz[d])))
      return false;
    parsed[d] = uint32_t(val);
    while (*p == ' ' || *p == '\t') ++p;
    if (d < 2u) {
      if (*p != ',') return false;
      ++p;
    }
  }
  while (isSpace(*p)) ++p;
  if (*p != '\0') return false;
  for (unsigned d = 0; d < 3u; ++d)
    out[d] = parsed[d];
  return true;
}

// Format "e,p,x" input-boost target frequencies into `buf` without libc dependencies.
// Returns formatted length excluding NUL, or 0 if `buf` is null or too small.
inline size_t formatInputBoostKhz(const uint32_t vals[3], char *buf, size_t cap)
{
  if (!vals || !buf || cap == 0u) return 0u;
  size_t pos = 0u;
  for (unsigned d = 0; d < 3u; ++d) {
    if (d > 0u) {
      if (pos + 1u >= cap) {
        buf[0] = '\0';
        return 0u;
      }
      buf[pos++] = ',';
    }
    char rev[16];
    size_t r = 0u;
    uint32_t v = vals[d];
    if (v == 0u) {
      rev[r++] = '0';
    } else {
      while (v > 0u) {
        rev[r++] = char('0' + (v % 10u));
        v /= 10u;
      }
    }
    if (pos + r >= cap) {
      buf[0] = '\0';
      return 0u;
    }
    while (r > 0u)
      buf[pos++] = rev[--r];
  }
  buf[pos] = '\0';
  return pos;
}

constexpr uint32_t inputBoostTargetKhz(unsigned domain)
{
  return domain ? kInputBoostFloorPrimeKhz : kInputBoostFloorPerfKhz;
}

constexpr uint32_t sm8635InputBoostTargetKhz(unsigned domain)
{
  return domain < 3u ? kSm8635InputBoostKhz[domain] : kSm8635InputBoostKhz[2];
}

// macOS Low Power Mode's ceiling (erhai model helper).
constexpr uint32_t kLowPowerCapKhz = 2400000;

constexpr uint32_t effectiveCapKhz(uint32_t userCapKhz, bool lowPower)
{
  return lowPower && (!userCapKhz || userCapKhz > kLowPowerCapKhz) ? kLowPowerCapKhz : userCapKhz;
}

constexpr uint32_t effectiveTargetKhz(uint32_t thermalCapKhz, uint32_t utilFreqKhz, uint32_t interactiveFloorKhz)
{
  const uint32_t demand = utilFreqKhz > interactiveFloorKhz ? utilFreqKhz : interactiveFloorKhz;
  return (thermalCapKhz && demand > thermalCapKhz) ? thermalCapKhz : demand;
}

// 2^(-k/32), 2^(-k/1024) and 2^(-k/32768) in Q30, k = 0..31.
constexpr uint32_t kHalf32[32] = {
  1073741824, 1050733751, 1028218693, 1006186087, 984625594, 963527098, 942880699, 922676710,
  902905651, 883558244, 864625413, 846098274, 827968132, 810226483, 792865000, 775875538,
  759250125, 742980960, 727060411, 711481005, 696235434, 681316545, 666717336, 652430958,
  638450708, 624770026, 611382493, 598281827, 585461881, 572916640, 560640218, 548626854};
constexpr uint32_t kHalf1024[32] = {
  1073741824, 1073015252, 1072289173, 1071563584, 1070838486, 1070113879, 1069389763, 1068666136,
  1067942999, 1067220351, 1066498193, 1065776523, 1065055341, 1064334647, 1063614442, 1062894723,
  1062175491, 1061456746, 1060738488, 1060020715, 1059303428, 1058586627, 1057870310, 1057154479,
  1056439131, 1055724268, 1055009888, 1054295992, 1053582579, 1052869649, 1052157201, 1051445235};
constexpr uint32_t kHalf32768[32] = {
  1073741824, 1073719111, 1073696399, 1073673687, 1073650976, 1073628265, 1073605554, 1073582844,
  1073560135, 1073537426, 1073514718, 1073492010, 1073469302, 1073446595, 1073423888, 1073401182,
  1073378477, 1073355772, 1073333067, 1073310363, 1073287659, 1073264956, 1073242253, 1073219551,
  1073196849, 1073174148, 1073151447, 1073128747, 1073106047, 1073083348, 1073060649, 1073037950};

// What remains after dt of something that halves every halfLife (same units), in Q30.
inline uint64_t remains(uint64_t dt, uint64_t halfLife)
{
  if (!halfLife) return 0;
  uint64_t halvings = dt / halfLife;
  if (halvings >= kFracBits) return 0;
  uint64_t step = ((dt - halvings * halfLife) * 32768 + halfLife / 2) / halfLife;
  if (step >= 32768) { step = 0; ++halvings; }
  uint64_t f = kHalf32[step >> 10];
  f = (f * kHalf1024[(step >> 5) & 31] + kOneFrac / 2) >> kFracBits;
  f = (f * kHalf32768[step & 31] + kOneFrac / 2) >> kFracBits;
  return f >> halvings;
}

inline uint32_t grow(uint32_t util, uint32_t one, uint64_t f)
{
  return one - uint32_t((uint64_t(one - util) * f + kOneFrac / 2) >> kFracBits);
}
inline uint32_t fade(uint32_t util, uint64_t f)
{
  return uint32_t((uint64_t(util) * f + kOneFrac / 2) >> kFracBits);
}
inline uint32_t moveToward(uint32_t util, uint32_t target, uint64_t f)
{
  const uint64_t num = uint64_t(util) * f + uint64_t(target) * (kOneFrac - f) + kOneFrac / 2;
  return uint32_t(num >> kFracBits);
}

inline void ioBarrier()
{
#if defined(__aarch64__)
  __builtin_arm_dsb(0xf);
#else
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

constexpr unsigned kMaxLevels = 40;

struct Level {
  uint32_t key;        // LUT index for EPSS, or SCMI key
  uint32_t value;      // L_VAL or SCMI perf value
  uint32_t khz;
  uint32_t latencyUs;
};

struct Domain {
  char name[17];
  uint32_t attributes, rateLimitUs, sustainedKhz, sustainedLevel;
  bool indexing, canSet;
  uint8_t count;       // levels, slowest first
  Level levels[kMaxLevels];
  uint8_t sustained;
};

inline unsigned fastestAtMost(const Domain &d, uint32_t khz)
{
  unsigned found = 0;
  for (unsigned i = 0; i < d.count; ++i)
    if (d.levels[i].khz <= khz) found = i;
  return found;
}

inline unsigned slowestAtLeast(const Domain &d, uint32_t khz)
{
  for (unsigned i = 0; i < d.count; ++i)
    if (d.levels[i].khz >= khz) return i;
  return d.count ? d.count - 1 : 0;
}

// Generic fast-channel handle (used by erhai unit tests).
struct FastChannel {
  volatile uint32_t *chan = nullptr;
  uint32_t rateLimitUs = 0;
  bool ready() const { return chan != nullptr; }
};

inline bool levelSet(const FastChannel &fc, const Domain &d, unsigned index)
{
  if (!fc.ready() || index >= d.count) return false;
  *fc.chan = d.levels[index].key;
  ioBarrier();
  return true;
}

// SM8635 EPSS MMIO direct perf_state channel (per-domain or per-core slots, SRB=1 aware).
struct EpssChannel {
  volatile uint32_t *regs = nullptr;
  uint32_t perfStateOffset = 0x320u;
  unsigned slots = 1u;
  bool srb = false;
  uint32_t rateLimitUs = 0;

  bool ready() const { return regs != nullptr && slots > 0u; }
};

inline bool levelSet(const EpssChannel &ep, const Domain &d, unsigned index)
{
  if (!ep.ready() || index >= d.count) return false;
  const uint32_t key = d.levels[index].key;
  const unsigned baseWord = ep.perfStateOffset / 4u;
  for (unsigned i = 0; i < ep.slots; ++i)
    ep.regs[baseWord + i] = key;
  ioBarrier();
  return true;
}

// Hardware rate limit matching Linux drivers/cpufreq/scmi-cpufreq.c + drivers/cpufreq/cpufreq.c.
constexpr uint32_t kDefaultLatencyUs = 1000;
inline uint32_t rateLimitUs(const Domain &dom, uint32_t fcRateLimitUs = 0)
{
  if (fcRateLimitUs) return fcRateLimitUs;
  if (dom.rateLimitUs) return dom.rateLimitUs;
  const uint32_t latUs = (dom.count && dom.levels[dom.count - 1].latencyUs)
                             ? dom.levels[dom.count - 1].latencyUs
                             : kDefaultLatencyUs;
  const uint32_t delayUs = latUs + (latUs >> 1);
  return delayUs ? delayUs : kDefaultLatencyUs;
}

// Asymmetric schedutil rate limits (Linux kernel/sched/cpufreq_schedutil.c up/down_rate_limit_us):
// 500 us ramp-up keeps burst/touch response immediate while cutting churn;
// 5 ms ramp-down + 0 ms Balanced down-hold (relying on PELT 32 ms half-life and IdleDrop);
// opt-in Performance profile retains 16 ms down-hold (~2x 120 Hz frames) while still honoring IdleDrop.
constexpr uint32_t kMinUpRateLimitUs = 500;
constexpr uint32_t kDownRateLimitUs = 5000;
constexpr uint32_t kMinDownHoldUs = 0;       // Balanced default: no artificial hold before stepping down
constexpr uint32_t kPerfDownHoldUs = 16000;  // Opt-in Performance profile down-hold (~2x 120 Hz frames)
constexpr unsigned kWorkIntervalTypes = 16;

// XNU work_interval create_flags type nibble (EXPORT_HDRS/bsd/sys/work_interval.h).
constexpr uint32_t kWiTypeMask = 0xF0000000u;
constexpr uint32_t kWiTypeDefault = 0x0u << 28;
constexpr uint32_t kWiTypeCoreAudio = 0x1u << 28;
constexpr uint32_t kWiTypeCaRenderServer = 0x2u << 28;
constexpr uint32_t kWiTypeCaClient = 0x3u << 28;
constexpr uint32_t kWiTypeHidDelivery = 0x4u << 28;
constexpr uint32_t kWiTypeCoreMedia = 0x5u << 28;
constexpr uint32_t kWiTypeArKit = 0x6u << 28;
constexpr uint32_t kWiTypeFrameCompositor = 0x7u << 28;

// ---------------------------------------------------------------------------
// edge-frame-role: clean-room thread-role utilization clamp & colocation hint
// Reference mechanism: WALT pipeline/colocation + uclamp semantics (no GPL code copied).
// ---------------------------------------------------------------------------
enum class FrameRole : uint8_t {
  None = 0,
  Compositor = 1,   // WindowServer / CA_RENDER_SERVER / FRAME_COMPOSITOR
  CaRender = 2,     // CoreAnimation client render thread (CA_CLIENT)
  AppMain = 3,      // Foreground app main / interactive DEFAULT interval
  Background = 4,   // Utility / background / idle work
  Count = 5,
};

struct FrameRolePolicy {
  uint32_t uclampMin;     // kUtilOne units (clean-room minimum util floor)
  uint32_t uclampMax;     // kUtilOne units (clean-room maximum util cap)
  uint8_t preferredDom;   // preferred SM8635 domain (0=E, 1=P, 2=X4)
  uint32_t floorKhz[3];   // per-domain role frequency floor (0 = none)
};

// Default SM8635 role table (subordinate to thermalCapKhz and OPP ceiling).
constexpr FrameRolePolicy kFrameRolePolicies[unsigned(FrameRole::Count)] = {
  // None
  {0u, kUtilOne, 1u, {0u, 0u, 0u}},
  // Compositor (WindowServer / FRAME_COMPOSITOR): colocate P/X4, knee floor
  {kUtilOne / 2u, kUtilOne, 1u, {1344000u, 1593600u, 1651200u}},
  // CaRender (CA_CLIENT): moderate-high floor, prefer P
  {(kUtilOne * 3u) / 8u, kUtilOne, 1u, {1344000u, 1593600u, 1324800u}},
  // AppMain (foreground interactive): light floor, prefer P/X4
  {kUtilOne / 4u, kUtilOne, 1u, {0u, 1593600u, 1324800u}},
  // Background (utility/background/idle): cap at E-core knee, prefer E
  {0u, (kUtilOne * 3u) / 4u, 0u, {0u, 0u, 0u}},
};

inline FrameRole classifyFrameRole(uint32_t createFlags, uint32_t qosClass, bool isBgOrUtilClass)
{
  if (isBgOrUtilClass) return FrameRole::Background;
  const uint32_t type = createFlags & kWiTypeMask;
  if (type == kWiTypeCaRenderServer || type == kWiTypeFrameCompositor) return FrameRole::Compositor;
  if (type == kWiTypeCaClient || type == kWiTypeArKit) return FrameRole::CaRender;
  if (type == kWiTypeHidDelivery) return FrameRole::Compositor;
  if (type == kWiTypeCoreAudio || type == kWiTypeCoreMedia) return FrameRole::CaRender;
  // DEFAULT interval: classify interactive/user-initiated QoS (thread_qos_t >= 5 or QOS_CLASS >= 0x19) as AppMain.
  if (qosClass == 0x21u || qosClass == 0x19u || qosClass == 5u || qosClass == 6u) return FrameRole::AppMain;
  if (qosClass == 0x11u || qosClass == 0x09u || qosClass == 1u || qosClass == 2u || qosClass == 3u)
    return FrameRole::Background;
  return FrameRole::None;
}

inline uint32_t clampUtilByRole(uint32_t util, FrameRole role)
{
  const unsigned idx = unsigned(role) < unsigned(FrameRole::Count) ? unsigned(role) : 0u;
  const auto &pol = kFrameRolePolicies[idx];
  if (util < pol.uclampMin) return pol.uclampMin;
  if (util > pol.uclampMax) return pol.uclampMax;
  return util;
}

// Per-domain short-lease frame-role tracker (zero permanent boosts; expires after ~2 frames idle).
struct FrameRoleTracker {
  static constexpr unsigned kMaxDomains = 4;
  uint64_t leaseUntilAbs[kMaxDomains][unsigned(FrameRole::Count)]{};
  uint64_t leaseGrants = 0u;
  uint64_t leaseExpires = 0u;
  uint64_t floorHits = 0u;
  uint64_t roleNotify[unsigned(FrameRole::Count)]{};

  void resetLeases()
  {
    for (unsigned d = 0; d < kMaxDomains; ++d) {
      for (unsigned r = 0; r < unsigned(FrameRole::Count); ++r)
        __atomic_store_n(&leaseUntilAbs[d][r], 0ull, __ATOMIC_RELEASE);
    }
  }

  void noteRole(unsigned domain, FrameRole role, uint64_t now, uint64_t leaseDurationAbs, bool grantLease)
  {
    if (domain >= kMaxDomains) return;
    const unsigned r = unsigned(role) < unsigned(FrameRole::Count) ? unsigned(role) : 0u;
    __atomic_fetch_add(&roleNotify[r], 1ull, __ATOMIC_RELAXED);
    if (!grantLease || role == FrameRole::None || !leaseDurationAbs) return;
    if (role == FrameRole::Background) {
      // Background never holds a frequency-floor lease.
      return;
    }
    const uint64_t until = now + leaseDurationAbs;
    uint64_t prev = __atomic_load_n(&leaseUntilAbs[domain][r], __ATOMIC_RELAXED);
    if (!prev || now >= prev)
      __atomic_fetch_add(&leaseGrants, 1ull, __ATOMIC_RELAXED);
    while (until > prev &&
           !__atomic_compare_exchange_n(&leaseUntilAbs[domain][r], &prev, until, true,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
    }
  }

  void revokeRole(unsigned domain, FrameRole role)
  {
    if (domain >= kMaxDomains) return;
    const unsigned r = unsigned(role) < unsigned(FrameRole::Count) ? unsigned(role) : 0u;
    if (__atomic_exchange_n(&leaseUntilAbs[domain][r], 0ull, __ATOMIC_ACQ_REL) != 0ull)
      __atomic_fetch_add(&leaseExpires, 1ull, __ATOMIC_RELAXED);
  }

  uint32_t activeFloorKhz(unsigned domain, uint64_t now, uint32_t maxKhz, uint32_t thermalCapKhz = 0u)
  {
    if (domain >= kMaxDomains || domain >= 3u || !maxKhz) return 0u;
    uint32_t best = 0u;
    for (unsigned r = 1u; r < unsigned(FrameRole::Background); ++r) {
      const uint64_t until = __atomic_load_n(&leaseUntilAbs[domain][r], __ATOMIC_ACQUIRE);
      if (!until) continue;
      if (now >= until) {
        uint64_t expected = until;
        if (__atomic_compare_exchange_n(&leaseUntilAbs[domain][r], &expected, 0ull,
                                        false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
          __atomic_fetch_add(&leaseExpires, 1ull, __ATOMIC_RELAXED);
        }
        continue;
      }
      const uint32_t f = kFrameRolePolicies[r].floorKhz[domain];
      if (f > best) best = f;
    }
    if (!best) return 0u;
    const uint32_t cap = (thermalCapKhz && thermalCapKhz < maxKhz) ? thermalCapKhz : maxKhz;
    const uint32_t clamped = best > cap ? cap : best;
    __atomic_fetch_add(&floorHits, 1ull, __ATOMIC_RELAXED);
    return clamped;
  }

  uint8_t activeMask(unsigned domain, uint64_t now) const
  {
    if (domain >= kMaxDomains) return 0u;
    uint8_t mask = 0u;
    for (unsigned r = 1u; r < unsigned(FrameRole::Count); ++r) {
      const uint64_t until = __atomic_load_n(&leaseUntilAbs[domain][r], __ATOMIC_ACQUIRE);
      if (until && now < until) mask = uint8_t(mask | (1u << r));
    }
    return mask;
  }
};

// ---------------------------------------------------------------------------
// edge-three-pset (merged with PW2 Q3 background QoS pinned to E-cores):
// Clean-room 3-cluster capacity/energy placement across SM8635 E(3xA520),
// P(4xA720), and X4(1xX4) with single-counted thermal pressure feedback.
// Reference mechanism: EAS 3-cluster capacity/energy model + thermal pressure (no GPL code copied).
// ---------------------------------------------------------------------------
struct Sm8635ClusterModel {
  uint8_t clusterId;       // 0=E(3xA520), 1=P(4xA720), 2=X4(1xX4)
  uint8_t coreCount;       // 3, 4, 1
  uint32_t rawCapacity;    // IPC-normalized capacity at max non-turbo OPP (scale 0..1024)
  uint32_t energyWeight;   // relative dynamic energy weight per unit work (lower is more efficient)
};

constexpr Sm8635ClusterModel kSm8635Clusters[3] = {
  {0u, 3u, 360u, 1u},   // E-A520 (cpu 0..2)
  {1u, 4u, 760u, 3u},   // P-A720 (cpu 3..6)
  {2u, 1u, 1024u, 7u},  // Prime-X4 (cpu 7)
};

// Apply thermal/LMh clipping ONCE to avoid double-counting deliverable frequency loss.
inline uint32_t effectiveClusterCapacity(uint32_t rawCapacity, uint32_t deliverableKhz, uint32_t maxKhz)
{
  if (!rawCapacity || !maxKhz) return 0u;
  const uint32_t effKhz = (!deliverableKhz || deliverableKhz > maxKhz) ? maxKhz : deliverableKhz;
  return uint32_t((uint64_t(rawCapacity) * uint64_t(effKhz)) / uint64_t(maxKhz));
}

struct ClusterPlacementInput {
  uint32_t demandUtil = 0u;         // thread demand in kUtilOne units (0..kUtilOne)
  FrameRole role = FrameRole::None;
  bool bgOrUtilQos = false;         // true for PERFCONTROL_CLASS_IDLE / BACKGROUND / UTILITY
  bool edgeThreePset = false;       // machdep.muyu_edge_three_pset (merges PW2 Q3 E-core pin)
  bool pinBgToEcore = false;        // machdep.muyu_bg_qos_ecore_pin (standalone PW2 Q3)
  uint32_t deliverableKhz[3]{};     // thermal/LMh-limited deliverable kHz per cluster (0 = maxKhz)
  uint32_t maxKhz[3]{};             // max OPP kHz per cluster (0 = unthrottled full rawCapacity)
  uint32_t loadPermille[3]{};       // current per-cluster load (0..1000 per core avg)
};

struct ClusterPlacementDecision {
  uint8_t cluster = 1u;             // 0=E, 1=P, 2=X4
  uint8_t reason = 0u;              // 0=default, 1=bg-ecore-pin, 2=energy-fit, 3=thermal-shed, 4=earliest-finish
  bool bgPinnedToE = false;
  uint32_t effCap[3]{};             // single-counted thermal-adjusted capacity per cluster
};

inline ClusterPlacementDecision selectCluster(const ClusterPlacementInput &in)
{
  ClusterPlacementDecision out{};
  for (unsigned c = 0; c < 3u; ++c) {
    out.effCap[c] = (in.maxKhz[c] > 0u)
        ? effectiveClusterCapacity(kSm8635Clusters[c].rawCapacity, in.deliverableKhz[c], in.maxKhz[c])
        : kSm8635Clusters[c].rawCapacity;
  }

  // PW2 Q3 (also merged into edge-three-pset): strictly pin utility/background/idle QoS to E-cores (cluster 0).
  const bool pinBg = in.edgeThreePset || in.pinBgToEcore;
  if (pinBg && (in.bgOrUtilQos || in.role == FrameRole::Background)) {
    out.cluster = 0u;
    out.reason = 1u;
    out.bgPinnedToE = true;
    return out;
  }

  if (!in.edgeThreePset) {
    // Default legacy 2-class hint when edge-three-pset is OFF.
    out.cluster = (in.demandUtil > (kUtilOne / 2u)) ? 2u : 1u;
    out.reason = 0u;
    return out;
  }

  // Normalize demand (0..1024 scale) with role clamp when applicable.
  const uint32_t clamped = clampUtilByRole(in.demandUtil, in.role);
  const uint32_t needCap = uint32_t((uint64_t(clamped) * 1024ull) / uint64_t(kUtilOne));
  const bool x4Throttled = (out.effCap[2] < out.effCap[1]);

  // Energy-aware placement: pick lowest-energy cluster with effective capacity >= demand and headroom (<85% busy).
  // Reserve cluster 2 (X4) for heavy or deadline-critical work unless smaller clusters are saturated.
  unsigned bestEnergy = 0xFFFFFFFFu;
  int picked = -1;
  for (unsigned c = 0; c < 3u; ++c) {
    if (c == 0u && (in.role == FrameRole::Compositor || in.role == FrameRole::CaRender)) continue;
    if (out.effCap[c] < needCap) continue;
    if (in.loadPermille[c] >= 850u) continue;
    if (c == 2u && x4Throttled && out.effCap[1] >= needCap && in.loadPermille[1] < 900u) {
      // Thermal pressure feedback: avoid piling onto a thermally throttled single X4 core.
      continue;
    }
    if (kSm8635Clusters[c].energyWeight < bestEnergy) {
      bestEnergy = kSm8635Clusters[c].energyWeight;
      picked = int(c);
    }
  }
  if (picked >= 0) {
    out.cluster = uint8_t(picked);
    out.reason = (x4Throttled && picked == 1 && needCap > 360u) ? 3u : 2u;
    return out;
  }

  // Overload / thermal-pressure fallback: pick cluster with earliest estimated completion time
  // (proxy: lowest queue load scaled inversely by effective deliverable capacity).
  uint64_t bestScore = ~0ull;
  uint8_t bestCluster = x4Throttled ? 1u : 2u;
  for (unsigned c = 0; c < 3u; ++c) {
    if (!out.effCap[c]) continue;
    if (c == 0u && (in.role == FrameRole::Compositor || in.role == FrameRole::CaRender)) continue;
    const uint64_t queueFactor = uint64_t(in.loadPermille[c]) + 100ull;
    const uint64_t score = (queueFactor * 1024ull) / uint64_t(out.effCap[c]);
    if (score < bestScore) {
      bestScore = score;
      bestCluster = uint8_t(c);
    }
  }
  out.cluster = bestCluster;
  out.reason = (x4Throttled && bestCluster == 1u) ? 3u : 4u;
  return out;
}

struct ClusterPlacementStats {
  uint64_t bgEcorePins = 0u;
  uint64_t thermalSheds = 0u;
  uint64_t energyPicks = 0u;
  uint64_t overloadPicks = 0u;
  uint64_t clusterPicks[3]{};

  void record(const ClusterPlacementDecision &d)
  {
    if (d.cluster < 3u) __atomic_fetch_add(&clusterPicks[d.cluster], 1ull, __ATOMIC_RELAXED);
    if (d.bgPinnedToE) __atomic_fetch_add(&bgEcorePins, 1ull, __ATOMIC_RELAXED);
    if (d.reason == 3u) __atomic_fetch_add(&thermalSheds, 1ull, __ATOMIC_RELAXED);
    else if (d.reason == 2u) __atomic_fetch_add(&energyPicks, 1ull, __ATOMIC_RELAXED);
    else if (d.reason == 4u) __atomic_fetch_add(&overloadPicks, 1ull, __ATOMIC_RELAXED);
  }
};

// Frame-deadline DVFS helper (pure mechanism: required_freq = remaining_work / remaining_time_to_deadline).
// Reference mechanism: EDF / deadline-driven DVFS floor (no GPL code copied).
// Converts remaining work duration observed at refKhz into cycles, divides by remaining time to deadline
// (rounded up conservatively), clamps to maxKhz, and strictly honors thermalCapKhz.
inline uint32_t computeDeadlineFloorKhz(uint64_t remainingWorkAbs, uint64_t remainingTimeAbs,
                                        uint32_t refKhz, uint32_t maxKhz, uint32_t thermalCapKhz = 0)
{
  if (!remainingWorkAbs || !maxKhz) return 0u;
  const uint32_t cap = (thermalCapKhz && thermalCapKhz < maxKhz) ? thermalCapKhz : maxKhz;
  if (!remainingTimeAbs) return cap;
  const uint64_t baseKhz = refKhz ? refKhz : maxKhz;
  const __uint128_t num = __uint128_t(remainingWorkAbs) * __uint128_t(baseKhz);
  const __uint128_t den = __uint128_t(remainingTimeAbs);
  if (num >= __uint128_t(cap) * den) return cap;
  // Exact ceil(num / den) via binary search (avoids 128-bit division / ___udivti3 in kexts).
  uint32_t lo = 0u, hi = cap;
  while (lo < hi) {
    const uint32_t mid = lo + ((hi - lo) >> 1);
    if (__uint128_t(mid) * den >= num) hi = mid;
    else lo = mid + 1u;
  }
  return lo;
}

// Per-domain work-interval deadline state and lightweight CP1 telemetry counters.
// All fields are accessed atomically so work_interval_notify (no locks) and csw fast-switch stay race-free.
struct DomainDeadline {
  uint64_t startAbs = 0;       // start timestamp of current/predicted interval
  uint64_t deadlineAbs = 0;    // deadline timestamp of current/predicted interval
  uint64_t workEstAbs = 0;     // EWMA of completed interval duration in abs time units
  uint32_t workRefKhz = 0;     // domain frequency at which workEstAbs was sampled
  uint32_t lastCreateFlags = 0;
  uint64_t notifyCount = 0;
  uint64_t lateCount = 0;
  uint64_t overrunCount = 0;
  uint64_t floorHits = 0;
  uint64_t typeNotify[kWorkIntervalTypes]{};
  uint64_t typeLate[kWorkIntervalTypes]{};
};

inline uint32_t upRateLimitUs(const Domain &dom, uint32_t fcRateLimitUs = 0)
{
  const uint32_t hw = rateLimitUs(dom, fcRateLimitUs);
  return hw > kMinUpRateLimitUs ? hw : kMinUpRateLimitUs;
}

inline uint32_t downRateLimitUs(const Domain &dom, uint32_t fcRateLimitUs = 0)
{
  const uint32_t hw = rateLimitUs(dom, fcRateLimitUs);
  return hw > kDownRateLimitUs ? hw : kDownRateLimitUs;
}

// ThreadLoad::flags bits (ported from S8E PianoThermal Schedutil.h).
constexpr uint32_t kThreadFlagBackground = 1u << 0;

// Kept in the thread's perfcontrol state (<= 64 B); only the core switching the thread touches it.
struct ThreadLoad {
  uint64_t stamp;    // last update; 0 before the first switch seen
  uint32_t util;     // wall-clock PELT, kUtilOne = always running
  uint32_t fiUtil;   // frequency-invariant PELT (kernel/sched/pelt.c), kUtilOne = 100% at max OPP
  uint32_t fiEst;    // UTIL_EST EWMA of fiUtil (kernel/sched/fair.c util_est_update)
  uint32_t flags;    // kThreadFlagBackground etc.
};

// One core. slot/fiSlot = (stamp - base) << 12 | running << 11 | utilisation in kSlotOne units.
struct CoreLoad {
  uint64_t slot;
  uint64_t fiSlot;
  uint64_t burstSlot;         // (stamp - base) << 12 | floorEligible << 11 | interactive burst score (0..1024)
  uint64_t rqStamp;           // single-writer (core csw): last runqueue busy update
  uint64_t lastIdleStamp;     // single-writer (core csw): timestamp when core entered idle
  uint64_t lastEligibleStamp; // single-writer (core csw): last timestamp a floor-eligible thread was active
  uint32_t rqUtil;            // single-writer (core csw): decaying per-CPU busy wall util (kUtilOne)
  uint32_t rqFiUtil;          // single-writer (core csw): decaying per-CPU busy freq-invariant util (kUtilOne)
  uint32_t peak;              // kSlotOne units
  bool rqRunning;             // single-writer (core csw): whether a non-idle thread was running
};

constexpr unsigned kTargetPermille = 800, kBoostPermille = 900;

constexpr int8_t sm8635CoreDomain(unsigned cpu)
{
  return cpu < 3u ? 0 : (cpu < 7u ? 1 : (cpu == 7u ? 2 : -1));
}

class Tracker {
 public:
  static constexpr unsigned kCores = 64;
  static constexpr unsigned kMaxDomains = 4;
  uint64_t halfLife = 0;   // timestamp units
  uint64_t base = 0;       // a timestamp before the first switch
  uint64_t inputBoostUntilAbs = 0;
  uint64_t compositorActiveUntilAbs = 0;
  uint64_t bootWarmupUntilAbs = 0;
  uint64_t launchBoostUntilAbs = 0;
  CoreLoad cores[kCores]{};
  uint32_t interactiveFloorKhz[kMaxDomains] = {
      kInteractiveFloorKhz, kInteractiveFloorKhz, kInteractiveFloorKhz, kInteractiveFloorKhz};
  uint32_t inputBoostKhz[kMaxDomains] = {
      kInputBoostFloorPerfKhz, kInputBoostFloorPrimeKhz, kInputBoostFloorPrimeKhz, kInputBoostFloorPrimeKhz};
  uint32_t bgSrbCapKhz[kMaxDomains] = {0u, 0u, 0u, 0u};
  DomainDeadline deadline[kMaxDomains]{};

  void resetDeadlineActive()
  {
    for (unsigned d = 0; d < kMaxDomains; ++d) {
      __atomic_store_n(&deadline[d].startAbs, 0ull, __ATOMIC_RELEASE);
      __atomic_store_n(&deadline[d].deadlineAbs, 0ull, __ATOMIC_RELEASE);
    }
  }

  // Record a work_interval_notify event (lock-free, safe from any thread context).
  // Always updates CP1 telemetry counters (count, late, per-type breakdown).
  // Also updates the domain's work estimate and active deadline window for optional deadline-floor DVFS.
  void recordWorkInterval(unsigned domain, uint64_t now, uint32_t createFlags,
                          uint64_t start, uint64_t finish, uint64_t dl, uint64_t nextStart,
                          uint32_t curKhz, uint32_t maxKhz)
  {
    if (domain >= kMaxDomains) return;
    DomainDeadline &dd = deadline[domain];
    const unsigned type = (createFlags >> 28) & (kWorkIntervalTypes - 1u);
    __atomic_store_n(&dd.lastCreateFlags, createFlags, __ATOMIC_RELAXED);
    __atomic_fetch_add(&dd.notifyCount, 1ull, __ATOMIC_RELAXED);
    __atomic_fetch_add(&dd.typeNotify[type], 1ull, __ATOMIC_RELAXED);

    const uint64_t maxWindow = halfLife ? (halfLife * 3ull) : 0ull; // ~96 ms cap for stale deadlines
    const bool isFinish = (finish != 0ull);
    const bool isLate = (isFinish && dl != 0ull && finish > dl);
    if (isLate) {
      __atomic_fetch_add(&dd.lateCount, 1ull, __ATOMIC_RELAXED);
      __atomic_fetch_add(&dd.typeLate[type], 1ull, __ATOMIC_RELAXED);
      __atomic_fetch_add(&dd.overrunCount, 1ull, __ATOMIC_RELAXED);
    }

    const uint32_t sampleKhz = curKhz ? curKhz : maxKhz;
    if (isFinish && start != 0ull && finish > start) {
      const uint64_t dur = finish - start;
      const uint64_t cappedDur = (maxWindow && dur > maxWindow) ? maxWindow : dur;
      const uint64_t prevEst = __atomic_load_n(&dd.workEstAbs, __ATOMIC_RELAXED);
      const uint64_t newEst = prevEst ? ((prevEst * 3ull + cappedDur) >> 2) : cappedDur;
      __atomic_store_n(&dd.workEstAbs, newEst, __ATOMIC_RELEASE);
      if (sampleKhz)
        __atomic_store_n(&dd.workRefKhz, sampleKhz, __ATOMIC_RELEASE);
    }

    // Determine active upcoming deadline window.
    if (!isFinish && dl > now && (!maxWindow || (dl - now) <= maxWindow)) {
      // In-flight interval notification (start/update before finish).
      const uint64_t activeStart = (start != 0ull && start <= now) ? start : now;
      if (start != 0ull && dl > start && !__atomic_load_n(&dd.workEstAbs, __ATOMIC_RELAXED)) {
        // Seed initial work estimate conservatively at half the interval budget.
        __atomic_store_n(&dd.workEstAbs, (dl - start) >> 1, __ATOMIC_RELEASE);
        if (sampleKhz)
          __atomic_store_n(&dd.workRefKhz, sampleKhz, __ATOMIC_RELEASE);
      }
      __atomic_store_n(&dd.startAbs, activeStart, __ATOMIC_RELEASE);
      __atomic_store_n(&dd.deadlineAbs, dl, __ATOMIC_RELEASE);
    } else if (isFinish && nextStart != 0ull && dl > start && start != 0ull) {
      // Completed frame reporting the next frame's start time; project next deadline using same period.
      const uint64_t period = dl - start;
      const uint64_t nextDl = nextStart + period;
      if (nextDl > now && (!maxWindow || (nextDl - now) <= maxWindow)) {
        __atomic_store_n(&dd.startAbs, nextStart, __ATOMIC_RELEASE);
        __atomic_store_n(&dd.deadlineAbs, nextDl, __ATOMIC_RELEASE);
      } else {
        __atomic_store_n(&dd.deadlineAbs, 0ull, __ATOMIC_RELEASE);
      }
    } else if (isFinish) {
      // Completed interval with no predicted nextStart releases the active deadline floor.
      __atomic_store_n(&dd.deadlineAbs, 0ull, __ATOMIC_RELEASE);
    }
  }

  // Compute the deadline-driven frequency floor for a domain at `now` (0 if inactive/expired).
  // Strictly bounded by maxKhz and thermalCapKhz.
  uint32_t deadlineFloorKhz(unsigned domain, uint64_t now, uint32_t curKhz, uint32_t maxKhz,
                            uint32_t thermalCapKhz = 0) const
  {
    if (domain >= kMaxDomains || !maxKhz) return 0u;
    const DomainDeadline &dd = deadline[domain];
    const uint64_t dl = __atomic_load_n(&dd.deadlineAbs, __ATOMIC_ACQUIRE);
    if (!dl) return 0u;
    const uint64_t start = __atomic_load_n(&dd.startAbs, __ATOMIC_ACQUIRE);
    const uint64_t est = __atomic_load_n(&dd.workEstAbs, __ATOMIC_ACQUIRE);
    if (!est) return 0u;
    const uint64_t graceAbs = halfLife ? (halfLife >> 3) : 0ull;     // ~4 ms overrun hold
    const uint64_t maxWindow = halfLife ? (halfLife * 3ull) : 0ull;  // ~96 ms sanity cap

    if (now >= dl) {
      if (graceAbs && (now - dl) > graceAbs) return 0u;
      return computeDeadlineFloorKhz(est, 0ull, curKhz, maxKhz, thermalCapKhz);
    }
    const uint64_t remainingTime = dl - now;
    if (maxWindow && remainingTime > maxWindow) return 0u;
    const uint64_t elapsed = (start && now > start) ? (now - start) : 0ull;
    const uint64_t minTail = est >> 3;
    const uint64_t remainingWork = (est > elapsed + minTail) ? (est - elapsed) : (minTail ? minTail : 1ull);
    const uint32_t refKhz = __atomic_load_n(&dd.workRefKhz, __ATOMIC_ACQUIRE);
    return computeDeadlineFloorKhz(remainingWork, remainingTime, refKhz ? refKhz : curKhz, maxKhz, thermalCapKhz);
  }

  void configureSm8635(const bool srb[3])
  {
    for (unsigned d = 0; d < 3u; ++d) {
      interactiveFloorKhz[d] = kSm8635InteractiveFloorKhz[d];
      __atomic_store_n(&inputBoostKhz[d], kSm8635InputBoostKhz[d], __ATOMIC_RELEASE);
    }
    bgSrbCapKhz[0] = kSm8635BgSrbCapKhz[0];
    bgSrbCapKhz[1] = (srb && srb[1]) ? kSm8635BgSrbCapKhz[1] : 0u;
    bgSrbCapKhz[2] = (srb && (srb[1] || srb[2])) ? kSm8635BgSrbCapKhz[2] : 0u;
  }

  void setInputBoostKhz(const uint32_t vals[3])
  {
    if (!vals) return;
    for (unsigned d = 0; d < 3u; ++d)
      __atomic_store_n(&inputBoostKhz[d], vals[d], __ATOMIC_RELEASE);
  }

  void getInputBoostKhz(uint32_t vals[3]) const
  {
    if (!vals) return;
    for (unsigned d = 0; d < 3u; ++d)
      vals[d] = __atomic_load_n(&inputBoostKhz[d], __ATOMIC_ACQUIRE);
  }

  void boostInput(uint64_t now, uint64_t durationAbs)
  {
    if (!durationAbs) return;
    const uint64_t until = now + durationAbs;
    uint64_t prev = __atomic_load_n(&inputBoostUntilAbs, __ATOMIC_RELAXED);
    while (until > prev &&
           !__atomic_compare_exchange_n(&inputBoostUntilAbs, &prev, until, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
    }
  }

  void noteBootWarmup(uint64_t now, uint64_t durationAbs)
  {
    if (!durationAbs) return;
    const uint64_t until = now + durationAbs;
    uint64_t prev = __atomic_load_n(&bootWarmupUntilAbs, __ATOMIC_RELAXED);
    while (until > prev &&
           !__atomic_compare_exchange_n(&bootWarmupUntilAbs, &prev, until, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
    }
  }

  uint32_t bootWarmupFloorKhz(unsigned domain, uint64_t now) const
  {
    const uint64_t until = __atomic_load_n(&bootWarmupUntilAbs, __ATOMIC_ACQUIRE);
    if (!until || now >= until) return 0u;
    return domain < kMaxDomains ? interactiveFloorKhz[domain] : kInteractiveFloorKhz;
  }

  // Display-swap CPU pinning removed (parity with erhai & s8e): raw display swaps
  // (e.g. cursor blink, clock tick, corebrightnessd) must never pin all 3 CPU clusters.
  // Smooth compositing relies on PELT + active-core interactiveFloorKhz + real HID input boost
  // + critical thread-group priority.
  void noteCompositorActive(uint64_t, uint64_t)
  {
    __atomic_store_n(&compositorActiveUntilAbs, 0ull, __ATOMIC_RELEASE);
  }

  uint32_t compositorFloorKhz(unsigned, uint64_t) const
  {
    return 0u;
  }

  void noteLaunchBoost(uint64_t now, uint64_t durationAbs)
  {
    if (!durationAbs) return;
    const uint64_t until = now + durationAbs;
    uint64_t prev = __atomic_load_n(&launchBoostUntilAbs, __ATOMIC_RELAXED);
    while (until > prev &&
           !__atomic_compare_exchange_n(&launchBoostUntilAbs, &prev, until, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
    }
  }

  uint32_t launchBoostFloorKhz(unsigned domain, uint64_t now) const
  {
    const uint64_t until = __atomic_load_n(&launchBoostUntilAbs, __ATOMIC_ACQUIRE);
    if (!until || now >= until) return 0u;
    return domain < 3u ? kSm8635InputBoostKhz[domain] : kSm8635InputBoostKhz[2];
  }

  uint32_t inputBoostTarget(unsigned domain) const
  {
    return domain < kMaxDomains ? __atomic_load_n(&inputBoostKhz[domain], __ATOMIC_RELAXED)
                                : kInputBoostFloorPrimeKhz;
  }

  uint32_t inputBoostFloorKhz(unsigned domain, uint64_t now) const
  {
    const uint64_t until = __atomic_load_n(&inputBoostUntilAbs, __ATOMIC_ACQUIRE);
    return (until && now < until) ? inputBoostTarget(domain) : 0u;
  }

  // A switch on core `cpu` at `now`; nullptr for the idle thread.
  void contextSwitch(unsigned cpu, uint64_t now, ThreadLoad *off, ThreadLoad *on,
                     uint32_t curKhz = 0, uint32_t maxKhz = 0, bool floorEligible = true,
                     uint64_t onWait = 0)
  {
    if (cpu >= kCores) return;
    CoreLoad &core = cores[cpu];
    const uint32_t scale =
        (maxKhz && curKhz) ? (curKhz >= maxKhz ? kUtilOne : uint32_t(uint64_t(kUtilOne) * curKhz / maxKhz))
                           : kUtilOne;

    // Update decaying per-CPU runqueue busy utilisation before switching threads so multi-thread
    // handoffs (WindowServer -> Metal -> worker) preserve core busy demand instead of resetting.
    if (core.rqStamp && now > core.rqStamp) {
      const uint64_t rf = remains(now - core.rqStamp, halfLife);
      if (off != nullptr || core.rqRunning) {
        core.rqUtil = grow(core.rqUtil, kUtilOne, rf);
        core.rqFiUtil = moveToward(core.rqFiUtil, scale, rf);
      } else {
        core.rqUtil = fade(core.rqUtil, rf);
        core.rqFiUtil = fade(core.rqFiUtil, rf);
      }
    }
    core.rqStamp = now;
    core.rqRunning = (on != nullptr);
    const uint32_t rqWallSlot = core.rqUtil >> 10;
    const uint32_t rqFiSlot = core.rqFiUtil >> 10;

    uint32_t leftWall = 0, leftFi = 0;
    if (off) {
      if (off->stamp > base && now > off->stamp) {
        const uint64_t f = remains(now - off->stamp, halfLife);
        off->util = grow(off->util, kUtilOne, f);
        off->fiUtil = moveToward(off->fiUtil, scale, f);
      } else if (off->stamp <= base) {
        off->util = kUtilOne / 2;
        off->fiUtil = kUtilOne / 2;
        off->fiEst = 0;
      }
      off->stamp = now;
      // Follow Linux util_est_update (erhai Governor.h): only raise fiEst on switch-off;
      // never decay on preemption.
      if (off->fiUtil > off->fiEst) off->fiEst = off->fiUtil;
      leftWall = off->util >> 10;
      leftFi = off->fiUtil >> 10;
      const uint32_t peakWall = leftWall > rqWallSlot ? leftWall : rqWallSlot;
      uint32_t seen = __atomic_load_n(&core.peak, __ATOMIC_RELAXED);
      while (peakWall > seen &&
             !__atomic_compare_exchange_n(&core.peak, &seen, peakWall, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
      }
    }

    const uint64_t since = now > base ? now - base : 0;
    const uint64_t prevBurstSlot = __atomic_load_n(&core.burstSlot, __ATOMIC_RELAXED);
    const bool offWasEligible = (prevBurstSlot >> 11 & 1) != 0;
    const uint64_t bStamp = base + (prevBurstSlot >> 12);
    uint32_t burst = uint32_t(prevBurstSlot & 2047u);
    if (!off && on && halfLife && core.lastIdleStamp && now >= core.lastIdleStamp &&
        (now - core.lastIdleStamp) >= (halfLife >> 4)) {
      // Clear stale burst history when waking from >= 2 ms idle so periodic background timers
      // across a multi-core cluster cannot accumulate into a permanent cluster floor.
      burst = 0;
    } else if (halfLife && now > bStamp) {
      burst = fade(burst, remains(now - bStamp, halfLife >> 2));
    }
    const bool onBg = on && (on->flags & kThreadFlagBackground) != 0;
    if (on && floorEligible && !onBg) {
      if (off) {
        burst += kHandoffBoost;
      } else if (halfLife && core.lastIdleStamp && now >= core.lastIdleStamp &&
                 (now - core.lastIdleStamp) < (halfLife >> 5)) {
        burst += kRapidWakeBoost;
      }
    }
    if (burst > kInteractiveMax) burst = kInteractiveMax;
    const uint64_t burstActive = (on && floorEligible && !onBg) ? (1u << 11) : 0u;
    __atomic_store_n(&core.burstSlot, (since << 12) | burstActive | burst, __ATOMIC_RELAXED);
    if (offWasEligible || (on && floorEligible && !onBg))
      __atomic_store_n(&core.lastEligibleStamp, now, __ATOMIC_RELAXED);

    const uint32_t idleWall = rqWallSlot > leftWall ? rqWallSlot : leftWall;
    const uint32_t idleFi = rqFiSlot > leftFi ? rqFiSlot : leftFi;
    uint64_t slot = since << 12 | idleWall;
    uint64_t fiSlot = since << 12 | idleFi;
    if (on) {
      core.lastIdleStamp = 0;
      if (!on->stamp || on->stamp <= base) {
        // Linux post_init_entity_util_avg (kernel/sched/fair.c): new thread starts at half capacity;
        // background/utility threads start damped at 25% (ported from S8E Schedutil.h).
        on->util = onBg ? (kUtilOne / 4) : (kUtilOne / 2);
        on->fiUtil = onBg ? (kUtilOne / 4) : (kUtilOne / 2);
        if (on->stamp <= base) on->fiEst = 0;
      } else if (now > on->stamp) {
        // The estimate follows a lower load once per sleep, not per preemption (kernel/sched/fair.c
        // dequeue_entity, util_est_update): a thread runnable all the time it was off the core did
        // not sleep. When the caller omits scheduling latency (onWait == 0), treat waits <= halfLife/16
        // as preemption.
        const uint64_t sleepDelta = now - on->stamp;
        const uint64_t sleepThresh = onWait ? onWait : (halfLife >> 4);
        if (sleepDelta > sleepThresh && on->fiEst > on->fiUtil) {
          const uint32_t diff = on->fiEst - on->fiUtil;
          if (diff >= kUtilOne / 100) on->fiEst -= diff >> 2;
        }
        const uint64_t f = remains(sleepDelta, halfLife);
        on->util = fade(on->util, f);
        on->fiUtil = fade(on->fiUtil, f);
        if (onBg && halfLife && sleepDelta >= halfLife && on->fiEst) {
          on->fiEst = fade(on->fiEst, f);
        }
      }
      on->stamp = now;
      const uint32_t activeFi = (!onBg && on->fiEst > on->fiUtil) ? on->fiEst : on->fiUtil;
      uint32_t inWallSlot = on->util >> 10;
      uint32_t inFiSlot = activeFi >> 10;
      if (onBg) {
        constexpr uint32_t kBgCapSlot = kSlotOne / 2;
        if (inWallSlot > kBgCapSlot) inWallSlot = kBgCapSlot;
        if (inFiSlot > kBgCapSlot) inFiSlot = kBgCapSlot;
      }
      const bool offFg = off && (off->flags & kThreadFlagBackground) == 0;
      const uint32_t effWall = (onBg && !offFg) ? inWallSlot : (idleWall > inWallSlot ? idleWall : inWallSlot);
      const uint32_t effFi = (onBg && !offFg) ? inFiSlot : (idleFi > inFiSlot ? idleFi : inFiSlot);
      slot = since << 12 | 1u << 11 | effWall;
      fiSlot = since << 12 | 1u << 11 | effFi;
    } else {
      core.lastIdleStamp = now;
    }
    __atomic_store_n(&core.slot, slot, __ATOMIC_RELEASE);
    __atomic_store_n(&core.fiSlot, fiSlot, __ATOMIC_RELAXED);
  }

  // The core's task demand at `now`, kSlotOne units; starts the next peak window.
  uint32_t sample(unsigned cpu, uint64_t now)
  {
    if (cpu >= kCores) return 0;
    CoreLoad &core = cores[cpu];
    const uint64_t slot = __atomic_load_n(&core.slot, __ATOMIC_RELAXED);
    const uint32_t peak = __atomic_exchange_n(&core.peak, 0, __ATOMIC_RELAXED);
    const uint64_t stamp = base + (slot >> 12);
    const uint32_t util = uint32_t(slot & 2047);
    const uint64_t f = now > stamp ? remains(now - stamp, halfLife) : kOneFrac;
    const uint32_t current = (slot >> 11 & 1) ? grow(util, kSlotOne, f) : fade(util, f);
    return current > peak ? current : peak;
  }

  // Non-destructive per-core frequency request at `now` matching schedutil's max(util_avg, util_est)
  // with 25% headroom (get_next_freq) and saturation jump.
  uint32_t liveKhz(unsigned cpu, uint64_t now, uint32_t curKhz, uint32_t maxKhz) const
  {
    if (cpu >= kCores || !maxKhz) return 0;
    const CoreLoad &core = cores[cpu];
    const uint64_t slot = __atomic_load_n(&core.slot, __ATOMIC_RELAXED);
    const uint64_t fiSlot = __atomic_load_n(&core.fiSlot, __ATOMIC_RELAXED);

    const uint64_t wStamp = base + (slot >> 12);
    const uint32_t wUtil0 = uint32_t(slot & 2047);
    const uint64_t wf = now > wStamp ? remains(now - wStamp, halfLife) : kOneFrac;
    const uint32_t wall = (slot >> 11 & 1) ? grow(wUtil0, kSlotOne, wf) : fade(wUtil0, wf);
    if (wall * 1000u >= kBoostPermille * kSlotOne) return maxKhz;

    const uint32_t effCur = curKhz ? curKhz : maxKhz;
    const uint32_t wallKhz = uint32_t(uint64_t(effCur) * wall * 1000u / (uint64_t(kTargetPermille) * kSlotOne));

    const uint64_t fStamp = base + (fiSlot >> 12);
    const uint32_t fUtil0 = uint32_t(fiSlot & 2047);
    const uint64_t ff = now > fStamp ? remains(now - fStamp, halfLife) : kOneFrac;
    uint32_t fi = 0;
    if (fiSlot >> 11 & 1) {
      const uint32_t scaleSlot =
          curKhz ? (curKhz >= maxKhz ? kSlotOne : uint32_t(uint64_t(kSlotOne) * curKhz / maxKhz)) : kSlotOne;
      const uint32_t moved = moveToward(fUtil0, scaleSlot, ff);
      fi = moved > fUtil0 ? moved : fUtil0;
    } else {
      fi = fade(fUtil0, ff);
    }
    const uint32_t fiKhz = uint32_t(uint64_t(maxKhz) * fi * 1000u / (uint64_t(kTargetPermille) * kSlotOne));
    const uint32_t req = wallKhz > fiKhz ? wallKhz : fiKhz;
    return req > maxKhz ? maxKhz : req;
  }

  uint32_t coreInteractiveFloorKhz(unsigned cpu, uint64_t now, unsigned domain = 0) const
  {
    if (cpu >= kCores || !halfLife) return 0;
    // Only actively running cores may request the interactive floor; entering idle releases the
    // domain immediately to idle minimum instead of holding the burst floor across quiet gaps.
    const uint64_t slot = __atomic_load_n(&cores[cpu].slot, __ATOMIC_RELAXED);
    if (!(slot >> 11 & 1)) return 0u;
    const uint64_t bSlot = __atomic_load_n(&cores[cpu].burstSlot, __ATOMIC_RELAXED);
    if (!(bSlot >> 11 & 1)) return 0u;
    uint32_t burst = uint32_t(bSlot & 2047u);
    if (!burst) return 0;
    const uint64_t bStamp = base + (bSlot >> 12);
    if (now > bStamp) burst = fade(burst, remains(now - bStamp, halfLife >> 2));
    const uint32_t floorKhz = domain < kMaxDomains ? interactiveFloorKhz[domain] : kInteractiveFloorKhz;
    return burst >= kInteractiveThreshold ? floorKhz : 0u;
  }

  uint32_t domainInteractiveFloorKhz(uint64_t coreMask, uint64_t now, unsigned domain = 0) const
  {
    for (uint64_t m = coreMask; m; m &= m - 1) {
      const unsigned cpu = unsigned(__builtin_ctzll(m));
      const uint32_t f = coreInteractiveFloorKhz(cpu, now, domain);
      if (f) return f;
    }
    return 0u;
  }

  // Max requested frequency across all cores in a shared-clock domain (sugov_next_freq_shared),
  // incorporating the interactive burst floor, input boost, and optional work-interval deadline floor
  // while staying strictly subordinate to thermalCapKhz (and SM8635 SRB=1 background ceilings when idle).
  uint32_t domainDemandKhz(uint64_t coreMask, uint64_t now, uint32_t curKhz, uint32_t maxKhz,
                           uint32_t thermalCapKhz = 0, unsigned domain = 0,
                           bool deadlineEnabled = false, uint32_t roleFloorKhz = 0)
  {
    uint32_t peak = 0;
    bool hasEligibleWork = false;
    const uint64_t graceAbs = halfLife >> 3; // 4 ms grace across brief background preemption
    for (uint64_t m = coreMask; m; m &= m - 1) {
      const unsigned cpu = unsigned(__builtin_ctzll(m));
      const uint32_t req = liveKhz(cpu, now, curKhz, maxKhz);
      if (req > peak) peak = req;
      const uint64_t slot = __atomic_load_n(&cores[cpu].slot, __ATOMIC_RELAXED);
      const uint64_t bSlot = __atomic_load_n(&cores[cpu].burstSlot, __ATOMIC_RELAXED);
      if ((slot >> 11 & 1) && (bSlot >> 11 & 1)) {
        hasEligibleWork = true;
      } else if (graceAbs) {
        const uint64_t elStamp = __atomic_load_n(&cores[cpu].lastEligibleStamp, __ATOMIC_RELAXED);
        if (elStamp > base && now >= elStamp && (now - elStamp) < graceAbs)
          hasEligibleWork = true;
      }
    }
    const uint32_t burstFloor = domainInteractiveFloorKhz(coreMask, now, domain);
    const uint32_t inputFloor = inputBoostFloorKhz(domain, now);
    const uint32_t compFloor = compositorFloorKhz(domain, now);
    const uint32_t warmupFloor = bootWarmupFloorKhz(domain, now);
    const uint32_t launchFloor = launchBoostFloorKhz(domain, now);
    uint32_t floorKhz = inputFloor > burstFloor ? inputFloor : burstFloor;
    if (compFloor > floorKhz) floorKhz = compFloor;
    if (warmupFloor > floorKhz) floorKhz = warmupFloor;
    if (launchFloor > floorKhz) floorKhz = launchFloor;
    if (roleFloorKhz > floorKhz) floorKhz = roleFloorKhz;
    uint32_t cap = thermalCapKhz ? thermalCapKhz : maxKhz;
    uint32_t dlFloor = 0u;
    if (deadlineEnabled) {
      dlFloor = deadlineFloorKhz(domain, now, curKhz, maxKhz, cap);
      if (dlFloor > floorKhz) {
        floorKhz = dlFloor;
        if (domain < kMaxDomains)
          __atomic_fetch_add(&deadline[domain].floorHits, 1ull, __ATOMIC_RELAXED);
      }
    }
    if (!hasEligibleWork && !inputFloor && !compFloor && !warmupFloor && !launchFloor && !dlFloor && !roleFloorKhz && domain < kMaxDomains) {
      const uint32_t bgCap = __atomic_load_n(&bgSrbCapKhz[domain], __ATOMIC_ACQUIRE);
      if (bgCap && (!cap || bgCap < cap)) cap = bgCap;
    }
    return effectiveTargetKhz(cap, peak, floorKhz);
  }

  unsigned domainActiveCount(uint64_t coreMask) const
  {
    unsigned count = 0;
    for (uint64_t m = coreMask; m; m &= m - 1) {
      const unsigned cpu = unsigned(__builtin_ctzll(m));
      if (cpu >= kCores) continue;
      if ((__atomic_load_n(&cores[cpu].slot, __ATOMIC_ACQUIRE) >> 11) & 1u) ++count;
    }
    return count;
  }
};

// The level for a load (permille of the current level's time); 25% headroom as Linux schedutil,
// a saturated domain goes straight to its fastest level.
inline unsigned loadLevel(const Domain &dom, unsigned current, unsigned permille)
{
  if (!dom.count) return 0;
  if (permille >= kBoostPermille || current >= dom.count) return dom.count - 1;
  return slowestAtLeast(dom, uint32_t(uint64_t(dom.levels[current].khz) * permille / kTargetPermille));
}

// Measured per-domain busy share floor (permille of busiest core, 0..1000; < 0 adds nothing).
// Prevents a single long-running busy thread (without frequent context switches or after a
// TryLock miss) from stalling at low OPP while PELT catches up: >= 90% busy jumps to max OPP,
// else current * busy / 80% (ported from S8E PianoThermal Schedutil.h).
inline uint32_t busyFloorKhz(const Domain &dom, unsigned current, int busyPermille)
{
  if (busyPermille < 0 || !dom.count) return 0u;
  return dom.levels[loadLevel(dom, current, unsigned(busyPermille))].khz;
}

enum class FastRequest { Demand, RiseOnly, SetUnknown, Clamp, IdleDrop };
enum class CommitResult : uint8_t { Applied = 0, Skipped = 1, Failed = 2 };

// Resolve gov1 loop target and whether FastRequest::Clamp must bypass rate limits and
// cached nextLevel equality checks (critical throttling, park down-step, drifted HW slots,
// or sticky live frequency while parked).
inline unsigned resolveLoopTarget(bool critical, bool dark, unsigned currentLevel,
                                  unsigned ceilingLevel, unsigned demandLevel,
                                  bool &useClamp, bool enteringDark = false,
                                  bool hwSlotAboveTarget = false,
                                  bool hwLiveAboveTarget = false)
{
  if (critical) {
    useClamp = true;
    return ceilingLevel;
  }
  if (dark) {
    useClamp = enteringDark || currentLevel > 0u || hwSlotAboveTarget || hwLiveAboveTarget;
    return 0u;
  }
  const unsigned target = currentLevel > ceilingLevel ? ceilingLevel
                        : (demandLevel > ceilingLevel ? ceilingLevel : demandLevel);
  useClamp = (currentLevel > ceilingLevel) || hwSlotAboveTarget;
  return target;
}

// Per-domain schedutil state shared between IRQ-disabled csw fast-switch and the thermal loop.
struct SchedutilDomain {
  uint64_t upRateLimitAbs = 0;
  uint64_t downRateLimitAbs = 0;
  uint64_t downHoldAbs = 0;
  uint64_t lowSinceAbs = 0;
  uint64_t lastUpdate = 0;
  uint32_t nextLevel = 0;
  uint32_t maxLevel = 0;   // atomic upper OPP ceiling (thermal / power profile / cap)
  uint32_t idleDropped = 0; // set on IdleDrop commit, cleared on any other commit

  void clearLowHold()
  {
    if (__atomic_load_n(&lowSinceAbs, __ATOMIC_RELAXED) != 0ull)
      __atomic_store_n(&lowSinceAbs, 0ull, __ATOMIC_RELEASE);
  }

  bool allowDrop(uint64_t now)
  {
    const uint64_t hold = __atomic_load_n(&downHoldAbs, __ATOMIC_ACQUIRE);
    if (!hold) return true;
    uint64_t since = __atomic_load_n(&lowSinceAbs, __ATOMIC_ACQUIRE);
    if (!since) {
      uint64_t expected = 0ull;
      __atomic_compare_exchange_n(&lowSinceAbs, &expected, now ? now : 1ull, false,
                                  __ATOMIC_RELEASE, __ATOMIC_RELAXED);
      return false;
    }
    return now >= since && (now - since) >= hold;
  }

  bool shouldUpdate(uint64_t now, bool rising = true, bool allowIdleWakeBypass = true) const
  {
    if (rising && allowIdleWakeBypass &&
        __atomic_load_n(&idleDropped, __ATOMIC_ACQUIRE) != 0u) {
      return true;
    }
    const uint64_t prev = __atomic_load_n(&lastUpdate, __ATOMIC_ACQUIRE);
    const uint64_t limit = rising ? upRateLimitAbs : (downRateLimitAbs ? downRateLimitAbs : upRateLimitAbs);
    return !prev || (now >= prev && now - prev >= limit);
  }

  unsigned clampLevel(unsigned target) const
  {
    const uint32_t cap = __atomic_load_n(&maxLevel, __ATOMIC_ACQUIRE);
    return target > cap ? cap : target;
  }

  // Caller holds the domain lock. Measure the hardware interval from the completed
  // register write, even when the load sample originated much earlier.
  template <typename Clock>
  int commitFast(const FastChannel &fc, const Domain &dom, unsigned target,
                 Clock clock, FastRequest request = FastRequest::Demand,
                 CommitResult *result = nullptr)
  {
    return commitFastImpl(fc, dom, target, clock, request, result);
  }

  template <typename Clock>
  int commitEpss(const EpssChannel &ep, const Domain &dom, unsigned target,
                 Clock clock, FastRequest request = FastRequest::Demand,
                 CommitResult *result = nullptr)
  {
    return commitFastImpl(ep, dom, target, clock, request, result);
  }

 private:
  template <typename Channel, typename Clock>
  int commitFastImpl(const Channel &ch, const Domain &dom, unsigned target,
                     Clock clock, FastRequest request, CommitResult *result)
  {
    auto finish = [result](CommitResult r, int rc) {
      if (result) *result = r;
      return rc;
    };
    target = clampLevel(target);
    const unsigned current = __atomic_load_n(&nextLevel, __ATOMIC_RELAXED);
    const bool rising = target > current;
    const bool useFastLimit = rising || request == FastRequest::IdleDrop;
    const bool wakeFromIdleDrop = rising && (__atomic_load_n(&idleDropped, __ATOMIC_ACQUIRE) != 0u);
    if ((request == FastRequest::RiseOnly && !rising) ||
        ((request == FastRequest::Demand || request == FastRequest::IdleDrop) && target == current) ||
        (request != FastRequest::Clamp && !wakeFromIdleDrop && !shouldUpdate(clock(), useFastLimit, false))) {
      return finish(CommitResult::Skipped, -1);
    }
    if (!levelSet(ch, dom, target)) {
      return finish(CommitResult::Failed, -1);
    }
    __atomic_store_n(&lastUpdate, clock(), __ATOMIC_RELEASE);
    __atomic_store_n(&nextLevel, uint32_t(target), __ATOMIC_RELEASE);
    __atomic_store_n(&lowSinceAbs, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&idleDropped, request == FastRequest::IdleDrop ? 1u : 0u, __ATOMIC_RELEASE);
    return finish(CommitResult::Applied, int(target));
  }
};

}  // namespace muyu_thermal::governor
