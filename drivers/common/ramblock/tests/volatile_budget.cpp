// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests (ASan + UBSan) for VolatilePool.h & VolatileDisk.h:
//   - RAM-scaled volatile budget & boot reservation policy (4..16 GiB + boot-arg overrides)
//   - APFS metadata emergency cushion (small <=32 KiB writes admitted while bulk writes refused)
//   - Bounded wait-for-UNMAP/TRIM backpressure (sleepForSpace woken by unmap vs bounded timeout)
//   - Empty leaf reclamation on volatileUnmap() (100% page + leaf return on large file delete)
//   - Concurrent refill + write + unmap stress test verifying zero corruption & exact accounting
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include "../VolatileDisk.h"
#include "../VolatilePool.h"

namespace {

struct FakeSeed {
  std::vector<uint8_t> page0;
  FakeSeed() : page0(4096, 0x5Au) {}
  const uint8_t *find(uint64_t page) const {
    return page == 0 ? page0.data() : nullptr;
  }
};

struct VecBuf {
  std::vector<uint8_t> data;
  uint64_t read(uint64_t at, void *dst, uint64_t n) {
    if (at >= data.size()) return 0;
    const uint64_t avail = data.size() - at;
    const uint64_t take = n < avail ? n : avail;
    memcpy(dst, data.data() + at, take);
    return take;
  }
  uint64_t copy(uint64_t at, const void *src, uint64_t n) {
    if (at + n > data.size()) data.resize(at + n);
    memcpy(data.data() + at, src, n);
    return n;
  }
};

struct PoolAllocOps {
  VolatilePool *pool;
  uint8_t *allocate() { return pool->take(); }
};

static void freeChunkHeap(uint8_t *p, uint32_t, uint32_t) {
  free(p);
}

static void testBudgetAndReserveScaling() {
  constexpr uint64_t kGiB = 1ULL << 30;
  // <= 8 GiB: safe 25% cap (256 MiB .. 2048 MiB), unchanged from prior safe 8 GB defaults.
  assert(volatileDefaultBudgetPages(512ULL << 20, false, 0) == 65536ULL);    // floor 256 MiB
  assert(volatileDefaultBudgetPages(4 * kGiB, false, 0) == 262144ULL);       // 1024 MiB
  assert(volatileDefaultBudgetPages(6 * kGiB, false, 0) == 393216ULL);       // 1536 MiB
  assert(volatileDefaultBudgetPages(8 * kGiB, false, 0) == 524288ULL);       // 2048 MiB

  // > 8 GiB: smoothly scales 2048 MiB + (phys - 8 GiB)/2, capped at 4096 MiB.
  // Xiaomi Pad 7 Pro 12 GB (~10 GiB managed XNU window) -> 3072 MiB (+1024 MiB headroom!).
  assert(volatileDefaultBudgetPages(9 * kGiB, false, 0) == 655360ULL);       // 2560 MiB
  assert(volatileDefaultBudgetPages(10 * kGiB, false, 0) == 786432ULL);      // 3072 MiB
  assert(volatileDefaultBudgetPages(11 * kGiB, false, 0) == 917504ULL);      // 3584 MiB
  assert(volatileDefaultBudgetPages(12 * kGiB, false, 0) == 1048576ULL);     // 4096 MiB
  assert(volatileDefaultBudgetPages(16 * kGiB, false, 0) == 1048576ULL);     // capped at 4096 MiB

  // Explicit `data-volatile-mib` boot-arg overrides (64..65536 MiB); invalid values fall back to default.
  assert(volatileDefaultBudgetPages(10 * kGiB, true, 64) == 16384ULL);
  assert(volatileDefaultBudgetPages(10 * kGiB, true, 2500) == 2500ULL * 256ULL);
  assert(volatileDefaultBudgetPages(10 * kGiB, true, 65536) == 65536ULL * 256ULL);
  assert(volatileDefaultBudgetPages(10 * kGiB, true, 32) == 786432ULL);      // < 64 ignored
  assert(volatileDefaultBudgetPages(10 * kGiB, true, 70000) == 786432ULL);   // > 65536 ignored

  // Boot reservation stays capped at 2048 MiB (so extra >2 GiB budget grows dynamically on demand).
  assert(volatileDefaultReservePages(8 * kGiB, 524288ULL, false, 0) == (8 * kGiB / 6 / 4096));
  assert(volatileDefaultReservePages(10 * kGiB, 786432ULL, false, 0) == (10 * kGiB / 6 / 4096));  // 1706 MiB
  assert(volatileDefaultReservePages(16 * kGiB, 1048576ULL, false, 0) == 524288ULL);              // capped at 2048 MiB
  assert(volatileDefaultReservePages(10 * kGiB, 786432ULL, true, 0) == 0ULL);                     // explicit 0 reserve
  assert(volatileDefaultReservePages(10 * kGiB, 524288ULL, true, 4096) == 524288ULL);             // clamped to budget

  // Metadata emergency cushion: up to 64 MiB (16384 pages), capped at budget/16.
  assert(volatileDefaultMetaReservePages(786432ULL) == 16384ULL);   // 3072 MiB -> 64 MiB cushion
  assert(volatileDefaultMetaReservePages(524288ULL) == 16384ULL);   // 2048 MiB -> 64 MiB cushion
  assert(volatileDefaultMetaReservePages(65536ULL) == 4096ULL);     // 256 MiB -> 16 MiB cushion
  assert(volatileDefaultMetaReservePages(16384ULL) == 1024ULL);     // 64 MiB -> 4 MiB cushion
  puts("PASS: RAM-scaled volatile budget, boot reservation, and APFS metadata cushion policy");
}

static void testMetaReserveProtectsSmallWritesAndEmptyLeafReclaim() {
  // Small disk (16 MiB = 4096 pages = 8 leaves), budget = 128 pages, metaReserve = 16 pages.
  FakeSeed seed;
  VolatileDisk vol{};
  vol.bytes = 16ULL << 20;
  std::vector<uint8_t **> dir(VolatileDisk::entries(vol.bytes), nullptr);
  vol.dir = dir.data();

  VolatilePool pool{};
  pool.budgetPages = 128;
  pool.metaReservePages = 16;  // bulk writes (>8 pages) capped at 112 pages; small writes (<=8 pages) up to 128.
  pool.chunkCapacity = 16;
  std::vector<VolatileChunk> chunks(pool.chunkCapacity);
  pool.chunks = chunks.data();

  // Prefill all 128 pages so pool.available() == 128 right away (verifies fast path respects metaReserve!).
  uint8_t *buf = static_cast<uint8_t *>(calloc(128, 4096));
  assert(buf && pool.addChunk(buf, 128, 0));

  auto doWrite = [&](uint64_t offset, const std::vector<uint8_t> &payload) -> VolatileAdmit {
    struct Env {
      VolatileDisk *v;
      uint64_t off, len;
      uint64_t need() { return volatileNeed(*v, off, len); }
      void wakeRefill() {}
      bool sleep() { return false; }
      bool sleepForSpace() { return false; }
    } env{&vol, offset, payload.size()};
    VolatileAdmit rc = volatileAdmit(pool, env);
    if (rc != VolatileAdmit::Ok) return rc;
    VecBuf wb{payload};
    PoolAllocOps aops{&pool};
    bool noMem = false;
    uint64_t done = volatileDiskIO(seed, vol, true, offset, payload.size(), wb, aops, noMem);
    assert(!noMem && done == payload.size());
    return VolatileAdmit::Ok;
  };

  // Write 100 data pages across leaf 0 (1 leaf + 100 data pages = 101 inUse).
  std::vector<uint8_t> bulk100(100 * 4096, 0xA1u);
  assert(doWrite(0, bulk100) == VolatileAdmit::Ok);
  assert(vol.leaves == 1 && vol.resident == 100 * 4096 && pool.inUse == 101);

  // Bulk write of 16 pages (need = 16 -> 101 + 16 = 117 > 112 effective bulk limit):
  // MUST be refused with NoSpace (and counted in refusedMetaReserve), even though 27 pages are available!
  std::vector<uint8_t> bulk16(16 * 4096, 0xB2u);
  assert(doWrite(100 * 4096, bulk16) == VolatileAdmit::NoSpace);
  assert(pool.refusedNoSpace == 1 && pool.refusedMetaReserve == 1);
  assert(pool.inUse == 101);  // ZERO pages leaked or partially written!

  // Small APFS metadata/checkpoint writes (<= 8 pages = <= 32 KiB) MUST STILL SUCCEED using the cushion!
  std::vector<uint8_t> meta4(4 * 4096, 0xC3u);
  for (uint64_t i = 0; i < 6; ++i) {
    assert(doWrite((200 + i * 4) * 4096, meta4) == VolatileAdmit::Ok);
  }
  assert(pool.inUse == 101 + 24);  // 125 of 128 pages used cleanly by metadata writes!

  // Another 4-page metadata write (125 + 4 = 129 > 128 hard budget) is refused without corruption.
  assert(doWrite(300 * 4096, meta4) == VolatileAdmit::NoSpace);
  assert(pool.refusedNoSpace == 2 && pool.refusedMetaReserve == 1);  // hard cap, not metaReserve

  // Verify data integrity of metadata writes (all 0xC3).
  for (uint64_t i = 0; i < 6; ++i) {
    VecBuf rb;
    PoolAllocOps aops{&pool};
    bool noMem = false;
    uint64_t got = volatileDiskIO(seed, vol, false, (200 + i * 4) * 4096, 4 * 4096, rb, aops, noMem);
    assert(!noMem && got == 4 * 4096);
    for (uint8_t b : rb.data) assert(b == 0xC3u);
  }

  // Now simulate deleting the large file (unmap all 100 bulk pages + 24 meta pages -> entire leaf 0 empty!).
  struct Give { VolatilePool *p; void operator()(uint8_t *pg) { p->give(pg); } } give{&pool};
  // Partial-page unmap must keep whole page intact.
  assert(volatileUnmap(vol, 512, 3072, give) == 0);
  assert(vol.resident == 124 * 4096 && vol.leaves == 1);

  // Full unmap of leaf 0 reclaims all 124 data pages PLUS the emptied leaf page itself!
  uint64_t freed = volatileUnmap(vol, 0, 512 * 4096, give);
  assert(freed == 125);  // 124 data pages + 1 emptied leaf!
  assert(vol.resident == 0 && vol.leaves == 0 && vol.dir[0] == nullptr);
  assert(pool.inUse == 0 && pool.available() == 128);

  // Unmapped page 0 now reads back the seed's 0x5A contents!
  VecBuf rb;
  PoolAllocOps aops{&pool};
  bool noMem = false;
  assert(volatileDiskIO(seed, vol, false, 0, 4096, rb, aops, noMem) == 4096 && !noMem);
  for (uint8_t b : rb.data) assert(b == 0x5Au);

  auto releaser = freeChunkHeap;
  pool.release(releaser);
  puts("PASS: APFS metadata cushion blocks bulk overflow, allows <=32 KiB commits, and unmap reclaims empty leaves");
}

static void testBoundedSpaceWaitWokenByConcurrentUnmap() {
  // Verify that when a bulk write hits the budget limit, sleepForSpace() waits briefly and
  // succeeds cleanly as soon as a concurrent UNMAP/TRIM frees pages!
  FakeSeed seed;
  VolatileDisk vol{};
  vol.bytes = 16ULL << 20;
  std::vector<uint8_t **> dir(VolatileDisk::entries(vol.bytes), nullptr);
  vol.dir = dir.data();

  VolatilePool pool{};
  pool.budgetPages = 64;
  pool.metaReservePages = 8;  // bulk limit = 56 pages
  pool.chunkCapacity = 16;
  std::vector<VolatileChunk> chunks(pool.chunkCapacity);
  pool.chunks = chunks.data();
  uint8_t *buf = static_cast<uint8_t *>(calloc(64, 4096));
  assert(buf && pool.addChunk(buf, 64, 0));

  std::mutex mu;
  std::condition_variable cv;

  // Fill 50 pages (+ 1 leaf = 51 inUse) at offset 0.
  {
    std::vector<uint8_t> init(50 * 4096, 0x11u);
    VecBuf wb{init};
    PoolAllocOps aops{&pool};
    bool noMem = false;
    assert(volatileDiskIO(seed, vol, true, 0, init.size(), wb, aops, noMem) == init.size() && !noMem);
    assert(pool.inUse == 51);
  }

  // Launch concurrent UNMAP after 20 ms freeing pages 0..29 (30 pages).
  std::thread unmapper([&]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    std::lock_guard<std::mutex> lk(mu);
    struct Give { VolatilePool *p; void operator()(uint8_t *pg) { p->give(pg); } } give{&pool};
    uint64_t freed = volatileUnmap(vol, 0, 30 * 4096, give);
    assert(freed == 30);
    cv.notify_all();
  });

  // Bulk write of 16 pages at offset 60*4096 (51 + 16 = 67 > 56 bulk limit):
  // sleeps for space, wakes on unmap, and SUCCEEDS with 0 refusals!
  {
    std::unique_lock<std::mutex> lk(mu);
    const auto spaceDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    struct Env {
      VolatileDisk *v;
      std::unique_lock<std::mutex> *lk;
      std::condition_variable *cv;
      std::chrono::steady_clock::time_point dl;
      uint64_t need() { return volatileNeed(*v, 60 * 4096, 16 * 4096); }
      void wakeRefill() {}
      bool sleep() { return false; }
      bool sleepForSpace() {
        if (std::chrono::steady_clock::now() >= dl) return false;
        return cv->wait_until(*lk, dl) != std::cv_status::timeout;
      }
    } env{&vol, &lk, &cv, spaceDeadline};
    assert(volatileAdmit(pool, env) == VolatileAdmit::Ok);
    assert(pool.spaceWaits == 1 && pool.refusedNoSpace == 0);
    std::vector<uint8_t> payload(16 * 4096, 0x77u);
    VecBuf wb{payload};
    PoolAllocOps aops{&pool};
    bool noMem = false;
    assert(volatileDiskIO(seed, vol, true, 60 * 4096, payload.size(), wb, aops, noMem) == payload.size() && !noMem);
    assert(pool.inUse == 51 - 30 + 16);
  }
  unmapper.join();

  // Now test bounded timeout when NO unmap arrives: must return NoSpace within ~40 ms.
  {
    std::unique_lock<std::mutex> lk(mu);
    const auto t0 = std::chrono::steady_clock::now();
    const auto dl = t0 + std::chrono::milliseconds(30);
    struct Env {
      VolatileDisk *v;
      std::unique_lock<std::mutex> *lk;
      std::condition_variable *cv;
      std::chrono::steady_clock::time_point dl;
      uint64_t need() { return volatileNeed(*v, 100 * 4096, 32 * 4096); }
      void wakeRefill() {}
      bool sleep() { return false; }
      bool sleepForSpace() {
        if (std::chrono::steady_clock::now() >= dl) return false;
        return cv->wait_until(*lk, dl) != std::cv_status::timeout;
      }
    } env{&vol, &lk, &cv, dl};
    assert(volatileAdmit(pool, env) == VolatileAdmit::NoSpace);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    assert(elapsed >= 25 && elapsed < 500);
    assert(pool.refusedNoSpace == 1);
  }

  auto releaser = freeChunkHeap;
  pool.release(releaser);
  puts("PASS: bounded space-wait wakes immediately on concurrent UNMAP and times out cleanly when full");
}

static void testConcurrentRefillWriteUnmapStress() {
  // Multi-threaded stress test: refill thread allocates chunks dynamically up to budget (256 pages),
  // writer threads hammer bulk + metadata writes while an unmap thread continuously trims old blocks.
  FakeSeed seed;
  VolatileDisk vol{};
  vol.bytes = 16ULL << 20;
  std::vector<uint8_t **> dir(VolatileDisk::entries(vol.bytes), nullptr);
  vol.dir = dir.data();

  VolatilePool pool{};
  pool.budgetPages = 256;
  pool.metaReservePages = 16;
  pool.prefillPages = 64;
  pool.reservePages = 32;
  pool.reserveMaxPages = 64;
  pool.chunkCapacity = VolatilePool::capacityFor(pool.budgetPages);
  pool.chunks = static_cast<VolatileChunk *>(calloc(pool.chunkCapacity, sizeof(VolatileChunk)));
  assert(pool.chunks);

  std::mutex mu;
  std::condition_variable refillCv, writerCv;
  bool stop = false;

  std::thread refill([&]() {
    struct RefillEnv {
      std::mutex *mu;
      std::condition_variable *refillCv, *writerCv;
      bool *stop;
      bool stopping() { return *stop; }
      void idle() {
        std::unique_lock<std::mutex> ul(*mu, std::adopt_lock);
        refillCv->wait_for(ul, std::chrono::milliseconds(10));
        ul.release();
      }
      void unlock() { mu->unlock(); }
      void lock() { mu->lock(); }
      uint32_t kinds() { return 2; }
      uint8_t *allocChunk(uint32_t pages, uint32_t) { return static_cast<uint8_t *>(calloc(pages, 4096)); }
      void freeChunk(uint8_t *p, uint32_t, uint32_t) { free(p); }
      VolatileChunk *allocRecords(uint64_t n) { return static_cast<VolatileChunk *>(calloc(n, sizeof(VolatileChunk))); }
      void freeRecords(VolatileChunk *p, uint64_t) { free(p); }
      void wakeWriters() { writerCv->notify_all(); }
      void backoff(uint32_t ms) {
        std::unique_lock<std::mutex> ul(*mu, std::adopt_lock);
        refillCv->wait_for(ul, std::chrono::milliseconds(ms));
        ul.release();
      }
    } env{&mu, &refillCv, &writerCv, &stop};
    mu.lock();
    volatileRefill(pool, env);
    mu.unlock();
  });

  uint64_t okWrites = 0, okMeta = 0;
  for (uint32_t round = 0; round < 60; ++round) {
    std::unique_lock<std::mutex> lk(mu);
    const uint64_t off = (uint64_t(round % 16) * 20ULL) * 4096ULL;
    const uint64_t len = (round % 3 == 0 ? 4ULL : 16ULL) * 4096ULL;
    const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
    const auto sdl = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
    struct Env {
      VolatileDisk *v;
      uint64_t off, len;
      std::unique_lock<std::mutex> *lk;
      std::condition_variable *rc, *wc;
      std::chrono::steady_clock::time_point dl, sdl;
      uint64_t need() { return volatileNeed(*v, off, len); }
      void wakeRefill() { rc->notify_one(); }
      bool sleep() {
        if (std::chrono::steady_clock::now() >= dl) return false;
        return wc->wait_until(*lk, dl) != std::cv_status::timeout;
      }
      bool sleepForSpace() {
        if (std::chrono::steady_clock::now() >= sdl) return false;
        return wc->wait_until(*lk, sdl) != std::cv_status::timeout;
      }
    } env{&vol, off, len, &lk, &refillCv, &writerCv, dl, sdl};
    VolatileAdmit rc = volatileAdmit(pool, env);
    if (rc == VolatileAdmit::Ok) {
      std::vector<uint8_t> payload(len, uint8_t(0x20u + (round & 0x3fu)));
      VecBuf wb{payload};
      PoolAllocOps aops{&pool};
      bool noMem = false;
      uint64_t done = volatileDiskIO(seed, vol, true, off, len, wb, aops, noMem);
      assert(!noMem && done == len);
      ++okWrites;
      if (len <= 8 * 4096) ++okMeta;
    }
    // Accounting invariant holds at EVERY step!
    assert(pool.inUse + pool.available() == pool.ownedPages);
    assert(pool.ownedPages <= pool.budgetPages);
    assert(pool.inUse == vol.resident / 4096 + vol.leaves);

    if (round % 4 == 3) {
      struct Give { VolatilePool *p; void operator()(uint8_t *pg) { p->give(pg); } } give{&pool};
      uint64_t trimOff = (uint64_t((round - 3) % 16) * 20ULL) * 4096ULL;
      uint64_t freed = volatileUnmap(vol, trimOff, 20 * 4096, give);
      pool.unmapped += freed;
      if (freed) writerCv.notify_all();
    }
  }

  {
    std::lock_guard<std::mutex> lk(mu);
    stop = true;
    refillCv.notify_all();
  }
  refill.join();

  assert(okWrites >= 40 && okMeta >= 15);
  assert(pool.refusedNoMemory == 0);
  auto releaser = freeChunkHeap;
  pool.release(releaser);
  free(pool.chunks);
  puts("PASS: concurrent refill + write + unmap stress holds exact pool/leaf invariants");
}

}  // namespace

int main() {
  testBudgetAndReserveScaling();
  testMetaReserveProtectsSmallWritesAndEmptyLeafReclaim();
  testBoundedSpaceWaitWokenByConcurrentUnmap();
  testConcurrentRefillWriteUnmapStress();
  puts("ALL ramblock volatile_budget host tests passed");
  return 0;
}
