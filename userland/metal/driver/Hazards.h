// SPDX-License-Identifier: BSD-2-Clause-Patent
// The one place that decides when the GPU has to wait for itself. A command buffer has a HazardTracker. Its work comes in scopes, whose
// commands Metal lets run at once: a render pass, a dispatch, a copy, or the dispatches of a concurrent encoder up to a barrier. The
// barrier in front of a scope makes it wait for exactly the earlier accesses its own conflict with. Within an encoder that holds for all
// memory; from one encoder to the next only for tracked memory, and fences order the rest. Memory is what a resource is known by;
// tests/metal/hazards.cpp has one of its own.
#pragma once
#include <algorithm>
#include <atomic>
#include <bit>
#include <stddef.h>
#include <stdint.h>
#include <utility>
#include <vector>

#ifdef __OBJC__
#define HAZARD_UNRETAINED __unsafe_unretained
#else
#define HAZARD_UNRETAINED
#endif

// A part of the GPU that reads or writes memory. The command processor reads the arguments of indirect draws and dispatches, past the
// caches of the others: waiting for it to see a write takes a flush of them all. UnitMemory stands for what lies behind the caches, which
// know a page by its address: only a barrier with it on both sides shows one what was written to the page at another of its addresses.
enum Unit : uint8_t { UnitCommand, UnitVertex, UnitFragment, UnitAttachment, UnitCompute, UnitTransfer, UnitMemory, UnitCount };
using Units = uint8_t;                                 // a bit per unit
constexpr Units bit(Unit unit) { return Units(1 << unit); }
constexpr Units everyUnit = (1 << UnitMemory) - 1;     // that works

// The bits of MASK from low to high.
template <typename Mask, typename Visit> inline void forEachBit(Mask mask, Visit visit) {
    for (; mask; mask &= mask - 1) visit(unsigned(std::countr_zero(mask)));
}

// Which units have to wait for which: a bit of waits[s] per unit that waits for unit s.
// srcWrites/dstReads/dstWrites narrow the Vulkan memory dependency per (from, to) pair:
//   - RAW (writes -> reads): srcWrites & dstReads
//   - WAW (writes -> writes): srcWrites & dstWrites (avoids needless CCHE invalidate)
//   - WAR (reads -> writes): waits only (execution-only barrier; avoids false dirty cache flushes)
//   - Explicit barriers (add): full waits + srcWrites + dstReads + dstWrites.
struct Barrier {
    Units waits[UnitCount] = {};
    Units srcWrites[UnitCount] = {};
    Units dstReads[UnitCount] = {};
    Units dstWrites[UnitCount] = {};
    bool empty() const {
        return std::ranges::all_of(waits, [](Units to) { return to == 0; });
    }
    void add(Units from, Units to) {
        forEachBit(from, [&](unsigned unit) {
            waits[unit] |= to;
            srcWrites[unit] |= to;
            dstReads[unit] |= to;
            dstWrites[unit] |= to;
        });
    }
    void addRaw(Units from, Units to) {
        forEachBit(from, [&](unsigned unit) {
            waits[unit] |= to;
            srcWrites[unit] |= to;
            dstReads[unit] |= to;
        });
    }
    void addWaw(Units from, Units to) {
        forEachBit(from, [&](unsigned unit) {
            waits[unit] |= to;
            srcWrites[unit] |= to;
            dstWrites[unit] |= to;
        });
    }
    void addWar(Units from, Units to) {
        forEachBit(from, [&](unsigned unit) { waits[unit] |= to; });
    }
    void add(const Barrier &other) {
        for (int unit = 0; unit < UnitCount; unit++) {
            waits[unit] |= other.waits[unit];
            srcWrites[unit] |= other.srcWrites[unit];
            dstReads[unit] |= other.dstReads[unit];
            dstWrites[unit] |= other.dstWrites[unit];
        }
    }
    bool operator==(const Barrier &other) const {
        return std::ranges::equal(waits, other.waits);
    }
};

struct Access {
    Units reads = 0, writes = 0;
};

// Tables of any State share the place in Memory, so no two tables may have the same serial.
inline uint64_t nextSerial() {
    static std::atomic<uint64_t> serial;
    return ++serial;
}

// The memory one owner has come across, with a State for each. Memory remembers where it is in the last table to have seen it, so
// finding it again takes no search; the index is for when another thread's table has seen it since.
template <typename Memory, typename State> class HazardTable {
public:
    struct Entry {
        Memory *memory;                                // kept alive, when it is an object
        State state;
    };
    HazardTable() : _serial(nextSerial()) {}

    State &operator[](Memory *HAZARD_UNRETAINED memory) {
        const uint64_t place = memory->_place.load(std::memory_order_relaxed);
        return place >> indexBits == _serial ? _entries[place & maxIndex].state : find(memory);
    }
    bool contains(const Memory *HAZARD_UNRETAINED memory) const { return !_index.empty() && _index[slotOf(memory)]; }
    const State *lookup(const Memory *HAZARD_UNRETAINED memory) const {
        if (_index.empty()) return nullptr;
        const uint32_t entry = _index[slotOf(memory)];
        return entry ? &_entries[entry - 1].state : nullptr;
    }
    const std::vector<Entry> &entries() const { return _entries; }
    void clear() {
        _entries.clear();
        std::ranges::fill(_index, 0u);
        _serial = nextSerial();
    }

private:
    static constexpr unsigned indexBits = 24;          // which leaves the serial enough to never come round
    static constexpr uint64_t maxIndex = (uint64_t(1) << indexBits) - 1;
    size_t home(const Memory *HAZARD_UNRETAINED memory) const {
        return (uintptr_t(&memory->_place) >> 4) * 0x9e3779b97f4a7c15 >> 32 & (_index.size() - 1);
    }
    size_t next(size_t at) const { return (at + 1) & (_index.size() - 1); }
    // Where in the index MEMORY is, or would go.
    size_t slotOf(const Memory *HAZARD_UNRETAINED memory) const {
        size_t at = home(memory);
        while (_index[at] && _entries[_index[at] - 1].memory != memory) at = next(at);
        return at;
    }

    State &find(Memory *HAZARD_UNRETAINED memory) {
        if (_index.size() < 2 * (_entries.size() + 1)) {
            _index.assign(std::max<size_t>(64, 2 * _index.size()), 0);
            for (uint32_t i = 0; i < _entries.size(); i++) {
                size_t at = home(_entries[i].memory);
                while (_index[at]) at = next(at);
                _index[at] = i + 1;
            }
        }
        const size_t at = slotOf(memory);
        if (!_index[at]) {
            _entries.push_back({memory, {}});
            _index[at] = uint32_t(_entries.size());
        }
        memory->_place.store(_serial << indexBits | (_index[at] - 1), std::memory_order_relaxed);
        return _entries[_index[at] - 1].state;
    }

    uint64_t _serial;
    std::vector<Entry> _entries;
    std::vector<uint32_t> _index;                      // open addressing, each the place of an entry plus one
};

// What a render pass does to its memory, gathered while it is encoded.
template <typename Memory> using AccessTable = HazardTable<Memory, Access>;

template <typename Memory> class HazardTracker {
public:
    void beginScope() { _scope++; }
    void beginEncoder() { _encoder = ++_scope; }

    // Adds an access of the current scope, before its commands are recorded.
    void access(Memory *HAZARD_UNRETAINED memory, Units reads, Units writes) {
        State &state = _table[memory];
        if (!memory->_tracked && state.scope < _encoder) state.forget();
        state.everWritten |= writes != 0;
        _dirtyWrites |= writes;
        if (state.scope != _scope) state.beginScope(_scope);
        reads &= ~state.now.reads;
        writes &= ~state.now.writes;
        if (reads) waitForRaw(state.writers, state.written, reads);
        if (writes) {
            waitForWaw(state.writers, state.written, writes);
            forEachBit(state.readers, [&](unsigned u) { waitForWar(Units(1 << u), state.read[u], writes); });
        }
        state.now.reads |= reads;
        state.now.writes |= writes;
    }
    void access(const AccessTable<Memory> &accesses) {
        for (const auto &entry : accesses.entries()) access(entry.memory, entry.state.reads, entry.state.writes);
    }
    // The current scope waits for all that FROM did so far, whatever it was to. The command processor does not before it has something to
    // read: hardly any work takes its arguments from memory, and the wait would hold up all of it.
    void wait(Units from, Units to) {
        if (to & bit(UnitCommand)) _beforeArguments |= from;
        _barrier.add(from, Units(to & ~bit(UnitCommand)));
    }
    void wait(const Barrier &barrier) {
        for (int from = 0; from < UnitCount; from++) wait(Units(1 << from), barrier.waits[from]);
    }
    void readArguments() { _barrier.add(std::exchange(_beforeArguments, 0), bit(UnitCommand)); }     // which the current scope does

    // The barrier to record in front of the current scope.
    Barrier take() {
        for (int from = 0; from < UnitCount; from++) {
            forEachBit(_barrier.waits[from], [&](unsigned to) { _syncExec[from][to] = _scope; });
            forEachBit(Units(_barrier.srcWrites[from] & _barrier.dstReads[from]), [&](unsigned to) { _syncRead[from][to] = _scope; });
            forEachBit(Units(_barrier.srcWrites[from] & _barrier.dstWrites[from]), [&](unsigned to) { _syncWrite[from][to] = _scope; });
        }
        return std::exchange(_barrier, {});
    }

    // Calls VISIT(memory, written) for everything that was accessed.
    template <typename Visit> void forEach(Visit visit) const {
        for (const auto &entry : _table.entries()) visit(entry.memory, entry.state.everWritten);
    }
    // Records potential bindless/indirect/raw-address writes (useHeap:, useResidencySet:, useResource:Write,
    // ArgumentBuffer bind, Metal 4 argument tables, GPU steps) so end-of-CB cache flushes are never skipped.
    void markIndirectWrites(Units units) { _dirtyWrites |= units; }
    bool accessed(const Memory *HAZARD_UNRETAINED memory) const { return _table.contains(memory); }
    Units dirtyWrites() const { return _dirtyWrites; }

    void clear() {
        _table.clear();
        _scope = _encoder = 1;
        _dirtyWrites = 0;
        std::ranges::fill(&_syncExec[0][0], &_syncExec[0][0] + UnitCount * UnitCount, 0u);
        std::ranges::fill(&_syncRead[0][0], &_syncRead[0][0] + UnitCount * UnitCount, 0u);
        std::ranges::fill(&_syncWrite[0][0], &_syncWrite[0][0] + UnitCount * UnitCount, 0u);
        _barrier = {};
        _beforeArguments = 0;
    }

private:
    struct State {
        uint32_t scope;                                // of the last access
        Access now;                                    // in that scope
        Units writers, readers;                        // in the scopes before it: who wrote last, and who has read since
        uint32_t written, read[UnitCount];             // the last of those scopes, for reads by unit
        bool everWritten;

        void forget() {
            now = {};
            writers = readers = 0;
        }
        void beginScope(uint32_t current) {
            if (now.writes) {
                writers = now.writes;
                written = scope;
                readers = 0;
            }
            if (now.reads) {
                readers |= now.reads;
                forEachBit(now.reads, [&](unsigned u) { read[u] = scope; });
            }
            scope = current;
            now = {};
        }
    };

    // Makes TO wait for what FROM did up to scope SINCE, unless already covered at the required access level.
    void waitForRaw(Units from, uint32_t since, Units to) {
        forEachBit(from, [&](unsigned s) {
            forEachBit(to, [&](unsigned t) {
                if (_syncRead[s][t] <= since) _barrier.addRaw(Units(1 << s), Units(1 << t));
            });
        });
    }
    void waitForWaw(Units from, uint32_t since, Units to) {
        forEachBit(from, [&](unsigned s) {
            forEachBit(to, [&](unsigned t) {
                if (_syncWrite[s][t] <= since) _barrier.addWaw(Units(1 << s), Units(1 << t));
            });
        });
    }
    void waitForWar(Units from, uint32_t since, Units to) {
        forEachBit(from, [&](unsigned s) {
            forEachBit(to, [&](unsigned t) {
                if (_syncExec[s][t] <= since) _barrier.addWar(Units(1 << s), Units(1 << t));
            });
        });
    }

    HazardTable<Memory, State> _table;
    uint32_t _scope = 1, _encoder = 1;                 // the current scope, and the first of the current encoder
    Units _dirtyWrites = 0;                            // units that wrote during this command buffer
    uint32_t _syncExec[UnitCount][UnitCount] = {};     // last scope where unit t waited (execution) for unit s
    uint32_t _syncRead[UnitCount][UnitCount] = {};     // last scope where unit t waited (RAW) for unit s's writes
    uint32_t _syncWrite[UnitCount][UnitCount] = {};    // last scope where unit t waited (WAW) for unit s's writes
    Barrier _barrier;
    Units _beforeArguments = 0;                        // what the command processor waits for before it reads any
};
