// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#include "../driver/Hazards.h"

struct FakeMemory {
    bool _tracked = true;
    std::atomic<uint64_t> _place{0};
};

namespace {

std::string readFile(const std::string &path) {
    std::ifstream in(path);
    assert(in.good());
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

Barrier closingBarrierFor(Units dirty, Units indirectWriteUnits, bool hasIndirectWrites) {
    Barrier ending;
    dirty |= indirectWriteUnits;
    if (hasIndirectWrites && !indirectWriteUnits) dirty |= bit(UnitVertex) | bit(UnitFragment) | bit(UnitCompute);
    if (dirty) ending.add(dirty, everyUnit);
    return ending;
}

}  // namespace

int main() {
    HazardTracker<FakeMemory> tracker;
    FakeMemory a, b, c;

    // Empty / read-only tracker records read without write hazard or dirty writes.
    assert(tracker.dirtyWrites() == 0);
    tracker.beginScope();
    tracker.access(&a, bit(UnitFragment), 0);
    assert(tracker.take().empty());
    assert(tracker.accessed(&a));
    assert(!tracker.accessed(&b));
    assert(tracker.dirtyWrites() == 0);
    assert(closingBarrierFor(tracker.dirtyWrites(), 0, false).empty());

    // Blit write followed by compute read triggers UnitTransfer -> UnitCompute RAW barrier and marks UnitTransfer dirty.
    tracker.beginScope();
    tracker.access(&b, 0, bit(UnitTransfer));
    assert(tracker.take().empty());
    assert(tracker.dirtyWrites() == bit(UnitTransfer));
    {
        Barrier close = closingBarrierFor(tracker.dirtyWrites(), 0, false);
        assert(close.waits[UnitTransfer] == everyUnit);
        assert(close.waits[UnitAttachment] == 0);
        assert(close.waits[UnitCompute] == 0);
        assert(close.waits[UnitVertex] == 0);
        assert(close.waits[UnitFragment] == 0);
    }
    tracker.beginScope();
    tracker.access(&b, bit(UnitCompute), 0);
    {
        Barrier bar = tracker.take();
        assert((bar.waits[UnitTransfer] & bit(UnitCompute)) != 0);
        assert((bar.srcWrites[UnitTransfer] & bit(UnitCompute)) != 0);
        assert((bar.dstReads[UnitTransfer] & bit(UnitCompute)) != 0);
        assert((bar.dstWrites[UnitTransfer] & bit(UnitCompute)) == 0);
    }

    // Deferred CP wait (a3032e1d): wait(Compute -> Command) defers until readArguments(), and marks UnitCompute dirty.
    tracker.beginScope();
    tracker.access(&c, 0, bit(UnitCompute));
    assert(tracker.dirtyWrites() == (bit(UnitTransfer) | bit(UnitCompute)));
    tracker.wait(bit(UnitCompute), bit(UnitCommand));
    assert(tracker.take().empty());
    tracker.beginScope();
    tracker.readArguments();
    {
        Barrier bar = tracker.take();
        assert((bar.waits[UnitCompute] & bit(UnitCommand)) != 0);
    }

    // markIndirectWrites() sets dirty bits for bindless/indirect/step writes.
    tracker.markIndirectWrites(bit(UnitFragment));
    assert(tracker.dirtyWrites() == (bit(UnitTransfer) | bit(UnitCompute) | bit(UnitFragment)));

    // UnitMemory barrier for aliased/sparse memory pages (UnitCommand deferred until readArguments()).
    tracker.beginScope();
    Barrier alias;
    alias.add(everyUnit, bit(UnitMemory));
    alias.add(bit(UnitMemory), everyUnit);
    tracker.wait(alias);
    {
        Barrier bar = tracker.take();
        assert(bar.waits[UnitCompute] == bit(UnitMemory));
        assert(bar.waits[UnitMemory] == Units(everyUnit & ~bit(UnitCommand)));
    }
    tracker.beginScope();
    tracker.readArguments();
    {
        Barrier bar = tracker.take();
        assert((bar.waits[UnitMemory] & bit(UnitCommand)) != 0);
    }

    // forEach reports everWritten accurately, and clear() resets all state including dirtyWrites().
    int writtenCount = 0;
    tracker.forEach([&](FakeMemory *m, bool everWritten) {
        if (m == &a) assert(!everWritten);
        if (m == &b || m == &c) {
            assert(everWritten);
            writtenCount++;
        }
    });
    assert(writtenCount == 2);

    tracker.clear();
    assert(!tracker.accessed(&a) && !tracker.accessed(&b) && !tracker.accessed(&c));
    assert(tracker.dirtyWrites() == 0);
    assert(tracker.take().empty());

    // Render-only CB (only attachment writes) flushes ONLY UnitAttachment -> everyUnit.
    tracker.beginScope();
    tracker.access(&a, 0, bit(UnitAttachment));
    {
        Barrier close = closingBarrierFor(tracker.dirtyWrites(), 0, false);
        assert(close.waits[UnitAttachment] == everyUnit);
        assert(close.waits[UnitCompute] == 0 && close.waits[UnitTransfer] == 0);
        assert(close.waits[UnitVertex] == 0 && close.waits[UnitFragment] == 0);
    }

    // Pure-compute indirect-write CB (e.g. WebGPU compute with argument buffer / useResource:Write)
    // flushes ONLY UnitCompute -> everyUnit (NEVER UnitVertex / UnitFragment).
    tracker.clear();
    tracker.markIndirectWrites(bit(UnitCompute));
    {
        Barrier close = closingBarrierFor(tracker.dirtyWrites(), bit(UnitCompute), true);
        assert(close.waits[UnitCompute] == everyUnit);
        assert(close.waits[UnitVertex] == 0);
        assert(close.waits[UnitFragment] == 0);
        assert(close.waits[UnitAttachment] == 0);
        assert(close.waits[UnitTransfer] == 0);
    }

    // Queue residency-set / fallback indirect-write CB flushes Vertex | Fragment | Compute plus any dirty unit.
    tracker.clear();
    tracker.beginScope();
    tracker.access(&a, 0, bit(UnitAttachment));
    {
        Barrier close = closingBarrierFor(tracker.dirtyWrites(), 0, true);
        assert(close.waits[UnitAttachment] == everyUnit);
        assert(close.waits[UnitVertex] == everyUnit);
        assert(close.waits[UnitFragment] == everyUnit);
        assert(close.waits[UnitCompute] == everyUnit);
        assert(close.waits[UnitTransfer] == 0);
    }

    // Z77 access-precise RAW / WAW / WAR barriers & soundness invariant:
    // 1. WAW (Compute write -> Compute write) sets srcWrites + dstWrites ONLY (dstReads == 0 -> no CCHE invalidate).
    // 2. A subsequent RAW on another buffer written before the WAW STILL emits dstReads (never suppressed by WAW!).
    // 3. WAR (Compute read -> Compute write) is execution-only (srcWrites == 0, dstReads == 0, dstWrites == 0).
    tracker.clear();
    tracker.beginScope();
    tracker.access(&a, 0, bit(UnitCompute));
    tracker.access(&b, 0, bit(UnitCompute));
    assert(tracker.take().empty());
    // Scope 2: write-only WAW on a
    tracker.beginScope();
    tracker.access(&a, 0, bit(UnitCompute));
    {
        Barrier bar = tracker.take();
        assert(bar.waits[UnitCompute] == bit(UnitCompute));
        assert(bar.srcWrites[UnitCompute] == bit(UnitCompute));
        assert(bar.dstWrites[UnitCompute] == bit(UnitCompute));
        assert(bar.dstReads[UnitCompute] == 0);
    }
    // Scope 3: read b (RAW on scope 1's write) MUST still emit dstReads even though scope 2 emitted WAW!
    tracker.beginScope();
    tracker.access(&b, bit(UnitCompute), 0);
    {
        Barrier bar = tracker.take();
        assert(bar.waits[UnitCompute] == bit(UnitCompute));
        assert(bar.srcWrites[UnitCompute] == bit(UnitCompute));
        assert(bar.dstReads[UnitCompute] == bit(UnitCompute));
        assert(bar.dstWrites[UnitCompute] == 0);
    }
    // Scope 4: read c (no prior write)
    tracker.beginScope();
    tracker.access(&c, bit(UnitCompute), 0);
    assert(tracker.take().empty());
    // Scope 5: write c -> pure WAR (execution-only: srcWrites == 0, dstReads == 0, dstWrites == 0!)
    tracker.beginScope();
    tracker.access(&c, 0, bit(UnitCompute));
    {
        Barrier bar = tracker.take();
        assert(bar.waits[UnitCompute] == bit(UnitCompute));
        assert(bar.srcWrites[UnitCompute] == 0);
        assert(bar.dstReads[UnitCompute] == 0);
        assert(bar.dstWrites[UnitCompute] == 0);
    }

    // Verify Recording.mm and Barriers.mm use precise dirty-unit and access-scoped barriers.
    const std::string recMm = readFile("userland/metal/driver/Recording.mm");
    assert(recMm.find("everything.add(everyUnit, everyUnit);") == std::string::npos);
    assert(recMm.find("Units dirty = hazards.dirtyWrites() | indirectWriteUnits;") != std::string::npos);
    assert(recMm.find("if (hasIndirectWrites && !indirectWriteUnits) dirty |= bit(UnitVertex) | bit(UnitFragment) | bit(UnitCompute);") != std::string::npos);
    assert(recMm.find("if (dirty) ending.add(dirty, everyUnit);") != std::string::npos);
    assert(recMm.find("if (!ending.empty()) record(segment.commands, ending);") != std::string::npos);

    const std::string barMm = readFile("userland/metal/driver/Barriers.mm");
    assert(barMm.find("const Units memTo = allTo & barrier.srcWrites[from];") != std::string::npos);
    assert(barMm.find("const Units execTo = allTo & ~barrier.srcWrites[from];") != std::string::npos);
    assert(barMm.find("if (barrier.dstReads[from] & toBit)") != std::string::npos);
    assert(barMm.find("if (barrier.dstWrites[from] & toBit)") != std::string::npos);

    std::printf("PASS: test_hazards_dirty_writes\n");
    return 0;
}
