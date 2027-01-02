// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++20 IFPC handshake, AHB fence reset, and throttled fault-IRQ latch helpers
// for SM8635 Adreno 735 (GpuPowerProbe.cpp + ASan/UBSan host unit tests).
#pragma once

#include <stdint.h>

namespace muyu_gpu_ifpc {

// GMU core register dword offsets (a6xx_gmu.xml, A6XX-A7XX).
static constexpr uint32_t kGmuRegKeepalive = 0x1f8c3u;          // GMU_GMU_PWR_COL_KEEPALIVE
static constexpr uint32_t kGmuRegAoBusyStatus = 0x23b03u;       // GMU_AO_GPU_CX_BUSY_STATUS
static constexpr uint32_t kGmuRegAoAhbFenceCtrl = 0x23b10u;     // GMU_AO_AHB_FENCE_CTRL
static constexpr uint32_t kGmuRegAhbFenceStatus = 0x23b13u;     // GMU_AHB_FENCE_STATUS
static constexpr uint32_t kGmuRegAhbFenceStatusClr = 0x23b14u;  // GMU_AHB_FENCE_STATUS_CLR

// Fault/error bits in A7XX RBBM_INT_0_MASK (0x33d283c2):
// AHB(1), ATB_ASYNC(6), GPC(7), CP_HW(9), ATB_BUS(22), HANG(23),
// UCHE_OOB(24), UCHE_TRAP(25), TSB_WRITE(28), FUSE(29).
static constexpr uint32_t kRbbmInt0MaskDefault = 0x33d283c2u;
static constexpr uint32_t kFaultIrqMask =
    (1u << 1) | (1u << 6) | (1u << 7) | (1u << 9) |
    (1u << 22) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 28) | (1u << 29);
static constexpr uint32_t kFaultIrqThrottleLimit = 4u;
static constexpr uint32_t kIrqFencePollLimit = 100u;
static constexpr uint32_t kIfpcResumeDelayUs = 20u;
static constexpr uint32_t kIfpcCollapseDrainUs = 200u;

struct Ops {
    int (*readGmu)(void *cookie, uint32_t dword, uint32_t *out);
    int (*writeGmu)(void *cookie, uint32_t dword, uint32_t val);
    void (*barrier)(void *cookie);
    void (*delayUs)(void *cookie, uint32_t us);
};

// Polls GMU_AO_AHB_FENCE_CTRL (0x23b10) in 1 us steps until it reads 0,
// confirming the AO AHB fence has opened so GX MMIO reads/writes will not drop.
inline int irqPollFence(const Ops *ops, void *cookie, uint32_t maxPolls = kIrqFencePollLimit) {
    if (!ops || !ops->readGmu || !ops->delayUs || !maxPolls) return -1;
    for (uint32_t i = 0; i < maxPolls; ++i) {
        uint32_t val = 0;
        if (ops->readGmu(cookie, kGmuRegAoAhbFenceCtrl, &val) != 0) return -2;
        if (val == 0u) return 0;
        ops->delayUs(cookie, 1u);
    }
    return -3;
}

// Holds GMU keepalive (0x1f8c3=1) and waits for AO AHB fence clear before touching GX MMIO.
// Always releases keepalive=0 on error/timeout so GX is not stranded awake.
inline int irqEnterIfpc(const Ops *ops, void *cookie, uint32_t maxPolls = kIrqFencePollLimit) {
    if (!ops || !ops->readGmu || !ops->writeGmu || !ops->barrier || !ops->delayUs || !maxPolls) return -1;
    if (ops->writeGmu(cookie, kGmuRegKeepalive, 1u) != 0) return -2;
    ops->barrier(cookie);
    const int rc = irqPollFence(ops, cookie, maxPolls);
    if (rc != 0) {
        (void)ops->writeGmu(cookie, kGmuRegKeepalive, 0u);
        ops->barrier(cookie);
    }
    return rc;
}

inline int irqExitIfpc(const Ops *ops, void *cookie) {
    if (!ops || !ops->writeGmu || !ops->barrier) return -1;
    if (ops->writeGmu(cookie, kGmuRegKeepalive, 0u) != 0) return -2;
    ops->barrier(cookie);
    return 0;
}

// Clears stale AHB drop/fence state after a hang restart before re-arming IFPC.
inline int resetAhbFenceOnIfpcResume(const Ops *ops, void *cookie) {
    if (!ops || !ops->writeGmu || !ops->barrier || !ops->delayUs) return -1;
    if (ops->writeGmu(cookie, kGmuRegKeepalive, 0u) != 0) return -2;
    if (ops->writeGmu(cookie, kGmuRegAhbFenceStatusClr, 0x7u) != 0) return -2;
    if (ops->writeGmu(cookie, kGmuRegAoAhbFenceCtrl, 0u) != 0) return -2;
    ops->barrier(cookie);
    ops->delayUs(cookie, kIfpcResumeDelayUs);
    return 0;
}

// Hardirq-safe refcounted wrapper around kGmuRegKeepalive (0x1f8c3).
// Prevents concurrent gpuIrq() (hardirq) and logFaultIrq() (thread_call) from
// dropping keepalive=0 while another CPU is still accessing GX MMIO.
struct KeepaliveRef {
    static constexpr uint32_t kBusyBit = 1u << 31;
    static constexpr uint32_t kCountMask = kBusyBit - 1u;
    static constexpr uint32_t kMaxSpins = 200000u;

    uint32_t state = 0u;  // bit 31: transitioning busy lock, bits 0..30: active holders

    uint32_t count() const {
        return __atomic_load_n(&state, __ATOMIC_ACQUIRE) & kCountMask;
    }

    int lock() {
        for (uint32_t i = 0; i < kMaxSpins; ++i) {
            uint32_t cur = __atomic_load_n(&state, __ATOMIC_RELAXED);
            if (cur & kBusyBit) {
#if defined(__aarch64__)
                __asm__ volatile("yield" ::: "memory");
#endif
                continue;
            }
            if (__atomic_compare_exchange_n(&state, &cur, cur | kBusyBit, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                return 0;
            }
        }
        return -4;  // lock timeout
    }

    void unlock(uint32_t newCount) {
        __atomic_store_n(&state, newCount & kCountMask, __ATOMIC_RELEASE);
    }

    int enter(const Ops *ops, void *cookie, uint32_t maxPolls = kIrqFencePollLimit) {
        if (!ops || !ops->readGmu || !ops->writeGmu || !ops->barrier || !ops->delayUs || !maxPolls) return -1;
        const int lrc = lock();
        if (lrc != 0) return lrc;
        const uint32_t cnt = __atomic_load_n(&state, __ATOMIC_RELAXED) & kCountMask;
        if (cnt == 0u) {
            const int rc = irqEnterIfpc(ops, cookie, maxPolls);
            if (rc != 0) {
                unlock(0u);
                return rc;
            }
            unlock(1u);
            return 0;
        }
        if (cnt >= kCountMask) {
            unlock(cnt);
            return -5;
        }
        unlock(cnt + 1u);
        return 0;
    }

    int exit(const Ops *ops, void *cookie) {
        if (!ops || !ops->writeGmu || !ops->barrier) return -1;
        const int lrc = lock();
        if (lrc != 0) return lrc;
        const uint32_t cnt = __atomic_load_n(&state, __ATOMIC_RELAXED) & kCountMask;
        if (cnt == 0u) {
            unlock(0u);
            return 0;
        }
        if (cnt == 1u) {
            const int rc = irqExitIfpc(ops, cookie);
            unlock(0u);
            return rc;
        }
        unlock(cnt - 1u);
        return 0;
    }

    // Quiesced reset (called only after GPU IRQs and fault thread_call are drained).
    int reset(const Ops *ops, void *cookie) {
        const int lrc = lock();
        if (lrc != 0) return lrc;
        const int rc = resetAhbFenceOnIfpcResume(ops, cookie);
        unlock(0u);
        return rc;
    }
};

// Synchronizes hardirq/fault GX MMIO readers (gpuIrq(), logFaultIrq()) against
// ifpcAllowCollapse() dropping OOB_PERF (gmuClearOobPerf()).
// Protocol (seq_cst Dekker):
//   Reader: fetch_add(readers, 1, SEQ_CST); ifpc = load(ifpcActive, SEQ_CST);
//           if (ifpc) enter KeepaliveRef;
//           ... GX MMIO ...
//           if (entered) exit KeepaliveRef; fetch_sub(readers, 1, RELEASE);
//   Writer: store(ifpcActive, 1, SEQ_CST); wait until load(readers, SEQ_CST) == 0;
//           if (timed out) { store(ifpcActive, 0, RELEASE); return false; }
//           gmuClearOobPerf();
// Both sides can never pass simultaneously, so GX cannot collapse mid-register-read.
struct GxReaderGuard {
    volatile uint32_t *readers = nullptr;
    KeepaliveRef *keepalive = nullptr;
    const Ops *ops = nullptr;
    void *cookie = nullptr;
    bool counting = false;
    bool keepaliveHeld = false;
    bool ok = false;

    bool enter(volatile uint32_t *readersPtr, const volatile uint32_t *ifpcActivePtr,
               KeepaliveRef *keepalivePtr, const Ops *opsPtr, void *cookiePtr,
               uint32_t maxPolls = kIrqFencePollLimit) {
        readers = readersPtr;
        keepalive = keepalivePtr;
        ops = opsPtr;
        cookie = cookiePtr;
        if (!readers || !ifpcActivePtr) {
            ok = true;
            return true;
        }
        __atomic_fetch_add(readers, 1u, __ATOMIC_SEQ_CST);
        counting = true;
        const bool ifpc = __atomic_load_n(ifpcActivePtr, __ATOMIC_SEQ_CST) != 0u;
        if (ifpc) {
            if (!keepalive || keepalive->enter(ops, cookie, maxPolls) != 0) {
                __atomic_fetch_sub(readers, 1u, __ATOMIC_RELEASE);
                counting = false;
                ok = false;
                return false;
            }
            keepaliveHeld = true;
        }
        ok = true;
        return true;
    }

    void exit() {
        if (keepaliveHeld && keepalive) {
            (void)keepalive->exit(ops, cookie);
            keepaliveHeld = false;
        }
        if (counting && readers) {
            __atomic_fetch_sub(readers, 1u, __ATOMIC_RELEASE);
            counting = false;
        }
        ok = false;
    }

    ~GxReaderGuard() { exit(); }
};

inline bool waitGxReadersIdle(volatile uint32_t *readers, volatile uint32_t *ifpcActive,
                              void (*delayUs)(void *, uint32_t), void *cookie,
                              uint32_t maxWaitUs = 5000u) {
    if (!readers || !ifpcActive) return true;
    __atomic_store_n(ifpcActive, 1u, __ATOMIC_SEQ_CST);
    for (uint32_t i = 0; i < maxWaitUs; ++i) {
        if (__atomic_load_n(readers, __ATOMIC_SEQ_CST) == 0u) return true;
        if (delayUs) delayUs(cookie, 1u);
    }
    if (__atomic_load_n(readers, __ATOMIC_SEQ_CST) == 0u) return true;
    // Fail-closed: leave GX awake if a reader did not exit in time.
    __atomic_store_n(ifpcActive, 0u, __ATOMIC_RELEASE);
    return false;
}

inline bool ahbFenceClean(const Ops *ops, void *cookie) {
    if (!ops || !ops->readGmu) return false;
    uint32_t status = 0;
    if (ops->readGmu(cookie, kGmuRegAhbFenceStatus, &status) != 0) return false;
    return (status & 3u) == 0u;
}

// When GxReaderGuard::enter() fails in gpuIrq(), allow a best-effort interrupt status read/clear
// only if GX is actually powered and the GMU AHB fence is open (prevents level-triggered IRQ storms
// without faulting on a collapsed GX rail).
inline bool irqFallbackCanTouchGx(bool gxPowered, const Ops *ops, void *cookie) {
    return gxPowered && ahbFenceClean(ops, cookie);
}

struct FaultIrqLatch {
    uint32_t count = 0;
    uint32_t lastStatus = 0;
    uint32_t seenMask = 0;
    bool masked = false;

    // Returns true if `status` contains any fault bit in kFaultIrqMask.
    // Once count reaches kFaultIrqThrottleLimit, sets `*newMaskOut` to mask fault bits
    // while keeping CP_SW (bit 8) and CP_CACHE_FLUSH_TS (bit 20) active.
    bool record(uint32_t status, uint32_t *newMaskOut) {
        if (newMaskOut) *newMaskOut = 0u;
        if ((status & kFaultIrqMask) == 0u) return false;
        ++count;
        lastStatus = status;
        seenMask |= status;
        if (!masked && count >= kFaultIrqThrottleLimit) {
            masked = true;
            if (newMaskOut) *newMaskOut = kRbbmInt0MaskDefault & ~kFaultIrqMask;
        }
        return true;
    }
};

// Opt-in inter-frame IFPC (`muyu-gpu-ifpc-interframe=1`, default 0): decouples OOB_PERF
// pinning during normal operation so GX can power-collapse between frames while GxReaderGuard
// keeps hardirq/fault GX MMIO reads safe.
inline bool shouldHoldOobPerf(bool ifpcWanted, bool interframeEnabled) {
    return ifpcWanted && !interframeEnabled;
}

struct BoardOobOps {
    bool (*setOobGpuSet)(void *cookie);
    void (*clearOobGpuSet)(void *cookie);
    bool (*setOobPerf)(void *cookie);
    void (*clearOobPerf)(void *cookie);
    void (*delayUs)(void *cookie, uint32_t us);
};

// Refcounted board OOB_GPU_SET / OOB_PERF state machine (serialized by caller's gIfpcOobLock).
// Core safety invariant: whenever *ifpcActive == 0 under IFPC, at least one hardware wake vote
// (hwOobGpuHeld or perfHeld) or an active recovery/cold-restart hold keeps GX awake.
// In particular, if waitGxReadersIdle() times out (resetting *ifpcActive = 0 fail-closed),
// clearOobGpuSet() is NEVER called and hwOobGpuHeld remains true until a subsequent drain
// succeeds (allowCollapse() / next release()) or OOB_PERF takes over (holdPerf()).
struct BoardOobState {
    uint32_t refCount = 0u;
    bool hwOobGpuHeld = false;
    bool perfHeld = false;
    bool recovering = false;

    void reset() {
        refCount = 0u;
        hwOobGpuHeld = false;
        perfHeld = false;
        recovering = false;
    }

    // Adopt a hardware OOB_GPU_SET vote already held by boot bring-up (mode 8) or pmColdRestart()
    // before OOB hooks are wired or services are published.
    void adoptBootHold(volatile uint32_t *ifpcActive) {
        hwOobGpuHeld = true;
        ++refCount;
        if (ifpcActive) __atomic_store_n(ifpcActive, 0u, __ATOMIC_RELEASE);
    }

    bool acquire(const BoardOobOps &ops, void *cookie, volatile uint32_t *ifpcActive,
                 uint32_t *transitionsOut = nullptr) {
        if (refCount > 0u) {
            ++refCount;
            if (ifpcActive) __atomic_store_n(ifpcActive, 0u, __ATOMIC_RELEASE);
            return true;
        }
        if (hwOobGpuHeld) {
            // Re-claim a deferred hardware hold left awake by a prior drain timeout.
            refCount = 1u;
            if (ifpcActive) __atomic_store_n(ifpcActive, 0u, __ATOMIC_RELEASE);
            return true;
        }
        if (!ops.setOobGpuSet || !ops.setOobGpuSet(cookie)) return false;
        hwOobGpuHeld = true;
        refCount = 1u;
        if (ifpcActive) __atomic_store_n(ifpcActive, 0u, __ATOMIC_RELEASE);
        if (transitionsOut) *transitionsOut += 1u;
        return true;
    }

    // Drops hardware OOB_GPU_SET once refCount == 0, !recovering, and !keepOobHeld.
    // Returns true if OOB_GPU_SET is now clear; returns false (leaving hwOobGpuHeld = true)
    // if another holder/recovery owns it or waitGxReadersIdle() timed out.
    bool tryClearOobGpuSet(const BoardOobOps &ops, void *cookie,
                           volatile uint32_t *gxReaders, volatile uint32_t *ifpcActive,
                           bool keepOobHeld, uint32_t drainUs = kIfpcCollapseDrainUs,
                           uint32_t *transitionsOut = nullptr) {
        if (!hwOobGpuHeld) return true;
        if (refCount > 0u || recovering || keepOobHeld) return false;
        if (!perfHeld) {
            if (!waitGxReadersIdle(gxReaders, ifpcActive, ops.delayUs, cookie, drainUs)) {
                // Fail-closed: waitGxReadersIdle() reset *ifpcActive = 0; keep OOB_GPU_SET held.
                return false;
            }
        }
        if (ops.clearOobGpuSet) ops.clearOobGpuSet(cookie);
        hwOobGpuHeld = false;
        if (transitionsOut) *transitionsOut += 1u;
        return true;
    }

    bool release(const BoardOobOps &ops, void *cookie,
                 volatile uint32_t *gxReaders, volatile uint32_t *ifpcActive,
                 bool keepOobHeld, uint32_t drainUs = kIfpcCollapseDrainUs,
                 uint32_t *transitionsOut = nullptr) {
        if (refCount == 0u) return !hwOobGpuHeld;
        --refCount;
        return tryClearOobGpuSet(ops, cookie, gxReaders, ifpcActive, keepOobHeld, drainUs, transitionsOut);
    }

    // Asserts OOB_PERF (keeping *ifpcActive = 0). If a deferred hwOobGpuHeld remained from a
    // prior drain timeout with refCount == 0, clears OOB_GPU_SET safely now that OOB_PERF holds GX.
    bool holdPerf(const BoardOobOps &ops, void *cookie, volatile uint32_t *ifpcActive,
                  bool keepOobHeld, uint32_t *transitionsOut = nullptr) {
        if (recovering) return perfHeld;
        if (!perfHeld) {
            if (!ops.setOobPerf || !ops.setOobPerf(cookie)) return false;
            perfHeld = true;
            if (ifpcActive) __atomic_store_n(ifpcActive, 0u, __ATOMIC_RELEASE);
            if (transitionsOut) *transitionsOut += 1u;
        }
        if (perfHeld && hwOobGpuHeld && refCount == 0u && !keepOobHeld) {
            if (ops.clearOobGpuSet) ops.clearOobGpuSet(cookie);
            hwOobGpuHeld = false;
            if (transitionsOut) *transitionsOut += 1u;
        }
        return true;
    }

    // Drops OOB_PERF (and/or retries clearing a deferred hwOobGpuHeld when refCount == 0)
    // only after waitGxReadersIdle() confirms GX readers have drained.
    bool allowCollapse(const BoardOobOps &ops, void *cookie,
                       volatile uint32_t *gxReaders, volatile uint32_t *ifpcActive,
                       bool drainBlocked, bool keepOobHeld,
                       uint32_t drainUs = kIfpcCollapseDrainUs,
                       uint32_t *transitionsOut = nullptr) {
        if (recovering || drainBlocked) return false;
        if (perfHeld) {
            if (refCount == 0u && !keepOobHeld) {
                if (!waitGxReadersIdle(gxReaders, ifpcActive, ops.delayUs, cookie, drainUs)) {
                    return false;
                }
            }
            if (ops.clearOobPerf) ops.clearOobPerf(cookie);
            perfHeld = false;
            if (transitionsOut) *transitionsOut += 1u;
            if (hwOobGpuHeld && refCount == 0u && !keepOobHeld) {
                if (ops.clearOobGpuSet) ops.clearOobGpuSet(cookie);
                hwOobGpuHeld = false;
                if (transitionsOut) *transitionsOut += 1u;
            }
            return true;
        }
        if (hwOobGpuHeld && refCount == 0u && !keepOobHeld) {
            return tryClearOobGpuSet(ops, cookie, gxReaders, ifpcActive, keepOobHeld, drainUs, transitionsOut);
        }
        return true;
    }
};

}  // namespace muyu_gpu_ifpc
