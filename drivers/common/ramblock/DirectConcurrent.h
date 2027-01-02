// SPDX-License-Identifier: BSD-2-Clause-Patent
// Concurrent direct-mode I/O over PersistOverlay with write-back writes, deferred in-memory
// bitmap marking, and multi-chunk async pipelining with refusal fallback to synchronous chunks.
#pragma once
#include "PersistOverlay.h"

// Async submission result codes shared by NativeUfs (native_ufs_store_{read,write}_async) and DirectConcurrent.
enum : int {
  kDirectAsyncIoError = 0,     // transport/store I/O failure (sets *storeError)
  kDirectAsyncSubmitted = 1,   // command accepted; completion callback will fire once
  kDirectAsyncRefused = -1,    // rejected before submission (e.g. non-contiguous > kDataMax or alloc); fall back to sync
};

static constexpr unsigned kDirectMaxBatchCmds = 8;
static constexpr unsigned kDirectMaxBatch = 4;

// Acquire an optional extra staging buffer for multi-chunk pipelining without starving
// queued or incoming fallback I/Os: refuses whenever another fallback I/O is queued
// or taking a stage would leave zero free stages in the pool.
static inline int directTryTakeExtraStage(uint32_t &stageFree, unsigned fallbackQueued)
{
  if (fallbackQueued > 0 || __builtin_popcount(stageFree) <= 1) return -1;
  const unsigned idx = static_cast<unsigned>(__builtin_ctz(stageFree));
  stageFree &= ~(1U << idx);
  return static_cast<int>(idx);
}

// Non-blocking multi-command async request coordinator for zero-copy physical-page I/O.
// Tracks sub-command completion with a submitter guard (+1) for multi-command batches so
// partial submissions or early sub-command completions never race or drop failure/live flags.
// Guarantees:
//   - Single-command requests (expectedCmds == 1): pending starts at 1; after submit returns 1,
//     the submitter never touches the state and the completion callback owns finish().
//   - Multi-command requests (expectedCmds > 1): pending starts at expectedCmds + 1;
//     onSubDone() returns true iff it dropped pending to 0 (completion thread finishes);
//     finishMultiSubmit() drops (1 + unsubmitted) and returns true iff it dropped pending to 0
//     (rare preemption case: caller must defer finish() to a clean thread, never caller stack).
struct DirectAsyncBatch {
  uint32_t expectedCmds = 0;
  uint32_t pending = 0;
  uint32_t failed = 0;
  uint32_t anyLive = 0;

  void init(uint32_t cmds) {
    expectedCmds = cmds;
    pending = (cmds > 1U) ? (cmds + 1U) : cmds;
    failed = 0;
    anyLive = 0;
  }

  bool onSubDone(int ok, bool live) {
    if (!ok) __atomic_store_n(&failed, 1U, __ATOMIC_RELEASE);
    if (live) __atomic_store_n(&anyLive, 1U, __ATOMIC_RELEASE);
    return __atomic_sub_fetch(&pending, 1U, __ATOMIC_ACQ_REL) == 0;
  }

  bool finishMultiSubmit(uint32_t submitted) {
    if (submitted < expectedCmds) {
      __atomic_store_n(&failed, 1U, __ATOMIC_RELEASE);
    }
    const uint32_t drop = 1U + (expectedCmds > submitted ? (expectedCmds - submitted) : 0U);
    return __atomic_sub_fetch(&pending, drop, __ATOMIC_ACQ_REL) == 0;
  }

  bool isFailed() const { return __atomic_load_n(&failed, __ATOMIC_ACQUIRE) != 0; }
  bool isLive() const { return __atomic_load_n(&anyLive, __ATOMIC_ACQUIRE) != 0; }
};

// Concurrent direct-mode I/O with write-back data writes, deferred in-memory bitmap updates,
// and multi-chunk async pipelining for transfers spanning more than one stage buffer.
// Pre-submission async refusals (kDirectAsyncRefused) fall back cleanly to the single-stage
// synchronous path without setting *storeError; only kDirectAsyncIoError or a failed completion
// sets *storeError.
template<class Seed, class Env>
static uint64_t directDiskIOConcurrent(const Seed &seed, const persist::Overlay &ov, Env &env,
                                       unsigned primaryStage, bool write, uint64_t offset,
                                       uint64_t length, bool *storeError)
{
  static const uint8_t zero[4096] = {};
  *storeError = false;
  if (!length || offset > seed.bytes || length > seed.bytes - offset) return 0;
  if (!ov.active || (write && ov.readOnly)) return 0;
  const uint64_t lastIndex = (offset + length - 1) / 4096;
  uint64_t done = 0;

  struct BatchItem {
    unsigned stageIdx;
    uint64_t doneOff;
    uint64_t pageIndex;
    uint32_t pages;
  };
  struct BatchWait {
    Env *env;
    unsigned pending;
    bool failed;
    static void onDone(void *ctx, int ok, bool) {
      auto *w = static_cast<BatchWait *>(ctx);
      w->env->lockWait();
      if (!ok) w->failed = true;
      if (w->pending) --w->pending;
      if (!w->pending) w->env->wakeWait(w);
      w->env->unlockWait();
    }
  };

  bool batchDisabled = false;
  bool skipBatchOnce = false;

  while (done < length) {
    const uint64_t at = offset + done;
    const uint64_t index = at / 4096;
    const uint64_t skip = at & 4095;

    // Multi-chunk async pipeline for aligned whole-page reads/writes spanning >1 stage (e.g. 4 MiB QD1).
    if (!batchDisabled && !skipBatchOnce && skip == 0 &&
        length - done > static_cast<uint64_t>(env.stagePages(primaryStage)) * 4096 && env.canAsyncBatch()) {
      BatchItem batch[kDirectMaxBatch];
      unsigned count = 0;
      uint64_t cursorDone = done;
      uint64_t cursorIndex = index;
      bool canBatch = true;

      while (count < kDirectMaxBatch && length - cursorDone >= 4096) {
        unsigned stIdx = count == 0 ? primaryStage : 0;
        if (count > 0) {
          int extra = env.tryTakeExtraStage();
          if (extra < 0) break;
          stIdx = static_cast<unsigned>(extra);
        }
        const uint32_t maxP = env.stagePages(stIdx);
        uint32_t n = 0;
        if (!write) {
          while (n < maxP && cursorIndex + n <= lastIndex &&
                 (cursorDone + static_cast<uint64_t>(n + 1) * 4096) <= length &&
                 ov.has(cursorIndex + n)) ++n;
          if (!n) {
            if (count > 0) env.returnExtraStage(stIdx);
            if (count == 0) canBatch = false;
            break;
          }
        } else {
          while (n < maxP && (cursorDone + static_cast<uint64_t>(n + 1) * 4096) <= length) ++n;
          if (!n) {
            if (count > 0) env.returnExtraStage(stIdx);
            break;
          }
          if (env.readBuf(cursorDone, env.stageBuf(stIdx), static_cast<uint64_t>(n) * 4096) !=
              static_cast<uint64_t>(n) * 4096) {
            if (count > 0) env.returnExtraStage(stIdx);
            canBatch = false;
            break;
          }
        }
        batch[count++] = { stIdx, cursorDone, cursorIndex, n };
        cursorDone += static_cast<uint64_t>(n) * 4096;
        cursorIndex += n;
      }

      if (canBatch && count > 1) {
        BatchWait wait = { &env, count, false };
        unsigned submitted = 0;
        bool refused = false;
        for (unsigned i = 0; i < count; ++i) {
          const uint64_t blk = persist::pageBlock(ov.pages, batch[i].pageIndex);
          const int rc = env.submitAsync(write, blk, batch[i].pages, env.stageBuf(batch[i].stageIdx),
                                         BatchWait::onDone, &wait);
          if (rc != kDirectAsyncSubmitted) {
            env.lockWait();
            if (rc == kDirectAsyncRefused) refused = true;
            else wait.failed = true;
            wait.pending -= (count - submitted);
            env.unlockWait();
            break;
          }
          ++submitted;
        }
        env.lockWait();
        // Timed waits service expired commands and drain callbacks. Never
        // unwind the stack or recycle stages until the last DMA callback.
        while (wait.pending) env.sleepWait(&wait);
        const bool asyncFailed = wait.failed;
        env.unlockWait();

        bool batchError = asyncFailed || (!refused && submitted != count);
        bool copyError = false;
        if (!batchError) {
          for (unsigned i = 0; i < submitted; ++i) {
            const uint64_t chunkBytes = static_cast<uint64_t>(batch[i].pages) * 4096;
            if (!write) {
              env.accountLoaded(batch[i].pages);
              if (env.writeBuf(batch[i].doneOff, env.stageBuf(batch[i].stageIdx), chunkBytes) != chunkBytes) {
                copyError = true;
                break;
              }
            } else {
              if (!env.markPresent(batch[i].pageIndex, batch[i].pages)) {
                *storeError = true;
                batchError = true;
                break;
              }
            }
            done += chunkBytes;
          }
        } else {
          *storeError = true;
        }
        for (unsigned i = 1; i < count; ++i) env.returnExtraStage(batch[i].stageIdx);
        if (batchError || copyError) break;
        if (refused) {
          if (submitted == 0) {
            batchDisabled = true;
          } else {
            skipBatchOnce = true;
            continue;
          }
        } else {
          continue;
        }
      } else {
        for (unsigned i = 1; i < count; ++i) env.returnExtraStage(batch[i].stageIdx);
      }
    }
    skipBatchOnce = false;

    uint8_t *stBuf = env.stageBuf(primaryStage);
    const uint32_t stPages = env.stagePages(primaryStage);
    if (!write) {
      if (ov.has(index)) {
        uint32_t n = 1;
        while (n < stPages && index + n <= lastIndex && ov.has(index + n)) ++n;
        env.accountLoaded(n);
        if (!env.readSync(persist::pageBlock(ov.pages, index), n, stBuf)) { *storeError = true; break; }
        uint64_t avail = static_cast<uint64_t>(n) * 4096 - skip;
        if (avail > length - done) avail = length - done;
        const uint64_t got = env.writeBuf(done, stBuf + skip, avail);
        done += got;
        if (got != avail) break;
        continue;
      }
      uint64_t n = 4096 - skip;
      if (n > length - done) n = length - done;
      const uint8_t *page = ov.selfContained ? nullptr : seed.find(index);
      const uint64_t got = env.writeBuf(done, (page ? page : zero) + skip, n);
      done += got;
      if (got != n) break;
      continue;
    }

    if (skip == 0 && length - done >= 4096) {
      uint32_t n = 0;
      while (n < stPages && static_cast<uint64_t>(n + 1) * 4096 <= length - done) ++n;
      const uint64_t chunkBytes = static_cast<uint64_t>(n) * 4096;
      if (env.readBuf(done, stBuf, chunkBytes) != chunkBytes) break;
      if (!env.writeSync(persist::pageBlock(ov.pages, index), n, stBuf)) { *storeError = true; break; }
      if (!env.markPresent(index, n)) { *storeError = true; break; }
      done += chunkBytes;
      continue;
    }

    uint64_t n = 4096 - skip;
    if (n > length - done) n = length - done;
    if (ov.has(index)) {
      env.accountLoaded(1);
      if (!env.readSync(persist::pageBlock(ov.pages, index), 1, stBuf)) { *storeError = true; break; }
    } else {
      const uint8_t *page = ov.selfContained ? nullptr : seed.find(index);
      memcpy(stBuf, page ? page : zero, 4096);
    }
    if (env.readBuf(done, stBuf + skip, n) != n) break;
    if (!env.writeSync(persist::pageBlock(ov.pages, index), 1, stBuf)) { *storeError = true; break; }
    if (!env.markPresent(index, 1)) { *storeError = true; break; }
    done += n;
  }
  return done;
}
