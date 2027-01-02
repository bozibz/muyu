// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../workloads_cpu.h"
#include <cassert>
#include <cstdio>
int main() {
    using namespace muyu::workloads;
    Grid blocked(0);
    blocked.free.fill(0);
    assert(blocked.shortest() == Grid::unreachable && blocked.search().length == Grid::unreachable);
    blocked.free.fill(1);
    assert(blocked.shortest() == 254 && blocked.search().length == 254);
    for (unsigned i=1; i<=32; ++i) {
        const Grid grid(i);
        assert(grid.search().length == grid.shortest() && grid.shortest() != Grid::unreachable);
    }
    const auto a = astar(3);
    assert(a.operations && a.times.size() == 3 && a.valid);
    for (unsigned w : {1u,2u,4u,8u}) {
        for (unsigned n : {1u,2u,7u}) {
            auto m = triad(w,n,131071);
            assert(m.operations == 131071*12 && m.valid && m.times.size() == n);
            for (double us : m.times) assert(us>0.);
        }
    }
    std::vector<double> seen;
    const auto instrumented = triadObserved(8,12,65537,[&](unsigned i, double dt) {
        assert(i == seen.size() && (i ? dt > 0. : dt == 0.));
        seen.push_back(dt);
    });
    assert(instrumented.valid && seen.size() == 16 && instrumented.times.size() == 12);
    assert(std::equal(seen.begin()+4, seen.end(), instrumented.times.begin()));
    const auto rejected = triadObserved(4,513,65537,[](unsigned, double){ assert(false); });
    assert(!rejected.valid && rejected.times.empty());
    assert(!triad(0,1,32).valid && !triad(9,1,32).valid && !triad(2,0,64).valid);
    std::puts("A* shortest paths, Triad with 1/2/4/8 workers, uneven chunks and validation passed");
}
