// SPDX-License-Identifier: BSD-2-Clause-Patent
// Thread-safe bounded userland BO recycle cache for whole allocations in [32 KiB, 64 MiB].
// Templated on Alloc and Handle so host tests can exercise concurrency, eviction, TTL, and
// zero-init contracts without Vulkan or IOKit dependencies.
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <unordered_set>
#include <vector>

namespace adreno {

template <typename Alloc, typename Handle = uintptr_t>
class BoCache {
public:
    struct Policy {
        uint64_t maxBytes;
        uint64_t ttlNs;
    };

    static constexpr uint64_t minBytes = 32ull << 10;                // 32 KiB (bucket 0)
    static constexpr uint64_t maxBytes = 64ull << 20;                // 64 MiB (bucket 11: covers 3200x2136 BGRA8 & RGBA16F)
    static constexpr unsigned bucketCount = 12;                      // 32K, 64K, 128K, 256K, 512K, 1M, 2M, 4M, 8M, 16M, 32M, 64M
    static constexpr unsigned storageClasses = 3;                    // 0=Private, 1=Shared, 2=Cached
    static constexpr size_t maxEntriesPerBucket = 8;
    static constexpr uint64_t defaultMaxBytes = 64ull << 20;         // 64 MiB global cap for normal apps
    static constexpr uint64_t windowServerMaxBytes = 256ull << 20;   // 256 MiB global cap for WindowServer
    static constexpr uint64_t maxOverrideBytes = 512ull << 20;       // 512 MiB upper bound for env override
    static constexpr uint64_t defaultTtlNs = 2'000'000'000ull;       // 2 s idle TTL for normal apps
    static constexpr uint64_t windowServerTtlNs = 8'000'000'000ull;  // 8 s idle TTL for WindowServer

    static_assert((minBytes << (bucketCount - 1)) == maxBytes, "12 power-of-two buckets from 32 KiB to 64 MiB");

    // Computes process-aware BO cache cap & TTL, respecting GPU working-set budget and optional
    // TURNIP_METAL_BOCACHE_MAX_MB override (0 disables caching; capped at 512 MiB).
    static Policy policyFor(uint64_t budgetBytes, bool isWindowServer, const char *maxMbEnv = nullptr) {
        const uint64_t ttl = isWindowServer ? windowServerTtlNs : defaultTtlNs;
        uint64_t cap = isWindowServer ? windowServerMaxBytes : defaultMaxBytes;
        if (budgetBytes > 0) {
            const uint64_t budgetShare = isWindowServer ? (budgetBytes / 16) : (budgetBytes / 32);
            cap = std::min<uint64_t>(cap, budgetShare);
        }
        if (maxMbEnv && *maxMbEnv) {
            char *end = nullptr;
            const unsigned long long mb = std::strtoull(maxMbEnv, &end, 10);
            if (end != maxMbEnv && *end == '\0') {
                const uint64_t maxMb = maxOverrideBytes >> 20;
                cap = std::min<uint64_t>(mb, maxMb) << 20;
            }
        }
        return {cap, ttl};
    }

    explicit BoCache(uint64_t maxTotalBytes = defaultMaxBytes, uint64_t ttlNs = defaultTtlNs)
        : _maxBytes(maxTotalBytes), _ttlNs(ttlNs) {}

    // Bucket index in [0, bucketCount) for bytes in [minBytes, maxBytes], or -1 if outside range.
    static constexpr int bucketIndex(uint64_t bytes) {
        if (bytes < minBytes || bytes > maxBytes)
            return -1;
        const unsigned shift = std::bit_width(bytes - 1);
        constexpr unsigned minShift = std::bit_width(minBytes - 1); // 15
        return shift <= minShift ? 0 : int(shift - minShift);
    }

    static constexpr uint64_t bucketBytes(unsigned bucket) {
        return minBytes << bucket;
    }

    // Non-zero tag stored on Allocation::cacheTag for cache-eligible whole allocations.
    // Tag 0 means never cache (Memoryless, imported IOSurface/pages, suballocated, out-of-range).
    static constexpr uint8_t encodeTag(unsigned storageClass, unsigned bucket) {
        if (storageClass >= storageClasses || bucket >= bucketCount)
            return 0;
        return uint8_t(1u + storageClass * bucketCount + bucket);
    }

    static constexpr bool decodeTag(uint8_t tag, unsigned &storageClass, unsigned &bucket) {
        if (tag == 0 || tag > storageClasses * bucketCount)
            return false;
        const unsigned value = unsigned(tag) - 1u;
        storageClass = value / bucketCount;
        bucket = value % bucketCount;
        return true;
    }

    void setMaxBytes(uint64_t cap) {
        std::lock_guard lock(_mutex);
        _maxBytes = cap;
    }

    uint64_t maxTotalBytes() const {
        std::lock_guard lock(_mutex);
        return _maxBytes;
    }

    void setTtlNs(uint64_t ttlNs) {
        std::lock_guard lock(_mutex);
        _ttlNs = ttlNs;
    }

    uint64_t ttlNs() const {
        std::lock_guard lock(_mutex);
        return _ttlNs;
    }

    void configure(const Policy &policy) {
        std::lock_guard lock(_mutex);
        _maxBytes = policy.maxBytes;
        _ttlNs = policy.ttlNs;
    }

    // Remaining time in nanoseconds until the oldest cached entry reaches TTL.
    uint64_t nextTrimDelayNs(uint64_t nowNs) const {
        std::lock_guard lock(_mutex);
        if (_cachedBytes == 0 || _ttlNs == 0)
            return _ttlNs;
        uint64_t oldestNs = UINT64_MAX;
        for (unsigned s = 0; s < storageClasses; ++s) {
            for (unsigned b = 0; b < bucketCount; ++b) {
                const auto &q = _buckets[s][b];
                if (!q.empty() && q.front().freedNs < oldestNs)
                    oldestNs = q.front().freedNs;
            }
        }
        if (oldestNs == UINT64_MAX || nowNs < oldestNs)
            return _ttlNs;
        const uint64_t age = nowNs - oldestNs;
        return age >= _ttlNs ? 0 : (_ttlNs - age);
    }

    // Marks HANDLE as ineligible for caching (e.g. setPurgeable moved it to Volatile/Empty).
    void markUncacheable(Handle handle) {
        if (!handle)
            return;
        std::lock_guard lock(_mutex);
        if (_uncacheable.insert(handle).second)
            _uncacheableCount.fetch_add(1, std::memory_order_release);
    }

    // Returns true and clears the uncacheable mark if HANDLE was marked uncacheable.
    bool takeUncacheable(Handle handle) {
        if (!handle || _uncacheableCount.load(std::memory_order_acquire) == 0)
            return false;
        std::lock_guard lock(_mutex);
        if (_uncacheable.erase(handle)) {
            _uncacheableCount.fetch_sub(1, std::memory_order_release);
            return true;
        }
        return false;
    }

    // Pop the first retired entry matching (storageClass, bucket(requestedBytes)).
    // Prunes TTL-expired entries opportunistically; destroys evicted entries outside the lock.
    template <typename DoneFn, typename DestroyFn>
    bool acquire(unsigned storageClass, uint64_t requestedBytes, uint64_t nowNs,
                 DoneFn &&jobDone, DestroyFn &&destroy, Alloc *out) {
        if (storageClass >= storageClasses)
            return false;
        const int bucket = bucketIndex(requestedBytes);
        if (bucket < 0)
            return false;

        std::vector<Alloc> doomed;
        bool found = false;
        {
            std::lock_guard lock(_mutex);
            pruneLocked(nowNs, doomed);
            auto &q = _buckets[storageClass][bucket];
            for (auto it = q.begin(); it != q.end(); ++it) {
                if (jobDone(it->retireJob)) {
                    *out = it->alloc;
                    _cachedBytes -= it->bytes;
                    q.erase(it);
                    found = true;
                    break;
                }
            }
        }
        for (const Alloc &a : doomed)
            destroy(a);
        return found;
    }

    // Return an eligible allocation to the cache, enforcing TTL, per-bucket cap, and global cap.
    // Returns true if cached, false if immediately destroyed (e.g. invalid tag or cap < bucket size).
    template <typename DestroyFn>
    bool release(uint8_t tag, const Alloc &alloc, uint64_t retireJob, uint64_t nowNs, DestroyFn &&destroy) {
        unsigned storageClass = 0, bucket = 0;
        if (!decodeTag(tag, storageClass, bucket)) {
            destroy(alloc);
            return false;
        }
        const uint64_t bytes = bucketBytes(bucket);
        std::vector<Alloc> doomed;
        bool cached = false;
        {
            std::lock_guard lock(_mutex);
            pruneLocked(nowNs, doomed);
            if (bytes <= _maxBytes) {
                auto &q = _buckets[storageClass][bucket];
                while (q.size() >= maxEntriesPerBucket) {
                    doomed.push_back(q.front().alloc);
                    _cachedBytes -= q.front().bytes;
                    q.pop_front();
                }
                q.push_back(Entry{alloc, retireJob, nowNs, bytes});
                _cachedBytes += bytes;
                evictToCapLocked(doomed);
                cached = true;
            }
        }
        for (const Alloc &a : doomed)
            destroy(a);
        if (!cached)
            destroy(alloc);
        return cached;
    }

    // Explicitly prune entries older than TTL. Returns count of evicted entries.
    template <typename DestroyFn>
    size_t prune(uint64_t nowNs, DestroyFn &&destroy, bool *stillNonEmpty = nullptr) {
        std::vector<Alloc> doomed;
        {
            std::lock_guard lock(_mutex);
            pruneLocked(nowNs, doomed);
            if (stillNonEmpty)
                *stillNonEmpty = (_cachedBytes != 0);
        }
        for (const Alloc &a : doomed)
            destroy(a);
        return doomed.size();
    }

    // Destroy every cached allocation (called on ~State() and on OOM retry). Returns count freed.
    template <typename DestroyFn>
    size_t drain(DestroyFn &&destroy) {
        std::vector<Alloc> doomed;
        {
            std::lock_guard lock(_mutex);
            for (unsigned s = 0; s < storageClasses; ++s) {
                for (unsigned b = 0; b < bucketCount; ++b) {
                    auto &q = _buckets[s][b];
                    while (!q.empty()) {
                        doomed.push_back(q.front().alloc);
                        q.pop_front();
                    }
                }
            }
            _cachedBytes = 0;
        }
        for (const Alloc &a : doomed)
            destroy(a);
        return doomed.size();
    }

    uint64_t cachedBytes() const {
        std::lock_guard lock(_mutex);
        return _cachedBytes;
    }

    size_t bucketSize(unsigned storageClass, unsigned bucket) const {
        if (storageClass >= storageClasses || bucket >= bucketCount)
            return 0;
        std::lock_guard lock(_mutex);
        return _buckets[storageClass][bucket].size();
    }

    size_t totalEntries() const {
        std::lock_guard lock(_mutex);
        size_t total = 0;
        for (unsigned s = 0; s < storageClasses; ++s)
            for (unsigned b = 0; b < bucketCount; ++b)
                total += _buckets[s][b].size();
        return total;
    }

private:
    struct Entry {
        Alloc alloc;
        uint64_t retireJob;
        uint64_t freedNs;
        uint64_t bytes;
    };

    void pruneLocked(uint64_t nowNs, std::vector<Alloc> &doomed) {
        if (_cachedBytes == 0 || _ttlNs == 0)
            return;
        for (unsigned s = 0; s < storageClasses; ++s) {
            for (unsigned b = 0; b < bucketCount; ++b) {
                auto &q = _buckets[s][b];
                while (!q.empty() && nowNs >= q.front().freedNs && (nowNs - q.front().freedNs) >= _ttlNs) {
                    doomed.push_back(q.front().alloc);
                    _cachedBytes -= q.front().bytes;
                    q.pop_front();
                }
            }
        }
    }

    void evictToCapLocked(std::vector<Alloc> &doomed) {
        while (_cachedBytes > _maxBytes) {
            std::deque<Entry> *oldest = nullptr;
            for (unsigned s = 0; s < storageClasses; ++s) {
                for (unsigned b = 0; b < bucketCount; ++b) {
                    auto &q = _buckets[s][b];
                    if (q.empty())
                        continue;
                    if (!oldest || q.front().freedNs < oldest->front().freedNs ||
                        (q.front().freedNs == oldest->front().freedNs &&
                         q.front().retireJob < oldest->front().retireJob)) {
                        oldest = &q;
                    }
                }
            }
            if (!oldest)
                break;
            doomed.push_back(oldest->front().alloc);
            _cachedBytes -= oldest->front().bytes;
            oldest->pop_front();
        }
    }

    mutable std::mutex _mutex;
    std::array<std::array<std::deque<Entry>, bucketCount>, storageClasses> _buckets;
    uint64_t _cachedBytes = 0;
    uint64_t _maxBytes = defaultMaxBytes;
    uint64_t _ttlNs = defaultTtlNs;
    std::unordered_set<Handle> _uncacheable;
    std::atomic<size_t> _uncacheableCount{0};
};

}  // namespace adreno
