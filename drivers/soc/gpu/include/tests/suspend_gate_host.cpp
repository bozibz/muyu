/* SPDX-License-Identifier: MIT */
// Host unit tests for NativeAdrenoSuspendGate.h:
//   - Exhaustive truth table for decide(paused, failed, allowWait)
//   - Exhaustive truth table for mailboxPreTickWait(mailboxPaused, suspendPaused, suspendFailed)
//   - Multithreaded wake-race simulation matching WindowServer racing MuyuGpu::setPowerState(kOn)
#include <assert.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdio.h>
#include <thread>
#include <vector>

#include "NativeAdrenoSuspendGate.h"

using namespace native_adreno_suspend_gate;

namespace {

static void testDecisionTruthTable()
{
    assert(kResumeWaitBudgetMs == 5000u);

    // failed == true always fails immediately regardless of paused/allowWait.
    assert(decide(false, true, false) == Action::FailNotReady);
    assert(decide(false, true, true) == Action::FailNotReady);
    assert(decide(true, true, false) == Action::FailNotReady);
    assert(decide(true, true, true) == Action::FailNotReady);

    // !paused && !failed always proceeds immediately.
    assert(decide(false, false, false) == Action::Proceed);
    assert(decide(false, false, true) == Action::Proceed);

    // paused && !failed waits only when allowWait is true (direct user-client calls).
    assert(decide(true, false, true) == Action::Wait);
    assert(decide(true, false, false) == Action::FailNotReady);

    puts("PASS: suspend gate decide() truth table (all 8 combinations)");
}

static void testMailboxPreTickWaitTruthTable()
{
    // gMailboxPaused always waits on mailbox event first.
    assert(mailboxPreTickWait(true, false, false) == MailboxWait::WaitMailbox);
    assert(mailboxPreTickWait(true, false, true) == MailboxWait::WaitMailbox);
    assert(mailboxPreTickWait(true, true, false) == MailboxWait::WaitMailbox);
    assert(mailboxPreTickWait(true, true, true) == MailboxWait::WaitMailbox);

    // Wake gap: gMailboxPaused=0, gSuspendPaused=1, gSuspendFailed=0 waits on suspend event.
    assert(mailboxPreTickWait(false, true, false) == MailboxWait::WaitSuspend);

    // Permanent failure or fully active: never sleep before tick.
    assert(mailboxPreTickWait(false, true, true) == MailboxWait::None);
    assert(mailboxPreTickWait(false, false, true) == MailboxWait::None);
    assert(mailboxPreTickWait(false, false, false) == MailboxWait::None);

    puts("PASS: mailboxPreTickWait() truth table (all 8 combinations)");
}

struct GateSim {
    std::mutex mu;
    std::condition_variable cv;
    std::atomic<bool> paused{false};
    std::atomic<bool> failed{false};

    void setPaused(bool p)
    {
        std::lock_guard<std::mutex> lk(mu);
        paused.store(p, std::memory_order_release);
        if (!p) cv.notify_all();
    }

    void setFailed(bool f)
    {
        std::lock_guard<std::mutex> lk(mu);
        failed.store(f, std::memory_order_release);
        if (f) cv.notify_all();
    }

    bool waitProceed(bool allowWait, uint32_t budgetMs)
    {
        auto act = decide(paused.load(std::memory_order_acquire),
                          failed.load(std::memory_order_acquire),
                          allowWait);
        if (act == Action::Proceed) return true;
        if (act == Action::FailNotReady) return false;

        std::unique_lock<std::mutex> lk(mu);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(budgetMs);
        for (;;) {
            act = decide(paused.load(std::memory_order_acquire),
                         failed.load(std::memory_order_acquire),
                         allowWait);
            if (act != Action::Wait) break;
            if (cv.wait_until(lk, deadline) == std::cv_status::timeout) break;
        }
        return decide(paused.load(std::memory_order_acquire),
                      failed.load(std::memory_order_acquire),
                      allowWait) == Action::Proceed;
    }
};

static void testWakeRaceWaitsAndProceeds()
{
    // Simulate WindowServer calling BoMap/Submit/WaitFence while MuyuGpu::setPowerState(kOn)
    // is still executing muyu_gpu_pm_resume() (gSuspendPaused=1, gSuspendFailed=0).
    GateSim sim;
    sim.setPaused(true);

    std::atomic<int> passed{0};
    std::vector<std::thread> waiters;
    for (int i = 0; i < 4; ++i) {
        waiters.emplace_back([&]() {
            if (sim.waitProceed(true, 1000u))
                passed.fetch_add(1, std::memory_order_relaxed);
        });
    }

    // Mailbox poller tick (allowWait=false) MUST NOT block while suspending.
    const auto mbStart = std::chrono::steady_clock::now();
    assert(!sim.waitProceed(false, 1000u));
    const auto mbMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - mbStart).count();
    assert(mbMs < 100);

    // Finish async resume after 30 ms -> all 4 waiters wake and succeed.
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    sim.setPaused(false);
    for (auto &t : waiters) t.join();
    assert(passed.load() == 4);

    puts("PASS: concurrent wake-race waiters proceed on setPaused(false); mailbox never blocks");
}

static void testFatalFailureWakesImmediately()
{
    // Simulate restoreCxAndClocks() failure: gSuspendPaused stays 1, setSuspendFailed(true) fires.
    // Waiters MUST wake immediately (far below budgetMs) and fail with NotReady.
    GateSim sim;
    sim.setPaused(true);

    std::atomic<bool> ok{true};
    const auto t0 = std::chrono::steady_clock::now();
    std::thread waiter([&]() {
        ok.store(sim.waitProceed(true, 2000u), std::memory_order_release);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    sim.setFailed(true);
    waiter.join();

    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    assert(!ok.load());
    assert(elapsedMs < 500);

    puts("PASS: setFailed(true) wakes sleeping waiters immediately without waiting for timeout");
}

static void testBoundedTimeoutWhenStuck()
{
    GateSim sim;
    sim.setPaused(true);
    const auto t0 = std::chrono::steady_clock::now();
    assert(!sim.waitProceed(true, 40u));
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    assert(elapsedMs >= 35 && elapsedMs < 500);

    puts("PASS: bounded timeout returns NotReady when resume never clears pause");
}

}  // namespace

int main()
{
    testDecisionTruthTable();
    testMailboxPreTickWaitTruthTable();
    testWakeRaceWaitsAndProceeds();
    testFatalFailureWakesImmediately();
    testBoundedTimeoutWhenStuck();
    return 0;
}
