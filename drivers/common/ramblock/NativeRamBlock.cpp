// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro @ 2438556c77c90c22c7b76e57eb8b40c44b35f1af, package/NativeRamBlock/NativeRamBlock.cpp
// leozhang, 2026-11-18: video: dispose output surface references without stopping the task client
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <IOKit/IOBSD.h>

#include "../block-io/DiskIdentity.h"
#include <sys/param.h>
#include <libkern/crypto/sha2.h>
#include <mach/machine.h>
#include <machine/machine_routines.h>
#include <mach/vm_param.h>   // max_mem: the RAM window line in start()
#include <vm/vm_kern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <libkern/libkern.h>
#include "SparseDisk.h"
#include "PersistOverlay.h"
#include "DirectDisk.h"
#include "DirectConcurrent.h"
#include "DirectUnmap.h"
#include "SyncCoalesce.h"
#include "VolatileDisk.h"
#include "VolatilePool.h"
#include "ProjectDisk.h"
#include <IOKit/storage/IOStorage.h>
#include "PowerHold.h"
#include "../block-io/BlockIOQueue.h"
#include <Sm8750PowerContract.h>   // UniXNU-piano: the Data disk's part of a system sleep (native-ufs-suspend=1, PowerHold.h)

extern "C" {
extern unsigned long gPhysBase, gPhysSize;
extern uint64_t gDramBase, gDramSize;   // the ADT's /chosen dram-base, dram-size (arm_init)
int native_ram_block_volume_device(const char *, dev_t *, char *, size_t);
volatile uint32_t native_ram_block_ready = 0;
volatile uint64_t native_ram_block_bytes = 0;
volatile uint64_t native_ram_block_reads = 0;
volatile uint64_t native_ram_block_writes = 0;
volatile uint64_t native_ram_block_failures = 0;
volatile uint64_t native_ram_block_resident_bytes = 0;
volatile uint32_t native_ram_block_sparse = 0;
uint8_t native_ram_block_seed_sha256[32];
// Optional persistence of the changed pages through a board-provided store window (see PersistOverlay.h). All weak: a build
// without the provider keeps the volatile disk.
unsigned native_ufs_store_mode(void) __attribute__((weak));
uint32_t native_ufs_max_io_bytes(void) __attribute__((weak));
int native_ufs_store_open(uint64_t, uint64_t *, const char **) __attribute__((weak));
int native_ufs_store_read(uint64_t, uint32_t, void *) __attribute__((weak));
int native_ufs_store_write(uint64_t, uint32_t, const void *) __attribute__((weak));
int native_ufs_store_write_cached(uint64_t, uint32_t, const void *) __attribute__((weak));
void native_ufs_store_recover_wait(void) __attribute__((weak));
int native_ufs_store_read_async(uint64_t, uint32_t, void *, void (*)(void *, int, bool), void *) __attribute__((weak));
int native_ufs_store_write_async(uint64_t, uint32_t, const void *, int, void (*)(void *, int, bool), void *) __attribute__((weak));
int native_ufs_store_submit_pages_batch_async(int, int, uint64_t, uint32_t, void *, uint64_t,
                                              void (*)(void *, int, bool), void *) __attribute__((weak));
void native_ufs_perf_snapshot(uint64_t out[6]) __attribute__((weak));
int native_ufs_store_sync(void) __attribute__((weak));
unsigned native_ufs_store_gpt_check(void) __attribute__((weak));
// Unmap of the direct disk's freed pages (DirectUnmap.h): the UFS side's probe and command (NativeUfs, RootUnmap.h).
int native_ufs_store_unmap_open(uint64_t, uint32_t *, const char **) __attribute__((weak));
int native_ufs_store_unmap(uint64_t, uint64_t) __attribute__((weak));
int native_ufs_store_unmap_multi(const uint64_t *, const uint64_t *, uint32_t, uint64_t *, uint32_t *) __attribute__((weak));
// UniXNU-piano (NativeUfs, native-ufs-suspend=1): the Data disk's power parent (nullptr: no part in a system sleep), and the veto a
// failed store sync sends it (its suspend then leaves the link up).
IOService *native_ufs_power_parent(void) __attribute__((weak));
void native_ufs_power_veto(const char *who) __attribute__((weak));
// Diagnostics. state: 0 off, 1 blank (read-only probe), 2 resumed, 3 fresh, 4 refused/failed, 5 degraded after an I/O error,
// 6 resumed read-only (probe), 7 kept (another seed's store, untouched; Data volatile). header: persist::checkHeader result.
// flags: the header's extension flags (1 self-contained); store_tag: the first 4 bytes of the store's seed digest;
// flattened: pages data-store-flatten wrote this boot; volatile_bytes: RAM held by the volatile disk's written pages.
volatile uint32_t native_data_persist_state = 0, native_data_persist_header = 9, native_data_persist_gpt = 0xff, native_data_persist_gpt_after = 0xff,
                  native_data_persist_flags = 0, native_data_persist_store_tag = 0;
volatile uint64_t native_data_persist_pages = 0, native_data_persist_loaded = 0, native_data_persist_writes = 0,
                  native_data_persist_syncs = 0, native_data_persist_syncs_coalesced = 0, native_data_persist_errors = 0,
                  native_data_persist_first_lba = 0, native_data_persist_present = 0, native_data_persist_flattened = 0,
                  native_ram_block_volatile_bytes = 0;
// Unmap of the direct disk: doUnmap calls, pages unmapped on the medium, extents with no whole page in them (or past the disk, or
// after a store error), extents whose UNMAP failed (their pages hold what they held: APFS reads none of them).
volatile uint64_t native_data_persist_unmap_calls = 0, native_data_persist_unmap_pages = 0, native_data_persist_unmap_skipped = 0,
                  native_data_persist_unmap_failures = 0;
}

// UniXNU-piano (2026-11-11): native-ram-trace=1 prints a short console line before and after each step
// of the Data store's set-up: the waits for IOBSD and for NativeUfs's root layout, the GPT check, the window, the header and bitmap
// I/O, the cache syncs, the disk's registration. Each line carries the milliseconds since the publish thread started, so a set-up
// that stops names the step it stopped in and how long the steps before it took. Without the argument nothing is printed and the
// set-up is unchanged (the same I/O in the same order; the trace only observes it).
namespace {
// Fixed RAM block / direct DMA transfer page granule (4 KiB), distinct from CPU VM page size
// (kept pinned at 4 KiB until TGran16 probing and dual-granule volatile accounting land).
constexpr uint32_t kRamBlockGranule = 4096u;
constexpr uint32_t kRamBlockGranuleMask = kRamBlockGranule - 1u;
static_assert(kRamBlockGranule == 4096u && kRamBlockGranuleMask == 4095u,
              "NativeRamBlock DMA/block granule must remain 4 KiB");
static_assert(kRamBlockGranule == persist::kBlock,
              "NativeRamBlock granule must match persist::kBlock");
bool gStoreTrace;
uint64_t gStoreTraceStart;
__attribute__((format(printf, 1, 2))) void storeTrace(const char *format, ...)
{
  if (!gStoreTrace) return;
  char prefix[64];
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time() - gStoreTraceStart, &ns);
  snprintf(prefix, sizeof prefix, "NativeRamBlock: store +%llu ms: ", ns / 1000000);
  va_list ap;
  va_start(ap, format);
  erhai_log::vlogf(prefix, format, ap);
  va_end(ap);
}
// One store call of the set-up, before (done false) or after it (done true, ok its result). The header block is described once read;
// the bitmap gets a line at its first block, every 32nd and its last; the page area its first call; every failure its own line.
void storeTraceIo(char op, uint64_t block, uint32_t count, uint64_t bitmapBlocks, bool done, bool ok, const void *data)
{
  if (!gStoreTrace) return;
  const char *what = op == 'r' ? "read" : "write";
  if (done && !ok) {
    storeTrace("%s of block %llu (%u blocks) FAILED", what, block, count);
    return;
  }
  if (block == 0) {
    if (!done) {
      storeTrace("%s the header (block 0)", op == 'r' ? "reading" : "writing");
    } else if (op == 'w') {
      storeTrace("header written");
    } else {
      persist::HeaderInfo info;
      const int parsed = data ? persist::parseHeader(static_cast<const uint8_t *>(data), &info) : 1;
      if (parsed == 1) storeTrace("header read: no store header (blank or foreign)");
      else if (parsed == 2) storeTrace("header read: damaged (version, size or CRC)");
      else
        storeTrace("header read: SHNGDATA v1, %llu pages, seed %08x, generation %llu, flags %u", info.pages, persist::seedTag(info.seed),
                   info.generation, info.flags);
    }
    return;
  }
  if (block <= bitmapBlocks) {
    if (!done && block == 1)
      storeTrace(op == 'r' ? "reading the bitmap (%llu blocks)" : "clearing the bitmap (%llu blocks, one FUA write each)", bitmapBlocks);
    else if (done && block == bitmapBlocks)
      storeTrace(op == 'r' ? "bitmap read (%llu blocks)" : "bitmap cleared (%llu blocks)", bitmapBlocks);
    else if (done && block % 32 == 0)
      storeTrace("bitmap block %llu of %llu %s", block, bitmapBlocks, op == 'r' ? "read" : "written");
    return;
  }
  static bool pagesSeen;
  if (!pagesSeen) {
    if (done) pagesSeen = true;
    storeTrace("%s page area block %llu (%u blocks)%s", what, block, count, done ? ": done (later page calls get no line)" : "");
  }
}
}  // namespace

class NativeRamBlock : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(NativeRamBlock)
  BlockIOQueue<NativeRamBlock, 31, false> io = {};
  IOLock *gate = nullptr;
  IOLock *bitmapLock = nullptr;
  IOLock *asyncWaitLock = nullptr;
  IOLock *syncLock = nullptr;
  SyncCoalescer syncCoalescer;
  // Zero-copy inline async fast path keeps all 31 UFS command slots; only the fallback
  // staging pool (unaligned/sub-page/seed-mix/conflict I/Os) allocates contiguous bounce RAM.
  // 5 x 1 MiB stages = kDirectMaxBatch (4, preserving the full 4 MiB batch span at NativeUfs
  // kXferMax = 1 MiB) + 1 reserved stage so a multi-MiB fallback I/O never exhausts
  // directStageFree or stalls incoming fallbacks behind directFallbackQueued.
  static constexpr unsigned kDirectAsyncReqs = 31;
  static constexpr unsigned kDirectStages = kDirectMaxBatch + 1;
  static constexpr unsigned kMaxActiveRanges = kDirectAsyncReqs + kDirectStages + 16;
  static constexpr uint32_t kDirectAsyncCmdMaxPages = 256;    // 1 MiB (NativeUfs kXferMax)
  static constexpr uint32_t kDirectStageMaxPages = 256;       // 1 MiB
  static constexpr uint32_t kDirectStageFallbackPages = 64;   // 256 KiB (fits 64 PRDs even if fragmented)
  static_assert(kDirectAsyncReqs <= 31 && kDirectStages <= 31 && kMaxActiveRanges <= 63,
                "bitmask widths for direct async, stage, and active range slots");
  struct DirectStage {
    uint8_t *buf = nullptr;
    uint32_t pages = 0;
    IOBufferMemoryDescriptor *md = nullptr;
    bool aligned = false;
  };
  DirectStage directStages[kDirectStages];
  uint32_t directStageFree = 0;
  bool directConcurrent = false;
  struct ActiveRange {
    bool used = false;
    bool write = false;
    uint64_t first = 0, last = 0;
  };
  ActiveRange activeRanges[kMaxActiveRanges];
  uint64_t activeRangeMask = 0;
  enum : int { kDirectTryFallback = 0, kDirectTrySubmitted = 1, kDirectTryError = -1 };
  struct DirectAsyncReq {
    NativeRamBlock *self = nullptr;
    IOMemoryDescriptor *buffer = nullptr;
    IOStorageCompletion completion = {};
    IODirection dir = kIODirectionNone;
    bool write = false;
    unsigned reqIdx = 0;
    unsigned rangeIdx = 0;
    uint64_t firstPage = 0;
    uint32_t totalPages = 0;
    uint64_t bytes = 0;
    DirectAsyncBatch batch = {};
    DirectAsyncReq *nextDeferred = nullptr;
  };
  DirectAsyncReq directAsyncReqs[kDirectAsyncReqs];
  uint32_t directAsyncFree = 0;
  unsigned directBarrier = 0;
  unsigned directWriteBarrier = 0;
  unsigned directActive = 0;
  unsigned directActiveWrites = 0;
  unsigned directFallbackQueued = 0;
  unsigned directFallbackWritesQueued = 0;
  thread_call_t directFinishCall = nullptr;
  DirectAsyncReq *directDeferredHead = nullptr;
  bool directDeferredScheduled = false;
  // Low-overhead per-layer timing counters reported as deltas on the existing Data unmap status line.
  uint64_t perfFastCount = 0, perfFbCount = 0, perfSubTicks = 0, perfCbCount = 0, perfCbTicks = 0;
  uint64_t perfSz[4] = {};   // <=4K, <=128K, <=1M, >1M
  uint64_t lastPerfFast = 0, lastPerfFb = 0, lastPerfSubTicks = 0, lastPerfCbCount = 0, lastPerfCbTicks = 0;
  uint64_t lastPerfSz[4] = {};
  uint64_t lastUfsPerf[6] = {};
  uint8_t *memory = nullptr;
  uint64_t capacity = 0;
  bool online = false;
  RamSparseDisk sparse = {};
  // A disk above 2 GiB keeps only the nonzero pages of its seed (SeedDisk.h), in memory proportional to the content, and is served by the
  // direct (store-backed) path when the persistent store is open read-write; otherwise (UniXNU-piano) by the volatile disk below.
  SeedDisk big = {};
  bool isBig = false;
  // UniXNU-piano: the volatile disk of a large seed (VolatileDisk.h), set up by attachStore whenever the store is not open read-write.
  // Its pages come from `pool` (VolatilePool.h), which a refill thread fills in chunks (2 MiB, smaller ones when those fail) and which
  // takes the boot reservation (data-volatile-reserve-mib) at once; the I/O path never allocates.
  VolatileDisk vol = {};
  VolatilePool pool;
  bool refillStop = false, unmapOn = false;        // the refill thread's backoff sleeps on &refillStop: only stop() wakes it
  uint8_t spareEvent = 0;                          // writers wait on &spareEvent, the refill thread on &pool
  uint64_t statusShown = ~0ULL, refusalsShown = 0, statusAt = 0, refillStartedAt = 0;
  uint32_t highWaterShown = 0;                     // bit0 = >=85%, bit1 = >=95% one-shot warning latches
  bool reserveShown = false;
  static constexpr uint32_t kAdmitMs = 10000;      // the longest a write waits for pages before it is refused (an I/O error)
  static constexpr uint32_t kSpaceWaitMs = 250;    // brief bounded grace wait for concurrent APFS UNMAP/TRIM before NoSpace
  static uint64_t volatileBudgetPages() {
    uint32_t mib = 0;
    const bool hasArg = PE_parse_boot_argn("data-volatile-mib", &mib, sizeof mib);
    return volatileDefaultBudgetPages(gPhysSize, hasArg, mib);
  }
  // The boot reservation, taken by the refill thread as soon as the disk is set up, before the GPU and the desktop take memory and
  // the kernel's address ranges. Default min(budget, min(2 GiB, gPhysSize/6)) so headroom above 2 GiB grows dynamically on demand.
  // data-volatile-reserve-mib=N: N MiB (up to the budget; 0: none, the pool grows from the start).
  static uint64_t volatileReservePages(uint64_t budget) {
    uint32_t mib = 0;
    const bool hasArg = PE_parse_boot_argn("data-volatile-reserve-mib", &mib, sizeof mib);
    return volatileDefaultReservePages(gPhysSize, budget, hasArg, mib);
  }
  // The refill thread's allocators, in the order it tries them at each chunk size (VolatilePool.h kinds): 0 IOMallocData, kmem's
  // private data range (kalloc_large: KMA_DATA); 1 IOMallocAligned, the shared data range (KMA_DATA_SHARED, where the GPU's kernel
  // buffers are); 2 IOMalloc, the default heap (kmem's pointer ranges; a zone for a single page). All wired, none from the I/O path.
  static constexpr uint32_t kChunkKinds = 3;
  static uint8_t *volatileAllocChunk(uint32_t pages, uint32_t kind) {
    const vm_size_t bytes = (vm_size_t) pages * 4096;
    if (kind == 0) return static_cast<uint8_t *>(IOMallocData(bytes));
    if (kind == 1) return static_cast<uint8_t *>(IOMallocAligned(bytes, 4096));
    return static_cast<uint8_t *>(IOMalloc(bytes));
  }
  static void volatileFreeChunk(uint8_t *chunk, uint32_t pages, uint32_t kind) {
    const vm_size_t bytes = (vm_size_t) pages * 4096;
    if (kind == 0) IOFreeData(chunk, bytes);
    else if (kind == 1) IOFreeAligned(chunk, bytes);
    else IOFree(chunk, bytes);
  }
  static void volatileRefillThread(void *argument, wait_result_t);
  void volatileStatus(bool always);
  void volatileReserveShown();
  uint8_t seedHash[32] = {};
  persist::Overlay overlay;
  uint8_t *overlayBits = nullptr, *overlayDirty = nullptr, *stage = nullptr;   // stage: kStagePages pages, one write or read run
  static constexpr uint32_t kStagePages = 32;
  bool storeAttached = false;
  // UniXNU-piano: a system sleep (native-ufs-suspend=1): off syncs the store and holds new requests, on releases them (PowerHold.h).
  DataPowerHold power;
  bool pmInitialized = false, powerJoined = false, powerSeenOn = false;   // powerSeenOn: the first on came (an off before it is no system sleep)
  uint64_t powerWaits = 0;
  // Direct mode (the store is open read-write): changed pages live in the store window only, never in RAM; reads of them go to the
  // window. A failed store write stops all further writes (a page the system was told is written must be on the medium).
  bool direct = false, directFailed = false;
  // Unmap (TRIM) in direct mode (DirectUnmap.h): on when the UFS LU supports UNMAP (native_ufs_store_unmap_open) and data-store-unmap
  // is not 0; only then is the feature advertised. unmapTicks: time spent in UFS unmaps; unmapShownAt: the last status line.
  bool storeUnmap = false;
  uint64_t unmapTicks = 0, unmapShownAt = 0;
  void initDirectStages() {
    if (!bitmapLock) bitmapLock = IOLockAlloc();
    if (!asyncWaitLock) asyncWaitLock = IOLockAlloc();
    if (!syncLock) syncLock = IOLockAlloc();
    syncCoalescer.reset();
    if (!directFinishCall) {
      directFinishCall = thread_call_allocate_with_priority(directDeferredFinishFn, this, THREAD_CALL_PRIORITY_KERNEL);
    }
    directAsyncFree = (1U << kDirectAsyncReqs) - 1U;
    unsigned bigStages = 0, totalStages = 0;
    for (unsigned k = 0; k < kDirectStages; ++k) {
      DirectStage &st = directStages[k];
      if (st.buf) continue;
      IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
        static_cast<IOOptionBits>(kIOMemoryMapperNone),
        kDirectStageMaxPages * persist::kBlock, kRamBlockGranule);
      if (md) {
        uint8_t *va = static_cast<uint8_t *>(md->getBytesNoCopy());
        IOByteCount contiguous = 0;
        const uint64_t pa = md->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
        if (va && pa && !(pa & kRamBlockGranuleMask) && !(reinterpret_cast<uintptr_t>(va) & kRamBlockGranuleMask) &&
            contiguous >= kDirectStageMaxPages * persist::kBlock) {
          st.buf = va;
          st.pages = kDirectStageMaxPages;
          st.md = md;
          directStageFree |= 1U << k;
          ++bigStages;
          ++totalStages;
          continue;
        }
        md->release();
      }
      if (uint8_t *va = static_cast<uint8_t *>(IOMallocAligned(kDirectStageFallbackPages * persist::kBlock, kRamBlockGranule))) {
        st.buf = va;
        st.pages = kDirectStageFallbackPages;
        st.aligned = true;
        directStageFree |= 1U << k;
        ++totalStages;
      }
    }
    const uint64_t hardMaxIo = static_cast<uint64_t>(kDirectMaxBatchCmds) * kDirectAsyncCmdMaxPages * persist::kBlock;
    uint64_t maxIo = 4ULL * 1024 * 1024;
    if (native_ufs_max_io_bytes) {
      const uint32_t reqMax = native_ufs_max_io_bytes();
      if (reqMax >= 64U * 1024U) {
        maxIo = reqMax;
        if (maxIo > hardMaxIo) maxIo = hardMaxIo;
        maxIo &= ~uint64_t(kRamBlockGranuleMask);
      }
    }
    const uint64_t maxSegs = ((maxIo + 1048575ULL) / 1048576ULL) * 256ULL;
    setProperty(kIOMaximumByteCountReadKey, maxIo, 64);
    setProperty(kIOMaximumByteCountWriteKey, maxIo, 64);
    setProperty(kIOMaximumBlockCountReadKey, maxIo / 512ULL, 64);
    setProperty(kIOMaximumBlockCountWriteKey, maxIo / 512ULL, 64);
    setProperty(kIOMaximumSegmentByteCountReadKey, maxIo, 64);
    setProperty(kIOMaximumSegmentByteCountWriteKey, maxIo, 64);
    setProperty(kIOMaximumSegmentCountReadKey, maxSegs, 64);
    setProperty(kIOMaximumSegmentCountWriteKey, maxSegs, 64);
    directConcurrent = totalStages > 0 && bitmapLock != nullptr && overlayDirty != nullptr && directFinishCall != nullptr;
    IOLog("NativeRamBlock: direct concurrency: %u stages (%u x %u KiB contiguous), %u zero-copy async slots, maxio %llu KiB / %llu segs, write-back cache + deferred bitmap on\n",
          totalStages, bigStages, (kDirectStageMaxPages * persist::kBlock) >> 10, kDirectAsyncReqs, maxIo >> 10, maxSegs);
  }

  bool hasRangeConflictLocked(bool write, uint64_t firstPage, uint64_t lastPage) const {
    uint64_t m = activeRangeMask;
    while (m) {
      const unsigned i = static_cast<unsigned>(__builtin_ctzll(m));
      m &= m - 1ULL;
      if ((write || activeRanges[i].write) && firstPage <= activeRanges[i].last && activeRanges[i].first <= lastPage) {
        return true;
      }
    }
    return false;
  }

  bool beginAllBarriers() {
    if (!gate) return io.beginBarrier();
    IOLockLock(gate);
    ++directBarrier;
    IOLockUnlock(gate);
    if (!io.beginBarrier()) {
      IOLockLock(gate);
      if (directBarrier && --directBarrier == 0) IOLockWakeup(gate, &activeRanges, false);
      IOLockUnlock(gate);
      return false;
    }
    IOLockLock(gate);
    while (directActive > 0) IOLockSleep(gate, &activeRanges, THREAD_UNINT);
    IOLockUnlock(gate);
    return true;
  }

  void endAllBarriers() {
    if (gate) {
      IOLockLock(gate);
      if (directBarrier && --directBarrier == 0) IOLockWakeup(gate, &activeRanges, false);
      IOLockUnlock(gate);
    }
    io.endBarrier();
  }

  // Write-only barrier for APFS syncDirectStore(): blocks new writes/UNMAPs and drains all
  // in-flight writes while allowing non-conflicting concurrent Data reads through.
  bool beginWriteBarrier() {
    if (!gate) return io.beginBarrier();
    IOLockLock(gate);
    if (!online) {
      IOLockUnlock(gate);
      return false;
    }
    ++directWriteBarrier;
    while (directActiveWrites > 0) IOLockSleep(gate, &activeRanges, THREAD_UNINT);
    const bool stillOnline = online;
    if (!stillOnline && directWriteBarrier && --directWriteBarrier == 0) {
      IOLockWakeup(gate, &activeRanges, false);
    }
    IOLockUnlock(gate);
    return stillOnline;
  }

  void endWriteBarrier() {
    if (!gate) {
      io.endBarrier();
      return;
    }
    IOLockLock(gate);
    if (directWriteBarrier && --directWriteBarrier == 0) IOLockWakeup(gate, &activeRanges, false);
    IOLockUnlock(gate);
  }

  static void directDeferredFinishFn(thread_call_param_t param0, thread_call_param_t) {
    auto *self = static_cast<NativeRamBlock *>(param0);
    for (;;) {
      IOLockLock(self->gate);
      DirectAsyncReq *req = self->directDeferredHead;
      if (!req) {
        self->directDeferredScheduled = false;
        IOLockUnlock(self->gate);
        self->release();
        return;
      }
      self->directDeferredHead = req->nextDeferred;
      req->nextDeferred = nullptr;
      IOLockUnlock(self->gate);
      self->finishDirectAsync(req);
    }
  }

  void directDeferredPush(DirectAsyncReq *req) {
    bool schedule = false;
    IOLockLock(gate);
    req->nextDeferred = directDeferredHead;
    directDeferredHead = req;
    if (!directDeferredScheduled) {
      directDeferredScheduled = true;
      retain();
      schedule = true;
    }
    IOLockUnlock(gate);
    if (schedule) thread_call_enter(directFinishCall);
  }

  static void onDirectAsyncSubDone(void *ctx, int ok, bool live) {
    auto *req = static_cast<DirectAsyncReq *>(ctx);
    if (req->batch.onSubDone(ok, live)) {
      req->self->finishDirectAsync(req);
    }
  }

  void finishDirectAsync(DirectAsyncReq *req) {
    const uint64_t cbStart = mach_absolute_time();
    const bool write = req->write;
    const bool live = req->batch.isLive();
    bool failed = req->batch.isFailed();
    const unsigned reqIdx = req->reqIdx;
    const unsigned rangeIdx = req->rangeIdx;
    const uint64_t firstPage = req->firstPage;
    const uint32_t totalPages = req->totalPages;
    const uint64_t bytes = req->bytes;
    const IODirection dir = req->dir;
    IOMemoryDescriptor *buffer = req->buffer;
    IOStorageCompletion completion = req->completion;

    if (live) {
      // Transport quarantined with DMA possibly live: withhold completion and keep buffer prepared & retained
      // so the client cannot drop pages under active DMA.
      if (write) __atomic_store_n(&directFailed, true, __ATOMIC_RELEASE);
      native_data_persist_state = 5;
      __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
      __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);
      IOLog("NativeRamBlock: direct %s of %u pages at %llu held: transport quarantined with DMA possibly live\n",
            write ? "write" : "read", totalPages, firstPage);
      IOLockLock(gate);
      activeRangeMask &= ~(1ULL << rangeIdx);
      activeRanges[rangeIdx].used = false;
      directAsyncFree |= 1U << reqIdx;
      if (directActive) --directActive;
      if (write && directActiveWrites) --directActiveWrites;
      IOLockWakeup(gate, &activeRanges, false);
      IOLockUnlock(gate);
      this->release();
      return;
    }

    if (!failed && write) {
      if (!directMarkPresent(firstPage, totalPages)) failed = true;
      else syncCoalescer.onWriteFinished();
    }
    if (failed) {
      if (write) __atomic_store_n(&directFailed, true, __ATOMIC_RELEASE);
      native_data_persist_state = 5;
      __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
    }
    if (!failed) {
      if (write) {
        __atomic_fetch_add(&native_data_persist_writes, totalPages, __ATOMIC_RELAXED);
        native_data_persist_present = __atomic_load_n(&overlay.present, __ATOMIC_RELAXED);
      } else {
        __atomic_fetch_add(&native_data_persist_loaded, totalPages, __ATOMIC_RELAXED);
      }
    }
    if (write) __atomic_fetch_add(&native_ram_block_writes, 1, __ATOMIC_RELAXED);
    else __atomic_fetch_add(&native_ram_block_reads, 1, __ATOMIC_RELAXED);
    const IOReturn status = failed ? kIOReturnIOError : kIOReturnSuccess;
    const uint64_t actual = failed ? 0 : bytes;
    if (status) __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);

    buffer->complete(dir);

    IOLockLock(gate);
    activeRangeMask &= ~(1ULL << rangeIdx);
    activeRanges[rangeIdx].used = false;
    directAsyncFree |= 1U << reqIdx;
    if (directActive) --directActive;
    if (write && directActiveWrites) --directActiveWrites;
    IOLockWakeup(gate, &activeRanges, false);
    IOLockUnlock(gate);

    IOStorage::complete(&completion, status, actual);
    buffer->release();
    __atomic_fetch_add(&perfCbTicks, mach_absolute_time() - cbStart, __ATOMIC_RELAXED);
    __atomic_fetch_add(&perfCbCount, 1ULL, __ATOMIC_RELAXED);
    this->release();
  }

  // Non-blocking zero-copy direct-mode fast path: uniform for all aligned whole-page I/Os up to 8 MiB.
  // Builds PRDs straight from client physical pages and rings UFS doorbells inline without staging copies
  // or BlockIOQueue thread hops; completion always fires on a clean deferred delivery thread.
  int trySubmitDirectAsync(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                           const IOStorageCompletion &completion) {
    if (!direct || !directConcurrent || !gate) return kDirectTryFallback;
    const uint64_t offset = block * 512;
    const uint64_t bytes = count * 512;
    if (((offset | bytes) & uint64_t(kRamBlockGranuleMask)) != 0) return kDirectTryFallback;
    const uint64_t firstPage = offset / kRamBlockGranule;
    const uint64_t totalPages64 = bytes / kRamBlockGranule;
    if (!totalPages64 || totalPages64 > static_cast<uint64_t>(kDirectMaxBatchCmds) * kDirectAsyncCmdMaxPages) {
      return kDirectTryFallback;
    }
    const uint32_t totalPages = static_cast<uint32_t>(totalPages64);
    const bool write = buffer->getDirection() == kIODirectionOut;
    if (write && __atomic_load_n(&directFailed, __ATOMIC_ACQUIRE)) return kDirectTryFallback;
    if (!overlay.active || (write && overlay.readOnly)) return kDirectTryFallback;
    if (!write && !overlay.hasRange(firstPage, totalPages)) return kDirectTryFallback;
    if (!native_ufs_store_submit_pages_batch_async) return kDirectTryFallback;

    const uint64_t subStart = mach_absolute_time();
    // Wire/prepare client pages before entering gate/directActive: paging in a swappable buffer
    // from this same disk would deadlock if a barrier were waiting on directActive == 0.
    const IODirection dir = write ? kIODirectionOut : kIODirectionIn;
    if (buffer->prepare(dir) != kIOReturnSuccess) return kDirectTryFallback;

    const uint64_t lastPage = firstPage + totalPages - 1;
    unsigned reqIdx = 0, rangeIdx = 0;
    IOLockLock(gate);
    const uint64_t freeMask = ((1ULL << kMaxActiveRanges) - 1ULL) & ~activeRangeMask;
    if (!online || power.held || directBarrier || (write && directWriteBarrier) || directFallbackWritesQueued ||
        !directAsyncFree || !freeMask || hasRangeConflictLocked(write, firstPage, lastPage)) {
      IOLockUnlock(gate);
      buffer->complete(dir);
      return kDirectTryFallback;
    }
    reqIdx = static_cast<unsigned>(__builtin_ctz(directAsyncFree));
    directAsyncFree &= ~(1U << reqIdx);
    rangeIdx = static_cast<unsigned>(__builtin_ctzll(freeMask));
    activeRangeMask |= 1ULL << rangeIdx;
    activeRanges[rangeIdx] = { true, write, firstPage, lastPage };
    ++directActive;
    if (write) ++directActiveWrites;
    IOLockUnlock(gate);

    const unsigned expectedCmds = (totalPages + kDirectAsyncCmdMaxPages - 1U) / kDirectAsyncCmdMaxPages;
    DirectAsyncReq *req = &directAsyncReqs[reqIdx];
    req->self = this;
    req->buffer = buffer;
    req->completion = completion;
    req->dir = dir;
    req->write = write;
    req->reqIdx = reqIdx;
    req->rangeIdx = rangeIdx;
    req->firstPage = firstPage;
    req->totalPages = totalPages;
    req->bytes = bytes;
    req->nextDeferred = nullptr;
    req->batch.init(expectedCmds);

    this->retain();
    buffer->retain();
    const int rc = native_ufs_store_submit_pages_batch_async(
      write ? 1 : 0, 0, persist::pageBlock(overlay.pages, firstPage), totalPages,
      buffer, 0, onDirectAsyncSubDone, req);
    if (rc <= 0) {
      buffer->complete(dir);
      IOLockLock(gate);
      activeRangeMask &= ~(1ULL << rangeIdx);
      activeRanges[rangeIdx].used = false;
      directAsyncFree |= 1U << reqIdx;
      if (directActive) --directActive;
      if (write && directActiveWrites) --directActiveWrites;
      IOLockWakeup(gate, &activeRanges, false);
      IOLockUnlock(gate);
      buffer->release();
      if (rc == 0) {
        if (write) __atomic_store_n(&directFailed, true, __ATOMIC_RELEASE);
        native_data_persist_state = 5;
        __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);
        this->release();
        return kDirectTryError;
      }
      this->release();
      return kDirectTryFallback;
    }

    if (expectedCmds > 1U && req->batch.finishMultiSubmit(static_cast<uint32_t>(rc))) {
      directDeferredPush(req);
    }
    __atomic_fetch_add(&perfSubTicks, mach_absolute_time() - subStart, __ATOMIC_RELAXED);
    __atomic_fetch_add(&perfFastCount, 1ULL, __ATOMIC_RELAXED);
    return kDirectTrySubmitted;
  }

  int tryTakeExtraStage() {
    IOLockLock(gate);
    const int idx = directTryTakeExtraStage(directStageFree, directFallbackQueued);
    IOLockUnlock(gate);
    return idx;
  }

  void returnExtraStage(unsigned idx) {
    IOLockLock(gate);
    directStageFree |= 1U << idx;
    IOLockWakeup(gate, &activeRanges, false);
    IOLockUnlock(gate);
  }

  // Mark newly written pages present in memory and record dirty bitmap blocks; no medium bitmap write occurs
  // here so a bitmap bit never hits NAND ahead of unflushed cached data (persisted in flushDirectStore).
  bool directMarkPresent(uint64_t index, uint32_t count) {
    if (overlay.hasRange(index, count)) return true;
    IOLockLock(bitmapLock);
    const uint64_t before = __atomic_load_n(&overlay.present, __ATOMIC_RELAXED);
    const bool ok = overlay.markRangeDirty(index, count);
    if (ok && __atomic_load_n(&overlay.present, __ATOMIC_RELAXED) != before) {
      syncCoalescer.onDirtyBitmapSet();
    }
    IOLockUnlock(bitmapLock);
    return ok;
  }

  // Persist write-back data and dirty bitmap blocks in order: SYNCHRONIZE CACHE -> dirty bitmap -> SYNCHRONIZE CACHE.
  bool flushDirectStore() {
    if (!native_ufs_store_sync) return false;
    if (!directConcurrent || !bitmapLock) return native_ufs_store_sync() != 0;
    struct SyncOps {
      bool write(uint64_t b, uint32_t n, const void *s) { return native_ufs_store_write_cached && native_ufs_store_write_cached(b, n, s) != 0; }
      bool sync() { return native_ufs_store_sync && native_ufs_store_sync() != 0; }
    } sops;
    IOLockLock(bitmapLock);
    const bool ok = overlay.syncDeferred(sops);
    IOLockUnlock(bitmapLock);
    return ok;
  }

  IOReturn syncDirectStore(bool force) {
    if (!directConcurrent || !syncLock || !gate) {
      if (!beginAllBarriers()) return kIOReturnNotReady;
      IOLockLock(gate);
      const bool okOnline = online;
      const bool needSync = okOnline && direct && overlay.active && !overlay.readOnly;
      IOLockUnlock(gate);
      IOReturn result = okOnline ? kIOReturnSuccess : kIOReturnNotReady;
      if (needSync) {
        if (!flushDirectStore()) {
          __atomic_store_n(&directFailed, true, __ATOMIC_RELEASE);
          native_data_persist_state = 5;
          __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
          result = kIOReturnIOError;
        } else {
          __atomic_fetch_add(&native_data_persist_syncs, 1, __ATOMIC_RELAXED);
        }
      }
      endAllBarriers();
      return result;
    }
    IOLockLock(gate);
    const bool fastOnline = online;
    const bool fastDirect = direct && overlay.active && !overlay.readOnly;
    IOLockUnlock(gate);
    if (!fastOnline) return kIOReturnNotReady;
    if (!fastDirect) return kIOReturnSuccess;
    struct CoalesceOps {
      NativeRamBlock *self;
      void lockSync() { IOLockLock(self->syncLock); }
      void unlockSync() { IOLockUnlock(self->syncLock); }
      bool beginBarrier() { return self->beginWriteBarrier(); }
      void endBarrier() { self->endWriteBarrier(); }
      bool isOnline() {
        IOLockLock(self->gate);
        const bool ok = self->online;
        IOLockUnlock(self->gate);
        return ok;
      }
      bool flush() { return self->flushDirectStore(); }
      bool hasDirty() {
        if (!self->bitmapLock) return self->overlay.hasDirtyBitmap();
        IOLockLock(self->bitmapLock);
        const bool dirty = self->overlay.hasDirtyBitmap();
        IOLockUnlock(self->bitmapLock);
        return dirty;
      }
    } cops = { this };
    bool didFlush = false;
    const int rc = syncCoalescer.sync(cops, force, &didFlush);
    __atomic_store_n(&native_data_persist_syncs_coalesced, syncCoalescer.coalescedCount(), __ATOMIC_RELAXED);
    if (rc == 0) return kIOReturnNotReady;
    if (rc < 0) {
      __atomic_store_n(&directFailed, true, __ATOMIC_RELEASE);
      native_data_persist_state = 5;
      __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
      return kIOReturnIOError;
    }
    if (didFlush) __atomic_fetch_add(&native_data_persist_syncs, 1, __ATOMIC_RELAXED);
    return kIOReturnSuccess;
  }

  // Concurrent direct-mode I/O: runs without holding `gate`, delegating to DirectConcurrent.h::directDiskIOConcurrent.
  template<class Seed>
  uint64_t directIOConcurrent(const Seed &seed, IOMemoryDescriptor *buffer, bool write, uint64_t offset,
                              uint64_t length, unsigned primaryStage, bool *storeError) {
    struct Env {
      NativeRamBlock *self;
      IOMemoryDescriptor *buffer;
      uint8_t *stageBuf(unsigned idx) { return self->directStages[idx].buf; }
      uint32_t stagePages(unsigned idx) { return self->directStages[idx].pages; }
      int tryTakeExtraStage() { return self->tryTakeExtraStage(); }
      void returnExtraStage(unsigned idx) { self->returnExtraStage(idx); }
      uint64_t readBuf(uint64_t off, void *dst, uint64_t len) { return buffer->readBytes(off, dst, len); }
      uint64_t writeBuf(uint64_t off, const void *src, uint64_t len) { return buffer->writeBytes(off, src, len); }
      bool readSync(uint64_t blk, uint32_t pages, void *dst) { return native_ufs_store_read && native_ufs_store_read(blk, pages, dst) != 0; }
      bool writeSync(uint64_t blk, uint32_t pages, const void *src) { return native_ufs_store_write_cached && native_ufs_store_write_cached(blk, pages, src) != 0; }
      bool markPresent(uint64_t pageIndex, uint32_t pages) { return self->directMarkPresent(pageIndex, pages); }
      void accountLoaded(uint32_t pages) { __atomic_fetch_add(&native_data_persist_loaded, pages, __ATOMIC_RELAXED); }
      bool canAsyncBatch() { return self->asyncWaitLock != nullptr; }
      void lockWait() { IOLockLock(self->asyncWaitLock); }
      void unlockWait() { IOLockUnlock(self->asyncWaitLock); }
      void sleepWait(void *event) {
        uint64_t deadline;
        clock_interval_to_deadline(10, kSecondScale, &deadline);
        if (IOLockSleepDeadline(self->asyncWaitLock, event, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
          unlockWait();
          if (native_ufs_store_recover_wait) native_ufs_store_recover_wait();
          lockWait();
        }
      }
      void wakeWait(void *event) { IOLockWakeup(self->asyncWaitLock, event, true); }
      int submitAsync(bool isWrite, uint64_t blk, uint32_t pages, void *buf,
                      void (*cb)(void *, int, bool), void *ctx) {
        if (isWrite) return native_ufs_store_write_async ? native_ufs_store_write_async(blk, pages, buf, 0, cb, ctx) : -1;
        return native_ufs_store_read_async ? native_ufs_store_read_async(blk, pages, buf, cb, ctx) : -1;
      }
    } env = { this, buffer };
    return directDiskIOConcurrent(seed, overlay, env, primaryStage, write, offset, length, storeError);
  }

  void storeUnmapOpen();
  void storeUnmapStatus();
  struct StoreOps {
    // UniXNU-piano: the set-up's calls get native-ram-trace=1's lines (attachStore sets traceBitmap to the bitmap's size); 0: none.
    uint64_t traceBitmap = 0;
    bool read(uint64_t b, uint32_t n, void *d) {
      __atomic_fetch_add(&native_data_persist_loaded, n, __ATOMIC_RELAXED);
      if (!native_ufs_store_read) return false;
      if (!traceBitmap) return native_ufs_store_read(b, n, d);
      storeTraceIo('r', b, n, traceBitmap, false, false, nullptr);
      const bool ok = native_ufs_store_read(b, n, d);
      storeTraceIo('r', b, n, traceBitmap, true, ok, d);
      return ok;
    }
    bool write(uint64_t b, uint32_t n, const void *s) {
      if (!native_ufs_store_write) return false;
      if (!traceBitmap) return native_ufs_store_write(b, n, s);
      storeTraceIo('w', b, n, traceBitmap, false, false, nullptr);
      const bool ok = native_ufs_store_write(b, n, s);
      storeTraceIo('w', b, n, traceBitmap, true, ok, s);
      return ok;
    }
    bool sync() {
      if (!native_ufs_store_sync) return false;
      if (!traceBitmap) return native_ufs_store_sync();
      storeTrace("cache sync");
      const bool ok = native_ufs_store_sync();
      storeTrace(ok ? "synced" : "cache sync FAILED");
      return ok;
    }
  };
  void persistFailed() { overlay.active = false; native_data_persist_state = 5; __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED); }
public:
  // Called once, before the Data volume is mounted (native_ram_block_volume_seed): open the store window, put the pages that
  // earlier boots changed back into the sparse disk, and from then on write changed pages through. The seed identity
  // (seedHash) is not affected. Any refusal or error leaves the disk volatile, exactly as without persistence.
  // Boot arguments:
  //   sheng-data-reset=1|2   start the store over, whatever it holds (the old pages are dropped, not applied); 2 also asks for Setup
  //                          (BootWatchdogPolicy.c)
  //   data-store-replace=1   UniXNU-piano: replace a store made for another seed. Without it such a store is kept untouched and Data
  //                          runs volatile for this boot (state 7). =0x<8 hex>: only the store whose seed begins with those digits.
  //   data-store-flatten=1   UniXNU-piano: write every seed page the store lacks into it, then mark it self-contained (resumable)
  static bool discardRequested() { uint32_t v = 0; return PE_parse_boot_argn("sheng-data-reset", &v, sizeof v) && (v == 1 || v == 2); }
  static uint32_t replaceRequested() { uint32_t v = 0; return PE_parse_boot_argn("data-store-replace", &v, sizeof v) ? v : 0; }
  static bool flattenRequested() { uint32_t v = 0; return PE_parse_boot_argn("data-store-flatten", &v, sizeof v) && v == 1; }
  //   data-store-lba=N       UniXNU-piano (2026-11-13, a second store:): the store window must start at LBA N
  //                          (NativeUfs refuses another place) and the store must be bound to it (PersistOverlay.h kBound): a valid
  //                          store not bound to N is kept as another seed's; a new store is bound to N. 0 or absent: as before.
  static uint64_t bindRequested() { uint64_t v = 0; return PE_parse_boot_argn("data-store-lba", &v, sizeof v) ? v : 0; }
  static void seedText(const uint8_t digest[32], char out[9]) { snprintf(out, 9, "%08x", persist::seedTag(digest)); }
  static constexpr uint32_t kFlattenPages = 256;   // 1 MiB per flatten run
  // data-store-flatten (PersistOverlay.h flatten): only this seed's store, open read-write. Runs before the disk is published.
  void flattenStore() {
    char ours[9], theirs[9];
    seedText(seedHash, ours);
    seedText(overlay.storeSeed, theirs);
    if (!direct || !overlay.active || overlay.readOnly) {
      IOLog("NativeRamBlock: data-store-flatten=1: the store is not open read-write this boot (state %u); nothing flattened\n",
            native_data_persist_state);
      return;
    }
    if (overlay.selfContained) {
      IOLog("NativeRamBlock: data-store-flatten=1: the store is self-contained already (made with seed %s); nothing to do\n", theirs);
      return;
    }
    uint8_t *buffer = static_cast<uint8_t *>(IOMallocZero(kFlattenPages * persist::kBlock));
    const uint32_t runPages = buffer ? kFlattenPages : kStagePages;
    const uint64_t before = overlay.present;
    uint64_t written = 0;
    IOLog("NativeRamBlock: flatten: seed %s, %llu of %llu pages present; writing the seed's other pages into the store\n",
          ours, overlay.present, overlay.pages);
    StoreOps ops;
    int result = isBig ? overlay.flatten(ops, big, buffer ? buffer : stage, runPages, &written)
                       : overlay.flatten(ops, sparse, buffer ? buffer : stage, runPages, &written);
    if (buffer) IOFree(buffer, kFlattenPages * persist::kBlock);
    native_data_persist_flattened = written;
    native_data_persist_present = overlay.present;
    native_data_persist_flags = overlay.flags;
    if (result > 0) {
      IOLog("NativeRamBlock: flatten done: %llu seed pages written now (%llu present before, %llu now); the store is self-contained: "
            "any seed boots it from now on, a seed only starts a new store\n", written, before, overlay.present);
    } else {
      // Every run that reached the medium carries its bits; what is on the medium is still this seed's valid store.
      directFailed = true;
      native_data_persist_state = 5;
      __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
      IOLog("NativeRamBlock: flatten stopped by a store error after %llu pages: the store stays seed %s's and valid; Data writes are off "
            "this boot; data-store-flatten=1 again resumes it\n", written, ours);
    }
  }
  void attachStore() {
    if (!gate) return;
    IOLockLock(gate);
    if (storeAttached) { IOLockUnlock(gate); return; }
    storeAttached = true;
    char ours[9], theirs[9] = "-";
    const char *unavailable = nullptr;
    uint64_t requiredBlocks = 0;
    seedText(seedHash, ours);
    if (isBig || sparse.pages) {
      uint64_t diskPages = (isBig ? big.bytes : sparse.bytes) / 4096;
      if (diskPages) requiredBlocks = persist::windowBlocks(diskPages);
    }
    unsigned mode = &native_ufs_store_mode ? native_ufs_store_mode() : 0;
    storeTrace("set-up: data-persist=%u, seed %s, %s disk", mode, ours, isBig ? "large" : sparse.pages ? "sparse" : "flat");
    if (mode && (sparse.pages || isBig) && &native_ufs_store_open && &native_ufs_store_read && &native_ufs_store_write &&
        &native_ufs_store_sync && &native_ufs_store_gpt_check) {
      uint64_t pages = (isBig ? big.bytes : sparse.bytes) / 4096, first = 0;
      const char *why = "";
      requiredBlocks = persist::windowBlocks(pages);
      native_data_persist_pages = pages;
      storeTrace("GPT check");
      native_data_persist_gpt = native_ufs_store_gpt_check();
      storeTrace("GPT check: %u; opening the window (%llu blocks)", native_data_persist_gpt, requiredBlocks);
      if (!native_ufs_store_open(requiredBlocks, &first, &why)) {
        native_data_persist_state = 4;
        unavailable = (why && why[0]) ? why : "store window refused";
        storeTrace("window refused: %s", why);
        IOLog("NativeRamBlock: persistent store refused: %s\n", why);
      } else {
        native_data_persist_first_lba = first;
        uint64_t bb = persist::bitmapBlocks(pages);
        overlayBits = static_cast<uint8_t *>(IOMallocZero(bb * persist::kBlock));
        overlayDirty = static_cast<uint8_t *>(IOMallocZero(persist::dirtyBitmapBytes(pages)));
        stage = static_cast<uint8_t *>(IOMallocZero(kStagePages * persist::kBlock));
        overlay.setDirtyBitmap(overlayDirty);
        StoreOps ops;
        if (gStoreTrace) ops.traceBitmap = bb;
        storeTrace("window open at LBA %llu; opening the store (%s, data-store-replace %#x, sheng-data-reset %d)", first,
                   mode == 1 ? "read only" : "read-write", replaceRequested(), discardRequested() ? 1 : 0);
        const uint64_t bind = bindRequested();
        persist::Open result = overlayBits && stage ? overlay.open(ops, pages, seedHash, mode == 1, overlayBits, discardRequested(),
                                                                   replaceRequested(), bind)
                                                    : persist::Open::Failed;
        if (bind)
          IOLog("NativeRamBlock: data-store-lba=%llu: window at LBA %llu, store %s\n", bind, first,
                overlay.boundElsewhere ? (overlay.boundLba ? "bound to another window: kept" : "not bound to a window: kept")
                : result == persist::Open::Fresh ? "new, bound to it" : overlay.boundLba == bind ? "bound to it" : "-");
        storeTrace("store opened: %s (header check %d, generation %llu, present %llu)",
                   result == persist::Open::Resumed ? "resumed" : result == persist::Open::Fresh ? "fresh"
                   : result == persist::Open::Blank ? "blank" : result == persist::Open::Kept ? "kept" : "FAILED",
                   overlay.header, overlay.generation, overlay.present);
        native_data_persist_header = static_cast<uint32_t>(overlay.header);
        native_data_persist_flags = overlay.flags;
        native_data_persist_store_tag = persist::seedTag(overlay.storeSeed);
        if (overlay.header == 0 || overlay.header == 3) seedText(overlay.storeSeed, theirs);
        if (result == persist::Open::Failed) {
          native_data_persist_state = 4;
          overlay.active = false;
          unavailable = (!overlayBits || !stage) ? "store buffer allocation failed" : "store open failed";
        } else if (result == persist::Open::Blank) {
          native_data_persist_state = 1;
          unavailable = "store is blank (read-only mode)";
        } else if (result == persist::Open::Kept) {
          // UniXNU-piano store guard: another seed's store (a test image, a rebuilt seed) is never replaced without being asked to.
          native_data_persist_state = 7;
          overlay.active = false;
          unavailable = overlay.boundElsewhere
                          ? (overlay.boundLba ? "kept: store bound to another window" : "kept: store not bound to a window")
                          : "kept: store belongs to another seed";
          IOLog("NativeRamBlock: the store belongs to seed %s (this seed %s): kept; Data is volatile this boot; data-store-replace=1 starts over\n",
                theirs, ours);
        } else if (result == persist::Open::Fresh) {
          native_data_persist_state = 3;
          direct = mode == 2;
          if (!direct) unavailable = "read-only mode";
          if (overlay.replaced)
            IOLog("NativeRamBlock: the store was started over on request (data-store-replace or sheng-data-reset): a new store for seed %s, "
                  "generation %llu\n", ours, overlay.generation);
        } else if (mode == 2) {
          // Resumed read-write: nothing is copied into RAM. The window answers for every page whose bit is set.
          direct = true;
          native_data_persist_state = 2;
        } else if (isBig) {
          // A large disk has no RAM copy to load the store into (the loader below would need sparse.pages): the probe proves the
          // header and bitmap and leaves them alone.
          native_data_persist_state = 6;
          overlay.active = false;
          unavailable = "read-only probe on large disk";
          IOLog("NativeRamBlock: read-only probe: the store's %llu pages are not applied to a large disk; Data is the seed's this boot\n",
                overlay.present);
        } else {
          if (overlay.selfContained && !overlay.sameSeed) {
            // The store holds every page of its own seed; this seed's pages must not show through its clear bits.
            for (uint64_t i = 0; i < sparse.bytes / 4096; ++i)
              if (sparse.pages[i]) { IOFreeData(sparse.pages[i], 4096); sparse.pages[i] = nullptr; sparse.resident -= 4096; }
          }
          struct Loader {
            NativeRamBlock *self;
            bool operator()(uint64_t i, const uint8_t *page) {
              if (i >= self->sparse.bytes / 4096) return false;
              if (!self->sparse.pages[i]) {
                uint8_t *fresh = static_cast<uint8_t *>(IOMallocZeroData(4096));
                if (!fresh) return false;
                self->sparse.pages[i] = fresh;
                self->sparse.resident += 4096;
              }
              memcpy(self->sparse.pages[i], page, 4096);
              __atomic_fetch_add(&native_data_persist_loaded, 1, __ATOMIC_RELAXED);
              return true;
            }
          } load = { this };
          if (overlay.forEachPresent(ops, load, stage, kStagePages)) {
            native_data_persist_state = mode == 1 ? 6 : 2;
            if (mode == 1) unavailable = "read-only mode";
            native_ram_block_resident_bytes = sparse.resident;
          } else {
            // A partly restored disk would be worse than a volatile one, but the pages already copied are consistent
            // overlay content; stop writing back and let the system decide what it can mount.
            native_data_persist_state = 4;
            overlay.active = false;
            unavailable = "store replay failed";
          }
        }
        if (result == persist::Open::Resumed && overlay.selfContained)
          IOLog("NativeRamBlock: self-contained store (made with seed %s, %llu pages flattened; this seed %s): the seed is not read\n",
                theirs, overlay.flattened, ours);
        if (flattenRequested()) {
          if (result == persist::Open::Kept)
            IOLog("NativeRamBlock: data-store-flatten=1: the store is seed %s's and flattens only under that seed; nothing written\n", theirs);
          else flattenStore();
        }
        native_data_persist_present = overlay.present;
        native_data_persist_gpt_after = native_ufs_store_gpt_check();
        if (direct && !directFailed && overlay.active && !overlay.readOnly) {
          initDirectStages();
          storeUnmapOpen();
        }
      }
    } else if (mode) {
      unavailable = "persistent store backend unavailable";
    }
    if (isBig && !direct) {
      // UniXNU-piano: a large seed without the store open read-write runs volatile (VolatileDisk.h) instead of refusing writes, its
      // pages from a budgeted pool that a refill thread fills (VolatilePool.h): the I/O path never allocates.
      vol.bytes = big.bytes;
      pool.budgetPages = volatileBudgetPages();
      pool.metaReservePages = volatileDefaultMetaReservePages(pool.budgetPages);
      pool.prefillPages = volatileReservePages(pool.budgetPages);
      pool.chunkCapacity = VolatilePool::capacityFor(pool.budgetPages);
      pool.chunks = static_cast<VolatileChunk *>(IOMallocZero(pool.chunkCapacity * sizeof(VolatileChunk)));
      refillStartedAt = mach_absolute_time();
      vol.dir = static_cast<uint8_t ***>(IOMallocZero(VolatileDisk::entries(vol.bytes) * sizeof(uint8_t **)));
      thread_t refill = nullptr;
      if (vol.dir && pool.chunks) {
        retain();                                     // the refill thread's; released when it ends (stop())
        if (kernel_thread_start(volatileRefillThread, this, &refill) != KERN_SUCCESS) { release(); refill = nullptr; }
        else thread_deallocate(refill);
      }
      if (!refill) {
        if (vol.dir) IOFree(vol.dir, VolatileDisk::entries(vol.bytes) * sizeof(uint8_t **));
        if (pool.chunks) IOFree(pool.chunks, pool.chunkCapacity * sizeof(VolatileChunk));
        vol.dir = nullptr; pool.chunks = nullptr; pool.chunkCapacity = 0;
        IOLog("NativeRamBlock: the volatile disk could not be set up: Data writes are refused this boot\n");
      } else {
        // Unmap (TRIM) gives APFS's freed blocks back to the pool, so the disk holds about the live data, not every block ever written.
        uint32_t unmap = 1;
        PE_parse_boot_argn("data-volatile-unmap", &unmap, sizeof unmap);
        unmapOn = unmap != 0;
        if (unmapOn) {
          if (OSDictionary *features = OSDictionary::withCapacity(1)) {
            features->setObject(kIOStorageFeatureUnmap, kOSBooleanTrue);
            setProperty(kIOStorageFeaturesKey, features);
            features->release();
          }
        }
        erhai_log::logf("NativeRamBlock: ",
                        "volatile: budget %llu MiB (%llu MiB meta reserve, data-volatile-mib), %llu MiB reserved at start (data-volatile-reserve-mib), "
                        "chunks of 2 MiB down to a page; a write past the budget (no space, after %u ms TRIM grace) or after %u ms without pages (no memory) fails as an "
                        "I/O error; unmap %s",
                        pool.budgetPages / 256, pool.metaReservePages / 256, pool.prefillPages / 256, kSpaceWaitMs, kAdmitMs, unmapOn ? "on" : "off (data-volatile-unmap=0)");
      }
    }
    if (directFailed && !unavailable) unavailable = "flatten failed; Data writes disabled";
    setProperty("DataStoreState", static_cast<uint64_t>(native_data_persist_state), 32);
    setProperty("DataStoreDirect", direct ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("DataStoreRequiredBlocks", requiredBlocks, 64);
    if ((!direct || directFailed) && unavailable && unavailable[0]) {
      if (OSString *text = OSString::withCString(unavailable)) {
        setProperty("DataStoreUnavailable", text);
        text->release();
      }
    }
    if (!direct)
      IOLog("NativeRamBlock: Data is volatile this boot (state %u, data-persist=%u): its changes stay in RAM and are gone at the next boot\n",
            native_data_persist_state, mode);
    // generation and present (the store's, as found or made): a boot after a kept one shows the same two numbers if nothing wrote.
    erhai_log::logf("NativeRamBlock: ",
                    "Data store state %u (1 blank, 2 resumed, 3 fresh, 4 failed, 7 kept), header %u, first LBA %llu, %llu pages, "
                    "direct %d, seed %s, store seed %s, flags %u, generation %llu, present %llu",
                    native_data_persist_state, native_data_persist_header, native_data_persist_first_lba, native_data_persist_pages, direct,
                    ours, theirs, native_data_persist_flags, overlay.generation, overlay.present);
    storeTrace("set-up done");
    const bool growWorkers = direct && directConcurrent;
    IOLockUnlock(gate);
    if (growWorkers) io.addWorkers(31, "NativeRamBlock.IO");
  }

  bool available() const { return online && (memory || sparse.pages || isBig) && capacity; }
  bool seedInfo(uint64_t *base,uint64_t *bytes,uint8_t hash[32]) {
    if(!gate || !base || !bytes || !hash)return false;
    IOLockLock(gate);bool ready=available();
    if(ready){*base=(sparse.pages||isBig)?0:reinterpret_cast<uint64_t>(memory);*bytes=capacity*512;memcpy(hash,seedHash,32);}
    IOLockUnlock(gate);return ready;
  }
  // The project image's disk (NativeProjectDisk below): attached in start(), registered with the Data disk's publish thread.
  IOService *projectDisk = nullptr;
  void publishProject() {
    if (!projectDisk) return;
    markInternalStorage(projectDisk, "RAM");
    projectDisk->registerService();
    projectDisk->release();
    projectDisk = nullptr;
  }
  void dropProject(IOService *provider) {
    if (!projectDisk) return;
    projectDisk->detach(provider);
    projectDisk->release();
    projectDisk = nullptr;
  }
  bool start(IOService *) override;
  void stop(IOService *) override;
  void free() override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
  void systemWillShutdown(IOOptionBits specifier) override;
  void joinPower();
  IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
  UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
  char *getVendorString() override { return const_cast<char *>("Native"); }
  char *getProductString() override { return const_cast<char *>("RAM Data"); }
  char *getRevisionString() override { return const_cast<char *>("1.0"); }
  char *getAdditionalDeviceInfoString() override { return const_cast<char *>("volatile storage; no persistent trust claim"); }
  IOReturn reportBlockSize(UInt64 *value) override { *value = 512; return kIOReturnSuccess; }
  IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock(UInt64 *value) override { *value = capacity - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState(bool *present, bool *changed) override {
    *present = online; if (changed) *changed = false; return kIOReturnSuccess;
  }
  IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn doSynchronizeCache() override {
    return syncDirectStore(false);
  }
  IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache(); }
  IOReturn getWriteCacheState(bool *value) override {
    *value = direct && overlay.active && !overlay.readOnly;
    return kIOReturnSuccess;
  }
  IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
  IOReturn doAsyncReadWrite(IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *) override;
  __attribute__((noinline)) BlockIOResult transfer(IOMemoryDescriptor *, UInt64, UInt64, UInt64);
  IOReturn unmap(IOBlockStorageDeviceExtent *, UInt32);
  IOReturn unmapDirectConcurrent(IOBlockStorageDeviceExtent *, UInt32);
  IOReturn doUnmap(IOBlockStorageDeviceExtent *, UInt32, IOStorageUnmapOptions) override;
};
OSDefineMetaClassAndStructors(NativeRamBlock, IOBlockStorageDevice)

// The project image's disk (ProjectDisk.h): read-only, a sibling of the Data disk under the same provider. APFS finds its volume by
// UUID like any other; the kernel mounts it before launchd starts.
volatile uint64_t native_project_disk_bytes = 0;
volatile uint64_t native_project_disk_reads = 0;
class NativeProjectDisk : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(NativeProjectDisk)
  PackedView view;
public:
  bool open(const uint8_t *image, uint64_t bytes) {
    struct Ops { void *allocate(uint64_t n) { return IOMallocZero(n); } } ops;
    return packedViewOpen(view, image, bytes, ops);
  }
  void free() override {
    if (view.data) IOFree(view.data, (view.count ? view.count : 1) * sizeof(uint64_t));
    view = {};
    IOBlockStorageDevice::free();
  }
  IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
  UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
  char *getVendorString() override { return const_cast<char *>("Native"); }
  char *getProductString() override { return const_cast<char *>("Project Image"); }
  char *getRevisionString() override { return const_cast<char *>("1.0"); }
  char *getAdditionalDeviceInfoString() override { return const_cast<char *>("read-only image from the boot bundle"); }
  IOReturn reportBlockSize(UInt64 *value) override { *value = 512; return kIOReturnSuccess; }
  IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock(UInt64 *value) override { *value = view.bytes / 512 - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState(bool *present, bool *changed) override {
    *present = true; if (changed) *changed = false; return kIOReturnSuccess;
  }
  IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection(bool *value) override { *value = true; return kIOReturnSuccess; }
  IOReturn doSynchronizeCache() override { return kIOReturnSuccess; }
  IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return kIOReturnSuccess; }
  IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
  IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, IOStorageAttributes *,
      IOStorageCompletion *completion) override {
    const uint64_t blocks = view.bytes / 512;
    if (!buffer || !completion || !completion->action || !count || block >= blocks || count > blocks - block ||
        buffer->getLength() < count * 512) return kIOReturnBadArgument;
    if (buffer->getDirection() != kIODirectionIn) return kIOReturnNotWritable;
    struct Ops {
      IOMemoryDescriptor *buffer;
      uint64_t copy(uint64_t at, const void *p, uint64_t n) { return buffer->writeBytes(at, p, n); }
    } ops = {buffer};
    const uint64_t done = packedViewRead(view, block * 512, count * 512, ops);
    __atomic_fetch_add(&native_project_disk_reads, 1, __ATOMIC_RELAXED);
    IOStorage::complete(completion, done == count * 512 ? kIOReturnSuccess : kIOReturnIOError, done);
    return kIOReturnSuccess;
  }
};
OSDefineMetaClassAndStructors(NativeProjectDisk, IOBlockStorageDevice)

// The attached and started disk, not yet registered; nullptr (and a log line) when the bytes are no packed disk.
static IOService *prepareProjectDisk(IOService *provider, const uint8_t *image, uint64_t bytes)
{
  NativeProjectDisk *disk = OSTypeAlloc(NativeProjectDisk);
  bool attached = false;
  if (disk && disk->init(nullptr) && disk->open(image, bytes) && (attached = disk->attach(provider)) && disk->start(provider)) {
    uint64_t last = 0;
    disk->reportMaxValidBlock(&last);
    native_project_disk_bytes = (last + 1) * 512;
    IOLog("NativeRamBlock: project image: %llu bytes packed, a read-only disk of %llu MiB\n", bytes, (last + 1) >> 11);
    return disk;
  }
  IOLog("NativeRamBlock: project image: %llu bytes after the Data seed are not a packed disk or could not be attached; "
        "the system runs without it\n", bytes);
  if (attached) disk->detach(provider);
  if (disk) disk->release();
  return nullptr;
}

#include <kern/thread.h>
extern "C" int native_ufs_store_ready(void) __attribute__((weak));   // NativeUfs
// UniXNU-piano (UPSTREAM): publish once IOResources has matched IOBSD
static void publishWhenBSDMatched(void *argument, wait_result_t)
{
  NativeRamBlock *ram = static_cast<NativeRamBlock *>(argument);
  uint32_t trace = 0;   // UniXNU-piano: native-ram-trace=1, the set-up's lines (storeTrace above)
  gStoreTrace = PE_parse_boot_argn("native-ram-trace", &trace, sizeof trace) && trace == 1;
  gStoreTraceStart = mach_absolute_time();
  storeTrace("publish thread: waiting for IOBSD");
  if (OSDictionary *matching = IOService::resourceMatching(kIOBSDKey)) {
    if (IOService *resources = IOService::waitForMatchingService(matching)) resources->release();
    matching->release();
  }
  ram->publishProject();   // before the wait for the Data store: the image does not depend on it
  // UniXNU-piano: the store is part of NativeUfs's root layout: wait for it (60 s at most), open the store, then publish the disk,
  // so APFS never reads Data before its changed pages are attached.
  if (native_ufs_store_mode && native_ufs_store_mode() && native_ufs_store_ready) {
    storeTrace("IOBSD matched; waiting for NativeUfs's root layout (data-persist=%u)", native_ufs_store_mode());
    unsigned waited = 0;
    for (; waited < 600 && !native_ufs_store_ready(); ++waited) IOSleep(100);
    storeTrace("root layout: ready %d after %u ms", native_ufs_store_ready(), waited * 100);
  } else {
    storeTrace("IOBSD matched; data-persist=0: no store to open");
  }
  ram->attachStore();
  ram->joinPower();   // UniXNU-piano: native-ufs-suspend=1 with the store open read-write (PowerHold.h); else nothing
  storeTrace("registering the disk");
  ram->registerService();
  storeTrace("disk registered");
  ram->release();
}

bool NativeRamBlock::start(IOService *provider)
{
  if (!IOBlockStorageDevice::start(provider)) return false;
  markInternalStorage(this, "RAM");
  // DRAM capacity is the sum of the board banks, not an interval from the lowest bank.
  IOLog("NativeRamBlock: RAM window 0x%lx..0x%lx (%lu MiB); DRAM total %llu MiB; max_mem %llu MiB\n", gPhysBase,
        gPhysBase + gPhysSize, gPhysSize >> 20, (unsigned long long)(gDramSize >> 20), (unsigned long long)(max_mem >> 20));
  IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
  if (!map) return false;
  OSData *packed = OSDynamicCast(OSData, map->getProperty("PackedRAMDisk"));
  OSData *range = OSDynamicCast(OSData, map->getProperty("RAMDisk"));
  if(packed && range){map->release();return false;}
  if(packed)range=packed;
  bool packedInput=packed!=nullptr;
  uint64_t physical = 0, bytes = 0;
  if (range && range->getLength() == 16) {
    memcpy(&physical, range->getBytesNoCopy(), 8);
    memcpy(&bytes, static_cast<const uint8_t *>(range->getBytesNoCopy()) + 8, 8);
  }
  map->release();
  // Boot memory belongs to the loader/kernel; never allocate or free it here.
  if (!bytes || bytes > 0x80000000 || (physical & 4095) || (!packedInput && (bytes & 4095)) ||
      physical < gPhysBase || bytes > gPhysSize || physical - gPhysBase > gPhysSize - bytes) return false;
  memory = reinterpret_cast<uint8_t *>(ml_static_ptovirt(physical));
  if (!memory || !(gate = IOLockAlloc())) return false;
  // The field holds the Data seed and, after it, the project image when the bundle has one (ProjectDisk.h).
  const uint8_t *projectImage=nullptr;uint64_t projectBytes=0;
  if(packedInput){
    uint64_t span=0;
    if(!ramPackedSpan(memory,bytes,&span))return false;
    projectImage=memory+span;projectBytes=bytes-span;bytes=span;
  }
  uint64_t logical=bytes;
  if(packedInput){
    if(!ramPackedLayout(memory,bytes,&logical))return false;
    struct ImportOps {uint8_t *allocate(){return static_cast<uint8_t *>(IOMallocZeroData(4096));} void free(uint8_t *p){if(p)IOFreeData(p,4096);}} ops;
    if(logical>=0x80000000ULL){
      uint64_t nonzero=0;
      if(!seedCountNonzero(memory,bytes,&nonzero))return false;
      big.bytes=logical;big.capacity=nonzero;
      big.index=static_cast<uint64_t *>(IOMallocZero((nonzero?nonzero:1)*sizeof(uint64_t)));
      big.page=static_cast<uint8_t **>(IOMallocZero((nonzero?nonzero:1)*sizeof(uint8_t *)));
      if(!big.index||!big.page||!seedImportSparse(big,memory,bytes,ops)){ for(uint64_t k=0;k<big.count;++k) ops.free(big.page[k]); if (big.index) IOFree(big.index, (nonzero?nonzero:1)*sizeof(uint64_t)); if (big.page) IOFree(big.page, (big.capacity?big.capacity:1)*sizeof(uint8_t *)); big = {}; return false; }
      isBig=true;sparse.bytes=logical;
    }else{
      sparse.bytes=logical;
      sparse.pages=static_cast<uint8_t **>(IOMallocZero((logical/4096)*sizeof(uint8_t *)));
      if(!ramSparseImport(sparse,memory,bytes,ops))return false;
    }
  }
  capacity = logical / 512;
  SHA256_CTX context;
  SHA256_Init(&context);
  if(isBig){
    seedIdentity(big,context,[](SHA256_CTX &c){SHA256_Init(&c);},[](SHA256_CTX &c,const void *p,size_t n){SHA256_Update(&c,p,n);},
                 [](SHA256_CTX &c,uint8_t *out){SHA256_Final(out,&c);},seedHash);
    memory=nullptr;
  }else{
  if(sparse.pages){
    static const uint8_t zero[4096]={};
    for(uint64_t i=0;i<logical/4096;++i)SHA256_Update(&context,sparse.pages[i]?sparse.pages[i]:zero,4096);
    memory=nullptr;
  }else SHA256_Update(&context, memory, bytes);
  SHA256_Final(seedHash, &context);
  }
  memcpy(native_ram_block_seed_sha256,seedHash,32);
  native_ram_block_bytes = logical;
  native_ram_block_sparse=(sparse.pages||isBig)?1:0;
  native_ram_block_resident_bytes=isBig?big.resident:sparse.pages?sparse.resident:logical;
  if (!io.start(1, "NativeRamBlock.IO")) return false;
  online = true;
  native_ram_block_ready = 1;
  if(projectBytes)projectDisk=prepareProjectDisk(provider,projectImage,projectBytes);
  retain();
  thread_t thread;
  if (kernel_thread_start(publishWhenBSDMatched, this, &thread) != KERN_SUCCESS) {
    dropProject(provider);
    online = false;
    native_ram_block_ready = 0;
    io.stop();
    release();
    return false;
  }
  thread_deallocate(thread);
  return true;
}

IOReturn NativeRamBlock::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
    IOStorageAttributes *, IOStorageCompletion *completion)
{
  if (!buffer || !completion || !completion->action || !count || block >= capacity ||
      count > capacity - block || buffer->getLength() < count * 512 ||
      (buffer->getDirection() != kIODirectionIn && buffer->getDirection() != kIODirectionOut)) return kIOReturnBadArgument;
  const uint64_t bytes = count * 512;
  const unsigned szIdx = bytes <= 4096 ? 0 : bytes <= 131072 ? 1 : bytes <= 1048576 ? 2 : 3;
  __atomic_fetch_add(&perfSz[szIdx], 1ULL, __ATOMIC_RELAXED);

  const int fast = trySubmitDirectAsync(buffer, block, count, *completion);
  if (fast == kDirectTrySubmitted) return kIOReturnSuccess;
  if (fast == kDirectTryError) return kIOReturnIOError;

  __atomic_fetch_add(&perfFbCount, 1ULL, __ATOMIC_RELAXED);
  const bool write = buffer->getDirection() == kIODirectionOut;
  uint64_t fallbackFlag = 0;
  if (direct && directConcurrent && gate) {
    IOLockLock(gate);
    ++directFallbackQueued;
    if (write) ++directFallbackWritesQueued;
    IOLockUnlock(gate);
    fallbackFlag = write ? 3ULL : 1ULL;
  }
  const IOReturn r = io.submit(this, buffer, block, count, *completion, fallbackFlag);
  if (r != kIOReturnSuccess && fallbackFlag) {
    IOLockLock(gate);
    if ((fallbackFlag & 1ULL) && directFallbackQueued) --directFallbackQueued;
    if ((fallbackFlag & 2ULL) && directFallbackWritesQueued) --directFallbackWritesQueued;
    IOLockUnlock(gate);
  }
  return r;
}

BlockIOResult NativeRamBlock::transfer(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, UInt64 fallbackFlag)
{
  const uint64_t bytes = count * 512;
  const bool write = buffer->getDirection() == kIODirectionOut;
  IOLockLock(gate);
  auto dropFallback = [&]() {
    if (fallbackFlag) {
      if ((fallbackFlag & 1ULL) && directFallbackQueued) --directFallbackQueued;
      if ((fallbackFlag & 2ULL) && directFallbackWritesQueued) --directFallbackWritesQueued;
      fallbackFlag = 0;
    }
  };
  // UniXNU-piano: a system sleep holds new requests from the store's sync until the UFS link is back (PowerHold.h).
  while (power.held) { ++powerWaits; IOLockSleep(gate, &power, THREAD_UNINT); }
  if (!online) { dropFallback(); IOLockUnlock(gate); return {kIOReturnNotReady, 0}; }
  if (direct && directConcurrent) {
    const uint64_t offset = block * 512;
    const uint64_t firstPage = offset / 4096;
    const uint64_t lastPage = (offset + bytes - 1) / 4096;
    const uint64_t allRangesMask = (1ULL << kMaxActiveRanges) - 1ULL;
    while (power.held || (write && directWriteBarrier) || !directStageFree ||
           (activeRangeMask & allRangesMask) == allRangesMask ||
           hasRangeConflictLocked(write, firstPage, lastPage)) {
      if (power.held) { ++powerWaits; IOLockSleep(gate, &power, THREAD_UNINT); }
      else IOLockSleep(gate, &activeRanges, THREAD_UNINT);
      if (!online) { dropFallback(); IOLockUnlock(gate); return {kIOReturnNotReady, 0}; }
    }
    const uint64_t freeMask = allRangesMask & ~activeRangeMask;
    const unsigned rangeIdx = static_cast<unsigned>(__builtin_ctzll(freeMask));
    const unsigned stageIdx = static_cast<unsigned>(__builtin_ctz(directStageFree));
    directStageFree &= ~(1U << stageIdx);
    activeRangeMask |= 1ULL << rangeIdx;
    activeRanges[rangeIdx] = { true, write, firstPage, lastPage };
    if (write) ++directActiveWrites;
    dropFallback();
    IOLockUnlock(gate);

    bool storeError = false;
    uint64_t actual = 0;
    if (!(write && __atomic_load_n(&directFailed, __ATOMIC_ACQUIRE))) {
      actual = isBig ? directIOConcurrent(big, buffer, write, offset, bytes, stageIdx, &storeError)
                     : directIOConcurrent(sparse, buffer, write, offset, bytes, stageIdx, &storeError);
    }
    if (storeError) {
      if (write) __atomic_store_n(&directFailed, true, __ATOMIC_RELEASE);
      native_data_persist_state = 5;
      __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
    }
    if (write && actual) {
      if (!storeError) syncCoalescer.onWriteFinished();
      __atomic_fetch_add(&native_data_persist_writes, (actual + 4095) / 4096, __ATOMIC_RELAXED);
      native_data_persist_present = __atomic_load_n(&overlay.present, __ATOMIC_RELAXED);
    }
    if (write) __atomic_fetch_add(&native_ram_block_writes, 1, __ATOMIC_RELAXED);
    else __atomic_fetch_add(&native_ram_block_reads, 1, __ATOMIC_RELAXED);
    const IOReturn status = actual == bytes ? kIOReturnSuccess : kIOReturnIOError;
    if (status) __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);

    IOLockLock(gate);
    activeRangeMask &= ~(1ULL << rangeIdx);
    activeRanges[rangeIdx].used = false;
    if (write && directActiveWrites) --directActiveWrites;
    directStageFree |= 1U << stageIdx;
    IOLockWakeup(gate, &activeRanges, false);
    IOLockUnlock(gate);
    return {status, actual};
  }
  dropFallback();
  uint64_t actual;bool noMemory=false;IOReturn refused=kIOReturnSuccess;
  if(isBig && !direct && !vol.dir) {
    // Before the store is attached (APFS probes the disk for its volume UUID long before the kernel asks for the Data volume, which is what
    // attaches the store) a disk this size is read from its seed alone, and writes wait. (UniXNU-piano publishes the disk only after
    // attachStore, which sets up the volatile disk whenever the store is not open read-write; this stays for a failed allocation.)
    if(buffer->getDirection()==kIODirectionIn) {
      struct SeedReadOps {
        IOMemoryDescriptor *buffer;
        uint64_t copy(uint64_t at,const void *p,uint64_t n){return buffer->writeBytes(at,p,n);}
      } rops={buffer};
      static const uint8_t zero[4096]={};
      uint64_t done=0,offset=block*512;
      while(done<bytes) {
        uint64_t at=offset+done,index=at/4096,skip=at&4095,n=4096-skip;
        if(n>bytes-done)n=bytes-done;
        const uint8_t *page=big.find(index);
        uint64_t got=rops.copy(done,(page?page:zero)+skip,n);
        done+=got;if(got!=n)break;
      }
      __atomic_fetch_add(&native_ram_block_reads,1,__ATOMIC_RELAXED);
      IOReturn early=done==bytes?kIOReturnSuccess:kIOReturnIOError;
      if(early)__atomic_fetch_add(&native_ram_block_failures,1,__ATOMIC_RELAXED);
      IOLockUnlock(gate);
      return {early, done};
    }
    IOLockUnlock(gate);return {kIOReturnNotReady, 0};
  }
  if(isBig && !direct){
    // Volatile large disk (VolatileDisk.h): the pages written this boot in RAM, every other page from the seed; the store is not used.
    // A write first admits the pages it may take from the pool (VolatilePool.h): refused past the budget, or after kAdmitMs of waiting
    // for the refill thread (the gate released while it sleeps). volatileDiskIO then only takes pages that are there. A refused or
    // short write completes with kIOReturnIOError (EIO), what a disk that could not store the data says, never as written; the reason
    // is in the pool's counts (the status line). 2026-11-12: after kIOReturnNoMemory (ENOMEM) refusals APFS read those blocks back
    // as zeros (container corruption). Under the boot reservation a write never waits; past it the pool's fallbacks (other ranges,
    // smaller chunks) and the 10 s deadline keep a refusal to real exhaustion of memory, or the budget.
    struct VolatileOps {
      IOMemoryDescriptor *buffer;VolatilePool *pool;
      uint8_t *allocate(){return pool->take();}
      uint64_t read(uint64_t at,void *p,uint64_t n){return buffer->readBytes(at,p,n);}
      uint64_t copy(uint64_t at,const void *p,uint64_t n){return buffer->writeBytes(at,p,n);}
    } vops={buffer,&pool};
    bool write=buffer->getDirection()==kIODirectionOut;
    if(write){
      struct AdmitEnv {
        NativeRamBlock *self;uint64_t deadline,spaceDeadline,offset,length;bool spaceArmed;
        uint64_t need(){return self->online?volatileNeed(self->vol,offset,length):0;}
        void wakeRefill(){IOLockWakeup(self->gate,&self->pool,false);}
        bool sleep(){return self->online && IOLockSleepDeadline(self->gate,&self->spareEvent,deadline,THREAD_UNINT)!=THREAD_TIMED_OUT;}
        bool sleepForSpace(){
          if(!self->online || !self->unmapOn)return false;
          if(!spaceArmed){
            clock_interval_to_deadline(kSpaceWaitMs,kMillisecondScale,&spaceDeadline);
            if(spaceDeadline>deadline)spaceDeadline=deadline;
            spaceArmed=true;
          }
          if(mach_absolute_time()>=spaceDeadline)return false;
          return IOLockSleepDeadline(self->gate,&self->spareEvent,spaceDeadline,THREAD_UNINT)!=THREAD_TIMED_OUT && self->online;
        }
      } env={this,0,0,block*512,bytes,false};
      clock_interval_to_deadline(kAdmitMs,kMillisecondScale,&env.deadline);
      VolatileAdmit admit=volatileAdmit(pool,env);
      if(admit!=VolatileAdmit::Ok)refused=kIOReturnIOError;
      if(!online){IOLockUnlock(gate);return {kIOReturnNotReady, 0};}   // it may have slept
    }
    actual=refused?0:volatileDiskIO(big,vol,write,block*512,bytes,vops,vops,noMemory);
    if(noMemory){refused=kIOReturnIOError;++pool.refusedNoMemory;}   // a page missing after the admit (a bug): an I/O error as well
    if(refused)IOLockWakeup(gate,&pool,false);   // the status line says it within a second
    if(write)__atomic_fetch_add(&native_ram_block_writes,1,__ATOMIC_RELAXED);
    else __atomic_fetch_add(&native_ram_block_reads,1,__ATOMIC_RELAXED);
    native_ram_block_volatile_bytes=vol.resident;
    native_ram_block_resident_bytes=big.resident+pool.heldBytes();
  }else if(sparse.pages||isBig){
    struct Operations {
      IOMemoryDescriptor *buffer;
      uint8_t *allocate(){return static_cast<uint8_t *>(IOMallocZeroData(4096));}
      uint64_t read(uint64_t at,void *p,uint64_t n){return buffer->readBytes(at,p,n);}
      uint64_t copy(uint64_t at,const void *p,uint64_t n){return buffer->writeBytes(at,p,n);}
    } ops={buffer};
    bool write=buffer->getDirection()==kIODirectionOut;
    if(direct){
      struct BufferOps {
        IOMemoryDescriptor *buffer;
        uint64_t read(uint64_t at,void *p,uint64_t n){return buffer->readBytes(at,p,n);}
        uint64_t copy(uint64_t at,const void *p,uint64_t n){return buffer->writeBytes(at,p,n);}
      } bops={buffer};
      StoreOps store;bool storeError=false;
      if(write && directFailed)actual=0;
      else actual=isBig?directDiskIO(big,overlay,store,stage,kStagePages,write,block*512,bytes,bops,&storeError)
                       :directDiskIO(sparse,overlay,store,stage,kStagePages,write,block*512,bytes,bops,&storeError);
      if(storeError){
        if(write)directFailed=true;
        native_data_persist_state=5;__atomic_fetch_add(&native_data_persist_errors,1,__ATOMIC_RELAXED);
      }
      if(write && actual){if(!storeError)syncCoalescer.onWriteFinished();__atomic_fetch_add(&native_data_persist_writes,(actual+4095)/4096,__ATOMIC_RELAXED);__atomic_fetch_add(&native_data_persist_syncs,1,__ATOMIC_RELAXED);native_data_persist_present=overlay.present;}
    } else {
    actual=ramSparseIO(sparse,write,block*512,bytes,ops,noMemory);
    }
    if(!direct && write && actual==bytes && overlay.active && !overlay.readOnly){
      StoreOps store;
      uint64_t firstPage=block*512/4096,lastPage=(block*512+bytes-1)/4096;
      for(uint64_t i=firstPage;i<=lastPage && overlay.active;){
        uint32_t n=0;
        while(n<kStagePages && i+n<=lastPage && sparse.pages[i+n]){memcpy(stage+(uint64_t)n*persist::kBlock,sparse.pages[i+n],persist::kBlock);++n;}
        if(!n || !overlay.writeRun(store,i,n,stage)){persistFailed();break;}
        __atomic_fetch_add(&native_data_persist_writes,n,__ATOMIC_RELAXED);
        __atomic_fetch_add(&native_data_persist_syncs,1,__ATOMIC_RELAXED);   // one run = one durable commit
        native_data_persist_present=overlay.present;
        i+=n;
      }
    }
    if(write)__atomic_fetch_add(&native_ram_block_writes,1,__ATOMIC_RELAXED);
    else __atomic_fetch_add(&native_ram_block_reads,1,__ATOMIC_RELAXED);
    native_ram_block_resident_bytes=isBig?big.resident:sparse.resident;
  }else if (buffer->getDirection() == kIODirectionIn) {
    actual = buffer->writeBytes(0, memory + block * 512, bytes);
    __atomic_fetch_add(&native_ram_block_reads, 1, __ATOMIC_RELAXED);
  } else {
    actual = buffer->readBytes(0, memory + block * 512, bytes);
    __atomic_fetch_add(&native_ram_block_writes, 1, __ATOMIC_RELAXED);
  }
  IOReturn status = refused ? refused : actual == bytes ? kIOReturnSuccess : noMemory ? kIOReturnNoMemory : kIOReturnIOError;
  if (status) __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);
  IOLockUnlock(gate);
  return {status, actual};
}

void NativeRamBlock::stop(IOService *provider)
{
  if (pmInitialized) { PMstop(); pmInitialized = false; powerJoined = false; }
  if (gate) {
    IOLockLock(gate);
    online = false;
    ++directBarrier;
    if (power.on()) IOLockWakeup(gate, &power, false);   // held requests see !online and fail
    IOLockWakeup(gate, &activeRanges, false);
    refillStop = true;                                   // the refill thread ends (and releases its reference)
    IOLockWakeup(gate, &pool, false);
    IOLockWakeup(gate, &refillStop, false);              // its backoff
    IOLockWakeup(gate, &spareEvent, false);              // waiting writers see !online and fail
    IOLockUnlock(gate);
  }
  io.stop();
  IOBlockStorageDevice::stop(provider);
}

// UniXNU-piano: the volatile disk's refill thread (VolatilePool.h volatileRefill): first the boot reservation, then chunks as the
// pool wants them (its reserve, a waiting write's need) up to the budget, all with no lock held: 2 MiB, smaller when those fail, over
// kChunkKinds allocators. The status line at most every 10 s when it changed (also while it backs off), the reservation's once.
void NativeRamBlock::volatileRefillThread(void *argument, wait_result_t)
{
  NativeRamBlock *self = static_cast<NativeRamBlock *>(argument);
  struct Env {
    NativeRamBlock *self;
    bool stopping() { return self->refillStop; }
    void idle() {
      self->volatileReserveShown();
      AbsoluteTime deadline;
      clock_interval_to_deadline(10, kSecondScale, &deadline);
      IOLockSleepDeadline(self->gate, &self->pool, deadline, THREAD_UNINT);
      self->volatileStatus(false);
    }
    void unlock() { IOLockUnlock(self->gate); }
    void lock() { IOLockLock(self->gate); }
    uint32_t kinds() { return kChunkKinds; }
    uint8_t *allocChunk(uint32_t pages, uint32_t kind) { return volatileAllocChunk(pages, kind); }
    void freeChunk(uint8_t *chunk, uint32_t pages, uint32_t kind) { volatileFreeChunk(chunk, pages, kind); }
    VolatileChunk *allocRecords(uint64_t n) { return static_cast<VolatileChunk *>(IOMallocZero(n * sizeof(VolatileChunk))); }
    void freeRecords(VolatileChunk *records, uint64_t n) { IOFree(records, n * sizeof(VolatileChunk)); }
    void wakeWriters() { IOLockWakeup(self->gate, &self->spareEvent, false); }
    void backoff(uint32_t ms) {   // on an event the writers do not signal: a waiting write cannot turn this into a busy loop
      AbsoluteTime deadline;
      clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
      IOLockSleepDeadline(self->gate, &self->refillStop, deadline, THREAD_UNINT);
      self->volatileStatus(false);
    }
  } env = { self };
  IOLockLock(self->gate);
  volatileRefill(self->pool, env);
  IOLockUnlock(self->gate);
  self->release();
}

// "NativeRamBlock: volatile: N pages, M MiB resident ..." (called with the gate held, from the refill thread only: never from I/O).
// At most every 10 s, and only when the numbers moved; a refusal shows at once.
void NativeRamBlock::volatileStatus(bool always)
{
  const uint64_t refusals = pool.refusedNoSpace + pool.refusedNoMemory;
  const uint64_t pages = vol.resident / 4096;
  const uint32_t hwBit = (pool.budgetPages && pool.inUse * 100 >= pool.budgetPages * 95) ? 2u
                       : (pool.budgetPages && pool.inUse * 100 >= pool.budgetPages * 85) ? 1u : 0u;
  const bool newHighWater = (hwBit != 0u) && ((highWaterShown & hwBit) == 0u);
  uint64_t now = mach_absolute_time(), since = 0;
  absolutetime_to_nanoseconds(now - statusAt, &since);
  const bool due = statusAt == 0 || since >= 10000000000ULL;                       // 10 s
  const bool refusedNow = refusals != refusalsShown && (statusAt == 0 || since >= 1000000000ULL);   // new refusals: 1 s
  if (!always && !refusedNow && !newHighWater && !(due && pages != statusShown)) return;
  if (newHighWater) highWaterShown |= hwBit;
  statusAt = now;
  statusShown = pages;
  refusalsShown = refusals;
  const uint64_t held = pool.heldBytes() >> 20, budget = pool.budgetPages / 256, peak = pool.peak / 256;
  const uint64_t noSpace = pool.refusedNoSpace, noMemory = pool.refusedNoMemory, waits = pool.waits, failures = pool.chunkFailures;
  const uint64_t spaceWaits = pool.spaceWaits, metaRefused = pool.refusedMetaReserve;
  const uint64_t unmapped = pool.unmapped, fallbacks = pool.fallbackChunks, exhausted = pool.exhaustedRounds;
  const uint64_t ready = pool.available() / 256, reserve = pool.reservePages / 256;
  IOLockUnlock(gate);   // IOLog without the disk's lock
  erhai_log::logf("NativeRamBlock: ",
                  "volatile: %llu pages, %llu MiB resident (%llu MiB held in chunks, peak %llu MiB, budget %llu MiB); "
                  "%llu pages unmapped; writes refused: %llu no space (%llu meta-guard), %llu no memory; %llu waits (%llu space), %llu chunk failures; %llu MiB ready "
                  "(reserve %llu MiB), %llu fallback chunks, %llu rounds with nothing to be had",
                  pages, pages / 256, held, peak, budget, unmapped, noSpace, metaRefused, noMemory, waits, spaceWaits, failures, ready, reserve, fallbacks, exhausted);
  IOLockLock(gate);
}

// "NativeRamBlock: volatile: N MiB reserved at start in T ms ..." once, when the boot reservation is complete (called with the gate
// held, from the refill thread).
void NativeRamBlock::volatileReserveShown()
{
  if (reserveShown || !pool.prefilled()) return;
  reserveShown = true;
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time() - refillStartedAt, &ns);
  const uint64_t held = pool.heldBytes() >> 20, chunks = pool.chunkCount, fallbacks = pool.fallbackChunks, failures = pool.chunkFailures;
  IOLockUnlock(gate);
  IOLog("NativeRamBlock: volatile: %llu MiB reserved at start in %llu ms (%llu chunks, %llu of them fallbacks, %llu failed "
        "allocations): writes under it never wait for memory\n", held, ns / 1000000, chunks, fallbacks, failures);
  IOLockLock(gate);
}

// Direct mode (attachStore, the store open read-write): ask NativeUfs whether LUN 0 takes UNMAP for the store's page area, and
// advertise unmap to APFS only if it does. Called with the gate held, before the disk is registered.
//   data-store-unmap=0   never unmap the store's pages (the feature is not advertised, as before)
void NativeRamBlock::storeUnmapOpen()
{
  uint32_t wanted = 1;
  PE_parse_boot_argn("data-store-unmap", &wanted, sizeof wanted);
  if (!wanted) {
    IOLog("NativeRamBlock: Data unmap off (data-store-unmap=0): freed pages stay on the medium\n");
    return;
  }
  uint32_t perCommand = 0;
  const char *why = "missing UFS unmap provider";
  const uint64_t floor = persist::pageBlock(overlay.pages, 0);
  if (!native_ufs_store_unmap || !native_ufs_store_unmap_open || !native_ufs_store_unmap_open(floor, &perCommand, &why)) {
    IOLog("NativeRamBlock: Data unmap off: %s; the disk does not advertise unmap\n", why);
    return;
  }
  if (OSDictionary *features = OSDictionary::withCapacity(1)) {
    features->setObject(kIOStorageFeatureUnmap, kOSBooleanTrue);
    setProperty(kIOStorageFeaturesKey, features);
    features->release();
  }
  storeUnmap = true;
  IOLog("NativeRamBlock: Data unmap on: a freed page's block (window block %llu and up, %u blocks per UFS command) is unmapped on "
        "the medium; the header, the bitmap and the bits are never touched\n", floor, perCommand);
}

// "NativeRamBlock: Data unmap: ..." after the first unmap, then at most once a minute while unmaps come. Without any lock (after
// doUnmap's ordered section): a line never holds up I/O.
void NativeRamBlock::storeUnmapStatus()
{
  const uint64_t now = mach_absolute_time();
  uint64_t shown = __atomic_load_n(&unmapShownAt, __ATOMIC_RELAXED), interval = 0;
  nanoseconds_to_absolutetime(60ULL * NSEC_PER_SEC, &interval);
  if (shown && now - shown < interval) return;
  if (!__atomic_compare_exchange_n(&unmapShownAt, &shown, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
  uint64_t ms = 0;
  absolutetime_to_nanoseconds(__atomic_load_n(&unmapTicks, __ATOMIC_RELAXED), &ms);
  const uint64_t pages = native_data_persist_unmap_pages;
  uint64_t ufsNow[6] = {};
  if (native_ufs_perf_snapshot) native_ufs_perf_snapshot(ufsNow);
  const uint64_t fastNow = __atomic_load_n(&perfFastCount, __ATOMIC_RELAXED);
  const uint64_t fbNow = __atomic_load_n(&perfFbCount, __ATOMIC_RELAXED);
  const uint64_t subNow = __atomic_load_n(&perfSubTicks, __ATOMIC_RELAXED);
  const uint64_t cbCntNow = __atomic_load_n(&perfCbCount, __ATOMIC_RELAXED);
  const uint64_t cbTicksNow = __atomic_load_n(&perfCbTicks, __ATOMIC_RELAXED);
  uint64_t szD[4];
  for (unsigned i = 0; i < 4; ++i) {
    const uint64_t v = __atomic_load_n(&perfSz[i], __ATOMIC_RELAXED);
    szD[i] = v - lastPerfSz[i];
    lastPerfSz[i] = v;
  }
  const uint64_t fastD = fastNow - lastPerfFast; lastPerfFast = fastNow;
  const uint64_t fbD = fbNow - lastPerfFb; lastPerfFb = fbNow;
  const uint64_t subD = subNow - lastPerfSubTicks; lastPerfSubTicks = subNow;
  const uint64_t cbCntD = cbCntNow - lastPerfCbCount; lastPerfCbCount = cbCntNow;
  const uint64_t cbTicksD = cbTicksNow - lastPerfCbTicks; lastPerfCbTicks = cbTicksNow;
  uint64_t ufsD[6];
  for (unsigned i = 0; i < 6; ++i) {
    ufsD[i] = ufsNow[i] >= lastUfsPerf[i] ? (ufsNow[i] - lastUfsPerf[i]) : 0;
    lastUfsPerf[i] = ufsNow[i];
  }
  auto ticksToUs = [](uint64_t t) -> uint64_t {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(t, &ns);
    return ns / 1000;
  };
  const uint64_t subUs = fastD ? ticksToUs(subD) / fastD : 0;
  const uint64_t devUs = ufsD[0] ? ticksToUs(ufsD[1]) / ufsD[0] : 0;
  const uint64_t irq2cbUs = ufsD[2] ? ticksToUs(ufsD[3]) / ufsD[2] : 0;
  const uint64_t cbUs = cbCntD ? ticksToUs(cbTicksD) / cbCntD : 0;
  const uint64_t qosMs = ticksToUs(ufsD[5]) / 1000;
  erhai_log::logf("NativeRamBlock: ",
                  "Data unmap: %llu calls, %llu pages (%llu MiB) unmapped on UFS in %llu ms, %llu extents with no whole page "
                  "(or skipped), %llu failed; io fast %llu fb %llu sz %llu/%llu/%llu/%llu sub %llu dev %llu irq2cb %llu cb %llu us qos %llu/%llums sync %llu/%llu",
                  native_data_persist_unmap_calls, pages, pages / 256, ms / 1000000,
                  native_data_persist_unmap_skipped, native_data_persist_unmap_failures,
                  fastD, fbD, szD[0], szD[1], szD[2], szD[3], subUs, devUs, irq2cbUs, cbUs, ufsD[4], qosMs,
                  native_data_persist_syncs, native_data_persist_syncs_coalesced);
}

// UniXNU-piano: unmap (TRIM) of the volatile disk: the pages APFS freed go back to the pool. Never allocates.
// Direct mode, when storeUnmap (storeUnmapOpen): the whole pages of each extent are unmapped on the medium (DirectUnmap.h). A
// failure is not the disk's error: those pages hold what they held, or zeros, and APFS reads none of them; doUnmap succeeds.
// Non-blocking concurrent multi-descriptor UNMAP for direct mode: reserves fine-grained
// activeRanges (write=true) for each non-conflicting extent chunk, drops `gate` across UFS
// UNMAP I/O so non-overlapping APFS reads/writes run at full speed, and cooperates with
// directBarrier/power.held so suspend and cache sync always wait for in-flight UNMAPs.
IOReturn NativeRamBlock::unmapDirectConcurrent(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount)
{
  static constexpr unsigned kMaxUnmapChunk = 16;
  const uint64_t pageFloor = persist::pageBlock(overlay.pages, 0);
  const uint64_t t0 = mach_absolute_time();
  UInt32 idx = 0;
  uint64_t skipped = 0;
  while (idx < extentsCount) {
    unsigned rangeIdx[kMaxUnmapChunk];
    uint64_t rels[kMaxUnmapChunk];
    uint64_t counts[kMaxUnmapChunk];
    unsigned batch = 0;

    IOLockLock(gate);
    for (;;) {
      while (power.held || directBarrier || directWriteBarrier) {
        if (power.held) { ++powerWaits; IOLockSleep(gate, &power, THREAD_UNINT); }
        else IOLockSleep(gate, &activeRanges, THREAD_UNINT);
        if (!online) { IOLockUnlock(gate); return kIOReturnNotReady; }
      }
      if (!online) { IOLockUnlock(gate); return kIOReturnNotReady; }
      const bool usable = !directFailed && overlay.active && !overlay.readOnly;
      while (idx < extentsCount && batch < kMaxUnmapChunk) {
        DirectRun run;
        if (!usable || !directUnmapRun(capacity, overlay.pages, extents[idx].blockStart, extents[idx].blockCount, &run)) {
          ++skipped;
          ++idx;
          continue;
        }
        const uint64_t firstPage = run.block - pageFloor;
        const uint64_t lastPage = firstPage + run.count - 1;
        const uint64_t freeMask = ((1ULL << kMaxActiveRanges) - 1ULL) & ~activeRangeMask;
        if (!freeMask || hasRangeConflictLocked(true, firstPage, lastPage)) {
          break;
        }
        const unsigned r = static_cast<unsigned>(__builtin_ctzll(freeMask));
        activeRangeMask |= 1ULL << r;
        activeRanges[r] = { true, true, firstPage, lastPage };
        ++directActive;
        ++directActiveWrites;
        rangeIdx[batch] = r;
        rels[batch] = run.block;
        counts[batch] = run.count;
        ++batch;
        ++idx;
      }
      if (batch > 0 || idx >= extentsCount) break;
      // Next valid extent conflicts with an active I/O (or range table full): wait until released.
      IOLockSleep(gate, &activeRanges, THREAD_UNINT);
    }
    IOLockUnlock(gate);

    if (!batch) continue;

    // Issue UNMAP completely unlocked so non-overlapping concurrent APFS reads & writes proceed.
    if (native_ufs_store_unmap_multi) {
      uint64_t unmapped = 0;
      uint32_t failed = 0;
      native_ufs_store_unmap_multi(rels, counts, batch, &unmapped, &failed);
      if (unmapped) __atomic_fetch_add(&native_data_persist_unmap_pages, unmapped, __ATOMIC_RELAXED);
      if (failed) __atomic_fetch_add(&native_data_persist_unmap_failures, failed, __ATOMIC_RELAXED);
    } else if (native_ufs_store_unmap) {
      for (unsigned k = 0; k < batch; ++k) {
        if (native_ufs_store_unmap(rels[k], counts[k]))
          __atomic_fetch_add(&native_data_persist_unmap_pages, counts[k], __ATOMIC_RELAXED);
        else __atomic_fetch_add(&native_data_persist_unmap_failures, 1, __ATOMIC_RELAXED);
      }
    } else {
      __atomic_fetch_add(&native_data_persist_unmap_failures, batch, __ATOMIC_RELAXED);
    }

    IOLockLock(gate);
    for (unsigned k = 0; k < batch; ++k) {
      activeRangeMask &= ~(1ULL << rangeIdx[k]);
      activeRanges[rangeIdx[k]].used = false;
      if (directActive) --directActive;
      if (directActiveWrites) --directActiveWrites;
    }
    IOLockWakeup(gate, &activeRanges, false);
    IOLockUnlock(gate);
  }
  if (skipped) __atomic_fetch_add(&native_data_persist_unmap_skipped, skipped, __ATOMIC_RELAXED);
  __atomic_fetch_add(&unmapTicks, mach_absolute_time() - t0, __ATOMIC_RELAXED);
  __atomic_fetch_add(&native_data_persist_unmap_calls, 1, __ATOMIC_RELAXED);
  return kIOReturnSuccess;
}

IOReturn NativeRamBlock::doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount, IOStorageUnmapOptions)
{
  if (!extents && extentsCount) return kIOReturnBadArgument;
  if (!extentsCount) return kIOReturnSuccess;
  if (storeUnmap && direct && directConcurrent) {
    const IOReturn result = unmapDirectConcurrent(extents, extentsCount);
    if (result == kIOReturnSuccess) storeUnmapStatus();
    return result;
  }
  if (!beginAllBarriers()) return kIOReturnNotReady;
  IOReturn result = unmap(extents, extentsCount);
  endAllBarriers();
  if (storeUnmap && result == kIOReturnSuccess) storeUnmapStatus();
  return result;
}

IOReturn NativeRamBlock::unmap(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount)
{
  if (!extents && extentsCount) return kIOReturnBadArgument;
  IOLockLock(gate);
  if (storeUnmap) {
    // As transfer(): a system sleep holds the request until the UFS link is back (PowerHold.h).
    while (power.held) { ++powerWaits; IOLockSleep(gate, &power, THREAD_UNINT); }
    if (!online) { IOLockUnlock(gate); return kIOReturnNotReady; }
    const bool usable = !directFailed && overlay.active && !overlay.readOnly;
    const uint64_t t0 = mach_absolute_time();
    for (UInt32 k = 0; k < extentsCount; ++k) {
      DirectRun run;
      if (!usable || !directUnmapRun(capacity, overlay.pages, extents[k].blockStart, extents[k].blockCount, &run)) {
        __atomic_fetch_add(&native_data_persist_unmap_skipped, 1, __ATOMIC_RELAXED);
        continue;
      }
      if (native_ufs_store_unmap && native_ufs_store_unmap(run.block, run.count))
        __atomic_fetch_add(&native_data_persist_unmap_pages, run.count, __ATOMIC_RELAXED);
      else __atomic_fetch_add(&native_data_persist_unmap_failures, 1, __ATOMIC_RELAXED);
    }
    __atomic_fetch_add(&unmapTicks, mach_absolute_time() - t0, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_data_persist_unmap_calls, 1, __ATOMIC_RELAXED);
    IOLockUnlock(gate);
    return kIOReturnSuccess;
  }
  if (!online || !isBig || direct || !vol.dir || !unmapOn) { IOLockUnlock(gate); return kIOReturnUnsupported; }
  struct Give { VolatilePool *pool; void operator()(uint8_t *page) { pool->give(page); } } give = { &pool };
  uint64_t freedTotal = 0;
  for (UInt32 k = 0; k < extentsCount; ++k) {
    const uint64_t first = extents[k].blockStart, count = extents[k].blockCount;
    if (first >= capacity || count > capacity - first) continue;   // outside the disk: nothing to give back
    freedTotal += volatileUnmap(vol, first * 512, count * 512, give);
  }
  pool.unmapped += freedTotal;
  native_ram_block_volatile_bytes = vol.resident;
  if (freedTotal) IOLockWakeup(gate, &spareEvent, false);
  IOLockUnlock(gate);
  return kIOReturnSuccess;
}

// UniXNU-piano: native-ufs-suspend=1. With the store open read-write the disk joins the power tree below NativeUfs (its power parent),
// so a system sleep takes it to off before the UFS link goes into Hibern8 and back on after the link is up. Without the argument, or
// with Data volatile or read only (nothing of the disk is written to UFS), it takes no part, as before.
void NativeRamBlock::joinPower()
{
  if (!gate || pmInitialized || !overlay.active || overlay.readOnly) return;
  IOService *parent = native_ufs_power_parent ? native_ufs_power_parent() : nullptr;
  PMinit();
  pmInitialized = true;
  if (!parent) {
    // Join the power plane even when native-ufs-suspend=0 so IOPMrootDomain delivers
    // systemWillShutdown() to flush write-back data and dirty bitmap blocks before halt/reboot.
    if (IOPlatformExpert *platform = IOService::getPlatform()) {
      platform->PMRegisterDevice(getProvider(), this);
    }
    return;
  }
  parent->addPowerChild(this);
  const IOReturn r = registerPowerDriver(this, sm8750power::powerStates(), sm8750power::kStateCount);
  if (r != kIOReturnSuccess) {
    IOLog("NativeRamBlock: power: registerPowerDriver failed (%#x): the Data disk takes no part in a system sleep\n", r);
    PMstop();
    pmInitialized = false;
    return;
  }
  changePowerStateTo(sm8750power::kOn);
  powerJoined = true;
  IOLog("NativeRamBlock: power: native-ufs-suspend=1: the Data disk is NativeUfs's power child (a sleep syncs its store and holds "
        "its requests before the link goes down, and releases them once the link is back)\n");
}

void NativeRamBlock::systemWillShutdown(IOOptionBits specifier)
{
  bool needSync = false;
  if (gate) {
    IOLockLock(gate);
    needSync = online && direct && overlay.active && !overlay.readOnly && !power.held;
    IOLockUnlock(gate);
  }
  if (needSync) syncDirectStore(true);
  IOBlockStorageDevice::systemWillShutdown(specifier);
}

IOReturn NativeRamBlock::setPowerState(unsigned long state, IOService *)
{
  if (!powerJoined || !gate) return kIOPMAckImplied;
  struct Store {
    NativeRamBlock *self;
    bool sync() { return self->flushDirectStore(); }
    void veto(const char *who) { if (native_ufs_power_veto) native_ufs_power_veto(who); }
  } store = { this };
  IOLockLock(gate);
  // IOPM serializes transitions on this device. Order the first real suspend
  // with accepted writes. A repeated off, or the on that releases held I/O,
  // must not wait behind requests already sleeping for that on.
  const bool fence = state == sm8750power::kOff && powerSeenOn && !power.held;
  if (fence) {
    IOLockUnlock(gate);
    if (!beginAllBarriers()) return kIOPMAckImplied;
    IOLockLock(gate);
  }
  if (state != sm8750power::kOff) powerSeenOn = true;
  if (state == sm8750power::kOff && !powerSeenOn) {
    IOLog("NativeRamBlock: power: an off before the first on (not a system sleep): ignored\n");
  } else if (state == sm8750power::kOff) {
    const bool wasHeld = power.held;
    const uint64_t t0 = mach_absolute_time();
    const bool held = power.off(store, overlay.active && !overlay.readOnly);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    if (!wasHeld && held)
      IOLog("NativeRamBlock: suspend %u: store synced in %llu us (state %u, generation %llu, %llu pages present); new requests held\n",
            power.holds, ns / 1000, native_data_persist_state, overlay.generation, overlay.present);
    else if (!held)
      IOLog("NativeRamBlock: suspend: the store's cache sync FAILED (%llu us): the Data disk keeps running and NativeUfs leaves the "
            "link up for this sleep\n", ns / 1000);
  } else if (power.on()) {
    IOLockWakeup(gate, &power, false);
    IOLog("NativeRamBlock: resume %u: requests released (%llu waits across the sleep)\n", power.holds, powerWaits);
  }
  IOLockUnlock(gate);
  if (fence) endAllBarriers();
  return kIOPMAckImplied;
}

void NativeRamBlock::free()
{
  io.destroy();
  if (directFinishCall) { thread_call_free(directFinishCall); directFinishCall = nullptr; }
  for (unsigned k = 0; k < kDirectStages; ++k) {
    if (directStages[k].md) directStages[k].md->release();
    else if (directStages[k].aligned && directStages[k].buf) IOFreeAligned(directStages[k].buf, directStages[k].pages * persist::kBlock);
    directStages[k] = {};
  }
  directStageFree = 0;
  if (bitmapLock) { IOLockFree(bitmapLock); bitmapLock = nullptr; }
  if (asyncWaitLock) { IOLockFree(asyncWaitLock); asyncWaitLock = nullptr; }
  if (syncLock) { IOLockFree(syncLock); syncLock = nullptr; }
  if (overlayDirty) { IOFree(overlayDirty, persist::dirtyBitmapBytes(sparse.bytes / 4096)); overlayDirty = nullptr; }
  if (overlayBits) { IOFree(overlayBits, persist::bitmapBlocks(sparse.bytes / 4096) * persist::kBlock); overlayBits = nullptr; }
  if (stage) { IOFree(stage, kStagePages * persist::kBlock); stage = nullptr; }
  // The volatile disk's pages and leaves all live in the pool's chunks (the refill thread, which holds a reference, is gone by now).
  if (pool.chunks) {
    struct Release { void operator()(uint8_t *chunk, uint32_t pages, uint32_t kind) { volatileFreeChunk(chunk, pages, kind); } } release;
    pool.release(release);
    IOFree(pool.chunks, pool.chunkCapacity * sizeof(VolatileChunk));
    pool.chunks = nullptr;
  }
  if (vol.dir) {
    IOFree(vol.dir, VolatileDisk::entries(vol.bytes) * sizeof(uint8_t **));
    vol = {};
  }
  if (isBig) {
    for (uint64_t k = 0; k < big.count; ++k) IOFreeData(big.page[k], 4096);
    if (big.index) IOFree(big.index, (big.capacity ? big.capacity : 1) * sizeof(uint64_t));
    if (big.page) IOFree(big.page, (big.capacity ? big.capacity : 1) * sizeof(uint8_t *));
    big = {}; isBig = false;
  }
  if (gate) { IOLockFree(gate); gate = nullptr; }
  if(sparse.pages){
    for(uint64_t i=0;i<sparse.bytes/4096;++i)if(sparse.pages[i])IOFreeData(sparse.pages[i],4096);
    IOFree(sparse.pages,(sparse.bytes/4096)*sizeof(uint8_t *));sparse={};
  }
  // Dense boot allocation and packed input remain owned until reboot.
  IOBlockStorageDevice::free();
}

static int selectVolumeSeed(const char *uuid, dev_t *device, char *path, size_t size,
    uint64_t *seedBase,uint64_t *seedBytes,uint8_t seedDigest[32])
{
  if (!uuid || strlen(uuid) != 36 || !device || !path || size < 6) return 0;
  *device = NODEV;
  path[0] = 0;
  OSDictionary *matching = IOService::serviceMatching("IOMedia");
  OSDictionary *properties = OSDictionary::withCapacity(1);
  OSString *wanted = OSString::withCString(uuid);
  if (!matching || !properties || !wanted) {
    OSSafeReleaseNULL(wanted); OSSafeReleaseNULL(properties); OSSafeReleaseNULL(matching);
    return 0;
  }
  bool ready = properties->setObject("UUID", wanted) && matching->setObject("IOPropertyMatch", properties);
  wanted->release(); properties->release();
  OSIterator *iterator = ready ? IOService::getMatchingServices(matching) : nullptr;
  matching->release();
  if (!iterator) return 0;
  bool selected = false;
  unsigned matches = 0;
  dev_t candidate = NODEV;
  char candidatePath[64] = {};
  uint64_t base=0,bytes=0;uint8_t hash[32]={};
  while (OSObject *object = iterator->getNextObject()) {
    IOService *media = OSDynamicCast(IOService, object);
    if (!media) continue;
    if (++matches != 1) { selected = false; break; }
    OSString *identity = OSDynamicCast(OSString, media->getProperty("UUID"));
    OSString *name = OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey));
    OSNumber *mjr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMajorKey));
    OSNumber *mnr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMinorKey));
    if (!identity || strcmp(identity->getCStringNoCopy(), uuid) || !name || !mjr || !mnr ||
        !name->getLength() || name->getLength() >= sizeof(candidatePath) - 6 || name->getLength() >= size - 6 ||
        mjr->unsigned64BitValue() > 255 || mnr->unsigned64BitValue() > 0xffffff) continue;
    unsigned depth = 0;
    for (IOService *provider = media; provider && depth++ < 64; provider = provider->getProvider()) {
      NativeRamBlock *ram = OSDynamicCast(NativeRamBlock, provider);
      if (!ram) continue;
      ram->attachStore();
      if (!ram->seedInfo(&base,&bytes,hash)) continue;
      candidate = static_cast<dev_t>(makedev(mjr->unsigned32BitValue(), mnr->unsigned32BitValue()));
      snprintf(candidatePath, sizeof(candidatePath), "/dev/%s", name->getCStringNoCopy());
      selected = true;
      break;
    }
  }
  iterator->release();
  if (!selected || matches != 1) return 0;
  *device = candidate;
  strlcpy(path, candidatePath, size);
  if(seedBase)*seedBase=base;
  if(seedBytes)*seedBytes=bytes;
  if(seedDigest)memcpy(seedDigest,hash,32);
  return 1;
}

extern "C" int native_ram_block_volume_device(const char *uuid,dev_t *device,char *path,size_t size) {
  return selectVolumeSeed(uuid,device,path,size,nullptr,nullptr,nullptr);
}
extern "C" int native_ram_block_volume_seed(const char *uuid,dev_t *device,char *path,size_t size,
    uint64_t *base,uint64_t *bytes,uint8_t digest[32]) {
  if(!base || !bytes || !digest)return 0;
  *base=0;*bytes=0;memset(digest,0,32);
  return selectVolumeSeed(uuid,device,path,size,base,bytes,digest);
}
