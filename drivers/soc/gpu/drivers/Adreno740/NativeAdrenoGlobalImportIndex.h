/* SPDX-License-Identifier: MIT */
/* Ported from UniXNU/Adreno740 NativeAdrenoGlobalImportIndex.h (29ae992, MIT). */
#ifndef NATIVE_ADRENO_GLOBAL_IMPORT_INDEX_H
#define NATIVE_ADRENO_GLOBAL_IMPORT_INDEX_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <IOKit/IOLib.h>
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoVm.h"
#include "NativeAdrenoScanoutSync.h"

/* Device-global 16-byte open-addressed 4 KiB physical-page tracker for live imported BOs across
 * all client VMs.
 *
 * Each mapped imported BO has a physical-extent signature (first_pa, mid_pa, last_pa, byte_len).
 * - Identical full-buffer imports across processes share the same sig_hash -> NOT a partial alias.
 * - Any 4 KiB PFN mapped by two live imported BOs with DIFFERENT extent signatures (e.g. a
 *   sub-plane/sub-slice or partially overlapping import) marks that PFN's sig_hash = 0 (mixed)
 *   and increments partial_alias_pages_.
 * - When partial_alias_pages_ > 0 (or allocation degraded), per-surface scanout fence elision falls
 *   back conservatively to the global fence so cross-extent physical aliases never race DPU scanout. */
class NativeAdrenoGlobalImportIndex final {
    struct Cell {
        uint64_t pfn_and_count; /* bits 0..35: 4 KiB PFN, bits 56..63: refcount (saturates at 255) */
        uint64_t sig_hash;      /* non-zero extent signature hash, or 0 = mixed/partial alias */
    };
    static_assert(sizeof(Cell) == 16, "Global import index cell must be 16 bytes");

    Cell *cells_ = nullptr;
    size_t size_ = 0;
    size_t count_ = 0;
    size_t live_imports_ = 0;
    size_t partial_alias_pages_ = 0;
    bool degraded_ = false;
    mutable native_adreno_scanout::ProofCache proof_cache_{};

    static constexpr uint64_t kPfnMask = (UINT64_C(1) << 36) - 1u;
    static constexpr unsigned kCountShift = 56u;
    static constexpr uint32_t kCountSat = 255u;

    static inline uint64_t pfnOf(uint64_t packed) { return packed & kPfnMask; }
    static inline uint32_t countOf(uint64_t packed) { return (uint32_t)(packed >> kCountShift); }
    static inline uint64_t pack(uint64_t pfn4, uint32_t cnt) {
        return (pfn4 & kPfnMask) | (uint64_t(cnt > kCountSat ? kCountSat : cnt) << kCountShift);
    }
    static inline uint64_t mix64(uint64_t x) {
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdULL;
        x ^= x >> 33;
        x *= 0xc4ceb9fe1a85ec53ULL;
        x ^= x >> 33;
        return x;
    }
    static inline uint64_t signatureHash(const NativeAdrenoWriteTarget &t) {
        uint64_t h = mix64(t.first_pa ^ 0x9e3779b97f4a7c15ULL);
        h = mix64(h ^ t.mid_pa);
        h = mix64(h ^ t.last_pa);
        h = mix64(h ^ t.byte_len);
        return h ? h : 1ULL;
    }
    inline size_t home(uint64_t pfn4) const {
        return (size_t)((pfn4 * 11400714819323198485ULL) >> 32) & (size_ - 1u);
    }

    bool reserve(size_t need) {
        if (size_ && need * 10u <= size_ * 7u) return true;
        size_t next = size_ ? size_ * 2u : 1024u;
        while (need * 10u > next * 7u) {
            if (next > (SIZE_MAX >> 1) / sizeof(Cell)) return false;
            next <<= 1;
        }
        Cell *fresh = IONewData(Cell, next);
        if (!fresh) return false;
        memset(fresh, 0, next * sizeof(Cell));
        const size_t nmask = next - 1u;
        for (size_t i = 0; i < size_; ++i) {
            if (!cells_[i].pfn_and_count) continue;
            size_t j = (size_t)((pfnOf(cells_[i].pfn_and_count) * 11400714819323198485ULL) >> 32) & nmask;
            while (fresh[j].pfn_and_count) j = (j + 1u) & nmask;
            fresh[j] = cells_[i];
        }
        if (cells_) IODeleteData(cells_, Cell, size_);
        cells_ = fresh;
        size_ = next;
        return true;
    }

    bool addPage(uint64_t pfn4, uint64_t sig) {
        if (!pfn4 || pfn4 > kPfnMask) return false;
        if (!reserve(count_ + 1u)) return false;
        const size_t mask = size_ - 1u;
        for (size_t i = home(pfn4);; i = (i + 1u) & mask) {
            if (!cells_[i].pfn_and_count) {
                cells_[i].pfn_and_count = pack(pfn4, 1u);
                cells_[i].sig_hash = sig;
                ++count_;
                return true;
            }
            if (pfnOf(cells_[i].pfn_and_count) == pfn4) {
                const uint32_t cnt = countOf(cells_[i].pfn_and_count);
                if (cnt == kCountSat) {
                    if (cells_[i].sig_hash != 0u) {
                        cells_[i].sig_hash = 0u;
                        ++partial_alias_pages_;
                    }
                    degraded_ = true;
                    return true;
                }
                cells_[i].pfn_and_count = pack(pfn4, cnt + 1u);
                if (cells_[i].sig_hash != 0u && cells_[i].sig_hash != sig) {
                    cells_[i].sig_hash = 0u;
                    ++partial_alias_pages_;
                }
                return true;
            }
        }
    }

    void removePage(uint64_t pfn4) {
        if (!cells_ || !size_ || !pfn4 || pfn4 > kPfnMask) return;
        const size_t mask = size_ - 1u;
        size_t i = home(pfn4);
        for (size_t n = 0;; i = (i + 1u) & mask, ++n) {
            if (n >= size_ || !cells_[i].pfn_and_count) return;
            if (pfnOf(cells_[i].pfn_and_count) == pfn4) break;
        }
        const uint32_t cnt = countOf(cells_[i].pfn_and_count);
        if (cnt > 1u) {
            cells_[i].pfn_and_count = pack(pfn4, cnt - 1u);
            return;
        }
        if (cells_[i].sig_hash == 0u && partial_alias_pages_ > 0u) --partial_alias_pages_;
        for (size_t j = i;;) {
            j = (j + 1u) & mask;
            if (!cells_[j].pfn_and_count) break;
            const size_t k = home(pfnOf(cells_[j].pfn_and_count));
            if (i <= j ? (i < k && k <= j) : (i < k || k <= j)) continue;
            cells_[i] = cells_[j];
            i = j;
        }
        cells_[i] = {0u, 0u};
        --count_;
    }

public:
    ~NativeAdrenoGlobalImportIndex() { release(); }

    void release() {
        proof_cache_.invalidate();
        if (cells_) IODeleteData(cells_, Cell, size_);
        cells_ = nullptr;
        size_ = 0u;
        count_ = 0u;
        live_imports_ = 0u;
        partial_alias_pages_ = 0u;
        degraded_ = false;
    }

    bool hasPartialAlias() const { return partial_alias_pages_ > 0u || degraded_; }
    size_t partialAliasPages() const { return partial_alias_pages_; }
    bool degraded() const { return degraded_; }
    size_t liveImports() const { return live_imports_; }
    bool scanoutProofCached(uint64_t mapping_serial) const { return proof_cache_.contains(mapping_serial); }

    NativeAdrenoScanoutPageProof auditScanoutPages(const NativeAdrenoScanoutSurface &s, const uint64_t *ptes) const {
        if (degraded_ || !ptes || (live_imports_ && (!cells_ || !size_))) return NativeAdrenoScanoutNoProof;
        if (proof_cache_.contains(s.mapping)) return NativeAdrenoScanoutCached;
        const uint64_t expected = signatureHash({s.first, s.middle, s.last, uint64_t(s.pages) * 4096u});
        const size_t mask = size_ ? size_ - 1u : 0u;
        const auto proof = native_adreno_scanout::checkSurfacePages(s, ptes, [&](uint64_t pfn) -> NativeAdrenoScanoutPageProof {
            if (!live_imports_) return NativeAdrenoScanoutDisjoint;
            for (size_t i = home(pfn), n = 0u; n < size_; i = (i + 1u) & mask, ++n) {
                const auto &cell = cells_[i];
                if (!cell.pfn_and_count) return NativeAdrenoScanoutDisjoint;
                if (pfnOf(cell.pfn_and_count) != pfn) continue;
                if (!cell.sig_hash) return NativeAdrenoScanoutMixed;
                return cell.sig_hash == expected ? NativeAdrenoScanoutDisjoint : NativeAdrenoScanoutDifferentExtent;
            }
            return NativeAdrenoScanoutNoProof;
        });
        if (proof == NativeAdrenoScanoutDisjoint) proof_cache_.remember(s.mapping);
        return proof;
    }

    void trackMap(const NativeAdrenoMemory *memory) {
        if (!memory || !memory->imported()) return;
        proof_cache_.invalidate();
        ++live_imports_;
        if (degraded_) return;
        NativeAdrenoWriteTarget target{};
        if (!NativeAdrenoVm::extractSurfaceTarget(memory, &target)) {
            degraded_ = true;
            return;
        }
        const uint64_t sig = signatureHash(target);
        const NativeAdrenoPhysicalSpan *spans = memory->spans();
        const size_t sc = memory->spanCount();
        size_t bo_pages = 0u;
        for (size_t si = 0u; si < sc; ++si) {
            if (!spans[si].physical || (spans[si].physical & 4095u) || (spans[si].bytes & 4095u)) {
                degraded_ = true;
                return;
            }
            const size_t p = (size_t)(spans[si].bytes >> 12);
            if (p > SIZE_MAX - bo_pages) { degraded_ = true; return; }
            bo_pages += p;
        }
        if (bo_pages > SIZE_MAX - count_ || !reserve(count_ + bo_pages)) {
            degraded_ = true;
            return;
        }
        for (size_t si = 0u; si < sc && !degraded_; ++si) {
            const uint64_t base = spans[si].physical;
            const uint64_t end = base + spans[si].bytes;
            for (uint64_t pa = base; pa < end; pa += 4096u) {
                if (!addPage(pa >> 12, sig)) {
                    degraded_ = true;
                    break;
                }
            }
        }
    }

    void trackUnmap(const NativeAdrenoMemory *memory) {
        if (!memory || !memory->imported()) return;
        proof_cache_.invalidate();
        if (!degraded_) {
            const NativeAdrenoPhysicalSpan *spans = memory->spans();
            const size_t sc = memory->spanCount();
            for (size_t si = 0u; si < sc; ++si) {
                const uint64_t base = spans[si].physical;
                const uint64_t end = base + spans[si].bytes;
                for (uint64_t pa = base; pa < end; pa += 4096u) removePage(pa >> 12);
            }
        }
        if (live_imports_) --live_imports_;
        if (!live_imports_) release();
    }
};
#endif
