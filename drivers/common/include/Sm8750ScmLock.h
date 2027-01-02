// SPDX-License-Identifier: BSD-2-Clause-Patent
// The kernel-wide secure-call lock: one owner of the secure world's yielding SiP calls (SCM over SMC) at a time, across every native
// kext that makes them (PianoA830: GPU_INIT_REGS, the SMMU aperture, PAS 13 for the ZAP shader, SET_REMOTE_STATE; PianoPower: PAS 36
// and 1 for the DSP, PAS shutdown; PianoVideo from its level 3: PAS 9 and MP_VIDEO_VAR). is the reference. Include
// it as <Sm8750ScmLock.h> (tooling/k27/build-native-kext.py puts package/include on every kext's include path).
//
// Why: each kext's Sm8750Scm serialises only its own calls (its ops->lock), so two kexts could be in the secure world at once, and
// a PAS load is several calls that belong together (init_image -> mem_setup -> the segments -> auth_and_reset). Linux holds one
// global lock per call (qcom_scm's), and the K90 port never let two secure calls overlap; on piano an overlap of this kind is the
// leading suspect of the whole-system stall of
//
// The word: `sm8750_scm_owner`, one 32-bit word in PianoA830 (board/PianoA830.cpp defines it, as PianoA830 owns the DRV-2 word
// sm8750_rpmh_drv2_owner of adreno830/platform/sm8750/Sm8750Rpmh.h). PianoA830 links before every other user (configs/
// k27-native-kexts.txt), and each user's descriptor names com.unixnu.driver.PianoA830 as a library, so the KC linker resolves every
// import to that single copy. 0 = free; any other value = the holding kext's tag (below).
//
// The protocol (this file implements it; nothing else writes the word):
//   take:  compare-exchange 0 -> tag. A kext already holding it (a sequence of its own, or another of its threads in a call) only
//          counts one more holder: the count lives in the kext and is changed under the kext's own hold mutex, which is held while
//          waiting, so a kext's threads queue behind its first waiter. Waiting sleeps 1 ms per try (callers are in thread context;
//          the SCM yielding calls already sleep), reports the holder at the first wait and every second, and is bounded: after
//          bound_ms (default 30 s) the waiter takes the word over (counted, reported). A holder past 30 s is either stuck in the
//          secure world (then the Gunyah watchdog resets the board soon anyway) or a leaked lock; taking over keeps the system going
//          and never turns a wait into a new failure path for the caller.
//   give:  the last holder of the kext compare-exchanges tag -> 0; finding another tag there (taken over) is counted, not undone.
//   held:  while a kernel holder has the word, idle CPUs stay in WFI (piano_cpuidle_latency_hold(1)). Both CPUs that never came back
//          from their first PSCI suspend entered it during DSP authentication; keeping idle CPUs in WFI prevents that race across
//          every driver making secure calls.
//   use:   the kext's Sm8750Scm ops->lock/unlock take and give it around every yielding request (after / before the kext's own SCM
//          mutex: lock order SCM mutex -> hold mutex), and a multi-call sequence takes it once around the whole sequence (the calls
//          inside then only count). Fast calls (GET_WQ_CTX in the wait-queue interrupt) take nothing, as before.
#ifndef SM8750_SCM_LOCK_H
#define SM8750_SCM_LOCK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    Sm8750ScmTagA830 = 0x41383330u,    // "A830"
    Sm8750ScmTagPower = 0x504f5752u,   // "POWR"
    Sm8750ScmTagVideo = 0x56494445u,   // "VIDE"
    Sm8750ScmLockDefaultBoundMs = 30000,
    Sm8750ScmLockReportMs = 1000,
};
// take()'s answers.
enum { Sm8750ScmLockOk = 0, Sm8750ScmLockTakenOver = 1, Sm8750ScmLockArgument = -22 };
// What the report hook is told (with the other tag and the wait so far).
enum { Sm8750ScmLockWaiting = 1, Sm8750ScmLockStillWaiting = 2, Sm8750ScmLockGot = 3, Sm8750ScmLockTookOver = 4, Sm8750ScmLockLost = 5,
       Sm8750ScmLockUnbalanced = 6 };

typedef struct Sm8750ScmLockOps {
    void *context;
    void (*sleep_ms)(void *context, uint32_t ms);   // blocks (thread context)
    void (*mutex_lock)(void *context);               // the kext's hold mutex (not its SCM request mutex)
    void (*mutex_unlock)(void *context);
    // Optional: the kext's first hold (1) and its last give (0), under the hold mutex.
    void (*held)(void *context, int on);
    // Optional: called with the hold mutex held (keep it short: one log line).
    void (*report)(void *context, uint32_t event, uint32_t other, uint32_t waited_ms);
} Sm8750ScmLockOps;

typedef struct Sm8750ScmLock {
    volatile uint32_t *word;   // &sm8750_scm_owner (host tests: a word of their own)
    uint32_t tag;              // this kext's tag: nonzero, its own
    uint32_t bound_ms;         // 0: Sm8750ScmLockDefaultBoundMs
    const Sm8750ScmLockOps *ops;
    // Under the hold mutex:
    uint32_t holds;            // this kext's current holders (sequences and calls)
    uint32_t takes, contended, taken_over, lost, unbalanced, max_wait_ms;
} Sm8750ScmLock;

static inline uint32_t sm8750_scm_lock_owner(const Sm8750ScmLock *l)
{
    return l && l->word ? __atomic_load_n(l->word, __ATOMIC_ACQUIRE) : 0;
}

static inline void sm8750_scm_lock_report(Sm8750ScmLock *l, uint32_t event, uint32_t other, uint32_t waited)
{
    if (l->ops->report) l->ops->report(l->ops->context, event, other, waited);
}

// Takes the lock for this kext (nested holds of the same kext only count). Never fails for a valid lock: past the bound it takes the
// word over and answers Sm8750ScmLockTakenOver.
static inline int sm8750_scm_lock_take(Sm8750ScmLock *l)
{
    if (!l || !l->word || !l->tag || !l->ops || !l->ops->sleep_ms || !l->ops->mutex_lock || !l->ops->mutex_unlock)
        return Sm8750ScmLockArgument;
    l->ops->mutex_lock(l->ops->context);
    if (l->holds) {
        l->holds++;
        l->ops->mutex_unlock(l->ops->context);
        return Sm8750ScmLockOk;
    }
    const uint32_t bound = l->bound_ms ? l->bound_ms : (uint32_t)Sm8750ScmLockDefaultBoundMs;
    uint32_t waited = 0, other = 0;
    int answer = Sm8750ScmLockOk;
    for (;;) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(l->word, &expected, l->tag, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) break;
        if (expected == l->tag) break;   // ours already (a release that found it taken over, then handed back): keep it
        other = expected;
        if (waited >= bound) {
            // Take it over from whoever holds it now (if that changes under us, try again).
            if (__atomic_compare_exchange_n(l->word, &expected, l->tag, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                l->taken_over++;
                answer = Sm8750ScmLockTakenOver;
                sm8750_scm_lock_report(l, Sm8750ScmLockTookOver, other, waited);
                break;
            }
            continue;
        }
        if (!waited) {
            l->contended++;
            sm8750_scm_lock_report(l, Sm8750ScmLockWaiting, other, 0);
        } else if (waited % Sm8750ScmLockReportMs == 0) {
            sm8750_scm_lock_report(l, Sm8750ScmLockStillWaiting, other, waited);
        }
        l->ops->sleep_ms(l->ops->context, 1);
        waited++;
    }
    if (waited && answer == Sm8750ScmLockOk) sm8750_scm_lock_report(l, Sm8750ScmLockGot, other, waited);
    if (waited > l->max_wait_ms) l->max_wait_ms = waited;
    l->holds = 1;
    l->takes++;
    if (l->ops->held) l->ops->held(l->ops->context, 1);
    l->ops->mutex_unlock(l->ops->context);
    return answer;
}

// Gives one hold back; the kext's last one frees the word.
static inline void sm8750_scm_lock_give(Sm8750ScmLock *l)
{
    if (!l || !l->word || !l->ops || !l->ops->mutex_lock || !l->ops->mutex_unlock) return;
    l->ops->mutex_lock(l->ops->context);
    if (!l->holds) {
        l->unbalanced++;
        sm8750_scm_lock_report(l, Sm8750ScmLockUnbalanced, sm8750_scm_lock_owner(l), 0);
    } else if (!--l->holds) {
        if (l->ops->held) l->ops->held(l->ops->context, 0);
        uint32_t expected = l->tag;
        if (!__atomic_compare_exchange_n(l->word, &expected, 0u, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
            l->lost++;
            sm8750_scm_lock_report(l, Sm8750ScmLockLost, expected, 0);
        }
    }
    l->ops->mutex_unlock(l->ops->context);
}

#ifdef __cplusplus
}
#endif

// ----------------------------------------------------------------------------------------------------- the kernel side (C++ kexts)
// A kext defines SM8750_SCM_LOCK_KERNEL before including this file and declares its lock with SM8750_SCM_KERNEL_LOCK(name, tag,
// "Label"); then sm8750_scm_kernel_take(&name) / sm8750_scm_kernel_give(&name). The hold mutex is an IOLock made on first use; the
// report hook writes one IOLog line per event ("Label: secure-call lock ...").
#if defined(SM8750_SCM_LOCK_KERNEL) && defined(__cplusplus)
#include <IOKit/IOLib.h>
#include <libkern/libkern.h>

extern "C" volatile uint32_t sm8750_scm_owner;   // ARMPlatformStandIn's (drivers/common/smmu/Sm8750SmmuLock.cpp)
extern "C" int piano_cpuidle_latency_hold(uint32_t max_exit_us);
extern "C" void piano_cpuidle_latency_release(int handle);

struct Sm8750ScmKernelLock {
    Sm8750ScmLock lock;
    Sm8750ScmLockOps ops;
    IOLock *mutex;
    const char *label;
    int idle;                  // the latency hold's handle, while held
};

static inline IOLock *sm8750_scm_kernel_mutex(Sm8750ScmKernelLock *k)
{
    IOLock *m = __atomic_load_n(&k->mutex, __ATOMIC_ACQUIRE);
    if (m) return m;
    IOLock *made = IOLockAlloc(), *expected = nullptr;
    if (__atomic_compare_exchange_n(&k->mutex, &expected, made, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return made;
    if (made) IOLockFree(made);
    return expected;
}
static inline void sm8750_scm_kernel_sleep(void *, uint32_t ms) { IOSleep(ms); }
static inline void sm8750_scm_kernel_mutex_lock(void *c) { if (IOLock *m = sm8750_scm_kernel_mutex(static_cast<Sm8750ScmKernelLock *>(c))) IOLockLock(m); }
static inline void sm8750_scm_kernel_mutex_unlock(void *c) {
    if (!c) return;
    if (IOLock *m = __atomic_load_n(&static_cast<Sm8750ScmKernelLock *>(c)->mutex, __ATOMIC_ACQUIRE)) IOLockUnlock(m);
}
static inline void sm8750_scm_kernel_held(void *c, int on)
{
    Sm8750ScmKernelLock *k = static_cast<Sm8750ScmKernelLock *>(c);
    if (on) k->idle = piano_cpuidle_latency_hold(1);
    else {
        piano_cpuidle_latency_release(k->idle);
        k->idle = -1;
    }
}
static inline void sm8750_scm_kernel_report(void *c, uint32_t event, uint32_t other, uint32_t waited)
{
    const Sm8750ScmKernelLock *k = static_cast<const Sm8750ScmKernelLock *>(c);
    const char *what = event == Sm8750ScmLockWaiting ? "held by %#x: waiting (%u ms)"
                     : event == Sm8750ScmLockStillWaiting ? "still held by %#x after %u ms"
                     : event == Sm8750ScmLockGot ? "free again (it was %#x's), taken after %u ms"
                     : event == Sm8750ScmLockTookOver ? "TAKEN OVER from %#x after %u ms (its holder never gave it back)"
                     : event == Sm8750ScmLockLost ? "given back, but %#x had taken it over (%u)"
                     : "given back without a hold (owner %#x, %u)";
    char line[160];
    snprintf(line, sizeof line, what, other, waited);
    IOLog("%s: secure-call lock (sm8750_scm_owner, ours %#x): %s\n", k->label, k->lock.tag, line);
}
#define SM8750_SCM_KERNEL_LOCK(name, tag, label)                                                                                  \
    Sm8750ScmKernelLock name = {{&sm8750_scm_owner, (tag), 0, &name.ops, 0, 0, 0, 0, 0, 0, 0},                                    \
                               {&name, sm8750_scm_kernel_sleep, sm8750_scm_kernel_mutex_lock, sm8750_scm_kernel_mutex_unlock,       \
                                sm8750_scm_kernel_held, sm8750_scm_kernel_report},                                                 \
                               nullptr, (label), -1}
static inline int sm8750_scm_kernel_take(Sm8750ScmKernelLock *k) { return sm8750_scm_lock_take(&k->lock); }
static inline void sm8750_scm_kernel_give(Sm8750ScmKernelLock *k) { sm8750_scm_lock_give(&k->lock); }
#endif

#endif
