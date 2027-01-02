/* SPDX-License-Identifier: MIT */
#ifndef MUYU_GPU_TURNIP_RINGS_H
#define MUYU_GPU_TURNIP_RINGS_H
#include <IOKit/IOTypes.h>
#include <stdint.h>
#include "../core/GpuSched.h"
#include "../core/GpuScheduler.h"
#include "../drivers/Adreno740/NativeAdrenoPreempt.h"
#include "../drivers/Adreno740/NativeAdrenoRing.h"
#include "../kits/AdrenoPM4/AdrenoPM4.h"

/* Dual-ring A7XX hardware preemption controller for Turnip on SM8635 Adreno 735.
 * Clean synthesis of two-ring priority scheduling (High=0 for Desktop/Before, Low=1 for Rest)
 * with SM8635-proven NativeAdrenoPreempt + NativeAdrenoRing + upstream fixes:
 *   - PR #634 (202a2c1): clear low_until_ = 0 on uncontested switches to Low so Low never
 *     blocks a newly arriving High/WindowServer frame for TurnNs (750 us default).
 *   - A7XX SQE idle-stuck quirk: if STOP is armed while RPTR == WPTR and RBBM_STATUS & ~1 == 0,
 *     re-arm STOP with a clean 0 -> cntl rising edge and emit ring_[current_]->nudgePreemptYield(hw_wptr).
 * Caller serializes all calls under GpuDevice::lock_ while the GPU is awake (via services.acquire). */

struct MuyuGpuTurnipRingsConfig {
    NativeAdrenoRing *ring[2] = {nullptr, nullptr};
    NativeAdrenoPreemptIo io{};
    NativeAdrenoPreemptRings pages{};
    uint64_t ttbr0 = 0;                                /* shared root_phys | (asid << 48) */
    uint32_t asid = 2u;
    uint64_t (*now_us)(void *) = nullptr;
    void *clock_cookie = nullptr;
    void (*schedule_poll)(void *cookie, uint64_t delay_ns) = nullptr;
    void *poll_cookie = nullptr;
    void (*cancel_poll)(void *cookie) = nullptr;
    uint32_t switch_timeout_us = 0u;                   /* 0 -> SwitchTimeoutUs (5 s when shading) */
    uint32_t low_turn_us = 0u;                         /* 0 -> TurnNs (750 us), clamped [100, 10000] */
    uint32_t low_patience_ms = 0u;                     /* 0 -> PatienceNs (50 ms), clamped [10, 500] */
};

struct MuyuGpuTurnipRingsStats {
    uint32_t switches = 0;
    uint32_t completed = 0;
    uint32_t high_preempts = 0;
    uint32_t uncontested_low = 0;
    uint32_t contested_low = 0;
    uint32_t nudges = 0;
    uint32_t timeouts = 0;
    uint32_t trigger_failures = 0;
};

struct MuyuGpuTurnipRingsSnapshot {
    uint32_t active = 0;
    uint32_t ring = 0;
    uint32_t in_flight = 0;
    uint32_t switches = 0;
    uint32_t completed = 0;
    uint32_t high_preempts = 0;
    uint32_t uncontested_low = 0;
    uint32_t contested_low = 0;
    uint32_t nudges = 0;
    uint32_t timeouts = 0;
    uint32_t trigger_failures = 0;
};

class MuyuGpuTurnipRings final {
public:
    enum : unsigned { High = 0, Low = 1, Count = 2 };
    static constexpr uint32_t kRbbmStatusReg = 0x0210u;
    static constexpr uint32_t kRbbmStatusGpuBusyIgnAhbCp = 1u << 22; /* shaders/rasterizer/caches busy behind CP */
    static constexpr uint32_t MinTurnUs = 100u;
    static constexpr uint32_t MaxTurnUs = 10000u;
    static constexpr uint32_t MinPatienceMs = 10u;
    static constexpr uint32_t MaxPatienceMs = 500u;
    static constexpr uint64_t PatienceNs = UINT64_C(50000000); /* 50 ms anti-starvation patience for Low */
    static constexpr uint64_t TurnNs = UINT64_C(750000);       /* 750 us protected Low slice on contested turn */
    static constexpr uint32_t clampTurnUs(uint32_t us)
    {
        return us < MinTurnUs ? MinTurnUs : (us > MaxTurnUs ? MaxTurnUs : us);
    }
    static constexpr uint32_t clampPatienceMs(uint32_t ms)
    {
        return ms < MinPatienceMs ? MinPatienceMs : (ms > MaxPatienceMs ? MaxPatienceMs : ms);
    }
    static constexpr uint32_t NudgeFirstUs = 1000u;             /* 1 ms before first A7XX idle-stuck nudge */
    static constexpr uint32_t NudgeStepUs = 2000u;              /* escalating nudge step */
    static constexpr uint32_t MaxNudges = 4u;
    static constexpr uint32_t PreemptSeedTimeoutUs = 2000u;     /* Ring 0 pseudo-reg restore wait before 0 -> 1 under IFPC */
    static constexpr uint32_t IdleSwitchTimeoutUs = 100000u;    /* 100 ms timeout when NOT shading (idle-stuck SQE) */
    static constexpr uint32_t SwitchTimeoutUs = 5000000u;       /* 5 s shaded switch timeout (5ca2df50: long workgroups) */

    MuyuGpuTurnipRings() = default;
    MuyuGpuTurnipRings(const MuyuGpuTurnipRings &) = delete;
    MuyuGpuTurnipRings &operator=(const MuyuGpuTurnipRings &) = delete;

    IOReturn init(const MuyuGpuTurnipRingsConfig &cfg)
    {
        if (active_)
            return kIOReturnBusy;
        if (!cfg.ring[High] || !cfg.ring[Low] || cfg.ring[High] == cfg.ring[Low] || !cfg.ttbr0)
            return kIOReturnBadArgument;
        if (!cfg.ring[High]->preemption() || !cfg.ring[Low]->preemption())
            return kIOReturnNotReady;
        for (unsigned i = 0; i < Count; ++i) {
            if (!cfg.pages.record[i] || !cfg.pages.smmu_info[i] ||
                !cfg.pages.record_cpu[i] || !cfg.pages.smmu_cpu[i])
                return kIOReturnBadArgument;
        }

        cfg_ = cfg;
        for (unsigned i = 0; i < Count; ++i) {
            if (!NativeAdrenoPreempt::writeSmmuInfo(cfg_.pages.smmu_cpu[i], cfg_.ttbr0, cfg_.asid, 0u))
                return kIOReturnBadArgument;
            if (cfg_.ring[i]->resetExecutedTable(cfg_.ttbr0) != kIOReturnSuccess)
                return kIOReturnIOError;
            if (cfg_.ring[i]->writePreemptRecord(cfg_.pages.record_cpu[i]) != kIOReturnSuccess)
                return kIOReturnBadArgument;
        }

        cfg_.ring[High]->setCurrent(true);
        cfg_.ring[Low]->setCurrent(false);

        const IOReturn st = preempt_.attach(&cfg_.io, cfg_.pages, High, cfg_.now_us, cfg_.clock_cookie);
        if (st != kIOReturnSuccess)
            return st;

        current_ = High;
        patience_ns_ = cfg_.low_patience_ms
            ? uint64_t(clampPatienceMs(cfg_.low_patience_ms)) * 1000000ull
            : PatienceNs;
        turn_ns_ = cfg_.low_turn_us
            ? uint64_t(clampTurnUs(cfg_.low_turn_us)) * 1000ull
            : TurnNs;
        low_until_ = 0;
        low_waited_since_ = 0;
        nudges_ = 0;
        switch_contested_ = false;
        switch_timed_out_ = false;
        last_timeout_shading_ = false;
        stats_ = {};
        publishStats();
        __atomic_store_n(&active_, true, __ATOMIC_RELEASE);
        return kIOReturnSuccess;
    }

    IOReturn turn(bool high_busy, bool low_busy)
    {
        if (!active_)
            return kIOReturnSuccess;
        const uint64_t now = nowNs();

        if (preempt_.inFlight()) {
            if (preempt_.complete()) {
                arrived(now, high_busy, low_busy);
            } else {
                const bool shading = gpuShading();
                const uint32_t timeout_us = shading ? effectiveSwitchTimeoutUs() : IdleSwitchTimeoutUs;
                if (preempt_.timedOut(timeout_us)) {
                    if (!switch_timed_out_) {
                        uint32_t progress[6] = {};
                        (void)cfg_.ring[High]->progressState(progress);
                        preempt_.noteTimeout(progress);
                        (void)preempt_.releaseKeepalive();
                        preempt_.releaseOob();
                        ++stats_.timeouts;
                        switch_timed_out_ = true;
                        last_timeout_shading_ = shading;
                        publishStats();
                    }
                    return kIOReturnTimeout;
                }
                /* A7XX SQE quirk: STOP written right as the loaded ring parks at RPTR == WPTR
                 * with RBBM_STATUS == 1 can miss the STOP edge; re-arm STOP with a clean rising
                 * edge and emit nudgePreemptYield on the currently loaded ring. */
                if (nudges_ < MaxNudges) {
                    const uint32_t threshold = nudges_ == 0u ? NudgeFirstUs : (NudgeStepUs * nudges_);
                    uint32_t hw_wptr = 0;
                    if (preempt_.timedOut(threshold) && preempt_.idleStuck(&hw_wptr)) {
                        static constexpr uint32_t kRearmCntl[4] = {0x341u, 0x101u, 0x001u, 0x341u};
                        const uint32_t attempt = nudges_++;
                        if (preempt_.rearm(kRearmCntl[attempt & 3u]) &&
                            cfg_.ring[current_]->nudgePreemptYield(hw_wptr) == kIOReturnSuccess) {
                            ++stats_.nudges;
                            publishStats();
                        }
                    }
                }
                if (cfg_.schedule_poll)
                    cfg_.schedule_poll(cfg_.poll_cookie, uint64_t(NudgeFirstUs) * 1000ull);
                return kIOReturnSuccess;
            }
        }

        if (!low_busy) {
            low_waited_since_ = 0;
            low_until_ = 0;
        }

        if (current_ == High) {
            if (!low_busy)
                return kIOReturnSuccess;
            if (!high_busy)
                return triggerSwitch(Low, false, false);
            if (low_waited_since_ == 0)
                low_waited_since_ = now;
            if (now >= low_waited_since_ && (now - low_waited_since_) >= patience_ns_)
                return triggerSwitch(Low, true, true);
            if (cfg_.schedule_poll) {
                const uint64_t rem = (now >= low_waited_since_ && (now - low_waited_since_) < patience_ns_)
                    ? (patience_ns_ - (now - low_waited_since_))
                    : turn_ns_;
                cfg_.schedule_poll(cfg_.poll_cookie, rem > 20000000ull ? 20000000ull : rem);
            }
            return kIOReturnSuccess;
        }

        /* current_ == Low */
        low_waited_since_ = 0;
        if (!high_busy) {
            /* PR #44 IFPC OOB: once Ring 1 drains idle, return cleanly to Ring 0 so OOB releases
             * and GX can enter IFPC instead of staying pinned on Ring 1 indefinitely. */
            if (!low_busy && preempt_.hasOob())
                return triggerSwitch(High, false, false);
            return kIOReturnSuccess;
        }
        if (low_busy && low_until_ != 0 && now < low_until_) {
            if (cfg_.schedule_poll)
                cfg_.schedule_poll(cfg_.poll_cookie, low_until_ - now);
            return kIOReturnSuccess;
        }
        ++stats_.high_preempts;
        return triggerSwitch(High, false, true);
    }

    bool complete(bool high_busy, bool low_busy)
    {
        if (!active_ || !preempt_.inFlight())
            return false;
        if (!preempt_.complete())
            return false;
        arrived(nowNs(), high_busy, low_busy);
        return true;
    }

    IOReturn restart(uint32_t completed)
    {
        if (!active_)
            return kIOReturnSuccess;
        if (cfg_.cancel_poll)
            cfg_.cancel_poll(cfg_.poll_cookie);
        const IOReturn st = cfg_.ring[Low]->restartSecondary(completed);
        if (st != kIOReturnSuccess)
            return st;
        for (unsigned i = 0; i < Count; ++i) {
            if (!NativeAdrenoPreempt::writeSmmuInfo(cfg_.pages.smmu_cpu[i], cfg_.ttbr0, cfg_.asid, 0u))
                return kIOReturnBadArgument;
            if (cfg_.ring[i]->resetExecutedTable(cfg_.ttbr0) != kIOReturnSuccess)
                return kIOReturnIOError;
            if (cfg_.ring[i]->writePreemptRecord(cfg_.pages.record_cpu[i]) != kIOReturnSuccess)
                return kIOReturnBadArgument;
        }
        cfg_.ring[High]->setCurrent(true);
        cfg_.ring[High]->clearRestoreWptr();
        cfg_.ring[Low]->setCurrent(false);
        cfg_.ring[Low]->clearRestoreWptr();
        preempt_.restart(High);
        /* Unconditionally clear GMU_PWR_COL_PREEMPT_KEEPALIVE (0x1f8c4) even if software
         * keepalive_ was already false, preventing a stranded vote across non-collapse reset. */
        if (cfg_.io.gmu_write32) {
            (void)cfg_.io.gmu_write32(cfg_.io.gmu_cookie, 0x1f8c4u, 0u);
            if (cfg_.io.barrier)
                (void)cfg_.io.barrier(cfg_.io.cookie);
        }
        current_ = High;
        patience_ns_ = cfg_.low_patience_ms
            ? uint64_t(clampPatienceMs(cfg_.low_patience_ms)) * 1000000ull
            : PatienceNs;
        turn_ns_ = cfg_.low_turn_us
            ? uint64_t(clampTurnUs(cfg_.low_turn_us)) * 1000ull
            : TurnNs;
        low_until_ = 0;
        low_waited_since_ = 0;
        nudges_ = 0;
        switch_contested_ = false;
        switch_timed_out_ = false;
        last_timeout_shading_ = false;
        publishStats();
        return kIOReturnSuccess;
    }

    /* Sync the currently-loaded ring's preemption record rptr (+20) and wptr (+24) to its
     * current writePointer() after unfenced bring-up / restart packets have drained idle. */
    void syncLoadedRecord()
    {
        if (!active_)
            return;
        uint8_t *const rec = cfg_.pages.record_cpu[current_];
        if (!rec)
            return;
        const uint32_t wptr = cfg_.ring[current_]->writePointer();
        rec[20] = uint8_t(wptr);
        rec[21] = uint8_t(wptr >> 8);
        rec[22] = uint8_t(wptr >> 16);
        rec[23] = uint8_t(wptr >> 24);
        (void)cfg_.ring[current_]->writePreemptWptr(rec);
        if (cfg_.io.barrier)
            (void)cfg_.io.barrier(cfg_.io.cookie);
    }

    /* Prime the loaded ring (Ring 0) after boot, hang recovery, or s2idle cold restart so the
     * SQE has NON_SECURE_SAVE=record0, KMD postamble, BOTH threads, RM6 markers, and a clean
     * CP_CONTEXT_SWITCH_YIELD even if the very first post-reset job lands on Low/Ring 1. */
    IOReturn primeLoadedRing(uint32_t timeout_us = 10000u)
    {
        if (!active_)
            return kIOReturnSuccess;
        NativeAdrenoRing *const ring = cfg_.ring[current_];
        const uint64_t record_iova = ring->recordIova();
        const uint64_t amble_iova = ring->fenceIova() + 64ull;
        if (!record_iova || !ring->fenceIova())
            return kIOReturnNotReady;

        enum : uint32_t {
            kCpThreadControl = 0x17u,
            kCpSetAmble = 0x55u,
            kCpSetPseudoReg = 0x56u,
            kCpSetMarker = 0x65u,
            kCpContextSwitchYield = 0x6bu,
            kPostambleWords = 11u,
            kPrimeWords = 2u + 13u + 4u + 2u + 2u + 2u + 2u + 5u,
        };
        uint32_t words[kPrimeWords] = {};
        auto emit = [&](size_t at, uint32_t opcode, const uint32_t *payload, uint32_t count) -> size_t {
            if (AdrenoPM4Type7(opcode, count, &words[at]) != AdrenoPM4Success)
                return 0;
            for (uint32_t i = 0; i < count; ++i)
                words[at + 1 + i] = payload[i];
            return at + 1 + count;
        };
        const uint32_t br = (1u << 31) | 1u;
        const uint32_t both = 3u;
        const uint32_t m_direct = 1u;
        const uint32_t m_start = 0x101u;
        const uint32_t m_end = 0x100u;
        const uint32_t pseudo[12] = {
            0u, 0u, 0u,
            1u, uint32_t(record_iova), uint32_t(record_iova >> 32),
            3u, 0u, 0u,
            4u, 0u, 0u
        };
        const uint32_t amble[3] = {
            uint32_t(amble_iova), uint32_t(amble_iova >> 32), kPostambleWords | (3u << 20)
        };
        const uint32_t floor[4] = {0u, 0u, 1u, 0u};

        size_t n = emit(0, kCpThreadControl, &br, 1);
        if (n) n = emit(n, kCpSetPseudoReg, pseudo, 12);
        if (n) n = emit(n, kCpSetAmble, amble, 3);
        if (n) n = emit(n, kCpThreadControl, &both, 1);
        if (n) n = emit(n, kCpSetMarker, &m_direct, 1);
        if (n) n = emit(n, kCpSetMarker, &m_start, 1);
        if (n) n = emit(n, kCpSetMarker, &m_end, 1);
        if (n) n = emit(n, kCpContextSwitchYield, floor, 4);
        if (n != kPrimeWords)
            return kIOReturnIOError;

        const IOReturn sst = ring->submitUnfenced(words, kPrimeWords);
        if (sst != kIOReturnSuccess)
            return sst;
        const uint32_t want = ring->writePointer();
        const uint64_t wait_start = nowNs();
        const uint64_t limit_ns = uint64_t(timeout_us) * 1000ull;
        uint32_t rptr = 0;
        for (;;) {
            const IOReturn rst = ring->currentRptr(&rptr);
            if (rst != kIOReturnSuccess)
                return rst;
            if (rptr == want)
                break;
            if ((nowNs() - wait_start) >= limit_ns)
                return kIOReturnTimeout;
            a830DelayUs(10);
        }
        syncLoadedRecord();
        return kIOReturnSuccess;
    }

    static bool ringHasPendingFence(const NativeAdrenoRing *ring)
    {
        if (!ring)
            return false;
        const uint32_t submitted = ring->lastSubmitted();
        if (!submitted)
            return false;
        uint32_t done = 0;
        if (!ring->fenceWordLockless(&done))
            return false;
        return int32_t(done - submitted) < 0;
    }

    /* Drives preemption completion, idle-stuck nudges, and cross-ring switching during
     * s2idle suspend drain while GpuDevice::drive()/preemptCompleted() are paused. */
    IOReturn drainTurn()
    {
        if (!active_)
            return kIOReturnSuccess;
        const bool high_busy = ringHasPendingFence(cfg_.ring[High]);
        const bool low_busy = ringHasPendingFence(cfg_.ring[Low]);
        if (!high_busy && !low_busy && !preempt_.inFlight() &&
            !(current_ == Low && preempt_.hasOob()))
            return kIOReturnSuccess;
        return turn(high_busy, low_busy);
    }

    bool idleReturnNeeded() const
    {
        return active() && preempt_.hasOob() && (inFlight() || currentAtomic() != High);
    }

    bool oobHeld() const { return preempt_.oobHeld(); }

    GpuPreemptOps ops()
    {
        GpuPreemptOps o{};
        o.context = this;
        o.turn = turnThunk;
        o.complete = completeThunk;
        o.current_lane = currentLaneThunk;
        o.idle_return_needed = idleReturnNeededThunk;
        return o;
    }

    bool active() const { return __atomic_load_n(&active_, __ATOMIC_ACQUIRE); }
    bool inFlight() const { return active() && __atomic_load_n(&publishedStats().in_flight, __ATOMIC_ACQUIRE) != 0u; }
    bool lastTimeoutShading() const { return last_timeout_shading_; }
    uint32_t effectiveSwitchTimeoutUs() const
    {
        return cfg_.switch_timeout_us ? cfg_.switch_timeout_us : SwitchTimeoutUs;
    }
    unsigned current() const { return current_; }
    unsigned currentAtomic() const { return __atomic_load_n(&publishedStats().ring, __ATOMIC_ACQUIRE); }
    void faultSnapshot(uint32_t *ring_out, uint32_t *in_flight_out,
                       uint32_t *sw_out, uint32_t *ok_out, uint32_t *to_out) const
    {
        MuyuGpuTurnipRingsSnapshot snap{};
        statsSnapshot(&snap);
        if (ring_out) *ring_out = snap.ring;
        if (in_flight_out) *in_flight_out = snap.in_flight;
        if (sw_out) *sw_out = snap.switches;
        if (ok_out) *ok_out = snap.completed;
        if (to_out) *to_out = snap.timeouts;
    }
    /* Lock-free, torn-free point-in-time snapshot of preemption state & counters (safe from sysctl). */
    void statsSnapshot(MuyuGpuTurnipRingsSnapshot *out) const
    {
        if (!out)
            return;
        *out = {};
        if (!__atomic_load_n(&active_, __ATOMIC_ACQUIRE))
            return;
        // The single writer fills the other slot. A preempted writer leaves
        // the last completed generation readable, even on the same CPU.
        for (unsigned attempt = 0; attempt < 64u; ++attempt) {
            const uint32_t seq = __atomic_load_n(&stats_seq_, __ATOMIC_ACQUIRE);
            const auto &slot = snapshots_[seq & 1u];
            MuyuGpuTurnipRingsSnapshot snap{};
            snap.active = 1u;
            snap.ring = __atomic_load_n(&slot.ring, __ATOMIC_RELAXED);
            snap.in_flight = __atomic_load_n(&slot.in_flight, __ATOMIC_RELAXED);
            snap.switches = __atomic_load_n(&slot.switches, __ATOMIC_RELAXED);
            snap.completed = __atomic_load_n(&slot.completed, __ATOMIC_RELAXED);
            snap.high_preempts = __atomic_load_n(&slot.high_preempts, __ATOMIC_RELAXED);
            snap.uncontested_low = __atomic_load_n(&slot.uncontested_low, __ATOMIC_RELAXED);
            snap.contested_low = __atomic_load_n(&slot.contested_low, __ATOMIC_RELAXED);
            snap.nudges = __atomic_load_n(&slot.nudges, __ATOMIC_RELAXED);
            snap.timeouts = __atomic_load_n(&slot.timeouts, __ATOMIC_RELAXED);
            snap.trigger_failures = __atomic_load_n(&slot.trigger_failures, __ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (seq == __atomic_load_n(&stats_seq_, __ATOMIC_RELAXED)) {
                *out = snap;
                return;
            }
        }
        // Keep the empty result on sustained contention. Never mix generations.
    }
    uint64_t patienceNs() const { return patience_ns_; }
    uint64_t turnNs() const { return turn_ns_; }
    uint64_t lowUntilNs() const { return low_until_; }
    uint64_t lowWaitedSinceNs() const { return low_waited_since_; }
    MuyuGpuTurnipRingsStats stats() const { return stats_; }
    NativeAdrenoPreemptStats hwStats() const { return preempt_.stats(); }

private:
    MuyuGpuTurnipRingsConfig cfg_{};
    NativeAdrenoPreempt preempt_;
    MuyuGpuTurnipRingsStats stats_{};
    unsigned current_ = High;
    uint64_t patience_ns_ = PatienceNs;
    uint64_t turn_ns_ = TurnNs;
    uint64_t low_until_ = 0;
    uint64_t low_waited_since_ = 0;
    uint32_t nudges_ = 0;
    bool switch_contested_ = false;
    bool switch_timed_out_ = false;
    bool last_timeout_shading_ = false;
    bool active_ = false;
    uint32_t stats_seq_ = 0u;
    MuyuGpuTurnipRingsSnapshot snapshots_[2]{};

    const MuyuGpuTurnipRingsSnapshot &publishedStats() const
    {
        return snapshots_[__atomic_load_n(&stats_seq_, __ATOMIC_ACQUIRE) & 1u];
    }

    void publishStats()
    {
        const uint32_t next = __atomic_load_n(&stats_seq_, __ATOMIC_RELAXED) + 1u;
        auto &slot = snapshots_[next & 1u];
        // Order reuse after the previous publication so a slow reader that
        // observes any overwritten field also observes the changed sequence.
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_store_n(&slot.ring, current_, __ATOMIC_RELAXED);
        __atomic_store_n(&slot.in_flight, preempt_.inFlight() ? 1u : 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&slot.switches, stats_.switches, __ATOMIC_RELAXED);
        __atomic_store_n(&slot.completed, stats_.completed, __ATOMIC_RELAXED);
        __atomic_store_n(&slot.high_preempts, stats_.high_preempts, __ATOMIC_RELAXED);
        __atomic_store_n(&slot.uncontested_low, stats_.uncontested_low, __ATOMIC_RELAXED);
        __atomic_store_n(&slot.contested_low, stats_.contested_low, __ATOMIC_RELAXED);
        __atomic_store_n(&slot.nudges, stats_.nudges, __ATOMIC_RELAXED);
        __atomic_store_n(&slot.timeouts, stats_.timeouts, __ATOMIC_RELAXED);
        __atomic_store_n(&slot.trigger_failures, stats_.trigger_failures, __ATOMIC_RELAXED);
        __atomic_store_n(&stats_seq_, next, __ATOMIC_RELEASE);
    }

    uint64_t nowNs() const
    {
        return cfg_.now_us ? (cfg_.now_us(cfg_.clock_cookie) * 1000ull) : a830AbsToNs(a830Now());
    }

    bool gpuShading() const
    {
        if (!cfg_.io.read32)
            return false;
        uint32_t status = 0u;
        if (cfg_.io.read32(cfg_.io.cookie, kRbbmStatusReg, &status) != 0)
            return false;
        return (status & kRbbmStatusGpuBusyIgnAhbCp) != 0u;
    }

    IOReturn triggerSwitch(unsigned target, bool contested, bool high_busy)
    {
        /* PR #44 IFPC OOB: hold one OOB window BEFORE touching GX registers or Ring 0, and if
         * switching 0 -> 1 out of an idle Ring 0 (GX may have IFPC-collapsed and wiped volatile
         * SQE pseudo-registers), re-seed Ring 0's CP_SET_PSEUDO_REG + CP_SET_AMBLE first. */
        if (preempt_.hasOob()) {
            if (!preempt_.holdOob()) {
                preempt_.noteSkipped();
                ++stats_.trigger_failures;
                publishStats();
                return kIOReturnIOError;
            }
            if (current_ == High && target == Low && !high_busy) {
                if (cfg_.ring[High]->restorePreemptState(cfg_.now_us, cfg_.clock_cookie,
                                                         PreemptSeedTimeoutUs) != kIOReturnSuccess) {
                    preempt_.releaseOob();
                    preempt_.noteSkipped();
                    ++stats_.trigger_failures;
                    publishStats();
                    return kIOReturnIOError;
                }
            }
        }
        NativeAdrenoRing *const incoming = cfg_.ring[target];
        (void)incoming->writePreemptWptr(cfg_.pages.record_cpu[target]);
        (void)NativeAdrenoPreempt::writeSmmuInfo(cfg_.pages.smmu_cpu[target], cfg_.ttbr0, cfg_.asid, 0u);
        if (!preempt_.trigger(target, true)) {
            preempt_.releaseOob();
            preempt_.noteSkipped();
            ++stats_.trigger_failures;
            publishStats();
            return kIOReturnIOError;
        }
        incoming->clearRestoreWptr();
        cfg_.ring[High]->setCurrent(false);
        cfg_.ring[Low]->setCurrent(false);
        nudges_ = 0;
        switch_contested_ = (target == Low) && contested;
        switch_timed_out_ = false;
        last_timeout_shading_ = false;
        ++stats_.switches;
        publishStats();
        /* Arm a 1 ms poll immediately so A7XX idle-stuck switches nudge at 1 ms instead of
         * waiting up to 16 ms for the DCVS service thread tick. */
        if (cfg_.schedule_poll)
            cfg_.schedule_poll(cfg_.poll_cookie, uint64_t(NudgeFirstUs) * 1000ull);
        return kIOReturnSuccess;
    }

    void arrived(uint64_t now, bool high_busy, bool low_busy)
    {
        current_ = preempt_.loaded();
        cfg_.ring[High]->setCurrent(current_ == High);
        cfg_.ring[Low]->setCurrent(current_ == Low);
        nudges_ = 0;
        switch_timed_out_ = false;
        last_timeout_shading_ = false;
        ++stats_.completed;
        NativeAdrenoRing *const loaded = cfg_.ring[current_];
        const bool restored = loaded->restorePending();
        if (loaded->restoreWptr() == kIOReturnSuccess && restored)
            preempt_.noteRestoredWptr();
        (void)preempt_.releaseKeepalive();

        if (current_ == Low) {
            low_waited_since_ = 0;
            /* PR #634 (202a2c1): clear low_until_ = 0 on uncontested switches so Low never
             * holds a protected lock-out against newly arriving High/Desktop work. */
            if (switch_contested_ && high_busy && low_busy) {
                low_until_ = now + turn_ns_;
                ++stats_.contested_low;
            } else {
                low_until_ = 0;
                ++stats_.uncontested_low;
            }
        } else {
            low_until_ = 0;
        }
        switch_contested_ = false;
        publishStats();
        if (cfg_.cancel_poll && low_until_ == 0 && !(current_ == High && high_busy && low_busy))
            cfg_.cancel_poll(cfg_.poll_cookie);
    }

    static IOReturn turnThunk(void *c, bool high_busy, bool low_busy)
    {
        return static_cast<MuyuGpuTurnipRings *>(c)->turn(high_busy, low_busy);
    }
    static bool completeThunk(void *c, bool high_busy, bool low_busy)
    {
        return static_cast<MuyuGpuTurnipRings *>(c)->complete(high_busy, low_busy);
    }
    static unsigned currentLaneThunk(void *c)
    {
        return static_cast<MuyuGpuTurnipRings *>(c)->currentAtomic();
    }
    static bool idleReturnNeededThunk(void *c)
    {
        return static_cast<MuyuGpuTurnipRings *>(c)->idleReturnNeeded();
    }
};

#endif
