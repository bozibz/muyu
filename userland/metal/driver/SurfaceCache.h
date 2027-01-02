// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bounded strong LRU cache for imported IOSurface GPU memory objects.
// Eliminates repeated GpuMethodClose + SMMU unmap + TLBI + re-import churn when transient
// AdrenoTexture wrappers over the same IOSurfaceID cycle across frames (Safari scroll, tab switch, resize).
// Surfaces with id == 0 (unshared/local IOSurfaces) are NEVER cached or deduplicated here.
#pragma once
#include <chrono>
#include <list>
#include <stddef.h>
#include <stdint.h>
#include <unordered_map>
#include <utility>
#include <vector>

template <typename Value, typename Clock = std::chrono::steady_clock> class SurfaceLruCache {
public:
    using TimePoint = typename Clock::time_point;
    using Duration = typename Clock::duration;

    struct Policy {
        size_t maxEntries;
        uint64_t maxBytes;
        Duration idleTimeout;
    };

    static constexpr size_t defaultMaxEntries = 128;
    static constexpr uint64_t defaultMaxBytes = 256ull << 20;
    static constexpr std::chrono::seconds defaultIdleTimeout{4};
    static constexpr size_t maxScaledEntries = 512;
    static constexpr uint64_t minScaledBytes = 64ull << 20;
    static constexpr uint64_t maxScaledBytes = 2048ull << 20;
    static constexpr std::chrono::seconds hotIdleTimeout{6};

    // Scales the strong IOSurface LRU cache to the process's GPU working-set budget:
    //   - 12 GB tablet (WebKit.GPU ~6.0 GiB working set): ~2.0 GiB / 512 entries / 6 s
    //     -> fits the full ~94-surface (~1.7 GiB) Retina 2648x1776 working set + CSS3D tiles without thrashing.
    //   - 8 GB tablet (WebKit.GPU ~3.0-4.5 GiB working set): 1.0-1.5 GiB / 256-384 entries / 6 s.
    //   - Constrained (< 2 GiB working set): proportional <= 1/3 budget (floor min(workingSet/2, 64 MiB)), 4 s idle.
    static Policy policyForWorkingSet(uint64_t workingSetBytes) {
        if (!workingSetBytes) {
            return {defaultMaxEntries, defaultMaxBytes, std::chrono::duration_cast<Duration>(defaultIdleTimeout)};
        }
        uint64_t bytes = workingSetBytes / 3;
        const uint64_t floorBytes = (workingSetBytes / 2) < minScaledBytes ? (workingSetBytes / 2) : minScaledBytes;
        if (bytes < floorBytes) bytes = floorBytes;
        if (bytes > maxScaledBytes) bytes = maxScaledBytes;
        size_t entries = size_t(bytes / (4ull << 20));
        if (entries < defaultMaxEntries) entries = defaultMaxEntries;
        if (entries > maxScaledEntries) entries = maxScaledEntries;
        const auto idle = workingSetBytes >= (2048ull << 20) ? hotIdleTimeout : defaultIdleTimeout;
        return {entries, bytes, std::chrono::duration_cast<Duration>(idle)};
    }

    explicit SurfaceLruCache(size_t maxEntries = defaultMaxEntries,
                             uint64_t maxBytes = defaultMaxBytes,
                             Duration idleTimeout = std::chrono::duration_cast<Duration>(defaultIdleTimeout))
        : _maxEntries(maxEntries), _maxBytes(maxBytes), _idleTimeout(idleTimeout) {}

    // Updates limits and returns any evicted values so the caller can release them outside locks.
    std::vector<Value> configure(const Policy &policy) {
        _maxEntries = policy.maxEntries;
        _maxBytes = policy.maxBytes;
        _idleTimeout = policy.idleTimeout;
        std::vector<Value> evicted;
        while (_lru.size() > _maxEntries || _totalBytes > _maxBytes) {
            Entry &oldest = _lru.back();
            _totalBytes -= oldest.bytes;
            evicted.push_back(std::move(oldest.value));
            _index.erase(oldest.id);
            _lru.pop_back();
        }
        return evicted;
    }

    // Evicts oldest entries until totalBytes() <= targetBytes (e.g. under OS memory pressure warning).
    std::vector<Value> trimToBytes(uint64_t targetBytes) {
        std::vector<Value> evicted;
        while (!_lru.empty() && _totalBytes > targetBytes) {
            Entry &oldest = _lru.back();
            _totalBytes -= oldest.bytes;
            evicted.push_back(std::move(oldest.value));
            _index.erase(oldest.id);
            _lru.pop_back();
        }
        return evicted;
    }

    // Remaining time until the LRU entry expires, clamped to [minDelay, _idleTimeout].
    Duration nextTrimDelay(TimePoint now, Duration minDelay = Duration{}) const {
        if (_lru.empty()) return _idleTimeout;
        const Duration age = now >= _lru.back().touched ? (now - _lru.back().touched) : Duration{};
        if (age >= _idleTimeout) return minDelay;
        const Duration remaining = _idleTimeout - age;
        if (remaining < minDelay) return minDelay;
        return remaining > _idleTimeout ? _idleTimeout : remaining;
    }

    // Returns the cached strong reference if present, refreshing its recency. Never matches id == 0.
    Value lookup(uint32_t id, TimePoint now) {
        if (!id) return Value{};
        auto it = _index.find(id);
        if (it == _index.end()) return Value{};
        it->second->touched = now;
        _lru.splice(_lru.begin(), _lru, it->second);
        return it->second->value;
    }

    // Inserts or refreshes ID with BYTES. Returns evicted values so the caller can release them outside locks.
    // Surfaces with id == 0 or bytes > maxBytes bypass the strong LRU cache.
    std::vector<Value> touch(uint32_t id, Value value, uint64_t bytes, TimePoint now) {
        std::vector<Value> evicted;
        if (!id || !_maxEntries || bytes > _maxBytes) return evicted;
        if (auto it = _index.find(id); it != _index.end()) {
            _totalBytes -= it->second->bytes;
            it->second->value = std::move(value);
            it->second->bytes = bytes;
            it->second->touched = now;
            _totalBytes += bytes;
            _lru.splice(_lru.begin(), _lru, it->second);
        } else {
            _lru.push_front(Entry{id, std::move(value), bytes, now});
            _index.emplace(id, _lru.begin());
            _totalBytes += bytes;
        }
        while (_lru.size() > _maxEntries || _totalBytes > _maxBytes) {
            Entry &oldest = _lru.back();
            _totalBytes -= oldest.bytes;
            evicted.push_back(std::move(oldest.value));
            _index.erase(oldest.id);
            _lru.pop_back();
        }
        return evicted;
    }

    // Evicts entries satisfying isOrphan(value) beyond maxOrphanEntries / maxOrphanBytes (oldest first).
    // Prevents one-shot local IOSurfaces whose callers already released them from accumulating up to
    // maxEntries/maxBytes (fixing the 461.5 MiB growth in memory.everything-comes-back), while preserving
    // full capacity for caller-held / in-use surfaces (WindowServer, WebKit.GPU IOSurfacePool) and small
    // remote-lookup swapchains.
    template <typename IsOrphanFn>
    std::vector<Value> trimOrphans(size_t maxOrphanEntries, uint64_t maxOrphanBytes, IsOrphanFn &&isOrphan) {
        std::vector<Value> evicted;
        if (_lru.empty()) return evicted;
        size_t keptEntries = 0;
        uint64_t keptBytes = 0;
        for (auto it = _lru.begin(); it != _lru.end();) {
            if (isOrphan(it->value)) {
                if (keptEntries < maxOrphanEntries && keptBytes + it->bytes <= maxOrphanBytes) {
                    keptEntries++;
                    keptBytes += it->bytes;
                    ++it;
                } else {
                    _totalBytes -= it->bytes;
                    evicted.push_back(std::move(it->value));
                    _index.erase(it->id);
                    it = _lru.erase(it);
                }
            } else {
                ++it;
            }
        }
        return evicted;
    }

    // Evicts entries idle for at least _idleTimeout. Returns evicted values; sets *stillNonEmpty if entries remain.
    std::vector<Value> trim(TimePoint now, bool *stillNonEmpty = nullptr) {
        std::vector<Value> evicted;
        while (!_lru.empty() && now - _lru.back().touched >= _idleTimeout) {
            Entry &oldest = _lru.back();
            _totalBytes -= oldest.bytes;
            evicted.push_back(std::move(oldest.value));
            _index.erase(oldest.id);
            _lru.pop_back();
        }
        if (stillNonEmpty) *stillNonEmpty = !_lru.empty();
        return evicted;
    }

    std::vector<Value> clear() {
        std::vector<Value> evicted;
        evicted.reserve(_lru.size());
        for (Entry &entry : _lru) evicted.push_back(std::move(entry.value));
        _lru.clear();
        _index.clear();
        _totalBytes = 0;
        return evicted;
    }

    size_t size() const { return _lru.size(); }
    bool empty() const { return _lru.empty(); }
    uint64_t totalBytes() const { return _totalBytes; }
    size_t maxEntries() const { return _maxEntries; }
    uint64_t maxBytes() const { return _maxBytes; }
    Duration idleTimeout() const { return _idleTimeout; }

private:
    struct Entry {
        uint32_t id;
        Value value;
        uint64_t bytes;
        TimePoint touched;
    };

    size_t _maxEntries;
    uint64_t _maxBytes;
    Duration _idleTimeout;
    uint64_t _totalBytes = 0;
    std::list<Entry> _lru;                             // MRU at front, LRU at back
    std::unordered_map<uint32_t, typename std::list<Entry>::iterator> _index;
};
