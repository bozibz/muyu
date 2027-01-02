// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifdef MUYU_THERMAL_POLICY_HOST_TEST
#include <stdint.h>
#include <mutex>
#include "MuyuL3Epss.h"
#include "MuyuSchedEdgeDynamic.h"
#include "MuyuRpmhCmdDb.h"
#include "MuyuThermalGuard.h"
#include "../../common/power/MuyuBusArbiter.h"
#else
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSSymbol.h>
#include <Sm8750PowerContract.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <machine/machine_routines.h>
#include <MuyuConfig.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include "MuyuL3Epss.h"
#include "MuyuSchedEdgeDynamic.h"
#include "MuyuRpmhCmdDb.h"
#include "Governor.h"
#include "MuyuThermalHid.h"
#include "MuyuThermalPressure.h"
#include "MuyuFrameDeadline.h"
#include "../../common/power/MuyuBusArbiter.h"
#include "../../common/power/MuyuCpuidleGov.h"
#include "../../common/power/MuyuTimerRegistry.h"
#include <Sm8750DisplayFollow.h>
#include <kern/cpu_number.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/reboot.h>
#include <sys/sysctl.h>
#endif

// Pure freestanding policy helpers compiled identically in MuyuThermal kext and host ASan/UBSan tests.
namespace muyu_thermal_policy {

// Demand-aware dark-park gate (Rank #2 fix):
// When the panel blanks (`displaysleep=10`) while `!gSystemSleeping`, macOS `SystemWillSleep`
// wakes Safari/WebKit/WindowServer/powerd (or SSH remains active). Pinning CPUs to OPP0 and
// DDR/LLCC to Idle immediately starves sleep preparation and drives load to 36..124.
// Keep CPUs/bus demand-driven until CPU busy/PELT settles quietly for kQuietSettleMs (1500 ms)
// or gSystemSleeping enters, and unpark if heavy work arrives later while !gSystemSleeping.
struct DarkParkPolicy {
    static constexpr uint64_t kQuietSettleMs = 1500ull;
    static constexpr uint8_t kSettleBusyEPct = 25u;
    static constexpr uint8_t kSettleBusyPPct = 15u;
    static constexpr uint8_t kSettleBusyXPct = 15u;
    static constexpr uint8_t kWakeBusyEPct = 40u;
    static constexpr uint8_t kWakeBusyPPct = 25u;
    static constexpr uint8_t kWakeBusyXPct = 25u;
    static constexpr uint32_t kSettlePeltPermille = 250u;
    static constexpr uint32_t kWakePeltPermille = 450u;

    bool parked = false;
    bool quietTracking = false;
    uint64_t quietSinceMs = 0ull;

    static inline bool isBusy(const muyu_thermal::CoreActivityDelta &act,
                              uint32_t maxPeltPermille, bool wakeThreshold) {
        const uint32_t peltLim = wakeThreshold ? kWakePeltPermille : kSettlePeltPermille;
        if (maxPeltPermille >= peltLim) return true;
        if (act.hasBusyPct) {
            const uint8_t eLim = wakeThreshold ? kWakeBusyEPct : kSettleBusyEPct;
            const uint8_t pLim = wakeThreshold ? kWakeBusyPPct : kSettleBusyPPct;
            const uint8_t xLim = wakeThreshold ? kWakeBusyXPct : kSettleBusyXPct;
            return act.eBusyPct >= eLim || act.pBusyPct >= pLim || act.xBusyPct >= xLim;
        }
        const uint64_t dt = act.dtMs ? act.dtMs : 1ull;
        const uint64_t eRate = (uint64_t(act.eEvents) * 1000ull) / dt;
        const uint64_t pRate = (uint64_t(act.pEvents) * 1000ull) / dt;
        const uint64_t xRate = (uint64_t(act.xEvents) * 1000ull) / dt;
        if (wakeThreshold)
            return eRate >= 4000ull || pRate >= 1800ull || xRate >= 180ull;
        return eRate >= 2600ull || pRate >= 1000ull || xRate >= 80ull;
    }

    bool update(bool panelDark, bool systemSleeping, uint64_t nowMs,
                const muyu_thermal::CoreActivityDelta &act, uint32_t maxPeltPermille) {
        if (!panelDark) {
            parked = false;
            quietTracking = false;
            quietSinceMs = 0ull;
            return false;
        }
        if (systemSleeping) {
            parked = true;
            quietTracking = false;
            quietSinceMs = 0ull;
            return true;
        }
        if (parked) {
            if (isBusy(act, maxPeltPermille, true)) {
                parked = false;
                quietTracking = false;
                quietSinceMs = 0ull;
            }
            return parked;
        }
        if (isBusy(act, maxPeltPermille, false)) {
            quietTracking = false;
            quietSinceMs = 0ull;
            return false;
        }
        if (!quietTracking) {
            quietTracking = true;
            quietSinceMs = nowMs;
            return false;
        }
        if (nowMs >= quietSinceMs && (nowMs - quietSinceMs) >= kQuietSettleMs) {
            parked = true;
            quietTracking = false;
        }
        return parked;
    }
};

// SM8635 full 9-OPP DDR (547..4224 MHz) & 6-OPP LLCC (300..1066 MHz) DRV-2 BCM vote encoder.
// Uses live cmd-db MC0/SH0 aux units when valid, with silicon-verified SM8635 fallbacks
// (MC0 unit=4,200,000 B/s, SH0 unit=1,050,000 B/s). Strictly clamps indices to live OPP bounds.
static constexpr uint32_t kDefaultMc0UnitBps = 4200000u;
static constexpr uint32_t kDefaultSh0UnitBps = 1050000u;
static constexpr uint32_t kMinPlausibleBusBcmUnitBps = 100000u;
static constexpr uint32_t kSh1ActiveWord = 0x20000001u;

struct BusOppVote {
    uint32_t ddrIdx = 0u;
    uint32_t llccIdx = 0u;
    uint32_t ddrMhz = MUYU_BUS_DDR_FLOOR_MHZ;
    uint32_t llccMhzX10 = MUYU_BUS_LLCC_FLOOR_X10;
    uint32_t mc0Addr = muyu_thermal::kBcmMc0Addr;
    uint32_t sh0Addr = muyu_thermal::kBcmSh0Addr;
    uint32_t sh1Addr = muyu_thermal::kBcmSh1Addr;
    uint32_t mc0Data = 0u;
    uint32_t sh0Data = 0u;
    uint32_t sh1Data = kSh1ActiveWord;
    muyu_thermal::BusTier railTier = muyu_thermal::BusTier::Idle;
};

static inline bool isValidBusBcmAux(const muyu_rpmh::BcmAux &bcm) {
    return bcm.addr != 0u && bcm.unit >= kMinPlausibleBusBcmUnitBps;
}

static inline muyu_thermal::BusTier railTierForBusOpps(uint32_t ddrIdx, uint32_t llccIdx) {
    const uint32_t cDdr = ddrIdx < MUYU_BUS_DDR_LEVEL_COUNT ? ddrIdx : (MUYU_BUS_DDR_LEVEL_COUNT - 1u);
    const uint32_t cLlcc = llccIdx < MUYU_BUS_LLCC_LEVEL_COUNT ? llccIdx : (MUYU_BUS_LLCC_LEVEL_COUNT - 1u);
    const uint32_t ddrTier = muyu_bus_tier_for_ddr_mhz(muyu_bus_ddr_table_mhz()[cDdr]);
    const uint32_t llccTier = (cLlcc <= 1u) ? 0u : (cLlcc <= 3u ? 1u : 2u);
    const uint32_t t = ddrTier >= llccTier ? ddrTier : llccTier;
    return static_cast<muyu_thermal::BusTier>(t > 2u ? 2u : t);
}

struct BusTarget {
    bool byIndex;
    uint32_t ddr;
    uint32_t llcc;
    muyu_thermal::BusTier tier;

    static BusTarget indexed(uint32_t ddr, uint32_t llcc) {
        if (ddr >= MUYU_BUS_DDR_LEVEL_COUNT) ddr = MUYU_BUS_DDR_LEVEL_COUNT - 1u;
        if (llcc >= MUYU_BUS_LLCC_LEVEL_COUNT) llcc = MUYU_BUS_LLCC_LEVEL_COUNT - 1u;
        return {true, ddr, llcc, railTierForBusOpps(ddr, llcc)};
    }
    static BusTarget legacy(muyu_thermal::BusTier tier) {
        return {false, 0, 0, tier};
    }
    bool operator==(const BusTarget &other) const {
        return byIndex == other.byIndex && ddr == other.ddr && llcc == other.llcc && tier == other.tier;
    }
};

// The governor is the sole sender. Keep desired state through park, but
// require a new receipt before L3 follows a restored DDR/LLCC setting.
struct BusCommit {
    BusTarget target = BusTarget::indexed(6u, 4u);
    BusTarget applied = target;
    bool confirmed = false;
    uint32_t sequence = 0, inFlight = 0;
    unsigned failures = 0;
    uint64_t retryAt = 0;
    static constexpr unsigned kAttemptLimit = 4;

    void invalidate() {
        confirmed = false;
        inFlight = 0;
        failures = 0;
        retryAt = 0;
    }

    uint32_t begin(BusTarget next, uint64_t now) {
        if (!(target == next)) {
            invalidate();
            target = next;
        }
        if (confirmed || inFlight || failures >= kAttemptLimit || now < retryAt) return 0;
        if (++sequence == 0u) ++sequence;
        inFlight = sequence;
        return inFlight;
    }

    bool finish(uint32_t token, int rc, uint64_t now) {
        if (!token || token != inFlight) return false;
        inFlight = 0;
        if (rc) {
            // A timeout may have partially changed hardware, even on a downshift.
            confirmed = false;
            ++failures;
            retryAt = failures < kAttemptLimit ? now + (20ull << (failures - 1u)) : 0;
            return false;
        }
        applied = target;
        confirmed = true;
        failures = 0;
        retryAt = 0;
        return true;
    }
};

static inline BusOppVote encodeBusOppVote(uint32_t ddrIdx, uint32_t llccIdx,
                                          const muyu_rpmh::BcmAux *mc0Opt = nullptr,
                                          const muyu_rpmh::BcmAux *sh0Opt = nullptr) {
    static constexpr muyu_rpmh::BcmAux kDefaultMc0 = {
        {'M', 'C', '0', '\0'}, muyu_thermal::kBcmMc0Addr, kDefaultMc0UnitBps, 16u, 0u
    };
    static constexpr muyu_rpmh::BcmAux kDefaultSh0 = {
        {'S', 'H', '0', '\0'}, muyu_thermal::kBcmSh0Addr, kDefaultSh0UnitBps, 16u, 1u
    };
    const muyu_rpmh::BcmAux mc0 = (mc0Opt && isValidBusBcmAux(*mc0Opt)) ? *mc0Opt : kDefaultMc0;
    const muyu_rpmh::BcmAux sh0 = (sh0Opt && isValidBusBcmAux(*sh0Opt)) ? *sh0Opt : kDefaultSh0;

    BusOppVote out{};
    out.ddrIdx = ddrIdx < MUYU_BUS_DDR_LEVEL_COUNT ? ddrIdx : (MUYU_BUS_DDR_LEVEL_COUNT - 1u);
    out.llccIdx = llccIdx < MUYU_BUS_LLCC_LEVEL_COUNT ? llccIdx : (MUYU_BUS_LLCC_LEVEL_COUNT - 1u);
    out.ddrMhz = muyu_bus_ddr_table_mhz()[out.ddrIdx];
    out.llccMhzX10 = muyu_bus_llcc_table_mhz_x10()[out.llccIdx];
    out.mc0Addr = mc0.addr;
    out.sh0Addr = sh0.addr;
    out.sh1Addr = muyu_thermal::kBcmSh1Addr;
    out.sh1Data = kSh1ActiveWord;

    const uint64_t mc0PeakBps = muyu_bus_ddr_capacity_kbps(out.ddrMhz) * 1000ull;
    const uint64_t mc0AvgBps = mc0PeakBps / 5ull; // ~20% AB ratio (matches verified SM8635 presets)
    const uint64_t sh0PeakBps = muyu_bus_llcc_capacity_kbps(out.llccMhzX10) * 1000ull;
    const uint64_t sh0AvgBps = sh0PeakBps / 6ull; // ~16.7% AB ratio

    out.mc0Data = muyu_rpmh::encodeBcmVoteBps(mc0, mc0AvgBps, mc0PeakBps, true);
    out.sh0Data = muyu_rpmh::encodeBcmVoteBps(sh0, sh0AvgBps, sh0PeakBps, true);
    out.railTier = railTierForBusOpps(out.ddrIdx, out.llccIdx);
    return out;
}

// Dual-profile DDR/LLCC hysteresis (without mutating MuyuBusArbiter.h's shared defaults):
// - Balanced/Battery: 8 ms rise debounce + 64 ms down-hold (prompt idle drop, parity with erhai).
// - Performance: 0 ms immediate ramp-up + 400 ms DDR down-hold (Z74 fast Perf BusDCVS).
static constexpr uint64_t kBusHystUpMs = 8ull;
static constexpr uint64_t kBusHystDownMs = 64ull;
static constexpr uint64_t kPerfBusHystUpMs = 0ull;
static constexpr uint64_t kPerfBusHystDownMs = 400ull;

static inline bool updateBusHysteresis(struct muyu_bus_hysteresis *h,
                                       const struct muyu_bus_decision *dec,
                                       uint64_t nowMs,
                                       uint64_t downHoldMs = kBusHystDownMs,
                                       uint64_t upHoldMs = kBusHystUpMs) {
    if (h == nullptr || dec == nullptr) return false;
    const uint32_t tgtDdr = dec->ddr_idx < MUYU_BUS_DDR_LEVEL_COUNT
        ? dec->ddr_idx : (MUYU_BUS_DDR_LEVEL_COUNT - 1u);
    const uint32_t tgtLlcc = dec->llcc_idx < MUYU_BUS_LLCC_LEVEL_COUNT
        ? dec->llcc_idx : (MUYU_BUS_LLCC_LEVEL_COUNT - 1u);
    if (!h->armed) {
        h->cur_ddr_idx = tgtDdr;
        h->cur_llcc_idx = tgtLlcc;
        h->up_pending = false;
        h->down_pending = false;
        h->armed = true;
        return true;
    }
    const bool wantUp = (tgtDdr > h->cur_ddr_idx) || (tgtLlcc > h->cur_llcc_idx);
    const bool wantDown = (tgtDdr < h->cur_ddr_idx) || (tgtLlcc < h->cur_llcc_idx);
    bool changed = false;
    if (wantUp) {
        h->down_pending = false;
        if (upHoldMs == 0ull) {
            if (tgtDdr > h->cur_ddr_idx) {
                h->cur_ddr_idx = tgtDdr;
                changed = true;
            }
            if (tgtLlcc > h->cur_llcc_idx) {
                h->cur_llcc_idx = tgtLlcc;
                changed = true;
            }
            h->up_pending = false;
        } else if (!h->up_pending) {
            h->up_pending = true;
            h->up_since_ms = nowMs;
        } else if (nowMs >= h->up_since_ms && (nowMs - h->up_since_ms) >= upHoldMs) {
            if (tgtDdr > h->cur_ddr_idx) {
                h->cur_ddr_idx = tgtDdr;
                changed = true;
            }
            if (tgtLlcc > h->cur_llcc_idx) {
                h->cur_llcc_idx = tgtLlcc;
                changed = true;
            }
            h->up_pending = false;
        }
    } else {
        h->up_pending = false;
    }
    if (!wantUp && wantDown) {
        if (!h->down_pending) {
            h->down_pending = true;
            h->down_since_ms = nowMs;
        } else if (nowMs >= h->down_since_ms && (nowMs - h->down_since_ms) >= downHoldMs) {
            if (tgtDdr < h->cur_ddr_idx) {
                h->cur_ddr_idx = tgtDdr;
                changed = true;
            }
            if (tgtLlcc < h->cur_llcc_idx) {
                h->cur_llcc_idx = tgtLlcc;
                changed = true;
            }
            h->down_pending = false;
        }
    } else {
        h->down_pending = false;
    }
    return changed;
}

// Safe 25 ms BusDCVS poll cadence for Profile::Performance while screen is on (!panelDark),
// eliminating the 250 ms BusDCVS ramp lag (~12 ms average reaction) without any splsched
// scheduler wakeup (thread_call_enter/thread_wakeup). Balanced/Battery and panelDark keep
// 50 ms interactive / 250 ms non-interactive, 200 ms darkPark / 1000 ms s2idle sleep.
static constexpr uint64_t kPerfScreenOnPollMs = 25ull;

static inline uint64_t governorPollIntervalMs(bool darkPark, bool sysSleeping,
                                              bool panelDark, bool interactive,
                                              bool perfMode) {
    if (darkPark && sysSleeping) return 1000ull;
    if (darkPark) return 200ull;
    if (perfMode && !panelDark) return kPerfScreenOnPollMs;
    if (interactive) return 50ull;
    return 250ull;
}

// Optional foreground AC policy. A runnable thread can move among the four
// A720s within a sample: the busiest core can then be well below 80%. Like
// sheng's bright/quiet test, distinguish peak and aggregate activity. Here
// the aggregate is P and X load in units of one fully occupied core (100).
// The existing 8/64 ms bus hysteresis and RPMh acknowledgement still apply.
// Only the existing governor thread samples or votes, never a scheduler hook.
struct CpuBusBurst {
    uint64_t sampleMs = 0;
    bool priorBusy = false;
    bool peak = false;
    bool tracking = false;

    // Mode 2 uses the existing display/Turnip hold interval. The GPU's
    // optional host bus vote is off on the stock A735 configuration, so a
    // zero vote alone cannot distinguish rendering from a CPU-only run.
    static constexpr bool allowed(unsigned mode, bool frames, bool touch, bool dragging) {
        return mode == 1u || (mode == 2u && !frames && !touch && !dragging);
    }

    void observe(uint64_t nowMs, bool eligible, bool fresh,
                 const muyu_thermal::CoreActivityDelta &act) {
        if (!eligible || !act.hasBusyPct || act.pBusyPct > 100u ||
            act.pMaxBusyPct > 100u || act.xBusyPct > 100u || act.eBusyPct > 100u) {
            *this = {};
            return;
        }
        // The same load estimate can be revisited during the 8 ms debounce.
        // Never qualify twice from one sample or extend an expired vote.
        if (nowMs < sampleMs || nowMs - sampleMs > 150u) *this = {};
        if (!fresh) return;
        const uint32_t sum = uint32_t(act.pBusyPct) * 4u + act.xBusyPct;
        const bool busy = sum >= 85u;
        peak = sum >= 150u || act.pMaxBusyPct >= 75u || act.xBusyPct >= 75u ||
               (busy && priorBusy && nowMs != sampleMs);
        priorBusy = busy;
        tracking = peak || sum >= 35u || act.eBusyPct >= 30u;
        sampleMs = nowMs;
    }

    uint64_t pollMs(uint64_t baseline, bool eligible) const {
        if (!eligible) return baseline;
        const uint64_t limit = tracking ? 50ull : 100ull;
        return baseline < limit ? baseline : limit;
    }
};

static inline uint64_t computeCpuBusVoteKbps(bool darkPark, bool high, bool mid,
                                             const muyu_thermal::CoreActivityDelta &act,
                                             bool perfProfile = false) {
    if (darkPark) return 0ull;
    if (high) {
        if (perfProfile) {
            if (act.hasBusyPct && (act.xBusyPct >= muyu_thermal::kPerfBusHighXBusyPct ||
                                   act.pBusyPct >= muyu_thermal::kPerfBusHighPBusyPct ||
                                   act.pMaxBusyPct >= muyu_thermal::kPerfBusHighPMaxBusyPct))
                return 60000000ull; // Performance 1T/MT burst -> 4224 MHz DDR + 1066 MHz LLCC
        }
        if (act.hasBusyPct && (act.xBusyPct >= 80u || act.pBusyPct >= 80u || act.pMaxBusyPct >= 80u))
            return 60000000ull; // saturated P-core / P-cluster / Prime -> 4224 MHz DDR headroom
        return 45000000ull;     // 3187 MHz alone; 3686/4224 MHz with concurrent display/GPU/UFS
    }
    if (mid) return 20000000ull; // 1555 MHz alone; 1708 MHz with display
    if (act.hasBusyPct && (act.eBusyPct >= 25u || act.pBusyPct >= 10u || act.xBusyPct >= 10u))
        return 10000000ull;      // 768 MHz DDR / 806 MHz LLCC light-active step
    return 0ull;
}

// SM8635 (muyu/cliffs) modest storage-I/O iowait boost floor assumptions
// (APC1 SRB=1 safe interactive/handoff knees; does NOT reuse input-boost or touch gTouchEvents):
//   dom0 (E-A520, cpu 0..2): 1478.4 MHz (~73% of 2016.0 MHz max)
//   dom1 (P-A720, cpu 3..6): 1593.6 MHz (~57% of 2803.2 MHz max)
//   dom2 (Prime-X4, cpu 7):  1651.2 MHz (~55% of 3014.4 MHz max)
// 待对照 muyu 实时 FDT/厂商模块核实 (live SM8635 OPP table / SRB rail floor / vendor iowait boost tuning).
static constexpr uint32_t kStorageBoostFloorKhz[3] = {1478400u, 1593600u, 1651200u};
static constexpr uint32_t kStorageBoostFloorPct[3] = {73u, 57u, 55u};
static constexpr uint64_t kStorageBoostDefaultTimeoutMs = 500ull; // safety lease; normal release is immediate via active=0
static constexpr uint64_t kStorageBoostMaxTimeoutMs = 5000ull;

struct StorageBoostPolicy {
    uint64_t untilMs = 0ull;   // 0 = disengaged; >0 = engaged until uptime ms deadline
    uint64_t engages = 0ull;
    uint64_t releases = 0ull;
    uint64_t expiries = 0ull;
    uint64_t rejectedSleep = 0ull;

    static inline uint64_t resolveTimeoutMs(uint64_t reqMs) {
        if (reqMs == 0ull) return kStorageBoostDefaultTimeoutMs;
        return reqMs > kStorageBoostMaxTimeoutMs ? kStorageBoostMaxTimeoutMs : reqMs;
    }

    // Returns true if state transitioned from disengaged/expired -> engaged.
    bool engage(uint64_t nowMs, bool blockedByPowerOrThermal, uint64_t reqTimeoutMs = 0ull) {
        if (blockedByPowerOrThermal) {
            __atomic_fetch_add(&rejectedSleep, 1ull, __ATOMIC_RELAXED);
            return false;
        }
        const uint64_t timeoutMs = resolveTimeoutMs(reqTimeoutMs);
        const uint64_t deadline = (nowMs > UINT64_MAX - timeoutMs) ? UINT64_MAX : (nowMs + timeoutMs);
        const uint64_t nonZeroDeadline = deadline ? deadline : 1ull;
        const uint64_t prev = __atomic_exchange_n(&untilMs, nonZeroDeadline, __ATOMIC_ACQ_REL);
        __atomic_fetch_add(&engages, 1ull, __ATOMIC_RELAXED);
        return prev == 0ull || nowMs >= prev;
    }

    // Returns true if a previously engaged boost was cleared.
    bool release() {
        const uint64_t prev = __atomic_exchange_n(&untilMs, 0ull, __ATOMIC_ACQ_REL);
        if (prev != 0ull) {
            __atomic_fetch_add(&releases, 1ull, __ATOMIC_RELAXED);
            return true;
        }
        return false;
    }

    // Returns active deadline ms, or 0 if disengaged/blocked/expired (clearing lazily via CAS).
    uint64_t activeUntilMs(uint64_t nowMs, bool blockedByPowerOrThermal) {
        uint64_t u = __atomic_load_n(&untilMs, __ATOMIC_ACQUIRE);
        if (u == 0ull) return 0ull;
        if (blockedByPowerOrThermal) {
            release();
            return 0ull;
        }
        if (nowMs >= u) {
            if (__atomic_compare_exchange_n(&untilMs, &u, 0ull, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                __atomic_fetch_add(&expiries, 1ull, __ATOMIC_RELAXED);
            }
            return 0ull;
        }
        return u;
    }

    uint32_t floorKhz(unsigned domain, uint64_t nowMs, uint32_t thermalCapKhz,
                      bool blockedByPowerOrThermal) {
        if (domain >= 3u) return 0u;
        if (!activeUntilMs(nowMs, blockedByPowerOrThermal)) return 0u;
        const uint32_t floor = kStorageBoostFloorKhz[domain];
        if (thermalCapKhz != 0u && thermalCapKhz < floor) return thermalCapKhz;
        return floor;
    }

    uint32_t floorPct(unsigned domain, uint64_t nowMs, uint32_t thermalCapPct,
                      bool blockedByPowerOrThermal) {
        if (domain >= 3u) return 0u;
        if (!activeUntilMs(nowMs, blockedByPowerOrThermal)) return 0u;
        const uint32_t floor = kStorageBoostFloorPct[domain];
        if (thermalCapPct != 0u && thermalCapPct < floor) return thermalCapPct;
        return floor;
    }
};

// Throttle touch/input signalChange() wakeups to 200 ms (<= 5 Hz, matching S8E PianoThermal)
// while still immediately advancing the frame-hold timestamp atomically on every input event.
static constexpr uint64_t kInputWakeThrottleMs = 200ull;

struct InputWakeThrottle {
    uint64_t lastWakeMs = 0ull;

    static inline void advanceFrameStamp(uint64_t *frameStampMs, uint64_t nowMs) {
        if (!frameStampMs) return;
        const uint64_t stamp = nowMs ? nowMs : 1ull;
        uint64_t prev = __atomic_load_n(frameStampMs, __ATOMIC_ACQUIRE);
        while (stamp > prev &&
               !__atomic_compare_exchange_n(frameStampMs, &prev, stamp, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        }
    }

    bool shouldWake(uint64_t nowMs, uint64_t *frameStampMs = nullptr) {
        advanceFrameStamp(frameStampMs, nowMs);
        const uint64_t stamp = nowMs ? nowMs : 1ull;
        uint64_t prev = __atomic_load_n(&lastWakeMs, __ATOMIC_ACQUIRE);
        for (;;) {
            if (prev != 0ull && (stamp < prev || (stamp - prev) < kInputWakeThrottleMs))
                return false;
            if (__atomic_compare_exchange_n(&lastWakeMs, &prev, stamp, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                return true;
        }
    }

    void reset() {
        __atomic_store_n(&lastWakeMs, 0ull, __ATOMIC_RELEASE);
    }
};

// Suppress redundant signalChange() wakeups when muyu-bus-vote leaves the effective
// bus arbitration decision (DDR/LLCC OPPs, display MM0 BW, GPU L3 BW) unchanged.
struct BusVoteChangeTracker {
#ifdef MUYU_THERMAL_POLICY_HOST_TEST
    std::mutex mtx{};
    bool initialized = true;
#else
    IOSimpleLock *lock = nullptr;
#endif
    bool valid = false;
    uint32_t ddrIdx = 0u;
    uint32_t llccIdx = 0u;
    uint64_t dispAvgKbps = 0ull;
    uint64_t dispPeakKbps = 0ull;
    uint64_t gpuKbps = 0ull;

    bool init() {
#ifdef MUYU_THERMAL_POLICY_HOST_TEST
        std::lock_guard<std::mutex> guard(mtx);
        initialized = true;
        return true;
#else
        if (__atomic_load_n(&lock, __ATOMIC_ACQUIRE) != nullptr)
            return true;
        IOSimpleLock *lk = IOSimpleLockAlloc();
        if (!lk)
            return false;
        IOSimpleLock *expected = nullptr;
        if (!__atomic_compare_exchange_n(&lock, &expected, lk, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            IOSimpleLockFree(lk);
        }
        return true;
#endif
    }

    void deinit() {
#ifdef MUYU_THERMAL_POLICY_HOST_TEST
        std::lock_guard<std::mutex> guard(mtx);
        valid = false;
        initialized = false;
#else
        IOSimpleLock *lk = __atomic_exchange_n(&lock, static_cast<IOSimpleLock *>(nullptr), __ATOMIC_ACQ_REL);
        if (lk) {
            const IOInterruptState st = IOSimpleLockLockDisableInterrupt(lk);
            valid = false;
            IOSimpleLockUnlockEnableInterrupt(lk, st);
            IOSimpleLockFree(lk);
        }
#endif
    }

    bool changed(const struct muyu_bus_decision &dec) {
#ifdef MUYU_THERMAL_POLICY_HOST_TEST
        std::lock_guard<std::mutex> guard(mtx);
        if (!initialized)
            return true;
#else
        IOSimpleLock *lk = __atomic_load_n(&lock, __ATOMIC_ACQUIRE);
        if (!lk)
            return true;
        const IOInterruptState st = IOSimpleLockLockDisableInterrupt(lk);
#endif
        const bool same = valid &&
            ddrIdx == dec.ddr_idx &&
            llccIdx == dec.llcc_idx &&
            dispAvgKbps == dec.disp_avg_kbps &&
            dispPeakKbps == dec.disp_peak_kbps &&
            gpuKbps == dec.gpu_kbps;
        if (!same) {
            valid = true;
            ddrIdx = dec.ddr_idx;
            llccIdx = dec.llcc_idx;
            dispAvgKbps = dec.disp_avg_kbps;
            dispPeakKbps = dec.disp_peak_kbps;
            gpuKbps = dec.gpu_kbps;
        }
#ifndef MUYU_THERMAL_POLICY_HOST_TEST
        IOSimpleLockUnlockEnableInterrupt(lk, st);
#endif
        return !same;
    }

    void observe(const struct muyu_bus_decision &dec) {
        (void)changed(dec);
    }

    void reset() {
#ifdef MUYU_THERMAL_POLICY_HOST_TEST
        std::lock_guard<std::mutex> guard(mtx);
        if (!initialized)
            return;
        valid = false;
#else
        IOSimpleLock *lk = __atomic_load_n(&lock, __ATOMIC_ACQUIRE);
        if (!lk)
            return;
        const IOInterruptState st = IOSimpleLockLockDisableInterrupt(lk);
        valid = false;
        IOSimpleLockUnlockEnableInterrupt(lk, st);
#endif
    }
};

// Cache AppleSmartBattery IOService lookup for 10 s instead of scanning IORegistry every 1 s.
static constexpr uint64_t kBatteryServiceCacheMs = 10000ull;
static constexpr uint64_t kBatteryBootMissRetryMs = 1000ull;
static constexpr uint64_t kBatteryBootGraceMs = 15000ull;

struct BatteryLookupCachePolicy {
    uint64_t nextLookupMs = 0ull;
    bool initialized = false;

    bool needsLookup(uint64_t nowMs, bool servicePresent, bool serviceInactive) {
        if (servicePresent && serviceInactive) return true;
        if (!initialized) return true;
        return nowMs >= nextLookupMs;
    }

    void recordResult(uint64_t nowMs, bool found) {
        initialized = true;
        const uint64_t ttl = found ? kBatteryServiceCacheMs
            : (nowMs < kBatteryBootGraceMs ? kBatteryBootMissRetryMs : kBatteryServiceCacheMs);
        nextLookupMs = (nowMs > UINT64_MAX - ttl) ? UINT64_MAX : (nowMs + ttl);
    }

    void reset() {
        nextLookupMs = 0ull;
        initialized = false;
    }
};

// App-launch boost (1500 ms on KAUTH_FILEOP_EXEC of .app/Contents/MacOS/ excluding
// XPCServices/frameworks, matching S8E PianoThermal; boot-arg muyu-launch-boost=0 disables).
// Targets SM8635 efficiency knees (E idx 9 @ 704 mV, P idx 13 @ 800 mV, X4 idx 12 @ 800 mV)
// and is gated off when thermal band >= 1 or on low-power/low-battery states.
static constexpr uint64_t kLaunchBoostDurationMs = 1500ull;
static constexpr uint32_t kLaunchBoostFloorKhz[3] = {1478400u, 2073600u, 2304000u};
static constexpr uint32_t kLaunchBoostFloorPct[3] = {65u, 70u, 72u};

static inline bool isAppLaunchPath(const char *p) {
    if (!p) return false;
    auto has = [p](const char *needle) {
        for (const char *s = p; *s; ++s) {
            const char *a = s, *b = needle;
            while (*a && *b && *a == *b) { ++a; ++b; }
            if (!*b) return true;
        }
        return false;
    };
    return has(".app/Contents/MacOS/") && !has("/XPCServices/") && !has(".framework/");
}

struct LaunchBoostPolicy {
    uint64_t untilMs = 0ull;
    uint64_t triggers = 0ull;
    uint64_t suppressed = 0ull;

    // Returns true if transitioned from inactive/expired -> active.
    bool trigger(uint64_t nowMs, bool blocked) {
        if (blocked) {
            __atomic_fetch_add(&suppressed, 1ull, __ATOMIC_RELAXED);
            return false;
        }
        const uint64_t deadline = (nowMs > UINT64_MAX - kLaunchBoostDurationMs)
            ? UINT64_MAX : (nowMs + kLaunchBoostDurationMs);
        const uint64_t nonZero = deadline ? deadline : 1ull;
        uint64_t prev = __atomic_load_n(&untilMs, __ATOMIC_ACQUIRE);
        const bool wasInactive = (prev == 0ull || nowMs >= prev);
        while (nonZero > prev &&
               !__atomic_compare_exchange_n(&untilMs, &prev, nonZero, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        }
        __atomic_fetch_add(&triggers, 1ull, __ATOMIC_RELAXED);
        return wasInactive;
    }

    void clear() {
        __atomic_store_n(&untilMs, 0ull, __ATOMIC_RELEASE);
    }

    uint64_t activeUntilMs(uint64_t nowMs, bool blocked) {
        uint64_t u = __atomic_load_n(&untilMs, __ATOMIC_ACQUIRE);
        if (u == 0ull) return 0ull;
        if (blocked) {
            clear();
            return 0ull;
        }
        if (nowMs >= u) {
            __atomic_compare_exchange_n(&untilMs, &u, 0ull, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
            return 0ull;
        }
        return u;
    }

    uint32_t floorKhz(unsigned domain, uint64_t nowMs, uint32_t thermalCapKhz, bool blocked) {
        if (domain >= 3u || !activeUntilMs(nowMs, blocked)) return 0u;
        const uint32_t floor = kLaunchBoostFloorKhz[domain];
        if (thermalCapKhz != 0u && thermalCapKhz < floor) return thermalCapKhz;
        return floor;
    }

    uint32_t floorPct(unsigned domain, uint64_t nowMs, uint32_t thermalCapPct, bool blocked) {
        if (domain >= 3u || !activeUntilMs(nowMs, blocked)) return 0u;
        const uint32_t floor = kLaunchBoostFloorPct[domain];
        if (thermalCapPct != 0u && thermalCapPct < floor) return thermalCapPct;
        return floor;
    }
};

} // namespace muyu_thermal_policy

#ifndef MUYU_THERMAL_POLICY_HOST_TEST

SYSCTL_DECL(_kern);
SYSCTL_DECL(_machdep);

extern "C" {
void native_gop_thermal_listen(IOService *) __attribute__((weak));
uint64_t native_gop_display_swaps(void) __attribute__((weak));
// Real ArmCpu kernel symbols (defined in ArmCpu.cpp inside kernelcollection.bin — do NOT weak-stub).
extern volatile uint64_t armcpu_ipi_interrupts;
extern volatile uint64_t armcpu_ipi_sent;
extern volatile uint32_t armcpu_core_timer[8];
extern volatile uint32_t armcpu_core_sgi[8];
extern volatile uint32_t armcpu_smp_requested;
extern volatile uint32_t armcpu_smp_running;
extern volatile uint32_t armcpu_smp_conduit;
extern volatile uint32_t armcpu_smp_step[8];
extern volatile uint32_t armcpu_smp_fail[8];
extern volatile int32_t armcpu_smp_psci_rc[8];
extern unsigned int processor_avail_count;

// XNU piano_rpmh_write_batch owns sm8750_rpmh_drv2_owner (APSS DRV-2 at 0x17a20000).
// Never take it recursively or program a TCS directly.
struct MuyuRpmhCmd {
    uint32_t addr;
    uint32_t data;
    uint32_t wait;
};
int piano_rpmh_write_batch(uint32_t state, const struct MuyuRpmhCmd *cmds, uint32_t count);
int piano_cpuidle_snapshot_ticks(uint64_t *now_out, uint64_t idle_out[8]) __attribute__((weak));
int piano_cpuidle_gov_get_mode(void) __attribute__((weak));
int piano_cpuidle_gov_set_mode(int mode) __attribute__((weak));
int piano_cpuidle_gov_snapshot(uint64_t out_domains[3][8], uint32_t *mode_out) __attribute__((weak));
kern_return_t sched_edge_mcore_set_profile(uint32_t profile) __attribute__((weak));
uint32_t sched_edge_mcore_get_profile(void) __attribute__((weak));
uint32_t sched_edge_mcore_get_dynamic(void) __attribute__((weak));
kern_return_t sched_edge_mcore_set_dynamic(uint32_t enable) __attribute__((weak));
uint64_t sched_edge_mcore_get_updates(void) __attribute__((weak));
int proc_selfpid(void);
}


class MuyuThermal : public IOService {
    OSDeclareDefaultStructors(MuyuThermal)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn setPowerState(unsigned long state, IOService *device) override;
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;
};

// Opt-in native macOS thermal pressure dispatcher state (muyu-thermal-level=1, default 0)
// and IOPMrootDomain dual publish (Thermal_Level_Warning + CPU_Power_Limits).
namespace {
uint32_t gThermalLevelEnabled = 0;
uint32_t gThermalIopmEnabled = 1;
uint32_t gThermalPressureLevel = muyu_thermal::pressure::kNominal;
IOLock *gPressureLock = nullptr;
const OSSymbol *gSymThermalWarning = nullptr;
const OSSymbol *gSymCpuPowerLimits = nullptr;
muyu_thermal::pressure::CritOverTempGuard gCritOverTemp;
muyu_thermal::pressure::IopmWarningGate gIopmWarningGate;
muyu_thermal::pressure::IopmPassiveWarningGate gIopmPassiveWarnGate;
muyu_thermal::pressure::IopmCpuLimitsGate gIopmCpuLimitsGate;
muyu_thermal::pressure::BgOffPrimePolicy gBgOffPrimePolicy;
muyu_thermal::pressure::DispatcherUse gDispatcherUse;
IOService *gSensorDispatcher = nullptr;
}  // namespace

// Native macOS thermalmonitord service (published only when boot-arg muyu-thermal-level=1).
class AppleSMCSensorDispatcher : public IOService {
    OSDeclareDefaultStructors(AppleSMCSensorDispatcher)
};

class AppleSMCSensorDispatcherUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleSMCSensorDispatcherUserClient)
    int32_t fPid = 0;

    static IOReturn sCount(OSObject *, void *, IOExternalMethodArguments *args)
    {
        if (!args) return kIOReturnBadArgument;
        args->scalarOutput[0] = muyu_thermal::pressure::kKeyCount;
        if (gPressureLock) {
            IOLockLock(gPressureLock);
            ++gDispatcherUse.counts;
            IOLockUnlock(gPressureLock);
        }
        return kIOReturnSuccess;
    }

    static IOReturn sKeys(OSObject *, void *, IOExternalMethodArguments *args)
    {
        if (!args || !args->structureOutput) return kIOReturnBadArgument;
        uint32_t keys[muyu_thermal::pressure::kSlots];
        muyu_thermal::pressure::fillKeys(keys);
        memcpy(args->structureOutput, keys, sizeof keys);
        if (gPressureLock) {
            IOLockLock(gPressureLock);
            ++gDispatcherUse.lists;
            IOLockUnlock(gPressureLock);
        }
        return kIOReturnSuccess;
    }

    static IOReturn sValues(OSObject *target, void *, IOExternalMethodArguments *args)
    {
        if (!args || !args->structureOutput) return kIOReturnBadArgument;
        const uint32_t level = __atomic_load_n(&gThermalPressureLevel, __ATOMIC_ACQUIRE);
        uint32_t values[muyu_thermal::pressure::kSlots];
        muyu_thermal::pressure::fillValues(values, level);
        memcpy(args->structureOutput, values, sizeof values);
        if (gPressureLock) {
            auto *self = static_cast<AppleSMCSensorDispatcherUserClient *>(target);
            IOLockLock(gPressureLock);
            gDispatcherUse.recordRead(self ? self->fPid : 0);
            IOLockUnlock(gPressureLock);
        }
        return kIOReturnSuccess;
    }

    static IOReturn sWrite(OSObject *, void *, IOExternalMethodArguments *args)
    {
        if (!args || !args->structureInput) return kIOReturnBadArgument;
        bool ok = false;
        if (gPressureLock) {
            IOLockLock(gPressureLock);
            ok = gDispatcherUse.recordWrite(static_cast<const uint8_t *>(args->structureInput),
                                            args->structureInputSize);
            IOLockUnlock(gPressureLock);
        }
        return ok ? kIOReturnSuccess : kIOReturnBadArgument;
    }

public:
    bool initWithTask(task_t task, void *security, UInt32 type) override
    {
        if (!gThermalLevelEnabled) return false;
        OSObject *ent = copyClientEntitlement(task, muyu_thermal::pressure::kEntitlement);
        const bool entitled = (ent == kOSBooleanTrue);
        OSSafeReleaseNULL(ent);
        if (!entitled) {
            if (gPressureLock) {
                IOLockLock(gPressureLock);
                ++gDispatcherUse.refused;
                IOLockUnlock(gPressureLock);
            }
            return false;
        }
        if (!IOUserClient::initWithTask(task, security, type)) return false;
        fPid = proc_selfpid();
        return true;
    }

    bool start(IOService *provider) override
    {
        if (!OSDynamicCast(AppleSMCSensorDispatcher, provider) || !IOUserClient::start(provider))
            return false;
        setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
        if (gPressureLock) {
            IOLockLock(gPressureLock);
            ++gDispatcherUse.opens;
            IOLockUnlock(gPressureLock);
        }
        return true;
    }

    IOReturn clientClose() override
    {
        if (gPressureLock) {
            IOLockLock(gPressureLock);
            ++gDispatcherUse.closes;
            IOLockUnlock(gPressureLock);
        }
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override
    {
        static const IOExternalMethodDispatch kMethods[muyu_thermal::pressure::kSelectors] = {
            {&AppleSMCSensorDispatcherUserClient::sCount, 0, 0, 1, 0},
            {&AppleSMCSensorDispatcherUserClient::sKeys, 0, 0, 0, muyu_thermal::pressure::kArrayBytes},
            {&AppleSMCSensorDispatcherUserClient::sValues, 0, 0, 0, muyu_thermal::pressure::kArrayBytes},
            {&AppleSMCSensorDispatcherUserClient::sWrite, 0, muyu_thermal::pressure::kWriteBytes, 0, 0},
        };
        if (selector >= muyu_thermal::pressure::kSelectors) {
            if (gPressureLock) {
                IOLockLock(gPressureLock);
                ++gDispatcherUse.unsupported;
                gDispatcherUse.lastUnsupported = selector;
                IOLockUnlock(gPressureLock);
            }
            return kIOReturnUnsupported;
        }
        return IOUserClient::externalMethod(selector, args,
                                            const_cast<IOExternalMethodDispatch *>(&kMethods[selector]),
                                            this, nullptr);
    }
};
OSDefineMetaClassAndStructors(AppleSMCSensorDispatcher, IOService)
OSDefineMetaClassAndStructors(AppleSMCSensorDispatcherUserClient, IOUserClient)

OSDefineMetaClassAndStructors(MuyuThermal, IOService)

namespace {

unsigned bootArg(const char *name, unsigned fallback)
{
    unsigned value = fallback;
    PE_parse_boot_argn(name, &value, sizeof value);
    return value;
}

// SM8635 (cliffs) Qualcomm EPSS cpufreq domains (verified from live qcom,cpufreq-hw/reg & qcom-cpufreq-hw-debug.ko):
//   domain 0 (CPU 0..2, Cortex-A520):    0x17d91000 (3 cores)
//   domain 1 (CPU 3..6, Cortex-A720):    0x17d92000 (4 cores)
//   domain 2 (CPU 7,    Cortex-X4):      0x17d93000 (1 core)
// Offsets: ENABLE=0x00, DOMAIN_STATE=0x20 (low 8 bits = live L_VAL), DCVS_CTRL=0xB0 (bit 0 = per_core_dcvs),
//          FREQ_LUT=0x100 (4B stride), PERF_STATE=0x320 (+ i*4 per core when per_core_dcvs).
static constexpr uint64_t kEpssBase[3] = {0x17d91000ull, 0x17d92000ull, 0x17d93000ull};
static constexpr const char *kEpssName[3] = {"E-A520", "P-A720", "Prime-X4"};
static constexpr unsigned kEpssCores[3] = {3u, 4u, 1u};
static constexpr uint32_t kRegEnable = 0x000u;
static constexpr uint32_t kRegDebugStatus = 0x01cu;
static constexpr uint32_t kRegDomainState = 0x020u;
static constexpr uint32_t kRegDcvsCtrl = 0x0b0u;
static constexpr uint32_t kRegDebugSrb = 0x0bcu;
static constexpr uint32_t kRegFreqLut = 0x100u;
static constexpr uint32_t kRegPerfState = 0x320u;
static constexpr unsigned kMaxLut = 40u;

static int gCpuGovernor = 0; // 0 = legacy polling governor (default), 1 = scheduler-driven PELT governor
static int gCpuGovernorBootPending = 0; // set when muyu-cpu-governor=1 at boot; activated once EPSS fastSwitchReady
static int gCpuDeadlineDvfs = 0; // 0 = telemetry only (default OFF), 1 = frame-deadline DVFS floor in gov1
static int gEdgeFrameRole = 0;   // 0 = off (default), 1 = work-interval thread-role floor & uclamp hint
static int gEdgeThreePset = 0;   // 0 = off (default), 1 = diagnostic-only selectCluster() telemetry (csw cannot migrate threads)
static int gBgQosEcorePin = 0;   // 0 = off (default), 1 = diagnostic-only BG/Util E-core pin telemetry (csw cannot migrate threads)
static int gBgOffPrime = 1;      // 1 = on (default), sched_perfcontrol_inherit_recommendation_from_tg(UTILITY/BACKGROUND, false); 0 = off
static int gStorageBoostEnabled = 1; // 1 = on (default), "muyu-storage-boost" modest CPU floor during active UFS I/O (boot-arg muyu-storage-boost=0 disables)
static muyu_thermal_policy::StorageBoostPolicy gStorageBoost;
static struct sysctl_oid gStorageBoostOid;
static int gLaunchBoostEnabled = 1; // 1 = on (default), KAUTH_FILEOP_EXEC 1500 ms app-launch boost (boot-arg muyu-launch-boost=0 disables)
static muyu_thermal_policy::LaunchBoostPolicy gLaunchBoost;
static kauth_listener_t gLaunchListener = nullptr;
static muyu_thermal_policy::InputWakeThrottle gInputWakeThrottle;
static muyu_thermal_policy::BusVoteChangeTracker gBusVoteTracker;
static int gL3EpssEnabled = 1;       // 1 = on (default), SM8635 independent L3 EPSS scaling (boot-arg muyu-l3-epss=0 disables)
static uint32_t gL3EpssReady = 0u;
static uint32_t gL3ForceReapply = 0u;
static struct sysctl_oid gL3EpssOid;
static IOMemoryMap *gL3EpssMap = nullptr;
static muyu_l3::Controller gL3Ctrl{};
static int gCpuidleGovEnable = 0;    // A4: 0 = legacy/disabled, 1 = predictive (wired to piano_pm when kernel hook present; rollback muyu-cpuidle-gov=0)
static int gEdgeDynamicEnable = 1;   // Dynamic sched_edge CLPC-like feedback (boot-arg armcpu-edge-dynamic=0 restores static v-z68d defaults)
static muyu_sched_edge::Controller gSchedEdgeCtrl{};
static int gTimerRegistryEnable = 1; // A3: 1 = record periodic timer fires in gTimerRegistry by default (boot-arg muyu-timer-registry=0 disables)
static int gTimerGovLoopSlot = -1;
static struct muyu_cpuidle_gov gCpuidleGov;
static struct muyu_timer_registry gTimerRegistry = MUYU_TIMER_REGISTRY_INIT;
static uint32_t gParked = 0;
static uint32_t gPanelDark = 0;
static int gCpuCapEff = 0;   // 0 = use boot-arg muyu-cpufreq; 15..100 overrides dom0 (E-A520) ceiling
static int gCpuCapPerf = 0;  // 0 = use boot-arg muyu-cpufreq-perf; 15..100 overrides dom1 (P-A720) ceiling
static int gCpuCapPrime = 0; // 0 = use boot-arg muyu-cpufreq-prime; 15..100 overrides dom2 (Prime-X4) ceiling
static int gPowerMode = 0;   // kern.muyu_power_mode: 0=auto, 1=low, 2=high
static uint32_t gInputBoostKhz[3] = {
    muyu_thermal::governor::kSm8635InputBoostKhz[0],
    muyu_thermal::governor::kSm8635InputBoostKhz[1],
    muyu_thermal::governor::kSm8635InputBoostKhz[2],
};
static uint32_t gForceLegacyReapply = 0;
static uint32_t gForceThermalSample = 0;
static struct sysctl_oid gPowerModeOid;
static struct sysctl_oid gGovOid;
static struct sysctl_oid gInputBoostKhzOid;
static struct sysctl_oid gDeadlineDvfsOid;
static struct sysctl_oid gEdgeFrameRoleOid;
static struct sysctl_oid gEdgeThreePsetOid;
static struct sysctl_oid gBgQosEcorePinOid;
static struct sysctl_oid gBgOffPrimeOid;
static struct sysctl_oid gCpuidleGovOid;
static struct sysctl_oid gCpuidleGovStatsOid;
static struct sysctl_oid gEdgeDynamicOid;
static struct sysctl_oid gEdgeProfileOid;
static struct sysctl_oid gTimerRegistryOid;
static struct sysctl_oid gTimersOid;
static struct sysctl_oid gCapEffOid;
static struct sysctl_oid gCapPerfOid;
static struct sysctl_oid gCapPrimeOid;
static IOLock *gGovSwitchLock = nullptr;
static IOService *gThermalService = nullptr;
static IOMemoryMap *gEpssMaps[3] = {};

// Confines UTILITY and BACKGROUND thread groups off Prime-X4 via XNU's real
// sched_perfcontrol_inherit_recommendation_from_tg(UTILITY/BACKGROUND, false) API
// (ref: yzddmr6/onepluspad-2pro-macos Sm8750Thermal.cpp:376-377). Opt-in via boot-arg
// muyu-bg-off-prime=1 or runtime sysctl machdep.muyu_bg_off_prime=1.
static void applyBgOffPrimePolicy(IOService *svc)
{
    if (!gPressureLock) return;
    const int desired = __atomic_load_n(&gBgOffPrime, __ATOMIC_ACQUIRE);
    bool inherit = true;
    bool apply = false;
    IOLockLock(gPressureLock);
    apply = gBgOffPrimePolicy.evaluate(desired, &inherit);
    IOLockUnlock(gPressureLock);
    if (!apply) return;
    sched_perfcontrol_inherit_recommendation_from_tg(PERFCONTROL_CLASS_UTILITY, inherit);
    sched_perfcontrol_inherit_recommendation_from_tg(PERFCONTROL_CLASS_BACKGROUND, inherit);
    if (svc) svc->setProperty("BgOffPrime", !inherit);
    IOLog("MuyuThermal: bg-off-prime=%u (UTILITY/BACKGROUND inherit_from_tg=%u)\n",
          !inherit ? 1u : 0u, inherit ? 1u : 0u);
}

static uint32_t computeActiveCpuSpeedLimitPct(const muyu_thermal::CpuEpssTargets &caps,
                                              bool missingHot, bool emergency);

// Dual-publishes Thermal_Level_Warning and CPU_Power_Limits to IOPMrootDomain
// (ref: yzddmr6/onepluspad-2pro-macos Sm8750Thermal.cpp:381-419).
// - When muyu-thermal-level=1: Thermal_Level_Warning uses IopmWarningGate (0/100/110 + kIOPMOverTemp).
// - When muyu-thermal-level=0: Thermal_Level_Warning uses non-trapping 0/5/10 levels.
// - In both modes: CPU_Power_Limits publishes CPU_Speed_Limit / CPU_Available_CPUs / CPU_Scheduler_Limit=100.
static __attribute__((noinline)) void publishIopmThermalDual(IOService *svc, uint32_t thermalState, uint32_t pLevel,
                                   uint32_t speedLimitPct, uint64_t nowMs)
{
    if (svc) svc->setProperty("cpu-speed-limit", uint64_t(speedLimitPct), 32);
    if (!gThermalIopmEnabled || !gPressureLock) return;
    IOPMrootDomain *root = IOService::getPMRootDomain();
    if (!root) return;

    if (gThermalLevelEnabled) {
        IOLockLock(gPressureLock);
        const int32_t prevVal = gIopmWarningGate.notifiedVal;
        const auto d = gIopmWarningGate.step(pLevel, nowMs);
        IOLockUnlock(gPressureLock);
        if (d.emitWarning && gSymThermalWarning) {
            if (root->systemPowerEventOccurred(gSymThermalWarning, d.warningValue) == kIOReturnSuccess) {
                if (svc) svc->setProperty("thermal-warning-level", uint64_t(d.warningValue), 32);
                IOLog("MuyuThermal: pressure=%u (%s) -> iopm=%u\n",
                      pLevel, muyu_thermal::pressure::levelName(pLevel), d.warningValue);
            } else {
                IOLockLock(gPressureLock);
                if (gIopmWarningGate.notifiedVal == static_cast<int32_t>(d.warningValue))
                    gIopmWarningGate.rollbackWarning(prevVal);
                IOLockUnlock(gPressureLock);
            }
        }
        if (d.emitOverTemp) {
            IOLog("MuyuThermal: sustained critical overtemp, emitting kIOPMOverTemp\n");
            root->receivePowerNotification(kIOPMOverTemp);
        }
    } else if (gSymThermalWarning) {
        uint32_t warnVal = 0u;
        bool emit = false;
        IOLockLock(gPressureLock);
        emit = gIopmPassiveWarnGate.shouldEmit(thermalState, &warnVal);
        IOLockUnlock(gPressureLock);
        if (emit && root->systemPowerEventOccurred(gSymThermalWarning, warnVal) == kIOReturnSuccess) {
            IOLockLock(gPressureLock);
            gIopmPassiveWarnGate.commit(warnVal);
            IOLockUnlock(gPressureLock);
            if (svc) svc->setProperty("thermal-warning-level", uint64_t(warnVal), 32);
        }
    }

    if (gSymCpuPowerLimits) {
        const uint32_t onlineCpus = processor_avail_count ? uint32_t(processor_avail_count) : 8u;
        bool emitLimits = false;
        IOLockLock(gPressureLock);
        emitLimits = gIopmCpuLimitsGate.shouldEmit(speedLimitPct, onlineCpus, thermalState);
        IOLockUnlock(gPressureLock);
        if (emitLimits) {
            OSDictionary *limits = OSDictionary::withCapacity(3);
            OSNumber *speedNum = OSNumber::withNumber(uint64_t(speedLimitPct), 32);
            OSNumber *cpusNum = OSNumber::withNumber(uint64_t(onlineCpus), 32);
            OSNumber *schedNum = OSNumber::withNumber(100ULL, 32);
            if (limits && speedNum && cpusNum && schedNum) {
                limits->setObject(kIOPMCPUPowerLimitProcessorSpeedKey, speedNum);
                limits->setObject(kIOPMCPUPowerLimitProcessorCountKey, cpusNum);
                limits->setObject(kIOPMCPUPowerLimitSchedulerTimeKey, schedNum);
                if (root->systemPowerEventOccurred(gSymCpuPowerLimits, limits) == kIOReturnSuccess) {
                    IOLockLock(gPressureLock);
                    gIopmCpuLimitsGate.commit(speedLimitPct, onlineCpus, thermalState);
                    IOLockUnlock(gPressureLock);
                }
            }
            OSSafeReleaseNULL(schedNum);
            OSSafeReleaseNULL(cpusNum);
            OSSafeReleaseNULL(speedNum);
            OSSafeReleaseNULL(limits);
        }
    }
}

using namespace muyu_thermal;
#include "SchedulerCallbacks.inc"

static uint32_t computeActiveCpuSpeedLimitPct(const muyu_thermal::CpuEpssTargets &caps,
                                              bool missingHot, bool emergency)
{
    uint32_t minPct = 100u;
    bool haveDom = false;
    for (unsigned d = 0; d < 3u; ++d) {
        const uint32_t cnt = __atomic_load_n(&schedState.domains[d].count, __ATOMIC_ACQUIRE);
        if (!cnt) continue;
        haveDom = true;
        const uint32_t rawPct = (missingHot || emergency) ? muyu_thermal::kEmergCpuPct : caps.pct[d];
        const unsigned idx = (rawPct == 0u) ? (cnt - 1u) : muyu_thermal::targetLutIndex(cnt, rawPct);
        const uint32_t pct = muyu_thermal::pressure::cpuSpeedLimitPercent(
            schedState.domains[d].levels[idx].khz, schedState.domains[d].levels[cnt - 1u].khz);
        if (pct < minPct) minPct = pct;
    }
    return haveDom ? minPct : muyu_thermal::pressure::domainSpeedLimitFromPct(caps.pct, missingHot, emergency);
}

static IOMemoryMap *mapMmioWindow(uint64_t phys, uint32_t bytes)
{
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, bytes);
    if (!mem)
        return nullptr;
    IOMemoryMap *map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    return map;
}

static __attribute__((noinline)) void dumpEpssFloorRegistersOnce(unsigned d, const volatile uint32_t *regs, uint32_t liveMhz,
                                       uint32_t targetMhz, bool postBoot)
{
    static bool dumped[2][3] = {};
    const unsigned bucket = postBoot ? 1u : 0u;
    if (d >= 3u || dumped[bucket][d] || !regs)
        return;
    dumped[bucket][d] = true;

    // SM8635 live.fdt qcom,link-list + EPSS reg verified safe register whitelist inside the 4 KiB EPSS domain page.
    static constexpr uint16_t kSafeOffs[] = {
        0x014u, 0x024u, 0x028u, 0x02cu, 0x030u, 0x034u, 0x038u, 0x03cu,
        0x040u, 0x044u, 0x048u, 0x04cu, 0x050u, 0x054u, 0x058u, 0x05cu,
        0x060u, 0x064u, 0x068u, 0x06cu, 0x070u, 0x074u, 0x078u,
        0x080u, 0x084u, 0x088u, 0x08cu, 0x090u, 0x0b8u,
        0x0d0u, 0x0d4u, 0x0d8u, 0x0dcu, 0x0e0u, 0x0e4u, 0x0e8u, 0x0ecu, 0x0f0u,
        0x300u, 0x304u, 0x308u, 0x30cu, 0x310u,
        0x34cu, 0x350u, 0x360u, 0x364u, 0x368u, 0x36cu, 0x370u,
        0x3b0u, 0x3b4u, 0x3b8u, 0x3bcu, 0x3c0u, 0x3c4u,
        0x3e0u, 0x3e4u, 0x404u, 0x408u, 0x40cu,
        0x420u, 0x430u, 0x450u, 0x470u,
    };

    char line[168] = {};
    size_t pos = 0;
    unsigned chunk = 0;
    const char *phase = postBoot ? "post30s" : "boot";
    for (uint16_t off : kSafeOffs) {
        const uint32_t v = regs[off / 4u];
        if (!v)
            continue;
        char entry[24];
        const int elen = snprintf(entry, sizeof entry, "%03x=%#x", unsigned(off), v);
        if (elen <= 0)
            continue;
        if (pos + (pos ? 1u : 0u) + size_t(elen) >= sizeof(line)) {
            IOLog("MuyuCpuFreq(floor-dump:%s): dom%u (%s) live=%uMHz > req=%uMHz [%u] %s\n",
                  phase, d, kEpssName[d], liveMhz, targetMhz, chunk++, line);
            pos = 0;
            line[0] = '\0';
        }
        const int wrote = snprintf(line + pos, sizeof(line) - pos, "%s%s", pos ? " " : "", entry);
        if (wrote > 0 && size_t(wrote) < sizeof(line) - pos)
            pos += size_t(wrote);
    }
    if (pos > 0) {
        IOLog("MuyuCpuFreq(floor-dump:%s): dom%u (%s) live=%uMHz > req=%uMHz [%u] %s\n",
              phase, d, kEpssName[d], liveMhz, targetMhz, chunk, line);
    } else if (chunk == 0) {
        IOLog("MuyuCpuFreq(floor-dump:%s): dom%u (%s) live=%uMHz > req=%uMHz [all zero]\n",
              phase, d, kEpssName[d], liveMhz, targetMhz);
    }
}

static __attribute__((noinline)) void applyCpuEpssMapped(const char *tag, IOMemoryMap *const maps[3], const uint32_t targetPct[3],
                               bool allowLower, bool logUnchanged, bool quiet = false, bool postBoot = false)
{
    auto lvalMhz = [](uint32_t lval) -> uint32_t { return (lval * 192u + 5u) / 10u; };
    for (unsigned d = 0; d < 3u; ++d) {
        if (!maps[d])
            continue;
        const unsigned domPct = targetPct ? targetPct[d] : 0u;
        auto *regs = reinterpret_cast<volatile uint32_t *>(maps[d]->getVirtualAddress());
        const uint32_t enable = regs[kRegEnable / 4];
        const uint32_t dbgBefore = regs[kRegDebugStatus / 4];
        const uint32_t domBefore = regs[kRegDomainState / 4];
        const uint32_t dcvsCtrl = regs[kRegDcvsCtrl / 4];
        const uint32_t dbgSrb = regs[kRegDebugSrb / 4];
        const bool perCore = (dcvsCtrl & 1u) != 0u;
        uint32_t slotBefore[4] = {};
        for (unsigned i = 0; i < kEpssCores[d] && i < 4u; ++i)
            slotBefore[i] = regs[(kRegPerfState / 4) + i] & 0xffu;
        const uint32_t perfBefore = slotBefore[0];
        uint32_t lutLval[kMaxLut] = {};
        unsigned count = 0;
        for (unsigned i = 0; i < kMaxLut; ++i) {
            const uint32_t lval = regs[(kRegFreqLut / 4) + i] & 0xffu;
            if (!lval)
                break;
            if (count > 0 && lval == lutLval[count - 1])
                break;
            lutLval[count++] = lval;
        }
        bool anyExtraVote = false;
        for (unsigned i = 1u; i < kEpssCores[d] && i < 4u; ++i) {
            if (slotBefore[i] > 0u && slotBefore[i] < count)
                anyExtraVote = true;
        }
        const unsigned slots = (perCore || anyExtraVote) ? kEpssCores[d] : 1u;
        const uint32_t liveMhzBefore = lvalMhz(domBefore & 0xffu);
        const uint32_t maxMhz = count ? lvalMhz(lutLval[count - 1]) : 0;
        if (domPct && (enable & 1u) && count >= 2u) {
            const unsigned targetIdx = muyu_thermal::targetLutIndex(count, domPct);
            const uint32_t curIdx = perfBefore;
            const uint32_t targetMhz = lvalMhz(lutLval[targetIdx]);
            bool needRaise = liveMhzBefore < targetMhz;
            bool needLower = false;
            for (unsigned i = 0; i < slots; ++i) {
                if (slotBefore[i] >= count || slotBefore[i] < targetIdx)
                    needRaise = true;
                if (allowLower && slotBefore[i] > targetIdx)
                    needLower = true;
            }
            if (needRaise || needLower) {
                // If slot 0 already holds targetIdx while DOMAIN_STATE is stuck lower,
                // step down all active slots by 1 first so EPSS latches a fresh upward transition.
                // Release FcGuard (IRQ-disabled spinlock) BEFORE IODelay(100) so no core stalls IRQ-off.
                if (!needLower && curIdx == targetIdx && liveMhzBefore < targetMhz && targetIdx > 0u) {
                    if (schedState.fcLock[d]) {
                        FcGuard guard(schedState.fcLock[d]);
                        for (unsigned i = 0; i < slots; ++i)
                            regs[(kRegPerfState / 4) + i] = targetIdx - 1u;
                        __asm__ volatile("dsb sy" ::: "memory");
                    } else {
                        for (unsigned i = 0; i < slots; ++i)
                            regs[(kRegPerfState / 4) + i] = targetIdx - 1u;
                        __asm__ volatile("dsb sy" ::: "memory");
                    }
                    IODelay(100);
                }
                if (schedState.fcLock[d]) {
                    FcGuard guard(schedState.fcLock[d]);
                    for (unsigned i = 0; i < slots; ++i)
                        regs[(kRegPerfState / 4) + i] = targetIdx;
                    __asm__ volatile("dsb sy" ::: "memory");
                } else {
                    for (unsigned i = 0; i < slots; ++i)
                        regs[(kRegPerfState / 4) + i] = targetIdx;
                    __asm__ volatile("dsb sy" ::: "memory");
                }
                if (!quiet) {
                    IOSleep(5);
                    const uint32_t domAfter = regs[kRegDomainState / 4];
                    const uint32_t dbgAfter = regs[kRegDebugStatus / 4];
                    uint32_t slotAfter[4] = {};
                    for (unsigned i = 0; i < kEpssCores[d] && i < 4u; ++i)
                        slotAfter[i] = regs[(kRegPerfState / 4) + i] & 0xffu;
                    const uint32_t liveAfter = lvalMhz(domAfter & 0xffu);
                    IOLog("MuyuCpuFreq(%s): dom%u (%s) en=%#x dcvs=%#x slots=%u lut=%u max=%uMHz idx %u->%u live %uMHz->%uMHz (req=%uMHz s=%u/%u/%u/%u dbg=%#x->%#x srb=%#x)\n",
                          tag, d, kEpssName[d], enable, dcvsCtrl, slots, count, maxMhz, curIdx, slotAfter[0],
                          liveMhzBefore, liveAfter, targetMhz, slotAfter[0], slotAfter[1], slotAfter[2], slotAfter[3],
                          dbgBefore, dbgAfter, dbgSrb);
                    if (liveAfter > targetMhz)
                        dumpEpssFloorRegistersOnce(d, regs, liveAfter, targetMhz, postBoot);
                }
            } else if (logUnchanged && !quiet) {
                IOLog("MuyuCpuFreq(%s): dom%u (%s) en=%#x dcvs=%#x slots=%u lut=%u max=%uMHz idx=%u live=%uMHz (already at req %uMHz s=%u/%u/%u/%u dbg=%#x srb=%#x)\n",
                      tag, d, kEpssName[d], enable, dcvsCtrl, slots, count, maxMhz, curIdx, liveMhzBefore, targetMhz,
                      slotBefore[0], slotBefore[1], slotBefore[2], slotBefore[3], dbgBefore, dbgSrb);
                if (liveMhzBefore > targetMhz)
                    dumpEpssFloorRegistersOnce(d, regs, liveMhzBefore, targetMhz, postBoot);
            }
        } else if (logUnchanged && !quiet) {
            IOLog("MuyuCpuFreq(%s): dom%u (%s) en=%#x dcvs=%#x slots=%u lut=%u max=%uMHz idx=%u live=%uMHz (read-only s=%u/%u/%u/%u dbg=%#x srb=%#x)\n",
                  tag, d, kEpssName[d], enable, dcvsCtrl, slots, count, maxMhz, perfBefore, liveMhzBefore,
                  slotBefore[0], slotBefore[1], slotBefore[2], slotBefore[3], dbgBefore, dbgSrb);
        }
    }
}

struct RpmhDynamicRails {
    bool valid = false;
    uint32_t cxAddr = 0;
    uint32_t mxAddr = 0;
    uint32_t cxHlvl[3] = {};
    uint32_t mxHlvl[3] = {};
    uint32_t cxVlvl[3] = {};
    uint32_t mxVlvl[3] = {};
};
RpmhDynamicRails gDynamicRails{};

struct RpmhDynamicBusBcms {
    bool validMc0 = false;
    bool validSh0 = false;
    muyu_rpmh::BcmAux mc0{};
    muyu_rpmh::BcmAux sh0{};
};
RpmhDynamicBusBcms gDynamicBusBcms{};

struct RpmhDynamicMm0 {
    bool probed = false;
    bool valid = false;
    muyu_rpmh::BcmAux bcm{};
};
RpmhDynamicMm0 gDynamicMm0{};
static uint32_t gMm0VoteEnabled = 1u; // boot-arg muyu-mm0-vote=0 opts out
static IOLock *gMm0Lock = nullptr;
static uint32_t gMm0LastWord = 0u;
static bool gMm0HasVoted = false;
static uint64_t uptimeMs();
static muyu_thermal::ScanoutFloor gScanoutFloor{};
static uint64_t gMm0ModeFloorAvgBps = 0ull;
static uint64_t gMm0ModeFloorPeakBps = 0ull;

static void cacheMm0Bcm(const muyu_rpmh::BcmAux &mm0)
{
    if (mm0.addr == 0u || mm0.unit == 0u)
        return;
    IOLock *lk = __atomic_load_n(&gMm0Lock, __ATOMIC_ACQUIRE);
    bool logged = false;
    if (lk) {
        IOLockLock(lk);
        gDynamicMm0.probed = true;
        if (!gDynamicMm0.valid) {
            gDynamicMm0.bcm = mm0;
            gDynamicMm0.valid = true;
            logged = true;
        }
        IOLockUnlock(lk);
    } else {
        gDynamicMm0.probed = true;
        if (!gDynamicMm0.valid) {
            gDynamicMm0.bcm = mm0;
            gDynamicMm0.valid = true;
            logged = true;
        }
    }
    if (logged) {
        IOLog("MuyuRpmh(mm0-bcm): %s(%#x) unit=%u width=%u vcd=%u\n",
              mm0.name, mm0.addr, mm0.unit, unsigned(mm0.width), unsigned(mm0.vcd));
    }
}

static bool ensureMm0BcmCached()
{
    IOLock *lk = __atomic_load_n(&gMm0Lock, __ATOMIC_ACQUIRE);
    if (lk) {
        IOLockLock(lk);
        const bool done = gDynamicMm0.probed;
        const bool ok = gDynamicMm0.valid;
        IOLockUnlock(lk);
        if (done) return ok;
    } else if (gDynamicMm0.probed) {
        return gDynamicMm0.valid;
    }

    constexpr uint64_t kCmdDbPhys = 0x81C60000ull;
    constexpr uint32_t kCmdDbBytes = 0x20000u;
    IOMemoryMap *dbMap = mapMmioWindow(kCmdDbPhys, kCmdDbBytes);
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
    muyu_rpmh::BcmAux mm0{};
    bool found = false;
    const bool readOk = (dbMap != nullptr && db != nullptr);
    if (readOk) {
        auto *dbWords = reinterpret_cast<volatile const uint32_t *>(dbMap->getVirtualAddress());
        for (uint32_t i = 0; i < kCmdDbBytes / 4u; ++i) {
            const uint32_t w = dbWords[i];
            memcpy(db + 4u * i, &w, 4u);
        }
        muyu_rpmh::BcmAux bcms[32] = {};
        const unsigned bcnt = muyu_rpmh::parseBcmRange(db, kCmdDbBytes, 0x50000u, 0x50070u, bcms, 32u);
        found = muyu_rpmh::findBcmByName(bcms, bcnt, "MM0", mm0);
    }
    if (db)
        IOFreeData(db, kCmdDbBytes);
    if (dbMap)
        dbMap->release();
    if (found) {
        cacheMm0Bcm(mm0);
    } else if (readOk) {
        if (lk) {
            IOLockLock(lk);
            gDynamicMm0.probed = true;
            IOLockUnlock(lk);
        } else {
            gDynamicMm0.probed = true;
        }
    }
    return found;
}

static __attribute__((noinline)) int applyMm0Vote(IOService *svc, uint64_t avgBps, uint64_t peakBps, const char *reason,
                        uint32_t *wordOut = nullptr, uint32_t *addrOut = nullptr, bool forceWrite = false)
{
    if (!__atomic_load_n(&gMm0VoteEnabled, __ATOMIC_ACQUIRE)) {
        if (wordOut) *wordOut = 0u;
        if (addrOut) *addrOut = 0u;
        return 0;
    }
    IOLock *lk = __atomic_load_n(&gMm0Lock, __ATOMIC_ACQUIRE);
    if (!lk)
        return -ENODEV;
    if (!ensureMm0BcmCached())
        return -ENODEV;

    IOLockLock(lk);
    if (!gDynamicMm0.valid) {
        IOLockUnlock(lk);
        return -ENODEV;
    }
    gScanoutFloor.constrain(uptimeMs(), avgBps, peakBps);
    const muyu_rpmh::BcmAux bcm = gDynamicMm0.bcm;
    const uint32_t word = muyu_rpmh::encodeBcmVoteBps(bcm, avgBps, peakBps, true);
    if (wordOut) *wordOut = word;
    if (addrOut) *addrOut = bcm.addr;
    if (!forceWrite && gMm0HasVoted && word == gMm0LastWord) {
        IOLockUnlock(lk);
        return 0;
    }
    const MuyuRpmhCmd cmd = {bcm.addr, word, 1u};
    const int kr = piano_rpmh_write_batch(muyu_thermal::kRpmhStateActive, &cmd, 1u);
    if (kr == 0) {
        gMm0LastWord = word;
        gMm0HasVoted = true;
    }
    IOLockUnlock(lk);

    if (svc) {
        svc->setProperty("Mm0VoteWord", word, 32);
        svc->setProperty("Mm0VoteResult", static_cast<uint32_t>(kr), 32);
    }
    IOLog("MuyuRpmh(mm0): %s addr=%#x word=%#x avg=%llu peak=%llu kr=%d\n",
          reason ? reason : "vote", bcm.addr, word,
          (unsigned long long)avgBps, (unsigned long long)peakBps, kr);
    return kr;
}

static __attribute__((noinline)) void probeSm8635RpmhBootVotesOnce(IOMemoryMap *const epssMaps[3])
{
    static bool done = false;
    if (done)
        return;
    done = true;

    muyu_rpmh::ArcAux cxArc{}, mxArc{}, mxcArc{}, mmcxArc{};

    // Read-only snapshot of cmd-db (0x81C60000, 128 KiB) using aligned 32-bit device reads.
    constexpr uint64_t kCmdDbPhys = 0x81C60000ull;
    constexpr uint32_t kCmdDbBytes = 0x20000u;
    IOMemoryMap *dbMap = mapMmioWindow(kCmdDbPhys, kCmdDbBytes);
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
    if (dbMap && db) {
        auto *dbWords = reinterpret_cast<volatile const uint32_t *>(dbMap->getVirtualAddress());
        for (uint32_t i = 0; i < kCmdDbBytes / 4u; ++i) {
            const uint32_t w = dbWords[i];
            memcpy(db + 4u * i, &w, 4u);
        }
        uint32_t magic = 0;
        memcpy(&magic, db + 4u, 4u);
        if (magic == muyu_rpmh::kCmdDbMagic) {
            muyu_rpmh::parseArcResource(db, kCmdDbBytes, "cx.lvl", cxArc);
            muyu_rpmh::parseArcResource(db, kCmdDbBytes, "mx.lvl", mxArc);
            muyu_rpmh::parseArcResource(db, kCmdDbBytes, "mxc.lvl", mxcArc);
            muyu_rpmh::parseArcResource(db, kCmdDbBytes, "mmcx.lvl", mmcxArc);
            IOLog("MuyuRpmh(cmd-db): cx.lvl=%#x mx.lvl=%#x mxc.lvl=%#x mmcx.lvl=%#x\n",
                  cxArc.addr, mxArc.addr, mxcArc.addr, mmcxArc.addr);

            struct ArcNamed { const char *name; const muyu_rpmh::ArcAux *arc; };
            const ArcNamed kArcList[4] = {
                {"cx.lvl", &cxArc},
                {"mx.lvl", &mxArc},
                {"mxc.lvl", &mxcArc},
                {"mmcx.lvl", &mmcxArc},
            };
            for (const auto &item : kArcList) {
                if (!item.arc->found)
                    continue;
                char vbuf[144] = {};
                size_t vpos = 0;
                for (unsigned j = 0; j < unsigned(item.arc->count); ++j) {
                    const int w = snprintf(vbuf + vpos, sizeof(vbuf) - vpos, "%s%u",
                                           j ? "," : "", unsigned(item.arc->levels[j]));
                    if (w > 0 && size_t(w) < sizeof(vbuf) - vpos)
                        vpos += size_t(w);
                }
                IOLog("MuyuRpmh(arc-aux): %s(%#x) n=%u: %s\n",
                      item.name, item.arc->addr, unsigned(item.arc->count), vbuf);
            }

            muyu_rpmh::BcmAux bcms[32] = {};
            const unsigned bcnt = muyu_rpmh::parseBcmRange(db, kCmdDbBytes, 0x50000u, 0x50070u, bcms, 32u);
            muyu_rpmh::BcmAux mc0{}, sh0{};
            if (muyu_rpmh::findBcmByName(bcms, bcnt, "MC0", mc0) && muyu_thermal_policy::isValidBusBcmAux(mc0)) {
                gDynamicBusBcms.mc0 = mc0;
                gDynamicBusBcms.validMc0 = true;
            }
            if (muyu_rpmh::findBcmByName(bcms, bcnt, "SH0", sh0) && muyu_thermal_policy::isValidBusBcmAux(sh0)) {
                gDynamicBusBcms.sh0 = sh0;
                gDynamicBusBcms.validSh0 = true;
            }
            if (gDynamicBusBcms.validMc0 || gDynamicBusBcms.validSh0) {
                IOLog("MuyuRpmh(bus-bcm): mc0=%u(%#x/u%u) sh0=%u(%#x/u%u)\n",
                      gDynamicBusBcms.validMc0 ? 1u : 0u, gDynamicBusBcms.mc0.addr, gDynamicBusBcms.mc0.unit,
                      gDynamicBusBcms.validSh0 ? 1u : 0u, gDynamicBusBcms.sh0.addr, gDynamicBusBcms.sh0.unit);
            }
            muyu_rpmh::BcmAux mm0{};
            if (muyu_rpmh::findBcmByName(bcms, bcnt, "MM0", mm0)) {
                cacheMm0Bcm(mm0);
            } else if (IOLock *lk = __atomic_load_n(&gMm0Lock, __ATOMIC_ACQUIRE)) {
                IOLockLock(lk);
                gDynamicMm0.probed = true;
                IOLockUnlock(lk);
            } else {
                gDynamicMm0.probed = true;
            }
            char bline[180] = {};
            size_t bpos = 0;
            for (unsigned i = 0; i < bcnt; ++i) {
                char entry[48];
                const int elen = snprintf(entry, sizeof(entry), "%s(%#x)=u%u/w%u/v%u",
                                          bcms[i].name, bcms[i].addr, bcms[i].unit,
                                          unsigned(bcms[i].width), unsigned(bcms[i].vcd));
                if (elen <= 0)
                    continue;
                if (bpos + (bpos ? 1u : 0u) + size_t(elen) >= sizeof(bline)) {
                    IOLog("MuyuRpmh(bcm-aux): %s\n", bline);
                    bpos = 0;
                    bline[0] = '\0';
                }
                const int w = snprintf(bline + bpos, sizeof(bline) - bpos, "%s%s", bpos ? " " : "", entry);
                if (w > 0 && size_t(w) < sizeof(bline) - bpos)
                    bpos += size_t(w);
            }
            if (bpos > 0)
                IOLog("MuyuRpmh(bcm-aux): %s\n", bline);
        } else {
            IOLog("MuyuRpmh(cmd-db): bad magic=%#x\n", magic);
        }
    } else {
        IOLog("MuyuRpmh(cmd-db): map=%p buf=%p failed\n", (void *)dbMap, (void *)db);
    }
    if (db)
        IOFreeData(db, kCmdDbBytes);
    if (dbMap)
        dbMap->release();

    auto logDomVlut = [](const char *tag, IOMemoryMap *map, const unsigned *indices, unsigned count) {
        if (!map)
            return;
        auto *regs = reinterpret_cast<volatile const uint32_t *>(map->getVirtualAddress());
        char vline[180] = {};
        size_t vpos = 0;
        for (unsigned k = 0; k < count; ++k) {
            const unsigned idx = indices[k];
            const uint32_t vlut = regs[(0x200u / 4u) + idx];
            const uint32_t lval = regs[(kRegFreqLut / 4u) + idx] & 0xffu;
            const uint32_t mhz = (lval * 192u + 5u) / 10u;
            const int w = snprintf(vline + vpos, sizeof(vline) - vpos, "%s%u:%#x/%u",
                                   vpos ? " " : "", idx, vlut, mhz);
            if (w > 0 && size_t(w) < sizeof(vline) - vpos)
                vpos += size_t(w);
        }
        IOLog("MuyuCpuFreq(%s): %s\n", tag, vline);
    };
    if (epssMaps) {
        static constexpr unsigned kDom0Idx[] = {0u, 2u, 5u, 8u, 10u, 14u};
        static constexpr unsigned kDom1Idx[] = {0u, 1u, 5u, 10u, 11u, 12u, 13u, 14u, 19u};
        static constexpr unsigned kDom2Idx[] = {0u, 1u, 5u, 7u, 9u, 12u, 17u};
        logDomVlut("dom0-vlut", epssMaps[0], kDom0Idx, sizeof(kDom0Idx) / sizeof(kDom0Idx[0]));
        logDomVlut("dom1-vlut", epssMaps[1], kDom1Idx, sizeof(kDom1Idx) / sizeof(kDom1Idx[0]));
        logDomVlut("dom2-vlut", epssMaps[2], kDom2Idx, sizeof(kDom2Idx) / sizeof(kDom2Idx[0]));
    }

    // Boot-arg gated RPMh boot-proxy release (default 2 = unproxy + dynamic CX/MX rails; =0 disables).
    const unsigned unproxy = bootArg("muyu-rpmh-unproxy", 2);
    if (unproxy >= 1u) {
        const int mxHlvl = muyu_rpmh::findArcHlvl(mxArc, 256u, 320u);
        const int cxHlvl = muyu_rpmh::findArcHlvl(cxArc, 256u, 320u);
        if (!mxcArc.found || !mxArc.found || !cxArc.found || mxHlvl <= 0 || cxHlvl <= 0) {
            IOLog("MuyuRpmh(unproxy): skipped (incomplete cmd-db aux: mxc=%d mx=%d/%d cx=%d/%d)\n",
                  mxcArc.found ? 1 : 0, mxArc.found ? 1 : 0, mxHlvl, cxArc.found ? 1 : 0, cxHlvl);
            return;
        }
        const MuyuRpmhCmd cmds[3] = {
            {mxcArc.addr, 0u, 1u},
            {mxArc.addr, static_cast<uint32_t>(mxHlvl), 1u},
            {cxArc.addr, static_cast<uint32_t>(cxHlvl), 1u},
        };
        const int kr = piano_rpmh_write_batch(0u, cmds, 3u);
        IOLog("MuyuRpmh(unproxy): mxc(%#x)=0 mx(%#x)=hlvl%d(%u) cx(%#x)=hlvl%d(%u) kr=%d\n",
              mxcArc.addr, mxArc.addr, mxHlvl, unsigned(mxArc.levels[mxHlvl]),
              cxArc.addr, cxHlvl, unsigned(cxArc.levels[cxHlvl]), kr);
        gDynamicRails = {};
        if (!kr && unproxy >= 2u) {
            bool allOk = true;
            for (unsigned ti = 0; ti < 3u; ++ti) {
                const auto rc = muyu_thermal::rpmhCornersForBusTier(static_cast<muyu_thermal::BusTier>(ti));
                const int ch = muyu_rpmh::findArcHlvl(cxArc, rc.cxVlvl, rc.cxVlvl + 64u);
                const int mh = muyu_rpmh::findArcHlvl(mxArc, rc.mxVlvl, rc.mxVlvl + 64u);
                if (ch <= 0 || mh <= 0) {
                    allOk = false;
                    break;
                }
                gDynamicRails.cxHlvl[ti] = static_cast<uint32_t>(ch);
                gDynamicRails.mxHlvl[ti] = static_cast<uint32_t>(mh);
                gDynamicRails.cxVlvl[ti] = cxArc.levels[ch];
                gDynamicRails.mxVlvl[ti] = mxArc.levels[mh];
            }
            if (allOk) {
                gDynamicRails.cxAddr = cxArc.addr;
                gDynamicRails.mxAddr = mxArc.addr;
                gDynamicRails.valid = true;
                IOLog("MuyuRpmh(dyn-rails): idle=cx:%u/%u,mx:%u/%u mid=cx:%u/%u,mx:%u/%u high=cx:%u/%u,mx:%u/%u\n",
                      gDynamicRails.cxHlvl[0], gDynamicRails.cxVlvl[0], gDynamicRails.mxHlvl[0], gDynamicRails.mxVlvl[0],
                      gDynamicRails.cxHlvl[1], gDynamicRails.cxVlvl[1], gDynamicRails.mxHlvl[1], gDynamicRails.mxVlvl[1],
                      gDynamicRails.cxHlvl[2], gDynamicRails.cxVlvl[2], gDynamicRails.mxHlvl[2], gDynamicRails.mxVlvl[2]);
            }
        }
    }
}

static __attribute__((noinline)) void logSmpSnapshot(const char *tag)
{
    IOLog("MuyuSmp(%s): avail=%u running=%u req=%u conduit=%u ipi_sent=%llu ipi_rx=%llu\n",
          tag, processor_avail_count, unsigned(armcpu_smp_running), unsigned(armcpu_smp_requested),
          unsigned(armcpu_smp_conduit), (unsigned long long)armcpu_ipi_sent,
          (unsigned long long)armcpu_ipi_interrupts);
    IOLog("MuyuSmp(%s) c0..3: 0(%u/%u/%d t%u i%u) 1(%u/%u/%d t%u i%u) 2(%u/%u/%d t%u i%u) 3(%u/%u/%d t%u i%u)\n",
          tag,
          unsigned(armcpu_smp_step[0]), unsigned(armcpu_smp_fail[0]), int(armcpu_smp_psci_rc[0]), unsigned(armcpu_core_timer[0]), unsigned(armcpu_core_sgi[0]),
          unsigned(armcpu_smp_step[1]), unsigned(armcpu_smp_fail[1]), int(armcpu_smp_psci_rc[1]), unsigned(armcpu_core_timer[1]), unsigned(armcpu_core_sgi[1]),
          unsigned(armcpu_smp_step[2]), unsigned(armcpu_smp_fail[2]), int(armcpu_smp_psci_rc[2]), unsigned(armcpu_core_timer[2]), unsigned(armcpu_core_sgi[2]),
          unsigned(armcpu_smp_step[3]), unsigned(armcpu_smp_fail[3]), int(armcpu_smp_psci_rc[3]), unsigned(armcpu_core_timer[3]), unsigned(armcpu_core_sgi[3]));
    IOLog("MuyuSmp(%s) c4..7: 4(%u/%u/%d t%u i%u) 5(%u/%u/%d t%u i%u) 6(%u/%u/%d t%u i%u) 7(%u/%u/%d t%u i%u)\n",
          tag,
          unsigned(armcpu_smp_step[4]), unsigned(armcpu_smp_fail[4]), int(armcpu_smp_psci_rc[4]), unsigned(armcpu_core_timer[4]), unsigned(armcpu_core_sgi[4]),
          unsigned(armcpu_smp_step[5]), unsigned(armcpu_smp_fail[5]), int(armcpu_smp_psci_rc[5]), unsigned(armcpu_core_timer[5]), unsigned(armcpu_core_sgi[5]),
          unsigned(armcpu_smp_step[6]), unsigned(armcpu_smp_fail[6]), int(armcpu_smp_psci_rc[6]), unsigned(armcpu_core_timer[6]), unsigned(armcpu_core_sgi[6]),
          unsigned(armcpu_smp_step[7]), unsigned(armcpu_smp_fail[7]), int(armcpu_smp_psci_rc[7]), unsigned(armcpu_core_timer[7]), unsigned(armcpu_core_sgi[7]));
}

static void formatDeciC(int32_t deci, char *buf, size_t n)
{
    if (!isValidTempDeci(deci)) {
        snprintf(buf, n, "n/a");
        return;
    }
    const bool neg = deci < 0;
    const int32_t mag = neg ? -deci : deci;
    snprintf(buf, n, "%s%d.%dC", neg ? "-" : "", int(mag / 10), int(mag % 10));
}

static IOLock *gCpuWakeLock = nullptr;
static uint32_t gCpuWakeEvt = 0;
static uint32_t gSystemSleeping = 0;
static uint32_t gBusSleepEpoch = 0;
static uint32_t gThreadParked = 0;
static uint32_t gThermalSleepCount = 0;

static void wakeCpuGovernor()
{
    IOLock *lk = __atomic_load_n(&gCpuWakeLock, __ATOMIC_ACQUIRE);
    if (!lk)
        return;
    IOLockLock(lk);
    IOLockWakeup(lk, &gCpuWakeEvt, true);
    IOLockUnlock(lk);
}

static uint64_t uptimeMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ull;
}

static void snapshotCoreActivity(uint32_t out[8])
{
    for (unsigned c = 0; c < 8u; ++c) {
        const uint32_t t = __atomic_load_n(&armcpu_core_timer[c], __ATOMIC_RELAXED);
        const uint32_t s = __atomic_load_n(&armcpu_core_sgi[c], __ATOMIC_RELAXED);
        out[c] = t + s;
    }
}

static bool allEpssDomainsReady()
{
    for (unsigned d = 0; d < 3u; ++d) {
        if (!__atomic_load_n(&schedState.domains[d].count, __ATOMIC_ACQUIRE) ||
            !schedState.ep[d].ready())
            return false;
    }
    return true;
}

static void refreshSm8635SrbCaps()
{
    const bool srb1 = schedState.ep[1].ready() && schedState.ep[1].srb;
    const bool srb2 = schedState.ep[2].ready() && schedState.ep[2].srb;
    __atomic_store_n(&tracker.bgSrbCapKhz[0], governor::kSm8635BgSrbCapKhz[0], __ATOMIC_RELEASE);
    __atomic_store_n(&tracker.bgSrbCapKhz[1], srb1 ? governor::kSm8635BgSrbCapKhz[1] : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&tracker.bgSrbCapKhz[2], (srb1 || srb2) ? governor::kSm8635BgSrbCapKhz[2] : 0u, __ATOMIC_RELEASE);
}

// Caller must hold gGovSwitchLock when non-null; never acquire gGovSwitchLock here.
static void resetSchedStateForEnable(bool probePending = true);

// Caller must hold gGovSwitchLock when non-null; never acquire gGovSwitchLock here.
static __attribute__((noinline)) void probePendingEpssDomains(IOService *service, IOMemoryMap *const epssMaps[3])
{
    if (!epssMaps)
        return;
    bool newlyReady = false;
    bool anyReady = false;
    for (unsigned d = 0; d < 3u; ++d) {
        if (__atomic_load_n(&schedState.domains[d].count, __ATOMIC_ACQUIRE) && schedState.ep[d].ready()) {
            anyReady = true;
            continue;
        }
        if (!epssMaps[d] || !schedState.fcLock[d])
            continue;
        auto *regs = reinterpret_cast<volatile uint32_t *>(epssMaps[d]->getVirtualAddress());
        const uint32_t enable = regs[kRegEnable / 4];
        if (!(enable & 1u))
            continue;

        governor::Domain parsed{};
        unsigned count = 0;
        uint32_t prevLval = 0;
        for (unsigned i = 0; i < kMaxLut && i < governor::kMaxLevels; ++i) {
            const uint32_t lval = regs[(kRegFreqLut / 4) + i] & 0xffu;
            if (!lval || (count > 0 && lval == prevLval))
                break;
            prevLval = lval;
            parsed.levels[count].key = count;
            parsed.levels[count].value = lval;
            parsed.levels[count].khz = lval * 19200u;
            parsed.levels[count].latencyUs = 30u;
            ++count;
        }
        if (count < 2u)
            continue;

        const uint32_t dcvsCtrl = regs[kRegDcvsCtrl / 4];
        const uint32_t dbgSrb = regs[kRegDebugSrb / 4];
        const bool perCore = (dcvsCtrl & 1u) != 0u;
        const bool srb = (dbgSrb & 1u) != 0u;
        uint32_t slotBefore[4] = {};
        for (unsigned i = 0; i < kEpssCores[d] && i < 4u; ++i)
            slotBefore[i] = regs[(kRegPerfState / 4) + i] & 0xffu;
        bool anyExtraVote = false;
        for (unsigned i = 1u; i < kEpssCores[d] && i < 4u; ++i) {
            if (slotBefore[i] > 0u && slotBefore[i] < count)
                anyExtraVote = true;
        }
        const unsigned slots = (perCore || anyExtraVote) ? kEpssCores[d] : 1u;
        parsed.canSet = true;
        snprintf(parsed.name, sizeof(parsed.name), "%s", kEpssName[d]);

        const unsigned initIdx = slotBefore[0] < count ? slotBefore[0] : 0u;
        const uint32_t domLval = regs[kRegDomainState / 4] & 0xffu;
        const uint32_t initKhz = domLval ? (domLval * 19200u) : parsed.levels[initIdx].khz;
        parsed.count = uint8_t(count);
        const uint32_t upRlUs = governor::upRateLimitUs(parsed);
        const uint32_t downRlUs = governor::downRateLimitUs(parsed);
        parsed.count = 0; // Publish count last with release ordering.

        {
            FcGuard guard(schedState.fcLock[d]);
            if (__atomic_load_n(&schedState.domains[d].count, __ATOMIC_RELAXED) && schedState.ep[d].ready()) {
                anyReady = true;
                continue;
            }
            schedState.domains[d] = parsed;
            schedState.ep[d].regs = regs;
            schedState.ep[d].perfStateOffset = kRegPerfState;
            schedState.ep[d].slots = slots;
            schedState.ep[d].srb = srb;
            schedState.maxKhz[d] = parsed.levels[count - 1u].khz;
            __atomic_store_n(&schedState.curKhz[d], initKhz, __ATOMIC_RELEASE);
            __atomic_store_n(&schedState.sched[d].nextLevel, initIdx, __ATOMIC_RELEASE);
            __atomic_store_n(&schedState.sched[d].maxLevel, uint32_t(count - 1u), __ATOMIC_RELEASE);
            __atomic_store_n(&schedState.sched[d].lastUpdate, 0ull, __ATOMIC_RELEASE);
            __atomic_store_n(&schedState.sched[d].lowSinceAbs, 0ull, __ATOMIC_RELEASE);
            nanoseconds_to_absolutetime(uint64_t(upRlUs) * 1000ULL, &schedState.sched[d].upRateLimitAbs);
            nanoseconds_to_absolutetime(uint64_t(downRlUs) * 1000ULL, &schedState.sched[d].downRateLimitAbs);
            nanoseconds_to_absolutetime(uint64_t(governor::kMinDownHoldUs) * 1000ULL, &schedState.sched[d].downHoldAbs);
            __atomic_store_n(&schedState.domains[d].count, uint8_t(count), __ATOMIC_RELEASE);
        }

        anyReady = true;
        newlyReady = true;
        IOLog("MuyuThermal: EPSS dom%u (%s) lut=%u slots=%u srb=%u max=%ukHz up=%uus down=%uus\n",
              d, kEpssName[d], count, slots, srb ? 1u : 0u,
              schedState.maxKhz[d], upRlUs, downRlUs);
    }
    if (newlyReady) {
        refreshSm8635SrbCaps();
        __atomic_store_n(&schedState.fastSwitchReady, anyReady ? 1u : 0u, __ATOMIC_RELEASE);
        if (service)
            service->setProperty("CpuFastSwitchReady", anyReady);
        if (anyReady && __atomic_load_n(&gCpuGovernorBootPending, __ATOMIC_ACQUIRE) != 0 &&
            __atomic_load_n(&gGovSwitchLock, __ATOMIC_ACQUIRE) != nullptr) {
            // Caller already holds gGovSwitchLock (non-recursive XNU mutex).
            if (__atomic_exchange_n(&gCpuGovernorBootPending, 0, __ATOMIC_ACQ_REL) != 0 &&
                __atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) &&
                __atomic_load_n(&gCpuGovernor, __ATOMIC_RELAXED) == 0) {
                resetSchedStateForEnable(false);
                __atomic_store_n(&gCpuGovernor, 1, __ATOMIC_RELEASE);
                __atomic_store_n(&gForceThermalSample, 1u, __ATOMIC_RELEASE);
                registerPerfcontrol();
                IOLog("MuyuThermal: enabled scheduler-driven CPU governor from boot-arg (muyu-cpu-governor=1)\n");
            }
        }
    }
}

static __attribute__((noinline)) void initEpssSchedState(IOService *service, IOMemoryMap *const epssMaps[3])
{
    for (unsigned d = 0; d < 3u; ++d) {
        if (!schedState.fcLock[d])
            schedState.fcLock[d] = IOSimpleLockAlloc();
        schedState.domains[d] = {};
        schedState.ep[d] = {};
        schedState.maxKhz[d] = 0;
        schedState.sched[d] = {};
    }
    for (auto &cd : schedState.coreDomain)
        cd = -1;
    for (unsigned d = 0; d < SchedState::kMaxDomains; ++d)
        schedState.domainMask[d] = 0;
    for (unsigned cpu = 0; cpu < 8u; ++cpu) {
        const int8_t d = governor::sm8635CoreDomain(cpu);
        if (d >= 0 && unsigned(d) < SchedState::kMaxDomains) {
            schedState.coreDomain[cpu] = d;
            schedState.domainMask[d] |= uint64_t(1) << cpu;
        }
    }

    schedState.domainCount = 3u;
    static constexpr governor::Tracker kEmptyTracker{};
    tracker = kEmptyTracker;
    nanoseconds_to_absolutetime(32ULL * NSEC_PER_MSEC, &tracker.halfLife);
    tracker.base = mach_absolute_time();
    const bool srbFlags[3] = {false, false, false};
    tracker.configureSm8635(srbFlags);
    uint32_t boostVals[3] = {};
    for (unsigned d = 0; d < 3u; ++d)
        boostVals[d] = __atomic_load_n(&gInputBoostKhz[d], __ATOMIC_ACQUIRE);
    tracker.setInputBoostKhz(boostVals);
    nanoseconds_to_absolutetime(uint64_t(governor::kSm8635InputBoostDurationMs) * NSEC_PER_MSEC,
                                &schedState.inputBoostDurationAbs);
    __atomic_store_n(&schedState.fastSwitchReady, 0u, __ATOMIC_RELEASE);
    if (service)
        service->setProperty("CpuFastSwitchReady", false);
    probePendingEpssDomains(service, epssMaps);
}

static void resetSchedStateForEnable(bool probePending)
{
    if (probePending)
        probePendingEpssDomains(gThermalService, gEpssMaps);
    memset(tracker.cores, 0, sizeof(tracker.cores));
    __atomic_store_n(&tracker.inputBoostUntilAbs, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&tracker.compositorActiveUntilAbs, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&tracker.bootWarmupUntilAbs, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&tracker.launchBoostUntilAbs, 0ull, __ATOMIC_RELEASE);
    tracker.resetDeadlineActive();
    tracker.base = mach_absolute_time();
    for (unsigned d = 0; d < SchedState::kMaxDomains; ++d) {
        if (!__atomic_load_n(&schedState.domains[d].count, __ATOMIC_ACQUIRE) ||
            !schedState.ep[d].ready() || !schedState.fcLock[d])
            continue;
        FcGuard guard(schedState.fcLock[d]);
        const volatile uint32_t *regs = schedState.ep[d].regs;
        const uint32_t slot0 = regs[kRegPerfState / 4] & 0xffu;
        const unsigned curIdx = slot0 < schedState.domains[d].count ? slot0 : 0u;
        const uint32_t domLval = regs[kRegDomainState / 4] & 0xffu;
        const uint32_t liveKhz = domLval ? (domLval * 19200u) : schedState.domains[d].levels[curIdx].khz;
        __atomic_store_n(&schedState.curKhz[d], liveKhz, __ATOMIC_RELEASE);
        __atomic_store_n(&schedState.sched[d].nextLevel, curIdx, __ATOMIC_RELEASE);
        __atomic_store_n(&schedState.sched[d].lastUpdate, 0ull, __ATOMIC_RELEASE);
    }
}

static void signalChange();

static int cpuGovernorCtl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int value = __atomic_load_n(&gCpuGovernor, __ATOMIC_RELAXED);
    const int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    if (value < 0 || value > 1)
        return EINVAL;
    if (value == 1 && !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE))
        return EOPNOTSUPP;
    IOLock *swLock = __atomic_load_n(&gGovSwitchLock, __ATOMIC_ACQUIRE);
    if (!swLock)
        return ENODEV;
    IOLockLock(swLock);
    __atomic_store_n(&gCpuGovernorBootPending, 0, __ATOMIC_RELEASE);
    const int prev = __atomic_load_n(&gCpuGovernor, __ATOMIC_RELAXED);
    if (value != prev) {
        if (value == 1) {
            if (!__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE)) {
                IOLockUnlock(swLock);
                return EOPNOTSUPP;
            }
            resetSchedStateForEnable();
            __atomic_store_n(&gCpuGovernor, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&gForceThermalSample, 1u, __ATOMIC_RELEASE);
            registerPerfcontrol();
            IOLog("MuyuThermal: switched to scheduler-driven CPU governor (machdep.muyu_cpu_governor=1)\n");
        } else {
            __atomic_store_n(&gCpuGovernor, 0, __ATOMIC_RELEASE);
            unregisterPerfcontrol();
            __atomic_store_n(&gForceLegacyReapply, 1u, __ATOMIC_RELEASE);
            IOLog("MuyuThermal: switched to legacy polling CPU governor (machdep.muyu_cpu_governor=0)\n");
        }
        signalChange();
    }
    IOLockUnlock(swLock);
    return 0;
}

static IOService *copyService(const char *name)
{
    auto *match = IOService::serviceMatching(name);
    if (!match) return nullptr;
    auto *svc = IOService::copyMatchingService(match);
    match->release();
    return svc;
}

static int property(IOService *svc, const char *key, int missing = -1)
{
    OSObject *obj = svc ? svc->copyProperty(key) : nullptr;
    int value = missing;
    if (auto *n = OSDynamicCast(OSNumber, obj)) value = static_cast<int32_t>(n->unsigned32BitValue());
    else if (auto *b = OSDynamicCast(OSBoolean, obj)) value = b->isTrue();
    OSSafeReleaseNULL(obj);
    return value;
}

static IOService *gBatterySvc = nullptr;
static muyu_thermal_policy::BatteryLookupCachePolicy gBatteryLookupCache{};

static __attribute__((noinline)) Power readPower(bool performance, uint64_t nowMs)
{
    Power p{};
    const bool inactive = gBatterySvc && gBatterySvc->isInactive();
    if (inactive) OSSafeReleaseNULL(gBatterySvc);
    if (gBatteryLookupCache.needsLookup(nowMs, gBatterySvc != nullptr, inactive)) {
        IOService *fresh = copyService("AppleSmartBattery");
        OSSafeReleaseNULL(gBatterySvc);
        gBatterySvc = fresh;
        gBatteryLookupCache.recordResult(nowMs, gBatterySvc != nullptr);
    }
    IOService *svc = gBatterySvc;
    if (!svc) return p;
    const int ext = property(svc, "ExternalConnected");
    if (property(svc, "TelemetryValid") == 1 && (ext == 0 || ext == 1)) {
        p.valid = true;
        p.ac = ext == 1;
        p.percent = property(svc, "CurrentCapacity");
        if (p.percent > 100 || p.percent < 0) p.percent = -1;
        p.low = property(svc, "AtWarnLevel") == 1 || property(svc, "AtCriticalLevel") == 1 ||
                property(svc, "LowPowerMode") == 1;
        // MuyuPowerActiveMode is charge control, not a CPU performance request.
        p.high = performance || property(svc, "HighPowerMode") == 1;
        const int centi = property(svc, "Temperature", -10000);
        if (centi >= -4000 && centi <= 9000) p.battery = centi / 10;
        // Optional, explicitly unit-tagged. Never substitute battery or charger temperature.
        const int die = property(svc, "PmicDieDeciC", kTempInvalidDeci);
        if (isValidPmicDeci(die)) p.pmic = die;
        auto *obj = svc->copyProperty("PowerTelemetryData");
        if (auto *dict = OSDynamicCast(OSDictionary, obj)) {
            if (auto *n = OSDynamicCast(OSNumber, dict->getObject("SystemLoad")))
                p.loadMw = static_cast<int64_t>(n->unsigned64BitValue());
            if (auto *n = OSDynamicCast(OSNumber, dict->getObject("BatteryPower")))
                p.batteryMw = static_cast<int64_t>(n->unsigned64BitValue());
        }
        OSSafeReleaseNULL(obj);
    }
    return p;
}

struct Snapshot {
    ThermalSample sample{};
    Power power{};
    Profile mode = Profile::Unknown;
    ClampMonitor dom[3]{};
    CoreActivityDelta activity{};
    uint64_t timeMs = 0;
    uint32_t stage = 0, band = 0, cap = 0, cpuStage = 0, interval = 0, thermalState = 0;
    uint32_t l3LiveMhz = 0, l3MaxMhz = 0, l3LutIdx = 0, l3LutCount = 0;
    uint64_t l3Writes = 0, l3Skips = 0;
    bool critical = false, fallback = false, shutdown = false;
};

static Snapshot gStatus;
static Snapshot gLoopStatus;
static Protection gLoopProtection;
static struct sysctl_oid gOid;
static IOLock *gStatusLock;

static int cpuidleGovStatsRead(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    char buf[512];
    int len = 0;
    uint64_t kdom[3][8] = {};
    uint32_t kmode = 0u;
    if (&piano_cpuidle_gov_snapshot != nullptr && piano_cpuidle_gov_snapshot(kdom, &kmode) != 0) {
        len = snprintf(buf, sizeof(buf),
            "mode=%u wired=piano_pm "
            "d0_sel=%llu/%llu/%llu/%llu d0_pred_cap=%llu d0_int=%llu d0_hit=%llu d0_clamp=%llu "
            "d1_sel=%llu/%llu/%llu/%llu d1_pred_cap=%llu d1_int=%llu d1_hit=%llu d1_clamp=%llu "
            "d2_sel=%llu/%llu/%llu/%llu d2_pred_cap=%llu d2_int=%llu d2_hit=%llu d2_clamp=%llu",
            kmode,
            (unsigned long long)kdom[0][0], (unsigned long long)kdom[0][1],
            (unsigned long long)kdom[0][2], (unsigned long long)kdom[0][3],
            (unsigned long long)kdom[0][4], (unsigned long long)kdom[0][5],
            (unsigned long long)kdom[0][6], (unsigned long long)kdom[0][7],
            (unsigned long long)kdom[1][0], (unsigned long long)kdom[1][1],
            (unsigned long long)kdom[1][2], (unsigned long long)kdom[1][3],
            (unsigned long long)kdom[1][4], (unsigned long long)kdom[1][5],
            (unsigned long long)kdom[1][6], (unsigned long long)kdom[1][7],
            (unsigned long long)kdom[2][0], (unsigned long long)kdom[2][1],
            (unsigned long long)kdom[2][2], (unsigned long long)kdom[2][3],
            (unsigned long long)kdom[2][4], (unsigned long long)kdom[2][5],
            (unsigned long long)kdom[2][6], (unsigned long long)kdom[2][7]);
    } else {
        const uint32_t mode = __atomic_load_n(&gCpuidleGov.mode, __ATOMIC_RELAXED);
        len = snprintf(buf, sizeof(buf),
            "mode=%u wired=sysctl_only "
            "d0_sel=%llu/%llu/%llu/%llu d0_pred_cap=%llu d0_blk_llcc=%llu d0_blk_rpmh=%llu d0_clamp=%llu "
            "d1_sel=%llu/%llu/%llu/%llu d1_pred_cap=%llu d1_blk_llcc=%llu d1_blk_rpmh=%llu d1_clamp=%llu "
            "d2_sel=%llu/%llu/%llu/%llu d2_pred_cap=%llu d2_blk_llcc=%llu d2_blk_rpmh=%llu d2_clamp=%llu",
            mode,
            (unsigned long long)gCpuidleGov.domains[0].selected[0], (unsigned long long)gCpuidleGov.domains[0].selected[1],
            (unsigned long long)gCpuidleGov.domains[0].selected[2], (unsigned long long)gCpuidleGov.domains[0].selected[3],
            (unsigned long long)gCpuidleGov.domains[0].blocked_by_predicted_short,
            (unsigned long long)gCpuidleGov.domains[0].blocked_by_llcc,
            (unsigned long long)gCpuidleGov.domains[0].blocked_by_rpmh,
            (unsigned long long)gCpuidleGov.domains[0].clamped_zero_delta,
            (unsigned long long)gCpuidleGov.domains[1].selected[0], (unsigned long long)gCpuidleGov.domains[1].selected[1],
            (unsigned long long)gCpuidleGov.domains[1].selected[2], (unsigned long long)gCpuidleGov.domains[1].selected[3],
            (unsigned long long)gCpuidleGov.domains[1].blocked_by_predicted_short,
            (unsigned long long)gCpuidleGov.domains[1].blocked_by_llcc,
            (unsigned long long)gCpuidleGov.domains[1].blocked_by_rpmh,
            (unsigned long long)gCpuidleGov.domains[1].clamped_zero_delta,
            (unsigned long long)gCpuidleGov.domains[2].selected[0], (unsigned long long)gCpuidleGov.domains[2].selected[1],
            (unsigned long long)gCpuidleGov.domains[2].selected[2], (unsigned long long)gCpuidleGov.domains[2].selected[3],
            (unsigned long long)gCpuidleGov.domains[2].blocked_by_predicted_short,
            (unsigned long long)gCpuidleGov.domains[2].blocked_by_llcc,
            (unsigned long long)gCpuidleGov.domains[2].blocked_by_rpmh,
            (unsigned long long)gCpuidleGov.domains[2].clamped_zero_delta);
    }
    if (len < 0 || size_t(len) >= sizeof(buf)) return EOVERFLOW;
    return SYSCTL_OUT(req, buf, size_t(len) + 1);
}

static int edgeProfileRead(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    const bool wired = (&sched_edge_mcore_set_profile != nullptr && &sched_edge_mcore_get_profile != nullptr);
    const uint32_t dyn = (&sched_edge_mcore_get_dynamic != nullptr)
        ? sched_edge_mcore_get_dynamic()
        : uint32_t(__atomic_load_n(&gEdgeDynamicEnable, __ATOMIC_ACQUIRE) != 0 ? 1u : 0u);
    const uint32_t prof = wired ? sched_edge_mcore_get_profile() : uint32_t(gSchedEdgeCtrl.lastApplied);
    const uint64_t updates = (&sched_edge_mcore_get_updates != nullptr)
        ? sched_edge_mcore_get_updates()
        : gSchedEdgeCtrl.transitions;
    char buf[160];
    const int len = snprintf(buf, sizeof(buf),
        "dynamic=%u profile=%s(%u) updates=%llu wired=%s",
        dyn, muyu_sched_edge::profileName(prof), prof,
        (unsigned long long)updates, wired ? "sched_edge" : "sysctl_only");
    if (len < 0 || size_t(len) >= sizeof(buf)) return EOVERFLOW;
    return SYSCTL_OUT(req, buf, size_t(len) + 1);
}

static int timersRead(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    char buf[1024];
    size_t len = 0;
    const int32_t rc = muyu_timer_format_all(&gTimerRegistry, buf, sizeof(buf), &len);
    if (rc < 0 && rc != MUYU_TIMER_ERR_TOO_SMALL)
        return EIO;
    return SYSCTL_OUT(req, buf, len + 1);
}

static int statusRead(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    IOLockLock(gStatusLock);
    const Snapshot s = gStatus;
    IOLockUnlock(gStatusLock);
    const auto &t = s.sample;
    const auto &p = s.power;
    const int govSnapshot = __atomic_load_n(&gCpuGovernor, __ATOMIC_RELAXED);
    const int powerModeSnapshot = __atomic_load_n(&gPowerMode, __ATOMIC_RELAXED);
    const int l3EnSnapshot = __atomic_load_n(&gL3EpssEnabled, __ATOMIC_RELAXED);
    char pmicBuf[16];
    formatDeciOrNA(p.pmic, isValidPmicDeci(p.pmic), pmicBuf, sizeof(pmicBuf));
    char buf[768];
    const int len = snprintf(buf, sizeof(buf),
        "ms=%llu sample_ms=%u valid=%u soc=%d cpu=%d gpu=%d video=%d ddr=%d camera=%d modem=%d aoss=%d "
        "battery=%d pmic=%s unit=deciC stage=%u band=%u gpuCap=%u critical=%u shutdown=%u fallback=%u "
        "profile=%s ac=%d percent=%d load_mW=%lld battery_mW=%lld "
        "busy_valid=%u busy_pct=%u/%u/%u live_MHz=%u/%u/%u request_MHz=%u/%u/%u clamp_episodes=%u/%u/%u low_live=%u/%u/%u gov=%d power_mode=%d "
        "l3_en=%d l3_MHz=%u l3_idx=%u l3_max_MHz=%u l3_lut=%u",
        (unsigned long long)s.timeMs, s.interval, unsigned(t.validCount), t.socMaxDeci, t.cpuMaxDeci,
        t.gpuMaxDeci, t.videoDeci, t.ddrDeci, t.cameraDeci, t.modemDeci, t.aossDeci,
        p.battery, pmicBuf, s.stage, s.band, s.cap, unsigned(s.critical), unsigned(s.shutdown), unsigned(s.fallback),
        profileName(s.mode), p.valid ? int(p.ac) : -1, p.percent, (long long)p.loadMw, (long long)p.batteryMw,
        unsigned(s.activity.hasBusyPct), unsigned(s.activity.eBusyPct), unsigned(s.activity.pBusyPct),
        unsigned(s.activity.xBusyPct), s.dom[0].live, s.dom[1].live, s.dom[2].live, s.dom[0].requested, s.dom[1].requested, s.dom[2].requested,
        s.dom[0].episodes, s.dom[1].episodes, s.dom[2].episodes,
        s.dom[0].lowLiveSamples, s.dom[1].lowLiveSamples, s.dom[2].lowLiveSamples, govSnapshot, powerModeSnapshot,
        l3EnSnapshot, s.l3LiveMhz, s.l3LutIdx, s.l3MaxMhz, s.l3LutCount);
    if (len < 0 || size_t(len) >= sizeof(buf)) return EOVERFLOW;
    return SYSCTL_OUT(req, buf, size_t(len) + 1);
}

static uint32_t gLastInputSource;
static IOService *gGpuPerfSvc = nullptr;
static const OSSymbol *gSymPerfInput = nullptr;
static int32_t gBusArbiterEnabled = 1;
static struct muyu_bus_arbiter gBusArbiter = MUYU_BUS_ARBITER_INIT;
static struct muyu_bus_hysteresis gBusHyst = MUYU_BUS_HYST_INIT;

struct PublishCache {
    bool valid = false;
    uint64_t lastSampleTimePublishMs = 0;
    Profile mode = Profile::Unknown;
    bool fallback = false, critical = false, shutdown = false;
    bool busyValid = false, powerValid = false, onAc = false, pmicValid = false;
    bool bgOffPrime = false;
    uint32_t eBusy = 0, pBusy = 0, xBusy = 0;
    uint32_t lastInputSource = 0, cpuGov = 0, powerMode = 0, deadlineDvfs = 0;
    uint32_t edgeFrameRole = 0, edgeThreePset = 0, bgQosEcorePin = 0;
    int32_t batteryPct = -2;
    uint32_t interval = 0, stage = 0, band = 0, validSensors = 0, gpuCap = 0;
    int32_t socMax = kTempInvalidDeci, cpuMax = kTempInvalidDeci, gpuMax = kTempInvalidDeci;
    int32_t cpu0 = kTempInvalidDeci, cpu1 = kTempInvalidDeci, cpu2 = kTempInvalidDeci;
    int32_t video = kTempInvalidDeci, ddr = kTempInvalidDeci, camera = kTempInvalidDeci;
    int32_t modem = kTempInvalidDeci, aoss = kTempInvalidDeci, batt = kTempInvalidDeci, pmic = kTempInvalidDeci;
    uint64_t inputBoosts = 0, cswBad = 0;
    uint64_t wiNotify = 0, wiLate = 0, wiFloorHits = 0, wiOverrun = 0;
    uint64_t roleLeases = 0, roleFloorHits = 0;
    uint64_t bgEcorePins = 0, thermalSheds = 0, clusterPicks[3] = {};
    uint32_t live[3] = {}, req[3] = {}, episodes[3] = {}, lowLive[3] = {}, transLow[3] = {};
    uint32_t domCount[3] = {}, nextLevel[3] = {}, maxLevel[3] = {};
    bool epssReady[3] = {};
    uint64_t levelChanges[3] = {}, cswUpdates[3] = {}, cswSeen[3] = {}, commitFail[3] = {}, commitSkip[3] = {};
    uint32_t l3Enabled = 0, l3LiveMhz = 0, l3MaxMhz = 0, l3LutIdx = 0, l3LutCount = 0;
    uint64_t l3Writes = 0, l3Skips = 0;
};

static PublishCache gPublishCache;

static void raiseToStorageBoost(uint64_t nowMs)
{
    if (!__atomic_load_n(&gStorageBoostEnabled, __ATOMIC_ACQUIRE)) return;
    if (__atomic_load_n(&gSystemSleeping, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&gPanelDark, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&gParked, __ATOMIC_ACQUIRE) != 0u) return;
    if (!__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
        !schedGovernorActive()) return;
    CallbackScope scope;
    if (!scope.admitted) return;
    // Note: Immediate RiseOnly commit holds across kMinDownHoldUs + kDownRateLimitUs;
    // controlThread also applies effRoleFloor while engaged. Follow-up can plumb
    // StorageBoostPolicy directly into SchedulerCallbacks.inc if csw dips show up on HW.
    for (unsigned d = 0; d < schedState.domainCount && d < SchedState::kMaxDomains; ++d) {
        const auto &dom = schedState.domains[d];
        if (!__atomic_load_n(&dom.count, __ATOMIC_ACQUIRE) || !schedState.ep[d].ready() || !schedState.fcLock[d])
            continue;
        auto &ds = schedState.sched[d];
        const uint32_t capIdx = __atomic_load_n(&ds.maxLevel, __ATOMIC_ACQUIRE);
        const uint32_t capKhz = capIdx < dom.count ? dom.levels[capIdx].khz : schedState.maxKhz[d];
        const uint32_t floorKhz = gStorageBoost.floorKhz(d, nowMs, capKhz, false);
        if (!floorKhz) continue;
        const unsigned target = ds.clampLevel(governor::slowestAtLeast(dom, floorKhz));
        if (target <= __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED)) continue;
        if (!ds.shouldUpdate(mach_absolute_time(), true)) continue;
        FcGuard guard(schedState.fcLock[d]);
        if (!(__atomic_load_n(&schedState.callbackState, __ATOMIC_RELAXED) & kOpen) ||
            !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&gSystemSleeping, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&gPanelDark, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&gParked, __ATOMIC_ACQUIRE) != 0u ||
            !__atomic_load_n(&gStorageBoostEnabled, __ATOMIC_ACQUIRE) ||
            !schedGovernorActive() ||
            !schedState.ep[d].ready()) continue;
        const uint32_t lockedCapIdx = __atomic_load_n(&ds.maxLevel, __ATOMIC_ACQUIRE);
        const uint32_t lockedCapKhz = lockedCapIdx < dom.count ? dom.levels[lockedCapIdx].khz : schedState.maxKhz[d];
        const uint32_t lockedFloor = gStorageBoost.floorKhz(d, nowMs, lockedCapKhz, false);
        if (!lockedFloor) continue;
        const unsigned lockedTarget = ds.clampLevel(governor::slowestAtLeast(dom, lockedFloor));
        governor::CommitResult res = governor::CommitResult::Skipped;
        const int appliedTarget = ds.commitEpss(schedState.ep[d], dom, lockedTarget,
                                                mach_absolute_time, governor::FastRequest::RiseOnly, &res);
        if (appliedTarget >= 0) {
            __atomic_store_n(&schedState.curKhz[d], dom.levels[appliedTarget].khz, __ATOMIC_RELEASE);
            __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
        } else if (res == governor::CommitResult::Failed) {
            __atomic_fetch_add(&schedState.commitFail[d], 1u, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&schedState.commitSkip[d], 1u, __ATOMIC_RELAXED);
        }
    }
}

static __attribute__((noinline)) void raiseToLaunchBoost(uint64_t nowMs)
{
    if (!__atomic_load_n(&gLaunchBoostEnabled, __ATOMIC_ACQUIRE)) return;
    if (!__atomic_load_n(&schedState.boostsAllowed, __ATOMIC_ACQUIRE)) return;
    if (__atomic_load_n(&gSystemSleeping, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&gPanelDark, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&gParked, __ATOMIC_ACQUIRE) != 0u) return;
    if (!__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
        !schedGovernorActive()) return;
    CallbackScope scope;
    if (!scope.admitted) return;
    uint64_t durAbs = 0ull;
    nanoseconds_to_absolutetime(muyu_thermal_policy::kLaunchBoostDurationMs * NSEC_PER_MSEC, &durAbs);
    const uint64_t nowAbs = mach_absolute_time();
    tracker.noteLaunchBoost(nowAbs, durAbs);
    for (unsigned d = 0; d < schedState.domainCount && d < SchedState::kMaxDomains; ++d) {
        const auto &dom = schedState.domains[d];
        if (!__atomic_load_n(&dom.count, __ATOMIC_ACQUIRE) || !schedState.ep[d].ready() || !schedState.fcLock[d])
            continue;
        auto &ds = schedState.sched[d];
        const uint32_t capIdx = __atomic_load_n(&ds.maxLevel, __ATOMIC_ACQUIRE);
        const uint32_t capKhz = capIdx < dom.count ? dom.levels[capIdx].khz : schedState.maxKhz[d];
        const uint32_t floorKhz = gLaunchBoost.floorKhz(d, nowMs, capKhz, false);
        if (!floorKhz) continue;
        const unsigned target = ds.clampLevel(governor::slowestAtLeast(dom, floorKhz));
        if (target <= __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED)) continue;
        if (!ds.shouldUpdate(nowAbs, true)) continue;
        FcGuard guard(schedState.fcLock[d]);
        if (!(__atomic_load_n(&schedState.callbackState, __ATOMIC_RELAXED) & kOpen) ||
            !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&gSystemSleeping, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&gPanelDark, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&gParked, __ATOMIC_ACQUIRE) != 0u ||
            !__atomic_load_n(&gLaunchBoostEnabled, __ATOMIC_ACQUIRE) ||
            !schedGovernorActive() ||
            !schedState.ep[d].ready()) continue;
        const uint32_t lockedCapIdx = __atomic_load_n(&ds.maxLevel, __ATOMIC_ACQUIRE);
        const uint32_t lockedCapKhz = lockedCapIdx < dom.count ? dom.levels[lockedCapIdx].khz : schedState.maxKhz[d];
        const uint32_t lockedFloor = gLaunchBoost.floorKhz(d, nowMs, lockedCapKhz, false);
        if (!lockedFloor) continue;
        const unsigned lockedTarget = ds.clampLevel(governor::slowestAtLeast(dom, lockedFloor));
        governor::CommitResult res = governor::CommitResult::Skipped;
        const int appliedTarget = ds.commitEpss(schedState.ep[d], dom, lockedTarget,
                                                mach_absolute_time, governor::FastRequest::RiseOnly, &res);
        if (appliedTarget >= 0) {
            __atomic_store_n(&schedState.curKhz[d], dom.levels[appliedTarget].khz, __ATOMIC_RELEASE);
            __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
        } else if (res == governor::CommitResult::Failed) {
            __atomic_fetch_add(&schedState.commitFail[d], 1u, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&schedState.commitSkip[d], 1u, __ATOMIC_RELAXED);
        }
    }
}

static int launchBoostListener(kauth_cred_t, void *, kauth_action_t action,
                               uintptr_t, uintptr_t arg1, uintptr_t, uintptr_t)
{
    if (action != KAUTH_FILEOP_EXEC || !arg1) return KAUTH_RESULT_DEFER;
    if (!__atomic_load_n(&gLaunchBoostEnabled, __ATOMIC_ACQUIRE)) return KAUTH_RESULT_DEFER;
    const char *path = reinterpret_cast<const char *>(arg1);
    if (!muyu_thermal_policy::isAppLaunchPath(path)) return KAUTH_RESULT_DEFER;
    const bool blocked =
        !__atomic_load_n(&schedState.boostsAllowed, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gSystemSleeping, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&gPanelDark, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&gParked, __ATOMIC_ACQUIRE) != 0u;
    const uint64_t nowMs = uptimeMs();
    const bool woke = gLaunchBoost.trigger(nowMs, blocked);
    if (!blocked) {
        if (schedGovernorActive()) raiseToLaunchBoost(nowMs);
        if (woke) signalChange();
    }
    return KAUTH_RESULT_DEFER;
}

static __attribute__((noinline)) void publish(IOService *svc, const Snapshot &s)
{
    auto &c = gPublishCache;
    const bool init = !c.valid;
    bool anyDirty = init;
    auto setNum32 = [&](const char *key, uint32_t &slot, uint32_t value) {
        if (init || slot != value) {
            slot = value;
            svc->setProperty(key, value, 32);
            anyDirty = true;
        }
    };
    auto setNum64 = [&](const char *key, uint64_t &slot, uint64_t value) {
        if (init || slot != value) {
            slot = value;
            svc->setProperty(key, value, 64);
            anyDirty = true;
        }
    };
    auto setBool = [&](const char *key, bool &slot, bool value) {
        if (init || slot != value) {
            slot = value;
            svc->setProperty(key, value);
            anyDirty = true;
        }
    };
    auto setTemp = [&](const char *key, int32_t &slot, int32_t value) {
        if (init || slot != value) {
            slot = value;
            if (value == kTempInvalidDeci) svc->removeProperty(key);
            else svc->setProperty(key, uint32_t(value), 32); // signed deci-C, including subzero readings
            anyDirty = true;
        }
    };

    const auto &t = s.sample;
    if (init || c.mode != s.mode) {
        c.mode = s.mode;
        svc->setProperty("PowerProfile", profileName(s.mode));
        anyDirty = true;
    }
    setBool("SensorFallback", c.fallback, s.fallback);
    setBool("CriticalSustained", c.critical, s.critical);
    setBool("ShutdownEnabled", c.shutdown, s.shutdown);
    setBool("CpuBusyValid", c.busyValid, s.activity.hasBusyPct);
    setNum32("Cpu0BusyPct", c.eBusy, s.activity.eBusyPct);
    setNum32("Cpu1BusyPct", c.pBusy, s.activity.pBusyPct);
    setNum32("Cpu2BusyPct", c.xBusy, s.activity.xBusyPct);
    setBool("PowerValid", c.powerValid, s.power.valid);
    setBool("OnAC", c.onAc, s.power.ac);
    setBool("PmicTempValid", c.pmicValid, isValidPmicDeci(s.power.pmic));
    setNum32("LastInputSource", c.lastInputSource, __atomic_load_n(&gLastInputSource, __ATOMIC_RELAXED));
    setNum32("CpuGovernor", c.cpuGov, uint32_t(__atomic_load_n(&gCpuGovernor, __ATOMIC_RELAXED)));
    setNum32("PowerMode", c.powerMode, uint32_t(__atomic_load_n(&gPowerMode, __ATOMIC_RELAXED)));
    setNum32("CpuDeadlineDvfs", c.deadlineDvfs, uint32_t(__atomic_load_n(&gCpuDeadlineDvfs, __ATOMIC_RELAXED)));
    setNum64("CpuInputBoosts", c.inputBoosts, __atomic_load_n(&schedState.inputBoosts, __ATOMIC_RELAXED));
    setNum64("CpuCswCpuIdBad", c.cswBad, __atomic_load_n(&schedState.cswCpuIdBad, __ATOMIC_RELAXED));
    uint64_t wiNotifyTotal = 0, wiLateTotal = 0, wiFloorHitsTotal = 0, wiOverrunTotal = 0;
    for (unsigned d = 0; d < 3; ++d) {
        wiNotifyTotal += __atomic_load_n(&tracker.deadline[d].notifyCount, __ATOMIC_RELAXED);
        wiLateTotal += __atomic_load_n(&tracker.deadline[d].lateCount, __ATOMIC_RELAXED);
        wiFloorHitsTotal += __atomic_load_n(&tracker.deadline[d].floorHits, __ATOMIC_RELAXED);
        wiOverrunTotal += __atomic_load_n(&tracker.deadline[d].overrunCount, __ATOMIC_RELAXED);
    }
    setNum64("WiNotifyTotal", c.wiNotify, wiNotifyTotal);
    setNum64("WiLateTotal", c.wiLate, wiLateTotal);
    setNum64("WiFloorHitsTotal", c.wiFloorHits, wiFloorHitsTotal);
    setNum64("WiOverrunTotal", c.wiOverrun, wiOverrunTotal);
    setNum32("EdgeFrameRole", c.edgeFrameRole, uint32_t(__atomic_load_n(&gEdgeFrameRole, __ATOMIC_RELAXED)));
    setNum32("EdgeThreePset", c.edgeThreePset, uint32_t(__atomic_load_n(&gEdgeThreePset, __ATOMIC_RELAXED)));
    setNum32("BgQosEcorePin", c.bgQosEcorePin, uint32_t(__atomic_load_n(&gBgQosEcorePin, __ATOMIC_RELAXED)));
    setBool("BgOffPrime", c.bgOffPrime, __atomic_load_n(&gBgOffPrime, __ATOMIC_RELAXED) != 0);
    setNum64("FrameRoleLeases", c.roleLeases, __atomic_load_n(&frameRoleTracker.leaseGrants, __ATOMIC_RELAXED));
    setNum64("FrameRoleFloorHits", c.roleFloorHits, __atomic_load_n(&frameRoleTracker.floorHits, __ATOMIC_RELAXED));
    setNum64("ClusterBgEcorePins", c.bgEcorePins, __atomic_load_n(&clusterPlacementStats.bgEcorePins, __ATOMIC_RELAXED));
    setNum64("ClusterThermalSheds", c.thermalSheds, __atomic_load_n(&clusterPlacementStats.thermalSheds, __ATOMIC_RELAXED));
    setNum64("ClusterPicks0", c.clusterPicks[0], __atomic_load_n(&clusterPlacementStats.clusterPicks[0], __ATOMIC_RELAXED));
    setNum64("ClusterPicks1", c.clusterPicks[1], __atomic_load_n(&clusterPlacementStats.clusterPicks[1], __ATOMIC_RELAXED));
    setNum64("ClusterPicks2", c.clusterPicks[2], __atomic_load_n(&clusterPlacementStats.clusterPicks[2], __ATOMIC_RELAXED));
    const int32_t nextBattPct = s.power.percent >= 0 ? s.power.percent : -1;
    if (init || c.batteryPct != nextBattPct) {
        c.batteryPct = nextBattPct;
        if (nextBattPct >= 0) svc->setProperty("BatteryPercent", uint32_t(nextBattPct), 32);
        else svc->removeProperty("BatteryPercent");
        anyDirty = true;
    }
    setNum32("SampleIntervalMs", c.interval, s.interval);
    setNum32("ThermalStage", c.stage, s.stage);
    setNum32("SmoothBand", c.band, s.band);
    setNum32("ValidSensors", c.validSensors, t.validCount);
    setNum32("gpuCapLevel", c.gpuCap, s.cap);
    setTemp("SocMaxDeciC", c.socMax, t.socMaxDeci);
    setTemp("CpuMaxDeciC", c.cpuMax, t.cpuMaxDeci);
    setTemp(muyu_thermal::kHidCpu0Key, c.cpu0, t.cpu0Deci);
    setTemp(muyu_thermal::kHidCpu1Key, c.cpu1, t.cpu1Deci);
    setTemp(muyu_thermal::kHidCpu2Key, c.cpu2, t.cpu2Deci);
    setTemp(muyu_thermal::kHidGpuKey, c.gpuMax, t.gpuMaxDeci);
    setTemp("VideoDeciC", c.video, t.videoDeci);
    setTemp("DdrDeciC", c.ddr, t.ddrDeci);
    setTemp("CameraMaxDeciC", c.camera, t.cameraDeci);
    setTemp("ModemMaxDeciC", c.modem, t.modemDeci);
    setTemp("AossMaxDeciC", c.aoss, t.aossDeci);
    setTemp("BatteryDeciC", c.batt, s.power.battery);
    setTemp("PmicDieDeciC", c.pmic, s.power.pmic);
    for (unsigned d = 0; d < 3; ++d) {
        char key[40];
        if (init || c.live[d] != s.dom[d].live) {
            snprintf(key, sizeof(key), "Cpu%uLiveMHz", d);
            setNum32(key, c.live[d], s.dom[d].live);
        }
        if (init || c.req[d] != s.dom[d].requested) {
            snprintf(key, sizeof(key), "Cpu%uRequestMHz", d);
            setNum32(key, c.req[d], s.dom[d].requested);
        }
        if (init || c.episodes[d] != s.dom[d].episodes) {
            snprintf(key, sizeof(key), "Cpu%uClampEpisodes", d);
            setNum32(key, c.episodes[d], s.dom[d].episodes);
        }
        if (init || c.lowLive[d] != s.dom[d].lowLiveSamples) {
            snprintf(key, sizeof(key), "Cpu%uLowLiveSamples", d);
            setNum32(key, c.lowLive[d], s.dom[d].lowLiveSamples);
        }
        if (init || c.transLow[d] != s.dom[d].transientLowSamples) {
            snprintf(key, sizeof(key), "Cpu%uTransientLowSamples", d);
            setNum32(key, c.transLow[d], s.dom[d].transientLowSamples);
        }
        const uint64_t lc = __atomic_load_n(&schedState.levelChanges[d], __ATOMIC_RELAXED);
        if (init || c.levelChanges[d] != lc) {
            snprintf(key, sizeof(key), "Cpu%uSchedLevelChanges", d);
            setNum64(key, c.levelChanges[d], lc);
        }
        const uint64_t cu = __atomic_load_n(&schedState.cswUpdates[d], __ATOMIC_RELAXED);
        if (init || c.cswUpdates[d] != cu) {
            snprintf(key, sizeof(key), "Cpu%uCswUpdates", d);
            setNum64(key, c.cswUpdates[d], cu);
        }
        const uint64_t cs = __atomic_load_n(&schedState.cswSeen[d], __ATOMIC_RELAXED);
        if (init || c.cswSeen[d] != cs) {
            snprintf(key, sizeof(key), "Cpu%uCswSeen", d);
            setNum64(key, c.cswSeen[d], cs);
        }
        const uint32_t dc = uint32_t(__atomic_load_n(&schedState.domains[d].count, __ATOMIC_ACQUIRE));
        if (init || c.domCount[d] != dc) {
            snprintf(key, sizeof(key), "Cpu%uDomCount", d);
            setNum32(key, c.domCount[d], dc);
        }
        const bool er = schedState.ep[d].ready();
        if (init || c.epssReady[d] != er) {
            snprintf(key, sizeof(key), "Cpu%uEpssReady", d);
            setBool(key, c.epssReady[d], er);
        }
        const uint32_t nl = __atomic_load_n(&schedState.sched[d].nextLevel, __ATOMIC_RELAXED);
        if (init || c.nextLevel[d] != nl) {
            snprintf(key, sizeof(key), "Cpu%uNextLevel", d);
            setNum32(key, c.nextLevel[d], nl);
        }
        const uint32_t ml = __atomic_load_n(&schedState.sched[d].maxLevel, __ATOMIC_RELAXED);
        if (init || c.maxLevel[d] != ml) {
            snprintf(key, sizeof(key), "Cpu%uMaxLevel", d);
            setNum32(key, c.maxLevel[d], ml);
        }
        const uint64_t cf = __atomic_load_n(&schedState.commitFail[d], __ATOMIC_RELAXED);
        if (init || c.commitFail[d] != cf) {
            snprintf(key, sizeof(key), "Cpu%uCommitFail", d);
            setNum64(key, c.commitFail[d], cf);
        }
        const uint64_t ck = __atomic_load_n(&schedState.commitSkip[d], __ATOMIC_RELAXED);
        if (init || c.commitSkip[d] != ck) {
            snprintf(key, sizeof(key), "Cpu%uCommitSkip", d);
            setNum64(key, c.commitSkip[d], ck);
        }
    }
    setNum32("muyu-l3-epss", c.l3Enabled, uint32_t(__atomic_load_n(&gL3EpssEnabled, __ATOMIC_RELAXED)));
    setNum32("L3LiveMHz", c.l3LiveMhz, s.l3LiveMhz);
    setNum32("L3MaxMHz", c.l3MaxMhz, s.l3MaxMhz);
    setNum32("L3LutIdx", c.l3LutIdx, s.l3LutIdx);
    setNum32("L3LutCount", c.l3LutCount, s.l3LutCount);
    setNum64("L3Writes", c.l3Writes, s.l3Writes);
    setNum64("L3WriteSkips", c.l3Skips, s.l3Skips);
    if (anyDirty || s.timeMs - c.lastSampleTimePublishMs >= 2000ull) {
        c.lastSampleTimePublishMs = s.timeMs;
        svc->setProperty("SampleTimeMs", s.timeMs, 64);
    }
    c.valid = true;
}

static __attribute__((noinline)) void observeDomain(ClampMonitor &m, IOMemoryMap *map, unsigned d, uint64_t now, bool busy)
{
    auto *r = map ? reinterpret_cast<const volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
    uint32_t requested = 0, live = 0;
    bool transient = false;
    if (r) {
        bool recentlyCommitted = false;
        if (d < SchedState::kMaxDomains && __atomic_load_n(&gCpuGovernor, __ATOMIC_RELAXED) == 1) {
            const uint64_t lastUpd = __atomic_load_n(&schedState.sched[d].lastUpdate, __ATOMIC_ACQUIRE);
            uint64_t settleAbs = 0;
            nanoseconds_to_absolutetime(1000000ull, &settleAbs); // 1 ms settling window
            const uint64_t nowAbs = mach_absolute_time();
            recentlyCommitted = (lastUpd != 0ull && nowAbs >= lastUpd && (nowAbs - lastUpd) < settleAbs);
        }
        // Non-blocking re-sample (settleDelayUs=0): avoids 3x IODelay(150) = 450 us busy-spin per tick
        // while still detecting torn concurrent gov=1 updates and recentlyCommitted PLL ramps.
        sampleEpssDomainSnapshot(
            [r](unsigned word) { return r[word]; },
            kEpssCores[d], kMaxLut,
            requested, live, transient,
            [](uint32_t) {},
            0u, recentlyCommitted);
    }
    m.observe(now, requested, live, busy, transient);
}

static sm8750display::Follow gDisplay;
static uint32_t gBlanked = 2, gGeneration;
static uint64_t gLastFrameMs;

static void signalChange()
{
    __atomic_add_fetch(&gGeneration, 1u, __ATOMIC_RELEASE);
    wakeCpuGovernor();
}

static void noteFrame()
{
    if (__atomic_load_n(&gParked, __ATOMIC_ACQUIRE)) return;
    const uint64_t now = uptimeMs();
    const uint64_t last = __atomic_exchange_n(&gLastFrameMs, now, __ATOMIC_ACQ_REL);
    // In gov=1 (scheduler-driven PELT), display swaps do not drive CPU floors or bus votes;
    // avoid waking governorThread on every swap burst (legacy gov=0 still wakes).
    if (!schedGovernorActive() && (!last || now - last > 250)) signalChange();
}

static uint32_t gGpuCapLevel;
static uint32_t gThermalCpuStage;
static uint32_t gTouchEvents;
static uint64_t gSubmits;
static uint32_t gFrameEvents;

static __attribute__((noinline)) int applyBusOpp(
    uint32_t &busTransitions, bool firstSuccess[3],
    uint32_t ddrIdx, uint32_t llccIdx, bool forceLog)
{
    const auto v = muyu_thermal_policy::encodeBusOppVote(
        ddrIdx, llccIdx,
        gDynamicBusBcms.validMc0 ? &gDynamicBusBcms.mc0 : nullptr,
        gDynamicBusBcms.validSh0 ? &gDynamicBusBcms.sh0 : nullptr);
    MuyuRpmhCmd cmds[5] = {
        {v.mc0Addr, v.mc0Data, 1u},
        {v.sh1Addr, v.sh1Data, 0u},
        {v.sh0Addr, v.sh0Data, 1u},
        {0u, 0u, 0u},
        {0u, 0u, 0u},
    };
    uint32_t cmdCount = 3u;
    const unsigned tierIdx = static_cast<unsigned>(v.railTier);
    const bool withRails = gDynamicRails.valid && (tierIdx < 3u);
    if (withRails) {
        cmds[3] = {gDynamicRails.cxAddr, gDynamicRails.cxHlvl[tierIdx], 1u};
        cmds[4] = {gDynamicRails.mxAddr, gDynamicRails.mxHlvl[tierIdx], 1u};
        cmdCount = 5u;
    }
    const int kr = piano_rpmh_write_batch(muyu_thermal::kRpmhStateActive, cmds, cmdCount);
    ++busTransitions;
    const bool firstSuccessfulTier = kr == 0 && tierIdx < 3u && !firstSuccess[tierIdx];
    if (kr == 0 && tierIdx < 3u)
        firstSuccess[tierIdx] = true;
    if (forceLog || busTransitions <= 12u || kr != 0 || firstSuccessfulTier) {
        if (withRails) {
            IOLog("MuyuBusDcvs: ddr[%u]=%uMHz llcc[%u]=%u.%uMHz mc0=%#x sh0=%#x cx=hlvl%u(%u) mx=hlvl%u(%u) kr=%d (n=%u)\n",
                  v.ddrIdx, v.ddrMhz, v.llccIdx, v.llccMhzX10 / 10u, v.llccMhzX10 % 10u,
                  v.mc0Data, v.sh0Data,
                  gDynamicRails.cxHlvl[tierIdx], gDynamicRails.cxVlvl[tierIdx],
                  gDynamicRails.mxHlvl[tierIdx], gDynamicRails.mxVlvl[tierIdx],
                  kr, busTransitions);
        } else {
            IOLog("MuyuBusDcvs: ddr[%u]=%uMHz llcc[%u]=%u.%uMHz mc0=%#x sh0=%#x kr=%d (n=%u)\n",
                  v.ddrIdx, v.ddrMhz, v.llccIdx, v.llccMhzX10 / 10u, v.llccMhzX10 % 10u,
                  v.mc0Data, v.sh0Data, kr, busTransitions);
        }
    }
    return kr;
}

static __attribute__((noinline)) int applyBusTier(
    uint32_t &busTransitions, bool firstSuccess[3],
    muyu_thermal::BusTier tier, bool forceLog)
{
    const auto p = muyu_thermal::busParamsForTier(tier);
    MuyuRpmhCmd cmds[5] = {
        {0x50000u, p.mc0Data, 1u},
        {0x50008u, p.sh1Data, 0u},
        {0x50004u, p.sh0Data, 1u},
        {0u, 0u, 0u},
        {0u, 0u, 0u},
    };
    uint32_t cmdCount = 3u;
    const unsigned tierIdx = static_cast<unsigned>(tier);
    const bool withRails = gDynamicRails.valid && (tierIdx < 3u);
    if (withRails) {
        cmds[3] = {gDynamicRails.cxAddr, gDynamicRails.cxHlvl[tierIdx], 1u};
        cmds[4] = {gDynamicRails.mxAddr, gDynamicRails.mxHlvl[tierIdx], 1u};
        cmdCount = 5u;
    }
    const int kr = piano_rpmh_write_batch(muyu_thermal::kRpmhStateActive, cmds, cmdCount);
    ++busTransitions;
    const bool firstSuccessfulTier = kr == 0 && !firstSuccess[tierIdx];
    if (kr == 0)
        firstSuccess[tierIdx] = true;
    if (forceLog || busTransitions <= 12u || kr != 0 || firstSuccessfulTier) {
        if (withRails) {
            IOLog("MuyuBusDcvs: tier=%s mc0=%#x sh0=%#x cx=hlvl%u(%u) mx=hlvl%u(%u) kr=%d (n=%u)\n",
                  p.tag, p.mc0Data, p.sh0Data,
                  gDynamicRails.cxHlvl[tierIdx], gDynamicRails.cxVlvl[tierIdx],
                  gDynamicRails.mxHlvl[tierIdx], gDynamicRails.mxVlvl[tierIdx],
                  kr, busTransitions);
        } else {
            IOLog("MuyuBusDcvs: tier=%s mc0=%#x sh0=%#x kr=%d (n=%u)\n",
                  p.tag, p.mc0Data, p.sh0Data, kr, busTransitions);
        }
    }
    return kr;
}

static __attribute__((noinline)) void submitBusTarget(
    IOService *service, muyu_thermal_policy::BusCommit &votes, muyu_thermal_policy::BusTarget next,
    uint32_t &busTransitions, bool firstSuccess[3], bool forceLog)
{
    const uint32_t epoch = __atomic_load_n(&gBusSleepEpoch, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&gSystemSleeping, __ATOMIC_ACQUIRE)) return;
    const uint32_t token = votes.begin(next, uptimeMs());
    if (!token) return;
    service->setProperty("BusVoteConfirmed", false);
    const int rc = next.byIndex
        ? applyBusOpp(busTransitions, firstSuccess, next.ddr, next.llcc, forceLog)
        : applyBusTier(busTransitions, firstSuccess, next.tier, forceLog);
    if (__atomic_load_n(&gSystemSleeping, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gBusSleepEpoch, __ATOMIC_ACQUIRE) != epoch) {
        votes.invalidate();
        service->setProperty("BusRetryPending", false);
        return;
    }
    const bool accepted = votes.finish(token, rc, uptimeMs());
    service->setProperty("BusVoteResult", static_cast<uint32_t>(rc), 32);
    service->setProperty("BusVoteFailures", static_cast<uint32_t>(votes.failures), 32);
    service->setProperty("BusRetryPending", votes.retryAt != 0);
    if (!accepted) {
        service->setProperty("BusTier", "unknown");
        service->removeProperty("BusDdrIdx");
        service->removeProperty("BusDdrMHz");
        service->removeProperty("BusLlccIdx");
        service->removeProperty("BusLlccMHzX10");
        if (votes.failures == votes.kAttemptLimit)
            IOLog("MuyuBusDcvs: retry budget exhausted, result=%d\n", rc);
        return;
    }
    service->setProperty("BusTier", muyu_thermal::busParamsForTier(next.tier).tag);
    if (next.byIndex) {
        service->setProperty("BusDdrIdx", next.ddr, 32);
        service->setProperty("BusDdrMHz", muyu_bus_ddr_table_mhz()[next.ddr], 32);
        service->setProperty("BusLlccIdx", next.llcc, 32);
        service->setProperty("BusLlccMHzX10", muyu_bus_llcc_table_mhz_x10()[next.llcc], 32);
    }
    service->setProperty("BusActiveSequence", __atomic_load_n(&gThermalSleepCount, __ATOMIC_ACQUIRE), 32);
    service->setProperty("BusVoteConfirmed", true);
}

static __attribute__((noinline)) void applyBusSleepRelease(IOService *service)
{
    muyu_thermal::RpmhSleepVote votes[5] = {};
    uint32_t voteCount = muyu_thermal::buildBusSleepReleaseVotes(
        gDynamicRails.valid, gDynamicRails.cxAddr, gDynamicRails.mxAddr, votes);
    MuyuRpmhCmd cmds[6] = {};
    for (uint32_t i = 0; i < voteCount; ++i) {
        cmds[i] = {votes[i].addr, votes[i].data, votes[i].wait};
    }
    uint32_t mm0SleepAddr = 0u;
    if (__atomic_load_n(&gMm0VoteEnabled, __ATOMIC_ACQUIRE)) {
        if (IOLock *lk = __atomic_load_n(&gMm0Lock, __ATOMIC_ACQUIRE)) {
            IOLockLock(lk);
            gScanoutFloor = {};
            if (gDynamicMm0.valid && gMm0HasVoted) {
                mm0SleepAddr = gDynamicMm0.bcm.addr;
                gMm0HasVoted = false;
            }
            IOLockUnlock(lk);
        }
    }
    if (mm0SleepAddr != 0u) {
        cmds[voteCount++] = {mm0SleepAddr, 0u, 1u};
    }
    const int kr = piano_rpmh_write_batch(muyu_thermal::kRpmhStateSleep, cmds, voteCount);
    service->setProperty("BusSleepVoteResult", static_cast<uint32_t>(kr), 32);
    IOLog("MuyuBusDcvs: sleep-set release count=%u rails=%u mm0=%#x mc0=0 sh1=0 sh0=0 cx=0 mx=0 kr=%d\n",
          voteCount, gDynamicRails.valid ? 1u : 0u, mm0SleepAddr, kr);
}

static __attribute__((noinline)) bool applyThermalChargeCap(IOService *service, uint32_t capMa)
{
    IOService *pwr = copyService("MuyuPower");
    if (!pwr) return false;
    OSDictionary *dict = OSDictionary::withCapacity(1);
    OSNumber *num = OSNumber::withNumber(capMa, 32);
    IOReturn rc = kIOReturnNoMemory;
    if (dict && num) {
        dict->setObject("muyu-charge-ma", num);
        rc = pwr->setProperties(dict);
    }
    OSSafeReleaseNULL(num);
    OSSafeReleaseNULL(dict);
    pwr->release();
    if (rc == kIOReturnSuccess) {
        service->setProperty("ThermalChargeCapMa", capMa, 32);
        service->setProperty("ThermalChargeThrottled", capMa != 0u);
        return true;
    }
    return false;
}

static __attribute__((noinline)) void publishBusArbiterTelemetry(IOService *service, const struct muyu_bus_decision *busDec)
{
    char tbuf[MUYU_BUS_TELEMETRY_MAX];
    if (muyu_bus_format_telemetry(busDec, tbuf, sizeof(tbuf)) > 0)
        service->setProperty("BusArbiter", tbuf);
}

static inline muyu_l3::Profile mapProfileForL3(Profile mode)
{
    switch (mode) {
        case Profile::Park: return muyu_l3::Profile::Park;
        case Profile::Performance: return muyu_l3::Profile::Performance;
        case Profile::Low: return muyu_l3::Profile::Low;
        case Profile::Battery: return muyu_l3::Profile::Battery;
        case Profile::AC:
        case Profile::Unknown:
        default: return muyu_l3::Profile::Balanced;
    }
}

static inline muyu_sched_edge::ThermalProfile mapProfileForEdge(Profile mode)
{
    switch (mode) {
        case Profile::Park: return muyu_sched_edge::ThermalProfile::Park;
        case Profile::Low: return muyu_sched_edge::ThermalProfile::Low;
        case Profile::Battery: return muyu_sched_edge::ThermalProfile::Battery;
        case Profile::AC: return muyu_sched_edge::ThermalProfile::AC;
        case Profile::Performance: return muyu_sched_edge::ThermalProfile::Performance;
        case Profile::Unknown:
        default: return muyu_sched_edge::ThermalProfile::Unknown;
    }
}

static void syncSchedEdgeProfile(Profile mode, bool darkPark, uint32_t thermalStage)
{
    if (&sched_edge_mcore_set_profile == nullptr) return;
    const bool dyn = (&sched_edge_mcore_get_dynamic != nullptr)
        ? (sched_edge_mcore_get_dynamic() != 0u)
        : (__atomic_load_n(&gEdgeDynamicEnable, __ATOMIC_ACQUIRE) != 0);
    gSchedEdgeCtrl.sync(mapProfileForEdge(mode), darkPark, thermalStage, dyn,
                        [](uint32_t target) -> bool {
                            return sched_edge_mcore_set_profile(target) == KERN_SUCCESS;
                        });
}

static __attribute__((noinline)) void initL3Epss(IOService *service, bool enabledAtBoot)
{
    gL3Ctrl.reset();
    __atomic_store_n(&gL3EpssReady, 0u, __ATOMIC_RELEASE);
    if (service) {
        service->setProperty("L3EpssReady", false);
        service->setProperty("L3LutCount", uint64_t(0), 32);
        service->setProperty("L3MinMHz", uint64_t(0), 32);
        service->setProperty("L3MaxMHz", uint64_t(0), 32);
        service->setProperty("L3LiveMHz", uint64_t(0), 32);
        service->setProperty("L3LutIdx", uint64_t(0), 32);
    }
    if (!enabledAtBoot) {
        IOLog("MuyuL3Epss: disabled via muyu-l3-epss=0\n");
        return;
    }
    gL3EpssMap = mapMmioWindow(muyu_l3::kBasePhys, muyu_l3::kMapBytes);
    if (!gL3EpssMap) {
        IOLog("MuyuL3Epss: failed to map 0x%llx (size %#x), failing closed\n",
              (unsigned long long)muyu_l3::kBasePhys, muyu_l3::kMapBytes);
        return;
    }
    auto *regs = reinterpret_cast<volatile const uint32_t *>(gL3EpssMap->getVirtualAddress());
    if (!regs || !gL3Ctrl.init([regs](uint32_t off) { return regs[off / 4u]; })) {
        gL3EpssMap->release();
        gL3EpssMap = nullptr;
        IOLog("MuyuL3Epss: LUT empty or invalid at 0x%llx+%#x, failing closed\n",
              (unsigned long long)muyu_l3::kBasePhys, muyu_l3::kLutOffset);
        return;
    }
    __atomic_store_n(&gL3EpssReady, 1u, __ATOMIC_RELEASE);
    if (service) {
        service->setProperty("L3EpssReady", true);
        service->setProperty("L3LutCount", uint64_t(gL3Ctrl.lut.count), 32);
        service->setProperty("L3MinMHz", uint64_t(gL3Ctrl.minMhz()), 32);
        service->setProperty("L3MaxMHz", uint64_t(gL3Ctrl.maxMhz()), 32);
        service->setProperty("L3LiveMHz", uint64_t(gL3Ctrl.currentMhz()), 32);
        service->setProperty("L3LutIdx", uint64_t(gL3Ctrl.currentIdx()), 32);
    }
    IOLog("MuyuL3Epss: ready base=0x%llx vote=+%#x lut=%u min=%uMHz max=%uMHz bootIdx=%u (%uMHz)\n",
          (unsigned long long)muyu_l3::kBasePhys, muyu_l3::kVoteOffset,
          gL3Ctrl.lut.count, gL3Ctrl.minMhz(), gL3Ctrl.maxMhz(),
          gL3Ctrl.bootIdx, gL3Ctrl.lut.freqMhzAt(gL3Ctrl.bootIdx));
}

static __attribute__((noinline)) void sleepParkL3Epss()
{
    if (!gL3EpssMap || !gL3Ctrl.ready())
        return;
    if (__atomic_load_n(&gL3EpssEnabled, __ATOMIC_ACQUIRE) == 0) {
        gL3Ctrl.onResume();
        return;
    }
    auto *regs = reinterpret_cast<volatile uint32_t *>(gL3EpssMap->getVirtualAddress());
    gL3Ctrl.parkForSleep([regs](uint32_t off, uint32_t val) {
        regs[off / 4u] = val;
        __asm__ volatile("dsb sy" ::: "memory");
    });
}

static __attribute__((noinline)) void resumeL3Epss()
{
    if (!gL3Ctrl.ready())
        return;
    gL3Ctrl.onResume();
    __atomic_store_n(&gL3ForceReapply, 1u, __ATOMIC_RELEASE);
}

enum L3StepFlags : uint32_t {
    kL3FlagDarkPark = 1u << 0,
    kL3FlagSysSleeping = 1u << 1,
    kL3FlagMissingHot = 1u << 2,
    kL3FlagBoostActive = 1u << 3,
    kL3FlagCompositorBusy = 1u << 4,
    kL3FlagBusDcvsActive = 1u << 5,
    kL3FlagLogTransition = 1u << 6,
};

static __attribute__((noinline)) void stepL3Epss(
    Snapshot &status, const CpuEpssTargets &desired, const CoreActivityDelta &actDelta,
    const struct muyu_bus_decision *busDec, const muyu_thermal_policy::BusTarget &appliedBus, uint32_t flags, int govMode)
{
    if (!gL3EpssMap || !gL3Ctrl.ready())
        return;
    if (__atomic_load_n(&gL3EpssEnabled, __ATOMIC_ACQUIRE) == 0)
        return;
    uint32_t ddrRatioPermille = 0u;
    uint32_t ddrIdx = 0u;
    bool hasDdrIdx = false;
    if (flags & kL3FlagBusDcvsActive) {
        if (__atomic_load_n(&gBusArbiterEnabled, __ATOMIC_RELAXED) != 0) {
            ddrIdx = appliedBus.ddr;
            hasDdrIdx = true;
            ddrRatioPermille = muyu_l3::ratioPermille(ddrIdx, MUYU_BUS_DDR_LEVEL_COUNT - 1u);
        } else {
            ddrRatioPermille = (appliedBus.tier == BusTier::High) ? 1000u :
                               (appliedBus.tier == BusTier::Mid) ? 500u : 0u;
        }
    }
    uint32_t gpuBoostPermille = 0u;
    bool gpuActive = false;
    if (busDec && busDec->gpu_kbps > 0ull) {
        gpuActive = true;
        const uint64_t scaled = (busDec->gpu_kbps >= 20000000ull)
            ? 1000ull : ((busDec->gpu_kbps * 1000ull) / 20000000ull);
        gpuBoostPermille = static_cast<uint32_t>(scaled);
    }
    uint32_t ratio[3] = {};
    for (unsigned d = 0; d < 3u; ++d) {
        if (govMode == 1 && schedState.maxKhz[d] > 0u) {
            const uint32_t curK = __atomic_load_n(&schedState.curKhz[d], __ATOMIC_RELAXED);
            ratio[d] = muyu_l3::ratioPermille(curK, schedState.maxKhz[d]);
        } else {
            ratio[d] = muyu_l3::clampPermille(desired.pct[d] * 10u);
        }
    }
    const bool darkPark = (flags & kL3FlagDarkPark) != 0u;
    muyu_l3::DemandInput in{};
    in.profile = mapProfileForL3(status.mode);
    in.darkPark = darkPark;
    in.systemSleeping = (flags & kL3FlagSysSleeping) != 0u;
    in.missingHot = (flags & kL3FlagMissingHot) != 0u;
    in.thermalStage = status.stage;
    in.smoothBand = status.band;
    in.eRatioPermille = ratio[0];
    in.pRatioPermille = ratio[1];
    in.xRatioPermille = ratio[2];
    in.hasBusyPct = actDelta.hasBusyPct;
    in.eBusyPct = actDelta.eBusyPct;
    in.pBusyPct = actDelta.pBusyPct;
    in.xBusyPct = actDelta.xBusyPct;
    in.pMaxBusyPct = actDelta.pMaxBusyPct;
    in.boostActive = (flags & kL3FlagBoostActive) != 0u;
    in.compositorBusy = (flags & kL3FlagCompositorBusy) != 0u;
    in.ddrRatioPermille = ddrRatioPermille;
    in.gpuBoostPermille = gpuBoostPermille;
    in.ddrIdx = ddrIdx;
    in.hasDdrIdx = hasDdrIdx;
    in.gpuActive = gpuActive;

    const bool force = __atomic_exchange_n(&gL3ForceReapply, 0u, __ATOMIC_ACQ_REL) != 0u;
    const uint32_t prevIdx = gL3Ctrl.currentIdx();
    auto *regs = reinterpret_cast<volatile uint32_t *>(gL3EpssMap->getVirtualAddress());
    const bool wrote = gL3Ctrl.update(in, [regs](uint32_t off, uint32_t val) {
        regs[off / 4u] = val;
        __asm__ volatile("dsb sy" ::: "memory");
    }, force);
    status.l3LiveMhz = gL3Ctrl.currentMhz();
    status.l3MaxMhz = gL3Ctrl.maxMhz();
    status.l3LutIdx = gL3Ctrl.currentIdx();
    status.l3LutCount = gL3Ctrl.lut.count;
    status.l3Writes = gL3Ctrl.writes;
    status.l3Skips = gL3Ctrl.skips;
    if (wrote && ((flags & kL3FlagLogTransition) || force || gL3Ctrl.writes <= 8ull)) {
        IOLog("MuyuL3Epss: idx %u->%u (%uMHz/%uMHz) profile=%s dark=%u stage=%u band=%u writes=%llu skips=%llu\n",
              prevIdx, gL3Ctrl.currentIdx(), gL3Ctrl.currentMhz(), gL3Ctrl.maxMhz(),
              profileName(status.mode), darkPark ? 1u : 0u, status.stage, status.band,
              (unsigned long long)gL3Ctrl.writes, (unsigned long long)gL3Ctrl.skips);
    }
}

static void governorThread(void *context, wait_result_t)
{
    auto *service = static_cast<MuyuThermal *>(context);
    unsigned basePct = bootArg("muyu-cpufreq", 100);
    if (basePct > 100u)
        basePct = 100u;
    unsigned midPct = bootArg("muyu-cpufreq-mid", 48);
    if (midPct > basePct)
        midPct = basePct;
    unsigned perfPct = bootArg("muyu-cpufreq-perf", 0);
    if (perfPct > 100u)
        perfPct = 100u;
    unsigned primePct = bootArg("muyu-cpufreq-prime", basePct);
    if (primePct > 100u)
        primePct = 100u;
    unsigned idlePct = bootArg("muyu-cpufreq-idle", 15);
    if (idlePct > basePct)
        idlePct = basePct;
    unsigned frameHoldMs = bootArg("muyu-cpufreq-hold-ms", 300);
    if (frameHoldMs < 50u)
        frameHoldMs = 50u;
    if (frameHoldMs > 2000u)
        frameHoldMs = 2000u;
    const bool thermalEnabled = bootArg("muyu-thermal-off", 0) == 0;
    const bool cpuCouple = bootArg("muyu-thermal-cpu-couple", 0) != 0;
    const bool busDcvsEnabled = bootArg("muyu-bus-dcvs", 1) >= 1u;
    const bool busArbiterEnabled = bootArg("muyu-bus-arbiter", 1) >= 1u;
    const unsigned requestedBurst = bootArg("muyu-bus-burst", 0);
    const unsigned burstMode = thermalEnabled && busDcvsEnabled && busArbiterEnabled &&
                               requestedBurst <= 2u ? requestedBurst : 0u;
    muyu_thermal_policy::CpuBusBurst burst{};
    service->setProperty("muyu-bus-burst", burstMode != 0u);
    service->setProperty("muyu-bus-burst-mode", burstMode, 32);
    __atomic_store_n(&gBusArbiterEnabled, busArbiterEnabled ? 1 : 0, __ATOMIC_RELEASE);
    const bool thermalChargeEnabled = MuyuConfig::get("muyu-thermal-charge", uint32_t(1)) != 0u;
    const int storageBoostBoot = MuyuConfig::get("muyu-storage-boost", uint32_t(1)) != 0u ? 1 : 0;
    __atomic_store_n(&gStorageBoostEnabled, storageBoostBoot, __ATOMIC_RELEASE);
    service->setProperty("muyu-storage-boost", uint64_t(storageBoostBoot), 32);

    IOLock *wakeLock = __atomic_load_n(&gCpuWakeLock, __ATOMIC_ACQUIRE);

    IOMemoryMap *epssMaps[3] = {};
    for (unsigned d = 0; d < 3u; ++d) {
        epssMaps[d] = mapMmioWindow(kEpssBase[d], 0x1000u);
        gEpssMaps[d] = epssMaps[d];
    }
    gThermalService = service;
    if (IOLock *swLock = __atomic_load_n(&gGovSwitchLock, __ATOMIC_ACQUIRE)) {
        IOLockLock(swLock);
        initEpssSchedState(service, epssMaps);
        IOLockUnlock(swLock);
    } else {
        initEpssSchedState(service, epssMaps);
    }
    initL3Epss(service, __atomic_load_n(&gL3EpssEnabled, __ATOMIC_ACQUIRE) != 0);

    IOMemoryMap *tsensMap0 = thermalEnabled ? mapMmioWindow(muyu_thermal::kTsens0Base, muyu_thermal::kTsensMapBytes) : nullptr;
    IOMemoryMap *tsensMap1 = thermalEnabled ? mapMmioWindow(muyu_thermal::kTsens1Base, muyu_thermal::kTsensMapBytes) : nullptr;
    auto *tsens0 = tsensMap0 ? reinterpret_cast<volatile const uint32_t *>(tsensMap0->getVirtualAddress()) : nullptr;
    auto *tsens1 = tsensMap1 ? reinterpret_cast<volatile const uint32_t *>(tsensMap1->getVirtualAddress()) : nullptr;
    IOMemoryMap *tsensMap2 = thermalEnabled ? mapMmioWindow(muyu_thermal::kTsens2Base, muyu_thermal::kTsensMapBytes) : nullptr;
    auto *tsens2 = tsensMap2 ? reinterpret_cast<volatile const uint32_t *>(tsensMap2->getVirtualAddress()) : nullptr;
    service->setProperty("EpssMapMask", (epssMaps[0] ? 1u : 0u) | (epssMaps[1] ? 2u : 0u) |
                         (epssMaps[2] ? 4u : 0u), 32);
    service->setProperty("ThermalEnabled", thermalEnabled);
    service->setProperty("gpuCapLevel", static_cast<unsigned long long>(0), 32);
    service->setProperty("TsensMapMask", (tsens0 ? 1u : 0u) | (tsens1 ? 2u : 0u) | (tsens2 ? 4u : 0u), 32);
    service->setProperty("BusTier", busDcvsEnabled ? "pending" : "off");

    muyu_thermal::ThermalGuardState thermal{};
    thermal.cpuCouple = cpuCouple;
    muyu_thermal::SmoothThermalState smoothThermal{};
    smoothThermal.cpuCouple = cpuCouple;
    muyu_thermal::CpuEpssTargets thermalDomainCaps{{basePct, basePct, basePct}};
    if (!thermalEnabled) {
        thermalDomainCaps = muyu_thermal::SmoothThermalState::capsForBand(0);
    }
    const uint64_t startMs = uptimeMs();
    uint64_t lastLoopMs = startMs;
    uint64_t lastPeriodicLogMs = 0;
    uint64_t touchActiveUntilMs = 0;
    uint64_t sustainedDragUntilMs = 0;
    uint64_t wsBusyUntilMs = 0;
    uint64_t touchWindowStartMs = 0;
    uint32_t touchBurstCount = 0;
    bool did6s = false, did30s = false;
    muyu_thermal::BusDcvsState busDcvs{};
    busDcvs.lastHighMs = startMs;
    busDcvs.lastMidMs = startMs;
    muyu_thermal_policy::BusCommit busVotes;
    uint32_t busTransitions = 0;
    bool firstSuccess[3] = {};

    uint32_t prevTouch = __atomic_load_n(&gTouchEvents, __ATOMIC_ACQUIRE);
    uint32_t prevFrames = 0;
    uint64_t prevWsSub = 0, prevFramePoll = startMs;
    uint64_t prevDispSwaps = (&native_gop_display_swaps) ? native_gop_display_swaps() : 0ull;
    uint32_t prevCoreEv[8] = {};
    snapshotCoreActivity(prevCoreEv);
    uint64_t prevMach = mach_absolute_time();
    uint64_t prevIdleNow = 0;
    uint64_t prevIdleTicks[8] = {};
    bool havePrevIdle = (&piano_cpuidle_snapshot_ticks != nullptr) &&
                        (piano_cpuidle_snapshot_ticks(&prevIdleNow, prevIdleTicks) != 0);
    muyu_thermal::CpuEpssTargets appliedTargets{};
    bool first = true;
    bool pendingSmp = !__atomic_load_n(&armcpu_smp_running, __ATOMIC_ACQUIRE);

    const bool shutdownArg = thermalEnabled && bootArg("muyu-thermal-shutdown", 1) == 1;
    if (thermalEnabled) {
        IOLog("MuyuThermal: guard armed (tsens0=%s tsens1=%s tsens2=%s baseCpuPct=%u%% perfPct=%u%% midPct=%u%% primePct=%u%% idlePct=%u%% holdMs=%u busDcvs=%u busHoldMs=%llu(perf %llu) shutdown=%u cpuCouple=%u srbGuard=1, smooth=77/83/90C perfSmooth=92/96/100C warm=92C(perf 94C)/86C(perf 92C) hot=99C(perf 100C)/92C(perf 96C) emerg=105C(perf 105C)/97C(perf 101C))\n",
              tsens0 ? "ok" : "nomap", tsens1 ? "ok" : "nomap", tsens2 ? "ok" : "nomap",
              basePct, perfPct, midPct, primePct, idlePct, frameHoldMs, busDcvsEnabled ? 1u : 0u,
              (unsigned long long)muyu_thermal_policy::kBusHystDownMs,
              (unsigned long long)muyu_thermal_policy::kPerfBusHystDownMs, shutdownArg ? 1u : 0u,
              cpuCouple ? 1u : 0u);
    } else {
        IOLog("MuyuThermal: disabled via muyu-thermal-off=1\n");
    }

    gLoopStatus = Snapshot{};
    Snapshot &status = gLoopStatus;
    status.shutdown = shutdownArg;
    const bool performance = bootArg("muyu-thermal-performance", 0) == 1;
    gLoopProtection = Protection{};
    Protection &protection = gLoopProtection;
    ThermalStatePublisher thermalStatePub{};
    thermalStatePub.update(0u); // initial property published in MuyuThermal::start()
    ThermalChargeState thermalCharge{};
    service->setProperty("ThermalChargeEnabled", thermalChargeEnabled);
    service->setProperty("ThermalChargeThrottled", false);
    service->setProperty("ThermalChargeCapMa", uint64_t(0), 32);
    bool emergencyVoted = false;
    bool halted = false, low = false, panelDark = false, darkPark = false;
    muyu_thermal_policy::DarkParkPolicy darkParkPolicy{};
    uint64_t nextSample = 0, nextPower = 0, nextPublish = 0, nextLoad = 0;
    uint64_t selfTicks[8] = {};
    CoreActivityDelta actDelta{};
    int domBusyPermille[3] = {-1, -1, -1};
    IOService *gpu = nullptr;
    uint64_t nextGpuLookupMs = 0;
    auto *policy = copyService("Sm8750Policy");
    if (policy) {
        uint32_t unset = 2;
        int blanked = property(policy, "sm8750-policy-blanked");
        if (blanked < 0) blanked = property(policy, "piano-policy-blanked");
        __atomic_compare_exchange_n(&gBlanked, &unset, uint32_t(blanked == 1),
                                    false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        policy->release();
    }
    if (native_gop_thermal_listen) native_gop_thermal_listen(service);
    gDisplay.start([](void *, int) { signalChange(); }, nullptr);

    for (;;) {
        if (__atomic_load_n(&gSystemSleeping, __ATOMIC_ACQUIRE) != 0u) {
            const uint32_t sleepNum = __atomic_add_fetch(&gThermalSleepCount, 1u, __ATOMIC_ACQ_REL);
            if (busDcvsEnabled && did6s) {
                busVotes.invalidate();
                service->setProperty("BusVoteConfirmed", false);
                service->setProperty("BusRetryPending", false);
                applyBusSleepRelease(service);
                service->setProperty("BusSleepSequence", sleepNum, 32);
            }
            sleepParkL3Epss();
            if (__atomic_load_n(&gTimerRegistryEnable, __ATOMIC_RELAXED) != 0 && gTimerGovLoopSlot >= 0)
                muyu_timer_record_fire(&gTimerRegistry, gTimerGovLoopSlot);
            IOLockLock(wakeLock);
            if (__atomic_load_n(&gSystemSleeping, __ATOMIC_ACQUIRE) != 0u) {
                __atomic_store_n(&gThreadParked, 1u, __ATOMIC_RELEASE);
                IOLockWakeup(wakeLock, &gThreadParked, true);
                while (__atomic_load_n(&gSystemSleeping, __ATOMIC_ACQUIRE) != 0u) {
                    IOLockSleep(wakeLock, &gSystemSleeping, THREAD_UNINT);
                }
                __atomic_store_n(&gThreadParked, 0u, __ATOMIC_RELEASE);
            }
            IOLockUnlock(wakeLock);
            havePrevIdle = false;
            domBusyPermille[0] = domBusyPermille[1] = domBusyPermille[2] = -1;
            gInputWakeThrottle.reset();
            gBusVoteTracker.reset();
            nextSample = nextPower = nextPublish = nextLoad = 0;
            lastLoopMs = prevFramePoll = uptimeMs();
            resumeL3Epss();
            if (busDcvsEnabled && did6s) {
                const auto wakeVote = __atomic_load_n(&gBusArbiterEnabled, __ATOMIC_RELAXED)
                    ? busVotes.target : muyu_thermal_policy::BusTarget::legacy(busDcvs.tier);
                submitBusTarget(service, busVotes, wakeVote, busTransitions, firstSuccess, true);
            }
            IOLog("MuyuThermal: resumed from sleep #%u (poll restored, busTier=%s)\n",
                  sleepNum, busVotes.confirmed ? busParamsForTier(busVotes.applied.tier).tag : "unknown");
        }
        const unsigned runningCpu = unsigned(cpu_number());
        const uint64_t began = thread_get_runtime_self();
        const uint32_t generation = __atomic_load_n(&gGeneration, __ATOMIC_ACQUIRE);
        applyBgOffPrimePolicy(service);
        const uint64_t nowMs = uptimeMs();
        const uint64_t elapsedMs = nowMs - startMs;
        const bool wasPanelDark = panelDark;
        const bool wasDarkPark = darkPark;
        const bool manualBlanked = __atomic_load_n(&gBlanked, __ATOMIC_ACQUIRE) == 1;
        panelDark = muyu_thermal::effectiveDark(gDisplay.dark(), manualBlanked, elapsedMs);
        __atomic_store_n(&gPanelDark, uint32_t(panelDark), __ATOMIC_RELEASE);
        if (panelDark != wasPanelDark) {
            __atomic_store_n(&gLastFrameMs, 0ull, __ATOMIC_RELEASE);
            gInputWakeThrottle.reset();
            gBusVoteTracker.reset();
            if (panelDark) {
                __atomic_store_n(&tracker.inputBoostUntilAbs, 0ull, __ATOMIC_RELEASE);
                __atomic_store_n(&tracker.compositorActiveUntilAbs, 0ull, __ATOMIC_RELEASE);
                __atomic_store_n(&tracker.bootWarmupUntilAbs, 0ull, __ATOMIC_RELEASE);
                __atomic_store_n(&tracker.launchBoostUntilAbs, 0ull, __ATOMIC_RELEASE);
                gStorageBoost.release();
                gLaunchBoost.clear();
                frameRoleTracker.resetLeases();
                tracker.resetDeadlineActive();
            } else {
                havePrevIdle = false;
            }
            touchActiveUntilMs = panelDark ? 0 : nowMs + 600;
            sustainedDragUntilMs = wsBusyUntilMs = 0;
            touchBurstCount = 0;
            nextLoad = nextSample = nextPower = 0;
        }
        const int govMode = __atomic_load_n(&gCpuGovernor, __ATOMIC_RELAXED);
        const int powerMode = __atomic_load_n(&gPowerMode, __ATOMIC_ACQUIRE);
        const int capEffOvr = __atomic_load_n(&gCpuCapEff, __ATOMIC_RELAXED);
        const int capPerfOvr = __atomic_load_n(&gCpuCapPerf, __ATOMIC_RELAXED);
        const int capPrimeOvr = __atomic_load_n(&gCpuCapPrime, __ATOMIC_RELAXED);

        // Sample CPU activity continuously (including while panelDark with !gSystemSleeping)
        // so DarkParkPolicy sees SystemWillSleep/SSH bursts promptly (200 ms instead of 900 ms).
        const bool sysSleeping = __atomic_load_n(&gSystemSleeping, __ATOMIC_ACQUIRE) != 0u;
        const uint64_t dtMs = nowMs > lastLoopMs ? nowMs - lastLoopMs : 1ull;
        const bool loadTick = (nowMs >= nextLoad);
        if (loadTick) {
            nextLoad = nowMs + ((darkPark && sysSleeping) ? 900ull : darkPark ? 200ull : 50ull);
            lastLoopMs = nowMs;
            actDelta = {};
            domBusyPermille[0] = domBusyPermille[1] = domBusyPermille[2] = -1;
            uint32_t curCoreEv[8] = {};
            snapshotCoreActivity(curCoreEv);
            actDelta.dtMs = dtMs;
            for (unsigned c = 0; c < 3u; ++c)
                actDelta.eEvents += uint32_t(curCoreEv[c] - prevCoreEv[c]);
            for (unsigned c = 3u; c < 7u; ++c)
                actDelta.pEvents += uint32_t(curCoreEv[c] - prevCoreEv[c]);
            actDelta.xEvents = uint32_t(curCoreEv[7] - prevCoreEv[7]);
            for (unsigned c = 0; c < 8u; ++c)
                prevCoreEv[c] = curCoreEv[c];
            if (&piano_cpuidle_snapshot_ticks != nullptr) {
                uint64_t curIdleNow = 0;
                uint64_t curIdleTicks[8] = {};
                const bool valid = piano_cpuidle_snapshot_ticks(&curIdleNow, curIdleTicks) != 0;
                const uint64_t mach = mach_absolute_time();
                if (valid) {
                    if (havePrevIdle && curIdleNow > prevIdleNow && mach > prevMach && dtMs <= 2500ull) {
                        const uint64_t dtTicks = curIdleNow - prevIdleNow;
                        auto clusterBusyPct = [&](unsigned lo, unsigned hi, uint8_t *outMax = nullptr) -> uint8_t {
                            uint64_t busySum = 0;
                            uint8_t busyMax = 0;
                            const uint64_t count = uint64_t(hi - lo);
                            for (unsigned c = lo; c < hi; ++c) {
                                const uint64_t dIdle = (curIdleTicks[c] >= prevIdleTicks[c]) ? (curIdleTicks[c] - prevIdleTicks[c]) : 0ull;
                                const uint64_t b = adjustedBusy(dtTicks, dIdle, mach - prevMach, selfTicks[c]);
                                busySum += b;
                                if (b > busyMax) busyMax = static_cast<uint8_t>(b > 100ull ? 100ull : b);
                            }
                            if (outMax) *outMax = busyMax;
                            return static_cast<uint8_t>(busySum / count);
                        };
                        uint8_t eMaxBusy = 0, pMaxBusy = 0;
                        actDelta.hasBusyPct = true;
                        actDelta.eBusyPct = clusterBusyPct(0u, 3u, &eMaxBusy);
                        actDelta.pBusyPct = clusterBusyPct(3u, 7u, &pMaxBusy);
                        actDelta.xBusyPct = clusterBusyPct(7u, 8u);
                        actDelta.pMaxBusyPct = pMaxBusy;
                        domBusyPermille[0] = int(eMaxBusy) * 10;
                        domBusyPermille[1] = int(pMaxBusy) * 10;
                        domBusyPermille[2] = int(actDelta.xBusyPct) * 10;
                    }
                    prevMach = mach;
                    prevIdleNow = curIdleNow;
                    for (unsigned c = 0; c < 8u; ++c)
                        prevIdleTicks[c] = curIdleTicks[c];
                }
                havePrevIdle = valid;
            }
            for (auto &ticks : selfTicks) ticks = 0;
        }
        uint32_t maxPeltPermille = 0u;
        if (panelDark && govMode == 1 && __atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE)) {
            const uint64_t peltNowAbs = mach_absolute_time();
            for (unsigned d = 0; d < 3u; ++d) {
                const uint32_t maxK = schedState.maxKhz[d];
                if (!maxK) continue;
                const uint32_t curK = __atomic_load_n(&schedState.curKhz[d], __ATOMIC_RELAXED);
                for (uint64_t m = schedState.domainMask[d]; m; m &= m - 1) {
                    const unsigned cpu = unsigned(__builtin_ctzll(m));
                    const uint32_t reqK = tracker.liveKhz(cpu, peltNowAbs, curK, maxK);
                    const uint32_t pm = uint32_t((uint64_t(reqK) * 1000ull) / maxK);
                    if (pm > maxPeltPermille) maxPeltPermille = pm;
                }
            }
        }
        darkPark = darkParkPolicy.update(panelDark, sysSleeping, nowMs, actDelta, maxPeltPermille);
        const bool enteringDarkPark = darkPark && !wasDarkPark;
        if (enteringDarkPark) {
            gStorageBoost.release();
            gLaunchBoost.clear();
            __atomic_store_n(&tracker.launchBoostUntilAbs, 0ull, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&gParked, uint32_t(darkPark), __ATOMIC_RELEASE);
        if (darkPark != wasDarkPark) {
            nextLoad = 0;
            gBusVoteTracker.reset();
        }
        const uint32_t runEffPct = resolveCpuCapOverride(capEffOvr, basePct);
        const uint32_t runPerfPct = resolveCpuCapOverride(capPerfOvr, perfPct);
        const uint32_t runPrimePct = resolveCpuCapOverride(capPrimeOvr, primePct);
        const uint32_t effBasePct = (govMode == 1) ? (basePct ? basePct : 100u) : basePct;
        // Pass max(effBasePct, runEffPct, runPerfPct, runPrimePct) to thermal.update() so SmoothThermalState's
        // hardDec.cpuPct clamp does not silently pin dom0/dom1/dom2 at basePct when stage==0, band==0.
        uint32_t thermalBasePct = effBasePct;
        if (effBasePct) {
            if (runEffPct > thermalBasePct) thermalBasePct = runEffPct;
            if (runPerfPct > thermalBasePct) thermalBasePct = runPerfPct;
            if (runPrimePct > thermalBasePct) thermalBasePct = runPrimePct;
        }
        if (__atomic_exchange_n(&gForceThermalSample, 0u, __ATOMIC_ACQ_REL) != 0)
            nextSample = 0;
        bool changed = first || darkPark != wasDarkPark || panelDark != wasPanelDark;
        bool trip = false;
        if (thermalEnabled && nowMs >= nextSample) {
            auto &sample = status.sample;
            sample = sampleSm8635Tsens(
                tsens0 != nullptr, [tsens0](uint32_t off) { return tsens0[off / 4u]; },
                tsens1 != nullptr, [tsens1](uint32_t off) { return tsens1[off / 4u]; },
                tsens2 != nullptr, [tsens2](uint32_t off) { return tsens2[off / 4u]; });
            const bool perfThermal =
                (applyPowerMode(profile(status.power, darkPark, low), powerMode) == Profile::Performance);
            const auto decision = thermal.update(sample, thermalBasePct, perfThermal, nowMs);
            thermalDomainCaps = smoothThermal.update(sample, decision, perfThermal, nowMs);
            trip = protection.update(nowMs, sample, decision.stage, smoothThermal.band, perfThermal);
            // A previously critical channel disappearing is not evidence of cooling.
            if (protection.missingHot && effBasePct) thermalDomainCaps = {{1, 1, 1}};
            const unsigned cap = protection.missingHot ? 1u : applyPowerModeGpuCap(decision.gpuCapLevel, powerMode);
            changed |= decision.changed || status.band != smoothThermal.band ||
                       status.critical != protection.sustained || cap != status.cap;
            status.timeMs = nowMs;
            status.stage = decision.stage;
            status.band = smoothThermal.band;
            status.critical = protection.sustained;
            status.fallback = decision.unreadableFallback;
            status.interval = protection.intervalMs(darkPark);
            if ((thermal.hasPendingUp() || smoothThermal.hasPendingUp()) && status.interval > 50u) {
                status.interval = 50u;
            }
            nextSample = nowMs + status.interval;
            const int32_t emergSocEnter = perfThermal ? kPerfEmergSocEnter : kEmergSocEnter;
            const int32_t emergSocExit = perfThermal ? kPerfEmergSocExit : kEmergSocExit;
            if (!protection.missingHot && sample.socMaxDeci < emergSocExit) emergencyVoted = false;
            if (!effBasePct && (protection.missingHot || sample.socMaxDeci >= emergSocEnter)) {
                // Emergency downvote is independent of the shutdown opt-in.
                // Do not raise the clocks afterwards without a configured CPU governor.
                if (!emergencyVoted || trip) {
                    const uint32_t minimum[] = {1, 1, 1};
                    emergencyVoted = true;
                    applyCpuEpssMapped("critical", epssMaps, minimum, true, false, true);
                }
            }
            const uint32_t cpuStage = protection.missingHot ? 3u : decision.cpuStage;
            if (cap != status.cap || cpuStage != status.cpuStage) {
                status.cap = cap;
                status.cpuStage = cpuStage;
                __atomic_store_n(&gGpuCapLevel, cap, __ATOMIC_RELEASE);
                __atomic_store_n(&gThermalCpuStage, cpuStage, __ATOMIC_RELEASE);
                if (!gpu) gpu = copyService("MuyuGpu");
                if (gpu) {
                    __atomic_store_n(&gGpuPerfSvc, gpu, __ATOMIC_RELEASE);
                    gpu->callPlatformFunction("muyu-thermal-ceiling", false, &status.cap, &status.cpuStage, nullptr, nullptr);
                }
            }
            const uint32_t nextThermalState =
                muyu_thermal::thermalStateFromBandStage(decision.stage, smoothThermal.band, protection.missingHot != 0);
            if (thermalStatePub.update(nextThermalState)) {
                const uint32_t prevState = status.thermalState;
                status.thermalState = nextThermalState;
                changed = true;
                service->setProperty("thermal-state", uint64_t(nextThermalState), 32);
                service->messageClients(kIOMessageServicePropertyChange, const_cast<char *>("thermal-state"));
                IOLog("MuyuThermal: thermal-state %u -> %u (stage=%u band=%u missingHot=%u)\n",
                      prevState, nextThermalState, decision.stage, smoothThermal.band,
                      protection.missingHot ? 1u : 0u);
            }
            uint32_t pLevel = muyu_thermal::pressure::kNominal;
            if (gThermalLevelEnabled) {
                const int32_t battDeci = status.power.valid ? status.power.battery : muyu_thermal::pressure::kInvalidDeci;
                const bool critSleep = gCritOverTemp.step(sample.socMaxDeci, battDeci, nowMs);
                pLevel = muyu_thermal::pressure::levelFromThermal(
                    decision.stage, smoothThermal.band, protection.missingHot != 0, critSleep);
                const uint32_t prevPLevel = __atomic_exchange_n(&gThermalPressureLevel, pLevel, __ATOMIC_ACQ_REL);
                if (pLevel != prevPLevel) {
                    service->setProperty("thermal-pressure-level", uint64_t(pLevel), 32);
                }
            }
            const uint32_t cpuSpeedPct = computeActiveCpuSpeedLimitPct(
                thermalDomainCaps, protection.missingHot != 0, decision.stage >= 3u);
            publishIopmThermalDual(service, status.thermalState, pLevel, cpuSpeedPct, nowMs);
        }
        if (nowMs >= nextPower && !protection.missingHot) {
            status.power = readPower(performance, nowMs);
            low = profile(status.power, false, low) == Profile::Low;
            uint32_t desiredCapMa = 0u;
            if (thermalCharge.evaluate(thermalChargeEnabled, status.power.valid, status.power.ac,
                                       status.sample.socMaxDeci, status.power.battery, desiredCapMa)) {
                if (applyThermalChargeCap(service, desiredCapMa)) {
                    thermalCharge.commit(desiredCapMa);
                    IOLog("MuyuThermal: thermal-charge %s cap=%umA (ac=%u soc=%d bat=%d deciC)\n",
                          thermalCharge.throttled ? "throttle" : "restore",
                          desiredCapMa, unsigned(status.power.ac), status.sample.socMaxDeci, status.power.battery);
                }
            }
            nextPower = nowMs + (darkPark ? 10000 : 5000);
        }
        const Profile mode = applyPowerMode(profile(status.power, darkPark, low), powerMode);
        if (thermalEnabled && status.mode == Profile::Performance && mode != Profile::Performance) {
            // Immediately tighten caps when leaving Performance mode and re-sample on next wake.
            const int32_t cutbackTemp = cpuCouple
                ? status.sample.socMaxDeci
                : muyu_thermal::cpuDomainTempDeci(status.sample);
            if (status.sample.validCount > 0u && isValidTempDeci(cutbackTemp)) {
                const uint32_t nextBand = muyu_thermal::SmoothThermalState::stepSmoothBand(
                    smoothThermal.band, cutbackTemp, false);
                if (nextBand > smoothThermal.band) smoothThermal.band = nextBand;
            }
            const auto defaultCaps = muyu_thermal::SmoothThermalState::capsForBand(smoothThermal.band, false);
            for (unsigned d = 0; d < 3u; ++d) {
                if (defaultCaps.pct[d] < thermalDomainCaps.pct[d])
                    thermalDomainCaps.pct[d] = defaultCaps.pct[d];
            }
            smoothThermal.markTightened(nowMs);
            nextSample = 0;
        }
        changed |= mode != status.mode;
        status.mode = mode;

        const uint32_t curTouch = __atomic_load_n(&gTouchEvents, __ATOMIC_ACQUIRE);
        if (panelDark) prevTouch = curTouch;
        if (curTouch != prevTouch) {
            const uint32_t touchDiff = uint32_t(curTouch - prevTouch);
            prevTouch = curTouch;
            if (touchWindowStartMs == 0 || nowMs - touchWindowStartMs > 300ull) {
                touchWindowStartMs = nowMs;
                touchBurstCount = touchDiff;
            } else {
                touchBurstCount += touchDiff;
            }
            if (nowMs + 600ull > touchActiveUntilMs)
                touchActiveUntilMs = nowMs + 600ull;
            if (touchBurstCount >= 3u && nowMs + 1200ull > sustainedDragUntilMs)
                sustainedDragUntilMs = nowMs + 1200ull;
        }
        const uint64_t frameDt = nowMs > prevFramePoll ? nowMs - prevFramePoll : 1;
        prevFramePoll = nowMs;
        const uint64_t wsSub = __atomic_load_n(&gSubmits, __ATOMIC_ACQUIRE);
        const uint32_t frames = __atomic_load_n(&gFrameEvents, __ATOMIC_ACQUIRE);
        const uint64_t lastFrame = __atomic_load_n(&gLastFrameMs, __ATOMIC_ACQUIRE);
        if (!panelDark && lastFrame && nowMs >= lastFrame && lastFrame + frameHoldMs > wsBusyUntilMs)
            wsBusyUntilMs = lastFrame + frameHoldMs;
        if (frames != prevFrames || muyu_thermal::frameDemand(prevWsSub, wsSub, frameDt, 6u))
            wsBusyUntilMs = nowMs + frameHoldMs;
        prevFrames = frames;
        prevWsSub = wsSub;
        if (&native_gop_display_swaps) {
            const uint64_t dispSwaps = native_gop_display_swaps();
            if (muyu_thermal::frameDemand(prevDispSwaps, dispSwaps, frameDt, 4u))
                wsBusyUntilMs = nowMs + frameHoldMs;
            prevDispSwaps = dispSwaps;
        }

        const bool bootWarmup = muyu_thermal::isBootWarmup(panelDark, elapsedMs);
        const bool realTouchActive = !panelDark && (nowMs < touchActiveUntilMs);
        const bool touchActive = !panelDark && (bootWarmup || realTouchActive);
        const bool sustainedDrag = !panelDark && nowMs < sustainedDragUntilMs;
        const bool realCompositorBusy = !panelDark && (nowMs < wsBusyUntilMs);
        const bool compositorBusy = !panelDark && (bootWarmup || realCompositorBusy);
        const bool smp = pendingSmp && !first && (elapsedMs >= 500 || __atomic_load_n(&armcpu_smp_running, __ATOMIC_ACQUIRE));
        const bool at6 = !did6s && elapsedMs >= 6000 && !protection.fast;
        const bool at30 = !did30s && elapsedMs >= 30000 && !protection.fast;
        if (smp) pendingSmp = false;
        if (!allEpssDomainsReady()) {
            if (IOLock *swLock = __atomic_load_n(&gGovSwitchLock, __ATOMIC_ACQUIRE)) {
                IOLockLock(swLock);
                probePendingEpssDomains(service, epssMaps);
                IOLockUnlock(swLock);
            } else {
                probePendingEpssDomains(service, epssMaps);
            }
        }
        const bool storageBoostEnabled = __atomic_load_n(&gStorageBoostEnabled, __ATOMIC_ACQUIRE) != 0;
        const bool storageBoostBlocked =
            !storageBoostEnabled || protection.missingHot != 0 || status.stage >= 3u || panelDark || darkPark || sysSleeping;
        const uint64_t storageBoostUntilMs = gStorageBoost.activeUntilMs(nowMs, storageBoostBlocked);
        const bool boostsAllowed = boostsAllowedForState(
            mode, status.stage, status.band, protection.missingHot != 0,
            panelDark, darkPark, sysSleeping, status.power);
        __atomic_store_n(&schedState.boostsAllowed, boostsAllowed ? 1u : 0u, __ATOMIC_RELEASE);
        if (!boostsAllowed) {
            __atomic_store_n(&tracker.inputBoostUntilAbs, 0ull, __ATOMIC_RELEASE);
            __atomic_store_n(&tracker.launchBoostUntilAbs, 0ull, __ATOMIC_RELEASE);
            gLaunchBoost.clear();
        }
        const bool launchBoostEnabled = __atomic_load_n(&gLaunchBoostEnabled, __ATOMIC_ACQUIRE) != 0;
        const bool launchBoostBlocked = !launchBoostEnabled || !boostsAllowed;
        const uint64_t launchBoostUntilMs = gLaunchBoost.activeUntilMs(nowMs, launchBoostBlocked);
        const bool launchBoostActive = !launchBoostBlocked && launchBoostUntilMs != 0ull;
        muyu_thermal::CpuEpssTargets desired{};
        if (govMode == 1 && __atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE)) {
            const uint32_t effEff = resolveCpuCapOverride(capEffOvr, effBasePct);
            const uint32_t effPerf = (runPerfPct > 0u) ? runPerfPct : effBasePct;
            const uint32_t effPrime = gov1EffPrimePct(capPrimeOvr, runPrimePct, effBasePct);
            muyu_thermal::CpuEpssTargets ceilingTargets{{effEff, effPerf, effPrime}};
            for (unsigned d = 0; d < 3u; ++d) {
                if (thermalDomainCaps.pct[d] != 0u && thermalDomainCaps.pct[d] < ceilingTargets.pct[d])
                    ceilingTargets.pct[d] = thermalDomainCaps.pct[d];
            }
            const uint64_t nowAbs = mach_absolute_time();
            const bool inputBoostLive =
                boostsAllowed && (nowAbs < __atomic_load_n(&tracker.inputBoostUntilAbs, __ATOMIC_ACQUIRE));
            const bool coolForInputBoost =
                boostsAllowed && (realTouchActive || sustainedDrag || inputBoostLive || launchBoostActive);
            ceilingTargets = limitTargets(ceilingTargets, mode, coolForInputBoost);
            desired = ceilingTargets;
            const bool critical = protection.missingHot || status.stage >= 3u;
            if (!critical && !panelDark) {
                uint64_t holdAbs = 0;
                nanoseconds_to_absolutetime(200ULL * NSEC_PER_MSEC, &holdAbs);
                if (bootWarmup)
                    tracker.noteBootWarmup(nowAbs, holdAbs);
                else
                    __atomic_store_n(&tracker.bootWarmupUntilAbs, 0ull, __ATOMIC_RELEASE);
                __atomic_store_n(&tracker.compositorActiveUntilAbs, 0ull, __ATOMIC_RELEASE);
                if (launchBoostBlocked)
                    __atomic_store_n(&tracker.launchBoostUntilAbs, 0ull, __ATOMIC_RELEASE);
            } else {
                __atomic_store_n(&tracker.bootWarmupUntilAbs, 0ull, __ATOMIC_RELEASE);
                __atomic_store_n(&tracker.compositorActiveUntilAbs, 0ull, __ATOMIC_RELEASE);
                __atomic_store_n(&tracker.launchBoostUntilAbs, 0ull, __ATOMIC_RELEASE);
            }
            uint64_t targetDownHoldAbs = 0ull;
            if (mode == Profile::Performance) {
                nanoseconds_to_absolutetime(uint64_t(governor::kPerfDownHoldUs) * 1000ULL, &targetDownHoldAbs);
            }
            // Drop Prime-X4 (dom2) before P-A720 (dom1) when parking or clamping so APC1 SRB=1
            // releases the shared rail vote cleanly before lowering the sibling domain.
            const bool steppingDown = critical || darkPark;
            for (unsigned i = 0; i < 3u; ++i) {
                const unsigned d = steppingDown ? (2u - i) : i;
                const auto &dom = schedState.domains[d];
                if (!__atomic_load_n(&dom.count, __ATOMIC_ACQUIRE) || !schedState.ep[d].ready() || !schedState.fcLock[d])
                    continue;
                __atomic_store_n(&schedState.sched[d].downHoldAbs, targetDownHoldAbs, __ATOMIC_RELEASE);
                if (!targetDownHoldAbs) schedState.sched[d].clearLowHold();
                const unsigned ceilingIdx = muyu_thermal::targetLutIndex(dom.count, ceilingTargets.pct[d]);
                const uint32_t curKhz = __atomic_load_n(&schedState.curKhz[d], __ATOMIC_RELAXED);
                const uint32_t thermalCapKhz = dom.levels[ceilingIdx].khz;
                const uint32_t roleFloor = (!critical && !panelDark && edgeFrameRoleActive())
                    ? frameRoleTracker.activeFloorKhz(d, nowAbs, schedState.maxKhz[d], thermalCapKhz)
                    : 0u;
                const uint32_t storageFloor = gStorageBoost.floorKhz(d, nowMs, thermalCapKhz, storageBoostBlocked);
                const uint32_t launchFloor = gLaunchBoost.floorKhz(d, nowMs, thermalCapKhz, launchBoostBlocked);
                uint32_t effRoleFloor = storageFloor > roleFloor ? storageFloor : roleFloor;
                if (launchFloor > effRoleFloor) effRoleFloor = launchFloor;
                uint32_t reqKhz = (!critical && !darkPark)
                    ? tracker.domainDemandKhz(schedState.domainMask[d], nowAbs, curKhz,
                                              schedState.maxKhz[d], thermalCapKhz, d,
                                              deadlineDvfsActive(), effRoleFloor)
                    : 0u;
                // Ported S8E busyFloorKhz: prevent single long-running busy threads from
                // stalling at low OPP when context-switch PELT lags behind measured cpuidle busy%.
                if (!critical && !darkPark && loadTick && domBusyPermille[d] >= 0) {
                    const unsigned curIdx = __atomic_load_n(&schedState.sched[d].nextLevel, __ATOMIC_RELAXED);
                    uint32_t bKhz = governor::busyFloorKhz(dom, curIdx, domBusyPermille[d]);
                    if (thermalCapKhz && bKhz > thermalCapKhz) bKhz = thermalCapKhz;
                    if (bKhz > reqKhz) reqKhz = bKhz;
                }
                bool shouldDumpFloor = false;
                const volatile uint32_t *regs = nullptr;
                uint32_t hwLiveMhz = 0u, targetMhz = 0u;
                {
                    FcGuard guard(schedState.fcLock[d]);
                    auto &ds = schedState.sched[d];
                    __atomic_store_n(&ds.maxLevel, uint32_t(ceilingIdx), __ATOMIC_RELEASE);
                    const unsigned current = __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED);
                    const unsigned demandIdx = ds.clampLevel(governor::slowestAtLeast(dom, reqKhz));
                    const unsigned checkTarget = critical ? ceilingIdx : (darkPark ? 0u : demandIdx);
                    regs = schedState.ep[d].regs;
                    bool hwSlotAbove = false;
                    for (unsigned s = 0; s < schedState.ep[d].slots && s < 4u; ++s) {
                        const unsigned vote = regs[(kRegPerfState / 4u) + s] & 0xffu;
                        if (vote < dom.count && vote > checkTarget) {
                            hwSlotAbove = true;
                            break;
                        }
                    }
                    const uint32_t hwLiveLval = regs[kRegDomainState / 4u] & 0xffu;
                    const uint32_t targetLval = dom.levels[checkTarget].value;
                    hwLiveMhz = (hwLiveLval * 192u + 5u) / 10u;
                    targetMhz = (targetLval * 192u + 5u) / 10u;
                    const bool hwLiveAbove = (hwLiveLval > targetLval);
                    bool useClamp = false;
                    const unsigned target = governor::resolveLoopTarget(
                        critical, darkPark, current, ceilingIdx, demandIdx,
                        useClamp, enteringDarkPark, hwSlotAbove, hwLiveAbove);
                    const auto req = useClamp ? governor::FastRequest::Clamp : governor::FastRequest::Demand;
                    governor::CommitResult res = governor::CommitResult::Skipped;
                    const int committed = ds.commitEpss(schedState.ep[d], dom, target, mach_absolute_time, req, &res);
                    if (committed >= 0) {
                        __atomic_store_n(&schedState.curKhz[d], dom.levels[committed].khz, __ATOMIC_RELEASE);
                        __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
                    } else if (res == governor::CommitResult::Failed) {
                        __atomic_fetch_add(&schedState.commitFail[d], 1u, __ATOMIC_RELAXED);
                    } else {
                        __atomic_fetch_add(&schedState.commitSkip[d], 1u, __ATOMIC_RELAXED);
                    }
                    shouldDumpFloor = darkPark && hwLiveAbove;
                }
                if (shouldDumpFloor) {
                    dumpEpssFloorRegistersOnce(d, regs, hwLiveMhz, targetMhz, elapsedMs >= 30000);
                }
            }
            appliedTargets = desired;
        } else {
            SmartCpuGovInput govIn{basePct, midPct, runPrimePct, idlePct,
                                   touchActive, sustainedDrag, compositorBusy, actDelta};
            govIn.perfPct = runPerfPct;
            desired = computeSmartDomainCpuPcts(govIn, thermalDomainCaps);
            // Explicit runtime dom0 override may exceed basePct/kDom0InteractiveMaxPct while staying strictly under thermal/profile caps.
            desired.pct[0] = applyLegacyEffCapOverride(desired.pct[0], basePct, capEffOvr, idlePct,
                                                       touchActive || sustainedDrag || compositorBusy,
                                                       protection.missingHot != 0, thermalDomainCaps);
            // Explicit runtime dom2 override may exceed basePct while staying strictly under thermal/profile caps.
            if (capPrimeOvr >= 15 && capPrimeOvr <= 100 && !protection.missingHot &&
                (touchActive || sustainedDrag || compositorBusy) &&
                thermalDomainCaps.pct[0] != muyu_thermal::kEmergCpuPct &&
                thermalDomainCaps.pct[1] != muyu_thermal::kEmergCpuPct &&
                thermalDomainCaps.pct[2] != muyu_thermal::kEmergCpuPct) {
                uint32_t p2 = uint32_t(capPrimeOvr);
                if (thermalDomainCaps.pct[2] != 0u && thermalDomainCaps.pct[2] < p2)
                    p2 = thermalDomainCaps.pct[2];
                desired.pct[2] = p2;
            }
            const bool coolInteractiveBoost =
                !protection.missingHot && status.stage == 0u && status.band == 0u &&
                (touchActive || sustainedDrag || compositorBusy);
            if (!storageBoostBlocked && storageBoostUntilMs != 0ull) {
                for (unsigned d = 0; d < 3u; ++d) {
                    const uint32_t sPct = gStorageBoost.floorPct(d, nowMs, thermalDomainCaps.pct[d], false);
                    if (sPct > desired.pct[d]) desired.pct[d] = sPct;
                }
            }
            if (launchBoostActive) {
                for (unsigned d = 0; d < 3u; ++d) {
                    const uint32_t lPct = gLaunchBoost.floorPct(d, nowMs, thermalDomainCaps.pct[d], false);
                    if (lPct > desired.pct[d]) desired.pct[d] = lPct;
                }
            }
            desired = limitTargets(desired, mode, coolInteractiveBoost);
            const bool forceReapply = __atomic_exchange_n(&gForceLegacyReapply, 0u, __ATOMIC_ACQ_REL) != 0;
            const bool govStillLegacy = __atomic_load_n(&gCpuGovernor, __ATOMIC_ACQUIRE) == 0;
            if ((govStillLegacy || trip) &&
                (first || smp || at6 || at30 || desired != appliedTargets || trip || forceReapply)) {
                const bool verbose = !protection.fast && (first || smp || at6 || at30);
                applyCpuEpssMapped(first ? "boot" : at6 ? "post-smp" : at30 ? "30s" : smp ? "boot-smp" : "dcvs",
                                   epssMaps, desired.pct, true, verbose, !verbose, elapsedMs >= 30000);
                appliedTargets = desired;
            }
        }
        if (at6 || at30) {
            logSmpSnapshot(at6 ? "6s" : "30s");
            if (at6 && (busDcvsEnabled || bootArg("muyu-rpmh-unproxy", 2)))
                probeSm8635RpmhBootVotesOnce(epssMaps);
            did6s |= at6;
            did30s |= at30;
        }
        if (!gpu && nowMs >= nextGpuLookupMs) {
            nextGpuLookupMs = nowMs + 1000ull;
            gpu = copyService("MuyuGpu");
            if (gpu) {
                __atomic_store_n(&gGpuPerfSvc, gpu, __ATOMIC_RELEASE);
                gpu->callPlatformFunction("muyu-thermal-ceiling", false, &status.cap, &status.cpuStage, nullptr, nullptr);
            }
        }
        const bool perfMode = (mode == Profile::Performance);
        const bool burstEligible = burst.allowed(burstMode, realCompositorBusy, realTouchActive, sustainedDrag) &&
                                   did6s && !bootWarmup && boostsAllowed &&
                                   mode == Profile::AC && status.power.valid && status.power.ac &&
                                   !protection.fast && !trip &&
                                   __atomic_load_n(&gBusArbiterEnabled, __ATOMIC_RELAXED) != 0;
        burst.observe(nowMs, burstEligible, loadTick, actDelta);
        // Avoid a blocking RSC transaction during the critical countdown.
        struct muyu_bus_decision busDec = MUYU_BUS_DECISION_INIT;
        bool haveBusDec = false;
        if (busDcvsEnabled && did6s && !protection.missingHot) {
            bool high = false, mid = false;
            if (!darkPark) {
                evalBusDemand(bootWarmup, touchActive, sustainedDrag, compositorBusy,
                              actDelta, high, mid, perfMode);
            }
            const bool useArbiter = __atomic_load_n(&gBusArbiterEnabled, __ATOMIC_RELAXED) != 0;
            if (useArbiter) {
                const uint64_t cpuBwKbps = burst.peak ? 60000000ull : muyu_thermal_policy::computeCpuBusVoteKbps(
                    darkPark, high, mid, actDelta, perfMode);
                const struct muyu_bus_vote cpuVote = {cpuBwKbps, cpuBwKbps, cpuBwKbps != 0ull, cpuBwKbps != 0ull};
                muyu_bus_vote(&gBusArbiter, MUYU_BUS_CLIENT_CPU, &cpuVote, &busDec);
                gBusVoteTracker.observe(busDec);
                haveBusDec = true;
                const uint64_t busUpHoldMs = perfMode ? muyu_thermal_policy::kPerfBusHystUpMs
                                                      : muyu_thermal_policy::kBusHystUpMs;
                const uint64_t busDownHoldMs = perfMode ? muyu_thermal_policy::kPerfBusHystDownMs
                                                        : muyu_thermal_policy::kBusHystDownMs;
                const bool hystChanged = muyu_thermal_policy::updateBusHysteresis(
                    &gBusHyst, &busDec, nowMs, busDownHoldMs, busUpHoldMs);
                const uint32_t nextDdrIdx = darkPark ? 0u
                    : (gBusHyst.cur_ddr_idx < MUYU_BUS_DDR_LEVEL_COUNT ? gBusHyst.cur_ddr_idx : (MUYU_BUS_DDR_LEVEL_COUNT - 1u));
                const uint32_t nextLlccIdx = darkPark ? 0u
                    : (gBusHyst.cur_llcc_idx < MUYU_BUS_LLCC_LEVEL_COUNT ? gBusHyst.cur_llcc_idx : (MUYU_BUS_LLCC_LEVEL_COUNT - 1u));
                const auto next = muyu_thermal_policy::BusTarget::indexed(nextDdrIdx, nextLlccIdx);
                submitBusTarget(service, busVotes, next, busTransitions, firstSuccess, !busTransitions);
                if (hystChanged || nowMs >= nextPublish) {
                    publishBusArbiterTelemetry(service, &busDec);
                }
            } else {
                if (darkPark) {
                    busDcvs.tier = BusTier::Idle;
                } else {
                    busDcvs.update(nowMs, high, mid);
                }
                submitBusTarget(service, busVotes, muyu_thermal_policy::BusTarget::legacy(busDcvs.tier),
                                busTransitions, firstSuccess, !busTransitions);
            }
        }
        // Scale L3 EPSS independently (0x17d90090) based on profile, P/X4/E activity, DDR/GPU boost, darkPark, and thermal guard.
        {
            const bool l3InputBoost =
                (govMode == 1) && (mach_absolute_time() < __atomic_load_n(&tracker.inputBoostUntilAbs, __ATOMIC_ACQUIRE));
            const bool l3BoostActive =
                realTouchActive || sustainedDrag || l3InputBoost || launchBoostActive ||
                (!storageBoostBlocked && storageBoostUntilMs != 0ull);
            uint32_t l3Flags = 0u;
            if (darkPark) l3Flags |= kL3FlagDarkPark;
            if (sysSleeping) l3Flags |= kL3FlagSysSleeping;
            if (protection.missingHot != 0) l3Flags |= kL3FlagMissingHot;
            if (l3BoostActive) l3Flags |= kL3FlagBoostActive;
            if (realCompositorBusy) l3Flags |= kL3FlagCompositorBusy;
            if (busDcvsEnabled && busVotes.confirmed) l3Flags |= kL3FlagBusDcvsActive;
            if (first || darkPark != wasDarkPark) l3Flags |= kL3FlagLogTransition;
            stepL3Epss(status, desired, actDelta, haveBusDec ? &busDec : nullptr,
                       busVotes.applied, l3Flags, govMode);
        }
        // Push lightweight dynamic sched_edge CLPC-like profile (Low / Balanced / Performance)
        // from normal governor thread context (never under splsched; rollback armcpu-edge-dynamic=0).
        syncSchedEdgeProfile(mode, darkPark, status.stage);
        // Scale MM0 BCM with MUYU_BUS_CLIENT_DISPLAY / active mode floor, and release to 0x40000000 on panel dark.
        if (!protection.missingHot && __atomic_load_n(&gMm0VoteEnabled, __ATOMIC_ACQUIRE)) {
            if (!haveBusDec) {
                (void)muyu_bus_evaluate(&gBusArbiter, &busDec);
                haveBusDec = true;
            }
            uint64_t modeAvg = 0ull, modePeak = 0ull;
            bool mm0Cached = false, mm0Voted = false;
            if (IOLock *lk = __atomic_load_n(&gMm0Lock, __ATOMIC_ACQUIRE)) {
                IOLockLock(lk);
                modeAvg = gMm0ModeFloorAvgBps;
                modePeak = gMm0ModeFloorPeakBps;
                mm0Cached = gDynamicMm0.valid;
                mm0Voted = gMm0HasVoted;
                IOLockUnlock(lk);
            }
            if (panelDark) {
                if (mm0Cached && mm0Voted)
                    (void)applyMm0Vote(service, 0ull, 0ull, "panel-dark");
            } else if (did6s || mm0Cached) {
                uint64_t mm0AvgBps = 0ull, mm0PeakBps = 0ull;
                muyu_thermal::computeDisplayMm0TargetBps(false, busDec.disp_avg_kbps, busDec.disp_peak_kbps,
                                                         modeAvg, modePeak, mm0AvgBps, mm0PeakBps);
                if (mm0AvgBps > 0ull || mm0PeakBps > 0ull || mm0Voted)
                    (void)applyMm0Vote(service, mm0AvgBps, mm0PeakBps, "display-bus");
            }
        }
        if (changed || nowMs >= nextPublish) {
            nextPublish = nowMs + (darkPark ? 2000 : 1000);
            status.activity = actDelta;
            const unsigned busy[] = {actDelta.eBusyPct, actDelta.pBusyPct, actDelta.xBusyPct};
            for (unsigned d = 0; d < 3; ++d)
                observeDomain(status.dom[d], epssMaps[d], d, nowMs, actDelta.hasBusyPct && busy[d] >= 50);
            publish(service, status);
            static bool pubAuxInit = false;
            static bool pubPanelDark = false, pubDarkPark = false, pubFrameFloor = false;
            static uint32_t pubTargetPct[3] = {}, pubFrames = 0;
            static uint64_t pubWsSub = 0;
            if (!pubAuxInit || pubPanelDark != panelDark) {
                pubPanelDark = panelDark;
                service->setProperty("PanelDark", panelDark);
            }
            if (!pubAuxInit || pubDarkPark != darkPark) {
                pubDarkPark = darkPark;
                service->setProperty("DarkPark", darkPark);
            }
            if (!pubAuxInit || pubTargetPct[0] != desired.pct[0]) {
                pubTargetPct[0] = desired.pct[0];
                service->setProperty("Cpu0TargetPct", desired.pct[0], 32);
            }
            if (!pubAuxInit || pubTargetPct[1] != desired.pct[1]) {
                pubTargetPct[1] = desired.pct[1];
                service->setProperty("Cpu1TargetPct", desired.pct[1], 32);
            }
            if (!pubAuxInit || pubTargetPct[2] != desired.pct[2]) {
                pubTargetPct[2] = desired.pct[2];
                service->setProperty("Cpu2TargetPct", desired.pct[2], 32);
            }
            if (!pubAuxInit || pubFrames != frames) {
                pubFrames = frames;
                service->setProperty("FrameEvents", frames, 32);
            }
            if (!pubAuxInit || pubWsSub != wsSub) {
                pubWsSub = wsSub;
                service->setProperty("CompositorSubmits", wsSub, 64);
            }
            if (!pubAuxInit || pubFrameFloor != compositorBusy) {
                pubFrameFloor = compositorBusy;
                service->setProperty("FrameFloor", compositorBusy);
            }
            pubAuxInit = true;
        }
        IOLockLock(gStatusLock);
        gStatus = status;
        IOLockUnlock(gStatusLock);
        if (changed || nowMs - lastPeriodicLogMs >= 60000) {
            lastPeriodicLogMs = nowMs;
            char temp[16];
            formatDeciC(status.sample.socMaxDeci, temp, sizeof(temp));
            IOLog("MuyuThermal: %s stage=%u band=%u soc=%s valid=%u interval=%ums dom=%u/%u/%u l3=%uMHz[%u/%u] gpuCap=%u load=%lldmW fallback=%u\n",
                  profileName(mode), status.stage, status.band, temp, unsigned(status.sample.validCount), status.interval,
                  desired.pct[0], desired.pct[1], desired.pct[2],
                  status.l3LiveMhz, status.l3LutIdx, status.l3LutCount,
                  status.cap, (long long)status.power.loadMw, unsigned(status.fallback));
        }
        if (trip && !halted) {
            IOLog("MuyuThermal: critical >=107C for 1s, shutdown=%u\n", unsigned(status.shutdown));
            if (status.shutdown) {
                halted = true;
                char reason[] = "MuyuThermal sustained critical TSENS";
                const int rc = reboot_kernel(RB_HALT, reason);
                IOLog("MuyuThermal: RB_HALT returned %d, retaining emergency limits\n", rc);
            }
        }
        first = false;
        const bool interactive = touchActive || sustainedDrag || launchBoostActive ||
                                 (govMode == 0 && compositorBusy);
        const uint64_t poll = muyu_thermal_policy::governorPollIntervalMs(
            darkPark, sysSleeping, panelDark, interactive, perfMode);
        uint64_t deadline = nowMs + burst.pollMs(poll, burstEligible);
        if (busDcvsEnabled && did6s && __atomic_load_n(&gBusArbiterEnabled, __ATOMIC_RELAXED) != 0) {
            const uint64_t busUpHoldMs = perfMode ? muyu_thermal_policy::kPerfBusHystUpMs
                                                  : muyu_thermal_policy::kBusHystUpMs;
            const uint64_t busDownHoldMs = perfMode ? muyu_thermal_policy::kPerfBusHystDownMs
                                                    : muyu_thermal_policy::kBusHystDownMs;
            if (gBusHyst.up_pending) {
                const uint64_t upAt = gBusHyst.up_since_ms + busUpHoldMs;
                const uint64_t wakeAt = (upAt > nowMs) ? upAt : (nowMs + 1ull);
                if (deadline > wakeAt) deadline = wakeAt;
            } else if (gBusHyst.down_pending) {
                const uint64_t downAt = gBusHyst.down_since_ms + busDownHoldMs;
                const uint64_t wakeAt = (downAt > nowMs) ? downAt : (nowMs + 1ull);
                if (deadline > wakeAt) deadline = wakeAt;
            }
        }
        if (busVotes.retryAt && !protection.missingHot && busVotes.retryAt < deadline)
            deadline = busVotes.retryAt;
        // nextSample uses Protection::intervalMs(): 15 ms urgent/stage, 30 ms warm-GPU watch, 100 ms Band >= 1, 500 ms active, 1000 ms darkPark.
        if (thermalEnabled && deadline > nextSample) deadline = nextSample;
        if (storageBoostUntilMs > nowMs && deadline > storageBoostUntilMs) deadline = storageBoostUntilMs;
        // Only attribute runtime to a core when both endpoints agree. Never bind or wake remote CPUs.
        const uint64_t end = thread_get_runtime_self();
        if (runningCpu < 8 && runningCpu == unsigned(cpu_number()) && end >= began)
            selfTicks[runningCpu] += end - began;
        if (__atomic_load_n(&gTimerRegistryEnable, __ATOMIC_RELAXED) != 0 && gTimerGovLoopSlot >= 0)
            muyu_timer_record_fire(&gTimerRegistry, gTimerGovLoopSlot);
        IOLockLock(wakeLock);
        if (__atomic_load_n(&gGeneration, __ATOMIC_ACQUIRE) == generation) {
            uint64_t absolute = 0;
            nanoseconds_to_absolutetime(deadline * 1000000ull, &absolute);
            IOLockSleepDeadline(wakeLock, &gCpuWakeEvt, absolute, THREAD_UNINT);
        }
        IOLockUnlock(wakeLock);
    }
}

} // namespace

bool MuyuThermal::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    // IOResources singleton, resident for the lifetime of this boot.
    IOLock *wake = IOLockAlloc();
    gStatusLock = IOLockAlloc();
    IOLock *swLock = IOLockAlloc();
    gPressureLock = IOLockAlloc();
    IOLock *mm0Lock = IOLockAlloc();
    const bool busTrackerReady = gBusVoteTracker.init();
    if (!wake || !gStatusLock || !swLock || !gPressureLock || !mm0Lock || !busTrackerReady) {
        if (wake) IOLockFree(wake);
        if (gStatusLock) { IOLockFree(gStatusLock); gStatusLock = nullptr; }
        if (swLock) IOLockFree(swLock);
        if (gPressureLock) { IOLockFree(gPressureLock); gPressureLock = nullptr; }
        if (mm0Lock) IOLockFree(mm0Lock);
        if (busTrackerReady) gBusVoteTracker.deinit();
        return false;
    }
    __atomic_store_n(&gMm0Lock, mm0Lock, __ATOMIC_RELEASE);
    const uint32_t mm0VoteBoot = MuyuConfig::get("muyu-mm0-vote", uint32_t(1)) != 0u ? 1u : 0u;
    __atomic_store_n(&gMm0VoteEnabled, mm0VoteBoot, __ATOMIC_RELEASE);
    setProperty("muyu-mm0-vote", uint64_t(mm0VoteBoot), 32);
    const int l3EpssBoot = MuyuConfig::get("muyu-l3-epss", uint32_t(1)) != 0u ? 1 : 0;
    __atomic_store_n(&gL3EpssEnabled, l3EpssBoot, __ATOMIC_RELEASE);
    setProperty("muyu-l3-epss", uint64_t(l3EpssBoot), 32);
    gThermalService = this;
    gSymThermalWarning = OSSymbol::withCStringNoCopy(kIOPMThermalLevelWarningKey);
    gSymCpuPowerLimits = OSSymbol::withCStringNoCopy(kIOPMCPUPowerLimitsKey);
    gSymPerfInput = OSSymbol::withCStringNoCopy("piano-perf-input");
    muyu_bus_init(&gBusArbiter);
    muyu_bus_hyst_init(&gBusHyst);
    gThermalLevelEnabled = bootArg("muyu-thermal-level", 0u) == 1u ? 1u : 0u;
    gThermalIopmEnabled = MuyuConfig::get("muyu-thermal-iopm", uint32_t(1)) != 0u ? 1u : 0u;
    gCritOverTemp.reset();
    gIopmWarningGate.reset();
    gIopmPassiveWarnGate.reset();
    gIopmCpuLimitsGate.reset();
    gBgOffPrimePolicy.reset();
    __atomic_store_n(&gThermalPressureLevel, muyu_thermal::pressure::kNominal, __ATOMIC_RELEASE);
    __atomic_store_n(&gCpuWakeLock, wake, __ATOMIC_RELEASE);
    __atomic_store_n(&gGovSwitchLock, swLock, __ATOMIC_RELEASE);
    __atomic_store_n(&gCpuDeadlineDvfs, MuyuConfig::get("muyu-cpu-deadline-dvfs", uint32_t(0)) != 0u ? 1 : 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gEdgeFrameRole, MuyuConfig::get("muyu-edge-frame-role", uint32_t(0)) != 0u ? 1 : 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gEdgeThreePset, MuyuConfig::get("muyu-edge-three-pset", uint32_t(0)) != 0u ? 1 : 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gBgOffPrime, MuyuConfig::get("muyu-bg-off-prime", uint32_t(1)) != 0u ? 1 : 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gCpuGovernorBootPending, MuyuConfig::get("muyu-cpu-governor", uint32_t(1)) != 0u ? 1 : 0, __ATOMIC_RELEASE);
    muyu_cpuidle_gov_init(&gCpuidleGov);
    int cpuidleGovBoot = 0;
    if (&piano_cpuidle_gov_get_mode != nullptr) {
        cpuidleGovBoot = piano_cpuidle_gov_get_mode() != 0 ? 1 : 0;
    } else {
        uint32_t rawGov = 0u;
        if (!PE_parse_boot_argn("muyu-cpuidle-gov", &rawGov, sizeof(rawGov)))
            rawGov = MuyuConfig::get("piano-cpuidle-gov", uint32_t(0));
        cpuidleGovBoot = rawGov != 0u ? 1 : 0;
    }
    __atomic_store_n(&gCpuidleGovEnable, cpuidleGovBoot, __ATOMIC_RELEASE);
    muyu_cpuidle_gov_set_mode(&gCpuidleGov, uint32_t(cpuidleGovBoot));
    gSchedEdgeCtrl.reset();
    const int edgeDynBoot = (&sched_edge_mcore_get_dynamic != nullptr)
        ? (sched_edge_mcore_get_dynamic() != 0u ? 1 : 0)
        : (MuyuConfig::get("armcpu-edge-dynamic", uint32_t(1)) != 0u ? 1 : 0);
    __atomic_store_n(&gEdgeDynamicEnable, edgeDynBoot, __ATOMIC_RELEASE);
    const int timerRegBoot = MuyuConfig::get("muyu-timer-registry", uint32_t(1)) != 0u ? 1 : 0;
    __atomic_store_n(&gTimerRegistryEnable, timerRegBoot, __ATOMIC_RELEASE);
    gTimerGovLoopSlot = muyu_timer_register(&gTimerRegistry, "thermal.gov_loop", "MuyuThermal",
                                            250000u, 25000u, false, timerRegBoot != 0);
    if (__atomic_load_n(&gCpuGovernorBootPending, __ATOMIC_RELAXED) ||
        __atomic_load_n(&gCpuDeadlineDvfs, __ATOMIC_RELAXED) ||
        __atomic_load_n(&gEdgeFrameRole, __ATOMIC_RELAXED) ||
        __atomic_load_n(&gEdgeThreePset, __ATOMIC_RELAXED) ||
        __atomic_load_n(&gBgOffPrime, __ATOMIC_RELAXED)) {
        IOLog("MuyuThermal: boot toggles gov=%d deadline_dvfs=%d edge_frame_role=%d edge_three_pset=%d bg_off_prime=%d iopm=%u\n",
              __atomic_load_n(&gCpuGovernorBootPending, __ATOMIC_RELAXED),
              __atomic_load_n(&gCpuDeadlineDvfs, __ATOMIC_RELAXED),
              __atomic_load_n(&gEdgeFrameRole, __ATOMIC_RELAXED),
              __atomic_load_n(&gEdgeThreePset, __ATOMIC_RELAXED),
              __atomic_load_n(&gBgOffPrime, __ATOMIC_RELAXED),
              gThermalIopmEnabled);
    }
    setProperty("BgOffPrime", __atomic_load_n(&gBgOffPrime, __ATOMIC_RELAXED) != 0);
    applyBgOffPrimePolicy(this);
    setProperty("thermal-state", uint64_t(0), 32);
    thread_t thread = nullptr;
    retain();
    if (kernel_thread_start(governorThread, this, &thread) != KERN_SUCCESS) {
        __atomic_store_n(&gCpuWakeLock, static_cast<IOLock *>(nullptr), __ATOMIC_RELEASE);
        __atomic_store_n(&gGovSwitchLock, static_cast<IOLock *>(nullptr), __ATOMIC_RELEASE);
        IOLockFree(wake);
        IOLockFree(gStatusLock);
        IOLockFree(swLock);
        IOLockFree(gPressureLock);
        gPressureLock = nullptr;
        __atomic_store_n(&gMm0Lock, static_cast<IOLock *>(nullptr), __ATOMIC_RELEASE);
        IOLockFree(mm0Lock);
        gBusVoteTracker.deinit();
        OSSafeReleaseNULL(gSymThermalWarning);
        OSSafeReleaseNULL(gSymCpuPowerLimits);
        OSSafeReleaseNULL(gSymPerfInput);
        gThermalService = nullptr;
        release();
        IOLog("MuyuThermal: governor thread start failed\n");
        return false;
    }
    thread_deallocate(thread);
    gOid.oid_parent = &sysctl__machdep_children;
    gOid.oid_number = OID_AUTO;
    gOid.oid_kind = CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gOid.oid_name = "muyu_thermal";
    gOid.oid_handler = statusRead;
    gOid.oid_fmt = "A";
    gOid.oid_descr = "SM8635 thermal and CPU frequency snapshot";
    gOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gOid);

    gGovOid.oid_parent = &sysctl__machdep_children;
    gGovOid.oid_number = OID_AUTO;
    gGovOid.oid_kind = CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gGovOid.oid_name = "muyu_cpu_governor";
    gGovOid.oid_arg1 = &gCpuGovernor;
    gGovOid.oid_arg2 = 0;
    gGovOid.oid_handler = cpuGovernorCtl;
    gGovOid.oid_fmt = "I";
    gGovOid.oid_descr = "SM8635 CPU frequency governor (0=legacy polling, 1=scheduler-driven PELT)";
    gGovOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gGovOid);

    auto inputBoostKhzCtl = [](struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) -> int {
        if (req->newptr && !kauth_cred_issuser(kauth_cred_get()))
            return EPERM;
        uint32_t cur[3] = {};
        for (unsigned d = 0; d < 3u; ++d)
            cur[d] = __atomic_load_n(&gInputBoostKhz[d], __ATOMIC_ACQUIRE);
        char buf[128] = {};
        if (!governor::formatInputBoostKhz(cur, buf, sizeof(buf)))
            return EOVERFLOW;
        const int error = sysctl_handle_string(oidp, buf, sizeof(buf), req);
        if (error || !req->newptr)
            return error;
        uint32_t parsed[3] = {};
        if (!governor::parseInputBoostKhz(buf, parsed))
            return EINVAL;
        for (unsigned d = 0; d < 3u; ++d) {
            const uint32_t liveMax = __atomic_load_n(&schedState.maxKhz[d], __ATOMIC_ACQUIRE);
            if (parsed[d] != 0u && liveMax != 0u && parsed[d] > liveMax)
                return EINVAL;
        }
        for (unsigned d = 0; d < 3u; ++d)
            __atomic_store_n(&gInputBoostKhz[d], parsed[d], __ATOMIC_RELEASE);
        tracker.setInputBoostKhz(parsed);
        IOLog("MuyuThermal: machdep.muyu_input_boost_khz=%u,%u,%u\n",
              parsed[0], parsed[1], parsed[2]);
        return 0;
    };
    gInputBoostKhzOid.oid_parent = &sysctl__machdep_children;
    gInputBoostKhzOid.oid_number = OID_AUTO;
    gInputBoostKhzOid.oid_kind = CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gInputBoostKhzOid.oid_name = "muyu_input_boost_khz";
    gInputBoostKhzOid.oid_arg1 = nullptr;
    gInputBoostKhzOid.oid_arg2 = 0;
    gInputBoostKhzOid.oid_handler = inputBoostKhzCtl;
    gInputBoostKhzOid.oid_fmt = "A";
    gInputBoostKhzOid.oid_descr = "SM8635 input-boost target kHz as e,p,x (0 disables domain; clamped by thermal/profile caps)";
    gInputBoostKhzOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gInputBoostKhzOid);

    auto dlCtl = [](struct sysctl_oid *oidp, void *arg1, int, struct sysctl_req *req) -> int {
        auto *slot = static_cast<int *>(arg1);
        int value = __atomic_load_n(slot, __ATOMIC_RELAXED);
        const int error = sysctl_handle_int(oidp, &value, 0, req);
        if (error || !req->newptr)
            return error;
        if (value < 0 || value > 1)
            return EINVAL;
        __atomic_store_n(slot, value, __ATOMIC_RELEASE);
        if (!value)
            tracker.resetDeadlineActive();
        return 0;
    };
    gDeadlineDvfsOid.oid_parent = &sysctl__machdep_children;
    gDeadlineDvfsOid.oid_number = OID_AUTO;
    gDeadlineDvfsOid.oid_kind = CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gDeadlineDvfsOid.oid_name = "muyu_cpu_deadline_dvfs";
    gDeadlineDvfsOid.oid_arg1 = &gCpuDeadlineDvfs;
    gDeadlineDvfsOid.oid_arg2 = 0;
    gDeadlineDvfsOid.oid_handler = dlCtl;
    gDeadlineDvfsOid.oid_fmt = "I";
    gDeadlineDvfsOid.oid_descr = "SM8635 gov1 frame-deadline DVFS floor from work_interval_notify (0=off/telemetry-only, 1=on)";
    gDeadlineDvfsOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gDeadlineDvfsOid);

    auto roleCtl = [](struct sysctl_oid *oidp, void *arg1, int, struct sysctl_req *req) -> int {
        auto *slot = static_cast<int *>(arg1);
        int value = __atomic_load_n(slot, __ATOMIC_RELAXED);
        const int error = sysctl_handle_int(oidp, &value, 0, req);
        if (error || !req->newptr)
            return error;
        if (value < 0 || value > 1)
            return EINVAL;
        __atomic_store_n(slot, value, __ATOMIC_RELEASE);
        if (!value)
            frameRoleTracker.resetLeases();
        return 0;
    };
    gEdgeFrameRoleOid.oid_parent = &sysctl__machdep_children;
    gEdgeFrameRoleOid.oid_number = OID_AUTO;
    gEdgeFrameRoleOid.oid_kind = CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gEdgeFrameRoleOid.oid_name = "muyu_edge_frame_role";
    gEdgeFrameRoleOid.oid_arg1 = &gEdgeFrameRole;
    gEdgeFrameRoleOid.oid_arg2 = 0;
    gEdgeFrameRoleOid.oid_handler = roleCtl;
    gEdgeFrameRoleOid.oid_fmt = "I";
    gEdgeFrameRoleOid.oid_descr = "V1 edge-frame-role clean-room uclamp/colocation lease floor (0=off, 1=on)";
    gEdgeFrameRoleOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gEdgeFrameRoleOid);

    auto boolCtl = [](struct sysctl_oid *oidp, void *arg1, int, struct sysctl_req *req) -> int {
        auto *slot = static_cast<int *>(arg1);
        int value = __atomic_load_n(slot, __ATOMIC_RELAXED);
        const int error = sysctl_handle_int(oidp, &value, 0, req);
        if (error || !req->newptr)
            return error;
        if (value < 0 || value > 1)
            return EINVAL;
        __atomic_store_n(slot, value, __ATOMIC_RELEASE);
        return 0;
    };
    gEdgeThreePsetOid.oid_parent = &sysctl__machdep_children;
    gEdgeThreePsetOid.oid_number = OID_AUTO;
    gEdgeThreePsetOid.oid_kind = CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gEdgeThreePsetOid.oid_name = "muyu_edge_three_pset";
    gEdgeThreePsetOid.oid_arg1 = &gEdgeThreePset;
    gEdgeThreePsetOid.oid_arg2 = 0;
    gEdgeThreePsetOid.oid_handler = boolCtl;
    gEdgeThreePsetOid.oid_fmt = "I";
    gEdgeThreePsetOid.oid_descr = "DIAGNOSTIC-ONLY: records selectCluster() telemetry in csw (void return cannot migrate threads; loadPermille unset) (0=off, 1=on)";
    gEdgeThreePsetOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gEdgeThreePsetOid);

    gBgQosEcorePinOid.oid_parent = &sysctl__machdep_children;
    gBgQosEcorePinOid.oid_number = OID_AUTO;
    gBgQosEcorePinOid.oid_kind = CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gBgQosEcorePinOid.oid_name = "muyu_bg_qos_ecore_pin";
    gBgQosEcorePinOid.oid_arg1 = &gBgQosEcorePin;
    gBgQosEcorePinOid.oid_arg2 = 0;
    gBgQosEcorePinOid.oid_handler = boolCtl;
    gBgQosEcorePinOid.oid_fmt = "I";
    gBgQosEcorePinOid.oid_descr = "DIAGNOSTIC-ONLY: records BG/Util E-core pin telemetry in csw (void return cannot migrate threads) (0=off, 1=on)";
    gBgQosEcorePinOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gBgQosEcorePinOid);

    auto bgOffPrimeCtl = [](struct sysctl_oid *oidp, void *arg1, int, struct sysctl_req *req) -> int {
        auto *slot = static_cast<int *>(arg1);
        int value = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        const int error = sysctl_handle_int(oidp, &value, 0, req);
        if (error || !req->newptr)
            return error;
        if (value < 0 || value > 1)
            return EINVAL;
        __atomic_store_n(slot, value, __ATOMIC_RELEASE);
        applyBgOffPrimePolicy(gThermalService);
        signalChange();
        return 0;
    };
    gBgOffPrimeOid.oid_parent = &sysctl__machdep_children;
    gBgOffPrimeOid.oid_number = OID_AUTO;
    gBgOffPrimeOid.oid_kind = CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gBgOffPrimeOid.oid_name = "muyu_bg_off_prime";
    gBgOffPrimeOid.oid_arg1 = &gBgOffPrime;
    gBgOffPrimeOid.oid_arg2 = 0;
    gBgOffPrimeOid.oid_handler = bgOffPrimeCtl;
    gBgOffPrimeOid.oid_fmt = "I";
    gBgOffPrimeOid.oid_descr = "Confine UTILITY/BACKGROUND QoS off Prime-X4 via sched_perfcontrol_inherit_recommendation_from_tg (0=off, 1=on)";
    gBgOffPrimeOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gBgOffPrimeOid);

    auto storageBoostCtl = [](struct sysctl_oid *oidp, void *arg1, int, struct sysctl_req *req) -> int {
        auto *slot = static_cast<int *>(arg1);
        int value = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        const int error = sysctl_handle_int(oidp, &value, 0, req);
        if (error || !req->newptr)
            return error;
        if (value < 0 || value > 1)
            return EINVAL;
        __atomic_store_n(slot, value, __ATOMIC_RELEASE);
        if (!value) gStorageBoost.release();
        signalChange();
        return 0;
    };
    gStorageBoostOid.oid_parent = &sysctl__machdep_children;
    gStorageBoostOid.oid_number = OID_AUTO;
    gStorageBoostOid.oid_kind = CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gStorageBoostOid.oid_name = "muyu_storage_boost";
    gStorageBoostOid.oid_arg1 = &gStorageBoostEnabled;
    gStorageBoostOid.oid_arg2 = 0;
    gStorageBoostOid.oid_handler = storageBoostCtl;
    gStorageBoostOid.oid_fmt = "I";
    gStorageBoostOid.oid_descr = "SM8635 modest CPU iowait frequency floor for muyu-storage-boost (0=off, 1=on)";
    gStorageBoostOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gStorageBoostOid);

    auto l3EpssCtl = [](struct sysctl_oid *oidp, void *arg1, int, struct sysctl_req *req) -> int {
        auto *slot = static_cast<int *>(arg1);
        int value = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        const int error = sysctl_handle_int(oidp, &value, 0, req);
        if (error || !req->newptr)
            return error;
        if (value < 0 || value > 1)
            return EINVAL;
        if (value == 1 && !__atomic_load_n(&gL3EpssReady, __ATOMIC_ACQUIRE))
            return EOPNOTSUPP;
        const int prev = __atomic_exchange_n(slot, value, __ATOMIC_ACQ_REL);
        if (value != prev) {
            if (value == 1)
                __atomic_store_n(&gL3ForceReapply, 1u, __ATOMIC_RELEASE);
            signalChange();
            IOLog("MuyuL3Epss: machdep.muyu_l3_epss=%d\n", value);
        }
        return 0;
    };
    gL3EpssOid.oid_parent = &sysctl__machdep_children;
    gL3EpssOid.oid_number = OID_AUTO;
    gL3EpssOid.oid_kind = CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gL3EpssOid.oid_name = "muyu_l3_epss";
    gL3EpssOid.oid_arg1 = &gL3EpssEnabled;
    gL3EpssOid.oid_arg2 = 0;
    gL3EpssOid.oid_handler = l3EpssCtl;
    gL3EpssOid.oid_fmt = "I";
    gL3EpssOid.oid_descr = "SM8635 independent L3 EPSS frequency scaling (0=off, 1=on)";
    gL3EpssOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gL3EpssOid);

    auto cpuidleGovCtl = [](struct sysctl_oid *oidp, void *arg1, int, struct sysctl_req *req) -> int {
        auto *slot = static_cast<int *>(arg1);
        int value = (&piano_cpuidle_gov_get_mode != nullptr)
            ? (piano_cpuidle_gov_get_mode() != 0 ? 1 : 0)
            : __atomic_load_n(slot, __ATOMIC_RELAXED);
        const int error = sysctl_handle_int(oidp, &value, 0, req);
        if (error || !req->newptr)
            return error;
        if (value < 0 || value > 1)
            return EINVAL;
        if (&piano_cpuidle_gov_set_mode != nullptr) {
            const int kerr = piano_cpuidle_gov_set_mode(value);
            if (kerr) return kerr;
        }
        __atomic_store_n(slot, value, __ATOMIC_RELEASE);
        muyu_cpuidle_gov_set_mode(&gCpuidleGov, uint32_t(value));
        return 0;
    };
    gCpuidleGovOid.oid_parent = &sysctl__machdep_children;
    gCpuidleGovOid.oid_number = OID_AUTO;
    gCpuidleGovOid.oid_kind = CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gCpuidleGovOid.oid_name = "muyu_cpuidle_gov";
    gCpuidleGovOid.oid_arg1 = &gCpuidleGovEnable;
    gCpuidleGovOid.oid_arg2 = 0;
    gCpuidleGovOid.oid_handler = cpuidleGovCtl;
    gCpuidleGovOid.oid_fmt = "I";
    gCpuidleGovOid.oid_descr = "SM8635 predictive cpuidle governor mode (0=legacy, 1=predictive; wired to piano_pm, boot-arg muyu-cpuidle-gov)";
    gCpuidleGovOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gCpuidleGovOid);

    gCpuidleGovStatsOid.oid_parent = &sysctl__machdep_children;
    gCpuidleGovStatsOid.oid_number = OID_AUTO;
    gCpuidleGovStatsOid.oid_kind = CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gCpuidleGovStatsOid.oid_name = "muyu_cpuidle_gov_stats";
    gCpuidleGovStatsOid.oid_handler = cpuidleGovStatsRead;
    gCpuidleGovStatsOid.oid_fmt = "A";
    gCpuidleGovStatsOid.oid_descr = "SM8635 cpuidle governor per-domain diagnostic counters";
    gCpuidleGovStatsOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gCpuidleGovStatsOid);

    auto edgeDynamicCtl = [](struct sysctl_oid *oidp, void *arg1, int, struct sysctl_req *req) -> int {
        auto *slot = static_cast<int *>(arg1);
        int value = (&sched_edge_mcore_get_dynamic != nullptr)
            ? (sched_edge_mcore_get_dynamic() != 0u ? 1 : 0)
            : __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        const int error = sysctl_handle_int(oidp, &value, 0, req);
        if (error || !req->newptr)
            return error;
        if (value < 0 || value > 1)
            return EINVAL;
        if (&sched_edge_mcore_set_dynamic != nullptr) {
            if (sched_edge_mcore_set_dynamic(uint32_t(value)) != KERN_SUCCESS)
                return EIO;
        }
        __atomic_store_n(slot, value, __ATOMIC_RELEASE);
        gSchedEdgeCtrl.invalidate();
        signalChange();
        return 0;
    };
    gEdgeDynamicOid.oid_parent = &sysctl__machdep_children;
    gEdgeDynamicOid.oid_number = OID_AUTO;
    gEdgeDynamicOid.oid_kind = CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gEdgeDynamicOid.oid_name = "muyu_edge_dynamic";
    gEdgeDynamicOid.oid_arg1 = &gEdgeDynamicEnable;
    gEdgeDynamicOid.oid_arg2 = 0;
    gEdgeDynamicOid.oid_handler = edgeDynamicCtl;
    gEdgeDynamicOid.oid_fmt = "I";
    gEdgeDynamicOid.oid_descr = "SM8635 dynamic sched_edge CLPC-like feedback (0=static v-z68d defaults, 1=dynamic; boot-arg armcpu-edge-dynamic)";
    gEdgeDynamicOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gEdgeDynamicOid);

    gEdgeProfileOid.oid_parent = &sysctl__machdep_children;
    gEdgeProfileOid.oid_number = OID_AUTO;
    gEdgeProfileOid.oid_kind = CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gEdgeProfileOid.oid_name = "muyu_edge_profile";
    gEdgeProfileOid.oid_handler = edgeProfileRead;
    gEdgeProfileOid.oid_fmt = "A";
    gEdgeProfileOid.oid_descr = "SM8635 active dynamic sched_edge profile and transition counters";
    gEdgeProfileOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gEdgeProfileOid);

    auto timerRegistryCtl = [](struct sysctl_oid *oidp, void *arg1, int, struct sysctl_req *req) -> int {
        auto *slot = static_cast<int *>(arg1);
        int value = __atomic_load_n(slot, __ATOMIC_RELAXED);
        const int error = sysctl_handle_int(oidp, &value, 0, req);
        if (error || !req->newptr)
            return error;
        if (value < 0 || value > 1)
            return EINVAL;
        __atomic_store_n(slot, value, __ATOMIC_RELEASE);
        if (gTimerGovLoopSlot >= 0)
            muyu_timer_set_active(&gTimerRegistry, gTimerGovLoopSlot, value != 0);
        return 0;
    };
    gTimerRegistryOid.oid_parent = &sysctl__machdep_children;
    gTimerRegistryOid.oid_number = OID_AUTO;
    gTimerRegistryOid.oid_kind = CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gTimerRegistryOid.oid_name = "muyu_timer_registry";
    gTimerRegistryOid.oid_arg1 = &gTimerRegistryEnable;
    gTimerRegistryOid.oid_arg2 = 0;
    gTimerRegistryOid.oid_handler = timerRegistryCtl;
    gTimerRegistryOid.oid_fmt = "I";
    gTimerRegistryOid.oid_descr = "A3 periodic timer registry fire recording (0=disabled, 1=enabled)";
    gTimerRegistryOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gTimerRegistryOid);

    gTimersOid.oid_parent = &sysctl__machdep_children;
    gTimersOid.oid_number = OID_AUTO;
    gTimersOid.oid_kind = CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gTimersOid.oid_name = "muyu_timers";
    gTimersOid.oid_handler = timersRead;
    gTimersOid.oid_fmt = "A";
    gTimersOid.oid_descr = "A3 unified periodic timer registry snapshot (muyu-powertop)";
    gTimersOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gTimersOid);

    auto capCtl = [](struct sysctl_oid *oidp, void *arg1, int, struct sysctl_req *req) -> int {
        auto *slot = static_cast<int *>(arg1);
        int value = __atomic_load_n(slot, __ATOMIC_RELAXED);
        const int error = sysctl_handle_int(oidp, &value, 0, req);
        if (error || !req->newptr)
            return error;
        if (!isValidCpuCapPct(value))
            return EINVAL;
        __atomic_store_n(slot, value, __ATOMIC_RELEASE);
        __atomic_store_n(&gForceThermalSample, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gForceLegacyReapply, 1u, __ATOMIC_RELEASE);
        signalChange();
        return 0;
    };
    gCapEffOid.oid_parent = &sysctl__machdep_children;
    gCapEffOid.oid_number = OID_AUTO;
    gCapEffOid.oid_kind = CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gCapEffOid.oid_name = "muyu_cpu_cap_eff";
    gCapEffOid.oid_arg1 = &gCpuCapEff;
    gCapEffOid.oid_arg2 = 0;
    gCapEffOid.oid_handler = capCtl;
    gCapEffOid.oid_fmt = "I";
    gCapEffOid.oid_descr = "Runtime dom0 (E-A520) ceiling pct override (0=boot-arg, 15..100; thermal caps still apply)";
    gCapEffOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gCapEffOid);

    gCapPerfOid.oid_parent = &sysctl__machdep_children;
    gCapPerfOid.oid_number = OID_AUTO;
    gCapPerfOid.oid_kind = CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gCapPerfOid.oid_name = "muyu_cpu_cap_perf";
    gCapPerfOid.oid_arg1 = &gCpuCapPerf;
    gCapPerfOid.oid_arg2 = 0;
    gCapPerfOid.oid_handler = capCtl;
    gCapPerfOid.oid_fmt = "I";
    gCapPerfOid.oid_descr = "Runtime dom1 (P-A720) ceiling pct override (0=boot-arg, 15..100; thermal caps still apply)";
    gCapPerfOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gCapPerfOid);

    gCapPrimeOid.oid_parent = &sysctl__machdep_children;
    gCapPrimeOid.oid_number = OID_AUTO;
    gCapPrimeOid.oid_kind = CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gCapPrimeOid.oid_name = "muyu_cpu_cap_prime";
    gCapPrimeOid.oid_arg1 = &gCpuCapPrime;
    gCapPrimeOid.oid_arg2 = 0;
    gCapPrimeOid.oid_handler = capCtl;
    gCapPrimeOid.oid_fmt = "I";
    gCapPrimeOid.oid_descr = "Runtime dom2 (Prime-X4) ceiling pct override (0=boot-arg, 15..100; thermal caps still apply)";
    gCapPrimeOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gCapPrimeOid);

    auto powerModeCtl = [](struct sysctl_oid *oidp, void *arg1, int, struct sysctl_req *req) -> int {
        auto *slot = static_cast<int *>(arg1);
        int value = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        const int error = sysctl_handle_int(oidp, &value, 0, req);
        if (error || !req->newptr)
            return error;
        if (!isValidPowerMode(value))
            return EINVAL;
        const int prev = __atomic_exchange_n(slot, value, __ATOMIC_ACQ_REL);
        if (value != prev) {
            __atomic_store_n(&gForceThermalSample, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&gForceLegacyReapply, 1u, __ATOMIC_RELEASE);
            signalChange();
            IOLog("MuyuThermal: kern.muyu_power_mode=%d\n", value);
        }
        return 0;
    };
    gPowerModeOid.oid_parent = &sysctl__kern_children;
    gPowerModeOid.oid_number = OID_AUTO;
    gPowerModeOid.oid_kind = CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
    gPowerModeOid.oid_name = "muyu_power_mode";
    gPowerModeOid.oid_arg1 = &gPowerMode;
    gPowerModeOid.oid_arg2 = 0;
    gPowerModeOid.oid_handler = powerModeCtl;
    gPowerModeOid.oid_fmt = "I";
    gPowerModeOid.oid_descr = "SM8635 system power mode (0=auto, 1=low, 2=high)";
    gPowerModeOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gPowerModeOid);

    const int launchBoostBoot = MuyuConfig::get("muyu-launch-boost", uint32_t(1)) != 0u ? 1 : 0;
    __atomic_store_n(&gLaunchBoostEnabled, launchBoostBoot, __ATOMIC_RELEASE);
    setProperty("muyu-launch-boost", uint64_t(launchBoostBoot), 32);
    if (launchBoostBoot && !__atomic_load_n(&gLaunchListener, __ATOMIC_ACQUIRE)) {
        kauth_listener_t listener = kauth_listen_scope(KAUTH_SCOPE_FILEOP, launchBoostListener, nullptr);
        __atomic_store_n(&gLaunchListener, listener, __ATOMIC_RELEASE);
        IOLog("MuyuThermal: launch-boost %s (%llums, rollback: muyu-launch-boost=0)\n",
              listener ? "armed (KAUTH_FILEOP_EXEC)" : "kauth_listen_scope failed",
              (unsigned long long)muyu_thermal_policy::kLaunchBoostDurationMs);
    }
    registerService();
    muyu_hid::publish<MuyuThermalHidService>(this, muyu_thermal::kThermalHidSensors);
    // Opt-in AppleSMCSensorDispatcher (mTPL -> macOS thermalmonitord). Default 0.
    setProperty("muyu-thermal-level", uint64_t(gThermalLevelEnabled), 32);
    setProperty("muyu-thermal-iopm", uint64_t(gThermalIopmEnabled), 32);
    if (gThermalLevelEnabled && !gSensorDispatcher && gPressureLock) {
        const OSSymbol *dispSym = OSSymbol::withCString(muyu_thermal::pressure::kDispatcherClass);
        const bool taken = dispSym && OSMetaClass::getMetaClassWithName(dispSym) != AppleSMCSensorDispatcher::metaClass;
        OSSafeReleaseNULL(dispSym);
        if (!taken) {
            IOService *disp = OSTypeAlloc(AppleSMCSensorDispatcher);
            if (disp && disp->init() && disp->attach(IOService::getPlatform())) {
                disp->setProperty("IOUserClientClass", muyu_thermal::pressure::kUserClientClass);
                if (disp->start(IOService::getPlatform())) {
                    disp->registerService();
                    gSensorDispatcher = disp;
                    IOLog("MuyuThermal: published %s (mTPL -> thermalmonitord)\n",
                          muyu_thermal::pressure::kDispatcherClass);
                } else {
                    disp->detach(IOService::getPlatform());
                    disp->release();
                }
            } else {
                OSSafeReleaseNULL(disp);
            }
        } else {
            IOLog("MuyuThermal: %s already registered by another kext, skipping\n",
                  muyu_thermal::pressure::kDispatcherClass);
        }
    }
    const IOReturn pmRc = sm8750power::join(this);
    IOLog("MuyuThermal: power tree join rc=%#x (muyu-thermal-charge=%u)\n",
          pmRc, MuyuConfig::get("muyu-thermal-charge", uint32_t(1)) != 0u ? 1u : 0u);
    return true;
}

void MuyuThermal::stop(IOService *provider)
{
#if !defined(MUYU_THERMAL_POLICY_HOST_TEST)
    kauth_listener_t listener = __atomic_exchange_n(&gLaunchListener,
                                                    static_cast<kauth_listener_t>(nullptr),
                                                    __ATOMIC_ACQ_REL);
    if (listener) {
        kauth_unlisten_scope(listener);
    }
#endif
    IOService::stop(provider);
}

IOReturn MuyuThermal::setPowerState(unsigned long state, IOService *)
{
    IOLock *lk = __atomic_load_n(&gCpuWakeLock, __ATOMIC_ACQUIRE);
    if (!lk) return sm8750power::kAckNow;
    IOLockLock(lk);
    if (state == sm8750power::kOff) {
        __atomic_store_n(&gSystemSleeping, 1u, __ATOMIC_RELEASE);
        __atomic_add_fetch(&gBusSleepEpoch, 1u, __ATOMIC_RELEASE);
        gStorageBoost.release();
        gLaunchBoost.clear();
        __atomic_store_n(&tracker.launchBoostUntilAbs, 0ull, __ATOMIC_RELEASE);
        __atomic_add_fetch(&gGeneration, 1u, __ATOMIC_RELEASE);
        IOLockWakeup(lk, &gCpuWakeEvt, true);
        uint64_t deadline = 0;
        clock_interval_to_deadline(500, kMillisecondScale, &deadline);
        while (__atomic_load_n(&gThreadParked, __ATOMIC_ACQUIRE) == 0u &&
               IOLockSleepDeadline(lk, &gThreadParked, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {
        }
        const bool parked = __atomic_load_n(&gThreadParked, __ATOMIC_ACQUIRE) != 0u;
        IOLockUnlock(lk);
        IOLog("MuyuThermal: setPowerState(kOff) parked=%u\n", parked ? 1u : 0u);
        return sm8750power::kAckNow;
    }
    __atomic_store_n(&gSystemSleeping, 0u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&gGeneration, 1u, __ATOMIC_RELEASE);
    IOLockWakeup(lk, &gSystemSleeping, true);
    IOLockWakeup(lk, &gCpuWakeEvt, true);
    IOLockUnlock(lk);
    IOLog("MuyuThermal: setPowerState(kOn)\n");
    return sm8750power::kAckNow;
}

IOReturn MuyuThermal::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    if (name && name->isEqualTo("muyu-thermal-cpu-stage")) {
        if (!p1)
            return kIOReturnBadArgument;
        *static_cast<uint32_t *>(p1) = __atomic_load_n(&gThermalCpuStage, __ATOMIC_ACQUIRE);
        return kIOReturnSuccess;
    }
    if (name && name->isEqualTo("muyu-thermal-gpu")) {
        if (!p1 || !p2 || !p3)
            return kIOReturnBadArgument;
        const uint64_t submits = *static_cast<const uint64_t *>(p1);
        const uint32_t frames = *static_cast<const uint32_t *>(p3);
        const bool frameChanged = __atomic_exchange_n(&gFrameEvents, frames, __ATOMIC_ACQ_REL) != frames;
        const uint64_t old = __atomic_exchange_n(&gSubmits, submits, __ATOMIC_ACQ_REL);
        if (frameChanged || submits > old) noteFrame();
        if (p4) *static_cast<uint32_t *>(p4) = __atomic_load_n(&gParked, __ATOMIC_ACQUIRE);
        *static_cast<uint32_t *>(p2) = __atomic_load_n(&gGpuCapLevel, __ATOMIC_ACQUIRE);
        return kIOReturnSuccess;
    }
    if (name && name->isEqualTo("muyu-thermal-deadline-snapshot")) {
        if (!p1)
            return kIOReturnBadArgument;
        auto *snap = static_cast<MuyuFrameDeadlineSnapshot *>(p1);
        *snap = MuyuFrameDeadlineSnapshot{};
        snap->version = 1u;
        const uint64_t now = mach_absolute_time();
        uint64_t bestRemAbs = ~0ull;
        for (unsigned d = 0; d < 3u; ++d) {
            const auto &dd = tracker.deadline[d];
            snap->notifyTotal += __atomic_load_n(&dd.notifyCount, __ATOMIC_RELAXED);
            snap->lateTotal += __atomic_load_n(&dd.lateCount, __ATOMIC_RELAXED);
            snap->overrunTotal += __atomic_load_n(&dd.overrunCount, __ATOMIC_RELAXED);
            const uint64_t dl = __atomic_load_n(&dd.deadlineAbs, __ATOMIC_ACQUIRE);
            const uint64_t est = __atomic_load_n(&dd.workEstAbs, __ATOMIC_ACQUIRE);
            if (!dl || !est) continue;
            const uint64_t remAbs = (dl > now) ? (dl - now) : 0ull;
            if (!snap->valid || remAbs < bestRemAbs) {
                bestRemAbs = remAbs;
                snap->valid = 1u;
                snap->activeDomain = d;
                snap->wiRefKhz = __atomic_load_n(&dd.workRefKhz, __ATOMIC_ACQUIRE);
                uint64_t remNs = 0ull, estNs = 0ull;
                absolutetime_to_nanoseconds(remAbs, &remNs);
                absolutetime_to_nanoseconds(est, &estNs);
                snap->wiRemainingNs = remNs;
                snap->wiWorkEstNs = estNs;
            }
        }
        return kIOReturnSuccess;
    }
    if (name && name->isEqualTo("muyu-thermal-frame")) {
        noteFrame();
        return kIOReturnSuccess;
    }
    if (name && name->isEqualTo("muyu-thermal-blank")) {
        if (__atomic_exchange_n(&gBlanked, uint32_t(p1 != nullptr), __ATOMIC_ACQ_REL) != uint32_t(p1 != nullptr))
            signalChange();
        return kIOReturnSuccess;
    }
    if (name && name->isEqualTo("muyu-thermal-power-mode")) {
        const int mode = static_cast<int>(reinterpret_cast<uintptr_t>(p1));
        if (!isValidPowerMode(mode)) return kIOReturnBadArgument;
        const int prev = __atomic_exchange_n(&gPowerMode, mode, __ATOMIC_ACQ_REL);
        if (mode != prev) {
            __atomic_store_n(&gForceThermalSample, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&gForceLegacyReapply, 1u, __ATOMIC_RELEASE);
            signalChange();
            IOLog("MuyuThermal: pmsetting power_mode %d -> %d\n", prev, mode);
        }
        return kIOReturnSuccess;
    }
    if (name && name->isEqualTo("piano-perf-input")) {
        const uintptr_t source = reinterpret_cast<uintptr_t>(p1);
        if (source < 1 || source > 4) return kIOReturnBadArgument;
        __atomic_store_n(&gLastInputSource, uint32_t(source), __ATOMIC_RELAXED);
        __atomic_add_fetch(&gTouchEvents, 1u, __ATOMIC_RELEASE);
        if (!__atomic_load_n(&gParked, __ATOMIC_ACQUIRE)) {
            const uint64_t nowMs = uptimeMs();
            if (schedGovernorActive()) boostInputNow();
            IOService *gpuSvc = __atomic_load_n(&gGpuPerfSvc, __ATOMIC_ACQUIRE);
            if (gpuSvc && gSymPerfInput && !gpuSvc->isInactive()) {
                gpuSvc->callPlatformFunction(gSymPerfInput, false, p1, nullptr, nullptr, nullptr);
            }
            if (gInputWakeThrottle.shouldWake(nowMs, &gLastFrameMs))
                signalChange();
        }
        return kIOReturnSuccess;
    }
    const bool blankedScanout = name && name->isEqualTo("muyu-mm0-blanked");
    const bool scanout = blankedScanout || (name && name->isEqualTo("muyu-mm0-scanout"));
    if (scanout || (name && name->isEqualTo("muyu-mm0-vote"))) {
        const uint64_t avgBps = uint64_t(reinterpret_cast<uintptr_t>(p1));
        uint64_t peakBps = uint64_t(reinterpret_cast<uintptr_t>(p2));
        if (avgBps > 0ull && peakBps == 0ull) {
            peakBps = (avgBps > (UINT64_MAX - 1ull) / 3ull) ? UINT64_MAX : ((avgBps * 3ull + 1ull) / 2ull);
        }
        auto *wordOut = static_cast<uint32_t *>(p3);
        auto *addrOut = static_cast<uint32_t *>(p4);
        if (!__atomic_load_n(&gMm0VoteEnabled, __ATOMIC_ACQUIRE)) {
            if (wordOut) *wordOut = 0u;
            if (addrOut) *addrOut = 0u;
            return kIOReturnSuccess;
        }
        IOLock *lk = __atomic_load_n(&gMm0Lock, __ATOMIC_ACQUIRE);
        if (!lk) return kIOReturnNotReady;
        IOLockLock(lk);
        gMm0ModeFloorAvgBps = avgBps;
        gMm0ModeFloorPeakBps = peakBps;
        if (scanout) gScanoutFloor.arm(uptimeMs(), avgBps, peakBps, blankedScanout);
        IOLockUnlock(lk);
        const bool panelIsDark = !scanout && __atomic_load_n(&gPanelDark, __ATOMIC_ACQUIRE) != 0u;
        const uint64_t effAvg = panelIsDark ? 0ull : avgBps;
        const uint64_t effPeak = panelIsDark ? 0ull : peakBps;
        const int kr = applyMm0Vote(this, effAvg, effPeak, scanout ? "scanout" : "platform-fn", wordOut, addrOut, scanout);
        if (kr == -ENODEV) return kIOReturnNotReady;
        if (kr != 0) return kIOReturnIOError;
        if (!panelIsDark) signalChange();
        return kIOReturnSuccess;
    }
    if (name && name->isEqualTo("muyu-bus-vote")) {
        const uintptr_t client = reinterpret_cast<uintptr_t>(p1);
        if (client >= MUYU_BUS_CLIENT_COUNT) return kIOReturnBadArgument;
        const uint64_t avgKbps = uint64_t(reinterpret_cast<uintptr_t>(p2));
        const uint64_t peakKbps = uint64_t(reinterpret_cast<uintptr_t>(p3));
        const uintptr_t flags = reinterpret_cast<uintptr_t>(p4);
        const struct muyu_bus_vote vote = {
            avgKbps, peakKbps, (flags & 2u) != 0u, (flags & 1u) != 0u
        };
        struct muyu_bus_decision dec = MUYU_BUS_DECISION_INIT;
        if (muyu_bus_vote(&gBusArbiter, static_cast<enum muyu_bus_client>(client), &vote, &dec) != MUYU_BUS_OK)
            return kIOReturnBadArgument;
        if (!__atomic_load_n(&gParked, __ATOMIC_ACQUIRE) && gBusVoteTracker.changed(dec))
            signalChange();
        return kIOReturnSuccess;
    }
    if (name && name->isEqualTo("muyu-storage-boost")) {
        const uintptr_t active = reinterpret_cast<uintptr_t>(p1);
        if (active > 1u) return kIOReturnBadArgument;
        const uint64_t reqTimeoutMs = uint64_t(reinterpret_cast<uintptr_t>(p2));
        if (active == 0u) {
            if (gStorageBoost.release())
                signalChange();
            return kIOReturnSuccess;
        }
        const bool blocked =
            __atomic_load_n(&gStorageBoostEnabled, __ATOMIC_ACQUIRE) == 0 ||
            __atomic_load_n(&gSystemSleeping, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&gPanelDark, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&gParked, __ATOMIC_ACQUIRE) != 0u;
        const uint64_t nowMs = uptimeMs();
        if (gStorageBoost.engage(nowMs, blocked, reqTimeoutMs)) {
            if (schedGovernorActive()) raiseToStorageBoost(nowMs);
            signalChange();
        }
        return kIOReturnSuccess;
    }
    return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
}
#endif // !MUYU_THERMAL_POLICY_HOST_TEST
