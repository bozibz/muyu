// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host only. Synthetic elapsed times and event allocations, no display I/O.
#include "../../drivers/board/muyu/sensors/MuyuAlsDelivery.h"
#include "../../drivers/soc/display/NativeGopDisplay/GopBrightnessQueue.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

static void checkAls() {
    using muyusensors::AlsDelivery;
    MuyuAlsHidFilter filter{};
    muyu_als_hid_filter_init(&filter, 250001);
    AlsDelivery q;
    q.submit(100, 100, 12, false);
    auto first = q.prepare(filter, false, 0, 1);
    assert(first.emit && !filter.has_dispatched);
    assert(!q.finish(first, filter, false) && first.delayMs == 10 && q.valid && !filter.has_dispatched);
    auto retry = q.prepare(filter, false, 0, 11);
    assert(q.finish(retry, filter, true) && !q.valid && filter.last_lux == 100);
    q.submit(100, 100, 12, false);
    assert(!q.prepare(filter, false, 0, 210).emit && !q.valid);

    // Fractional milliseconds round up, not down. A later report
    // supersedes a candidate without prematurely changing the deadband.
    q.submit(200, 200, 1, false);
    auto limited = q.prepare(filter, false, 0, 261);
    assert(!limited.emit && limited.delayMs == 1 && q.valid);
    auto old = q.prepare(filter, false, 0, 262);
    assert(old.emit);
    q.submit(300, 300, 2, false);
    assert(!q.finish(old, filter, true) && filter.last_lux == 100 && q.valid);
    auto next = q.prepare(filter, false, 0, 263);
    muyu_als_hid_filter_set_interval(&filter, 50000);
    assert(q.finish(next, filter, true) && filter.last_lux == 300 && filter.report_interval_us == 50000);

    // A colour transition immediately delivers even with unchanged lux.
    q.submit(300, 300, 2, false);
    auto color = q.prepare(filter, true, 5000, 264);
    assert(q.finish(color, filter, true) && filter.last_has_color);
    q.submit(400, 400, 2, false);
    auto pending = q.prepare(filter, true, 5100, 324);
    q.refresh();
    assert(!q.finish(pending, filter, true));
    auto fallback = q.prepare(filter, false, 0, 325);
    assert(q.finish(fallback, filter, true) && !filter.last_has_color && filter.last_lux == 400);

    // Stop retrying on persistent allocation failure. A fresh identical
    // reading remains eligible. Source invalidation cancels an old ticket.
    q.submit(700, 700, 2, false);
    for (unsigned i = 0; i < 3; ++i) {
        auto fail = q.prepare(filter, false, 0, 500+i*50);
        assert(fail.emit && !q.finish(fail, filter, false));
        assert(fail.delayMs == (i == 0 ? 10u : i == 1 ? 40u : 0u));
    }
    assert(!q.valid && filter.last_lux == 400);
    q.submit(700, 700, 2, false);
    auto fresh = q.prepare(filter, false, 0, 700);
    assert(fresh.emit);
    q.clear();
    assert(!q.finish(fresh, filter, true) && filter.last_lux == 400);
    assert(muyusensors::currentService(true, 3, 4, 3, 4));
    assert(!muyusensors::currentService(true, 3, 4, 3, 1));
    assert(!muyusensors::currentService(true, 3, 4, 2, 4));
    assert(!muyusensors::currentService(false, 3, 4, 3, 4));
}

static void checkBrightness() {
    using gopbrightness::Queue;
    Queue q;
    assert(!q.hasWork());
    q.submit(0);
    assert(q.take(10, -1) == 0);
    q.complete(10, false, true);
    assert(q.hasWork() && q.take(25, -1) == Queue::none);
    assert(q.take(26, -1) == 0);
    q.complete(26, true, false);
    assert(!q.hasWork() && q.recovered == 1);
    q.submit(0);
    assert(q.take(27, 0) == Queue::none && !q.hasWork());
    q.submit(10);
    assert(q.take(30, 0) == 10);
    q.submit(20); // newer submission while the previous callout is in progress
    q.complete(30, false, true);
    assert(q.take(31, 0) == 20);
    q.complete(31, false, true);
    q.submit(0); // cancel pending change by restoring the last accepted value
    assert(q.take(32, 0) == Queue::none && !q.hasWork());

    q.submit(55);
    for (unsigned ms : {100u, 116u, 180u, 436u, 1460u}) {
        assert(q.take(ms, 0) == 55);
        q.complete(ms, false, true);
    }
    assert(!q.hasWork() && q.abandoned == 1);
    q.submit(60);
    assert(q.take(1500, 0) == 60);
    q.complete(1500, false, true);
    assert(q.take(3501, 0) == Queue::none && q.abandoned == 2);
    q.submit(70);
    assert(q.take(3600, 0) == 70);
    q.complete(3600, false, false);
    assert(!q.hasWork() && q.abandoned == 3);
}

int main() {
    checkAls();
    checkBrightness();
    std::puts("ALS allocation, replacement, colour fallback, report interval and brightness retry checks passed");
}
