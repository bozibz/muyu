/* SPDX-License-Identifier: MIT */
#include "MuyuGpuTurnipBridge.h"
#include "MuyuGpuTurnipRings.h"
#include "../MuyuGpuFrameTrace.h"
#include "../core/GpuDevice.h"
#include "../core/GpuSpace.h"
#include "../core/GpuUserClient.h"
#include "../drivers/Adreno740/NativeAdrenoGpuContext.h"
#include "../drivers/Adreno740/NativeAdrenoProfile.h"
#include "../drivers/Adreno740/NativeAdrenoRing.h"
#include "../kits/AdrenoPM4/AdrenoPM4.h"
#include "../kits/ArmSmmu4K/ArmSmmu4KMmio.h"
#include "../kits/ArmSmmu4K/ArmSmmu4KProgram.h"
#include "../kits/ArmSmmu4K/ArmSmmu4KStreams.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
extern volatile uint32_t native_adreno_io_coherent;
extern volatile uint32_t native_adreno_walk_coherent[3];
bool muyu_gpu_host_bus_vote(bool active, uint64_t avg_kbps, uint64_t peak_kbps, bool llcc_needed) __attribute__((weak));
bool muyu_gpu_llcc_scid9_ok(void) __attribute__((weak));
}

namespace {

enum : unsigned {
    kTurnipBank = 0u,
    kTurnipAsid = 2u,
    kTurnipSlot = 0u,
    kTurnipSid = 0u,
    kTurnipInputBits = 39u,
    kTurnipBaseKbufCount = 5u,
    kTurnipKbufCount = 11u,
};

/* A735 (SM8635 / gen7_11_0) preemption record is 0x225000 (2196 KiB), not A740's 0x418000 (4192 KiB),
 * saving ~3.9 MiB of contiguous wired RAM across the 2 rings.
 * 2 MiB-aligned IOVA for record1 (above record0 [0x10000000, 0x10225000), below smmu_info 0x20000000)
 * so both records map their leading 2 MiB as a 2 MiB L2 SMMU block. */
constexpr size_t kTurnipA735PreemptRecordBytes = 0x225000u;
constexpr uint64_t kTurnipPreemptRecord1Iova = UINT64_C(0x10600000);

constexpr uint64_t kTurnipKbufIovas[kTurnipKbufCount] = {
    GpuSqeIova, GpuRingIova, GpuMemptrsIova, GpuPwrupIova, GpuScratchIova,
    GpuPreemptRecordIova, kTurnipPreemptRecord1Iova,
    GpuPreemptSmmuIova, GpuPreemptSmmu1Iova,
    GpuRing1Iova, GpuMemptrs1Iova
};
constexpr size_t kTurnipKbufBytes[kTurnipKbufCount] = {
    GpuSqeBytes, GpuRingBytes, GpuPageSize, GpuPageSize, GpuPageSize,
    kTurnipA735PreemptRecordBytes, kTurnipA735PreemptRecordBytes,
    GpuPageSize, GpuPageSize,
    GpuRingBytes, GpuPageSize
};

unsigned parseArg(const char *name, unsigned fallback)
{
    unsigned value = fallback;
    PE_parse_boot_argn(name, &value, sizeof value);
    return value;
}

uint64_t nowNs()
{
    return a830AbsToNs(a830Now());
}

uint64_t nowUs()
{
    return a830AbsToNs(a830Now()) / 1000ull;
}

struct TurnipBridgeState {
    bool prepared = false;
    bool started = false;
    bool preempt_prepared = false;
    bool preempt_active = false;
    unsigned output_bits = 40u;

    /* SMMU hardware state for CB0 + SID 0 */
    ArmSmmu4KMmio mmio{};
    ArmSmmu4KIo smmu_io{};
    ArmSmmu4KConfig lower_cfg{};
    ArmSmmu4KResult lower_res{};
    ArmSmmu4KContextConfig cb_cfg{};
    ArmSmmu4KProgramResult cb_prog{};
    ArmSmmu4KStreamState stream_state{};
    ArmSmmu4KStreamResult stream_res{};
    ArmSmmu4KStream stream0{kTurnipSlot, kTurnipSid};

    /* Core Turnip objects (static/heap, never on stack) */
    GpuSpace space;
    GpuDevice device;
    MuyuGpuTurnipRings rings;
    GpuMemory null_page_mem;
    GpuRange null_page_range;
    GpuMemory kbuf_mem[kTurnipKbufCount];
    GpuRange kbuf_range[kTurnipKbufCount];

    /* Hardware ops from GpuPowerProbe */
    MuyuGpuTurnipHwOps hw{};

    /* Concurrency & power/recovery synchronization */
    IOLock *svc_lock = nullptr;
    uint32_t svc_wake = 0;
    volatile uint32_t svc_wake_pending = 0;
    volatile uint64_t last_burst_wake_ns = 0;
    A830Call *retire_call = nullptr;
    A830Call *preempt_poll_call = nullptr;
    MuyuGpuTurnipPowerGate power_gate;
    volatile uint32_t smmu_users = 0;
    volatile uint32_t ring_failed = 0;
    volatile uint32_t timers_paused = 0;
    volatile uint32_t timer_in_tick = 0;
    volatile uint32_t dcvs_needs_resync = 0;
    volatile uint64_t submit_count = 0;

    /* Async single-slot latest-wins HFI DVFS worker (muyu-gpu-hfi) */
    IOLock *hfi_lock = nullptr;
    uint32_t hfi_wake = 0;
    bool hfi_async_enabled = false;
    bool hfi_thread_alive = false;
    bool hfi_stopping = false;
    bool hfi_pm_paused = false;
    bool hfi_recovery_paused = false;
    bool hfi_pending = false;
    uint8_t hfi_want_level = 0;
    uint32_t hfi_want_busy = 0;
    uint64_t hfi_want_ns = 0;
    uint8_t hfi_active_level = 0;
    bool hfi_done_pending = false;
    uint8_t hfi_done_level = 0;
    uint64_t hfi_done_ns = 0;
    bool hfi_done_ok = false;
    bool hfi_done_poisoned = false;
    volatile uint32_t hfi_in_flight = 0;

    /* Frame-aware SM8635 governor */
    MuyuGpuTurnipDcvs dcvs;
};

TurnipBridgeState gTurnip;

/* ---- SMMU ops for GpuSpace ---- */

IOReturn smmuVerify(void *, unsigned bank)
{
    ArmSmmu4KProgramResult prog{};
    ArmSmmu4KStreamResult obs{};
    if (ArmSmmu4KObserveOwnedContext(&gTurnip.smmu_io, bank, &gTurnip.cb_cfg, &prog) != ArmSmmu4KSuccess)
        return kIOReturnIOError;
    if (ArmSmmu4KObserveOwnedStreams(&gTurnip.smmu_io, &gTurnip.stream_state, &gTurnip.cb_cfg, &obs) != ArmSmmu4KSuccess)
        return kIOReturnIOError;
    return kIOReturnSuccess;
}

IOReturn smmuFault(void *, unsigned)
{
    if (!gTurnip.smmu_io.write32 || !gTurnip.smmu_io.barrier)
        return kIOReturnNotReady;
    /* S2CR type = FAULT (2 << 16); keep SMR valid so SID 0 stays blocked. */
    constexpr uint32_t kS2crFault = UINT32_C(2) << 16;
    if (gTurnip.smmu_io.write32(gTurnip.smmu_io.cookie, 0xc00u + 4u * kTurnipSlot, kS2crFault))
        return kIOReturnIOError;
    (void)gTurnip.smmu_io.barrier(gTurnip.smmu_io.cookie);
    return kIOReturnSuccess;
}

/* ---- GpuSpacePower callbacks ---- */

bool spacePowerBegin(void *)
{
    if (gTurnip.power_gate.suspended() || gTurnip.power_gate.recovering())
        return false;
    __atomic_fetch_add(&gTurnip.smmu_users, 1u, __ATOMIC_ACQ_REL);
    if (gTurnip.power_gate.suspended() || gTurnip.power_gate.recovering()) {
        __atomic_fetch_sub(&gTurnip.smmu_users, 1u, __ATOMIC_RELEASE);
        return false;
    }
    return true;
}

void spacePowerEnd(void *)
{
    __atomic_fetch_sub(&gTurnip.smmu_users, 1u, __ATOMIC_RELEASE);
}

bool spacePowerStill(void *)
{
    /* If suspended, CX/GPU is quiesced and no job can run before settle() on resume. */
    if (gTurnip.power_gate.suspended())
        return true;
    /* If recovering, wait briefly until recovery clears, then return false so unmap retries flush. */
    for (unsigned i = 0; i < 500u && gTurnip.power_gate.recovering(); ++i)
        IOSleep(1);
    return gTurnip.power_gate.suspended();
}

/* ---- GpuServices callbacks ---- */

void wakeServiceThread()
{
    if (IOLock *lk = __atomic_load_n(&gTurnip.svc_lock, __ATOMIC_ACQUIRE)) {
        IOLockLock(lk);
        __atomic_store_n(&gTurnip.svc_wake_pending, 1u, __ATOMIC_RELEASE);
        IOLockWakeup(lk, &gTurnip.svc_wake, true);
        IOLockUnlock(lk);
    }
}

void gatePauseUs(void *)
{
    IODelay(1);
}

IOReturn svcAcquire(void *)
{
    const bool ifpc = gTurnip.hw.ifpc_enabled && gTurnip.hw.ifpc_enabled(gTurnip.hw.cookie);
    return gTurnip.power_gate.acquire(gTurnip.device.lost(), ifpc, gTurnip.hw.ifpc_hold_gx, gTurnip.hw.cookie,
                                      gatePauseUs, nullptr);
}

void svcRelease(void *)
{
    gTurnip.power_gate.release();
}

bool svcAwake(void *)
{
    return !gTurnip.device.lost() &&
           !gTurnip.power_gate.suspended() &&
           !gTurnip.power_gate.recovering();
}

constexpr uint64_t kBurstWakeMinIntervalNs = UINT64_C(3000000); /* 3 ms */

bool burstWakeEnabled()
{
    static int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (v < 0) {
        unsigned arg = 1u;
        PE_parse_boot_argn("muyu-gpu-burst-wake", &arg, sizeof arg);
        v = (arg != 0u) ? 1 : 0;
        __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
    }
    return v != 0;
}

uint8_t burstWakeThreshold()
{
    const uint8_t resume_lvl = gTurnip.dcvs.levelAtLeast(MuyuGpuGovernor::ResumeKhz);
    const uint8_t ceil_lvl = gTurnip.dcvs.effectiveCeiling();
    return resume_lvl < ceil_lvl ? resume_lvl : ceil_lvl;
}

void svcPlaced(void *)
{
    __atomic_fetch_add(&gTurnip.submit_count, 1ull, __ATOMIC_RELAXED);
    const uint64_t now = nowNs();
    gTurnip.dcvs.noteSubmit(now);
    if (gTurnip.dcvs.isIdle()) {
        __atomic_store_n(&gTurnip.last_burst_wake_ns, now, __ATOMIC_RELEASE);
        wakeServiceThread();
        return;
    }
    if (!burstWakeEnabled() || gTurnip.dcvs.publishedLevel() >= burstWakeThreshold())
        return;
    uint64_t prev = __atomic_load_n(&gTurnip.last_burst_wake_ns, __ATOMIC_RELAXED);
    while (now < prev || (now - prev) >= kBurstWakeMinIntervalNs) {
        if (__atomic_compare_exchange_n(&gTurnip.last_burst_wake_ns, &prev, now, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            wakeServiceThread();
            return;
        }
    }
}

bool svcPolled(void *)
{
    return !(gTurnip.hw.irq_attached && gTurnip.hw.irq_attached(gTurnip.hw.cookie));
}

void svcRingFailed(void *)
{
    __atomic_store_n(&gTurnip.ring_failed, 1u, __ATOMIC_RELEASE);
    wakeServiceThread();
}

void svcLog(const char *line)
{
    if (line)
        IOLog("MuyuGpu[turnip]: %s\n", line);
}

/* ---- Clock pairing (A735 CP_ALWAYS_ON_COUNTER 0x0980 -> scratch+4088) ---- */

IOReturn pairClocks(uint64_t *gpu_out, uint64_t *cpu_out)
{
    if (!gTurnip.hw.ring || !gTurnip.kbuf_mem[4].mapping())
        return kIOReturnNotReady;
    constexpr size_t kSlotOffset = GpuPageSize - sizeof(uint64_t);
    constexpr uint32_t kCpThreadControl = 0x17u;
    constexpr uint32_t kCpThreadBr = 1u;
    constexpr uint32_t kCpRegToMem = 0x3eu;
    constexpr uint32_t kCpAlwaysOnCounter = 0x0980u;
    const uint64_t slot_iova = GpuScratchIova + kSlotOffset;
    auto *slot = reinterpret_cast<volatile uint64_t *>(
        static_cast<uint8_t *>(gTurnip.kbuf_mem[4].mapping()) + kSlotOffset);

    uint32_t words[6] = {};
    if (AdrenoPM4Type7(kCpThreadControl, 1, &words[0]) != AdrenoPM4Success ||
        AdrenoPM4Type7(kCpRegToMem, 3, &words[2]) != AdrenoPM4Success)
        return kIOReturnIOError;
    words[1] = kCpThreadBr;
    words[3] = kCpAlwaysOnCounter | (2u << 18) | (1u << 30); /* 64-bit, 2 dwords */
    words[4] = uint32_t(slot_iova);
    words[5] = uint32_t(slot_iova >> 32);

    const uint64_t patience = a830NsToAbs(10000000ull); /* 10 ms */
    uint64_t quickest = UINT64_MAX;
    uint64_t best_gpu = 0, best_cpu = 0;
    for (unsigned attempt = 0; attempt < 4u; ++attempt) {
        __atomic_store_n(slot, UINT64_C(0), __ATOMIC_RELEASE);
        __asm__ volatile("dsb sy" ::: "memory");
        const uint64_t asked = a830Now();
        const IOReturn st = gTurnip.hw.ring->submitUnfenced(words, 6);
        if (st != kIOReturnSuccess)
            return st;
        uint64_t gpu = 0, took = 0;
        do {
            gpu = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
            took = a830Now() - asked;
        } while (!gpu && took < patience);
        if (!gpu)
            return kIOReturnTimeout;
        if (took < quickest) {
            quickest = took;
            best_gpu = gpu;
            best_cpu = asked + took / 2;
        }
    }
    /* Prime Ring 0 with CP_SET_PSEUDO_REG(NON_SECURE_SAVE=record0) + CP_SET_AMBLE(postamble0) +
     * CP_THREAD_CONTROL(BOTH) + RM6 markers + CP_CONTEXT_SWITCH_YIELD and drain rptr == next,
     * then sync record0's rptr/wptr. Ensures Ring 0 can be saved cleanly even if the very first
     * post-boot / post-cold-restart / post-hang job lands on Low/Ring 1 (extends PR #654). */
    if (gTurnip.preempt_active) {
        const IOReturn pst = gTurnip.rings.primeLoadedRing(10000u);
        if (pst != kIOReturnSuccess)
            return pst;
    }
    *gpu_out = best_gpu;
    *cpu_out = best_cpu;
    return kIOReturnSuccess;
}

/* ---- Coherence & SMMU walk probes on GpuSpace ---- */

bool runCoherenceProbe()
{
    const unsigned wanted = parseArg("sheng-gpu-coherent", 1u);
    if (!wanted || !gTurnip.hw.gpu_copy_page || !gTurnip.hw.dram_page) {
        native_adreno_io_coherent = 0;
        IOLog("MuyuGpu[turnip]: coherence probe skipped (arg=%u)\n", wanted);
        return false;
    }
    constexpr size_t kBytes = 4u * GpuPageSize; /* 16 KiB = 1 host page on 16K XNU, 4 SMMU pages */
    GpuMemory mem;
    GpuRange range{};
    IOReturn st = mem.allocate(kBytes, gTurnip.output_bits, false);
    if (!st)
        st = gTurnip.space.reserve(&range, kBytes);
    if (!st)
        st = gTurnip.space.map(&range, mem, {ArmSmmu4KRead | ArmSmmu4KWrite, true});
    uint64_t phys[4] = {};
    if (!st) {
        for (size_t j = 0; j < mem.spanCount(); ++j)
            for (size_t at = 0; at < mem.spans()[j].bytes; at += GpuPageSize)
                if ((mem.spans()[j].offset + at) / GpuPageSize < 4u)
                    phys[(mem.spans()[j].offset + at) / GpuPageSize] = mem.spans()[j].physical + at;
    }

    uint32_t *words = static_cast<uint32_t *>(IOMallocData(GpuPageSize));
    bool pass = false;
    uint32_t dirty_lines = 0, read_new = 0, write_cpu = 0, write_dram = 0;
    if (!st && words && phys[0] && phys[1] && phys[2] && phys[3]) {
        auto *S = static_cast<volatile uint32_t *>(mem.mapping());
        auto *D = S + 1024;
        auto *R = S + 2048;
        auto *T = S + 3072;
        bool dirty = false;
        for (unsigned attempt = 0; attempt < 32u && !st && !dirty; ++attempt) {
            for (unsigned i = 0; i < 1024u; ++i) {
                S[i] = 0x11110000u | i;
                D[i] = 0u;
                R[i] = 0x33330000u | i;
                T[i] = 0x44440000u | i;
            }
            st = GpuCacheMaintain(mem.mapping(), kBytes, GpuCacheCleanInvalidate);
            for (unsigned i = 0; i < 1024u; ++i)
                S[i] = 0x22220000u | i;
            __asm__ volatile("dsb sy" ::: "memory");
            dirty_lines = 0;
            if (!st && gTurnip.hw.dram_page(gTurnip.hw.cookie, phys[0], words)) {
                for (unsigned i = 0; i < 1024u; i += 16u)
                    dirty_lines += (words[i] == (0x11110000u | i));
            }
            dirty = dirty_lines >= 48u;
        }
        if (!st && gTurnip.hw.gpu_copy_page(gTurnip.hw.cookie, range.iova, range.iova + GpuPageSize) &&
            gTurnip.hw.dram_page(gTurnip.hw.cookie, phys[1], words)) {
            for (unsigned i = 0; i < 1024u; ++i)
                read_new += (words[i] == (0x22220000u | i));
        }
        if (!st && read_new == 1024u) {
            st = GpuCacheMaintain(const_cast<uint32_t *>(T), GpuPageSize, GpuCacheClean);
            uint32_t touch = 0;
            for (unsigned i = 0; i < 1024u; ++i)
                touch += T[i];
            (void)touch;
            __asm__ volatile("dsb sy" ::: "memory");
            if (!st && gTurnip.hw.gpu_copy_page(gTurnip.hw.cookie, range.iova + 2 * GpuPageSize, range.iova + 3 * GpuPageSize)) {
                for (unsigned i = 0; i < 1024u; ++i)
                    write_cpu += (T[i] == (0x33330000u | i));
                if (gTurnip.hw.dram_page(gTurnip.hw.cookie, phys[3], words)) {
                    for (unsigned i = 0; i < 1024u; ++i)
                        write_dram += (words[i] == (0x33330000u | i));
                }
            }
        }
        pass = (read_new == 1024u && write_cpu == 1024u && write_dram == 1024u);
    }
    if (words)
        IOFreeData(words, GpuPageSize);
    gTurnip.space.release(&range);
    if (mem.mapping())
        (void)GpuCacheMaintain(mem.mapping(), kBytes, GpuCacheCleanInvalidate);
    mem.release();
    native_adreno_io_coherent = pass ? 1u : 0u;
    IOLog("MuyuGpu[turnip]: coherence probe d%u/64 r%u w%u/%u st=%#x -> %s\n",
          dirty_lines, read_new, write_cpu, write_dram, unsigned(st), pass ? "on" : "off");
    return pass;
}

uint64_t readCb0Ttbr0()
{
    const uint64_t fallback = gTurnip.space.rootPhysical()
        ? (gTurnip.space.rootPhysical() | (uint64_t(kTurnipAsid) << 48))
        : 0ull;
    const bool cx_on = !gTurnip.hw.cx_on || gTurnip.hw.cx_on(gTurnip.hw.cookie);
    if (!muyuGpuTurnipCanReadCb0(gTurnip.power_gate.suspended(), cx_on))
        return fallback;
    const size_t cb = size_t(gTurnip.cb_prog.context_offset);
    if (!cb || !gTurnip.smmu_io.read64)
        return fallback;
    uint64_t ttbr0 = 0;
    if (gTurnip.smmu_io.read64(gTurnip.smmu_io.cookie, cb + 0x20u, &ttbr0))
        return fallback;
    return ttbr0;
}

bool clearCb0Fault(uint32_t *fsr_out, uint64_t *far_out)
{
    if (fsr_out) *fsr_out = 0;
    if (far_out) *far_out = 0;
    /* 12d6a760: never touch SMMU CB0 fault registers when CX is powered off/collapsed. */
    const bool cx_on = !gTurnip.hw.cx_on || gTurnip.hw.cx_on(gTurnip.hw.cookie);
    if (!muyuGpuTurnipCanReadCb0(gTurnip.power_gate.suspended(), cx_on))
        return false;
    const size_t cb = size_t(gTurnip.cb_prog.context_offset);
    if (!cb || !gTurnip.smmu_io.read32 || !gTurnip.smmu_io.write32)
        return false;
    uint32_t fsr = 0;
    if (gTurnip.smmu_io.read32(gTurnip.smmu_io.cookie, cb + 0x58u, &fsr))
        return false;
    constexpr uint32_t kFsrFaultMask = 0xc00001feu;
    const uint32_t fault_bits = fsr & kFsrFaultMask;
    if (fsr_out) *fsr_out = fault_bits;
    if (!fault_bits)
        return false;
    if (far_out && gTurnip.smmu_io.read64) {
        uint64_t far = 0;
        if (!gTurnip.smmu_io.read64(gTurnip.smmu_io.cookie, cb + 0x60u, &far))
            *far_out = far;
    }
    /* Terminate stalled transaction if FSR.SS (bit 30) is set, then W1C FSR. */
    if (fault_bits & (1u << 30))
        (void)gTurnip.smmu_io.write32(gTurnip.smmu_io.cookie, cb + 0x08u, 1u);
    (void)gTurnip.smmu_io.write32(gTurnip.smmu_io.cookie, cb + 0x58u, fault_bits);
    if (gTurnip.smmu_io.barrier)
        (void)gTurnip.smmu_io.barrier(gTurnip.smmu_io.cookie);
    return true;
}

bool runWalkProbe(bool data_coherent)
{
    unsigned wanted = parseArg("muyu-gpu-walk", 1u);
    if (wanted)
        wanted = parseArg("sheng-gpu-walk", 1u);
    if (!data_coherent || !wanted || !gTurnip.hw.gpu_copy_page || !gTurnip.hw.dram_page) {
        gTurnip.space.setWalkCoherent(false);
        native_adreno_walk_coherent[0] = 0u;
        return false;
    }
    constexpr size_t kBytes = 4u * GpuPageSize;
    GpuMemory mem;
    GpuRange range{};
    IOReturn st = mem.allocate(kBytes, gTurnip.output_bits, false);
    uint32_t *words = static_cast<uint32_t *>(IOMallocData(GpuPageSize));
    unsigned copied = 0;
    uint32_t fsr = 0;
    bool pass = false;
    if (!st && words) {
        auto *A = static_cast<volatile uint32_t *>(mem.mapping());
        auto *B = A + 1024;
        for (unsigned i = 0; i < 1024u; ++i) {
            A[i] = 0x66660000u | i;
            B[i] = 0u;
        }
        (void)GpuCacheMaintain(mem.mapping(), kBytes, GpuCacheCleanInvalidate);
        /* Map a fresh 2 MiB-aligned range with ordering-only table publish (dsb ishst). */
        gTurnip.space.setWalkCoherent(true);
        st = gTurnip.space.reserve(&range, kBytes);
        if (!st)
            st = gTurnip.space.map(&range, mem, {ArmSmmu4KRead | ArmSmmu4KWrite, true});
        if (!st && gTurnip.hw.gpu_copy_page(gTurnip.hw.cookie, range.iova, range.iova + GpuPageSize)) {
            uint64_t phys_b = 0;
            for (size_t j = 0; j < mem.spanCount(); ++j) {
                if (mem.spans()[j].offset <= GpuPageSize && mem.spans()[j].offset + mem.spans()[j].bytes > GpuPageSize) {
                    phys_b = mem.spans()[j].physical + (GpuPageSize - mem.spans()[j].offset);
                    break;
                }
            }
            if (phys_b && gTurnip.hw.dram_page(gTurnip.hw.cookie, phys_b, words)) {
                for (unsigned i = 0; i < 1024u; ++i)
                    copied += (words[i] == (0x66660000u | i));
            }
        }
        (void)clearCb0Fault(&fsr, nullptr);
        gTurnip.space.release(&range);
        pass = (!st && copied == 1024u && !fsr);
    }
    if (words)
        IOFreeData(words, GpuPageSize);
    if (mem.mapping())
        (void)GpuCacheMaintain(mem.mapping(), kBytes, GpuCacheCleanInvalidate);
    mem.release();
    gTurnip.space.setWalkCoherent(pass);
    native_adreno_walk_coherent[0] = pass ? 1u : 0u;
    IOLog("MuyuGpu[turnip]: walk probe c%u fsr=%#x st=%#x -> %s\n", copied, fsr, unsigned(st), pass ? "on" : "off");
    return pass;
}

/* ---- Async single-slot latest-wins HFI DVFS worker (muyu-gpu-hfi) ---- */

void hfiPause(bool for_recovery)
{
    if (IOLock *lk = __atomic_load_n(&gTurnip.hfi_lock, __ATOMIC_ACQUIRE)) {
        IOLockLock(lk);
        if (for_recovery)
            gTurnip.hfi_recovery_paused = true;
        else
            gTurnip.hfi_pm_paused = true;
        gTurnip.hfi_pending = false;
        gTurnip.hfi_active_level = 0u;
        IOLockWakeup(lk, &gTurnip.hfi_wake, true);
        IOLockUnlock(lk);
    }
}

void hfiResume(bool for_recovery)
{
    if (IOLock *lk = __atomic_load_n(&gTurnip.hfi_lock, __ATOMIC_ACQUIRE)) {
        IOLockLock(lk);
        if (for_recovery)
            gTurnip.hfi_recovery_paused = false;
        else
            gTurnip.hfi_pm_paused = false;
        if (!gTurnip.hfi_pm_paused && !gTurnip.hfi_recovery_paused) {
            gTurnip.hfi_done_pending = false;
            gTurnip.hfi_done_poisoned = false;
            gTurnip.hfi_active_level = 0u;
        }
        IOLockUnlock(lk);
    }
}

bool hfiWaitIdle(uint64_t start_ns, uint64_t limit_ns)
{
    while (__atomic_load_n(&gTurnip.hfi_in_flight, __ATOMIC_ACQUIRE) != 0u) {
        if ((nowNs() - start_ns) >= limit_ns)
            return false;
        IODelay(100);
    }
    return true;
}

bool hfiIsBusy()
{
    if (!gTurnip.hfi_async_enabled)
        return false;
    if (__atomic_load_n(&gTurnip.hfi_in_flight, __ATOMIC_ACQUIRE) != 0u)
        return true;
    IOLock *const lk = __atomic_load_n(&gTurnip.hfi_lock, __ATOMIC_ACQUIRE);
    if (!lk)
        return false;
    IOLockLock(lk);
    const bool busy = gTurnip.hfi_pending || gTurnip.hfi_done_pending ||
                      __atomic_load_n(&gTurnip.hfi_in_flight, __ATOMIC_ACQUIRE) != 0u;
    IOLockUnlock(lk);
    return busy;
}

bool hfiSubmitVote(uint8_t level, uint32_t busy_permille, uint64_t req_ns)
{
    if (!gTurnip.hfi_async_enabled)
        return false;
    IOLock *const lk = __atomic_load_n(&gTurnip.hfi_lock, __ATOMIC_ACQUIRE);
    if (!lk)
        return false;
    IOLockLock(lk);
    if (!gTurnip.hfi_thread_alive || gTurnip.hfi_stopping) {
        IOLockUnlock(lk);
        return false;
    }
    if (gTurnip.hfi_pm_paused || gTurnip.hfi_recovery_paused) {
        IOLockUnlock(lk);
        return true;
    }
    if ((gTurnip.hfi_pending || __atomic_load_n(&gTurnip.hfi_in_flight, __ATOMIC_ACQUIRE) != 0u) &&
        gTurnip.hfi_active_level == level) {
        IOLockUnlock(lk);
        return true;
    }
    gTurnip.hfi_pending = true;
    gTurnip.hfi_want_level = level;
    gTurnip.hfi_want_busy = busy_permille;
    gTurnip.hfi_want_ns = req_ns;
    gTurnip.hfi_active_level = level;
    IOLockWakeup(lk, &gTurnip.hfi_wake, true);
    IOLockUnlock(lk);
    return true;
}

bool hfiDrainCompletion()
{
    IOLock *const lk = __atomic_load_n(&gTurnip.hfi_lock, __ATOMIC_ACQUIRE);
    if (!lk)
        return false;
    bool pending = false;
    uint8_t lvl = 0;
    uint64_t req_ns = 0;
    bool ok = false;
    bool poisoned = false;
    IOLockLock(lk);
    if (gTurnip.hfi_done_pending) {
        pending = true;
        lvl = gTurnip.hfi_done_level;
        req_ns = gTurnip.hfi_done_ns;
        ok = gTurnip.hfi_done_ok;
        poisoned = gTurnip.hfi_done_poisoned;
        gTurnip.hfi_done_pending = false;
        gTurnip.hfi_done_poisoned = false;
    }
    IOLockUnlock(lk);
    if (!pending)
        return false;
    gTurnip.dcvs.commitVote(lvl, req_ns, ok);
    if (ok) {
        MUYU_GPU_TRACE(kErhaiTraceGpuFreq,
                       MuyuGpuTurnipDcvs::khzOf(lvl) / 1000u,
                       0u,
                       uint32_t(lvl) | (1u << 16));
    } else if (poisoned) {
        svcRingFailed(nullptr);
    }
    return ok;
}

void turnipHfiThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "muyu-gpu-hfi");
    IOLock *const lk = gTurnip.hfi_lock;
    for (;;) {
        IOLockLock(lk);
        while (!gTurnip.hfi_stopping &&
               (gTurnip.hfi_pm_paused || gTurnip.hfi_recovery_paused || !gTurnip.hfi_pending)) {
            IOLockSleep(lk, &gTurnip.hfi_wake, THREAD_UNINT);
        }
        if (gTurnip.hfi_stopping) {
            gTurnip.hfi_thread_alive = false;
            __atomic_store_n(&gTurnip.hfi_in_flight, 0u, __ATOMIC_RELEASE);
            IOLockUnlock(lk);
            return;
        }
        const uint8_t lvl = gTurnip.hfi_want_level;
        const uint32_t busy = gTurnip.hfi_want_busy;
        const uint64_t req_ns = gTurnip.hfi_want_ns;
        gTurnip.hfi_pending = false;
        __atomic_store_n(&gTurnip.hfi_in_flight, 1u, __ATOMIC_RELEASE);
        IOLockUnlock(lk);

        bool ok = false;
        bool poisoned = false;
        bool skipped = false;
        if (__atomic_load_n(&gTurnip.timers_paused, __ATOMIC_ACQUIRE) ||
            gTurnip.power_gate.suspended() || gTurnip.device.lost()) {
            skipped = true;
        } else if (gTurnip.hw.hfi_poisoned && gTurnip.hw.hfi_poisoned(gTurnip.hw.cookie)) {
            poisoned = true;
        } else {
            const bool aux_ok = !gTurnip.hw.aux_enter || gTurnip.hw.aux_enter(gTurnip.hw.cookie);
            if (!aux_ok) {
                skipped = true;
            } else {
                if (gTurnip.hw.vote_level)
                    ok = gTurnip.hw.vote_level(gTurnip.hw.cookie, lvl, busy);
                if (!ok && gTurnip.hw.hfi_poisoned && gTurnip.hw.hfi_poisoned(gTurnip.hw.cookie))
                    poisoned = true;
                if (gTurnip.hw.aux_exit)
                    gTurnip.hw.aux_exit(gTurnip.hw.cookie);
            }
        }

        bool should_wake_svc = false;
        IOLockLock(lk);
        if (!gTurnip.hfi_pm_paused && !gTurnip.hfi_recovery_paused && !gTurnip.hfi_stopping) {
            if (skipped) {
                __atomic_store_n(&gTurnip.dcvs_needs_resync, 1u, __ATOMIC_RELEASE);
            } else {
                gTurnip.hfi_done_pending = true;
                gTurnip.hfi_done_level = lvl;
                gTurnip.hfi_done_ns = req_ns;
                gTurnip.hfi_done_ok = ok;
                if (poisoned)
                    gTurnip.hfi_done_poisoned = true;
                should_wake_svc = true;
            }
        }
        if (gTurnip.hfi_active_level == lvl && !gTurnip.hfi_pending)
            gTurnip.hfi_active_level = 0u;
        __atomic_store_n(&gTurnip.hfi_in_flight, 0u, __ATOMIC_RELEASE);
        IOLockUnlock(lk);

        if (should_wake_svc && !__atomic_load_n(&gTurnip.timers_paused, __ATOMIC_ACQUIRE) &&
            !gTurnip.power_gate.suspended()) {
            wakeServiceThread();
        }
    }
}

/* ---- Hang recovery ---- */

void runHangRecovery(bool blame)
{
    if (gTurnip.device.lost() || gTurnip.power_gate.suspended())
        return;
    if (!gTurnip.power_gate.tryBeginRecovery())
        return;

    /* Pause and drain async HFI worker before touching/restarting GMU. */
    hfiPause(/*for_recovery=*/true);
    if (!hfiWaitIdle(nowNs(), 200000000ull)) {
        IOLog("MuyuGpu[turnip]: hang recovery timed out waiting for async HFI drain, marking device lost\n");
        gTurnip.power_gate.setRecovering(false);
        gTurnip.device.lose();
        return;
    }

    /* Wait for any in-flight ring submission or SMMU TLBI to exit. */
    for (unsigned i = 0; i < 5000u &&
         (gTurnip.power_gate.ringUsers() ||
          __atomic_load_n(&gTurnip.smmu_users, __ATOMIC_ACQUIRE)); ++i)
        IODelay(10);

    gTurnip.device.halt(true);
    if (gTurnip.preempt_poll_call)
        (void)a830CallCancel(gTurnip.preempt_poll_call);

    uint32_t fsr = 0;
    uint64_t far = 0;
    if (clearCb0Fault(&fsr, &far)) {
        MuyuGpuTurnipFaultDiag fd{};
        muyu_gpu_turnip_fault_diag(&fd);
        uint32_t uche_pf = 0u;
        const bool cx_on = !gTurnip.hw.cx_on || gTurnip.hw.cx_on(gTurnip.hw.cookie);
        const bool gx_on = !gTurnip.hw.gx_on || gTurnip.hw.gx_on(gTurnip.hw.cookie);
        const bool have_uche_pf = muyuGpuTurnipCanReadGx(gTurnip.power_gate.suspended(), cx_on, gx_on) &&
                                  gTurnip.hw.read_uche_client_pf &&
                                  gTurnip.hw.read_uche_client_pf(gTurnip.hw.cookie, &uche_pf);
        uche_pf &= 0x7fu;
        IOLog("MuyuGpu[turnip]: CB0 fault fsr=%#x far=%#llx uche_pf=%s%#x ring=%u/%u preempt_sw=%u/%u/%u ctx=%u r1=%x/%x f1=%x ttbr0=%#llx\n",
              fsr, static_cast<unsigned long long>(far),
              have_uche_pf ? "" : "off/", have_uche_pf ? uche_pf : 0u,
              fd.ring, fd.in_flight, fd.preempt_sw, fd.preempt_ok, fd.preempt_to,
              fd.ctx, fd.r1_rptr, fd.r1_wptr, fd.r1_fence,
              static_cast<unsigned long long>(fd.ttbr0));
        gTurnip.device.faulted(far);
    }

    uint32_t replayed = 0;
    (void)gTurnip.device.rewind(blame, &replayed);

    const uint32_t completed = muyu_gpu_turnip_last_submitted();
    const IOReturn rst = gTurnip.hw.restart_gpu ? gTurnip.hw.restart_gpu(gTurnip.hw.cookie, completed) : kIOReturnUnsupported;
    if (rst != kIOReturnSuccess) {
        IOLog("MuyuGpu[turnip]: hang recovery restart failed (%#x), marking device lost\n", unsigned(rst));
        gTurnip.power_gate.setRecovering(false);
        gTurnip.device.lose();
        return;
    }

    const bool ifpc = gTurnip.hw.ifpc_enabled && gTurnip.hw.ifpc_enabled(gTurnip.hw.cookie);
    (void)gTurnip.power_gate.ensureUp(ifpc, gTurnip.hw.ifpc_hold_gx, gTurnip.hw.cookie, gatePauseUs, nullptr);

    if (gTurnip.preempt_active) {
        const MuyuGpuTurnipRingsStats ps = gTurnip.rings.stats();
        const IOReturn prst = gTurnip.rings.restart(completed);
        IOLog("MuyuGpu[turnip]: hang recovery preempt restart st=%#x (sw=%u ok=%u hi=%u ulow=%u clow=%u nudge=%u to=%u fail=%u)\n",
              unsigned(prst), ps.switches, ps.completed, ps.high_preempts, ps.uncontested_low,
              ps.contested_low, ps.nudges, ps.timeouts, ps.trigger_failures);
        if (prst != kIOReturnSuccess) {
            gTurnip.power_gate.setRecovering(false);
            gTurnip.device.lose();
            return;
        }
    }

    if (gTurnip.hw.arm_busy_counter)
        gTurnip.hw.arm_busy_counter(gTurnip.hw.cookie);

    uint64_t gpu_t = 0, cpu_t = 0;
    if (pairClocks(&gpu_t, &cpu_t) == kIOReturnSuccess) {
        gTurnip.device.setClock(gpu_t, cpu_t);
    } else if (gTurnip.preempt_active) {
        (void)gTurnip.rings.primeLoadedRing(10000u);
    }

    __atomic_store_n(&gTurnip.ring_failed, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gTurnip.dcvs_needs_resync, 1u, __ATOMIC_RELEASE);
    hfiResume(/*for_recovery=*/true);
    gTurnip.power_gate.setRecovering(false);
    gTurnip.space.settle();
    gTurnip.device.halt(false);
    gTurnip.device.retired();
}

/* ---- Retire worker & service (governor + watchdog + sweeper tick) thread ---- */

void retireCallBody(void *, void *)
{
    gTurnip.device.retired();
}

void preemptPollCallBody(void *, void *)
{
    if (!gTurnip.started || !gTurnip.preempt_active)
        return;
    if (__atomic_load_n(&gTurnip.timers_paused, __ATOMIC_ACQUIRE) || gTurnip.power_gate.suspended())
        return;
    __atomic_fetch_add(&gTurnip.timer_in_tick, 1u, __ATOMIC_ACQ_REL);
    if (!__atomic_load_n(&gTurnip.timers_paused, __ATOMIC_ACQUIRE) && !gTurnip.power_gate.suspended())
        gTurnip.device.pollPreempt();
    __atomic_fetch_sub(&gTurnip.timer_in_tick, 1u, __ATOMIC_RELEASE);
}

void schedulePreemptPoll(void *, uint64_t delay_ns)
{
    if (!gTurnip.preempt_poll_call)
        return;
    if (__atomic_load_n(&gTurnip.timers_paused, __ATOMIC_ACQUIRE) || gTurnip.power_gate.suspended())
        return;
    const uint64_t clamped = delay_ns < 500000ull ? 500000ull : delay_ns;
    (void)a830CallEnterDelayed(gTurnip.preempt_poll_call, a830Now() + a830NsToAbs(clamped));
}

void cancelPreemptPoll(void *)
{
    if (gTurnip.preempt_poll_call)
        (void)a830CallCancel(gTurnip.preempt_poll_call);
}

void turnipServiceThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "muyu-gpu-turnip");

    if (gTurnip.hw.arm_busy_counter)
        gTurnip.hw.arm_busy_counter(gTurnip.hw.cookie);

    const uint64_t start_ns = nowNs();
    MuyuGpuTurnipDcvsConfig cfg{};
    unsigned min_lvl = parseArg("sheng-gpu-dcvs-min", 1u);
    unsigned max_lvl = parseArg("sheng-gpu-dcvs-max", 11u);
    if (min_lvl < 1u) min_lvl = 1u;
    if (max_lvl > 11u) max_lvl = 11u;
    if (min_lvl > max_lvl) min_lvl = max_lvl;
    cfg.floorLevel = uint8_t(min_lvl);
    cfg.topLevel = uint8_t(max_lvl);
    cfg.windowMs = 16u;
    cfg.idleMs = 64u;
    cfg.slumberMs = parseArg("muyu-gpu-turnip-slumber-ms", 4000u);
    const bool touch_boost_enabled = parseArg("muyu-gpu-touch-boost", 1u) != 0u;
    cfg.touchBoostEnabled = touch_boost_enabled;
    cfg.touchBoostKhz = 736000u; /* L6 (736 MHz) lightweight mid-OPP touch floor */
    unsigned touch_ms = 250u;
    if (!PE_parse_boot_argn("muyu-gpu-touch-boost-ms", &touch_ms, sizeof touch_ms))
        PE_parse_boot_argn("muyu-gpu-turnip-touch-ms", &touch_ms, sizeof touch_ms);
    if (touch_ms > 1000u) touch_ms = 1000u;
    cfg.touchHoldMs = touch_boost_enabled ? touch_ms : 0u;
    cfg.deadlineBoostEnabled = parseArg("muyu-gpu-deadline-boost", 1u) != 0u;

    const unsigned init_lvl = gTurnip.hw.current_level ? gTurnip.hw.current_level(gTurnip.hw.cookie) : min_lvl;
    const uint8_t fixed_level = uint8_t((init_lvl >= 1u && init_lvl <= 11u) ? init_lvl : min_lvl);
    /* Preserve any thermal/LPM/user ceiling pushed before turnipServiceThread started. */
    gTurnip.dcvs.init(cfg, fixed_level, start_ns, /*preserveCeilings=*/true);
    const unsigned init_power_cap = parseArg("sheng-gpu-power-cap", 0u);
    if (init_power_cap)
        gTurnip.dcvs.setCeilingSlotIfUnset(1u, uint8_t(init_power_cap > 11u ? 11u : init_power_cap));

    const bool dcvs_enabled = parseArg("sheng-gpu-dcvs", 1u) != 0u;
    const uint64_t hang_timeout_ns = uint64_t(parseArg("muyu-gpu-turnip-hang-ms", 2000u)) * 1000000ull;

    uint64_t last_ticks = gTurnip.hw.read_busy_ticks ? gTurnip.hw.read_busy_ticks(gTurnip.hw.cookie) : 0ull;
    uint64_t last_ns = start_ns;
    uint64_t next_tick_ns = start_ns + 1000000000ull;
    uint64_t next_watchdog_ns = start_ns + 250000000ull;
    uint64_t next_freq_trace_ns = start_ns + 1000000000ull;
    MuyuGpuTurnipWatchdog watchdog;
    uint32_t prev_cap_word = 0xffffffffu;

    uint64_t active_sleep_abs = 0, idle_sleep_abs = 0;
    nanoseconds_to_absolutetime(16000000ull, &active_sleep_abs);
    nanoseconds_to_absolutetime(MuyuGpuTurnipDcvs::kDefaultIdleSleepNs, &idle_sleep_abs);

    IOLog("MuyuGpu[turnip]: service thread started (dcvs=%u min=%u max=%u pcap=%u slumber=%ums idle_sleep=%ums dl_boost=%u touch_boost=%u(%uMHz/%ums))\n",
          dcvs_enabled ? 1u : 0u, min_lvl, max_lvl, init_power_cap, cfg.slumberMs,
          MuyuGpuTurnipDcvs::kDefaultIdleSleepMs,
          cfg.deadlineBoostEnabled ? 1u : 0u,
          cfg.touchBoostEnabled ? 1u : 0u, cfg.touchBoostKhz / 1000u, cfg.touchHoldMs);

    for (;;) {
        if (IOLock *lk = gTurnip.svc_lock) {
            IOLockLock(lk);
            if (!__atomic_exchange_n(&gTurnip.svc_wake_pending, 0u, __ATOMIC_ACQ_REL)) {
                const bool sleep_long = gTurnip.dcvs.isIdle() && !gTurnip.device.running() &&
                                        (!gTurnip.preempt_active || !gTurnip.rings.inFlight()) &&
                                        !__atomic_load_n(&gTurnip.ring_failed, __ATOMIC_ACQUIRE);
                uint64_t sleep_abs = idle_sleep_abs;
                if (dcvs_enabled) {
                    const uint64_t fallback_ns = sleep_long ? MuyuGpuTurnipDcvs::kDefaultIdleSleepNs : 16000000ull;
                    sleep_abs = a830NsToAbs(gTurnip.dcvs.nextServiceSleepNs(nowNs(), fallback_ns));
                } else if (!sleep_long) {
                    sleep_abs = active_sleep_abs;
                }
                const uint64_t deadline = a830Now() + sleep_abs;
                IOLockSleepDeadline(lk, &gTurnip.svc_wake, deadline, THREAD_UNINT);
                __atomic_store_n(&gTurnip.svc_wake_pending, 0u, __ATOMIC_RELEASE);
            }
            IOLockUnlock(lk);
        } else {
            IOSleep(16);
        }

        if (__atomic_load_n(&gTurnip.timers_paused, __ATOMIC_ACQUIRE) ||
            gTurnip.power_gate.suspended()) {
            __atomic_store_n(&gTurnip.dcvs_needs_resync, 1u, __ATOMIC_RELEASE);
            continue;
        }

        __atomic_fetch_add(&gTurnip.timer_in_tick, 1u, __ATOMIC_ACQ_REL);
        if (__atomic_load_n(&gTurnip.timers_paused, __ATOMIC_ACQUIRE) ||
            gTurnip.power_gate.suspended()) {
            __atomic_fetch_sub(&gTurnip.timer_in_tick, 1u, __ATOMIC_RELEASE);
            continue;
        }

        if (gTurnip.device.lost()) {
            __atomic_fetch_sub(&gTurnip.timer_in_tick, 1u, __ATOMIC_RELEASE);
            continue;
        }

        const bool aux_ok = !gTurnip.hw.aux_enter || gTurnip.hw.aux_enter(gTurnip.hw.cookie);
        if (!aux_ok) {
            __atomic_store_n(&gTurnip.dcvs_needs_resync, 1u, __ATOMIC_RELEASE);
            __atomic_fetch_sub(&gTurnip.timer_in_tick, 1u, __ATOMIC_RELEASE);
            continue;
        }

        const uint64_t now = nowNs();

        /* 1. Pending ring failure -> recover immediately (blame shaded preemption switch timeouts). */
        if (__atomic_load_n(&gTurnip.ring_failed, __ATOMIC_ACQUIRE)) {
            const bool blame_failed = gTurnip.preempt_active && gTurnip.rings.lastTimeoutShading();
            if (gTurnip.hw.aux_exit) gTurnip.hw.aux_exit(gTurnip.hw.cookie);
            runHangRecovery(blame_failed);
            watchdog.reset();
            __atomic_fetch_sub(&gTurnip.timer_in_tick, 1u, __ATOMIC_RELEASE);
            continue;
        }

        /* 2. Resync XO busy counter after recovery or resume. */
        if (__atomic_exchange_n(&gTurnip.dcvs_needs_resync, 0u, __ATOMIC_ACQ_REL)) {
            if (gTurnip.hw.arm_busy_counter)
                gTurnip.hw.arm_busy_counter(gTurnip.hw.cookie);
            last_ticks = gTurnip.hw.read_busy_ticks ? gTurnip.hw.read_busy_ticks(gTurnip.hw.cookie) : 0ull;
            last_ns = now;
            gTurnip.dcvs.resetWindow(now);
        }

        /* 2b. Commit any completed async HFI DVFS vote on the single writer thread. */
        const bool async_voted = hfiDrainCompletion();

        /* 3. Frame-aware MuyuGpuGovernor DCVS tick (and thermal/power/user ceiling enforcement even when dcvs=0). */
        const bool ifpc = gTurnip.hw.ifpc_enabled && gTurnip.hw.ifpc_enabled(gTurnip.hw.cookie);
        const uint32_t tcap = gTurnip.dcvs.ceilingSlot(0u);
        const uint32_t pcap = gTurnip.dcvs.ceilingSlot(1u);
        const uint32_t ecap = gTurnip.dcvs.ceilingSlot(2u);
        const uint32_t cap_word = (tcap & 0xffu) | ((pcap & 0xffu) << 8) | ((ecap & 0xffu) << 16);
        if (dcvs_enabled) {
            const uint64_t cur_ticks = gTurnip.hw.read_busy_ticks ? gTurnip.hw.read_busy_ticks(gTurnip.hw.cookie) : last_ticks;
            const uint64_t dt_ns = now > last_ns ? now - last_ns : 0ull;
            uint64_t busy_ns = cur_ticks >= last_ticks ? GpuTicksToNs(cur_ticks - last_ticks) : 0ull;
            if (busy_ns > dt_ns) busy_ns = dt_ns;
            last_ticks = cur_ticks;
            last_ns = now;

            gTurnip.device.completed();
            const bool in_flight = gTurnip.device.running() ||
                                   (gTurnip.preempt_active && gTurnip.rings.inFlight());
            const uint32_t queue_depth = gTurnip.device.queueDepth();
            const uint32_t retired_fence = gTurnip.device.seenFence();
            const MuyuGpuTurnipDcvsDecision dec = gTurnip.dcvs.step(now, dt_ns, busy_ns, in_flight, queue_depth, retired_fence);
            bool voted = async_voted;
            if (dec.voteChanged && gTurnip.hw.vote_level) {
                if (!hfiSubmitVote(dec.wantLevel, dec.busyPermille, now)) {
                    voted = gTurnip.hw.vote_level(gTurnip.hw.cookie, dec.wantLevel, dec.busyPermille);
                    gTurnip.dcvs.commitVote(dec.wantLevel, now, voted);
                    if (voted) {
                        MUYU_GPU_TRACE(kErhaiTraceGpuFreq,
                                       MuyuGpuTurnipDcvs::khzOf(dec.wantLevel) / 1000u,
                                       0u,
                                       uint32_t(dec.wantLevel) | (1u << 16));
                    } else if (gTurnip.hw.hfi_poisoned && gTurnip.hw.hfi_poisoned(gTurnip.hw.cookie)) {
                        svcRingFailed(nullptr);
                    }
                }
            }
            if (dec.hostBusChanged && muyu_gpu_host_bus_vote) {
                const uint64_t avg_kbps = dec.hostBusBoost ? MuyuGpuTurnipDcvs::kHostBusBoostAvgKbps : 0ull;
                const uint64_t peak_kbps = dec.hostBusBoost ? MuyuGpuTurnipDcvs::kHostBusBoostPeakKbps : 0ull;
                if (muyu_gpu_host_bus_vote(dec.hostBusBoost, avg_kbps, peak_kbps, dec.hostBusBoost))
                    gTurnip.dcvs.commitHostBusBoost(dec.hostBusBoost);
            }
            if (dec.windowClosed && now >= next_freq_trace_ns) {
                next_freq_trace_ns = now + 1000000000ull;
                const uint8_t cur_lvl = gTurnip.dcvs.level();
                MUYU_GPU_TRACE(kErhaiTraceGpuFreq,
                               MuyuGpuTurnipDcvs::khzOf(cur_lvl) / 1000u,
                               dec.busyPermille,
                               uint32_t(cur_lvl));
            }
            if (cap_word != prev_cap_word) {
                prev_cap_word = cap_word;
                const uint8_t cur_lvl = gTurnip.dcvs.level();
                MUYU_GPU_TRACE(kErhaiTraceGpuCap,
                               cap_word,
                               MuyuGpuTurnipDcvs::khzOf(cur_lvl) / 1000u,
                               uint32_t(dec.wantLevel) | (uint32_t(cur_lvl) << 8) |
                                   (voted ? (1u << 16) : 0u) | (ifpc ? (1u << 17) : 0u));
            }
            if (ifpc) {
                if (dec.inputWake || !dec.idle || in_flight) {
                    (void)gTurnip.power_gate.ensureUp(true, gTurnip.hw.ifpc_hold_gx, gTurnip.hw.cookie, gatePauseUs, nullptr);
                } else if (muyuGpuTurnipShouldAllowCollapse(dec, in_flight) && !dec.voteChanged && !hfiIsBusy()) {
                    (void)gTurnip.power_gate.tryCollapse(true, gTurnip.hw.ifpc_allow_collapse, gTurnip.hw.cookie);
                }
            }
        } else if (gTurnip.hw.vote_level) {
            const uint8_t ceil_lvl = gTurnip.dcvs.effectiveCeiling();
            const uint8_t want_lvl = fixed_level <= ceil_lvl ? fixed_level : ceil_lvl;
            bool voted = async_voted;
            if (want_lvl != gTurnip.dcvs.level()) {
                if (!hfiSubmitVote(want_lvl, kMuyuGpuBusyNoAb, now)) {
                    voted = gTurnip.hw.vote_level(gTurnip.hw.cookie, want_lvl, kMuyuGpuBusyNoAb);
                    gTurnip.dcvs.commitVote(want_lvl, now, voted);
                    if (voted) {
                        MUYU_GPU_TRACE(kErhaiTraceGpuFreq,
                                       MuyuGpuTurnipDcvs::khzOf(want_lvl) / 1000u,
                                       0u,
                                       uint32_t(want_lvl) | (1u << 16));
                    }
                }
            }
            if (cap_word != prev_cap_word) {
                prev_cap_word = cap_word;
                const uint8_t cur_lvl = gTurnip.dcvs.level();
                MUYU_GPU_TRACE(kErhaiTraceGpuCap,
                               cap_word,
                               MuyuGpuTurnipDcvs::khzOf(cur_lvl) / 1000u,
                               uint32_t(want_lvl) | (uint32_t(cur_lvl) << 8) |
                                   (voted ? (1u << 16) : 0u) | (ifpc ? (1u << 17) : 0u));
            }
        }

        /* 3b. Advance dual-ring preemption policy/nudges while rings have work or a switch is in flight. */
        if (gTurnip.preempt_active && (gTurnip.device.running() || gTurnip.rings.inFlight()))
            gTurnip.device.pollPreempt();

        /* 4. 250 ms shaded-progress hang watchdog (a0d964f3 + 5ca2df50) while jobs are on the ring. */
        bool need_hang_recovery = false;
        bool hang_blame = false;
        if (now >= next_watchdog_ns) {
            next_watchdog_ns = now + 250000000ull;
            MuyuGpuTurnipWatchdogSample ws{};
            ws.running = gTurnip.device.running();
            ws.preempt_active = gTurnip.preempt_active;
            if (ws.running) {
                gTurnip.device.completed();
                ws.fence = gTurnip.device.seenFence();
                ws.retired = gTurnip.device.retiredCount();
                const bool cx_on = !gTurnip.hw.cx_on || gTurnip.hw.cx_on(gTurnip.hw.cookie);
                const bool gx_on = !gTurnip.hw.gx_on || gTurnip.hw.gx_on(gTurnip.hw.cookie);
                ws.gx_on = muyuGpuTurnipCanReadGx(gTurnip.power_gate.suspended(), cx_on, gx_on);
                if (ws.gx_on) {
                    if (gTurnip.hw.read_rbbm_status)
                        (void)gTurnip.hw.read_rbbm_status(gTurnip.hw.cookie, &ws.rbbm_status);
                    NativeAdrenoRing *const active_ring =
                        (gTurnip.preempt_active && gTurnip.rings.currentAtomic() == MuyuGpuTurnipRings::Low && gTurnip.hw.ring1)
                            ? gTurnip.hw.ring1
                            : gTurnip.hw.ring;
                    if (active_ring) {
                        (void)active_ring->currentRptr(&ws.rptr);
                        uint32_t br[6] = {};
                        if (active_ring->progressState(br) == kIOReturnSuccess) {
                            ws.ib1_base = uint64_t(br[1]) << 32 | br[0];
                            ws.ib1_rem = br[4];
                        }
                        uint32_t bv[5] = {};
                        if (active_ring->bvProgressState(bv) == kIOReturnSuccess) {
                            ws.bv_rptr = bv[0];
                            ws.bv_ib1_rem = bv[3];
                        }
                    }
                }
            }
            const MuyuGpuTurnipWatchdogDecision wdec = watchdog.step(now, ws, hang_timeout_ns);
            if (wdec.hang) {
                uint32_t uche_pf = 0u;
                const bool have_uche_pf = ws.gx_on && gTurnip.hw.read_uche_client_pf &&
                                          gTurnip.hw.read_uche_client_pf(gTurnip.hw.cookie, &uche_pf);
                uche_pf &= 0x7fu;
                IOLog("MuyuGpu[turnip]: watchdog hang detected (fence=%u retired=%llu rptr=%#x ib1=%#llx/%#x rbbm=%#x uche_pf=%s%#x blame=%u stalled=%llums)\n",
                      ws.fence, static_cast<unsigned long long>(ws.retired), ws.rptr,
                      static_cast<unsigned long long>(ws.ib1_base), ws.ib1_rem, ws.rbbm_status,
                      have_uche_pf ? "" : "off/", have_uche_pf ? uche_pf : 0u,
                      wdec.blame ? 1u : 0u, static_cast<unsigned long long>(wdec.stalled_ms));
                need_hang_recovery = true;
                hang_blame = wdec.blame;
            }
        }

        /* 5. 1 s residency sweeper + deferred client-exit / NOP liveness probe tick. */
        if (now >= next_tick_ns) {
            next_tick_ns = now + 1000000000ull;
            gTurnip.device.tick();
        }

        if (gTurnip.hw.aux_exit)
            gTurnip.hw.aux_exit(gTurnip.hw.cookie);

        if (need_hang_recovery) {
            runHangRecovery(hang_blame);
            watchdog.reset();
        }

        __atomic_fetch_sub(&gTurnip.timer_in_tick, 1u, __ATOMIC_RELEASE);
    }
}

}  // namespace

/* ---- Public C entry points ---- */

extern "C" bool muyu_gpu_turnip_enabled(void)
{
    static int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (v < 0) {
        unsigned arg = 0u;
        PE_parse_boot_argn("muyu-gpu-turnip", &arg, sizeof arg);
        v = (arg == 1u) ? 1 : 0;
        __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
    }
    return v != 0;
}

extern "C" bool muyu_gpu_turnip_preempt_enabled(void)
{
    static int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (v < 0) {
        unsigned arg = 0u;
        const bool has = PE_parse_boot_argn("muyu-gpu-turnip-preempt", &arg, sizeof arg);
        v = (muyu_gpu_turnip_enabled() && muyuGpuTurnipDefaultPreempt(has, arg)) ? 1 : 0;
        __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
    }
    return v != 0;
}

extern "C" IOReturn muyu_gpu_turnip_prepare_context(volatile uint8_t *smmu_base, size_t smmu_bytes,
    NativeAdrenoGpuBuffer out_buffers[11], volatile uint8_t *out_cpu[11], NativeAdrenoGmuContextReport *report)
{
    if (!smmu_base || !smmu_bytes || !out_buffers || !out_cpu || !report)
        return kIOReturnBadArgument;
    *report = {};
    if (gTurnip.prepared)
        return kIOReturnBusy;

    gTurnip.mmio = {smmu_base, smmu_bytes};
    if (ArmSmmu4KBindMmio(&gTurnip.mmio, &gTurnip.smmu_io) != ArmSmmu4KSuccess)
        return kIOReturnIOError;

    /* Read ID2.OAS and clamp output_bits to 40 (matching SM8635). */
    static const uint8_t kOasBits[16] = {32, 36, 40, 42, 44, 48};
    if (gTurnip.smmu_io.read32(gTurnip.smmu_io.cookie, 0x28u, &report->id2))
        return kIOReturnIOError;
    const unsigned oas_code = (report->id2 >> 4) & 15u;
    unsigned output_bits = oas_code < 6u ? kOasBits[oas_code] : 0u;
    if (output_bits > 40u) output_bits = 40u;
    if (!output_bits)
        return kIOReturnUnsupported;
    gTurnip.output_bits = output_bits;
    report->output_bits = output_bits;

    /* Prepare single shared 39-bit TTBR0 GpuSpace (pool: [4 GiB, 512 GiB)). */
    const uint64_t space_bytes = UINT64_C(1) << kTurnipInputBits;
    GpuSpaceConfig sc{};
    sc.input_bits = kTurnipInputBits;
    sc.output_bits = output_bits;
    sc.bytes = space_bytes;
    sc.pool_start = GpuClientVaStart;
    sc.pool_end = space_bytes;
    sc.walk_coherent = false; /* starts safe (dc cvac); upgraded to dsb ishst after walkProbe() passes */

    uint64_t root_phys = 0;
    IOReturn st = gTurnip.space.prepare(sc, &root_phys);
    if (st)
        return st;

    /* Program SMMU CB0 (bank 0, ASID 2) with GpuSpace's root page and attach SID 0 on slot 0. */
    gTurnip.lower_cfg = ArmSmmu4KConfig{kTurnipInputBits, output_bits, root_phys, 1u};
    gTurnip.lower_res = ArmSmmu4KResult{root_phys, UINT64_C(0x00f4ff44), 1u, 0u, 1u /* level 1 root for 39b */, 0u};
    gTurnip.cb_cfg = ArmSmmu4KContextConfig{};
    gTurnip.cb_cfg.lower = &gTurnip.lower_cfg;
    gTurnip.cb_cfg.lower_tables = &gTurnip.lower_res;
    gTurnip.cb_cfg.asid = kTurnipAsid;
    gTurnip.cb_cfg.coherent_walk = 1u;
    gTurnip.cb_cfg.stall_on_fault = 0u;
    gTurnip.cb_cfg.continue_after_fault = 1u;

    report->step = 3;
    const ArmSmmu4KStatus pst = ArmSmmu4KProgramDisabledContext(&gTurnip.smmu_io, kTurnipBank, &gTurnip.cb_cfg, 1000u, &gTurnip.cb_prog);
    report->program_status = pst;
    report->program_phase = gTurnip.cb_prog.phase;
    report->program_writes = gTurnip.cb_prog.writes;
    report->program_readback_valid = gTurnip.cb_prog.readback_valid;
    report->program_enabled = gTurnip.cb_prog.enabled;
    report->id1 = gTurnip.cb_prog.id1;
    report->image = gTurnip.cb_prog.readback;
    if (pst != ArmSmmu4KSuccess) {
        report->status = kIOReturnIOError;
        return kIOReturnIOError;
    }

    report->step = 4;
    const ArmSmmu4KStatus ast = ArmSmmu4KAttachStreams(&gTurnip.smmu_io, &gTurnip.stream_state, &gTurnip.stream0, 1u,
                                                       kTurnipBank, &gTurnip.cb_cfg, &gTurnip.stream_res);
    report->route_status = ast;
    report->route_phase = gTurnip.stream_res.phase;
    report->route_writes = gTurnip.stream_res.writes;
    report->routes_verified = gTurnip.stream_res.streams_verified;
    if (ast != ArmSmmu4KSuccess) {
        report->status = kIOReturnIOError;
        return kIOReturnIOError;
    }

    /* Attach GpuSpace to CB0. */
    report->step = 5;
    GpuSmmuBinding binding{};
    binding.ops = {nullptr, &gTurnip.smmu_io, smmuVerify, smmuFault};
    binding.bank = kTurnipBank;
    binding.asid = kTurnipAsid;
    binding.context_offset = gTurnip.cb_prog.context_offset;
    st = gTurnip.space.attach(binding);
    if (st) {
        report->status = st;
        return st;
    }

    /* Map [0x0, 0x100000) (1 MiB below GpuSqeIova) to a single read-only zero page via space.fill():
     * unbound shader buffer reads return zero instead of faulting CB0, while range.owner == 0
     * keeps IBs at 0x0 rejected by GpuSpace::readable(). */
    st = gTurnip.null_page_mem.allocate(GpuPageSize, output_bits, true);
    if (!st)
        st = gTurnip.space.reserveAt(&gTurnip.null_page_range, 0ull, GpuSqeIova);
    if (!st)
        st = gTurnip.space.fill(&gTurnip.null_page_range, gTurnip.null_page_mem, {ArmSmmu4KRead, false});
    if (st) {
        report->status = st;
        return st;
    }

    /* Allocate, make write-combined, reserve at fixed IOVAs, and map the 5 base kernel buffers
     * (or all 11 including dual-ring preemption records/SMMU info/ring1/memptrs1 when preempt=1). */
    report->step = 6;
    const bool preempt_wanted = muyu_gpu_turnip_preempt_enabled();
    const unsigned kbuf_count = preempt_wanted ? kTurnipKbufCount : kTurnipBaseKbufCount;
    for (unsigned i = 0; i < kTurnipKbufCount; ++i) {
        out_buffers[i] = {};
        out_cpu[i] = nullptr;
    }
    const bool priv_kbuf = parseArg("muyu-gpu-priv-kbuf", 0u) == 1u;
    const NativeAdrenoProfile *a735_profile = NativeAdrenoProfileTable::a735();
    const size_t preempt_rec_bytes = (a735_profile && a735_profile->preempt_record_bytes)
        ? a735_profile->preempt_record_bytes
        : kTurnipA735PreemptRecordBytes;
    for (unsigned i = 0; i < kbuf_count; ++i) {
        const size_t kbuf_bytes = (i == 5u || i == 6u) ? preempt_rec_bytes : kTurnipKbufBytes[i];
        st = gTurnip.kbuf_mem[i].allocate(kbuf_bytes, output_bits, true);
        if (!st)
            st = gTurnip.kbuf_mem[i].makeWriteCombined();
        if (!st)
            st = gTurnip.space.reserveAt(&gTurnip.kbuf_range[i], kTurnipKbufIovas[i], kbuf_bytes);
        if (!st) {
            const unsigned perms = nativeAdrenoKbufPermissions(i, priv_kbuf);
            st = gTurnip.space.map(&gTurnip.kbuf_range[i], gTurnip.kbuf_mem[i], {perms, false});
        }
        if (st) {
            report->status = st;
            return st;
        }
        out_buffers[i] = {gTurnip.kbuf_mem[i].spans()[0].physical, kbuf_bytes, kTurnipKbufIovas[i]};
        out_cpu[i] = static_cast<volatile uint8_t *>(gTurnip.kbuf_mem[i].mapping());
    }

    report->spans = kbuf_count;
    report->step = 7;
    report->status = kIOReturnSuccess;
    gTurnip.preempt_prepared = preempt_wanted;
    gTurnip.prepared = true;
    IOLog("MuyuGpu[turnip]: GpuSpace CB0 ready root=%#llx ias=%u oas=%u kbufs=%u blocks=%llu\n",
          static_cast<unsigned long long>(root_phys), kTurnipInputBits, output_bits, kbuf_count,
          static_cast<unsigned long long>(gTurnip.space.pagedSpace().counters.blocks));
    return kIOReturnSuccess;
}

extern "C" IOReturn muyu_gpu_turnip_start(const MuyuGpuTurnipHwOps *ops)
{
    if (!gTurnip.prepared || !ops || !ops->ring)
        return kIOReturnBadArgument;
    if (gTurnip.started)
        return kIOReturnBusy;

    gTurnip.hw = *ops;
    gTurnip.power_gate.init(ops->ifpc_enabled && ops->ifpc_enabled(ops->cookie));
    gTurnip.svc_lock = IOLockAlloc();
    gTurnip.hfi_lock = IOLockAlloc();
    gTurnip.retire_call = a830CallAllocate(retireCallBody, nullptr);
    gTurnip.preempt_poll_call = a830CallAllocate(preemptPollCallBody, nullptr);
    if (!gTurnip.svc_lock || !gTurnip.hfi_lock || !gTurnip.retire_call || !gTurnip.preempt_poll_call)
        return kIOReturnNoMemory;

    /* Run data coherence + SMMU walk coherence probes directly through GpuSpace. */
    const bool io_coherent = runCoherenceProbe();
    const bool walk_coherent = runWalkProbe(io_coherent);
    const bool turnip_coherent = parseArg("muyu-gpu-turnip-coherent", 1u) != 0u;
    /* Default 1 when runCoherenceProbe() passes (muyu-gpu-surface-coherent=0 overrides back to cache sweeps). */
    unsigned surf_coh_arg = 1u;
    const bool has_surf_arg = PE_parse_boot_argn("muyu-gpu-surface-coherent", &surf_coh_arg, sizeof surf_coh_arg);
    const bool surface_coherent = muyuGpuTurnipDefaultSurfaceCoherent(io_coherent, has_surf_arg, surf_coh_arg) != 0u;
    /* Gate MAIR0 AttrIndx=2 (0xf4 Outer-WB-RWA, Inner-NC, SH=2) for WC BOs & WC IOSurfaces behind
     * muyu-gpu-wc-llcc (strict opt-in default 0; requires SCID 9 active + muyu-gpu-wc-llcc=1). */
    const bool scid9_ok = muyu_gpu_llcc_scid9_ok ? muyu_gpu_llcc_scid9_ok() : false;
    unsigned wc_llcc_arg = 0u;
    const bool has_wc_llcc_arg = PE_parse_boot_argn("muyu-gpu-wc-llcc", &wc_llcc_arg, sizeof wc_llcc_arg);
    const bool wc_llcc = muyuGpuTurnipDefaultWcLlcc(scid9_ok, has_wc_llcc_arg, wc_llcc_arg);
    gTurnip.space.setWcLlcc(wc_llcc);

    gTurnip.space.setPower({nullptr, spacePowerBegin, spacePowerEnd, spacePowerStill});

    MuyuGpuTurnipInfoParams params{};
    params.io_coherent = io_coherent;
    params.turnip_coherent = turnip_coherent;
    params.surface_coherent = surface_coherent;
    params.ram_bytes = ops->ram_bytes ? ops->ram_bytes(ops->cookie) : 0ull;
    params.mem_cap_mib = parseArg("muyu-gpu-mem-cap-mib", 0u);
    params.ws_reserve_mib = parseArg("muyu-gpu-mem-ws-reserve-mib", 0u);

    unsigned pt_2m_arg = 1u;
    const bool has_pt_2m_arg = PE_parse_boot_argn("muyu-gpu-pt-2m", &pt_2m_arg, sizeof pt_2m_arg);
    const bool pt_2m_enabled = muyuGpuDefaultPt2m(has_pt_2m_arg, pt_2m_arg);
    const uint64_t pt_2m_budget = muyuGpuDefaultHuge2mBudgetBytes(params.ram_bytes);
    GpuMemory::configureHuge2m(pt_2m_enabled, pt_2m_budget, nowUs);

    uint64_t render_reserve = 0;
    const GpuInfo info = muyuGpuBuildA735Info(params, &render_reserve);

    GpuDeviceConfig dev_cfg{};
    dev_cfg.ring = ops->ring;
    dev_cfg.space = &gTurnip.space;
    dev_cfg.info = info;
    dev_cfg.output_bits = gTurnip.output_bits;
    dev_cfg.render_reserve = render_reserve;
    dev_cfg.surface_coherent = surface_coherent;
    dev_cfg.services = {
        nullptr, svcAcquire, svcRelease, svcAwake, svcPlaced, svcPolled, svcRingFailed, svcLog,
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr
    };

    if (gTurnip.preempt_prepared && ops->ring1 && ops->ring->preemption() && ops->ring1->preemption()) {
        MuyuGpuTurnipRingsConfig rcfg{};
        rcfg.ring[MuyuGpuTurnipRings::High] = ops->ring;
        rcfg.ring[MuyuGpuTurnipRings::Low] = ops->ring1;
        rcfg.io = ops->preempt_io;
        rcfg.pages.record[0] = kTurnipKbufIovas[5];
        rcfg.pages.record[1] = kTurnipKbufIovas[6];
        rcfg.pages.smmu_info[0] = kTurnipKbufIovas[7];
        rcfg.pages.smmu_info[1] = kTurnipKbufIovas[8];
        rcfg.pages.record_cpu[0] = static_cast<uint8_t *>(gTurnip.kbuf_mem[5].mapping());
        rcfg.pages.record_cpu[1] = static_cast<uint8_t *>(gTurnip.kbuf_mem[6].mapping());
        rcfg.pages.smmu_cpu[0] = static_cast<uint8_t *>(gTurnip.kbuf_mem[7].mapping());
        rcfg.pages.smmu_cpu[1] = static_cast<uint8_t *>(gTurnip.kbuf_mem[8].mapping());
        rcfg.ttbr0 = gTurnip.space.rootPhysical() | (uint64_t(kTurnipAsid) << 48);
        rcfg.asid = kTurnipAsid;
        rcfg.now_us = ops->now_us;
        rcfg.clock_cookie = ops->cookie;
        rcfg.schedule_poll = schedulePreemptPoll;
        rcfg.poll_cookie = nullptr;
        rcfg.cancel_poll = cancelPreemptPoll;
        unsigned switch_ms = parseArg("muyu-gpu-turnip-switch-ms", MuyuGpuTurnipRings::SwitchTimeoutUs / 1000u);
        if (switch_ms < 500u) switch_ms = 500u;
        if (switch_ms > 10000u) switch_ms = 10000u;
        rcfg.switch_timeout_us = switch_ms * 1000u;
        rcfg.low_turn_us = MuyuGpuTurnipRings::clampTurnUs(
            parseArg("muyu-gpu-low-turn-us", uint32_t(MuyuGpuTurnipRings::TurnNs / 1000ull)));
        rcfg.low_patience_ms = MuyuGpuTurnipRings::clampPatienceMs(
            parseArg("muyu-gpu-low-patience-ms", uint32_t(MuyuGpuTurnipRings::PatienceNs / 1000000ull)));
        const IOReturn pst = gTurnip.rings.init(rcfg);
        if (pst == kIOReturnSuccess) {
            __atomic_store_n(&gTurnip.preempt_active, true, __ATOMIC_RELEASE);
            dev_cfg.low_ring = ops->ring1;
            dev_cfg.preempt = gTurnip.rings.ops();
        } else {
            IOLog("MuyuGpu[turnip]: dual-ring preempt init failed (%#x), falling back to single ring\n", unsigned(pst));
        }
    }

    uint64_t gpu_t = 0, cpu_t = 0;
    const IOReturn pair_st = pairClocks(&gpu_t, &cpu_t);
    if (pair_st != kIOReturnSuccess) {
        IOLog("MuyuGpu[turnip]: clock pairing failed (%#x)\n", unsigned(pair_st));
        return pair_st;
    }

    const IOReturn pub_st = GpuPublish(&gTurnip.device, dev_cfg);
    if (pub_st != kIOReturnSuccess) {
        IOLog("MuyuGpu[turnip]: GpuPublish failed (%#x)\n", unsigned(pub_st));
        return pub_st;
    }
    gTurnip.device.setClock(gpu_t, cpu_t);
    __atomic_store_n(&gTurnip.started, true, __ATOMIC_RELEASE);

    const bool hfi_async = parseArg("muyu-gpu-hfi-async", 1u) != 0u;
    if (hfi_async) {
        IOLockLock(gTurnip.hfi_lock);
        gTurnip.hfi_stopping = false;
        gTurnip.hfi_thread_alive = true;
        gTurnip.hfi_async_enabled = true;
        IOLockUnlock(gTurnip.hfi_lock);
        thread_t hfi_thread = nullptr;
        if (kernel_thread_start(turnipHfiThread, nullptr, &hfi_thread) == KERN_SUCCESS) {
            thread_deallocate(hfi_thread);
        } else {
            IOLockLock(gTurnip.hfi_lock);
            gTurnip.hfi_thread_alive = false;
            gTurnip.hfi_async_enabled = false;
            IOLockUnlock(gTurnip.hfi_lock);
            IOLog("MuyuGpu[turnip]: warning: async HFI thread failed to start, using sync voting\n");
        }
    }

    thread_t svc_thread = nullptr;
    if (kernel_thread_start(turnipServiceThread, nullptr, &svc_thread) == KERN_SUCCESS)
        thread_deallocate(svc_thread);
    else
        IOLog("MuyuGpu[turnip]: warning: service thread failed to start\n");

    IOLog("MuyuGpu[turnip]: published A735 chip=%#x flags=%#x cores=%u gmem=%#x hbb=%u ubwc=%u/%u/%u "
          "budget=%lluMiB reserve=%lluMiB pt2m=%u(%lluMiB) io_coh=%u walk_coh=%u surf_coh=%u wc_llcc=%u preempt=%u "
          "burst_wake=%u hfi_async=%u low_turn=%uus low_patience=%ums\n",
          info.chip_id, info.flags, info.cores, info.gmem_bytes, info.highest_bank_bit,
          info.ubwc_version, info.ubwc_swizzle, info.macrotile_mode,
          static_cast<unsigned long long>(info.budget_bytes >> 20),
          static_cast<unsigned long long>(render_reserve >> 20),
          pt_2m_enabled ? 1u : 0u,
          static_cast<unsigned long long>(pt_2m_budget >> 20),
          io_coherent ? 1u : 0u, walk_coherent ? 1u : 0u, surface_coherent ? 1u : 0u, wc_llcc ? 1u : 0u,
          gTurnip.preempt_active ? 1u : 0u,
          burstWakeEnabled() ? 1u : 0u, gTurnip.hfi_async_enabled ? 1u : 0u,
          uint32_t(gTurnip.rings.turnNs() / 1000ull),
          uint32_t(gTurnip.rings.patienceNs() / 1000000ull));
    return kIOReturnSuccess;
}

extern "C" void muyu_gpu_turnip_irq(void)
{
    if (!gTurnip.started)
        return;
    gTurnip.device.completed();
    if (gTurnip.retire_call)
        a830CallEnter(gTurnip.retire_call);
}

extern "C" void muyu_gpu_turnip_preempt_irq(void)
{
    if (!gTurnip.started || !gTurnip.preempt_active || gTurnip.power_gate.suspended())
        return;
    gTurnip.device.preemptCompleted();
}

extern "C" void muyu_gpu_turnip_fault_diag(MuyuGpuTurnipFaultDiag *out)
{
    if (!out)
        return;
    *out = {};
    if (!gTurnip.prepared)
        return;
    out->preempt_active = gTurnip.preempt_active ? 1u : 0u;
    if (gTurnip.preempt_active) {
        gTurnip.rings.faultSnapshot(&out->ring, &out->in_flight,
                                    &out->preempt_sw, &out->preempt_ok, &out->preempt_to);
    }
    NativeAdrenoRing *const active_ring =
        (out->preempt_active && out->ring == MuyuGpuTurnipRings::Low && gTurnip.hw.ring1)
            ? gTurnip.hw.ring1
            : gTurnip.hw.ring;
    out->ctx = active_ring ? active_ring->context() : 0u;
    if (gTurnip.hw.ring1) {
        const volatile uint32_t *const m1 = gTurnip.hw.ring1->memptrs();
        out->r1_rptr = m1 ? __atomic_load_n(const_cast<const uint32_t *>(&m1[0]), __ATOMIC_ACQUIRE) : 0u;
        out->r1_wptr = gTurnip.hw.ring1->writePointer();
        out->r1_fence = m1 ? __atomic_load_n(const_cast<const uint32_t *>(&m1[1]), __ATOMIC_ACQUIRE) : 0u;
    }
    out->ttbr0 = readCb0Ttbr0();
}

extern "C" void muyu_gpu_turnip_preempt_stats(MuyuGpuTurnipPreemptStats *out)
{
    if (!out)
        return;
    *out = {};
    if (!__atomic_load_n(&gTurnip.started, __ATOMIC_ACQUIRE))
        return;
    out->turnip_active = 1u;
    if (!__atomic_load_n(&gTurnip.preempt_active, __ATOMIC_ACQUIRE))
        return;
    MuyuGpuTurnipRingsSnapshot snap{};
    gTurnip.rings.statsSnapshot(&snap);
    out->preempt_active = snap.active;
    out->ring = snap.ring;
    out->in_flight = snap.in_flight;
    out->preempt_sw = snap.switches;
    out->ok = snap.completed;
    out->hi = snap.high_preempts;
    out->ulow = snap.uncontested_low;
    out->clow = snap.contested_low;
    out->nudge = snap.nudges;
    out->to = snap.timeouts;
    out->fail = snap.trigger_failures;
}

extern "C" int muyu_gpu_turnip_preempt_stats_string(char *buf, size_t size)
{
    if (!buf || !size)
        return -1;
    MuyuGpuTurnipPreemptStats st{};
    muyu_gpu_turnip_preempt_stats(&st);
    return static_cast<int>(muyuGpuTurnipFormatPreemptStats(st, buf, size));
}

extern "C" size_t muyu_gpu_turnip_describe_append_preempt(char *buf, size_t used, size_t capacity)
{
    MuyuGpuTurnipPreemptStats st{};
    muyu_gpu_turnip_preempt_stats(&st);
    return muyuGpuTurnipAppendDescribePreempt(buf, used, capacity, st);
}

extern "C" void muyu_gpu_turnip_pin_stats(MuyuGpuTurnipPinStats *out)
{
    if (!out)
        return;
    *out = {};
    if (!__atomic_load_n(&gTurnip.started, __ATOMIC_ACQUIRE))
        return;
    out->turnip_active = 1u;
    GpuPinStatsSnapshot snap{};
    gTurnip.device.pinStats(&snap);
    out->new_surface_id = snap.new_surface_id;
    out->repin_same_id = snap.repin_same_id;
    out->repin_same_ptr = snap.repin_same_ptr;
    out->pin_failures = snap.pin_failures;
    out->lock_wait_us = snap.lock_wait.total_us;
    out->lock_wait_count = snap.lock_wait.count;
    out->lock_wait_1_5ms = snap.lock_wait.ms1_5;
    out->lock_wait_5ms = snap.lock_wait.ms5_plus;
    out->lock_wait_max_us = snap.lock_wait.max_us;
    out->prepare_us = snap.prepare.total_us;
    out->prepare_count = snap.prepare.count;
    out->prepare_1_5ms = snap.prepare.ms1_5;
    out->prepare_5ms = snap.prepare.ms5_plus;
    out->prepare_max_us = snap.prepare.max_us;
    out->segments_us = snap.segments.total_us;
    out->segments_count = snap.segments.count;
    out->segments_1_5ms = snap.segments.ms1_5;
    out->segments_5ms = snap.segments.ms5_plus;
    out->segments_max_us = snap.segments.max_us;
    out->map_us = snap.map.total_us;
    out->map_count = snap.map.count;
    out->map_1_5ms = snap.map.ms1_5;
    out->map_5ms = snap.map.ms5_plus;
    out->map_max_us = snap.map.max_us;
    out->pages_4k = snap.pages_4k;
    out->blocks_64k = snap.blocks_64k;
    out->blocks_2m = snap.blocks_2m;
}

extern "C" int muyu_gpu_turnip_pin_stats_string(char *buf, size_t size)
{
    if (!buf || !size)
        return -1;
    MuyuGpuTurnipPinStats st{};
    muyu_gpu_turnip_pin_stats(&st);
    return static_cast<int>(muyuGpuTurnipFormatPinStats(st, buf, size));
}

extern "C" uint32_t muyu_gpu_turnip_last_submitted(void)
{
    uint32_t seq = gTurnip.started ? gTurnip.device.lastSubmitted() : 0u;
    auto takeMax = [&](const NativeAdrenoRing *r) {
        if (!r) return;
        const uint32_t rs = r->lastSubmitted();
        if (rs && (!seq || int32_t(rs - seq) > 0))
            seq = rs;
    };
    takeMax(gTurnip.hw.ring);
    takeMax(gTurnip.hw.ring1);
    return seq;
}

extern "C" bool muyu_gpu_turnip_wc_llcc_active(void)
{
    return gTurnip.prepared && gTurnip.space.wcLlcc();
}

extern "C" void muyu_gpu_turnip_note_input(void)
{
    if (!gTurnip.started || !gTurnip.dcvs.touchBoostEnabled())
        return;
    gTurnip.dcvs.noteInput();
    wakeServiceThread();
}

extern "C" void muyu_gpu_turnip_note_deadline(uint32_t fence, uint64_t deadline_abs, uint32_t flags)
{
    (void)flags;
    if (!gTurnip.started || !deadline_abs || !gTurnip.dcvs.deadlineBoostEnabled())
        return;
    gTurnip.device.completed();
    uint32_t target_fence = fence;
    if (!target_fence && gTurnip.device.running())
        target_fence = gTurnip.device.lastSubmitted();
    if (!target_fence)
        return;
    const uint32_t retired = gTurnip.device.seenFence();
    if (int32_t(retired - target_fence) >= 0)
        return;
    const uint64_t deadline_ns = a830AbsToNs(deadline_abs);
    if (gTurnip.dcvs.noteDeadline(target_fence, deadline_ns, nowNs()))
        wakeServiceThread();
}

extern "C" void muyu_gpu_turnip_set_ceiling_slot(unsigned slot, unsigned max_level)
{
    /* Record early thermal/LPM/user ceilings even before gTurnip.started so dcvs.init() never drops them. */
    const uint8_t clamped = uint8_t(max_level > 11u ? 11u : max_level);
    const uint32_t prev = gTurnip.dcvs.ceilingSlot(slot);
    gTurnip.dcvs.setCeilingSlot(slot, clamped);
    if (__atomic_load_n(&gTurnip.started, __ATOMIC_ACQUIRE) &&
        (clamped != prev || (clamped >= 1u && gTurnip.dcvs.publishedLevel() > clamped)))
        wakeServiceThread();
}

extern "C" void muyu_gpu_turnip_set_cpu_thermal_stage(uint32_t stage)
{
    const uint32_t clamped = stage <= 3u ? stage : 3u;
    const uint32_t prev = gTurnip.dcvs.cpuThermalStage();
    gTurnip.dcvs.setCpuThermalStage(clamped);
    if (clamped != prev && __atomic_load_n(&gTurnip.started, __ATOMIC_ACQUIRE))
        wakeServiceThread();
}

extern "C" uint64_t muyu_gpu_turnip_frame_dcvs_hits(void)
{
    return gTurnip.started ? (gTurnip.dcvs.frameHits() + gTurnip.dcvs.deadlineBoosts()) : 0ull;
}

extern "C" uint64_t muyu_gpu_turnip_submits(void)
{
    return __atomic_load_n(&gTurnip.submit_count, __ATOMIC_RELAXED);
}

extern "C" int muyu_gpu_frame_wait(GpuFrame *frame)
{
    if (!muyu_gpu_turnip_enabled())
        return kIOReturnUnsupported;
    if (!frame)
        return kIOReturnBadArgument;
    GpuDevice *device = GpuPublished();
    if (!device)
        return kIOReturnNotReady;
    GpuRun run{};
    if (frame->wanted && gTurnip.started) {
        device->completed();
        if (device->running()) {
            const uint32_t target_fence = device->lastSubmitted();
            const uint32_t retired = device->seenFence();
            if (target_fence && int32_t(retired - target_fence) < 0)
                muyu_gpu_turnip_note_deadline(target_fence, frame->wanted, 0u);
        }
    }
    IOReturn status = kIOReturnSuccess;
    for (const void *surface : frame->surfaces) {
        if (surface && status == kIOReturnSuccess)
            status = device->waitSurface(surface, frame->deadline, &run);
    }
    frame->fence = run.seq;
    frame->done = run.done;
    if (status == kIOReturnSuccess && frame->wanted && run.done) {
        const uint64_t since_ns = a830AbsToNs(run.since);
        const uint64_t done_ns = a830AbsToNs(run.done);
        const uint64_t due_ns = a830AbsToNs(frame->wanted);
        const uint64_t period_ns = a830AbsToNs(frame->period);
        const bool wake = gTurnip.dcvs.noteFrame(since_ns, done_ns, due_ns, period_ns);
        if (done_ns > since_ns && due_ns > since_ns) {
            const uint32_t ran_mhz = MuyuGpuTurnipDcvs::khzOf(gTurnip.dcvs.level()) / 1000u;
            MUYU_GPU_TRACE(kMuyuTraceGpuFrame, ran_mhz,
                           uint32_t((done_ns - since_ns) / 1000ull),
                           uint32_t((due_ns - since_ns) / 1000ull));
        }
        if (wake)
            wakeServiceThread();
    }
    return status == kIOReturnAborted ? kIOReturnNotResponding : status;
}

extern "C" int sm8750_gpu_frame_wait(GpuFrame *frame)
{
    return muyu_gpu_frame_wait(frame);
}

/* ---- s2idle / IOPM suspend-resume hooks ---- */

extern "C" void muyu_gpu_turnip_pm_set_paused(bool paused)
{
    if (!gTurnip.started)
        return;
    if (paused) {
        gTurnip.power_gate.setSuspended(true);
        gTurnip.device.halt(true);
        for (unsigned i = 0; i < 5000u &&
             (gTurnip.power_gate.ringUsers() ||
              __atomic_load_n(&gTurnip.smmu_users, __ATOMIC_ACQUIRE)); ++i)
            IODelay(10);
    } else {
        /* When IFPC is enabled, suspend/cold-restart dropped OOB_GPU_SET/OOB_PERF so GX may
         * already be collapsed; reset power_gate to GxCollapsed so the next submit re-wakes GX. */
        const bool ifpc = gTurnip.hw.ifpc_enabled && gTurnip.hw.ifpc_enabled(gTurnip.hw.cookie);
        if (ifpc)
            gTurnip.power_gate.setGxStateForTest(MuyuGpuTurnipPowerGate::GxCollapsed);
        gTurnip.power_gate.setSuspended(false);
        gTurnip.space.settle();
        gTurnip.device.halt(false);
        gTurnip.device.retired();
        wakeServiceThread();
    }
}

extern "C" bool muyu_gpu_turnip_is_suspended(void)
{
    return gTurnip.started && gTurnip.power_gate.suspended();
}

extern "C" int muyu_gpu_turnip_pm_drain(uint32_t timeout_us, bool *poisoned_out)
{
    if (poisoned_out) *poisoned_out = false;
    if (!gTurnip.started)
        return 0;
    if (gTurnip.device.lost() || gTurnip.space.dead()) {
        if (poisoned_out) *poisoned_out = true;
        return -1;
    }
    const uint64_t start = nowNs();
    const uint64_t limit = uint64_t(timeout_us) * 1000ull;
    while (gTurnip.device.running() || (gTurnip.preempt_active && gTurnip.rings.inFlight())) {
        gTurnip.device.completed();
        if (gTurnip.preempt_active) {
            /* Submissions & timers are paused and power_gate.suspended() blocks GpuDevice::drive()
             * and preemptCompleted(), so drainTurn() has exclusive access to gTurnip.rings to
             * complete any in-flight switch (releasing GMU_PWR_COL_PREEMPT_KEEPALIVE), nudge
             * idle-stuck SQE, and switch to the remaining busy ring so both lanes drain cleanly. */
            const IOReturn pst = gTurnip.rings.drainTurn();
            if (pst != kIOReturnSuccess) {
                IOLog("MuyuGpu[turnip]: pm drain preempt step failed (%#x), aborting suspend for recovery\n",
                      unsigned(pst));
                __atomic_store_n(&gTurnip.ring_failed, 1u, __ATOMIC_RELEASE);
                return -2;
            }
        }
        if (!gTurnip.device.running() && (!gTurnip.preempt_active || !gTurnip.rings.inFlight()))
            break;
        if (gTurnip.device.lost() || gTurnip.space.dead()) {
            if (poisoned_out) *poisoned_out = true;
            return -1;
        }
        const uint64_t elapsed = nowNs() - start;
        if (elapsed >= limit)
            return -2;
        /* Brief 1 ms busy-spin for fast frames, then sleep 1 ms (thread context, no spinlocks held). */
        if (elapsed < 1000000ull)
            IODelay(100);
        else
            IOSleep(1); /* no-poll-exempt: bounded s2idle suspend drain wait after 1 ms spin */
    }
    gTurnip.device.retired();
    return 0;
}

extern "C" bool muyu_gpu_turnip_pm_is_poisoned(void)
{
    return gTurnip.started && (gTurnip.device.lost() || gTurnip.space.dead());
}

extern "C" void muyu_gpu_turnip_lose(void)
{
    if (!gTurnip.started)
        return;
    if (!gTurnip.device.lost())
        gTurnip.device.lose();
}

extern "C" uint32_t muyu_gpu_turnip_pm_pending_count(void)
{
    return (gTurnip.started && gTurnip.device.running()) ? 1u : 0u;
}

extern "C" void muyu_gpu_turnip_pm_set_timers_paused(bool paused)
{
    __atomic_store_n(&gTurnip.timers_paused, paused ? 1u : 0u, __ATOMIC_RELEASE);
    if (paused) {
        hfiPause(/*for_recovery=*/false);
        if (gTurnip.preempt_poll_call)
            (void)a830CallCancel(gTurnip.preempt_poll_call);
    } else {
        __atomic_store_n(&gTurnip.dcvs_needs_resync, 1u, __ATOMIC_RELEASE);
        hfiResume(/*for_recovery=*/false);
        wakeServiceThread();
    }
}

extern "C" bool muyu_gpu_turnip_pm_wait_timers_idle(uint32_t timeout_us)
{
    const uint64_t start = nowNs();
    const uint64_t limit = uint64_t(timeout_us) * 1000ull;
    while (__atomic_load_n(&gTurnip.timer_in_tick, __ATOMIC_ACQUIRE) != 0u) {
        if ((nowNs() - start) >= limit)
            return false;
        IODelay(100);
    }
    if (!hfiWaitIdle(start, limit))
        return false;
    /* Service thread and HFI worker are now paused and drained (timer_in_tick == 0):
     * safe to release any active host DDR/LLCC bus vote without racing dcvs.step(). */
    if (muyu_gpu_host_bus_vote && gTurnip.dcvs.hostBusBoostActive()) {
        (void)muyu_gpu_host_bus_vote(false, 0ull, 0ull, false);
        gTurnip.dcvs.resetHostBusBoost();
    }
    return true;
}

extern "C" IOReturn muyu_gpu_turnip_reprogram_smmu_after_collapse(void)
{
    if (!gTurnip.prepared)
        return kIOReturnNotReady;
    if (smmuVerify(nullptr, kTurnipBank) == kIOReturnSuccess)
        return kIOReturnSuccess;

    /* Save prior stream_state before clearing for ArmSmmu4KAttachStreams(): it refuses any state
     * with attempted/attached/poisoned set (ArmSmmu4KBusy), which caused deterministic err=15 fs=10
     * cold-restart failures on Turnip after CX collapse. */
    const ArmSmmu4KStreamState saved_stream = gTurnip.stream_state;
    const uint64_t saved_cb_off = gTurnip.cb_prog.context_offset;

    /* Restore global sCR0 if CX collapse wiped it, clear sGFSR, fault slot 0, and reprogram CB0 + SID 0. */
    constexpr uint32_t kScr0PolicyMask = 0x407u;
    constexpr uint32_t kScr0PolicyValue = 0x406u;
    constexpr uint32_t kScr0ExidsBit = 8u;
    constexpr uint32_t kId0ExidsBit = 1u << 8;
    uint32_t id0 = 0, scr0 = 0, gfsr = 0;
    if (gTurnip.smmu_io.read32(gTurnip.smmu_io.cookie, 0x20u, &id0) ||
        gTurnip.smmu_io.read32(gTurnip.smmu_io.cookie, 0x0u, &scr0) ||
        gTurnip.smmu_io.read32(gTurnip.smmu_io.cookie, 0x48u, &gfsr))
        return kIOReturnIOError;
    const bool exids_now = (id0 & kId0ExidsBit) != 0u;
    const bool scr0_ok = ((scr0 & kScr0PolicyMask) == kScr0PolicyValue) &&
                         (((scr0 & kScr0ExidsBit) != 0u) == exids_now);
    if (!scr0_ok && saved_stream.scr0) {
        (void)gTurnip.smmu_io.write32(gTurnip.smmu_io.cookie, 0x0u, saved_stream.scr0);
        (void)gTurnip.smmu_io.barrier(gTurnip.smmu_io.cookie);
    }
    if (gfsr) {
        (void)gTurnip.smmu_io.write32(gTurnip.smmu_io.cookie, 0x48u, gfsr);
        (void)gTurnip.smmu_io.barrier(gTurnip.smmu_io.cookie);
    }
    (void)smmuFault(nullptr, kTurnipBank);

    /* Ensure SCTLR.M is clear before ArmSmmu4KProgramDisabledContext. */
    if (saved_cb_off) {
        (void)gTurnip.smmu_io.write32(gTurnip.smmu_io.cookie, size_t(saved_cb_off), 0u);
        (void)gTurnip.smmu_io.barrier(gTurnip.smmu_io.cookie);
    }

    const ArmSmmu4KStatus pst = ArmSmmu4KProgramDisabledContext(&gTurnip.smmu_io, kTurnipBank, &gTurnip.cb_cfg, 1000u, &gTurnip.cb_prog);
    if (pst != ArmSmmu4KSuccess) {
        IOLog("MuyuGpu[turnip]: SMMU CB0 program failed after collapse st=%u ph=%u scr0=%#x gfsr=%#x\n",
              unsigned(pst), gTurnip.cb_prog.phase, scr0, gfsr);
        return kIOReturnIOError;
    }
    gTurnip.stream_state = {};
    const ArmSmmu4KStatus ast = ArmSmmu4KAttachStreams(&gTurnip.smmu_io, &gTurnip.stream_state, &gTurnip.stream0, 1u,
                                                       kTurnipBank, &gTurnip.cb_cfg, &gTurnip.stream_res);
    if (ast != ArmSmmu4KSuccess) {
        gTurnip.stream_state = saved_stream;
        IOLog("MuyuGpu[turnip]: SMMU CB0 stream attach failed after collapse st=%u ph=%u scr0=%#x gfsr=%#x\n",
              unsigned(ast), gTurnip.stream_res.phase, scr0, gfsr);
        return kIOReturnIOError;
    }
    return kIOReturnSuccess;
}

extern "C" IOReturn muyu_gpu_turnip_after_cold_restart(void)
{
    if (!gTurnip.started)
        return kIOReturnSuccess;
    if (gTurnip.preempt_active) {
        const uint32_t completed = muyu_gpu_turnip_last_submitted();
        const MuyuGpuTurnipRingsStats ps = gTurnip.rings.stats();
        const IOReturn prst = gTurnip.rings.restart(completed);
        IOLog("MuyuGpu[turnip]: cold-restart preempt reset st=%#x (sw=%u ok=%u hi=%u ulow=%u clow=%u nudge=%u to=%u fail=%u)\n",
              unsigned(prst), ps.switches, ps.completed, ps.high_preempts, ps.uncontested_low,
              ps.contested_low, ps.nudges, ps.timeouts, ps.trigger_failures);
        if (prst != kIOReturnSuccess)
            return prst;
    }
    gTurnip.space.settle();
    uint64_t gpu_t = 0, cpu_t = 0;
    if (pairClocks(&gpu_t, &cpu_t) == kIOReturnSuccess) {
        gTurnip.device.setClock(gpu_t, cpu_t);
    } else if (gTurnip.preempt_active) {
        const IOReturn prst = gTurnip.rings.primeLoadedRing(10000u);
        if (prst != kIOReturnSuccess) {
            IOLog("MuyuGpu[turnip]: cold-restart Ring 0 preempt prime failed (%#x)\n", unsigned(prst));
            return prst;
        }
    }
    __atomic_store_n(&gTurnip.dcvs_needs_resync, 1u, __ATOMIC_RELEASE);
    return kIOReturnSuccess;
}
