// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adversarial host unit tests for SM8635 Adreno 735 tiered GPU DCVS policy (ASan + UBSan).
#include "../../package/MuyuGpuDcvsPolicy.h"
#include "../../package/MuyuGpuSubmitPack.h"
#include <cstdio>

using namespace muyu_gpu_dcvs;

static int gFails = 0;
#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        ++gFails; \
    } \
} while (0)

static constexpr uint64_t MS = 1000000ull;

int main() {
    // 1. Idle lock at L1 (255 MHz), ignoring sub-0.5% XO jitter, zero votes
    {
        GpuDcvsState s{};
        s.cur = 2; // start at 353 MHz
        uint64_t now = 1000 * MS;
        s.resetTiming(now, 0);

        // 0.3% noise (30 us in 16 ms): not active; waits 200 ms then drops to floor=1
        for (int i = 0; i < 14; ++i) {
            now += 16 * MS;
            GpuDcvsSample in{now, 16 * MS, 48000ull, false, 0, false, 1, 11, 0, 450 * MS};
            auto d = s.step(in);
            CHECK(!d.active);
            if (d.voteChanged) s.commitVote(d.wantLevel, true);
        }
        CHECK(s.cur == 1 && s.idle);

        // Next 1.2s at floor=1 -> transitions cleanly to deepIdle (250 ms cadence eligible)
        for (int i = 0; i < 12; ++i) {
            now += 100 * MS;
            GpuDcvsSample in{now, 100 * MS, 200000ull, false, 0, false, 1, 11, 0, 450 * MS};
            auto d = s.step(in);
            CHECK(!d.active && !d.voteChanged && d.wantLevel == 1);
            if (i >= 10) CHECK(d.deepIdle);
        }
    }

    // 2. Single tap -> L6 (736 MHz) for <= 350 ms -> drops back to L1 cleanly
    {
        GpuDcvsState s{};
        uint64_t now = 5000 * MS;
        s.resetTiming(now, 10);
        s.idle = true;

        now += 16 * MS;
        auto d = s.step(GpuDcvsSample{now, 16 * MS, 0, false, 11, false, 1, 11, 0, 450 * MS});
        CHECK(d.wantLevel == kTapBoostLevel && d.reason == 5 && d.tapBoostStarted);
        s.commitVote(d.wantLevel, true);

        // Within 350 ms tap window, holds L6 (736 MHz) instead of burning L11 (1100 MHz)
        now += 200 * MS;
        d = s.step(GpuDcvsSample{now, 200 * MS, 0, false, 11, false, 1, 11, 0, 450 * MS});
        CHECK(d.wantLevel == kTapBoostLevel && !d.deepIdle);

        // After 350 ms expires and idle for >= 80 ms, drops cleanly to floor L1 (255 MHz)
        now += 200 * MS;
        d = s.step(GpuDcvsSample{now, 200 * MS, 0, false, 11, false, 1, 11, 0, 450 * MS});
        CHECK(d.wantLevel == 1 && d.reason == 4);
    }

    // 3. Sustained drag (3+ touch reports within 250 ms) -> L9 (950 MHz), latches L11 (1100 MHz) briefly (300 ms) only on >=55% busy (or deadline + >=45%)
    {
        GpuDcvsState s{};
        uint64_t now = 10000 * MS;
        s.resetTiming(now, 0);

        // Report 1 & 2: tap tier (even at 20% busy, tap stays at L6)
        now += 50 * MS;
        auto d = s.step(GpuDcvsSample{now, 50 * MS, 10 * MS, true, 1, false, 1, 11, 0, 600 * MS});
        s.commitVote(d.wantLevel, true);
        CHECK(s.cur == kTapBoostLevel);

        now += 60 * MS;
        d = s.step(GpuDcvsSample{now, 60 * MS, 10 * MS, true, 2, false, 1, 11, 0, 600 * MS});
        s.commitVote(d.wantLevel, true);
        CHECK(s.cur == kTapBoostLevel && s.touchStreak == 2);

        // Report 3 moderate drag (busy = 24% < 55%): holds kDragBoostLevel (L9, 950 MHz, full 16.50 GB/s DDR)
        now += 60 * MS;
        d = s.step(GpuDcvsSample{now, 60 * MS, 14400000ull, true, 3, false, 1, 11, 0, 600 * MS});
        s.commitVote(d.wantLevel, true);
        CHECK(s.touchStreak == 3 && s.cur == kDragBoostLevel);

        // 38.75% busy drag (without deadline) stays at L9; 38.75% with deadline also stays at L9 (< 40%)
        now += 16 * MS;
        d = s.step(GpuDcvsSample{now, 16 * MS, 6200000ull, true, 3, false, 1, 11, 0, 600 * MS});
        if (d.voteChanged) s.commitVote(d.wantLevel, true);
        CHECK(s.cur == kDragBoostLevel);

        now += 16 * MS;
        d = s.step(GpuDcvsSample{now, 16 * MS, 6200000ull, true, 3, true, 1, 11, 0, 600 * MS});
        if (d.voteChanged) s.commitVote(d.wantLevel, true);
        CHECK(s.cur == kDragBoostLevel);

        // Two consecutive 72% (>= 70%) ticks during drag latch dragTurbo (250 ms) -> L11
        now += 16 * MS;
        d = s.step(GpuDcvsSample{now, 16 * MS, 11520000ull, true, 3, false, 1, 11, 0, 600 * MS});
        if (d.voteChanged) s.commitVote(d.wantLevel, true);
        CHECK(s.cur == kDragBoostLevel);

        now += 16 * MS;
        d = s.step(GpuDcvsSample{now, 16 * MS, 11520000ull, true, 3, false, 1, 11, 0, 600 * MS});
        CHECK(d.wantLevel == 11 && (d.reason == 2 || d.reason == 5));
        s.commitVote(d.wantLevel, true);
        CHECK(s.cur == 11);

        // Light tick +180 ms later (< 250 ms kDragTurboHoldNs): still holds L11 via dragTurboEndNs
        now += 180 * MS;
        d = s.step(GpuDcvsSample{now, 180 * MS, 18 * MS, true, 3, false, 1, 11, 0, 600 * MS});
        CHECK(d.wantLevel == 11);

        // Once 250 ms kDragTurboHoldNs expires while drag continues (new touchCount=4, light 10% load),
        // steps directly back down L11 -> L9 after 4 ticks <= 32%!
        now += 80 * MS;
        for (int i = 0; i < 4; ++i) {
            now += 16 * MS;
            d = s.step(GpuDcvsSample{now, 16 * MS, 1600000ull, true, 4, false, 1, 11, 0, 600 * MS});
            if (d.voteChanged) s.commitVote(d.wantLevel, true);
        }
        CHECK(s.cur == kDragBoostLevel && now < s.dragEndNs);

        // Single deadlineBoost + 72% busy tick during drag escalates cleanly to L11
        now += 16 * MS;
        d = s.step(GpuDcvsSample{now, 16 * MS, 11520000ull, true, 4, true, 1, 11, 0, 600 * MS});
        if (d.voteChanged) s.commitVote(d.wantLevel, true);
        CHECK(s.cur == 11);

        // Idle > 200 ms after dragHoldNs (600 ms) expires -> drops cleanly to L1 (255 MHz)
        now += 700 * MS;
        d = s.step(GpuDcvsSample{now, 700 * MS, 0, false, 4, false, 1, 11, 0, 600 * MS});
        s.commitVote(d.wantLevel, true);
        CHECK(s.cur == 1 && d.reason == 4);

        // Deadline boost at moderate load (24% < 40%, cur=1) targets tiered L9 (950 MHz) with reason=9 and stays L9
        now += 16 * MS;
        d = s.step(GpuDcvsSample{now, 16 * MS, 3840000ull, true, 4, true, 1, 11, 0, 600 * MS});
        CHECK(d.wantLevel == kDeadlineBoostLevel && d.reason == 9);
        s.commitVote(d.wantLevel, true);

        now += 16 * MS;
        d = s.step(GpuDcvsSample{now, 16 * MS, 3840000ull, true, 4, true, 1, 11, 0, 600 * MS});
        CHECK(d.wantLevel == kDeadlineBoostLevel);

        // Deadline boost at 45% stays at L9; at 72% busy escalates directly to L11
        now += 16 * MS;
        d = s.step(GpuDcvsSample{now, 16 * MS, 7200000ull, true, 4, true, 1, 11, 0, 600 * MS});
        CHECK(d.wantLevel == kDeadlineBoostLevel);

        now += 16 * MS;
        d = s.step(GpuDcvsSample{now, 16 * MS, 11520000ull, true, 4, true, 1, 11, 0, 600 * MS});
        CHECK(d.wantLevel == 11 && (d.reason == 1 || d.reason == 9));

        GpuDcvsState heavy{};
        heavy.resetTiming(now, 4);
        now += 16 * MS;
        d = heavy.step(GpuDcvsSample{now, 16 * MS, 14800000ull, true, 4, true, 1, 11, 0, 600 * MS});
        CHECK(d.wantLevel == 11 && d.reason == 1);
    }

    // 4. Thermal cap overrides touch/drag boost, and boostMs=0 disables touch boost
    {
        GpuDcvsState s{};
        uint64_t now = 20000 * MS;
        s.resetTiming(now, 0);
        auto d = s.step(GpuDcvsSample{now + 16 * MS, 16 * MS, 15 * MS, true, 1, true, 1, 11, 4, 450 * MS});
        CHECK(d.wantLevel == 4);

        CHECK(thermalLimit(11, 1) == 1);
        CHECK(thermalLimit(11, 0) == 11);
        CHECK(thermalLimit(3, 7) == 3);
        // Even a configured performance floor cannot defeat the emergency OPP.
        d = s.step(GpuDcvsSample{now + 32 * MS, 16 * MS, 15 * MS, true, 2, true, 8, 11, 1, 450 * MS, true});
        CHECK(d.wantLevel == 1 && d.effectiveCapLevel == 1);

        GpuDcvsState noBoost{};
        noBoost.resetTiming(now, 0);
        d = noBoost.step(GpuDcvsSample{now + 16 * MS, 16 * MS, 0, false, 5, false, 1, 11, 0, 0});
        CHECK(d.wantLevel == 1);
    }

    // 5. Frame-stream hold: single swap does NOT latch frame hold, sustained stream holds kFrameHoldLevel (L6 = 736 MHz)
    //    even at 14% busy with zero downclock votes, then drops cleanly after frameHoldNs + idleDropNs.
    {
        GpuDcvsState s{};
        uint64_t now = 30000 * MS;
        s.resetTiming(now, 0);
        s.idle = true;

        // Isolated single frame (no deadlineBoost): wake boost only (578 MHz = L4), must NOT latch frameHold
        now += 16 * MS;
        auto d = s.step(GpuDcvsSample{now, 16 * MS, 1600000ull, false, 0, false, 1, 11, 0, 1000 * MS, true});
        s.commitVote(d.wantLevel, true);
        CHECK(s.frameStreak == 1 && s.frameHoldEndNs == 0 && s.cur < kFrameHoldLevel);

        // Two consecutive display frames at ~14% busy -> latches 250 ms L6 (736 MHz) frame hold
        now += 16 * MS;
        d = s.step(GpuDcvsSample{now, 16 * MS, 2240000ull, false, 0, false, 1, 11, 0, 1000 * MS, true});
        CHECK(d.wantLevel == kFrameHoldLevel && d.reason == 9 && d.voteChanged);
        s.commitVote(d.wantLevel, true);
        CHECK(s.frameStreak == 2 && s.cur == kFrameHoldLevel);

        // Next 20 ticks (320 ms) of 14% busy + frameActivity: 0 downclock votes, pinned at L6
        for (int i = 0; i < 20; ++i) {
            now += 16 * MS;
            d = s.step(GpuDcvsSample{now, 16 * MS, 2240000ull, false, 0, false, 1, 11, 0, 1000 * MS, true});
            CHECK(!d.voteChanged && d.wantLevel == kFrameHoldLevel);
        }

        // Stop frames & go idle: stays above floor while frameHold active (<250 ms), then drops to L1 after >= 250 ms
        now += 100 * MS;
        d = s.step(GpuDcvsSample{now, 100 * MS, 0, false, 0, false, 1, 11, 0, 1000 * MS, false});
        CHECK(d.wantLevel == kFrameHoldLevel && !d.deepIdle);
        s.commitVote(d.wantLevel, true);

        now += 200 * MS; // total 300 ms idle > max(kFrameHoldNs=250ms, kIdleDropNs=200ms)
        d = s.step(GpuDcvsSample{now, 200 * MS, 0, false, 0, false, 1, 11, 0, 1000 * MS, false});
        CHECK(d.wantLevel == 1 && d.reason == 4);
        s.commitVote(d.wantLevel, true);
        CHECK(s.cur == 1);
        d = s.step(GpuDcvsSample{now + 16 * MS, 16 * MS, 0, false, 0, false, 1, 11, 0, 1000 * MS, false});
        CHECK(s.cur == 1 && s.idle && !d.voteChanged);

        // Thermal cap overrides frameHold; custom frameHoldLevel override works cleanly
        GpuDcvsState capped{};
        capped.resetTiming(now, 0);
        d = capped.step(GpuDcvsSample{now + 16 * MS, 16 * MS, 2240000ull, false, 0, true, 1, 11, 4, 1000 * MS, true});
        CHECK(d.wantLevel == 4);
        GpuDcvsState customHold{};
        customHold.resetTiming(now, 0);
        d = customHold.step(GpuDcvsSample{now + 16 * MS, 16 * MS, 0, false, 0, false, 1, 11, 0, 1000 * MS, true, 0, 0, kDisplayWakeDesktop, false, 8u});
        customHold.commitVote(d.wantLevel, true);
        d = customHold.step(GpuDcvsSample{now + 32 * MS, 16 * MS, 0, false, 0, false, 1, 11, 0, 1000 * MS, true, 0, 0, kDisplayWakeDesktop, false, 8u});
        CHECK(d.wantLevel == 8u);
    }

    // 6. Unlocked 120 Hz L11 turbo: 43%/50% stays L9, 2x >=70% (or >75% spike) enters L11,
    //    50% active holds L11, and <=40% x4 steps cleanly L11 -> L9.
    {
        GpuDcvsState s{};
        uint64_t now = 40000 * MS;
        s.resetTiming(now, 0);
        s.cur = kNominalTop;

        // Sustained 43% and 50% busy without touch/deadline stays at L9 (auto-drag no longer triggers L11)
        for (int i = 0; i < 4; ++i) {
            now += 16 * MS;
            auto d = s.step(GpuDcvsSample{now, 16 * MS, 6880000ull, true, 0, true, 1, 11, 0, 600 * MS});
            CHECK(!d.voteChanged && s.cur == kNominalTop && s.turboHighStreak == 0);
        }
        now += 16 * MS;
        auto d = s.step(GpuDcvsSample{now, 16 * MS, 8 * MS, true, 0, false, 1, 11, 0, 600 * MS});
        CHECK(!d.voteChanged && s.cur == kNominalTop && s.turboHighStreak == 0);

        // Single 72% busy tick stays at L9 (turboHighStreak == 1); second consecutive 72% tick enters L11
        now += 16 * MS;
        d = s.step(GpuDcvsSample{now, 16 * MS, 11520000ull, true, 0, false, 1, 11, 0, 600 * MS});
        CHECK(!d.voteChanged && s.turboHighStreak == 1 && s.cur == kNominalTop);

        now += 16 * MS;
        d = s.step(GpuDcvsSample{now, 16 * MS, 11520000ull, true, 0, false, 1, 11, 0, 600 * MS});
        CHECK(d.wantLevel == 11 && d.reason == 2 && s.turboHighStreak == 2);
        s.commitVote(d.wantLevel, true);
        CHECK(s.cur == 11 && s.hold == 1);

        // At cur=11, 50% busy (> 40%) holds in TURBO without mid-scroll L11->L9 oscillation
        for (int i = 0; i < 6; ++i) {
            now += 16 * MS;
            d = s.step(GpuDcvsSample{now, 16 * MS, 8 * MS, true, 0, false, 1, 11, 0, 600 * MS});
            CHECK(!d.voteChanged && s.cur == 11);
        }

        // At cur=11, sustained 35% busy (<= 40%) steps DIRECTLY L11 -> L9 on tick 4
        for (int i = 0; i < 3; ++i) {
            now += 16 * MS;
            d = s.step(GpuDcvsSample{now, 16 * MS, 5600000ull, true, 0, false, 1, 11, 0, 600 * MS});
            CHECK(!d.voteChanged && s.cur == 11);
        }
        now += 16 * MS;
        d = s.step(GpuDcvsSample{now, 16 * MS, 5600000ull, true, 0, false, 1, 11, 0, 600 * MS});
        CHECK(d.wantLevel == kNominalTop && d.reason == 3);
        s.commitVote(d.wantLevel, true);
        CHECK(s.cur == kNominalTop);

        // Single 72% spike without deadline stays at L9; single >75% (80%) spike enters L11 immediately
        now += 16 * MS;
        d = s.step(GpuDcvsSample{now, 16 * MS, 11520000ull, true, 0, false, 1, 11, 0, 600 * MS});
        CHECK(!d.voteChanged && s.cur == kNominalTop);
        now += 16 * MS;
        d = s.step(GpuDcvsSample{now, 16 * MS, 12800000ull, true, 0, false, 1, 11, 0, 600 * MS});
        CHECK(d.wantLevel == 11 && d.reason == 1);
    }

    // 7. Wave 35A: <12 ms sub-frame wakeups do not alias 25% load into L11 while keeping 0 ms L6/L9 response
    {
        GpuDcvsState s{};
        uint64_t now = 50000 * MS;
        s.resetTiming(now, 0);
        s.idle = true;

        // 1 ms touch wakeup from idle -> jumps immediately to tap boost L6 (0 ms latency), no L11
        now += 1 * MS;
        auto d = s.step(GpuDcvsSample{now, 1 * MS, 1 * MS, true, 1, false, 1, 11, 0, 600 * MS, true});
        CHECK(d.wantLevel == kTapBoostLevel && d.tapBoostStarted);
        s.commitVote(d.wantLevel, true);

        // Start drag (reports 2,3), closing the initial 12 ms window at 25% busy (3 ms / 12 ms)
        // so the steady 25% loop below starts on a clean utilization window boundary.
        now += 5 * MS;
        d = s.step(GpuDcvsSample{now, 5 * MS, 1 * MS, true, 2, false, 1, 11, 0, 600 * MS, true});
        if (d.voteChanged) s.commitVote(d.wantLevel, true);
        now += 6 * MS;
        d = s.step(GpuDcvsSample{now, 6 * MS, 1 * MS, true, 3, false, 1, 11, 0, 600 * MS, true});
        if (d.voteChanged) s.commitVote(d.wantLevel, true);
        CHECK(s.cur == kNominalTop && s.utilDtNs == 0);

        uint32_t touch = 4;
        for (int frame = 0; frame < 20; ++frame) {
            for (int sub = 0; sub < 4; ++sub) {
                now += 4 * MS;
                const uint64_t b = (sub == 0) ? (4 * MS) : 0ull;
                const bool dl = (sub == 0);
                if ((frame % 2) == 0 && sub == 0) ++touch;
                d = s.step(GpuDcvsSample{now, 4 * MS, b, b > 0, touch, dl, 1, 11, 0, 600 * MS, dl});
                if (d.voteChanged) s.commitVote(d.wantLevel, true);
                CHECK(s.cur <= kNominalTop && s.cur >= kNominalTop);
            }
        }
        CHECK(s.cur == kNominalTop);

        // Genuine 75% load over >=12 ms (12ms / 16ms) with deadline DOES promote to L11
        for (int frame = 0; frame < 2; ++frame) {
            const uint64_t dts[4] = {4 * MS, 4 * MS, 2 * MS, 6 * MS};
            const uint64_t busys[4] = {4 * MS, 4 * MS, 2 * MS, 2 * MS};
            for (int sub = 0; sub < 4; ++sub) {
                now += dts[sub];
                d = s.step(GpuDcvsSample{now, dts[sub], busys[sub], busys[sub] > 0, touch, true, 1, 11, 0, 600 * MS, sub == 0});
                if (d.voteChanged) s.commitVote(d.wantLevel, true);
            }
        }
        CHECK(s.cur == 11);
    }

    // 8. Sparse light 16.8 fps pulse (37.5% for 16 ms + 3x 16 ms idle = 64 ms/frame) stays at L9,
    //    while sustained 2-frame 50% drag escalates to L11 and drops back to L9 after 250 ms hold + 4 ticks <= 32%
    {
        GpuDcvsState s{};
        uint64_t now = 70000 * MS;
        s.resetTiming(now, 0);
        uint32_t touch = 1;
        // Engage drag -> L9
        for (int i = 0; i < 3; ++i) {
            now += 16 * MS;
            auto d = s.step(GpuDcvsSample{now, 16 * MS, 2 * MS, true, ++touch, false, 1, 11, 0, 600 * MS, true});
            if (d.voteChanged) s.commitVote(d.wantLevel, true);
        }
        CHECK(s.cur == kNominalTop);

        for (int cycle = 0; cycle < 20; ++cycle) {
            for (int tick = 0; tick < 4; ++tick) {
                now += 16 * MS;
                const uint64_t b = (tick == 0) ? (6 * MS) : 0ull; // 37.5% pulse once every 64 ms
                const bool dl = (tick == 0);
                if (tick == 0) ++touch;
                auto d = s.step(GpuDcvsSample{now, 16 * MS, b, b > 0, touch, dl, 1, 11, 0, 600 * MS, dl});
                if (d.voteChanged) s.commitVote(d.wantLevel, true);
                CHECK(s.cur == kNominalTop);
            }
        }

        // Sustained 2-frame 72% drag DOES escalate cleanly to L11, then drops back to L9 after 250 ms hold + 4 ticks <= 40%
        for (int i = 0; i < 2; ++i) {
            now += 16 * MS;
            auto d = s.step(GpuDcvsSample{now, 16 * MS, 11520000ull, true, touch, true, 1, 11, 0, 600 * MS, true});
            if (d.voteChanged) s.commitVote(d.wantLevel, true);
        }
        CHECK(s.cur == 11);

        now += 255 * MS;
        for (int i = 0; i < 4; ++i) {
            now += 16 * MS;
            auto d = s.step(GpuDcvsSample{now, 16 * MS, 2 * MS, true, ++touch, false, 1, 11, 0, 600 * MS, false});
            if (d.voteChanged) s.commitVote(d.wantLevel, true);
        }
        CHECK(s.cur == kNominalTop);
    }

    // 9. Multi-slot ceiling arbitration (slot 0 thermal, slot 1 power, slot 2 external):
    //    lowest nonzero slot wins, and clearing one slot never clobbers another.
    {
        GpuCeilingSlots c{};
        CHECK(c.effective(11u) == 11u);
        c.set(kCeilingSlotPowerMode, 8u);
        CHECK(c.effective(11u) == 8u);
        c.set(kCeilingSlotThermal, 5u);
        CHECK(c.effective(11u) == 5u);
        c.clear(kCeilingSlotThermal);
        CHECK(c.effective(11u) == 8u);  // power cap preserved!
        c.set(kCeilingSlotExternal, 4u);
        CHECK(c.effective(11u) == 4u);

        GpuDcvsState s{};
        uint64_t now = 80000 * MS;
        s.resetTiming(now, 0);
        // thermalCap=9, powerCap=6, extCap=0 -> effectiveCap=6 overrides L9 drag/deadline boost.
        auto d = s.step(GpuDcvsSample{now + 16 * MS, 16 * MS, 4 * MS, true, 1, true, 1, 11, 9, 600 * MS, true, 6, 0, kDisplayWakeDesktop, false});
        CHECK(d.effectiveCapLevel == 6u && d.wantLevel == 6u);
    }

    // 10. Tri-state displayWakeMode:
    //     - kDisplayWakeOff: frameActivity / deadlineBoost do NOT force L9.
    //     - kDisplayWakeDesktop: normal desktop 120 Hz holds L9, sustained heavy 3D (>=60% x6) suppresses display-wake.
    //     - kDisplayWakeAlways: honors deadlineBoost even when activeGpuRender=true.
    {
        GpuDcvsState off{};
        uint64_t now = 90000 * MS;
        off.resetTiming(now, 0);
        for (int i = 0; i < 3; ++i) {
            now += 16 * MS;
            auto d = off.step(GpuDcvsSample{now, 16 * MS, 2240000ull, false, 0, true, 1, 11, 0, 600 * MS, true, 0, 0, kDisplayWakeOff, false});
            CHECK(d.displayWakeSuppressed && d.wantLevel < kFrameHoldLevel);
            if (d.voteChanged) off.commitVote(d.wantLevel, true);
        }

        GpuDcvsState desk{};
        desk.resetTiming(now, 0);
        // Heavy 3D (>=60% busy over 6+ windows without touch) engages suppression:
        for (int i = 0; i < 6; ++i) {
            now += 16 * MS;
            auto d = desk.step(GpuDcvsSample{now, 16 * MS, 11 * MS, true, 0, false, 1, 11, 0, 600 * MS, false, 0, 0, kDisplayWakeDesktop, false});
            if (d.voteChanged) desk.commitVote(d.wantLevel, true);
        }
        CHECK(desk.heavyRenderStreak >= 6u);
        now += 16 * MS;
        auto dHeavy = desk.step(GpuDcvsSample{now, 16 * MS, 10 * MS, true, 0, true, 1, 11, 0, 600 * MS, true, 0, 0, kDisplayWakeDesktop, false});
        CHECK(dHeavy.displayWakeSuppressed);

        GpuDcvsState always{};
        always.resetTiming(now, 0);
        auto dAlways = always.step(GpuDcvsSample{now + 16 * MS, 16 * MS, 0, false, 0, true, 1, 11, 0, 600 * MS, true, 0, 0, kDisplayWakeAlways, true});
        CHECK(!dAlways.displayWakeSuppressed && dAlways.wantLevel == kDeadlineBoostLevel);
    }

    // 11. pollIntervalMs: 16 ms active/trace, 100 ms shallowIdle, 250 ms deepIdle.
    {
        CHECK(pollIntervalMs(true, true, true, false) == 16u);
        CHECK(pollIntervalMs(false, false, false, false) == 16u);
        CHECK(pollIntervalMs(false, true, false, false) == 100u);
        CHECK(pollIntervalMs(false, true, true, false) == 250u);
        CHECK(pollIntervalMs(false, true, true, true) == 16u);
    }

    // 12. Scaled turbo exit hysteresis: with turboBusyPct=30, exit threshold drops to 20%
    //     so 35% busy never bounces L11 -> L9, while 4x 15% windows still step down cleanly.
    {
        GpuDcvsState s{};
        uint64_t now = 100000 * MS;
        s.resetTiming(now, 0);
        auto makeSample = [&](uint64_t dt, uint64_t busy) {
            GpuDcvsSample x{};
            x.nowNs = now;
            x.dtNs = dt;
            x.busyNs = busy;
            x.ringBusy = busy > 0;
            x.top = 11;
            x.turboBusyPct = 30u;
            return x;
        };
        for (int i = 0; i < 2; ++i) {
            now += 16 * MS;
            auto d = s.step(makeSample(16 * MS, 6 * MS)); // 37.5% -> enters L11
            if (d.voteChanged) s.commitVote(d.wantLevel, true);
        }
        CHECK(s.cur == 11u);
        for (int i = 0; i < 8; ++i) {
            now += 16 * MS;
            auto d = s.step(makeSample(16 * MS, 5600000ull)); // 35%: stays at L11 (must not bounce)
            if (d.voteChanged) s.commitVote(d.wantLevel, true);
            CHECK(s.cur == 11u);
        }
        for (int i = 0; i < 4; ++i) {
            now += 16 * MS;
            auto d = s.step(makeSample(16 * MS, 2400000ull)); // 15% <= 20% exit: steps down to L9
            if (d.voteChanged) s.commitVote(d.wantLevel, true);
        }
        CHECK(s.cur == kNominalTop);
    }

    // V1 gpu-frame-dcvs: deadline-aware GPU floor sharing Idea #1 telemetry + thermal dominance.
    {
        // Formula: 4 ms work at 684 MHz with 2.5 ms left -> ~1095 MHz -> L11 (1100 MHz).
        CHECK(computeGpuFrameDeadlineLevel(2500000ull, 4000000ull, 684u, 0u, 5u, 1u, 11u, 11u) == 11u);
        // Thermal cap strictly dominates formula output and backlog bumps.
        CHECK(computeGpuFrameDeadlineLevel(2500000ull, 4000000ull, 684u, 0u, 5u, 1u, 11u, 7u) == 7u);
        CHECK(computeGpuFrameDeadlineLevel(0ull, 4000000ull, 684u, 3u, 5u, 1u, 11u, 6u) == 6u);
        // Queue backlog >= 2 bumps curLevel+1 immediately.
        CHECK(computeGpuFrameDeadlineLevel(8000000ull, 1000000ull, 684u, 2u, 5u, 1u, 11u, 11u) == 6u);

        // Default OFF parity: deadline hint is ignored when frameDcvsEnabled == false.
        GpuDcvsState s{};
        s.cur = 3u;
        uint64_t now = 20000 * MS;
        s.resetTiming(now, 0);
        GpuDcvsSample off{};
        off.nowNs = now + 16 * MS;
        off.dtNs = 16 * MS;
        off.busyNs = 1 * MS;
        off.ringBusy = true;
        off.floor = 1u;
        off.top = 11u;
        off.frameDcvsEnabled = false;
        off.hasDeadlineHint = true;
        off.wiRemainingNs = 1 * MS;
        off.wiWorkEstNs = 6 * MS;
        off.queueDepth = 3u;
        auto dOff = s.step(off);
        CHECK(!dOff.frameDcvsHit && dOff.frameDcvsFloorLevel == 0u);

        // Enabled: tight deadline bumps immediately and thermal cap still dominates.
        GpuDcvsSample on = off;
        on.frameDcvsEnabled = true;
        auto dOn = s.step(on);
        CHECK(dOn.frameDcvsHit && dOn.wantLevel >= 4u);
        on.thermalCapLevel = 2u;
        auto dTherm = s.step(on);
        CHECK(dTherm.wantLevel <= 2u);

        // 4 consecutive slack frames step down 1 level.
        GpuDcvsState sl{};
        sl.cur = 8u;
        sl.resetTiming(now, 0);
        for (int i = 0; i < 4; ++i) {
            now += 16 * MS;
            GpuDcvsSample x{};
            x.nowNs = now;
            x.dtNs = 16 * MS;
            x.busyNs = 3 * MS;
            x.ringBusy = true;
            x.floor = 1u;
            x.top = 11u;
            x.frameDcvsEnabled = true;
            x.hasDeadlineHint = true;
            x.wiRemainingNs = 12 * MS;
            x.wiWorkEstNs = 2 * MS; // 16.7% <= 85% slack
            auto d = sl.step(x);
            if (i < 3) CHECK(d.wantLevel == 8u);
            else CHECK(d.wantLevel == 7u && d.reason == 3u);
        }
    }

    // W34-C promoted runtime defaults: turboBusyPct=30 + frameDcvsEnabled=true
    // ramp on sustained drag, then drop cleanly to idle + deepIdle (gx-off preserved).
    {
        GpuDcvsState s{};
        uint64_t now = 120000 * MS;
        s.resetTiming(now, 0);
        uint32_t touch = 1;
        for (int i = 0; i < 3; ++i) {
            now += 16 * MS;
            GpuDcvsSample x{};
            x.nowNs = now; x.dtNs = 16 * MS; x.busyNs = 6 * MS; x.ringBusy = true;
            x.touchCount = ++touch; x.deadlineBoost = true; x.top = 11u;
            x.turboBusyPct = 30u; x.frameDcvsEnabled = true;
            auto d = s.step(x);
            if (d.voteChanged) s.commitVote(d.wantLevel, true);
        }
        CHECK(s.cur == 11u);
        // Stop input/work and go idle: frame-dcvs stays dormant without deadline/backlog,
        // and DCVS still reaches floor + deepIdle so gx-off is preserved.
        now += 700 * MS;
        GpuDcvsSample idleS{};
        idleS.nowNs = now; idleS.dtNs = 700 * MS; idleS.busyNs = 0; idleS.ringBusy = false;
        idleS.touchCount = touch; idleS.top = 11u;
        idleS.turboBusyPct = 30u; idleS.frameDcvsEnabled = true;
        auto di = s.step(idleS);
        CHECK(di.wantLevel == 1u && di.reason == 4u);
        s.commitVote(di.wantLevel, true);
        now += 1100 * MS;
        idleS.nowNs = now; idleS.dtNs = 1100 * MS;
        auto dd = s.step(idleS);
        CHECK(dd.idle && dd.deepIdle && dd.wantLevel == 1u);
    }

    // V1 gpu-submit-pack: logical CB coalescing & boundary classifier.
    {
        using namespace muyu_gpu_submit_pack;
        SubmitPackTracker tr{};
        CHECK(tr.observe(10u, 4u, 0u) == SubmitPackBoundary::QueueChange);          // physical #1
        CHECK(tr.observe(10u, 6u, 0u) == SubmitPackBoundary::Packable);             // packed
        CHECK(tr.observe(10u, 10u, 0u) == SubmitPackBoundary::Packable);            // packed
        CHECK(tr.observe(11u, 2u, 0u) == SubmitPackBoundary::QueueChange);          // physical #2
        CHECK(tr.observe(11u, 2u, 99u) == SubmitPackBoundary::WaitFence);           // physical #3
        CHECK(tr.observe(11u, 2u, 0u, true) == SubmitPackBoundary::Readback);       // physical #4 (closes)
        CHECK(tr.observe(11u, 2u, 0u) == SubmitPackBoundary::QueueChange);          // physical #5
        CHECK(tr.observe(11u, 2u, 0u, false, true) == SubmitPackBoundary::Present); // physical #6 (closes)
        CHECK(tr.observe(11u, 2u, 0u) == SubmitPackBoundary::QueueChange);          // physical #7
        CHECK(tr.observe(11u, 127u, 0u) == SubmitPackBoundary::Capacity);           // physical #8 (2+127 > 128)
        CHECK(tr.observe(11u, 1u, 0u, false, false, true) == SubmitPackBoundary::ExplicitFlush); // physical #9
        CHECK(tr.observe(11u, 1u, 0u, false, false, false, true) == SubmitPackBoundary::Error);  // physical #10
        CHECK(tr.logicalSubmits == 12u);
        CHECK(tr.physicalSubmits == 10u);
        CHECK(tr.packableCount == 2u);
        CHECK(tr.reductionPermille() == 166u); // (12 - 10) * 1000 / 12 = 166
        tr.reset();
        CHECK(tr.logicalSubmits == 0u && tr.reductionPermille() == 0u);
    }

    // W35-A: frame-DCVS slack down-step must NOT undercut GPU clock during active drag or frame hold.
    {
        GpuDcvsState dg{};
        uint64_t now = 150000 * MS;
        dg.resetTiming(now, 0u);
        dg.cur = 8u;
        // Prime touchStreak >= 3 to enter active sustained drag, then confirm slack frames never step down.
        uint32_t touch = 0u;
        for (int i = 0; i < 2; ++i) {
            now += 16 * MS;
            GpuDcvsSample p{};
            p.nowNs = now;
            p.dtNs = 16 * MS;
            p.busyNs = 3 * MS;
            p.ringBusy = true;
            p.touchCount = ++touch;
            p.floor = 1u;
            p.top = 11u;
            p.dragHoldNs = 500 * MS;
            (void)dg.step(p);
        }
        for (int i = 0; i < 6; ++i) {
            now += 16 * MS;
            GpuDcvsSample x{};
            x.nowNs = now;
            x.dtNs = 16 * MS;
            x.busyNs = 3 * MS;
            x.ringBusy = true;
            x.touchCount = ++touch;
            x.floor = 1u;
            x.top = 11u;
            x.dragHoldNs = 500 * MS;
            x.frameDcvsEnabled = true;
            x.hasDeadlineHint = true;
            x.wiRemainingNs = 12 * MS;
            x.wiWorkEstNs = 2 * MS; // slack
            auto d = dg.step(x);
            CHECK(d.wantLevel >= 8u);
            CHECK(dg.frameSlackStreak == 0u);
        }
        // Frame-hold guard: deadlineBoost / frameActivity sets frameHoldEndNs; slack frames must not step down.
        GpuDcvsState fh{};
        now = 160000 * MS;
        fh.resetTiming(now, 0u);
        fh.cur = 8u;
        for (int i = 0; i < 6; ++i) {
            now += 16 * MS;
            GpuDcvsSample x{};
            x.nowNs = now;
            x.dtNs = 16 * MS;
            x.busyNs = 3 * MS;
            x.ringBusy = true;
            x.floor = 1u;
            x.top = 11u;
            x.deadlineBoost = true;
            x.frameActivity = true;
            x.frameDcvsEnabled = true;
            x.hasDeadlineHint = true;
            x.wiRemainingNs = 12 * MS;
            x.wiWorkEstNs = 2 * MS; // slack
            auto d = fh.step(x);
            CHECK(d.wantLevel >= 8u);
            CHECK(fh.frameSlackStreak == 0u);
        }
    }

    // Z72-C: Active 3D/Compute burst 1100 MHz GPU floor under Performance profile:
    //   - Boot-arg & profile resolution (Performance -> L11, Balanced/Battery -> off, override & kill switch).
    //   - Immediate L11 (1100 MHz) jump on short 1-4 ms WebGL2/WebGPU burst (zero 16 ms window lag).
    //   - Stays pinned at L11 across sparse bursty frames within 120 ms hold; ignores sub-0.5% XO noise.
    //   - Decays cleanly back to L1 (255 MHz) -> idle -> deepIdle once hold + idleDrop expire.
    //   - Thermal cap, power cap, and maxLevel strictly dominate active floor.
    {
        CHECK(resolveActiveFloorLevel(true, false, 0u, 11u) == 11u);   // Performance profile -> L11
        CHECK(resolveActiveFloorLevel(false, false, 0u, 11u) == 0u);   // Balanced/Battery -> off
        CHECK(resolveActiveFloorLevel(true, true, 0u, 11u) == 0u);     // explicit kill switch = 0
        CHECK(resolveActiveFloorLevel(false, true, 1u, 11u) == 11u);   // explicit 1 -> top (L11)
        CHECK(resolveActiveFloorLevel(false, true, 1u, 9u) == 9u);     // clamped to maxLevel=9
        CHECK(resolveActiveFloorLevel(false, true, 8u, 11u) == 8u);    // explicit OPP level 8
        CHECK(resolveActiveFloorLevel(false, true, 15u, 10u) == 10u);  // clamped to maxLevel=10

        GpuDcvsState s{};
        uint64_t now = 200000 * MS;
        s.resetTiming(now, 0u);
        s.idle = true;

        // Sub-0.5% XO noise at idle does NOT trigger active floor.
        now += 16 * MS;
        GpuDcvsSample noise{};
        noise.nowNs = now; noise.dtNs = 16 * MS; noise.busyNs = 40000ull; // 0.25% noise
        noise.floor = 1u; noise.top = 11u; noise.activeFloorLevel = 11u; noise.activeHoldNs = 120 * MS;
        auto dn = s.step(noise);
        CHECK(!dn.active && !dn.activeFloorHeld && dn.wantLevel == 1u);

        // Short 2 ms bursty WebGL2/WebGPU shader work -> immediate L11 (1100 MHz) on tick 1 (<12 ms window)!
        now += 4 * MS;
        GpuDcvsSample burst{};
        burst.nowNs = now; burst.dtNs = 4 * MS; burst.busyNs = 2 * MS; burst.ringBusy = true;
        burst.floor = 1u; burst.top = 11u; burst.activeFloorLevel = 11u; burst.activeHoldNs = 120 * MS;
        auto db = s.step(burst);
        CHECK(db.active && db.activeFloorHeld && db.wantLevel == 11u && db.voteChanged);
        s.commitVote(db.wantLevel, true);
        CHECK(s.cur == 11u && !s.idle);

        // Bursty 20% busy compute/3D dispatches every 32 ms stay pinned at L11 (never drop to L2-L9).
        for (int i = 0; i < 6; ++i) {
            now += 16 * MS;
            GpuDcvsSample gap{};
            gap.nowNs = now; gap.dtNs = 16 * MS; gap.busyNs = 0ull; gap.ringBusy = false;
            gap.floor = 1u; gap.top = 11u; gap.activeFloorLevel = 11u; gap.activeHoldNs = 120 * MS;
            auto dg = s.step(gap);
            CHECK(dg.activeFloorHeld && dg.wantLevel == 11u && !dg.voteChanged);

            now += 16 * MS;
            GpuDcvsSample pulse{};
            pulse.nowNs = now; pulse.dtNs = 16 * MS; pulse.busyNs = 3200000ull; pulse.ringBusy = true;
            pulse.floor = 1u; pulse.top = 11u; pulse.activeFloorLevel = 11u; pulse.activeHoldNs = 120 * MS;
            auto dp = s.step(pulse);
            CHECK(dp.activeFloorHeld && dp.wantLevel == 11u && !dp.voteChanged);
        }

        // Thermal cap (e.g. L5 = 684 MHz) strictly overrides L11 active floor; maxLevel also bounds it.
        now += 16 * MS;
        GpuDcvsSample hot{};
        hot.nowNs = now; hot.dtNs = 16 * MS; hot.busyNs = 8 * MS; hot.ringBusy = true;
        hot.floor = 1u; hot.top = 11u; hot.thermalCapLevel = 5u;
        hot.activeFloorLevel = 11u; hot.activeHoldNs = 120 * MS;
        auto dh = s.step(hot);
        CHECK(dh.activeFloorHeld && dh.wantLevel == 5u && dh.effectiveCapLevel == 5u);
        hot.thermalCapLevel = 0u;
        hot.top = 9u;
        auto dmax = s.step(hot);
        CHECK(dmax.wantLevel == 9u);

        // True idle after burst stops: holds during 120 ms window, then decays cleanly to L1 (255 MHz) -> deepIdle.
        now += 80 * MS;
        GpuDcvsSample tail{};
        tail.nowNs = now; tail.dtNs = 80 * MS; tail.busyNs = 0ull; tail.ringBusy = false;
        tail.floor = 1u; tail.top = 11u; tail.activeFloorLevel = 11u; tail.activeHoldNs = 120 * MS;
        auto dt1 = s.step(tail);
        CHECK(dt1.activeFloorHeld && dt1.wantLevel == 11u && !dt1.deepIdle);

        now += 150 * MS; // total 230 ms idle > max(120 ms hold, 200 ms kIdleDropNs)
        tail.nowNs = now; tail.dtNs = 150 * MS;
        auto dt2 = s.step(tail);
        CHECK(!dt2.activeFloorHeld && dt2.wantLevel == 1u && dt2.reason == 4u);
        s.commitVote(dt2.wantLevel, true);
        CHECK(s.cur == 1u);

        now += 1050 * MS;
        tail.nowNs = now; tail.dtNs = 1050 * MS;
        auto dt3 = s.step(tail);
        CHECK(dt3.idle && dt3.deepIdle && dt3.wantLevel == 1u);

        // Balanced/Battery parity (activeFloorLevel == 0): 4 ms burst does NOT jump to L11.
        GpuDcvsState bal{};
        bal.resetTiming(now, 0u);
        bal.idle = true;
        GpuDcvsSample bBurst = burst;
        bBurst.nowNs = now + 4 * MS;
        bBurst.activeFloorLevel = 0u;
        auto dbal = bal.step(bBurst);
        CHECK(!dbal.activeFloorHeld && dbal.wantLevel < 11u);
    }

    // Z77: Hot-CPU (cpuThermalStage >= 1) activeFloorLevel=11 gating:
    //   - Suppresses light UI compositor frames (busy < 45%, queueDepth < 2) from spiking to 1100 MHz
    //     while all 8 CPU cores are hot (>= 94 C), and immediately drops any prior light-UI latch.
    //   - Still lets real GPU compute/3D load (busy >= 45% OR queueDepth >= 2) engage 1100 MHz
    //     (bounded by smooth Performance thermal caps L10=1000 / L8=900 / L1=255).
    {
        GpuDcvsState s{};
        uint64_t now = 300000 * MS;
        s.resetTiming(now, 0u);
        s.idle = true;

        // 1. Hot CPU (cpuStage=1) + light UI progress-bar frames (10%, 14%, 44%, queueDepth <= 1):
        //    MUST NOT engage activeFloor=11 or spike to L11 (1100 MHz)!
        const uint64_t lightBusys[3] = {1600000ull /* 10% */, 2240000ull /* 14% */, 7040000ull /* 44% */};
        for (int i = 0; i < 3; ++i) {
            now += 16 * MS;
            GpuDcvsSample ui{};
            ui.nowNs = now; ui.dtNs = 16 * MS; ui.busyNs = lightBusys[i];
            ui.ringBusy = true; ui.queueDepth = 1u;
            ui.floor = 1u; ui.top = 11u;
            ui.activeFloorLevel = 11u; ui.activeHoldNs = 120 * MS;
            ui.cpuThermalStage = 1u;
            auto d = s.step(ui);
            CHECK(!d.activeFloorHeld && d.wantLevel < 11u);
            if (d.voteChanged) s.commitVote(d.wantLevel, true);
        }

        // 2. Prior light-UI latch taken while CPU was cool (cpuStage=0) is immediately dropped
        //    when cpuStage transitions 0 -> 1 on a light UI frame.
        GpuDcvsState trans{};
        trans.resetTiming(now, 0u);
        now += 16 * MS;
        GpuDcvsSample coolUi{};
        coolUi.nowNs = now; coolUi.dtNs = 16 * MS; coolUi.busyNs = 1600000ull; // 10%
        coolUi.ringBusy = true; coolUi.queueDepth = 1u;
        coolUi.floor = 1u; coolUi.top = 11u;
        coolUi.activeFloorLevel = 11u; coolUi.activeHoldNs = 120 * MS;
        coolUi.cpuThermalStage = 0u;
        auto dCool = trans.step(coolUi);
        CHECK(dCool.activeFloorHeld && dCool.wantLevel == 11u);
        trans.commitVote(dCool.wantLevel, true);

        now += 16 * MS;
        GpuDcvsSample hotUi = coolUi;
        hotUi.nowNs = now;
        hotUi.cpuThermalStage = 1u;
        auto dHotDrop = trans.step(hotUi);
        CHECK(!dHotDrop.activeFloorHeld);

        // 3. Hot CPU (cpuStage=2) + real GPU compute/3D load (busy = 45% on closed window) -> hits L11!
        GpuDcvsState heavyBusy{};
        heavyBusy.resetTiming(now, 0u);
        now += 16 * MS;
        GpuDcvsSample shader{};
        shader.nowNs = now; shader.dtNs = 16 * MS; shader.busyNs = 7200000ull; // exact 45%
        shader.ringBusy = true; shader.queueDepth = 1u;
        shader.floor = 1u; shader.top = 11u;
        shader.activeFloorLevel = 11u; shader.activeHoldNs = 120 * MS;
        shader.cpuThermalStage = 2u;
        auto dShader = heavyBusy.step(shader);
        CHECK(dShader.activeFloorHeld && dShader.wantLevel == 11u);
        heavyBusy.commitVote(dShader.wantLevel, true);

        // Smooth Performance GPU thermal caps (L10=1000 MHz, L7=835 MHz NOM_L1, L1=255 MHz) bound L11
        // immediately even on a short 2 ms mid-window thermal wakeup (without waiting for 12 ms util window).
        now += 2 * MS;
        shader.nowNs = now; shader.dtNs = 2 * MS; shader.busyNs = 2 * MS;
        shader.thermalCapLevel = 10u;
        auto dCap10 = heavyBusy.step(shader);
        CHECK(dCap10.wantLevel == 10u && dCap10.voteChanged);
        heavyBusy.commitVote(dCap10.wantLevel, true);
        now += 2 * MS;
        shader.nowNs = now; shader.thermalCapLevel = 7u;
        auto dCap7 = heavyBusy.step(shader);
        CHECK(dCap7.wantLevel == 7u && dCap7.voteChanged);
        heavyBusy.commitVote(dCap7.wantLevel, true);
        now += 2 * MS;
        shader.nowNs = now; shader.thermalCapLevel = 1u;
        auto dCap1 = heavyBusy.step(shader);
        CHECK(dCap1.wantLevel == 1u && dCap1.voteChanged);
        heavyBusy.commitVote(dCap1.wantLevel, true);
        // Steady cap with no change produces voteChanged == false (zero HFI/RPMh spam).
        now += 2 * MS;
        shader.nowNs = now;
        CHECK(!heavyBusy.step(shader).voteChanged);

        // 4. Hot CPU (cpuStage=2) + queued 3D/compute work (queueDepth >= 2) engages L11 immediately
        //    even on a short 2 ms tick before the 12 ms utilization window closes!
        GpuDcvsState heavyQueue{};
        heavyQueue.resetTiming(now, 0u);
        heavyQueue.idle = true;
        now += 2 * MS;
        GpuDcvsSample qBurst{};
        qBurst.nowNs = now; qBurst.dtNs = 2 * MS; qBurst.busyNs = 500000ull;
        qBurst.ringBusy = true; qBurst.queueDepth = 2u;
        qBurst.floor = 1u; qBurst.top = 11u;
        qBurst.activeFloorLevel = 11u; qBurst.activeHoldNs = 120 * MS;
        qBurst.cpuThermalStage = 2u;
        auto dQueue = heavyQueue.step(qBurst);
        CHECK(dQueue.activeFloorHeld && dQueue.wantLevel == 11u);
    }

    if (gFails) {
        std::fprintf(stderr, "muyu_gpu_dcvs_host: %d failure(s)\n", gFails);
        return 1;
    }
    std::printf("muyu_gpu_dcvs_host: ALL PASSED\n");
    return 0;
}
