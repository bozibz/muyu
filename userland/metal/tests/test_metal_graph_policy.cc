// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../driver/MuyuGraphPolicy.h"
#include <cassert>
#include <cstdio>
#include <limits>

using namespace muyu;
static Trial ok(uint64_t ns) { return {Observation::Valid, ns}; }

static void window(GraphPolicy &p, uint64_t cost, unsigned losses = 0, uint64_t spike = 0) {
    assert(p.state() == Route::Probe);
    p.observe(ok(50000), ok(1000000)); // warmup must have no vote
    assert(p.samples() == 0 && p.decisions == 0);
    for (unsigned i = 0; i < 8; ++i) {
        Order order = p.order();
        assert(order.gpu && order.neural && order.neuralFirst == bool(i % 2));
        p.observe(ok(1000), ok(i == 7 && spike ? spike : i < losses ? 1001 : cost));
        if (i < 7) assert(p.state() == Route::Probe);
    }
    assert(p.gpuMedian == 1000 && p.decisions == 1);
}

int main() {
    GraphPolicy disabled(false);
    for (unsigned i = 0; i < 100; ++i) {
        assert(!disabled.order().neural && disabled.order().gpu);
        disabled.observe(ok(10), {});
    }
    GraphPolicy fast(true), borderline(true), slow(true), jitter(true), tail(true);
    window(fast, 890);
    window(borderline, 950, 2);
    window(slow, 951);
    window(jitter, 850, 3);
    window(tail, 850, 0, 1201);
    assert(fast.state() == Route::Neural && borderline.state() == Route::Neural);
    assert(slow.state() == Route::GPU && jitter.state() == Route::GPU && tail.state() == Route::GPU);
    assert(!fast.order().gpu && fast.order().neuralFirst);
    assert(!slow.order().neural);
    fast.observe({}, ok(2001));
    assert(fast.state() == Route::Probe);
    for (int i = 0; i < 32; ++i) {
        assert(slow.order().gpu && !slow.order().neural);
        slow.observe(ok(1000), {});
    }
    assert(slow.order().neural && slow.order().gpu);
    slow.observe(ok(1000), ok(800));
    assert(slow.state() == Route::Probe);
    for (int i = 0; i < 9; ++i)
        slow.observe(ok(1000), ok(800));
    assert(slow.state() == Route::Neural && slow.decisions == 2);
    slow.observe({}, {Observation::Failed, 0});
    assert(slow.state() == Route::GPU);
    for (int i = 0; i < 32; ++i)
        slow.observe(ok(1000), {});
    assert(slow.state() == Route::Probe);
    GraphPolicy retained(true);
    window(retained, 700);
    for (unsigned cycle = 0; cycle < 2; ++cycle) {
        for (unsigned i = 0; i < 32; ++i) {
            assert(!retained.order().gpu && retained.order().neural);
            retained.observe({}, ok(900));
        }
        auto order = retained.order();
        assert(order.gpu && order.neural && order.neuralFirst == bool(cycle & 1));
        retained.observe(ok(1000), ok(cycle == 0 ? 900 : 951));
    }
    assert(retained.state() == Route::Probe && retained.samples() == 0 && !retained.gpuMedian);
    for (auto issue : {Observation::Timeout, Observation::Mismatch}) {
        GraphPolicy bad(true);
        window(bad, 700);
        bad.observe(ok(999), {issue, 100});
        assert(bad.state() == Route::Disabled);
        for (int i = 0; i < 64; ++i) {
            bad.observe(ok(1), {});
            assert(!bad.order().neural);
        }
    }
    GraphPolicy both(true), timing(true), overflow(true);
    both.observe({Observation::Failed, 1}, ok(50));
    assert(both.state() == Route::GPU && !both.order().neural);
    timing.observe(ok(10), ok(0));
    assert(!timing.order().neural);
    uint64_t top = std::numeric_limits<uint64_t>::max();
    for (unsigned i = 0; i < 9; ++i)
        overflow.observe(ok(top), ok(top - 1));
    assert(overflow.state() == Route::GPU && overflow.gpuMedian == top);
    puts("PASS: alternating warm pairs, speed and tail gates, quarantine, expiry and overflow");
}
