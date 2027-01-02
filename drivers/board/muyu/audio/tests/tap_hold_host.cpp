// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic backend counts only. No devices, services or audio.
#include "output/TapHold.h"
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

namespace {
using muyuaudio::TapHold;

#define CHECK(test) do { if (!(test)) { \
    std::fprintf(stderr, "tap hold regression at line %d\n", __LINE__); \
    std::exit(1); \
} } while (false)

struct Backend {
    std::atomic<int> clients{0}, opens{0}, closes{0};
    int operator()(int delta) {
        if (delta == 1) {
            ++opens;
            return ++clients;
        }
        CHECK(delta == -1);
        ++closes;
        const int n = --clients;
        CHECK(n >= 0);
        return n;
    }
};

void normalAndRefused() {
    Backend backend;
    TapHold first, second, stopped;
    CHECK(first.acquire(backend) == 1);
    CHECK(!first.acquire(backend));
    CHECK(second.acquire(backend) == 2);
    CHECK(first.release(backend) == 1);
    CHECK(first.release(backend) < 0 && !first.acquire(backend));
    CHECK(stopped.release(backend) < 0 && !stopped.acquire(backend));
    CHECK(backend.clients == 1 && backend.opens == 2 && backend.closes == 1);

    for (int result : {0, -1}) {
        TapHold refused;
        int calls = 0;
        CHECK(!refused.acquire([&](int delta) {
            CHECK(delta == 1);
            ++calls;
            return result; // backend did not take a reference
        }));
        CHECK(calls == 1 && refused.release(backend) < 0);
        CHECK(backend.clients == 1 && backend.closes == 1);
    }
    CHECK(second.release(backend) == 0);
    CHECK(second.release(backend) < 0 && backend.opens == backend.closes);
}

// Stop on either side of the backend increment, before the acquire call
// can publish ownership. Leave a second client alive throughout the race.
void stopWhileOpening(bool incrementFirst, bool refused) {
    Backend backend;
    TapHold incumbent, incoming;
    CHECK(incumbent.acquire(backend) == 1);
    std::mutex mutex;
    std::condition_variable cv;
    bool paused = false, resume = false;
    int result = -1;
    std::thread opener([&] {
        result = incoming.acquire([&](int delta) {
            if (delta == -1) return backend(-1);
            CHECK(delta == 1);
            int count = 0;
            if (incrementFirst && !refused) count = backend(1);
            {
                std::unique_lock lock(mutex);
                paused = true;
                cv.notify_all();
                cv.wait(lock, [&] { return resume; });
            }
            if (!incrementFirst && !refused) count = backend(1);
            return count;
        });
    });
    {
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return paused; });
        CHECK(!incoming.acquire(backend));
        CHECK(incoming.release(backend) < 0);
        CHECK(incoming.release(backend) < 0);
        CHECK(backend.clients == (incrementFirst && !refused ? 2 : 1));
        CHECK(backend.closes == 0);
        resume = true;
    }
    cv.notify_all();
    opener.join();
    CHECK(result == 0 && incoming.release(backend) < 0);
    CHECK(backend.clients == 1 && backend.opens == (refused ? 1 : 2));
    CHECK(backend.closes == (refused ? 0 : 1));
    CHECK(incumbent.release(backend) == 0 && backend.opens == backend.closes);
}

void concurrentClose() {
    Backend backend;
    TapHold incumbent, retiring;
    CHECK(incumbent.acquire(backend) == 1 && retiring.acquire(backend) == 2);
    int a = -2, b = -2;
    std::thread close([&] { a = retiring.release(backend); });
    std::thread stop([&] { b = retiring.release(backend); });
    close.join();
    stop.join();
    CHECK((a == 1 && b == -1) || (a == -1 && b == 1));
    CHECK(backend.clients == 1 && backend.closes == 1);
    CHECK(incumbent.release(backend) == 0 && backend.opens == backend.closes);
}

} // namespace

int main() {
    normalAndRefused();
    stopWhileOpening(false, false);
    stopWhileOpening(true, false);
    stopWhileOpening(false, true);
    concurrentClose();
    std::puts("TapHold: independent clients, cancellation, rollback and concurrent release passed");
}
