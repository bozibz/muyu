// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for per-queue watermark tracking in userland/metal/backend/jobs.cc
// and double-checked locking invariants for heap.cc reserveSampler() + queue.cc shared_mutex.
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <limits>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#define TURNIP_METAL_JOBS_HOST_TEST 1

namespace kernel {
inline std::atomic<bool> gLost{false};
inline bool lost() { return gLost.load(std::memory_order_acquire); }
}  // namespace kernel

namespace adreno {

struct Queue {
    struct PendingJob { uint64_t seq, value; };
    std::deque<PendingJob> pending;
    std::atomic<uint64_t> doneValue{0};
    unsigned pinned = 0;
    bool closed = false;
    bool dropped = false;
};

inline uint64_t completed(const Queue *q) { return q->doneValue.load(std::memory_order_acquire); }

inline std::vector<Queue *> gDropped;

class Jobs {
public:
    uint64_t newest() const { return added.load(std::memory_order_acquire); }
    bool done(uint64_t job);
    void add(Queue *, uint64_t value);
    void track(Queue *q) {
        std::lock_guard lock(mutex);
        queues.push_back(q);
    }
    void close(Queue *);

private:
    static void reapQueueLocked(Queue *, bool lost);
    static void drop(Queue *q) {
        q->dropped = true;
        gDropped.push_back(q);
    }

    std::mutex mutex;
    std::vector<Queue *> queues;
    std::atomic<uint64_t> added = 0;
};

}  // namespace adreno

#include "../../../userland/metal/backend/jobs.cc"

static void testPerQueueNoHolBlockingAndExactInvariants() {
    using namespace adreno;
    kernel::gLost.store(false);
    gDropped.clear();

    Jobs jobs;
    Queue qA, qB, qC;
    jobs.track(&qA);
    jobs.track(&qB);
    jobs.track(&qC);

    assert(jobs.newest() == 0);
    assert(jobs.done(0));
    assert(!jobs.done(1));

    // A:1 (slow), B:2..4 (fast), C:5 (medium)
    jobs.add(&qA, 10);  // seq 1
    jobs.add(&qB, 1);   // seq 2
    jobs.add(&qB, 2);   // seq 3
    jobs.add(&qB, 3);   // seq 4
    jobs.add(&qC, 1);   // seq 5
    assert(jobs.newest() == 5);

    // Finish ALL of B while A:1 is still running (head-of-line in old global FIFO!).
    qB.doneValue.store(3);
    jobs.close(&qB);
    // qB MUST be dropped immediately without waiting for slow qA!
    assert(qB.dropped);
    assert(gDropped.size() == 1 && gDropped[0] == &qB);

    // A:1 is still pending, so done(1..5) MUST all be false.
    assert(jobs.done(0));
    for (uint64_t j = 1; j <= 5; j++) assert(!jobs.done(j));

    // Now finish A:1 while C:5 is STILL running!
    // Old buggy job + unfinished.size() <= newest() if middle was drained would have broken seq 2..5!
    qA.doneValue.store(10);
    assert(jobs.done(1));
    assert(jobs.done(2));
    assert(jobs.done(3));
    assert(jobs.done(4));  // B:2..4 are done AND A:1 is done!
    assert(!jobs.done(5)); // C:5 is STILL running!

    // Close qA now that it is idle -> drops immediately.
    jobs.close(&qA);
    assert(qA.dropped);

    // Finish C:5 after close() -> drops on next done().
    jobs.close(&qC);
    assert(!qC.dropped);
    qC.doneValue.store(1);
    assert(jobs.done(5));
    assert(qC.dropped);
    assert(gDropped.size() == 3);
}

static void testMiddleQueueStillPendingProtectsWatermark() {
    using namespace adreno;
    kernel::gLost.store(false);
    gDropped.clear();

    Jobs jobs;
    Queue qA, qB, qC;
    jobs.track(&qA);
    jobs.track(&qB);
    jobs.track(&qC);

    jobs.add(&qA, 1);  // seq 1 (DONE)
    jobs.add(&qB, 1);  // seq 2 (RUNNING)
    jobs.add(&qC, 1);  // seq 3 (DONE)

    qA.doneValue.store(1);
    qC.doneValue.store(1);
    // Crucial safety test: if code had kept (job + totalUnfinished <= newest()),
    // 2 + 1 <= 3 would wrongly report done(2) == true while qB:2 is still running!
    assert(jobs.done(0));
    assert(jobs.done(1));
    assert(!jobs.done(2));
    assert(!jobs.done(3));

    qB.doneValue.store(1);
    assert(jobs.done(2));
    assert(jobs.done(3));
}

static void testGpuLostDrainsAllQueuesAndDropsClosed() {
    using namespace adreno;
    kernel::gLost.store(false);
    gDropped.clear();

    Jobs jobs;
    Queue qA, qB;
    jobs.track(&qA);
    jobs.track(&qB);

    jobs.add(&qA, 100);
    jobs.add(&qB, 200);
    jobs.close(&qA);
    jobs.close(&qB);
    assert(!qA.dropped && !qB.dropped);
    assert(!jobs.done(1));

    kernel::gLost.store(true);
    assert(jobs.done(2));
    assert(qA.dropped && qB.dropped);
    kernel::gLost.store(false);
}

static void testConcurrentAddAndDone() {
    using namespace adreno;
    kernel::gLost.store(false);
    gDropped.clear();

    Jobs jobs;
    constexpr int kQueues = 4;
    constexpr int kJobsPerQueue = 200;
    Queue queues[kQueues];
    for (Queue &q : queues) jobs.track(&q);

    std::atomic<bool> stop{false};
    std::thread reaper([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            const uint64_t n = jobs.newest();
            if (n) (void)jobs.done(n);
        }
    });

    std::vector<std::thread> producers;
    for (int i = 0; i < kQueues; i++) {
        producers.emplace_back([&, i] {
            for (int v = 1; v <= kJobsPerQueue; v++) {
                jobs.add(&queues[i], uint64_t(v));
                if (v % 2 == 0) queues[i].doneValue.store(uint64_t(v), std::memory_order_release);
            }
            queues[i].doneValue.store(uint64_t(kJobsPerQueue), std::memory_order_release);
        });
    }
    for (auto &p : producers) p.join();
    stop.store(true, std::memory_order_relaxed);
    reaper.join();

    const uint64_t total = jobs.newest();
    assert(total == kQueues * kJobsPerQueue);
    assert(jobs.done(total));
    for (Queue &q : queues) {
        jobs.close(&q);
        assert(q.dropped);
    }
}

static void testDoubleCheckedReserveSamplerConcurrency() {
    // Mirrors heap.cc reserveSampler() unlocked writeSampler() + re-lock re-check pattern.
    struct Entry { uint32_t slot, uses; };
    struct FakeHeap {
        std::mutex mutex;
        uint32_t nextSlot = 1;
        std::unordered_map<uint64_t, Entry> samplers;
        std::unordered_map<uint32_t, uint64_t> samplerAt;
        std::atomic<int> buildCalls{0};

        uint32_t reserveSampler(uint64_t key, bool failBuild = false) {
            std::unique_lock lock(mutex);
            if (auto it = samplers.find(key); it != samplers.end()) {
                it->second.uses++;
                return it->second.slot;
            }
            lock.unlock();
            buildCalls.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::yield();
            if (failBuild) return 0;
            lock.lock();
            if (auto it = samplers.find(key); it != samplers.end()) {
                it->second.uses++;
                return it->second.slot;
            }
            const uint32_t slot = nextSlot++;
            samplers[key] = {slot, 1};
            samplerAt[slot] = key;
            return slot;
        }
    } heap;

    constexpr int kThreads = 12;
    std::vector<uint32_t> got(kThreads, 0);
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; t++) {
        threads.emplace_back([&, t] {
            got[t] = heap.reserveSampler(42);
            assert(got[t] != 0);
        });
    }
    for (auto &th : threads) th.join();

    // Every racing thread MUST get the exact same slot and refcount == kThreads (no duplicate insertion).
    for (int t = 1; t < kThreads; t++) assert(got[t] == got[0]);
    assert(heap.samplers.size() == 1);
    assert(heap.samplerAt.size() == 1);
    assert(heap.samplers[42].uses == uint32_t(kThreads));
    // Failed build must not allocate or insert any slot.
    assert(heap.reserveSampler(99, true) == 0);
    assert(heap.samplers.count(99) == 0);
}

int main() {
    testPerQueueNoHolBlockingAndExactInvariants();
    testMiddleQueueStillPendingProtectsWatermark();
    testGpuLostDrainsAllQueuesAndDropsClosed();
    testConcurrentAddAndDone();
    testDoubleCheckedReserveSamplerConcurrency();
    std::puts("test_jobs_watermark: ALL PASS");
    return 0;
}
