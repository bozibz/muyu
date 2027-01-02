// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan tests for deferred bitmap persistence (PersistOverlay.h) and
// concurrent direct I/O batch refusal fallback (DirectConcurrent.h):
//   1. Reset before flush (including worst-case cache reordering where cached bitmap
//      blocks reach NAND before data): readback after reopen sees clean seed, never
//      unwritten/stale store blocks or UNMAP zeros.
//   2. Reset during flush (after first SYNCHRONIZE CACHE, before second) and after
//      flush: readback is always consistent and durable after syncDeferred completes.
//   3. Exact flush command ordering (SYNC -> dirty bitmap writes -> SYNC; single SYNC
//      with zero bitmap writes on overwrites) and dirty retention on flush errors.
//   4. Batch async pre-submission refusal (kDirectAsyncRefused) falls back to the
//      synchronous single-stage path without setting storeError (both full refusal at
//      chunk 0 and partial refusal at chunk > 0), while kDirectAsyncIoError and failed
//      async completions do set storeError.
#include "../DirectConcurrent.h"
#include "../PersistOverlay.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

namespace {

constexpr uint64_t kTestPages = 64;
constexpr uint64_t kSeedBytes = kTestPages * 4096;

struct FakeSeed {
  uint64_t bytes = kSeedBytes;
  uint8_t pages[kTestPages][4096];

  FakeSeed ()
  {
    for (uint64_t i = 0; i < kTestPages; ++i) {
      memset (pages[i], static_cast<int> (0x10 + (i & 0x3F)), 4096);
    }
  }

  const uint8_t *find (uint64_t index) const
  {
    return index < kTestPages ? pages[index] : nullptr;
  }
};

// Simulates a UFS LUN with persistent NAND (`nand`) and a volatile write cache (`vcache`).
// Non-FUA writes enter `vcache`; reads see `vcache` over `nand`; `sync()` commits `vcache` to `nand`.
struct VolatileCacheDevice {
  uint64_t totalBlocks = 0;
  uint64_t bitmapBlockCount = 0;
  std::vector<uint8_t> nand;
  std::map<uint64_t, std::vector<uint8_t>> vcache;

  enum class OpKind { Sync, WriteFua, WriteCached };
  struct LogEntry {
    OpKind kind;
    uint64_t block;
    uint32_t count;
  };
  std::vector<LogEntry> log;

  bool failNextSync = false;
  bool failSecondSync = false;
  bool failNextBitmapWrite = false;
  unsigned syncsSinceArm = 0;

  explicit VolatileCacheDevice (uint64_t pages)
  {
    bitmapBlockCount = persist::bitmapBlocks (pages);
    totalBlocks = persist::windowBlocks (pages);
    // Pre-fill NAND page area with stale pre-existing garbage (0xDE) / UNMAP zeros (0x00)
    // to catch any bitmap bit that reaches NAND ahead of its data page.
    nand.assign (static_cast<size_t> (totalBlocks * 4096), 0xDE);
    memset (nand.data (), 0, static_cast<size_t> ((1 + bitmapBlockCount) * 4096));
    // Mark even pages as UNMAP zeros in the store area.
    for (uint64_t i = 0; i < pages; i += 2) {
      const uint64_t blk = persist::pageBlock (pages, i);
      memset (&nand[static_cast<size_t> (blk * 4096)], 0x00, 4096);
    }
  }

  bool read (uint64_t block, uint32_t count, void *dst) const
  {
    if (block + count > totalBlocks) return false;
    auto *out = static_cast<uint8_t *> (dst);
    for (uint32_t k = 0; k < count; ++k) {
      const uint64_t b = block + k;
      auto it = vcache.find (b);
      if (it != vcache.end ()) memcpy (out + k * 4096ULL, it->second.data (), 4096);
      else memcpy (out + k * 4096ULL, &nand[static_cast<size_t> (b * 4096)], 4096);
    }
    return true;
  }

  bool write (uint64_t block, uint32_t count, const void *src, bool fua)
  {
    if (block + count > totalBlocks) return false;
    if (failNextBitmapWrite && block >= 1 && block <= bitmapBlockCount) {
      failNextBitmapWrite = false;
      return false;
    }
    log.push_back ({ fua ? OpKind::WriteFua : OpKind::WriteCached, block, count });
    const auto *in = static_cast<const uint8_t *> (src);
    for (uint32_t k = 0; k < count; ++k) {
      const uint64_t b = block + k;
      if (fua) {
        memcpy (&nand[static_cast<size_t> (b * 4096)], in + k * 4096ULL, 4096);
        vcache.erase (b);
      } else {
        auto &slot = vcache[b];
        slot.assign (in + k * 4096ULL, in + (k + 1) * 4096ULL);
      }
    }
    return true;
  }

  bool sync ()
  {
    ++syncsSinceArm;
    if (failNextSync) {
      failNextSync = false;
      return false;
    }
    if (failSecondSync && syncsSinceArm == 2) {
      failSecondSync = false;
      return false;
    }
    log.push_back ({ OpKind::Sync, 0, 0 });
    for (const auto &kv : vcache) {
      memcpy (&nand[static_cast<size_t> (kv.first * 4096)], kv.second.data (), 4096);
    }
    vcache.clear ();
    return true;
  }

  // Worst-case power-loss / reset reordering: device evicts any cached bitmap blocks to NAND
  // while losing all cached data blocks.
  void resetReorderBitmapFirst ()
  {
    for (const auto &kv : vcache) {
      if (kv.first >= 1 && kv.first <= bitmapBlockCount) {
        memcpy (&nand[static_cast<size_t> (kv.first * 4096)], kv.second.data (), 4096);
      }
    }
    vcache.clear ();
  }

  // Power loss that drops all uncommitted volatile cache.
  void resetDropCache () { vcache.clear (); }
};

struct FuaOps {
  VolatileCacheDevice &dev;
  bool read (uint64_t b, uint32_t n, void *d) { return dev.read (b, n, d); }
  bool write (uint64_t b, uint32_t n, const void *s) { return dev.write (b, n, s, true); }
  bool sync () { return dev.sync (); }
};

struct CachedOps {
  VolatileCacheDevice &dev;
  bool read (uint64_t b, uint32_t n, void *d) { return dev.read (b, n, d); }
  bool write (uint64_t b, uint32_t n, const void *s) { return dev.write (b, n, s, false); }
  bool sync () { return dev.sync (); }
};

struct TestDirectEnv {
  VolatileCacheDevice &dev;
  persist::Overlay &ov;
  std::vector<uint8_t> &ioBuf;
  static constexpr unsigned kStages = 4;
  static constexpr uint32_t kStagePages = 4; // 16 KiB per stage so 64 KiB spans 4 stages
  uint8_t stages[kStages][kStagePages * 4096] = {};
  uint32_t freeMask = (1U << kStages) - 1U;

  TestDirectEnv (VolatileCacheDevice &d, persist::Overlay &o, std::vector<uint8_t> &b)
    : dev (d), ov (o), ioBuf (b) {}

  // Fault injection for batch async submission.
  int refuseAtChunk = -1;     // return kDirectAsyncRefused on this submit call index
  int ioErrorAtChunk = -1;    // return kDirectAsyncIoError on this submit call index
  int failCallbackAt = -1;    // invoke callback with ok=0 on this submit call index
  unsigned asyncCalls = 0;
  unsigned syncReadCalls = 0;
  unsigned syncWriteCalls = 0;

  uint8_t *stageBuf (unsigned idx) { return stages[idx]; }
  uint32_t stagePages (unsigned) { return kStagePages; }
  int tryTakeExtraStage ()
  {
    if (!freeMask) return -1;
    const unsigned idx = static_cast<unsigned> (__builtin_ctz (freeMask));
    freeMask &= ~(1U << idx);
    return static_cast<int> (idx);
  }
  void returnExtraStage (unsigned idx)
  {
    assert (idx < kStages && !(freeMask & (1U << idx)));
    freeMask |= 1U << idx;
  }
  uint64_t readBuf (uint64_t off, void *dst, uint64_t len)
  {
    if (off + len > ioBuf.size ()) return 0;
    memcpy (dst, ioBuf.data () + off, static_cast<size_t> (len));
    return len;
  }
  uint64_t writeBuf (uint64_t off, const void *src, uint64_t len)
  {
    if (off + len > ioBuf.size ()) return 0;
    memcpy (ioBuf.data () + off, src, static_cast<size_t> (len));
    return len;
  }
  bool readSync (uint64_t blk, uint32_t pages, void *dst)
  {
    ++syncReadCalls;
    return dev.read (blk, pages, dst);
  }
  bool writeSync (uint64_t blk, uint32_t pages, const void *src)
  {
    ++syncWriteCalls;
    return dev.write (blk, pages, src, false);
  }
  bool markPresent (uint64_t pageIndex, uint32_t pages)
  {
    return ov.markRangeDirty (pageIndex, pages);
  }
  void accountLoaded (uint32_t) {}
  bool canAsyncBatch () { return true; }
  void lockWait () {}
  void unlockWait () {}
  void sleepWait (void *) { assert (false && "unexpected sleep in synchronous host mock"); }
  void wakeWait (void *) {}
  int submitAsync (bool isWrite, uint64_t blk, uint32_t pages, void *buf,
                   void (*cb) (void *, int, bool), void *ctx)
  {
    const int callIdx = static_cast<int> (asyncCalls++);
    if (callIdx == refuseAtChunk) return kDirectAsyncRefused;
    if (callIdx == ioErrorAtChunk) return kDirectAsyncIoError;
    if (callIdx == failCallbackAt) {
      cb (ctx, 0, false);
      return kDirectAsyncSubmitted;
    }
    const bool ok = isWrite ? dev.write (blk, pages, buf, false) : dev.read (blk, pages, buf);
    cb (ctx, ok ? 1 : 0, false);
    return kDirectAsyncSubmitted;
  }
};

static void readLogicalPage (const FakeSeed &seed, const persist::Overlay &ov, const VolatileCacheDevice &dev,
                             uint64_t pageIndex, uint8_t out[4096])
{
  if (ov.has (pageIndex)) {
    assert (dev.read (persist::pageBlock (ov.pages, pageIndex), 1, out));
  } else {
    memcpy (out, seed.find (pageIndex), 4096);
  }
}

static void testResetBeforeAndAfterFlush ()
{
  FakeSeed seed;
  uint8_t seedHash[32] = {};
  for (unsigned i = 0; i < 32; ++i) seedHash[i] = static_cast<uint8_t> (0xA0 + i);

  VolatileCacheDevice dev (kTestPages);
  FuaOps fua { dev };
  CachedOps cached { dev };

  std::vector<uint8_t> bits (static_cast<size_t> (persist::bitmapBlocks (kTestPages) * 4096), 0);
  std::vector<uint8_t> dirty (static_cast<size_t> (persist::dirtyBitmapBytes (kTestPages)), 0);
  persist::Overlay ov;
  ov.setDirtyBitmap (dirty.data ());
  assert (ov.open (fua, kTestPages, seedHash, false, bits.data ()) == persist::Open::Fresh);
  dev.log.clear ();

  // Write pages 2..9 (spanning both even UNMAP-zero and odd stale-0xDE store slots) via
  // concurrent direct write-back (no FUA, deferred bitmap).
  std::vector<uint8_t> writeData (8 * 4096);
  for (unsigned p = 0; p < 8; ++p) memset (&writeData[p * 4096], static_cast<int> (0xC0 + p), 4096);
  TestDirectEnv env { dev, ov, writeData };
  const unsigned primary = static_cast<unsigned> (env.tryTakeExtraStage ());
  bool storeErr = false;
  assert (directDiskIOConcurrent (seed, ov, env, primary, true, 2 * 4096, writeData.size (), &storeErr) == writeData.size ());
  assert (!storeErr);
  env.returnExtraStage (primary);
  assert (env.freeMask == (1U << TestDirectEnv::kStages) - 1U);

  // Before flush:
  //  - Live reads see the newly written data from UFS cache because in-memory bitmap is set.
  //  - NO bitmap block was written to UFS yet!
  assert (ov.hasDirtyBitmap ());
  for (const auto &entry : dev.log) {
    assert (entry.block > dev.bitmapBlockCount);
  }
  uint8_t pageBuf[4096];
  for (unsigned p = 0; p < 8; ++p) {
    assert (ov.has (2 + p));
    readLogicalPage (seed, ov, dev, 2 + p, pageBuf);
    assert (memcmp (pageBuf, &writeData[p * 4096], 4096) == 0);
  }

  // Case 1: Reset BEFORE flush under worst-case bitmap-before-data cache reordering.
  // Because the bitmap block was never sent to UFS before flush, NAND bitmap bits stay 0
  // and reopened overlay reads the clean seed (never 0xDE stale garbage or 0x00 UNMAP zeros).
  {
    VolatileCacheDevice crashed = dev;
    crashed.resetReorderBitmapFirst ();
    FuaOps crashedFua { crashed };
    std::vector<uint8_t> rbits (bits.size (), 0);
    persist::Overlay reopened;
    assert (reopened.open (crashedFua, kTestPages, seedHash, false, rbits.data ()) == persist::Open::Resumed);
    for (unsigned p = 0; p < 8; ++p) {
      assert (!reopened.has (2 + p));
      readLogicalPage (seed, reopened, crashed, 2 + p, pageBuf);
      assert (memcmp (pageBuf, seed.find (2 + p), 4096) == 0);
    }
  }

  // Case 2: Flush (doSynchronizeCache / suspend / shutdown) executes:
  //   SYNCHRONIZE CACHE -> write dirty bitmap block(s) -> SYNCHRONIZE CACHE.
  dev.log.clear ();
  assert (ov.syncDeferred (cached));
  assert (!ov.hasDirtyBitmap ());
  assert (dev.log.size () == 3);
  assert (dev.log[0].kind == VolatileCacheDevice::OpKind::Sync);
  assert (dev.log[1].kind == VolatileCacheDevice::OpKind::WriteCached && dev.log[1].block == 1 && dev.log[1].count == 1);
  assert (dev.log[2].kind == VolatileCacheDevice::OpKind::Sync);

  // Case 3: Reset AFTER flush -> reopened overlay reads exact written data for all 8 pages.
  {
    VolatileCacheDevice rebooted = dev;
    rebooted.resetDropCache ();
    FuaOps rebootFua { rebooted };
    std::vector<uint8_t> rbits (bits.size (), 0);
    persist::Overlay reopened;
    assert (reopened.open (rebootFua, kTestPages, seedHash, false, rbits.data ()) == persist::Open::Resumed);
    assert (reopened.present == 8);
    for (unsigned p = 0; p < 8; ++p) {
      assert (reopened.has (2 + p));
      readLogicalPage (seed, reopened, rebooted, 2 + p, pageBuf);
      assert (memcmp (pageBuf, &writeData[p * 4096], 4096) == 0);
    }
  }

  // Case 4: Overwrite of already-present pages marks no dirty bitmap block -> flush runs a single SYNC.
  std::vector<uint8_t> overwrite (4096, 0x77);
  TestDirectEnv env2 { dev, ov, overwrite };
  const unsigned p2 = static_cast<unsigned> (env2.tryTakeExtraStage ());
  assert (directDiskIOConcurrent (seed, ov, env2, p2, true, 2 * 4096, 4096, &storeErr) == 4096);
  assert (!storeErr);
  env2.returnExtraStage (p2);
  assert (!ov.hasDirtyBitmap ());
  dev.log.clear ();
  assert (ov.syncDeferred (cached));
  assert (dev.log.size () == 1 && dev.log[0].kind == VolatileCacheDevice::OpKind::Sync);

  // Case 5: Reset DURING flush (step 1 SYNC succeeded, bitmap written to cache, step 3 SYNC failed).
  // Both possible power-loss outcomes (bitmap reached NAND vs dropped) are consistent because
  // step 1 SYNC already committed the data page to NAND before the bitmap write was issued.
  std::vector<uint8_t> page12 (4096, 0xE5);
  TestDirectEnv env3 { dev, ov, page12 };
  const unsigned p3 = static_cast<unsigned> (env3.tryTakeExtraStage ());
  assert (directDiskIOConcurrent (seed, ov, env3, p3, true, 12 * 4096, 4096, &storeErr) == 4096);
  assert (!storeErr);
  env3.returnExtraStage (p3);
  assert (ov.hasDirtyBitmap ());

  // Step 1 sync failure must not write any bitmap block and must preserve dirty state.
  dev.log.clear ();
  dev.failNextSync = true;
  assert (!ov.syncDeferred (cached));
  assert (dev.log.empty ());
  assert (ov.hasDirtyBitmap ());

  // Step 3 sync failure after step 1 sync + step 2 cached bitmap write preserves dirty state
  // while NAND is safe regardless of whether the cached bitmap block hits NAND.
  dev.log.clear ();
  dev.syncsSinceArm = 0;
  dev.failSecondSync = true;
  assert (!ov.syncDeferred (cached));
  assert (ov.hasDirtyBitmap ());
  assert (dev.log.size () == 2);
  assert (dev.log[0].kind == VolatileCacheDevice::OpKind::Sync);
  assert (dev.log[1].kind == VolatileCacheDevice::OpKind::WriteCached && dev.log[1].block == 1);

  {
    // Subcase 5a: cached bitmap block reached NAND before reset -> page 12 reads new data 0xE5.
    VolatileCacheDevice hitNand = dev;
    hitNand.resetReorderBitmapFirst ();
    FuaOps f { hitNand };
    std::vector<uint8_t> rbits (bits.size (), 0);
    persist::Overlay reopened;
    assert (reopened.open (f, kTestPages, seedHash, false, rbits.data ()) == persist::Open::Resumed);
    assert (reopened.has (12));
    readLogicalPage (seed, reopened, hitNand, 12, pageBuf);
    assert (memcmp (pageBuf, page12.data (), 4096) == 0);
  }
  {
    // Subcase 5b: cached bitmap block dropped before reset -> page 12 reads clean seed.
    VolatileCacheDevice dropped = dev;
    dropped.resetDropCache ();
    FuaOps f { dropped };
    std::vector<uint8_t> rbits (bits.size (), 0);
    persist::Overlay reopened;
    assert (reopened.open (f, kTestPages, seedHash, false, rbits.data ()) == persist::Open::Resumed);
    assert (!reopened.has (12));
    readLogicalPage (seed, reopened, dropped, 12, pageBuf);
    assert (memcmp (pageBuf, seed.find (12), 4096) == 0);
  }

  // Subsequent flush succeeds and clears dirty state.
  assert (ov.syncDeferred (cached));
  assert (!ov.hasDirtyBitmap ());
}

static void testBatchRefusalFallbackVsIoError ()
{
  FakeSeed seed;
  uint8_t seedHash[32] = {};
  for (unsigned i = 0; i < 32; ++i) seedHash[i] = static_cast<uint8_t> (0x50 + i);

  VolatileCacheDevice dev (kTestPages);
  FuaOps fua { dev };
  std::vector<uint8_t> bits (static_cast<size_t> (persist::bitmapBlocks (kTestPages) * 4096), 0);
  std::vector<uint8_t> dirty (static_cast<size_t> (persist::dirtyBitmapBytes (kTestPages)), 0);
  persist::Overlay ov;
  ov.setDirtyBitmap (dirty.data ());
  assert (ov.open (fua, kTestPages, seedHash, false, bits.data ()) == persist::Open::Fresh);

  // 16 pages = 64 KiB -> 4 stages of 4 pages each (triggers multi-chunk async batch).
  std::vector<uint8_t> wbuf (16 * 4096);
  for (unsigned p = 0; p < 16; ++p) memset (&wbuf[p * 4096], static_cast<int> (0x80 + p), 4096);

  // Case 1: Full batch write refusal at chunk 0 -> falls back to sync path, zero storeError.
  {
    TestDirectEnv env { dev, ov, wbuf };
    env.refuseAtChunk = 0;
    const unsigned primary = static_cast<unsigned> (env.tryTakeExtraStage ());
    bool storeErr = true;
    const uint64_t got = directDiskIOConcurrent (seed, ov, env, primary, true, 0, wbuf.size (), &storeErr);
    env.returnExtraStage (primary);
    assert (got == wbuf.size ());
    assert (!storeErr);
    assert (env.asyncCalls == 1);      // tried chunk 0, got refused, disabled batch for rest of request
    assert (env.syncWriteCalls == 4);  // fell back to sync for all 4 chunks
    assert (env.freeMask == (1U << TestDirectEnv::kStages) - 1U);
  }

  // Verify every written page is readable back, testing partial batch read refusal at chunk 1.
  {
    std::vector<uint8_t> rbuf (16 * 4096, 0);
    TestDirectEnv env { dev, ov, rbuf };
    env.refuseAtChunk = 1; // chunk 0 succeeds async, chunk 1 refused -> chunk 1 runs sync
    const unsigned primary = static_cast<unsigned> (env.tryTakeExtraStage ());
    bool storeErr = true;
    const uint64_t got = directDiskIOConcurrent (seed, ov, env, primary, false, 0, rbuf.size (), &storeErr);
    env.returnExtraStage (primary);
    assert (got == rbuf.size ());
    assert (!storeErr);
    assert (env.syncReadCalls >= 1);
    assert (rbuf == wbuf);
    assert (env.freeMask == (1U << TestDirectEnv::kStages) - 1U);
  }

  // Case 2: Partial batch write refusal at chunk 2 (pages 16..31) -> chunks 0,1 async, chunk 2 sync.
  {
    std::vector<uint8_t> wbuf2 (16 * 4096);
    for (unsigned p = 0; p < 16; ++p) memset (&wbuf2[p * 4096], static_cast<int> (0x30 + p), 4096);
    TestDirectEnv env { dev, ov, wbuf2 };
    env.refuseAtChunk = 2;
    const unsigned primary = static_cast<unsigned> (env.tryTakeExtraStage ());
    bool storeErr = true;
    const uint64_t got = directDiskIOConcurrent (seed, ov, env, primary, true, 16 * 4096, wbuf2.size (), &storeErr);
    env.returnExtraStage (primary);
    assert (got == wbuf2.size ());
    assert (!storeErr);
    assert (env.syncWriteCalls >= 1);
    assert (env.freeMask == (1U << TestDirectEnv::kStages) - 1U);

    // Read back all 16 pages to confirm chunk offsets stayed aligned after partial fallback.
    std::vector<uint8_t> rbuf2 (16 * 4096, 0);
    TestDirectEnv renv { dev, ov, rbuf2 };
    const unsigned rprimary = static_cast<unsigned> (renv.tryTakeExtraStage ());
    assert (directDiskIOConcurrent (seed, ov, renv, rprimary, false, 16 * 4096, rbuf2.size (), &storeErr) == rbuf2.size ());
    renv.returnExtraStage (rprimary);
    assert (!storeErr);
    assert (rbuf2 == wbuf2);
  }

  // Case 3: Real transport I/O error on submission (kDirectAsyncIoError) MUST set storeError and stop.
  {
    std::vector<uint8_t> wbuf3 (16 * 4096, 0x55);
    TestDirectEnv env { dev, ov, wbuf3 };
    env.ioErrorAtChunk = 1;
    const unsigned primary = static_cast<unsigned> (env.tryTakeExtraStage ());
    bool storeErr = false;
    const uint64_t got = directDiskIOConcurrent (seed, ov, env, primary, true, 32 * 4096, wbuf3.size (), &storeErr);
    env.returnExtraStage (primary);
    assert (storeErr);
    assert (got == 0);
    assert (env.syncWriteCalls == 0);
    assert (!ov.has (32)); // must not mark pages present on failed batch
    assert (env.freeMask == (1U << TestDirectEnv::kStages) - 1U);
  }

  // Case 4: Real async completion failure (callback ok=0) MUST set storeError and stop.
  {
    std::vector<uint8_t> wbuf4 (16 * 4096, 0x66);
    TestDirectEnv env { dev, ov, wbuf4 };
    env.failCallbackAt = 2;
    const unsigned primary = static_cast<unsigned> (env.tryTakeExtraStage ());
    bool storeErr = false;
    const uint64_t got = directDiskIOConcurrent (seed, ov, env, primary, true, 48 * 4096, wbuf4.size (), &storeErr);
    env.returnExtraStage (primary);
    assert (storeErr);
    assert (got == 0);
    assert (!ov.has (48));
    assert (env.freeMask == (1U << TestDirectEnv::kStages) - 1U);
  }
}

static void testHasRange ()
{
  std::vector<uint8_t> bits (static_cast<size_t> (persist::bitmapBlocks (kTestPages) * 4096), 0);
  std::vector<uint8_t> dirty (static_cast<size_t> (persist::dirtyBitmapBytes (kTestPages)), 0);
  persist::Overlay ov;
  ov.pages = kTestPages;
  ov.bitmap = bits.data ();
  ov.setDirtyBitmap (dirty.data ());
  ov.readOnly = false;
  ov.active = true;

  assert (!ov.hasRange (0, 0));
  assert (!ov.hasRange (0, 1));
  assert (!ov.hasRange (kTestPages, 1));
  assert (!ov.hasRange (kTestPages - 1, 2));

  // Mark unaligned range [5, 37) (spans partial leading byte, 3 full bytes, partial trailing byte).
  assert (ov.markRangeDirty (5, 32));
  assert (ov.hasRange (5, 32));
  assert (ov.hasRange (5, 1));
  assert (ov.hasRange (7, 2));
  assert (ov.hasRange (8, 24));
  assert (ov.hasRange (36, 1));
  assert (!ov.hasRange (4, 33));
  assert (!ov.hasRange (5, 33));
  assert (!ov.hasRange (4, 1));
  assert (!ov.hasRange (37, 1));

  // Clear one bit in the middle -> hasRange must immediately return false.
  bits[2] &= static_cast<uint8_t> (~(1U << 3)); // page 19
  assert (!ov.hasRange (5, 32));
  assert (ov.hasRange (5, 14));
  assert (!ov.hasRange (19, 1));
  assert (ov.hasRange (20, 17));
}

static void testDirectAsyncBatchStateMachine ()
{
  // Single-command request: pending starts at 1; completion thread owns finish().
  {
    DirectAsyncBatch b;
    b.init (1);
    assert (b.pending == 1);
    assert (b.onSubDone (1, false));
    assert (!b.isFailed () && !b.isLive ());
  }

  // Multi-command (4 x 1 MiB = 4 MiB) normal order: submitter drops +1 first, 4th callback finishes.
  {
    DirectAsyncBatch b;
    b.init (4);
    assert (b.pending == 5);
    assert (!b.onSubDone (1, false));
    assert (!b.finishMultiSubmit (4));
    assert (!b.onSubDone (1, false));
    assert (!b.onSubDone (1, false));
    assert (b.onSubDone (1, false));
    assert (!b.isFailed () && !b.isLive ());
  }

  // Multi-command preemption race: all 4 complete before finishMultiSubmit() -> caller defers finish().
  {
    DirectAsyncBatch b;
    b.init (4);
    for (unsigned i = 0; i < 4; ++i) assert (!b.onSubDone (1, false));
    assert (b.finishMultiSubmit (4));
    assert (!b.isFailed () && !b.isLive ());
  }

  // Partial submit (2 of 4 submitted) where callbacks finish AFTER finishMultiSubmit().
  {
    DirectAsyncBatch b;
    b.init (4);
    assert (!b.finishMultiSubmit (2));
    assert (!b.onSubDone (1, false));
    assert (b.onSubDone (1, false));
    assert (b.isFailed () && !b.isLive ());
  }

  // Partial submit (2 of 4 submitted) where callbacks finish BEFORE finishMultiSubmit().
  {
    DirectAsyncBatch b;
    b.init (4);
    assert (!b.onSubDone (1, false));
    assert (!b.onSubDone (1, false));
    assert (b.finishMultiSubmit (2));
    assert (b.isFailed () && !b.isLive ());
  }

  // Live quarantine on one sub-command: both isFailed() and isLive() stay latched for final owner.
  {
    DirectAsyncBatch b;
    b.init (4);
    assert (!b.finishMultiSubmit (4));
    assert (!b.onSubDone (1, false));
    assert (!b.onSubDone (0, true));
    assert (!b.onSubDone (1, false));
    assert (b.onSubDone (1, false));
    assert (b.isFailed () && b.isLive ());
  }

  // Max 8-command (8 MiB) batch: both normal completion and partial live failure.
  {
    DirectAsyncBatch b;
    b.init (kDirectMaxBatchCmds);
    assert (b.pending == kDirectMaxBatchCmds + 1);
    for (unsigned i = 0; i < 4; ++i) assert (!b.onSubDone (1, false));
    assert (!b.finishMultiSubmit (kDirectMaxBatchCmds));
    for (unsigned i = 4; i < 7; ++i) assert (!b.onSubDone (1, false));
    assert (b.onSubDone (1, false));
    assert (!b.isFailed () && !b.isLive ());
  }
}

void testWriteRunSyncBarrier ()
{
  struct SyncOrderOps {
    VolatileCacheDevice dev;
    bool failSync = false;
    explicit SyncOrderOps (uint64_t pages) : dev (pages) {}
    bool read (uint64_t b, uint32_t c, void *d) { return dev.read (b, c, d); }
    bool write (uint64_t b, uint32_t c, const void *s) { return dev.write (b, c, s, false); }
    bool sync ()
    {
      if (failSync) return false;
      return dev.sync ();
    }
  };

  uint8_t seedHash[32] = {};
  for (unsigned i = 0; i < 32; ++i) seedHash[i] = static_cast<uint8_t> (0x50 + i);

  // Fresh open reuses bitmap[0..4095] for header I/O and MUST leave bitmap all-zero on return
  // (and on failure if header sync fails) so header bytes never leak as presence bits.
  {
    SyncOrderOps ops (kTestPages);
    std::vector<uint8_t> bm (static_cast<size_t> (persist::bitmapBlocks (kTestPages) * 4096), 0xFF);
    persist::Overlay ov;
    assert (ov.open (ops, kTestPages, seedHash, false, bm.data ()) == persist::Open::Fresh);
    assert (bm == std::vector<uint8_t> (bm.size (), 0));
    assert (ov.present == 0 && !ov.has (0));

    persist::Overlay ov2;
    std::vector<uint8_t> bm2 (bm.size (), 0xAA);
    assert (ov2.open (ops, kTestPages, seedHash, false, bm2.data ()) == persist::Open::Resumed);
    assert (ov2.generation == 1 && ov2.present == 0);
    assert (bm2 == std::vector<uint8_t> (bm2.size (), 0));
  }

  // Normal writeRun: data write -> sync barrier -> bitmap write.
  {
    SyncOrderOps ops (kTestPages);
    std::vector<uint8_t> bm (static_cast<size_t> (persist::bitmapBlocks (kTestPages) * 4096), 0);
    persist::Overlay ov;
    assert (ov.open (ops, kTestPages, seedHash, false, bm.data ()) == persist::Open::Fresh);
    ops.dev.log.clear ();

    uint8_t page[4096];
    memset (page, 0xA5, sizeof (page));
    assert (ov.writeRun (ops, 5, 1, page));
    assert (ops.dev.log.size () == 3);
    assert (ops.dev.log[0].kind == VolatileCacheDevice::OpKind::WriteCached);
    assert (ops.dev.log[0].block == persist::pageBlock (kTestPages, 5));
    assert (ops.dev.log[1].kind == VolatileCacheDevice::OpKind::Sync);
    assert (ops.dev.log[2].kind == VolatileCacheDevice::OpKind::WriteCached);
    assert (ops.dev.log[2].block == 1);  // bitmap block
  }

  // If ops.sync() fails after writing data, bitmap block MUST NOT be written and bit stays clear.
  {
    SyncOrderOps ops (kTestPages);
    std::vector<uint8_t> bm (static_cast<size_t> (persist::bitmapBlocks (kTestPages) * 4096), 0);
    persist::Overlay ov;
    assert (ov.open (ops, kTestPages, seedHash, false, bm.data ()) == persist::Open::Fresh);
    ops.dev.log.clear ();
    ops.failSync = true;

    uint8_t page[4096];
    memset (page, 0xB6, sizeof (page));
    assert (!ov.writeRun (ops, 7, 1, page));
    assert (!ov.has (7));
    assert (ops.dev.log.size () == 1);
    assert (ops.dev.log[0].kind == VolatileCacheDevice::OpKind::WriteCached);
    assert (ops.dev.log[0].block == persist::pageBlock (kTestPages, 7));
  }
}

// Verify directTryTakeExtraStage() and directDiskIOConcurrent() never starve the last reserved
// stage (popcount(stageFree) >= 1) and refuse extra stages immediately while fallbackQueued > 0.
static void testExtraStageReservationPreventsStarvation ()
{
  constexpr unsigned kStages = kDirectMaxBatch + 1;  // 5 stages
  constexpr uint32_t kAllMask = (1U << kStages) - 1U;

  // Unit invariants on directTryTakeExtraStage():
  {
    uint32_t freeMask = kAllMask & ~1U;
    assert (__builtin_popcount (freeMask) == 4);
    for (unsigned k = 0; k < 3; ++k) {
      const int idx = directTryTakeExtraStage (freeMask, 0);
      assert (idx >= 1 && idx < static_cast<int> (kStages));
      assert (__builtin_popcount (freeMask) >= 1);
    }
    assert (__builtin_popcount (freeMask) == 1);
    const uint32_t reservedSnapshot = freeMask;
    assert (directTryTakeExtraStage (freeMask, 0) == -1);
    assert (freeMask == reservedSnapshot);

    uint32_t emptyMask = 0;
    assert (directTryTakeExtraStage (emptyMask, 0) == -1);
    assert (emptyMask == 0);

    uint32_t plentyMask = kAllMask & ~1U;
    assert (directTryTakeExtraStage (plentyMask, 1) == -1);
    assert (plentyMask == (kAllMask & ~1U));
  }

  // End-to-end verification inside directDiskIOConcurrent():
  constexpr uint64_t kPages = 1024;      // 4 MiB logical disk
  constexpr uint32_t kStagePages = 256;  // 1 MiB per stage
  struct Seed4M {
    uint64_t bytes = kPages * 4096;
    std::vector<uint8_t> data;
    Seed4M () : data (static_cast<size_t> (kPages * 4096), 0x42) {}
    const uint8_t *find (uint64_t index) const { return index < kPages ? &data[static_cast<size_t> (index * 4096)] : nullptr; }
  } seed;
  uint8_t seedHash[32] = {};
  for (unsigned i = 0; i < 32; ++i) seedHash[i] = static_cast<uint8_t> (0x55 + i);
  VolatileCacheDevice dev (kPages);
  FuaOps fua { dev };
  std::vector<uint8_t> bits (static_cast<size_t> (persist::bitmapBlocks (kPages) * 4096), 0);
  std::vector<uint8_t> dirty (static_cast<size_t> (persist::dirtyBitmapBytes (kPages)), 0);
  persist::Overlay ov;
  ov.setDirtyBitmap (dirty.data ());
  assert (ov.open (fua, kPages, seedHash, false, bits.data ()) == persist::Open::Fresh);

  struct ReserveEnv {
    VolatileCacheDevice &dev;
    persist::Overlay &ov;
    std::vector<uint8_t> &ioBuf;
    std::vector<uint8_t> stagePool;
    uint32_t freeMask;
    unsigned fallbackQueued = 0;
    unsigned minFreeSeen = kStages;
    unsigned asyncCalls = 0;
    unsigned syncWriteCalls = 0;

    ReserveEnv (VolatileCacheDevice &d, persist::Overlay &o, std::vector<uint8_t> &b, uint32_t initialFree)
      : dev (d), ov (o), ioBuf (b), stagePool (static_cast<size_t> (kStages) * kStagePages * 4096, 0),
        freeMask (initialFree) {}

    uint8_t *stageBuf (unsigned idx) { return &stagePool[static_cast<size_t> (idx) * kStagePages * 4096]; }
    uint32_t stagePages (unsigned) { return kStagePages; }
    int tryTakeExtraStage ()
    {
      const int idx = directTryTakeExtraStage (freeMask, fallbackQueued);
      const unsigned rem = static_cast<unsigned> (__builtin_popcount (freeMask));
      if (rem < minFreeSeen) minFreeSeen = rem;
      return idx;
    }
    void returnExtraStage (unsigned idx)
    {
      assert (idx < kStages && !(freeMask & (1U << idx)));
      freeMask |= 1U << idx;
    }
    uint64_t readBuf (uint64_t off, void *dst, uint64_t len)
    {
      memcpy (dst, ioBuf.data () + off, static_cast<size_t> (len));
      return len;
    }
    uint64_t writeBuf (uint64_t off, const void *src, uint64_t len)
    {
      memcpy (ioBuf.data () + off, src, static_cast<size_t> (len));
      return len;
    }
    bool readSync (uint64_t blk, uint32_t pages, void *dst) { return dev.read (blk, pages, dst); }
    bool writeSync (uint64_t blk, uint32_t pages, const void *src)
    {
      ++syncWriteCalls;
      return dev.write (blk, pages, src, false);
    }
    bool markPresent (uint64_t pageIndex, uint32_t pages) { return ov.markRangeDirty (pageIndex, pages); }
    void accountLoaded (uint32_t) {}
    bool canAsyncBatch () { return true; }
    void lockWait () {}
    void unlockWait () {}
    void sleepWait (void *) { assert (false); }
    void wakeWait (void *) {}
    int submitAsync (bool isWrite, uint64_t blk, uint32_t pages, void *buf,
                     void (*cb) (void *, int, bool), void *ctx)
    {
      const unsigned rem = static_cast<unsigned> (__builtin_popcount (freeMask));
      if (rem < minFreeSeen) minFreeSeen = rem;
      assert (rem >= 1);
      ++asyncCalls;
      const bool ok = isWrite ? dev.write (blk, pages, buf, false) : dev.read (blk, pages, buf);
      cb (ctx, ok ? 1 : 0, false);
      return kDirectAsyncSubmitted;
    }
  };

  std::vector<uint8_t> wbuf (static_cast<size_t> (kPages * 4096), 0xA7);
  {
    const uint32_t initialFree = (1U << 3) | (1U << 4);
    ReserveEnv env (dev, ov, wbuf, initialFree);
    bool storeErr = true;
    assert (directDiskIOConcurrent (seed, ov, env, 0, true, 0, wbuf.size (), &storeErr) == wbuf.size () && !storeErr);
    assert (env.asyncCalls == 4);
    assert (env.syncWriteCalls == 0);
    assert (env.minFreeSeen == 1);
    assert (env.freeMask == initialFree);
  }
  {
    const uint32_t initialFree = kAllMask & ~1U;
    ReserveEnv env (dev, ov, wbuf, initialFree);
    env.fallbackQueued = 1;
    bool storeErr = true;
    assert (directDiskIOConcurrent (seed, ov, env, 0, true, 0, wbuf.size (), &storeErr) == wbuf.size () && !storeErr);
    assert (env.asyncCalls == 0);
    assert (env.syncWriteCalls == 4);
    assert (env.minFreeSeen == 4);
    assert (env.freeMask == initialFree);
  }
}

} // namespace

int main ()
{
  testResetBeforeAndAfterFlush ();
  testBatchRefusalFallbackVsIoError ();
  testHasRange ();
  testDirectAsyncBatchStateMachine ();
  testWriteRunSyncBarrier ();
  testExtraStageReservationPreventsStarvation ();
  std::printf ("ramblock-persist-writeback: all tests passed\n");
  return 0;
}
