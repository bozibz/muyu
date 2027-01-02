// SPDX-License-Identifier: BSD-2-Clause-Patent
// Who hears of the Metal driver's shared events: every listener once, in order, from as few threads as the kernel's calls allow, and
// none of them awake for nothing.
#include "../../userland/metal/driver/Notifications.h"

#include <atomic>
#include <cstdio>
#include <memory>
#include <random>
#include <thread>
#include <unistd.h>

namespace {

struct Machine {
    std::mutex lock;
    std::condition_variable moved;
    std::atomic<int> threads = 0, sleeps = 0;
};

struct Counter {
    uint64_t value = 0;
};

struct Kernel {
    using Event = std::shared_ptr<Counter>;
    using Alarm = std::shared_ptr<Counter>;
    static constexpr size_t mostPoints = 4;
    Machine *machine;

    uint64_t value(const Event &event) const {
        std::lock_guard held(machine->lock);
        return event->value;
    }
    Alarm makeAlarm() const { return std::make_shared<Counter>(); }
    void ring(const Alarm &alarm, uint64_t value) const { signal(alarm, value); }
    void signal(const Event &event, uint64_t value) const {
        { std::lock_guard held(machine->lock); event->value = value; }
        machine->moved.notify_all();
    }
    template <typename Points> bool sleep(const Points &points, const Alarm &alarm, uint64_t rung) const {
        std::unique_lock held(machine->lock);
        machine->sleeps++;
        machine->moved.wait(held, [&] {
            return alarm->value >= rung ||
                   std::ranges::any_of(points, [](const auto &point) { return point.event->value >= point.value; });
        });
        return true;
    }
    void start(std::function<void()> run) const {
        machine->threads++;
        std::thread(std::move(run)).detach();
    }
};

int failures;
void expect(const char *what, bool right) {
    if (right) return;
    failures++;
    fprintf(stderr, "%s: no\n", what);
}

// Never destroyed: the threads go on for as long as the process.
struct Listeners {
    Machine machine;
    Kernel kernel{&machine};
    Notifications<Kernel> notifications{kernel};
    std::vector<Kernel::Event> events;
    std::atomic<int> told = 0;

    explicit Listeners(size_t count) {
        for (size_t i = 0; i < count; i++) events.push_back(std::make_shared<Counter>());
    }
    void tell(size_t event, uint64_t value) { notifications.add(events[event], value, [this] { told++; }); }
    void wait(int count) {
        while (told < count) std::this_thread::yield();
    }
};

void whatIsPastIsToldAtOnce() {
    auto &all = *new Listeners(1);
    all.kernel.signal(all.events[0], 5);
    all.tell(0, 5);
    all.tell(0, 3);
    expect("both without a thread", all.told == 2 && !all.machine.threads);
}

void aLowerValueWakesTheThread() {
    auto &all = *new Listeners(2);
    std::vector<int> &order = *new std::vector<int>;
    const auto hear = [&](size_t event, uint64_t value, int name) {
        all.notifications.add(all.events[event], value, [&all, &order, name] { order.push_back(name); all.told++; });
    };
    hear(0, 10, 3);
    while (!all.machine.sleeps) std::this_thread::yield();
    hear(0, 4, 1);
    hear(0, 6, 2);
    hear(1, 1, 4);
    all.kernel.signal(all.events[0], 4);
    all.wait(1);
    all.kernel.signal(all.events[0], 12);
    all.wait(3);
    all.kernel.signal(all.events[1], 1);
    all.wait(4);
    expect("each at its value", order == std::vector{1, 2, 3, 4});
    expect("one thread", all.machine.threads == 1);
}

void moreEventsThanACallCanName() {
    auto &all = *new Listeners(3 * Kernel::mostPoints + 1);
    for (size_t event = 0; event < all.events.size(); event++)
        for (uint64_t value = 1; value <= 3; value++) all.tell(event, value);
    expect("a thread for each call", all.machine.threads == 4);
    for (const Kernel::Event &event : all.events) all.kernel.signal(event, 3);
    all.wait(int(3 * all.events.size()));
    for (size_t event = 0; event < all.events.size(); event++) all.tell(event, 4);
    for (const Kernel::Event &event : all.events) all.kernel.signal(event, 4);
    all.wait(int(4 * all.events.size()));
    expect("which are used again", all.machine.threads == 4);
}

void nobodyListens() {
    auto &all = *new Listeners(1);
    all.tell(0, 1);
    all.kernel.signal(all.events[0], 1);
    all.wait(1);
    usleep(20000);                                     // for the thread to find nothing left
    const int sleeps = all.machine.sleeps;
    for (uint64_t value = 2; value < 100; value++) all.kernel.signal(all.events[0], value);
    usleep(20000);
    expect("the thread sleeps on, outside of the kernel", all.machine.sleeps == sleeps);
    all.tell(0, 100);
    all.kernel.signal(all.events[0], 100);
    all.wait(2);
}

// As it is released, a client's object may take a lock that the client holds while it asks for a notification.
void whatANoticeHoldsMayListenAsItGoes() {
    auto &all = *new Listeners(1);
    auto &released = *new std::atomic<bool>;
    std::shared_ptr<Listeners> held(&all, [&released](Listeners *all) {
        all->tell(0, 2);
        released = true;
    });
    all.notifications.add(all.events[0], 1, [&all, held = std::move(held)] { all.told++; });
    all.kernel.signal(all.events[0], 1);
    while (!released) std::this_thread::yield();
    all.kernel.signal(all.events[0], 2);
    all.wait(2);
}

void everyoneOnce() {
    constexpr int rounds = 2000;
    auto &all = *new Listeners(6);
    std::vector<std::thread> threads;
    for (size_t event = 0; event < all.events.size(); event++) {
        threads.emplace_back([&all, event] {
            std::mt19937 random(unsigned(event) + 1);
            for (int i = 0; i < rounds; i++) all.tell(event, 1 + random() % rounds);
        });
        threads.emplace_back([&all, event] {
            for (uint64_t value = 1; value <= rounds; value++) all.kernel.signal(all.events[event], value);
        });
    }
    for (std::thread &thread : threads) thread.join();
    const int count = rounds * int(all.events.size());
    all.wait(count);
    usleep(20000);
    expect("and nobody twice", all.told == count);
}

}  // namespace

int main() {
    alarm(60);                                         // a deadlock is a failure
    whatIsPastIsToldAtOnce();
    aLowerValueWakesTheThread();
    moreEventsThanACallCanName();
    nobodyListens();
    whatANoticeHoldsMayListenAsItGoes();
    everyoneOnce();
    fflush(stderr);
    _exit(failures != 0);                              // with the threads still asleep
}
