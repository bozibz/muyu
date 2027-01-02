// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include <thread>
#include <type_traits>
#include <vector>
#include "../backend/a735_geometry.h"

using namespace tu_a735;
using Choice = History::Choice;

static void coverage() {
    static_assert(std::is_trivial_v<Work> && std::is_trivially_copyable_v<Work>);
    assert(parse(nullptr) == Mode::Auto && parse("auto") == Mode::Auto);
    assert(parse("off") == Mode::Bandwidth && parse("typo") == Mode::Bandwidth);
    assert(parse("sysmem") == Mode::Sysmem && parse("gmem") == Mode::Gmem && parse("trace") == Mode::Trace);
    Pass p{0x43030b00u, 1, 0, 1, 1, true, true, false, false, false, false, false, false, false};
    assert(p.eligible());
    for (bool *f : {&p.clear, &p.depth, &p.load, &p.msaa, &p.transient, &p.fetch, &p.query, &p.transformFeedback, &p.special}) {
        *f = !*f;
        assert(!p.eligible());
        *f = !*f;
    }
    for (uint32_t *n : {&p.layers, &p.views, &p.subpasses, &p.colors}) {
        const uint32_t saved = *n;
        *n = 2;
        assert(!p.eligible());
        *n = saved;
    }
    p.chip = 0x43050b00;
    assert(!p.eligible());

    constexpr uint64_t pixels = 1024u * 640u;
    Work w{}, secondary{};
    w.record(153600, 1, 2, 13);
    assert(!w.dense(1, pixels, 4));
    secondary.record(153600, 1, 2, 13);
    secondary.record(153600, 1, 2, 13);
    w.merge(secondary);
    assert(w.indices == 460800 && w.draws == 3 && w.programs == 39 && w.indexTypes == 4);
    assert(w.dense(3, pixels, 3) && w.dense(3, pixels, 48));
    assert(!w.dense(4, pixels, 4) && !w.dense(3, 0, 4) && !w.dense(3, pixels, 1) && !w.dense(3, pixels, 49));
    w.record(0, 1, 2, 0);
    w.record(1024, 0, 2, 0);
    w.record(1024, 1, 32, 0);
    assert(w.draws == 3 && w.indices == 460800);
    w.record(UINT32_MAX, UINT32_MAX, 1, 0);
    assert(w.indices == UINT32_MAX && !w.dense(4, pixels, 4));
    Work edge{};
    edge.record(4096, 8, 1, 1);
    assert(edge.dense(1, 131072, 2) && !edge.dense(1, 131073, 2));
    edge.merge(w);
    assert(!edge.dense(5, pixels, 4));
    assert(elapsed(130, 200, 100, 120) == 90);
    assert(elapsed(100, 160, 0, 0) == 60);
    assert(elapsed(150, 300, 100, 250) == 200);  // partial overlap
    assert(elapsed(150, 200, 100, 300) == 200);  // bin spans render
    assert(elapsed(100, 300, 150, 200) == 200);  // render spans bin
    assert(elapsed(100, 300, 100, 300) == 200);
    assert(elapsed(200, 300, 100, 200) == 200);
    assert(elapsed(1, UINT32_MAX, 1, UINT32_MAX) == UINT32_MAX - 1u);
    assert(!elapsed(1, UINT32_MAX, UINT32_MAX, UINT64_C(1) + UINT32_MAX + 4u));
    assert(!elapsed(0, 50, 0, 0) && !elapsed(150, 140, 0, 0) && !elapsed(50, 100, 1, 0));
    assert(!elapsed(50, 100, 30, 29) && !elapsed(1, UINT64_MAX, 1, UINT64_MAX));
}

static void history(uint32_t sysmem, uint32_t gmem, Choice winner) {
    History h;
    unsigned direct = 0, tiled = 0, probes = 0;
    for (unsigned i = 0; i < 512; ++i) {
        const auto d = h.next();
        if (d.sample) {
            ++probes;
            unsigned n = d.sysmem ? ++direct : ++tiled;
            const uint32_t duration = d.sysmem ? sysmem : gmem;
            // A pair of wild outliers cannot swamp the median.
            h.complete(d.sysmem, n == 2 ? 900000u : n == 4 ? 2u : duration);
        } else {
            assert(i >= 10);
            assert(d.baseline == (winner == Choice::Baseline));
            if (!d.baseline) assert(d.sysmem == (winner == Choice::Direct));
        }
    }
    assert(h.current() == winner && direct == tiled && probes == 16);
    printf("geometry policy: simulated ticks direct=%u tiled=%u choice=%u probes=%u/512\n",
           sysmem, gmem, unsigned(winner), probes);
    // A sustained inversion should undo a prior choice.
    for (unsigned i = 0; i < 640; ++i) {
        const auto d = h.next();
        if (d.sample) h.complete(d.sysmem, d.sysmem ? gmem : sysmem);
    }
    assert(h.current() == (winner == Choice::Direct ? Choice::Tiled :
                           winner == Choice::Tiled ? Choice::Direct : Choice::Baseline));
}

static void concurrency() {
    History h;
    std::atomic<unsigned> probes{0};
    std::vector<std::thread> workers;
    for (unsigned i = 0; i < 8; ++i) workers.emplace_back([&] {
        for (unsigned j = 0; j < 64; ++j) {
            const auto d = h.next();
            if (d.sample) ++probes;
            else assert(d.baseline);
        }
    });
    for (auto &w : workers) w.join();
    // Even without a completion for 512 passes, no more than 32 initial
    // probes plus the three scheduled pairs can be queued.
    assert(probes == 38);
    for (unsigned i = 0; i < 4; ++i) h.complete(false, 0);
    assert(h.current() == Choice::Baseline);
    for (unsigned i = 0; i < 5; ++i) {
        h.complete(true, 4000);
        h.complete(false, 2000);
    }
    assert(h.current() == Choice::Tiled);
}

int main() {
    coverage();
    history(900, 1000, Choice::Direct);
    history(1000, 900, Choice::Tiled);
    history(901, 1000, Choice::Baseline);
    history(2500, 2500, Choice::Baseline);
    concurrency();
    puts("A735 geometry policy: PASS (simulated timing only)");
}
