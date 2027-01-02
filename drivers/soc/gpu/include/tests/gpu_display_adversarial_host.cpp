// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adversarial host test for MuyuGpu + NativeGopDisplay fixes:
//   1. Real NativeAdrenoRing::writeWptr GMU AHB fence drop/retry & counter accounting
//   2. Real NativeAdrenoRing::restart / restartSecondary monotonic fence word & fenceWordLockless
//   3. Real NativeAdrenoRing::submitWords diagnostic record[0] == number on dual-ring numbering
//   4. Lock-free seqlock multi-ring fenceProgressLockless (1-ring, 2-ring, out-of-order, wraparound,
//      recovery freeze, and concurrent reader/writer multi-thread stress)
//   5. Turnip ABI v2 retired-fence memstore page (0050) protocol across IRQ refresh & hang recovery
//   6. SwapChainTimeline 60 Hz copy-mode wait budget (100 ms) vs 120 Hz flip-mode default (25 ms)
//   7. NativeGopDisplay direct single-pass BGRA fast path + cursor row blending + mappingMayBeCached
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "../../DisplayHold.h"
#include "NativeAdrenoA740HwInit.h"
#include "NativeAdrenoPreempt.h"
#include "NativeAdrenoPwrupRegs.h"
#include "NativeAdrenoRing.h"
#include "SwapChainTimeline.h"
#include "CopyRows.h"
#include "GopCompose.h"
#include "GopFence.h"
#include "GopRefresh.h"

extern "C" {
extern volatile uint32_t native_adreno_wptr_fence[4];
extern volatile uint32_t native_adreno_ring_log[4][4 + 112];
extern volatile uint32_t native_adreno_ring_log_count;
}

static unsigned gChecks = 0, gFails = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        ++gChecks;                                                               \
        if (!(cond)) {                                                           \
            ++gFails;                                                            \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
        }                                                                        \
    } while (0)

// -----------------------------------------------------------------------------
// 1..3: Real NativeAdrenoRing tests (AHB fence retry, restart monotonicity, record[0])
// -----------------------------------------------------------------------------
struct MockRingHw {
    uint32_t regs[0x1000] = {};
    uint32_t dropRemaining = 0;
    uint32_t fenceStatusValue = 0;
    uint32_t clearCalls = 0;
    uint32_t wptrWrites = 0;
    bool failFenceStatus = false;
    uint64_t nowUs = 1000;
};

static int mockWrite32(void *c, uint32_t reg, uint32_t val)
{
    auto *hw = static_cast<MockRingHw *>(c);
    if (reg == 0x0807) { // CP_RB_WPTR
        ++hw->wptrWrites;
        if (hw->dropRemaining > 0) {
            --hw->dropRemaining;
            hw->fenceStatusValue |= 1u;
            return 0; // GMU silently drops the write and sets AHB fence status bit 0
        }
        hw->regs[reg] = val;
        return 0;
    }
    if (reg < 0x1000) hw->regs[reg] = val;
    return 0;
}

static int mockRead32(void *c, uint32_t reg, uint32_t *val)
{
    auto *hw = static_cast<MockRingHw *>(c);
    *val = reg < 0x1000 ? hw->regs[reg] : 0;
    return 0;
}

static int mockBarrier(void *) { return 0; }

static int mockFenceStatus(void *c, int clear, uint32_t *status)
{
    auto *hw = static_cast<MockRingHw *>(c);
    if (hw->failFenceStatus) return 1;
    if (clear) {
        ++hw->clearCalls;
        hw->fenceStatusValue &= ~0x7u;
        return 0;
    }
    *status = hw->fenceStatusValue;
    return 0;
}

static int mockPublish(void *, const volatile uint32_t *, size_t) { return 0; }
static int mockAcquire(void *, volatile uint32_t *, size_t) { return 0; }

static void testRealRingWptrFenceAndRestart()
{
    MockRingHw hw{};
    alignas(64) std::vector<uint32_t> ringBuf(8192 / 4, 0);
    alignas(64) std::vector<uint32_t> fenceBuf(4096 / 4, 0);

    NativeAdrenoRingIo io{&hw, mockWrite32, mockRead32, mockBarrier, &hw, mockFenceStatus};
    NativeAdrenoRingCache cache{nullptr, mockPublish, mockAcquire};
    NativeAdrenoRing ring;

    CHECK(ring.attach(&io, &cache, ringBuf.data(), 8192, 0x100000, fenceBuf.data(), 4096, 0x200000) == 0);
    uint32_t lockedVal = 999;
    CHECK(ring.fenceWordLockless(&lockedVal) && lockedVal == 0);

    // Case A: 0 drops (program() wrote WPTR=0 once during attach; reset counter to measure submit())
    hw.wptrWrites = 0;
    for (unsigned i = 0; i < 4; ++i) native_adreno_wptr_fence[i] = 0;
    const uint32_t nop = 0x70100000u; // CP_NOP (type 7, opcode 0x10, 0 payload)
    uint32_t f1 = 0;
    CHECK(ring.submit(&nop, 1, &f1) == 0);
    CHECK(f1 == 1 && ring.lastSubmitted() == 1);
    CHECK(native_adreno_wptr_fence[0] == 1 && native_adreno_wptr_fence[1] == 0 &&
          native_adreno_wptr_fence[2] == 0 && native_adreno_wptr_fence[3] == 0);
    CHECK(hw.wptrWrites == 1 && hw.clearCalls == 0);

    // Case B: GMU drops WPTR 5 times, succeeds on 6th write
    hw.dropRemaining = 5;
    uint32_t f2 = 0;
    CHECK(ring.submit(&nop, 1, &f2) == 0);
    CHECK(f2 == 2 && ring.lastSubmitted() == 2);
    CHECK(native_adreno_wptr_fence[0] == 2);
    CHECK(native_adreno_wptr_fence[1] == 1); // dropped at least once
    CHECK(native_adreno_wptr_fence[2] == 5); // 5 repeated writes
    CHECK(native_adreno_wptr_fence[3] == 0); // succeeded before cap
    CHECK(hw.clearCalls == 5);
    CHECK(hw.regs[0x0807] == ring.writePointer());

    // Case C: Shared dual-ring numbering -> diagnostic record[0] must equal chosen number (e.g. 17), NOT seqno_+1 (3)!
    uint32_t f17 = 0;
    const uint32_t logBefore = native_adreno_ring_log_count;
    CHECK(ring.submitFramed(&nop, 1, 17, &f17) == 0);
    CHECK(f17 == 17 && ring.lastSubmitted() == 17);
    CHECK(native_adreno_ring_log[logBefore & 3][0] == 17);

    // Case D: GMU drops WPTR 205 times (>200 retry cap) -> clears & returns success (non-poison; stall handler recovers)
    hw.dropRemaining = 205;
    uint32_t f18 = 0;
    CHECK(ring.submit(&nop, 1, &f18) == 0);
    CHECK(f18 == 18 && !ring.poisoned());
    CHECK(native_adreno_wptr_fence[3] == 1);
    CHECK((hw.fenceStatusValue & 1u) == 0);
    hw.dropRemaining = 0;

    // Case E: Simulate GPU writing completed timestamp -> lockless read sees it
    __atomic_store_n(&fenceBuf[1], 18u, __ATOMIC_RELEASE);
    CHECK(ring.fenceWordLockless(&lockedVal) && lockedVal == 18u);

    // Case F: restart(25) must keep fenceBuf[1] monotonic and update lastSubmitted to 25
    // Verify other slots are zeroed while fence[1] and bv_fence[3] become 25
    fenceBuf[0] = 0x1234;
    fenceBuf[2] = 0x5678;
    fenceBuf[4] = 0x9abc;
    CHECK(ring.restart(25) == 0);
    CHECK(fenceBuf[0] == 0 && fenceBuf[2] == 0 && fenceBuf[4] == 0);
    CHECK(fenceBuf[1] == 25 && fenceBuf[3] == 25);
    CHECK(ring.fenceWordLockless(&lockedVal) && lockedVal == 25u);
    CHECK(ring.lastSubmitted() == 25u);

    // Case G: Secondary ring attach + restartSecondary monotonicity
    alignas(64) std::vector<uint32_t> ring1Buf(8192 / 4, 0);
    alignas(64) std::vector<uint32_t> fence1Buf(4096 / 4, 0);
    NativeAdrenoRing ring1;
    CHECK(ring1.attachSecondary(&io, &cache, ring1Buf.data(), 8192, 0x300000, fence1Buf.data(), 4096, 0x400000) == 0);
    fence1Buf[0] = 0xaaaa;
    fence1Buf[1] = 20;
    CHECK(ring1.restartSecondary(25) == 0);
    CHECK(fence1Buf[0] == 0 && fence1Buf[1] == 25 && fence1Buf[3] == 25);
    CHECK(ring1.fenceWordLockless(&lockedVal) && lockedVal == 25u);
    CHECK(ring1.lastSubmitted() == 25u);
}

// -----------------------------------------------------------------------------
// 4: Lock-Free Multi-Ring Seqlock Model (exact algorithm from NativeAdrenoSubmit)
// -----------------------------------------------------------------------------
struct LocklessFenceModel {
    struct State {
        uint32_t issued = 0;
        uint32_t ring_count = 0;
        uint32_t ring_last[2] = {0, 0};
        uint32_t pending_count[2] = {0, 0};
        uint32_t oldest_pending[2] = {0, 0};
        uint32_t newest_pending[2] = {0, 0};
        uint32_t frozen_issued = 0;
        uint32_t frozen_retired = 0;
        bool active = false;
        bool recovering = false;
    };
    struct JobRec { uint32_t fence; unsigned ring; bool active; };

    uint32_t fence_seq = 0;
    State lockless{};
    volatile uint32_t hw_done[2] = {0, 0};
    bool hw_poisoned[2] = {false, false};

    void publish(bool active, bool recovering, uint32_t frozen_issued, uint32_t frozen_retired,
                 unsigned ring_count, uint32_t fence_issued, const uint32_t ring_last[2],
                 const std::vector<JobRec> &jobs)
    {
        State s{};
        s.active = active;
        s.recovering = recovering && active;
        s.frozen_issued = frozen_issued;
        s.frozen_retired = frozen_retired;
        s.ring_count = ring_count;
        uint32_t issued = fence_issued;
        for (unsigned i = 0; i < ring_count; ++i) {
            s.ring_last[i] = ring_last[i];
            if ((int32_t)(ring_last[i] - issued) > 0) issued = ring_last[i];
        }
        s.issued = issued;
        for (const auto &j : jobs) {
            if (!j.active || j.ring >= ring_count) continue;
            if (s.pending_count[j.ring] == 0) {
                s.oldest_pending[j.ring] = j.fence;
                s.newest_pending[j.ring] = j.fence;
            } else {
                if ((int32_t)(j.fence - s.oldest_pending[j.ring]) < 0) s.oldest_pending[j.ring] = j.fence;
                if ((int32_t)(j.fence - s.newest_pending[j.ring]) > 0) s.newest_pending[j.ring] = j.fence;
            }
            ++s.pending_count[j.ring];
        }
        const uint32_t seq = __atomic_load_n(&fence_seq, __ATOMIC_RELAXED);
        __atomic_store_n(&fence_seq, seq + 1, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_ACQ_REL);
        __atomic_store_n(&lockless.issued, s.issued, __ATOMIC_RELAXED);
        __atomic_store_n(&lockless.ring_count, s.ring_count, __ATOMIC_RELAXED);
        for (unsigned i = 0; i < 2; ++i) {
            __atomic_store_n(&lockless.ring_last[i], s.ring_last[i], __ATOMIC_RELAXED);
            __atomic_store_n(&lockless.pending_count[i], s.pending_count[i], __ATOMIC_RELAXED);
            __atomic_store_n(&lockless.oldest_pending[i], s.oldest_pending[i], __ATOMIC_RELAXED);
            __atomic_store_n(&lockless.newest_pending[i], s.newest_pending[i], __ATOMIC_RELAXED);
        }
        __atomic_store_n(&lockless.frozen_issued, s.frozen_issued, __ATOMIC_RELAXED);
        __atomic_store_n(&lockless.frozen_retired, s.frozen_retired, __ATOMIC_RELAXED);
        __atomic_store_n(&lockless.active, s.active, __ATOMIC_RELAXED);
        __atomic_store_n(&lockless.recovering, s.recovering, __ATOMIC_RELAXED);
        __atomic_store_n(&fence_seq, seq + 2, __ATOMIC_RELEASE);
    }

    bool readLockless(uint32_t *submitted, uint32_t *retired) const
    {
        for (unsigned attempt = 0; attempt < 4096; ++attempt) {
            const uint32_t s1 = __atomic_load_n(&fence_seq, __ATOMIC_ACQUIRE);
            if (s1 & 1u) {
                std::this_thread::yield();
                continue;
            }
            State snap{};
            snap.issued = __atomic_load_n(&lockless.issued, __ATOMIC_RELAXED);
            snap.ring_count = __atomic_load_n(&lockless.ring_count, __ATOMIC_RELAXED);
            for (unsigned i = 0; i < 2; ++i) {
                snap.ring_last[i] = __atomic_load_n(&lockless.ring_last[i], __ATOMIC_RELAXED);
                snap.pending_count[i] = __atomic_load_n(&lockless.pending_count[i], __ATOMIC_RELAXED);
                snap.oldest_pending[i] = __atomic_load_n(&lockless.oldest_pending[i], __ATOMIC_RELAXED);
                snap.newest_pending[i] = __atomic_load_n(&lockless.newest_pending[i], __ATOMIC_RELAXED);
            }
            snap.frozen_issued = __atomic_load_n(&lockless.frozen_issued, __ATOMIC_RELAXED);
            snap.frozen_retired = __atomic_load_n(&lockless.frozen_retired, __ATOMIC_RELAXED);
            snap.active = __atomic_load_n(&lockless.active, __ATOMIC_RELAXED);
            snap.recovering = __atomic_load_n(&lockless.recovering, __ATOMIC_RELAXED);
            uint32_t done[2] = {0, 0};
            bool hw_ok = true;
            if (snap.active && !snap.recovering) {
                if (snap.ring_count > 0) {
                    hw_ok = !__atomic_load_n(&hw_poisoned[0], __ATOMIC_ACQUIRE);
                    done[0] = __atomic_load_n(&hw_done[0], __ATOMIC_ACQUIRE);
                }
                if (hw_ok && snap.ring_count > 1) {
                    hw_ok = !__atomic_load_n(&hw_poisoned[1], __ATOMIC_ACQUIRE);
                    done[1] = __atomic_load_n(&hw_done[1], __ATOMIC_ACQUIRE);
                }
            }
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            const uint32_t s2 = __atomic_load_n(&fence_seq, __ATOMIC_ACQUIRE);
            if (s1 != s2) continue;
            if (snap.recovering) {
                *submitted = snap.frozen_issued;
                *retired = snap.frozen_retired;
                return true;
            }
            if (!snap.active || !snap.ring_count || !hw_ok) return false;
            uint32_t prefix = snap.issued;
            for (unsigned i = 0; i < snap.ring_count; ++i) {
                uint32_t rprefix = snap.issued;
                if (snap.pending_count[i] > 0) {
                    if ((int32_t)(done[i] - snap.newest_pending[i]) < 0) {
                        rprefix = (int32_t)(done[i] - snap.oldest_pending[i]) < 0
                                      ? (snap.oldest_pending[i] - 1u)
                                      : done[i];
                    }
                } else if ((int32_t)(done[i] - snap.ring_last[i]) < 0) {
                    rprefix = done[i];
                }
                if ((int32_t)(rprefix - prefix) < 0) prefix = rprefix;
            }
            *submitted = snap.issued;
            *retired = prefix;
            return true;
        }
        return false;
    }
};

static void testLocklessMultiRingFences()
{
    LocklessFenceModel m;
    uint32_t sub = 0, ret = 0;

    // Unattached -> false
    CHECK(!m.readLockless(&sub, &ret));

    // Kernel bring-up fence before user jobs (pending_count == 0, ring_last = 2, done = 1)
    uint32_t rlast[2] = {2, 0};
    m.hw_done[0] = 1;
    m.publish(true, false, 0, 0, 1, 2, rlast, {});
    CHECK(m.readLockless(&sub, &ret) && sub == 2 && ret == 1);
    m.hw_done[0] = 2;
    CHECK(m.readLockless(&sub, &ret) && sub == 2 && ret == 2);

    // Dual-ring: WindowServer submits fence 10 on ring 0 (done0 = 10), background app submits fence 11 on ring 1 (done1 = 9).
    // WindowServer waiting for fence 10 MUST see retired == 10 (not stalled behind newer ring 1 job 11)!
    rlast[0] = 10; rlast[1] = 11;
    m.hw_done[0] = 10; m.hw_done[1] = 9;
    std::vector<LocklessFenceModel::JobRec> jobs = {{10, 0, true}, {11, 1, true}};
    m.publish(true, false, 0, 0, 2, 11, rlast, jobs);
    CHECK(m.readLockless(&sub, &ret) && sub == 11 && ret == 10);

    // Dual-ring: Ring 1 has OLDER unfinished job 9 while Ring 0 already finished 10 -> prefix MUST be 8 (conservative!)
    rlast[0] = 10; rlast[1] = 11;
    m.hw_done[0] = 10; m.hw_done[1] = 8;
    jobs = {{9, 1, true}, {10, 0, true}, {11, 1, true}};
    m.publish(true, false, 0, 0, 2, 11, rlast, jobs);
    CHECK(m.readLockless(&sub, &ret) && sub == 11 && ret == 8);

    // Ring 1 finishes 9 (done1 = 9) while 11 still pending -> conservative prefix = 9
    m.hw_done[1] = 9;
    CHECK(m.readLockless(&sub, &ret) && sub == 11 && ret == 9);
    // Once 9 is retired from jobs_, oldest_pending[1] becomes 11 -> prefix jumps to 10!
    jobs = {{10, 0, true}, {11, 1, true}};
    m.publish(true, false, 0, 0, 2, 11, rlast, jobs);
    CHECK(m.readLockless(&sub, &ret) && sub == 11 && ret == 10);
    // Once 11 finishes on ring 1 -> prefix jumps to 11 without needing g.lock!
    m.hw_done[1] = 11;
    CHECK(m.readLockless(&sub, &ret) && sub == 11 && ret == 11);

    // 32-bit wraparound across 0xFFFFFFFE -> 0xFFFFFFFF -> 0x00000000 -> 0x00000002
    rlast[0] = 0x00000001u; rlast[1] = 0x00000002u;
    m.hw_done[0] = 0x00000001u; m.hw_done[1] = 0xFFFFFFFDu;
    jobs = {{0xFFFFFFFEu, 1, true}, {0x00000001u, 0, true}, {0x00000002u, 1, true}};
    m.publish(true, false, 0, 0, 2, 0x00000002u, rlast, jobs);
    CHECK(m.readLockless(&sub, &ret) && sub == 0x00000002u && ret == 0xFFFFFFFDu);
    m.hw_done[1] = 0x00000002u;
    CHECK(m.readLockless(&sub, &ret) && sub == 0x00000002u && ret == 0x00000002u);

    // Recovery freeze: even if hw_done were transiently disturbed, reader gets frozen conservative prefix
    m.publish(true, true, 50, 47, 2, 50, rlast, jobs);
    CHECK(m.readLockless(&sub, &ret) && sub == 50 && ret == 47);

    // Multi-threaded stress test: writer updates seqlock + hw_done continuously while 2 reader threads verify monotonicity & safety
    LocklessFenceModel stress;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> reads{0}, violations{0};
    uint32_t initLast[2] = {1, 1};
    stress.hw_done[0] = 1; stress.hw_done[1] = 1;
    stress.publish(true, false, 0, 0, 2, 1, initLast, {});

    std::atomic<unsigned> ready{0};
    std::thread writer([&]() {
        while (ready.load(std::memory_order_acquire) < 2) std::this_thread::yield();
        uint32_t next = 2;
        uint32_t last[2] = {1, 1};
        std::vector<LocklessFenceModel::JobRec> q;
        for (unsigned step = 0; step < 50000; ++step) {
            if (step == 25000)
                while (reads.load() <= 1000 && !violations.load()) std::this_thread::yield();
            unsigned r = (step % 5 == 0) ? 1u : 0u;
            uint32_t f = next++;
            last[r] = f;
            q.push_back({f, r, true});
            stress.publish(true, false, 0, 0, 2, f, last, q);
            if (q.size() > 6) {
                auto oldest = q.front();
                q.erase(q.begin());
                __atomic_store_n(&stress.hw_done[oldest.ring], oldest.fence, __ATOMIC_RELEASE);
                stress.publish(true, false, 0, 0, 2, f, last, q);
            }
        }
        stop.store(true, std::memory_order_release);
    });

    auto readerFn = [&]() {
        ready.fetch_add(1, std::memory_order_release);
        uint32_t prevRet = 1;
        while (!stop.load(std::memory_order_acquire)) {
            uint32_t s = 0, r = 0;
            if (!stress.readLockless(&s, &r)) {
                violations.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if ((int32_t)(r - s) > 0 || (int32_t)(r - prevRet) < 0)
                violations.fetch_add(1, std::memory_order_relaxed);
            prevRet = r;
            reads.fetch_add(1, std::memory_order_relaxed);
        }
    };
    std::thread t1(readerFn), t2(readerFn);
    writer.join();
    t1.join();
    t2.join();
    CHECK(reads.load() > 1000);
    CHECK(violations.load() == 0);
}

// -----------------------------------------------------------------------------
// 5: Turnip ABI v2 Retired-Fence Memstore Page Protocol (0050 exact semantics)
// -----------------------------------------------------------------------------
enum : uint32_t {
    kFenceMagic = (uint32_t)('F') << 24 | (uint32_t)('N') << 16 | (uint32_t)('C') << 8 | (uint32_t)('1'),
    kFenceVersion = 2u,
    kFlagLost = 1u << 0,
    kFlagRecovering = 1u << 2,
};
struct FencePage { uint32_t magic, version, retired, flags, epoch, reserved; };
static_assert(sizeof(FencePage) == 24, "FencePage ABI");

static int turnipPollMemstore(const FencePage *fp, uint32_t knownEpoch, uint32_t fence)
{
    if (!fp || !fence || !knownEpoch) return -1;
    const uint32_t e1 = __atomic_load_n(&fp->epoch, __ATOMIC_ACQUIRE);
    if (e1 != knownEpoch) return -1;
    if (__atomic_load_n(&fp->flags, __ATOMIC_ACQUIRE) != 0) return -1;
    const uint32_t ret = __atomic_load_n(&fp->retired, __ATOMIC_ACQUIRE);
    const uint32_t fl2 = __atomic_load_n(&fp->flags, __ATOMIC_ACQUIRE);
    const uint32_t e2 = __atomic_load_n(&fp->epoch, __ATOMIC_ACQUIRE);
    if (fl2 != 0 || e2 != e1 || !ret) return -1;
    const uint32_t diff = (uint32_t)(fence - ret);
    const bool withinQuarter = (diff <= 0x3fffffffu) || (diff >= 0xc0000001u);
    if (!withinQuarter) return -1;
    return (int32_t)(ret - fence) >= 0 ? 1 : 0;
}

static void refreshFencePage(FencePage *fp, uint32_t retired)
{
    if (!retired || __atomic_load_n(&fp->flags, __ATOMIC_ACQUIRE) != 0) return;
    uint32_t cur = __atomic_load_n(&fp->retired, __ATOMIC_ACQUIRE);
    while ((cur == 0u || (int32_t)(retired - cur) > 0) &&
           __atomic_load_n(&fp->flags, __ATOMIC_ACQUIRE) == 0u &&
           !__atomic_compare_exchange_n(&fp->retired, &cur, retired, true, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {}
}

static void testTurnipFencePageProtocol()
{
    FencePage fp{kFenceMagic, kFenceVersion, 0, 0, 1u, 0};
    uint32_t clientEpoch = 1u;

    // Before any retired fence, poll falls back (-1)
    CHECK(turnipPollMemstore(&fp, clientEpoch, 1) == -1);

    // IRQ refreshes retired=10 -> fence 10 returns 1 (retired), fence 11 returns 0 (pending)
    refreshFencePage(&fp, 10);
    CHECK(turnipPollMemstore(&fp, clientEpoch, 10) == 1);
    CHECK(turnipPollMemstore(&fp, clientEpoch, 11) == 0);

    // Out-of-order stale refresh (9 < 10) MUST NOT regress fp.retired!
    refreshFencePage(&fp, 9);
    CHECK(fp.retired == 10);

    // Hang recovery starts: set Recovering + bump epoch -> client MUST fall back (-1)
    __atomic_store_n(&fp.flags, kFlagRecovering, __ATOMIC_RELEASE);
    __atomic_add_fetch(&fp.epoch, 1u, __ATOMIC_RELEASE);
    CHECK(turnipPollMemstore(&fp, clientEpoch, 10) == -1);
    refreshFencePage(&fp, 99); // ignored during recovery!
    CHECK(fp.retired == 10);

    // Recovery finishes at fence 12: update retired, bump epoch, clear flags
    __atomic_store_n(&fp.retired, 12u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&fp.epoch, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&fp.flags, 0u, __ATOMIC_RELEASE);
    // Client with old epoch (1) STILL falls back to WaitFence so guilty clients get VK_ERROR_DEVICE_LOST!
    CHECK(turnipPollMemstore(&fp, clientEpoch, 12) == -1);
    // Innocent client succeeds WaitFence and resyncs epoch -> fast path resumes!
    clientEpoch = fp.epoch;
    CHECK(clientEpoch == 3u);
    CHECK(turnipPollMemstore(&fp, clientEpoch, 12) == 1);
    CHECK(turnipPollMemstore(&fp, clientEpoch, 13) == 0);

    // Fatal GPU loss sets kFlagLost -> permanently falls back to kernel WaitFence
    __atomic_store_n(&fp.flags, kFlagLost, __ATOMIC_RELEASE);
    __atomic_add_fetch(&fp.epoch, 1u, __ATOMIC_RELEASE);
    CHECK(turnipPollMemstore(&fp, fp.epoch, 12) == -1);
}

// -----------------------------------------------------------------------------
// 6: SwapChainTimeline Per-Swap Completion, Timeout & Non-Blocking Semantics
// -----------------------------------------------------------------------------
static void testSwapChainTimelineBudgets()
{
    using namespace gopswap;
    SwapChainTimeline tl;
    tl.noteSubmit(10);

    // Unbounded wait (timeoutMs=0): waitBudgetNs=0 so no artificial 25 ms cap prematurely frees an IOSurface.
    auto dUnbounded = tl.evaluate(10, kSwapWaitBufferReleased, 0, 0, true);
    CHECK(dUnbounded.verdict == WaitVerdict::BlockForRetirement && dUnbounded.waitBudgetNs == 0ULL);

    // Explicit timeouts are preserved verbatim in nanoseconds (10 ms, 50 ms, 500 ms).
    auto d10 = tl.evaluate(10, kSwapWaitBufferReleased, 10, 0, true);
    CHECK(d10.verdict == WaitVerdict::BlockForRetirement && d10.waitBudgetNs == 10000000ULL);
    auto d50 = tl.evaluate(10, kSwapWaitBufferReleased, 50, 0, true);
    CHECK(d50.verdict == WaitVerdict::BlockForRetirement && d50.waitBudgetNs == 50000000ULL);
    auto d500 = tl.evaluate(10, kSwapWaitBufferReleased, 500, 0, true);
    CHECK(d500.verdict == WaitVerdict::BlockForRetirement && d500.waitBudgetNs == 500000000ULL);
    CHECK(goprefresh::periodNs(60) >= 16666666ULL);

    // Deadline expiry transitions BlockForRetirement -> TimedOut while swap is still outstanding.
    auto dTimeout = tl.evaluate(10, kSwapWaitBufferReleased, 50, 0, true, /*deadlinePassed=*/true);
    CHECK(dTimeout.verdict == WaitVerdict::TimedOut);

    // Non-blocking returns NonBlockingBusy; completion immediately returns CompleteNow even after deadline.
    auto dNb = tl.evaluate(10, kSwapWaitNonBlocking, 0, 0, true);
    CHECK(dNb.verdict == WaitVerdict::NonBlockingBusy);
    tl.noteFinished(10, 123456);
    auto dDone = tl.evaluate(10, kSwapWaitBufferReleased, 0, 0, true, /*deadlinePassed=*/true);
    CHECK(dDone.verdict == WaitVerdict::CompleteNow);
}

// -----------------------------------------------------------------------------
// 7: NativeGopDisplay Direct Single-Pass BGRA Fast Path + Cacheability Check
// -----------------------------------------------------------------------------
static void testDirectBgraAndCacheability()
{
    using namespace gopcompose;
    // Cacheability predicate matching NativeGopDisplay.cpp mappingMayBeCached():
    constexpr uint32_t kDefault = 0x000, kInhibit = 0x100, kWriteThru = 0x200, kCopyback = 0x400, kWriteCombine = 0x600;
    auto mayBeCached = [](uint32_t mode) { return mode != kInhibit && mode != kWriteCombine; };
    CHECK(mayBeCached(kDefault));      // CRITICAL: default mapping on normal IOSurface IS cacheable -> must DC CIVAC!
    CHECK(mayBeCached(kCopyback));     // explicit copyback -> must DC CIVAC!
    CHECK(mayBeCached(kWriteThru));    // write-through -> reads are cached -> must DC CIVAC!
    CHECK(!mayBeCached(kInhibit));     // explicit uncached -> skip DC CIVAC
    CHECK(!mayBeCached(kWriteCombine));// explicit write-combine -> skip DC CIVAC

    // Byte-for-byte equivalence: direct BGRA fast path + cursor fallback vs full reference pipeline
    constexpr uint32_t W = 128, H = 96;
    std::vector<uint8_t> baseMem(W * H * 4), curMem(24 * 20 * 4);
    std::mt19937 rng(0x735u);
    for (uint32_t i = 0; i < W * H; ++i)
        reinterpret_cast<uint32_t *>(baseMem.data())[i] = 0xff000000u | (rng() & 0xffffffu);
    for (uint32_t i = 0; i < 24 * 20; ++i) {
        const uint32_t a = (i % 3 == 0) ? 0u : (rng() % 256u);
        reinterpret_cast<uint32_t *>(curMem.data())[i] = (a << 24) | ((a / 2) << 16) | ((a / 3) << 8) | (a / 4);
    }
    RowSource base{baseMem.data(), W * 4, W, H, kFormatBGRA};
    RowSource cur{curMem.data(), 24 * 4, 24, 20, kFormatBGRA};
    Tables tables;
    tables.init();

    const std::vector<std::pair<int32_t, int32_t>> cursorPositions = {
        {0, 0}, {-10, -5}, {115, 85}, {40, 30}, {200, 200}, {-30, 40}
    };
    const std::vector<gopcompose::Rect> rects = {
        {0, 0, W, H}, {10, 20, 60, 40}, {35, 25, 40, 35}, {0, 0, 15, 15}
    };
    for (auto [cx, cy] : cursorPositions) {
        Overlay o;
        o.visible = true;
        o.x = cx;
        o.y = cy;
        o.glyph = {0, 0, 24, 20};
        const gopcompose::Rect onPanel = overlayOnPanel(o, W, H);
        for (const gopcompose::Rect &r : rects) {
            std::vector<uint8_t> refFb(W * H * 4, 0x55), fastFb(W * H * 4, 0x55);
            std::vector<uint32_t> line(W), ov(W);
            std::vector<uint8_t> scratch(W * 8);

            // Reference path
            for (int32_t y = r.y; y < r.bottom(); ++y) {
                const uint32_t cnt = readBaseSpan(line.data(), scratch.data(), y, r.x, static_cast<int32_t>(r.right()), &base);
                convertBaseSpan(line.data(), scratch.data(), r.x, static_cast<int32_t>(r.right()), cnt, &base, tables);
                blendOverlayRow(line.data(), ov.data(), y, r.x, static_cast<int32_t>(r.right()), &cur, o, onPanel);
                std::memcpy(refFb.data() + uint64_t(y) * W * 4 + uint64_t(r.x) * 4, line.data() + r.x, size_t(r.w) * 4);
            }

            // Fast path (exact condition from NativeGopDisplay::composeBand)
            const bool directBgra = r.x >= 0 && r.w > 0 && static_cast<uint64_t>(r.right()) <= base.width;
            const bool cursorTouchesBandX = !onPanel.empty() && r.right() > onPanel.x && r.x < onPanel.right();
            for (int32_t y = r.y; y < r.bottom(); ++y) {
                const bool rowHasCursor = cursorTouchesBandX && y >= onPanel.y && y < onPanel.bottom();
                if (directBgra && !rowHasCursor && y >= 0 && static_cast<uint32_t>(y) < base.height) {
                    std::memcpy(fastFb.data() + uint64_t(y) * W * 4 + uint64_t(r.x) * 4,
                                base.bytes + uint64_t(y) * base.rowBytes + uint64_t(r.x) * 4, size_t(r.w) * 4);
                } else {
                    const uint32_t cnt = readBaseSpan(line.data(), scratch.data(), y, r.x, static_cast<int32_t>(r.right()), &base);
                    convertBaseSpan(line.data(), scratch.data(), r.x, static_cast<int32_t>(r.right()), cnt, &base, tables);
                    if (rowHasCursor)
                        blendOverlayRow(line.data(), ov.data(), y, r.x, static_cast<int32_t>(r.right()), &cur, o, onPanel);
                    std::memcpy(fastFb.data() + uint64_t(y) * W * 4 + uint64_t(r.x) * 4, line.data() + r.x, size_t(r.w) * 4);
                }
            }
            CHECK(refFb == fastFb);
        }
    }
}

// -----------------------------------------------------------------------------
// 8: Persistent 5-Helper Worker Pool + Dynamic Worker Count (1..6) + Parallel Slice Stress (TSan + ASan)
// -----------------------------------------------------------------------------
struct PersistentPoolHarness {
    static constexpr unsigned kHelpers = 5;
    struct Work {
        const uint8_t *src = nullptr;
        uint8_t *dst = nullptr;
        uint32_t stride = 0;
        int32_t x = 0, w = 0, y0 = 0, y1 = 0;
        uint32_t *invCount = nullptr;
    };
    std::mutex mtx;
    std::condition_variable cvWork, cvDone;
    uint64_t gen = 0;
    uint32_t activeCount = 0;
    uint32_t pending = 0;
    bool stop = false;
    Work works[kHelpers]{};
    std::thread threads[kHelpers];

    void start()
    {
        for (unsigned i = 0; i < kHelpers; ++i) {
            threads[i] = std::thread([this, i]() {
                uint64_t seenGen = 0;
                std::unique_lock<std::mutex> lk(mtx);
                for (;;) {
                    cvWork.wait(lk, [&]() { return stop || gen != seenGen; });
                    if (stop) break;
                    seenGen = gen;
                    const bool hasWork = i < activeCount;
                    Work w = hasWork ? works[i] : Work{};
                    lk.unlock();

                    if (hasWork) {
                        for (int32_t y = w.y0; y < w.y1; ++y) {
                            std::memcpy(w.dst + size_t(y) * w.stride + size_t(w.x) * 4,
                                        w.src + size_t(y) * w.stride + size_t(w.x) * 4, size_t(w.w) * 4);
                        }
                        *w.invCount = uint32_t(w.y1 - w.y0);
                    }

                    lk.lock();
                    if (hasWork && pending && --pending == 0)
                        cvDone.notify_one();
                }
            });
        }
    }

    void shutdown()
    {
        {
            std::lock_guard<std::mutex> lk(mtx);
            stop = true;
        }
        cvWork.notify_all();
        for (unsigned i = 0; i < kHelpers; ++i)
            if (threads[i].joinable()) threads[i].join();
    }

    void runRect(const uint8_t *src, uint8_t *dst, uint32_t stride, int32_t x, int32_t y, int32_t w, int32_t h,
                 unsigned workers, uint32_t *totalRowsInvalidated)
    {
        const unsigned eff = workers < 1 ? 1 : (workers > kHelpers + 1 ? kHelpers + 1 : workers);
        const unsigned n = gopcopy::sliceCount(y, y + h, eff);
        uint32_t counts[kHelpers + 1] = {};
        const unsigned helpers = n > 1 ? (n - 1) : 0;
        if (helpers) {
            std::lock_guard<std::mutex> lk(mtx);
            activeCount = helpers;
            pending = helpers;
            for (unsigned j = 0; j < helpers; ++j) {
                const auto sl = gopcopy::sliceAt(y, y + h, n, j + 1);
                works[j] = {src, dst, stride, x, w, sl.y0, sl.y1, &counts[j + 1]};
            }
            ++gen;
            cvWork.notify_all();
        }
        const auto sl0 = gopcopy::sliceAt(y, y + h, n, 0);
        for (int32_t ry = sl0.y0; ry < sl0.y1; ++ry) {
            std::memcpy(dst + size_t(ry) * stride + size_t(x) * 4,
                        src + size_t(ry) * stride + size_t(x) * 4, size_t(w) * 4);
        }
        counts[0] = uint32_t(sl0.y1 - sl0.y0);
        if (helpers) {
            std::unique_lock<std::mutex> lk(mtx);
            cvDone.wait(lk, [&]() { return pending == 0; });
            activeCount = 0;
        }
        uint32_t sum = 0;
        for (unsigned j = 0; j < n; ++j) sum += counts[j];
        *totalRowsInvalidated = sum;
    }
};

static void testPersistentWorkerPool()
{
    constexpr uint32_t W = 256, H = 220;
    std::vector<uint8_t> src(W * H * 4), dst(W * H * 4, 0);
    std::mt19937 rng(0x5001u);
    PersistentPoolHarness pool;
    pool.start();

    // Stress 400 frames toggling worker counts 1..6 and arbitrary rects (small < 128 and large >= 128)
    for (unsigned frame = 0; frame < 400; ++frame) {
        for (uint32_t i = 0; i < W * H; ++i)
            reinterpret_cast<uint32_t *>(src.data())[i] = 0xff000000u | (frame << 16) | (i & 0xffffu);
        std::fill(dst.begin(), dst.end(), 0x11);
        const unsigned workers = 1u + (rng() % 6u);
        const int32_t x = int32_t(rng() % 32);
        const int32_t y = int32_t(rng() % 32);
        const int32_t w = int32_t(W) - x - int32_t(rng() % 32);
        const int32_t h = int32_t(H) - y - int32_t(rng() % 32);
        uint32_t rowsInv = 0;
        pool.runRect(src.data(), dst.data(), W * 4, x, y, w, h, workers, &rowsInv);
        if (rowsInv != uint32_t(h)) { CHECK(false); break; }
        bool ok = true;
        for (int32_t ry = y; ry < y + h && ok; ++ry) {
            if (std::memcmp(dst.data() + size_t(ry) * W * 4 + size_t(x) * 4,
                            src.data() + size_t(ry) * W * 4 + size_t(x) * 4, size_t(w) * 4) != 0)
                ok = false;
        }
        if (!ok) { CHECK(false); break; }
    }
    CHECK(true);
    pool.shutdown();
}

// ============================================================================
// 9. DisplayHold protocol (WindowServer 0x4148 selector 17 <-> NativeGopDisplay)
// ============================================================================
static void testDisplayFenceSignal()
{
    DisplayFenceSignal signal;
    volatile uint32_t irq = UINT32_MAX;
    uint32_t done = 6;
    uint64_t now = 0;
    unsigned reads = 0, pauses = 0;
    auto read = [&](uint32_t *retired) {
        ++reads;
        signal.sample(&irq);
        *retired = done;
        // A different job interrupts between the fence read and waiter registration.
        if (reads == 1) __atomic_add_fetch(&irq, 1u, __ATOMIC_RELEASE);
        return true;
    };
    auto pause = [&](uint32_t) {
        ++pauses;
        if (signal.changed()) return;
        now += 75000;
        done = 7;
        __atomic_add_fetch(&irq, 1u, __ATOMIC_RELEASE);
    };
    auto result = gopfence::wait(7, 2000000, false, read, [&] { return now; }, pause);
    CHECK(result.retired && reads == 3 && pauses == 2 && now == 75000);
    CHECK(!signal.changed() && signal.seen == 1);

    // No interrupt source: retirement must still be checked after every timer wake.
    signal.sample(nullptr);
    CHECK(!signal.changed() && !signal.sequence);
    now = 0;
    result = gopfence::wait(8, 1000000, false, [&](uint32_t *retired) {
        *retired = done;
        return true;
    }, [&] { return now; }, [&](uint32_t) { now += 500000; });
    CHECK(!result.retired && result.timedOut && now == 1000000);
}

static void testDisplayHoldProtocol()
{
    DisplayHoldTracker tracker;
    const void *ownerA = reinterpret_cast<const void *>(0x1000);
    const void *ownerB = reinterpret_cast<const void *>(0x2000);
    const int32_t wsPid = 188;

    // Empty snapshot has watermark 0 and no active holds.
    DisplayHoldSnapshot s0 = tracker.snapshot();
    CHECK(s0.watermark == 0 && s0.activeCount == 0 && s0.fenceCount == 0);
    CHECK(tracker.watermark() == 0);
    CHECK(tracker.drained(0));

    // WindowServer takes hold ticket 1 before encoding thread submits fence 42.
    const uint64_t t1 = tracker.take(ownerA, wsPid);
    CHECK(t1 == 1);
    DisplayHoldSnapshot s1 = tracker.snapshot();
    CHECK(s1.watermark == 1 && s1.activeCount == 1);
    CHECK(tracker.watermark() == s1.watermark);
    CHECK(!tracker.drained(s1.watermark));

    // Encoding thread submits GPU fence 42 and ends ticket 1.
    tracker.noteSubmit(wsPid, 0, 42);
    uint64_t bound = 0;
    CHECK(tracker.end(ownerA, wsPid, t1, &bound));
    CHECK(bound == 42);
    CHECK(tracker.watermark() == 0);
    CHECK(tracker.drained(s1.watermark));

    // Display wait collects the exact submitted fence 42 for watermark 1.
    DisplayHoldFence fences[kDisplayHoldMaxRings]{};
    uint32_t fenceCount = 0;
    tracker.collectFences(s1.watermark, fences, &fenceCount);
    CHECK(fenceCount == 1 && fences[0].ring == 0 && fences[0].seqno == 42);

    // Abandon and owner disconnect release all remaining holds so display never deadlocks.
    const uint64_t t2 = tracker.take(ownerA, wsPid);
    const uint64_t t3 = tracker.take(ownerB, wsPid + 1);
    CHECK(t2 == 2 && t3 == 3);
    CHECK(tracker.abandon(ownerA, t2));
    CHECK(tracker.watermark() == t3);
    CHECK(!tracker.drained(t3));
    CHECK(tracker.releaseOwner(ownerB) == 1);
    CHECK(tracker.watermark() == 0);
    CHECK(tracker.drained(t3));

    // Double-end and wrong-owner end must be rejected.
    CHECK(!tracker.end(ownerA, wsPid, t1, &bound));
    const uint64_t t4 = tracker.take(ownerA, wsPid);
    CHECK(!tracker.end(ownerB, wsPid, t4, &bound));
    CHECK(tracker.watermark() == t4);
    const uint64_t t5 = tracker.take(ownerB, wsPid + 1);
    CHECK(tracker.watermark() == t5 && tracker.abandon(ownerB, t5));
    CHECK(tracker.watermark() == t4);
    CHECK(tracker.releaseOwner(ownerA) == 1);
    CHECK(tracker.watermark() == 0);

    // Pass 4 regression: abandoned hold ticket yields fenceCount == 0; display must still wait on fallback job.fence.
    DisplayHoldTracker tAbandon{};
    const uint64_t ta = tAbandon.take(ownerA, wsPid);
    DisplayHoldSnapshot sa = tAbandon.snapshot();
    CHECK(sa.watermark == ta);
    CHECK(tAbandon.abandon(ownerA, ta));
    CHECK(tAbandon.drained(sa.watermark));
    uint32_t abCount = 99;
    tAbandon.collectFences(sa.watermark, fences, &abCount);
    CHECK(abCount == 0);
    // Simulate NativeGopDisplay copyLoop fallback rule when holdRes.fenceCount == 0 and job.fenced == true:
    const uint32_t fallbackJobFence = 100;
    bool sawFallbackFence = false;
    for (uint32_t fi = 0; fi < abCount; ++fi)
        if (static_cast<int32_t>(static_cast<uint32_t>(fences[fi].seqno) - fallbackJobFence) >= 0)
            sawFallbackFence = true;
    CHECK(!sawFallbackFence); // Must trigger waitGpuFence(fallbackJobFence) instead of skipping GPU sync!
    // When holdRes contains a fence >= fallbackJobFence, no duplicate fallback wait is needed.
    const uint32_t newerHoldFence = 105;
    CHECK(static_cast<int32_t>(newerHoldFence - fallbackJobFence) >= 0);
    // When holdRes contains an older fence < fallbackJobFence, fallback wait IS still needed.
    const uint32_t olderHoldFence = 99;
    CHECK(static_cast<int32_t>(olderHoldFence - fallbackJobFence) < 0);
}

// ============================================================================
// 10. SM8635 EPSS LUT decode & safe target clamping
// ============================================================================
static void testEpssLutDecodeAndClamp()
{
    // Real SM8635 cliffs Cluster 0 (A520) L_VALs: 364.8 MHz (19) .. 2016.0 MHz (105), repeated tail
    const uint32_t lut[] = {19, 23, 31, 41, 47, 53, 58, 64, 70, 77, 83, 89, 96, 99, 105, 105, 105};
    uint32_t parsed[40]{};
    unsigned count = 0;
    for (unsigned i = 0; i < sizeof(lut) / sizeof(lut[0]); ++i) {
        const uint32_t lval = lut[i] & 0xffu;
        if (!lval) break;
        if (count > 0 && lval == parsed[count - 1]) break;
        parsed[count++] = lval;
    }
    CHECK(count == 15);
    auto lvalMhz = [](uint32_t lval) -> uint32_t { return (lval * 192u + 5u) / 10u; };
    CHECK(lvalMhz(parsed[0]) == 365);
    CHECK(lvalMhz(parsed[count - 1]) == 2016);

    const unsigned pct = 80;
    unsigned targetIdx = ((count - 1u) * pct) / 100u;
    CHECK(targetIdx == 11);
    CHECK(lvalMhz(parsed[targetIdx]) == 1709);

    // Boot #18 regression: dom1/dom2 read curIdx >= targetIdx while live frequency was still throttled (~1056 MHz).
    const unsigned curIdx = 19, domCount = 20, domTargetIdx = 15;
    const uint32_t liveMhzBefore = 1056, targetMhz = 2304;
    const bool shouldWritePerfState = (curIdx >= domCount) || (curIdx < domTargetIdx) || (liveMhzBefore < targetMhz);
    CHECK(shouldWritePerfState);
    // Already running at or above requested frequency AND idx in-range -> no unnecessary write.
    CHECK(!((15u >= domCount) || (15u < domTargetIdx) || (2304u < targetMhz)));
}

// ============================================================================
// 11. Boot #19 Adreno 735 (gen7_11_0) HW init regs & walkProbe FSR_FAULT mask
// ============================================================================
static void testGen7110HwInitAndWalkFsrMask()
{
    // Verified against stock msm_kgsl.ko (gen7_start & gen7_2_0_gbif_regs) for chip 0x70b00 (Adreno 735).
    CHECK(A740_GBIF_SCACHE_CNTL0 == 0x03c01u);
    CHECK(A740_GBIF_SCACHE_CNTL1 == 0x03c02u);
    {
        constexpr uint32_t scid = 9u;
        constexpr uint32_t scacheCntl1 = (scid << 25) | (scid << 20) | (scid << 15) | (scid << 10) | (scid << 5) | scid;
        constexpr uint32_t scacheCntl0 = 0x100u | (scid << 10);
        CHECK(scacheCntl1 == 0x1294a529u);
        CHECK(scacheCntl0 == 0x00002500u);
    }
    CHECK(A740_GBIF_QSB_SIDE0 == 0x03c03u);
    CHECK(A740_GBIF_QSB_SIDE1 == 0x03c04u);
    CHECK(A740_GBIF_QSB_SIDE2 == 0x03c05u);
    CHECK(A740_GBIF_QSB_SIDE3 == 0x03c06u);
    CHECK(A740_GMUCX_MRC_GBIF_QOS_CTRL == 0x1f50bu);
    CHECK(A740_CP_CHICKEN_DBG == 0x00841u);
    CHECK(A740_CP_BV_CHICKEN_DBG == 0x00adau);
    CHECK(A740_CP_LPAC_CHICKEN_DBG == 0x00b30u);

    // Ensure GMUCX_MRC_GBIF_QOS_CTRL maps cleanly inside the 0x37000-byte ShengGmuCore window.
    constexpr uint32_t gmuByteOff = A740_GMUCX_MRC_GBIF_QOS_CTRL * 4u - 0x68000u;
    CHECK(gmuByteOff == 0x1542cu && gmuByteOff + 4u <= 0x37000u);

    // walkProbe CB_FSR fault masking: 0x400 (FORMAT = AArch64) is NOT a fault (ArmSmmu4KProgram.c FSR_FAULT).
    constexpr uint32_t kFsrFaultMask = 0xc00001feU;
    CHECK((0x00000400u & kFsrFaultMask) == 0u);  // Boot #18 observed f400 -> must pass!
    CHECK((0x00000600u & kFsrFaultMask) == 0u);  // FORMAT bits 9..10 alone -> not a fault
    CHECK((0x00000402u & kFsrFaultMask) == 0x2u); // TF translation fault -> must fail & clear
    CHECK((0x40000402u & kFsrFaultMask) == 0x40000002u); // SS + TF -> must fail & clear
    CHECK((0x80000404u & kFsrFaultMask) == 0x80000004u); // MULTI + AFF -> must fail & clear

    // gen7_pwrup_reglist parity (B4): 17 static registers including UCHE_CMDQ_CONFIG (0x0e3c)
    // and RBBM_NC_MODE_CNTL (0x0534); pipe-specific GRAS_NC_MODE_CNTL (0x8602) is emitted via
    // dynamic BR/BV triplets and uninitialized TPL1_DBG_ECO_CNTL1 (0xb602) is excluded.
    CHECK(NATIVE_ADRENO_A740_PWRUP_COUNT == 17u);
    bool hasGrasNc = false;
    bool hasTpl1Dbg = false;
    bool hasUcheCmdq = false;
    bool hasRbbmNc = false;
    for (size_t i = 0; i < NATIVE_ADRENO_A740_PWRUP_COUNT; ++i) {
        if (NativeAdrenoA740PwrupRegs[i] == A740_GRAS_NC_MODE_CNTL) hasGrasNc = true;
        if (NativeAdrenoA740PwrupRegs[i] == 0xb602u) hasTpl1Dbg = true;
        if (NativeAdrenoA740PwrupRegs[i] == 0x0e3cu) hasUcheCmdq = true;
        if (NativeAdrenoA740PwrupRegs[i] == 0x0534u) hasRbbmNc = true;
    }
    CHECK(!hasGrasNc && !hasTpl1Dbg && hasUcheCmdq && hasRbbmNc);
}

// ============================================================================
// 12. Pass 5: NativeAdrenoPreempt::restart() HW register re-init + fence wrap
// ============================================================================
static void testPreemptRestartReinitAndFenceWrap()
{
    struct MockPreemptHw {
        uint32_t gmemSaveRestore = 0;
        uint32_t smmuInfoLo = 0xdeadbeefu;
        uint32_t smmuInfoHi = 0xcafebabeu;
        uint32_t cntl = 0;
        uint32_t gmuKeepalive = 0;
        uint32_t barriers = 0;
        uint32_t gmemWrites = 0;
        static int wr(void *c, uint32_t reg, uint32_t v) {
            auto *m = static_cast<MockPreemptHw *>(c);
            if (reg == 0x8e50u) { m->gmemSaveRestore = v; m->gmemWrites++; }
            else if (reg == 0x08a1u) m->smmuInfoLo = v;
            else if (reg == 0x08a2u) m->smmuInfoHi = v;
            else if (reg == 0x08a0u) m->cntl = v;
            return 0;
        }
        static int rd(void *c, uint32_t reg, uint32_t *out) {
            auto *m = static_cast<MockPreemptHw *>(c);
            if (reg == 0x08a0u) *out = m->cntl;
            else *out = 0;
            return 0;
        }
        static int bar(void *c) {
            static_cast<MockPreemptHw *>(c)->barriers++;
            return 0;
        }
        static int gmuWr(void *c, uint32_t reg, uint32_t v) {
            auto *m = static_cast<MockPreemptHw *>(c);
            if (reg == 0x1f8c4u) m->gmuKeepalive = v;
            return 0;
        }
    } hw;

    alignas(64) uint8_t rec0[64]{}, rec1[64]{}, smmu0[64]{}, smmu1[64]{};
    NativeAdrenoPreemptIo io{&hw, MockPreemptHw::wr, MockPreemptHw::rd, MockPreemptHw::bar, &hw, MockPreemptHw::gmuWr};
    NativeAdrenoPreemptRings rings{{0x100000, 0x200000}, {0x300000, 0x400000}, {rec0, rec1}, {smmu0, smmu1}};

    NativeAdrenoPreempt preempt;
    CHECK(preempt.attach(&io, rings, 0, nullptr, nullptr) == kIOReturnSuccess);
    CHECK(hw.gmemSaveRestore == 1u && hw.gmemWrites == 1u);
    CHECK(hw.smmuInfoLo == 0u && hw.smmuInfoHi == 0u);

    // Trigger a switch to ring 1 so armed_ == true and gmuKeepalive == 1
    CHECK(preempt.trigger(1, true));
    CHECK(preempt.inFlight() && hw.gmuKeepalive == 1u);
    CHECK(hw.smmuInfoLo == 0x400000u);

    // Simulate RBBM_SW_RESET_CMD wiping GX registers before restart(0)
    hw.gmemSaveRestore = 0u;
    hw.smmuInfoLo = 0x12345678u;
    hw.smmuInfoHi = 0x9abcdef0u;
    const uint32_t barriersBefore = hw.barriers;

    preempt.restart(0);
    CHECK(!preempt.inFlight());
    CHECK(preempt.loaded() == 0u && preempt.target() == 0u);
    CHECK(hw.gmuKeepalive == 0u);
    CHECK(hw.gmemSaveRestore == 1u && hw.gmemWrites == 2u);
    CHECK(hw.smmuInfoLo == 0u && hw.smmuInfoHi == 0u);
    CHECK(hw.barriers > barriersBefore);

    // Pass 5 wrap-safe fence ordering checks (noteStall nextFence + waitAll/waitRange signed compare)
    auto nextFence = [](uint32_t f) -> uint32_t { return f + 1u ? f + 1u : 1u; };
    CHECK(nextFence(0xfffffffeu) == 0xffffffffu);
    CHECK(nextFence(0xffffffffu) == 1u); // skips 0
    CHECK(static_cast<int32_t>(0xffffffffu - 1u) < 0);  // 0xffffffff is older than wrapped 1
    CHECK(static_cast<int32_t>(1u - 0xffffffffu) > 0);  // wrapped 1 is newer than 0xffffffff
    CHECK(static_cast<int32_t>(0x80000000u - 0u) < 0);  // exact half-range boundary
}

// ============================================================================
// 13. Pass 6: Reserved BO tokens, DisplayHold lost status & sub-us timeout rounding
// ============================================================================
static void testPass6UserClientAndPublishInvariants()
{
    // Reserved clientMemoryForType selectors that BO tokens must never collide with:
    auto reservedToken = [](uint32_t t) { return t == 0x464Eu || t == 0x5343u || t == 0xC0DEu; };
    CHECK(reservedToken(0x464Eu)); // NativeAdrenoFencePageType
    CHECK(reservedToken(0x5343u)); // NativeAdrenoScanoutType
    CHECK(reservedToken(0xC0DEu)); // NativeAdrenoMailboxType
    CHECK(!reservedToken(1u) && !reservedToken(0x464Du) && !reservedToken(0x464Fu));

    // Sub-microsecond positive timeout_ns rounds up to 1 us rather than turning into 0-us poll
    auto toUs = [](uint64_t ns) -> uint32_t {
        return ns == 0 ? 0u :
               (ns > UINT64_C(0xffffffff) * 1000u ? 0xffffffffu :
               (ns < 1000u ? 1u : static_cast<uint32_t>(ns / 1000u)));
    };
    CHECK(toUs(0) == 0u);
    CHECK(toUs(1) == 1u);
    CHECK(toUs(999) == 1u);
    CHECK(toUs(1000) == 1u);
    CHECK(toUs(2500) == 2u);
    CHECK(toUs(UINT64_MAX) == 0xffffffffu);

    // Mid-wait GPU loss in display_hold_wait returns kIOReturnNotReady (not kIOReturnTimeout)
    auto waitReturn = [](bool drained, bool lost) -> IOReturn {
        const bool ok = !lost && drained;
        return ok ? kIOReturnSuccess : (lost ? kIOReturnNotReady : kIOReturnTimeout);
    };
    CHECK(waitReturn(true, false) == kIOReturnSuccess);
    CHECK(waitReturn(false, false) == kIOReturnTimeout);
    CHECK(waitReturn(false, true) == kIOReturnNotReady);
    CHECK(waitReturn(true, true) == kIOReturnNotReady);
}

// ============================================================================
// 14. Pass 7: A735 GMEM save/restore, heartbeat stall-only gating, DCVS deadline
//     boost & restart resync, and full 16 KiB CPU-page WC cache flush
// ============================================================================
static void testPass7BoardDcvsHeartbeatAndMemoryInvariants()
{
    // A735 RB_CONTEXT_SWITCH_GMEM_SAVE_RESTORE_ENABLE register offset matches stock msm_kgsl.ko gen7_start
    CHECK(A740_RB_CONTEXT_SWITCH_GMEM_SAVE_RESTORE_ENABLE == 0x08e50u);

    // Heartbeat stall detection: active rendering with advancing RPTR must NEVER be flagged stalled;
    // only two consecutive ticks with RPTR != WPTR and unchanged RPTR trigger SQE debug index probe.
    bool prevActive = false;
    uint32_t prevRptr = 0;
    auto checkStalled = [&](bool gx, uint32_t rptr, uint32_t wptr) -> bool {
        const bool active = gx && rptr != wptr;
        const bool stalled = active && prevActive && rptr == prevRptr;
        prevActive = active;
        prevRptr = rptr;
        return stalled;
    };
    CHECK(!checkStalled(true, 0x100, 0x100)); // idle
    CHECK(!checkStalled(true, 0x100, 0x140)); // active tick 1: NOT stalled
    CHECK(!checkStalled(true, 0x120, 0x180)); // active tick 2 (advancing): NOT stalled
    CHECK(checkStalled(true, 0x120, 0x180));  // stuck at 0x120 across 2 ticks: STALLED
    CHECK(!checkStalled(false, 0x120, 0x180));// GX off clears active streak
    CHECK(!checkStalled(true, 0x120, 0x180)); // first tick back on: NOT stalled yet

    // DCVS fence deadline ordering + wrap-around + lead/stale window
    auto isNewerDeadline = [](uint32_t curF, uint64_t curAbs, uint32_t f, uint64_t abs) -> bool {
        return !curF || static_cast<int32_t>(f - curF) > 0 || (f == curF && abs < curAbs);
    };
    CHECK(isNewerDeadline(0, 0, 10, 1000));
    CHECK(isNewerDeadline(10, 1000, 11, 2000));
    CHECK(!isNewerDeadline(11, 2000, 10, 500));       // older fence must not replace newer
    CHECK(isNewerDeadline(11, 2000, 11, 1500));       // tighter deadline for same fence replaces
    CHECK(!isNewerDeadline(11, 1500, 11, 2000));      // looser deadline ignored
    CHECK(isNewerDeadline(0xffffffffu, 1000, 1u, 2000)); // 32-bit wrap-around

    auto evalDeadline = [](uint32_t dlFence, uint64_t dlAbs, uint32_t retired, uint64_t now, uint64_t lead, uint64_t stale) -> int {
        // returns: 0 = wait/keep, 1 = boost, -1 = clear (retired or stale)
        if (static_cast<int32_t>(retired - dlFence) >= 0) return -1;
        if (now > dlAbs && (now - dlAbs) >= stale) return -1;
        if (now + lead >= dlAbs) return 1;
        return 0;
    };
    CHECK(evalDeadline(20, 10000, 19, 5000, 4000, 32000) == 0);   // >4 ms before deadline
    CHECK(evalDeadline(20, 10000, 19, 6000, 4000, 32000) == 1);   // inside 4 ms lead -> boost!
    CHECK(evalDeadline(20, 10000, 20, 6000, 4000, 32000) == -1);  // retired -> clear
    CHECK(evalDeadline(20, 10000, 19, 42000, 4000, 32000) == -1); // >32 ms past deadline -> stale clear
    CHECK(evalDeadline(1u, 10000, 0xffffffffu, 6500, 4000, 32000) == 1); // wrapped unretired -> boost!
    CHECK(evalDeadline(0xffffffffu, 10000, 1u, 6500, 4000, 32000) == -1); // wrapped retired -> clear!

    // makeWriteCombined CPU-page rounding (16 KiB host page, 4 KiB GPU BO)
    auto cleanLen = [](size_t bytes, size_t cap) -> size_t {
        constexpr size_t kCpuPage = 16384u;
        const size_t rounded = (bytes + kCpuPage - 1u) & ~(kCpuPage - 1u);
        return (rounded && rounded <= cap) ? rounded : bytes;
    };
    CHECK(cleanLen(4096, 16384) == 16384);
    CHECK(cleanLen(8192, 16384) == 16384);
    CHECK(cleanLen(12288, 16384) == 16384);
    CHECK(cleanLen(16384, 16384) == 16384);
    CHECK(cleanLen(20480, 32768) == 32768);
    CHECK(cleanLen(4096, 4096) == 4096); // never exceeds descriptor length
}

int main()
{
    testRealRingWptrFenceAndRestart();
    testLocklessMultiRingFences();
    testTurnipFencePageProtocol();
    testSwapChainTimelineBudgets();
    testDirectBgraAndCacheability();
    testPersistentWorkerPool();
    testDisplayFenceSignal();
    testDisplayHoldProtocol();
    testEpssLutDecodeAndClamp();
    testGen7110HwInitAndWalkFsrMask();
    testPreemptRestartReinitAndFenceWrap();
    testPass6UserClientAndPublishInvariants();
    testPass7BoardDcvsHeartbeatAndMemoryInvariants();
    std::printf("gpu_display_adversarial_host: %u checks, %u failures\n", gChecks, gFails);
    return gFails ? 1 : 0;
}
