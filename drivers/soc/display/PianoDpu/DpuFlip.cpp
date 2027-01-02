// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoDpu B1b in the kernel (piano-dpu=2.2, 6 and 8): DpuFlip.h's Hw (the MDSS/DPU block mapped
// once; the apps SMMU's page 0 and the DPU bank's page, stores only to that bank; the MDSS SPI 83 through ArmCpu with PianoIrq.h's
// storm guard; the table memory; the surfaces' wired pages and their cacheable aliases; level 3's test pattern), the boot arguments,
// the ladder on the survey's thread, the watch while a surface is on the panel, and the "PianoDpuFlip" platform function.
//   piano-dpu-flip=N      1 (default): the boot framebuffer's addresses flushed again, 3 times; 2: + the boot framebuffer 64 rows
//                         lower for 2 s and back; 3: + the DPU's SMMU bank in place (identity + windows), a test pattern through
//                         window 0 for 2 s, the fault status after a minute, the bank back as found; 4: the bank in place and the
//                         flips served to NativeGopDisplay (native-gop-display-flip=1)
//   piano-dpu-irq=0       CTL_FLUSH polled every ~1 ms instead of the vsync interrupt (default 1)
//   piano-dpu-clean=N     0 never clean a surface's rows from the CPU caches, 1 (default) through a cacheable alias when one can be
//                         made, 2 refuse a surface without one
//   piano-dpu-clean-skip=1|2  1 (default): strict WC-only policy (getCacheMode/getMapCacheAttribute + pmap);
//                         2: also allow pmap-verified WC skip when IOSurface metadata is 0. A verified backing gets
//                         one whole-backing clean through the DRAM aperture, plus O(1) 4-page spot-checks per flip.
//   piano-dpu-flush=MASK  the CTL_FLUSH bits of a flip (default 0: the pipes' own bits)
//   piano-dpu-underrun=0  an underrun does not revert (default 1)
//   piano-dpu-latch=MS    the latch timeout (default 50, 10..500)
//   piano-dpu-clean-threads=N  the clean of a flip (the same DC CVAC over the same lines, then DSB) split over N threads, 1..8
//                         (default 1: the flip's thread alone, as before); a band whose thread does not start is cleaned by the flip's;
//                         at piano-dpu-flip=4 also machdep.piano_dpu_clean_threads (root writes 1..8 at run time: one boot compares)
//   piano-dpu-cadence=S   latched-flip intervals, clean and latch wait every S s (10 with piano-dpu-status, otherwise 0: off)
//   piano-dpu-watch=S     the fault/underrun check while a surface is on the panel (default 10, 0 off; nothing wakes while the boot
//                         framebuffer is)
//   machdep.piano_dpu_cursor_enabled=0|1
//                         registered only when level 4 and (piano-dpu-cursor=1 or piano-dpu-cursor-lab=1)
//   machdep.piano_dpu_cursor_{rewrite_ctl,full_clean,copy_qos,pipe,rearm}
//                         lab/experiment controls; registered only when level 4 and piano-dpu-cursor-lab=1
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <MuyuConfig.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <kern/cpu_data.h>
#include <kern/thread.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include <vm/memory_types.h>
#include "DpuFlip.h"
#include "DpuFlipKernel.h"
#include "DpuIdleBandwidth.h"
#include "DpuIrqGate.h"
#include "../common/PianoIrq.h"
#include "../../../common/power/MuyuBusArbiter.h"
#include <Sm8750SmmuLock.h>

extern "C" task_t kernel_task;
extern "C" volatile int32_t piano_dpu_stage;
extern "C" uint64_t gPhysBase, gPhysSize;
extern "C" vm_offset_t phystokv_range(uint64_t pa, vm_size_t *length);
extern "C" boolean_t pmap_valid_page(ppnum_t pn);
extern "C" unsigned pmap_cache_attributes(ppnum_t pn);

#if PIANO_DPU_IOSURFACE_CACHE_MODE
class IOSurface;
uint32_t ioSurfaceCacheMode(const IOSurface *) __asm("__ZNK9IOSurface12getCacheModeEv");
uint32_t ioSurfaceMapCacheAttribute(const IOSurface *) __asm("__ZNK9IOSurface20getMapCacheAttributeEv");
#endif

extern "C" boolean_t pmap_valid_address(uint64_t);
extern "C" int arm_aperture_contains_pa(unsigned long long);
extern "C" IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled);

namespace pianodpu {
namespace smmu {
bool managedPage(uint64_t pa) { return pmap_valid_address(pa); }
uint64_t dramEnd() { return gPhysBase + gPhysSize; }
} // namespace smmu
namespace {

using pianoirq::dsb;
using pianoirq::rd32;
using pianoirq::wr32;   // a store from a general register, never wzr (the trapped SMMU)

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  vlog(fmt, ap);
  va_end(ap);
}

void stage(int32_t value, const char *what)
{
  piano_dpu_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

// The CPU caches over [p, p + n) cleaned to the point of coherency by VA (DC CVAC: what the DPU and the SMMU's walker read is in
// memory; a read-permission operation, so a read-only alias takes it), then DSB.
void cleanRange(const void *p, size_t n)
{
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15), end = reinterpret_cast<uintptr_t>(p) + n;
  for (uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1); a < end; a += line) __asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
  dsb();
}

// piano-dpu-clean-threads: persistent worker pool (up to kMaxCleanWorkers threads) cleaning bands 1..n-1 of a flip's cache range;
// the flip's thread cleans band 0 (and any band whose worker failed to start) and waits for the pending count to reach 0.
// Each band ends with its own DSB on its own CPU (cleanRange) before signalling completion under gCleanLock; the flip's thread issues
// one more DSB before programming the DPU. The bands cover every line exactly once with zero per-flip kernel_thread_start() churn.
constexpr unsigned kMaxCleanThreads = 8;
constexpr unsigned kMaxCleanWorkers = kMaxCleanThreads - 1;
IOLock *gCleanLock = nullptr;
struct CleanWorker {
  const uint8_t *p = nullptr;
  size_t n = 0;
  const uint64_t *ptes = nullptr;
  uint64_t physOffset = 0;
  uint64_t physBytes = 0;
  bool physOk = true;
  uint64_t jobSeq = 0;
  uint64_t doneSeq = 0;
  bool running = false;
  bool busy = false;
  bool stop = false;
};
struct CleanPool {
  CleanWorker workers[kMaxCleanWorkers]{};
  unsigned alive = 0;
  unsigned pending = 0;
  bool shuttingDown = false;
};
CleanPool gCleanPool;

bool cleanPhysicalBand(const uint64_t *ptes, uint64_t offset, uint64_t bytes)
{
  const uint64_t ps = uint64_t(page_size);
  uint32_t lastValidPn = 0;
  bool haveValidPn = false;
  auto checkPage = [&](uint64_t pa) {
    return flip::aperturePageCachedForSize(pa, ps, lastValidPn, haveValidPn,
                                           [](uint64_t p) { return arm_aperture_contains_pa(p) != 0; },
                                           [](uint32_t pn) { return pmap_valid_page(ppnum_t(pn)) != 0; });
  };
  while (bytes) {
    const uint64_t index = offset >> 12, inPage = offset & 4095;
    const uint64_t page = ptes[index] & smmu::kOutMask;
    if (!checkPage(page)) return false;
    vm_size_t run = bytes < 4096 - inPage ? bytes : 4096 - inPage;
    for (unsigned i = 1; i < 64 && run < bytes; ++i) {
      const uint64_t next = ptes[index + i] & smmu::kOutMask;
      if (next != page + uint64_t(i) * 4096 || !checkPage(next)) break;
      run += bytes - run < 4096 ? bytes - run : 4096;
    }
    const vm_offset_t va = phystokv_range(page + inPage, &run);
    if (!va || !run || run > bytes || run > UINTPTR_MAX - va) return false;
    disable_preemption();
    cleanRange(reinterpret_cast<const void *>(va), run);
    enable_preemption();
    offset += run;
    bytes -= run;
  }
  return true;
}

void cleanWorkerMain(void *arg, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-dpu-clean");
  thread_precedence_policy_data_t prio = {11};   // elevate above BASEPRI_KERNEL (81 -> 92, BASEPRI_PREEMPT)
  (void)thread_policy_set(current_thread(), THREAD_PRECEDENCE_POLICY,
                          reinterpret_cast<thread_policy_t>(&prio), THREAD_PRECEDENCE_POLICY_COUNT);
  CleanWorker *w = static_cast<CleanWorker *>(arg);
  IOLockLock(gCleanLock);
  for (;;) {
    while (!w->stop && w->jobSeq == w->doneSeq)
      IOLockSleep(gCleanLock, w, THREAD_UNINT);
    if (w->stop && w->jobSeq == w->doneSeq) break;
    const uint8_t *p = w->p;
    const size_t n = w->n;
    const uint64_t *ptes = w->ptes;
    const uint64_t physOff = w->physOffset;
    const uint64_t physLen = w->physBytes;
    const uint64_t seq = w->jobSeq;
    IOLockUnlock(gCleanLock);

    bool ok = true;
    if (ptes) ok = cleanPhysicalBand(ptes, physOff, physLen);
    else cleanRange(p, n);

    IOLockLock(gCleanLock);
    w->physOk = ok;
    w->doneSeq = seq;
    w->busy = false;
    if (gCleanPool.pending && --gCleanPool.pending == 0)
      IOLockWakeup(gCleanLock, &gCleanPool.pending, false);
  }
  w->running = false;
  w->busy = false;
  w->stop = false;
  if (gCleanPool.alive && --gCleanPool.alive == 0)
    IOLockWakeup(gCleanLock, &gCleanPool.alive, false);
  IOLockUnlock(gCleanLock);
  thread_terminate(current_thread());
}

void ensureCleanWorkers(unsigned wantWorkers)
{
  if (!gCleanLock) return;
  if (wantWorkers > kMaxCleanWorkers) wantWorkers = kMaxCleanWorkers;
  for (unsigned i = 0; i < wantWorkers; ++i) {
    CleanWorker &w = gCleanPool.workers[i];
    IOLockLock(gCleanLock);
    if (gCleanPool.shuttingDown || w.running) {
      IOLockUnlock(gCleanLock);
      continue;
    }
    w.running = true;
    w.stop = false;
    w.busy = false;
    w.jobSeq = w.doneSeq = 0;
    ++gCleanPool.alive;
    IOLockUnlock(gCleanLock);
    thread_t t = nullptr;
    if (kernel_thread_start(cleanWorkerMain, &w, &t) == KERN_SUCCESS) {
      thread_deallocate(t);
    } else {
      IOLockLock(gCleanLock);
      w.running = false;
      if (gCleanPool.alive) --gCleanPool.alive;
      IOLockUnlock(gCleanLock);
    }
  }
}

__attribute__((unused)) void shutdownCleanPool()
{
  if (!gCleanLock) return;
  IOLockLock(gCleanLock);
  gCleanPool.shuttingDown = true;
  for (unsigned i = 0; i < kMaxCleanWorkers; ++i) {
    CleanWorker &w = gCleanPool.workers[i];
    if (w.running) {
      w.stop = true;
      IOLockWakeup(gCleanLock, &w, false);
    }
  }
  while (gCleanPool.alive)
    IOLockSleep(gCleanLock, &gCleanPool.alive, THREAD_UNINT);
  IOLockUnlock(gCleanLock);
}
uint64_t gCleanSplits = 0, gCleanInline = 0;
uint32_t *gCleanThreadsLive[2] = {};   // the Hw's and the flipper's copies (the summary prints the flipper's)
int cleanThreadsSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = gCleanThreadsLive[0] ? int(__atomic_load_n(gCleanThreadsLive[0], __ATOMIC_ACQUIRE)) : 1;
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value < 1) value = 1;
  if (value > int(kMaxCleanThreads)) value = int(kMaxCleanThreads);
  if (!gCleanLock) value = 1;
  for (uint32_t *p : gCleanThreadsLive)
    if (p) __atomic_store_n(p, uint32_t(value), __ATOMIC_RELEASE);
  note("clean threads now %d (machdep.piano_dpu_clean_threads)", value);
  return 0;
}
struct sysctl_oid gIrqSpreadOid, gIrqAffinityOid;
bool gIrqAffinitySysctlsRegistered = false;
uint32_t gIrqSpreadLive = 0;
pianoirq::SpiLine *gIrqSpreadLine = nullptr;

int irqSpreadSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gIrqSpreadLive, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 0 && value != 1) return EINVAL;
  const bool enable = value != 0;
  __atomic_store_n(&gIrqSpreadLive, uint32_t(enable ? 1u : 0u), __ATOMIC_RELEASE);
  if (gIrqSpreadLine && gIrqSpreadLine->up) {
    (void)gIrqSpreadLine->applyAffinity(enable);
    note("irq-affinity: updated SPI %u target_cpu=%u req=%#llx router=%#llx spread=%u",
         gIrqSpreadLine->id - pianoirq::affinity::kMinSpiIntid, gIrqSpreadLine->targetCpu,
         (unsigned long long)gIrqSpreadLine->requestedRouter, (unsigned long long)gIrqSpreadLine->router,
         gIrqSpreadLine->spreadApplied ? 1u : 0u);
  }
  return 0;
}

int irqAffinitySummarySysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (gIrqSpreadLine && gIrqSpreadLine->up) {
    pianoirq::affinity::tracker().updateCount(gIrqSpreadLine->id, gIrqSpreadLine->count());
  }
  constexpr size_t kBufSize = 2048;
  char *buf = static_cast<char *>(IOMalloc(kBufSize));
  if (!buf) return ENOMEM;
  const bool spread = __atomic_load_n(&gIrqSpreadLive, __ATOMIC_ACQUIRE) != 0;
  size_t len = pianoirq::affinity::formatSummary(buf, kBufSize, spread);
  if (len + 1u < kBufSize) len += pianoirq::affinity::formatTable(buf + len, kBufSize - len);
  if (len >= kBufSize) len = kBufSize - 1u;
  buf[len] = '\0';
  const int err = SYSCTL_OUT(req, buf, len + 1u);
  IOFree(buf, kBufSize);
  return err;
}

void registerIrqAffinitySysctls(pianoirq::SpiLine *line)
{
  gIrqSpreadLine = line;
  if (gIrqAffinitySysctlsRegistered) return;
  __atomic_store_n(&gIrqSpreadLive, pianoirq::irqSpreadEnabled() ? 1u : 0u, __ATOMIC_RELEASE);
  bzero(&gIrqSpreadOid, sizeof gIrqSpreadOid);
  gIrqSpreadOid.oid_parent = &sysctl__machdep_children;
  gIrqSpreadOid.oid_number = OID_AUTO;
  gIrqSpreadOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gIrqSpreadOid.oid_name = "piano_irq_spread";
  gIrqSpreadOid.oid_handler = irqSpreadSysctl;
  gIrqSpreadOid.oid_fmt = "I";
  gIrqSpreadOid.oid_descr = "Spread peripheral SPIs across E-cluster CPU0..2 via GICD_IROUTER (0=legacy CPU0, 1=spread)";
  gIrqSpreadOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gIrqSpreadOid);

  bzero(&gIrqAffinityOid, sizeof gIrqAffinityOid);
  gIrqAffinityOid.oid_parent = &sysctl__machdep_children;
  gIrqAffinityOid.oid_number = OID_AUTO;
  gIrqAffinityOid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gIrqAffinityOid.oid_name = "piano_irq_affinity";
  gIrqAffinityOid.oid_handler = irqAffinitySummarySysctl;
  gIrqAffinityOid.oid_fmt = "A";
  gIrqAffinityOid.oid_descr = "Per-SPI E-cluster target CPU, GICD_IROUTER readback, and delivery counts";
  gIrqAffinityOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gIrqAffinityOid);
  gIrqAffinitySysctlsRegistered = true;
}

struct sysctl_oid gCleanThreadsOid;
bool gCleanThreadsRegistered = false;

// Cursor experiment controls.  Handlers only update uint32_t live words.  The flipper
// consumes them at the beginning of a transaction, so no register programming occurs
// in sysctl context and a control change cannot split a dual-LM update.
int cursorControlSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  auto *live = static_cast<uint32_t *>(oidp->oid_arg1);
  if (!live) return EINVAL;
  int value = int(__atomic_load_n(live, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 0 && value != 1) return EINVAL;
  __atomic_store_n(live, uint32_t(value), __ATOMIC_RELEASE);
  return 0;
}
int cursorPipeSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  auto *live = static_cast<uint32_t *>(oidp->oid_arg1);
  if (!live) return EINVAL;
  int value = int(__atomic_load_n(live, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 0 && value != 1) return EINVAL;
  __atomic_store_n(live, uint32_t(value), __ATOMIC_RELEASE);
  return 0;
}
int cursorRearmSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  auto *pending = static_cast<uint32_t *>(oidp->oid_arg1);
  if (!pending) return EINVAL;
  int value = 0;
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 1) return EINVAL;
  __atomic_store_n(pending, 1u, __ATOMIC_RELEASE);
  return 0;
}
struct sysctl_oid gCursorControlOids[4];
struct sysctl_oid gCursorPipeOid, gCursorRearmOid;
bool gCursorEnabledRegistered = false;
bool gCursorLabControlsRegistered = false;
void registerCursorControlSysctls(flip::Config *cfg)
{
  if (!cfg) return;
  if ((cfg->cursorEnabled || cfg->cursorLab) && !gCursorEnabledRegistered) {
    auto &oid = gCursorControlOids[3];
    bzero(&oid, sizeof oid);
    oid.oid_parent = &sysctl__machdep_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    oid.oid_name = "piano_dpu_cursor_enabled";
    oid.oid_arg1 = &cfg->cursorEnabledLive;
    oid.oid_handler = cursorControlSysctl;
    oid.oid_fmt = "I";
    oid.oid_descr = "PianoDpu cursor enable control (0 or 1; applied at next flip)";
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&oid);
    gCursorEnabledRegistered = true;
  }
  if (!cfg->cursorLab || gCursorLabControlsRegistered) return;
  const char *names[3] = {
      "piano_dpu_cursor_rewrite_ctl", "piano_dpu_cursor_full_clean",
      "piano_dpu_cursor_copy_qos"};
  uint32_t *live[3] = {&cfg->cursorRewriteCtlLive, &cfg->cursorFullCleanLive,
                       &cfg->cursorCopyQosLive};
  for (unsigned i = 0; i < 3; ++i) {
    auto &oid = gCursorControlOids[i];
    bzero(&oid, sizeof oid);
    oid.oid_parent = &sysctl__machdep_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    oid.oid_name = names[i];
    oid.oid_arg1 = live[i];
    oid.oid_handler = cursorControlSysctl;
    oid.oid_fmt = "I";
    oid.oid_descr = "PianoDpu cursor experiment control (0 or 1; applied at next flip)";
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&oid);
  }
  bzero(&gCursorPipeOid, sizeof gCursorPipeOid);
  gCursorPipeOid.oid_parent = &sysctl__machdep_children;
  gCursorPipeOid.oid_number = OID_AUTO;
  gCursorPipeOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gCursorPipeOid.oid_name = "piano_dpu_cursor_pipe";
  gCursorPipeOid.oid_arg1 = &cfg->cursorPipeLive;
  gCursorPipeOid.oid_handler = cursorPipeSysctl;
  gCursorPipeOid.oid_fmt = "I";
  gCursorPipeOid.oid_descr = "PianoDpu cursor pipe experiment (0 DMA0/1, 1 DMA2/3; pending only)";
  gCursorPipeOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gCursorPipeOid);
  bzero(&gCursorRearmOid, sizeof gCursorRearmOid);
  gCursorRearmOid.oid_parent = &sysctl__machdep_children;
  gCursorRearmOid.oid_number = OID_AUTO;
  gCursorRearmOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gCursorRearmOid.oid_name = "piano_dpu_cursor_rearm";
  gCursorRearmOid.oid_arg1 = &cfg->cursorRearmPending;
  gCursorRearmOid.oid_handler = cursorRearmSysctl;
  gCursorRearmOid.oid_fmt = "I";
  gCursorRearmOid.oid_descr = "PianoDpu cursor safe-boundary rearm request (write 1)";
  gCursorRearmOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gCursorRearmOid);
  gCursorLabControlsRegistered = true;
}
// Registered once at piano-dpu-flip=4 for the boot (a kext of the collection is never unloaded).
void registerCleanThreadsSysctl(uint32_t *hw, uint32_t *cfg)
{
  gCleanThreadsLive[0] = hw;
  gCleanThreadsLive[1] = cfg;
  if (gCleanThreadsRegistered) return;
  bzero(&gCleanThreadsOid, sizeof gCleanThreadsOid);
  gCleanThreadsOid.oid_parent = &sysctl__machdep_children;
  gCleanThreadsOid.oid_number = OID_AUTO;
  gCleanThreadsOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gCleanThreadsOid.oid_name = "piano_dpu_clean_threads";
  gCleanThreadsOid.oid_handler = cleanThreadsSysctl;
  gCleanThreadsOid.oid_fmt = "I";
  gCleanThreadsOid.oid_descr = "PianoDpu flip clean threads (1..8)";
  gCleanThreadsOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gCleanThreadsOid);
  gCleanThreadsRegistered = true;
}

int v3GateSysctl(struct sysctl_oid *oid, void *arg1, int, struct sysctl_req *req)
{
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  uint32_t *target = static_cast<uint32_t *>(arg1);
  if (!target) return EINVAL;
  int value = int(__atomic_load_n(target, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oid, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 0 && value != 1) return EINVAL;
  __atomic_store_n(target, uint32_t(value), __ATOMIC_RELEASE);
  note("V3 gate %s=%d (applied at next flip)", oid->oid_name, value);
  return 0;
}

struct sysctl_oid gV3GateOids[4];
bool gV3GatesRegistered = false;
void registerV3GateSysctls(flip::Config *cfg)
{
  if (!cfg || gV3GatesRegistered) return;
  const char *names[4] = {
      "piano_dpu_direct_scanout", "piano_dpu_yuv",
      "piano_dpu_qseed_exact", "piano_dpu_multilayer"};
  uint32_t *live[4] = {
      &cfg->v3DirectScanoutLive, &cfg->v3YuvLive,
      &cfg->v3QseedExactLive, &cfg->v3MultiLayerLive};
  for (unsigned i = 0; i < 4; ++i) {
    auto &oid = gV3GateOids[i];
    bzero(&oid, sizeof oid);
    oid.oid_parent = &sysctl__machdep_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    oid.oid_name = names[i];
    oid.oid_arg1 = live[i];
    oid.oid_handler = v3GateSysctl;
    oid.oid_fmt = "I";
    oid.oid_descr = "PianoDpu V3 default-OFF stage gate (0 or 1)";
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&oid);
  }
  gV3GatesRegistered = true;
}
void cleanSplit(const uint8_t *p, size_t n, unsigned threads)
{
  if (threads > kMaxCleanThreads) threads = kMaxCleanThreads;
  if (threads < 2 || !gCleanLock || n < (size_t(1) << 20)) {
    cleanRange(p, n);
    return;
  }
  ensureCleanWorkers(threads - 1);
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uint64_t line = uint64_t(4) << ((ctr >> 16) & 15);
  // Bands of whole lines from the aligned start (the same lines cleanRange's loop visits).
  const uintptr_t start = reinterpret_cast<uintptr_t>(p) & ~(uintptr_t(line) - 1);
  const uint64_t bytes = reinterpret_cast<uintptr_t>(p) + n - start;
  Band bands[kMaxCleanThreads]{};
  uint32_t inlineMask = 0;
  IOLockLock(gCleanLock);
  while (gCleanPool.pending)
    IOLockSleep(gCleanLock, &gCleanPool.pending, THREAD_UNINT);
  for (unsigned i = 1; i < threads; ++i) {
    bands[i] = cleanBand(bytes, i, threads, line);
    const size_t bandBytes = size_t(bands[i].end - bands[i].begin);
    if (!bandBytes) continue;
    CleanWorker &w = gCleanPool.workers[i - 1];
    if (!gCleanPool.shuttingDown && w.running && !w.busy) {
      w.p = reinterpret_cast<const uint8_t *>(start + bands[i].begin);
      w.n = bandBytes;
      w.ptes = nullptr;
      w.physOffset = 0;
      w.physBytes = 0;
      w.physOk = true;
      ++w.jobSeq;
      w.busy = true;
      ++gCleanPool.pending;
      IOLockWakeup(gCleanLock, &w, false);
    } else {
      inlineMask |= 1u << i;
    }
  }
  IOLockUnlock(gCleanLock);
  const Band b0 = cleanBand(bytes, 0, threads, line);
  cleanRange(reinterpret_cast<const uint8_t *>(start + b0.begin), size_t(b0.end - b0.begin));
  for (unsigned i = 1; i < threads; ++i) {
    if (!(inlineMask & (1u << i))) continue;
    ++gCleanInline;
    cleanRange(reinterpret_cast<const uint8_t *>(start + bands[i].begin), size_t(bands[i].end - bands[i].begin));
  }
  IOLockLock(gCleanLock);
  while (gCleanPool.pending) IOLockSleep(gCleanLock, &gCleanPool.pending, THREAD_UNINT);
  IOLockUnlock(gCleanLock);
  dsb();
  ++gCleanSplits;
}

IOMemoryMap *mapIo(uint64_t pa, uint64_t bytes)
{
  IODeviceMemory *m = IODeviceMemory::withRange(pa, bytes);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  return map;
}

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

// A window owns the surface and wired backing. Only the legacy policy makes a copyback alias.
struct Cookie {
  OSObject *surface;
  IOMemoryDescriptor *memory;
  IOMemoryMap *alias;
  bool prepared;
  unsigned references = 1;   // window, plus any in-flight readouts
};

bool aperturePage(uint64_t pa)
{
  // The allocator can supply pages outside the boot aperture after a server restart.
  // Use XNU's bank/hole map, also used by phystokv_range, rather than a contiguous envelope.
  return flip::aperturePageForSize(pa, uint64_t(page_size),
                                   [](uint64_t p) { return arm_aperture_contains_pa(p) != 0; },
                                   [](uint32_t pn) { return pmap_valid_page(ppnum_t(pn)) != 0; });
}

// The 4 KiB pages of md (at most max); false with why when a segment is not 4 KiB aligned or there are too many.
bool listPages(IOMemoryDescriptor *md, uint64_t *pages, unsigned max, unsigned *count, const char **why)
{
  const uint64_t length = md->getLength();
  unsigned n = 0;
  for (uint64_t off = 0; off < length;) {
    const uint64_t remaining = length - off;
    IOByteCount seg = 0;
    const addr64_t pa = md->getPhysicalSegment(off, &seg, kIOMemoryMapperNone);
    if (!pa || !seg) {
      *why = "no physical segment";
      return false;
    }
    if ((pa & 0xfffu) || (seg < remaining && (seg & 0xfffu))) {
      *why = "a segment not 4 KiB aligned";
      return false;
    }
    const uint64_t span = seg < remaining ? seg : remaining;
    const uint64_t pageCount = 1 + (span - 1) / 4096;
    if (pageCount > max - n) {
      *why = "more pages than a window";
      return false;
    }
    const uint64_t lastPage = (pageCount - 1) * 4096;
    if (lastPage > UINT64_MAX - pa) {
      *why = "physical segment address overflow";
      return false;
    }
    for (uint64_t i = 0; i < pageCount; ++i) pages[n++] = pa + i * 4096;
    off += span;
  }
  *count = n;
  if (!n) *why = "empty";
  return n != 0;
}

// ------------------------------------------------------------------------------------------------------------- the Hw
IOSimpleLock *volatile gIntrLock = nullptr;
PianoDpuVsyncCallback gVsyncCallback = nullptr;
void *gVsyncContext = nullptr;
volatile uint64_t gVsyncTimeAbs = 0;
volatile uint64_t gVsyncSeq = 0;

IOSimpleLock *ensureIntrLock()
{
  IOSimpleLock *lock = __atomic_load_n(&gIntrLock, __ATOMIC_ACQUIRE);
  if (lock) return lock;
  IOSimpleLock *fresh = IOSimpleLockAlloc();
  if (!fresh) return nullptr;
  if (__atomic_compare_exchange_n(&gIntrLock, &lock, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fresh;
  IOSimpleLockFree(fresh);
  return lock;
}

class KernelHw {
 public:
  // The MDSS block (0xae00000) and the DPU behind it, one mapping: kMdss .. kMdp + kMdpBytes.
  uintptr_t mdss = 0;
  // The apps SMMU: page 0 (IDR0/IDR2) and the DPU bank's page (the only page ever stored to).
  uintptr_t smmu0 = 0, bank = 0;
  uint32_t bankOff = 0;
  uint64_t stores = 0, smmuStores = 0, refusedStores = 0;
  uint32_t cleanPolicy = 1;   // piano-dpu-clean
  bool cleanSkip = false;
  uint32_t cleanThreads = 1;  // piano-dpu-clean-threads
  uint64_t readOnlyPrepares = 0;   // surfaces prepared kIODirectionOut because their own direction was refused
  // The vsync interrupt.
  pianoirq::SpiLine line{};
  pianoirq::Waiter waiter{};
  pianoirq::MissGuard miss = pianoirq::missGuard(3);
  volatile uint32_t sticky = 0;
  uint32_t underrunEpoch = 0;
  uint32_t seen = 0;
  bool attached = false;

  uint32_t rd(uint64_t pa)
  {
    if (!mdss || (pa & 3u) || pa < kMdss || pa > kMdp + kMdpBytes - 4) return 0xffffffffu;
    return rd32(mdss + uintptr_t(pa - kMdss));
  }
  void wr(uint64_t pa, uint32_t v)
  {
    const bool mdssUbwcReg = pa == kMdss + kMdssUbwcStatic || pa == kMdss + kMdssUbwcCtrl2 || pa == kMdss + kMdssUbwcPredMode;
    if (!mdss || (pa & 3u) || (!mdssUbwcReg && (pa < kMdp || pa > kMdp + kMdpBytes - 4))) {   // only MDSS UBWC decoder regs below kMdp
      ++refusedStores;
      return;
    }
    wr32(mdss + uintptr_t(pa - kMdss), v);
    ++stores;
  }
  void barrier() { dsb(); }
  uint32_t smmuRd(uint32_t off)
  {
    if (off & 3u) return 0xffffffffu;
    if (smmu0 && off < 0x1000) return rd32(smmu0 + off);
    if (bank && off >= bankOff && off - bankOff < 0x1000) return rd32(bank + (off - bankOff));
    return 0xffffffffu;
  }
  void smmuWr(uint32_t off, uint32_t v)
  {
    if (!bank || (off & 3u) || off < bankOff || off - bankOff >= 0x1000) {   // the route (SMR, S2CR, CBAR, CBA2R) and other banks: never
      ++refusedStores;
      return;
    }
    Sm8750AppsSmmuGuard guard(0x44505531u);
    if (!guard.held) { ++refusedStores; return; }
    wr32(bank + (off - bankOff), v);
    dsb();
    ++smmuStores;
  }
  uint64_t nowUs() { return pianodpu::nowUs(); }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }

  static void handler(void *context);
  template <class Fn>
  void withIntrLock(Fn &&fn)
  {
    IOSimpleLock *lock = ensureIntrLock();
    if (!lock) {
      fn();
      return;
    }
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(lock);
    fn();
    IOSimpleLockUnlockEnableInterrupt(lock, state);
  }
  uint64_t lastVsyncAbs() const { return __atomic_load_n(&gVsyncTimeAbs, __ATOMIC_ACQUIRE); }
  uint64_t lastVsyncSeq() const { return __atomic_load_n(&gVsyncSeq, __ATOMIC_ACQUIRE); }
  void attachIrq()
  {
    const uint32_t id = pianoirq::intid(flip::kSpiMdss);
    const bool spread = pianoirq::irqSpreadEnabled();
    const IOReturn r = line.attachWithSpread(id, false, &KernelHw::handler, this, spread);
    const uint32_t rb = line.readback;
    attached = r == kIOReturnSuccess;
    registerIrqAffinitySysctls(&line);
    note("vsync: SPI %u (INTID %u, level) %s (%#x): readback %#x (group 1 %u, enabled %u, edge %u, priority %#x), router %#llx (target_cpu=%u req=%#llx spread=%u); %s",
         flip::kSpiMdss, id, attached ? "attached" : "NOT attached", r, rb, rb & 1, (rb >> 1) & 1, (rb >> 2) & 1, (rb >> 8) & 0xff,
         (unsigned long long)line.router, line.targetCpu, (unsigned long long)line.requestedRouter, line.spreadApplied ? 1u : 0u,
         attached ? "INTF1's vsync wakes a latch wait, enabled only while a flush is pending"
                  : "CTL_FLUSH polled instead");
  }
  uint64_t deadCount = 0;   // the SPI's entries when it was declared lost: any entry since is a delivered interrupt again
  bool irqLive();
  void irqMiss()
  {
    if (miss.dead) return;
    if (miss.miss()) {
      deadCount = line.count();
      note("vsync: %u vsync waits in a row with no interrupt (SPI 83 count %llu, %llu strays): polled until it delivers again", miss.run,
           (unsigned long long)deadCount, (unsigned long long)line.strays);
    }
  }
  void irqDelivered() { miss.delivered(); }
  uint64_t irqCount() const { return attached ? line.count() : 0; }
  uint32_t takeIrqBits() { return __atomic_exchange_n(&sticky, 0u, __ATOMIC_ACQ_REL); }
  void vsyncArm() { seen = waiter.now(); }
  bool waitVsync(uint32_t us)
  {
    if (!irqLive()) {
      IOSleep(1);
      return false;
    }
    const uint32_t ms = (us + 999) / 1000;
    const bool woke = waiter.wait(seen, ms ? ms : 1);
    seen = waiter.now();
    return woke;
  }

  void clean(const void *p, size_t n) { cleanRange(p, n); }

  // The tables: one physically contiguous, cacheable buffer (cleaned after every write), kept for the boot.
  IOBufferMemoryDescriptor *tableMemory = nullptr, *guardMemory = nullptr;
  bool contiguous(IOBufferMemoryDescriptor *&bmd, uint64_t bytes, uint64_t *pa)
  {
    if (!bmd)
      bmd = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous) |
                                                                          IOOptionBits(kIOMemoryMapperNone), bytes, 16384);
    if (!bmd) return false;
    IOByteCount length = 0;
    *pa = bmd->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    return *pa && !(*pa & 0x3fffu) && length >= bytes && bmd->getBytesNoCopy();
  }
  bool allocTables(uint64_t **cpu, uint64_t *pa, uint64_t bytes = smmu::kBaseTableBytes)
  {
    if (!contiguous(tableMemory, bytes, pa)) return false;
    *cpu = static_cast<uint64_t *>(tableMemory->getBytesNoCopy());
    return true;
  }
  bool allocGuard(uint64_t *pa)
  {
    if (!contiguous(guardMemory, 16384, pa)) return false;
    bzero(guardMemory->getBytesNoCopy(), 16384);
    cleanRange(guardMemory->getBytesNoCopy(), 16384);
    return true;
  }

  uint64_t surfaceLength(const PianoDpuFlipRequest &r)
  {
    IOMemoryDescriptor *md = OSDynamicCast(IOMemoryDescriptor, static_cast<OSObject *>(r.memory));
    return md ? md->getLength() : 0;
  }
  bool surfaceMap(const PianoDpuFlipRequest &r, uint64_t *pages, unsigned max, unsigned *count, void **cookie, const char **why)
  {
    IOMemoryDescriptor *md = OSDynamicCast(IOMemoryDescriptor, static_cast<OSObject *>(r.memory));
    OSObject *surface = static_cast<OSObject *>(r.surface);
    if (!md || !surface) {
      *why = "not an IOMemoryDescriptor";
      return false;
    }
    // The memory's own direction, read-only only when that is refused (PianoDpuFlipClient.h, pianoPrepareSurface): a first prepare of
    // kIODirectionOut would mark WindowServer's frame "prepared read only" while its window keeps it, and NativeGopDisplay's copy of
    // it could not be prepared any more (2026-11-15: black copies for the rest of the boot after the first flips).
    const PianoPrepared how = pianoPrepareSurface(
        [md](bool readOnly) { return md->prepare(readOnly ? kIODirectionOut : kIODirectionNone) == kIOReturnSuccess; });
    if (how == pianoPrepareNone) {
      *why = "prepare failed";
      return false;
    }
    if (how == pianoPrepareReadOnly && readOnlyPrepares++ < 4)
      note("flip: a %llux%llu surface's memory could not be prepared with its own direction (prepared read-only elsewhere?): prepared "
           "read-only (%llu so far)", (unsigned long long)r.width, (unsigned long long)r.height, (unsigned long long)readOnlyPrepares);
    if (!listPages(md, pages, max, count, why)) {
      md->complete();
      return false;
    }
    Cookie *c = static_cast<Cookie *>(IOMallocZero(sizeof(Cookie)));
    if (!c) {
      md->complete();
      *why = "no memory";
      return false;
    }
    c->surface = surface;
    c->memory = md;
    c->prepared = true;
    c->references = 1;
    if (cleanPolicy && !cleanSkip) {
      // Strictly allowlist copyback cache modes before requesting a kIOMapCopybackCache alias:
      // WC (0x400), inhibited (0x100), write-thru (0x200), and unknown/default (0) must never be
      // mapped copyback (XNU pmap_enter can downgrade pp_attr from VM_WIMG_WCOMB to VM_WIMG_COPYBACK).
      uint32_t aliasMode = 0;
      uint32_t mapAttr = 0;
#if PIANO_DPU_IOSURFACE_CACHE_MODE
      const auto *ios = surface->metaCast("IOSurface");
      if (ios) {
        const auto *surf = reinterpret_cast<const IOSurface *>(ios);
        aliasMode = ioSurfaceCacheMode(surf) & kIOMapCacheMask;
        mapAttr = ioSurfaceMapCacheAttribute(surf) & kIOMapCacheMask;
      } else if (surface == md && md) {
        aliasMode = flip::kSurfaceWriteCombined;
        mapAttr = flip::kMapWriteCombine;
      }
#endif
      const bool mapAllowsCopyback =
          (mapAttr == flip::kMapDefaultCache || mapAttr == kIOMapCopybackCache || mapAttr == kIOMapCopybackInnerCache);
      if (mapAllowsCopyback && (aliasMode == kIOMapCopybackCache || aliasMode == kIOMapCopybackInnerCache)) {
        c->alias = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly | kIOMapCopybackCache);
        if (!c->alias) {
          static bool told;
          if (!told) note("flip: a cacheable alias of a %llux%llu surface was refused (piano-dpu-clean=%u)", (unsigned long long)r.width,
                          (unsigned long long)r.height, cleanPolicy);
          told = true;
        }
      }
    }
    surface->retain();
    md->retain();
    *cookie = c;
    return true;
  }
  bool surfaceClean(void *cookie, uint64_t offset, uint64_t bytes)
  {
    Cookie *c = static_cast<Cookie *>(cookie);
    if (!c->alias) return false;
    const uint64_t length = c->alias->getLength();
    if (offset > length || bytes > length - offset) return false;
    cleanSplit(reinterpret_cast<const uint8_t *>(c->alias->getVirtualAddress() + offset), size_t(bytes),
               __atomic_load_n(&cleanThreads, __ATOMIC_ACQUIRE));
    return true;
  }
  uint32_t surfaceCacheMode(void *cookie)
  {
#if PIANO_DPU_IOSURFACE_CACHE_MODE
    const Cookie *c = static_cast<Cookie *>(cookie);
    const auto *surface = (c && c->surface) ? c->surface->metaCast("IOSurface") : nullptr;
    if (surface) return ioSurfaceCacheMode(reinterpret_cast<const IOSurface *>(surface));
    // Companion UBWC4 backing passes the companion IOMemoryDescriptor itself as both surface and memory;
    // cleanSlotForFlip() validates every page's live VM_WIMG_WCOMB attribute on initial bind, rebind, or invalidation.
    if (c && c->surface == c->memory && c->memory) return flip::kSurfaceWriteCombined;
    return 0;
#else
    (void)cookie;
    return 0;
#endif
  }
  uint32_t surfaceMapCacheAttribute(void *cookie)
  {
#if PIANO_DPU_IOSURFACE_CACHE_MODE
    const Cookie *c = static_cast<Cookie *>(cookie);
    const auto *surface = (c && c->surface) ? c->surface->metaCast("IOSurface") : nullptr;
    if (surface) return ioSurfaceMapCacheAttribute(reinterpret_cast<const IOSurface *>(surface));
    if (c && c->surface == c->memory && c->memory) return flip::kMapWriteCombine;
    return 0;
#else
    (void)cookie;
    return 0;
#endif
  }
  flip::CleanPages surfaceAttributes(const uint64_t *pages, unsigned count)
  {
    // Retained, initialized slots skip this walk in cleanSlotForFlip(); when called
    // (initial bind, rebind, invalidation, or reportMap), check every page against
    // the aperture and live pmap WIMG attributes.
    return flip::cachePages(count, [&](unsigned i) { return pages[i] & smmu::kOutMask; },
                            [](uint64_t pa, unsigned &attr) {
                              if (!aperturePage(pa)) return false;
                              const uint64_t ps = uint64_t(page_size);
                              if (!flip::validCpuPageSize(ps)) return false;
                              const uint64_t pn = pa / ps;
                              if (pn > UINT32_MAX) return false;
                              attr = pmap_cache_attributes(ppnum_t(pn));
                              return true;
                            }, VM_WIMG_MASK, VM_WIMG_WCOMB);
  }
  bool surfaceCleanPhysical(const uint64_t *ptes, uint64_t offset, uint64_t bytes)
  {
    if (offset > smmu::kSlotBytes || bytes > smmu::kSlotBytes - offset) return false;
    if (!bytes) return true;
    unsigned threads = __atomic_load_n(&cleanThreads, __ATOMIC_ACQUIRE);
    if (threads > kMaxCleanThreads) threads = kMaxCleanThreads;
    if (threads < 2 || !gCleanLock || bytes < (uint64_t(1) << 20)) {
      return cleanPhysicalBand(ptes, offset, bytes);
    }
    ensureCleanWorkers(threads - 1);
    Band bands[kMaxCleanThreads]{};
    uint32_t dispatchedMask = 0;
    uint32_t inlineMask = 0;
    IOLockLock(gCleanLock);
    while (gCleanPool.pending)
      IOLockSleep(gCleanLock, &gCleanPool.pending, THREAD_UNINT);
    for (unsigned i = 1; i < threads; ++i) {
      bands[i] = cleanBand(bytes, i, threads, 4096);
      const uint64_t bandBytes = bands[i].end - bands[i].begin;
      if (!bandBytes) continue;
      CleanWorker &w = gCleanPool.workers[i - 1];
      if (!gCleanPool.shuttingDown && w.running && !w.busy) {
        w.p = nullptr;
        w.n = 0;
        w.ptes = ptes;
        w.physOffset = offset + bands[i].begin;
        w.physBytes = bandBytes;
        w.physOk = true;
        ++w.jobSeq;
        w.busy = true;
        ++gCleanPool.pending;
        dispatchedMask |= 1u << i;
        IOLockWakeup(gCleanLock, &w, false);
      } else {
        inlineMask |= 1u << i;
      }
    }
    IOLockUnlock(gCleanLock);

    const Band b0 = cleanBand(bytes, 0, threads, 4096);
    bool ok = cleanPhysicalBand(ptes, offset + b0.begin, b0.end - b0.begin);
    for (unsigned i = 1; i < threads; ++i) {
      if (!(inlineMask & (1u << i))) continue;
      ++gCleanInline;
      if (!cleanPhysicalBand(ptes, offset + bands[i].begin, bands[i].end - bands[i].begin)) ok = false;
    }
    IOLockLock(gCleanLock);
    while (gCleanPool.pending) IOLockSleep(gCleanLock, &gCleanPool.pending, THREAD_UNINT);
    for (unsigned i = 1; i < threads; ++i) {
      if ((dispatchedMask & (1u << i)) && !gCleanPool.workers[i - 1].physOk) ok = false;
    }
    IOLockUnlock(gCleanLock);
    dsb();
    ++gCleanSplits;
    return ok;
  }
  void surfaceRelease(void *cookie)
  {
    Cookie *c = static_cast<Cookie *>(cookie);
    if (!c || __atomic_sub_fetch(&c->references, 1, __ATOMIC_ACQ_REL)) return;
    if (c->alias) c->alias->release();
    if (c->prepared) c->memory->complete();   // a complete's direction only carries its error/valid flags: none here
    c->memory->release();
    c->surface->release();
    IOFree(c, sizeof(Cookie));
  }

  // Level 3: 3200x2136 'BGRA' at row 12800, eight vertical bars (white yellow cyan green magenta red blue black, NativeGopDisplay's
  // native-gop-display-bars), a 16-pixel white border, a 256x256 black-and-white checker of 32-pixel squares at the top left inside it.
  bool testBuffer(uint64_t *pages, unsigned max, unsigned *count, void **cookie)
  {
    static const uint32_t bars[8] = {0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00, 0xffff00ff, 0xffff0000, 0xff0000ff, 0xff000000};
    const uint64_t bytes = uint64_t(kPanelHeight) * kSplashStride;
    IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, (bytes + 16383) & ~16383ull, 16384);
    if (!b) return false;
    uint32_t *px = static_cast<uint32_t *>(b->getBytesNoCopy());
    for (uint32_t y = 0; y < kPanelHeight; ++y)
      for (uint32_t x = 0; x < kPanelWidth; ++x) {
        uint32_t v = bars[x * 8 / kPanelWidth];
        if (x < 16 || y < 16 || x >= kPanelWidth - 16 || y >= kPanelHeight - 16) v = 0xffffffff;
        else if (x < 16 + 256 && y < 16 + 256) v = (((x - 16) / 32 + (y - 16) / 32) & 1) ? 0xff000000 : 0xffffffff;
        px[size_t(y) * kPanelWidth + x] = v;
      }
    cleanRange(px, size_t(bytes));
    const char *why = nullptr;
    if (b->prepare(kIODirectionOut) != kIOReturnSuccess) {
      b->release();
      return false;
    }
    Cookie *c = static_cast<Cookie *>(IOMallocZero(sizeof(Cookie)));
    if (!c || !listPages(b, pages, max, count, &why)) {
      if (why) note("flip 3: the test buffer: %s", why);
      if (c) IOFree(c, sizeof(Cookie));
      b->complete(kIODirectionOut);
      b->release();
      return false;
    }
    b->retain();   // as surface and as memory: two references, as surfaceRelease drops them
    *c = Cookie{b, b, nullptr, true, 1};
    *cookie = c;
    return true;
  }

  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    va_list ap;
    va_start(ap, fmt);
    vlog(fmt, ap);
    va_end(ap);
  }
};

constinit KernelHw gHw;
constinit flip::Flipper<KernelHw> gFlipper(gHw);
constinit flip::IrqGate gIrqGate;
IOLock *volatile gLock;
const OSSymbol *volatile gSymbol;
const OSSymbol *volatile gVsyncSymbol;
volatile bool gServing;            // step 4 ready: requests go to the engine (else refused without the lock)
volatile bool gPanelPaused;        // under gLock: no flips or watch while timing is stopped
pianoirq::Waiter gWatch;           // the watch thread's wake-up: a surface came on the panel
IOService *gOwner;

bool KernelHw::irqLive()
{
  if (gIrqGate.isSuppressed()) return false;
  if (miss.dead && attached && line.live() && line.count() != deadCount) {
    miss.dead = false;
    miss.run = 0;
    note("vsync: SPI 83 delivers again (count %llu): interrupt-driven waits again", (unsigned long long)deadCount);
  }
  return attached && line.live() && !miss.dead;
}

void KernelHw::handler(void *context)
{
  const uint64_t irqTs = mach_absolute_time();
  KernelHw *h = static_cast<KernelHw *>(context);
  const uint32_t spiIntid = pianoirq::intid(flip::kSpiMdss);
  if (!gIrqGate.enterHandler([](bool enabled) {
        return armcpu_spi_set_enabled(spiIntid, enabled) == kIOReturnSuccess;
      })) {
    return;
  }
  struct LeaveGuard {
    ~LeaveGuard() { gIrqGate.leaveHandler(); }
  } leaveGuard;
  const uint32_t bits = flip::serviceIrq([h](uint64_t pa) { return h->rd(pa); },
                                         [h](uint64_t pa, uint32_t v) { wr32(h->mdss + uintptr_t(pa - kMdss), v); });
  dsb();
  if (bits) {
    if (bits & flip::kUnderrunBits) __atomic_add_fetch(&h->underrunEpoch, 1u, __ATOMIC_RELEASE);
    __atomic_fetch_or(&h->sticky, bits, __ATOMIC_RELEASE);
    if (bits & flip::kVsyncIntf1) {
      IOSimpleLock *lock = __atomic_load_n(&gIntrLock, __ATOMIC_ACQUIRE);
      if (lock) IOSimpleLockLock(lock);
      const uint64_t seq = gVsyncSeq + 1;
      gVsyncSeq = seq;
      gVsyncTimeAbs = irqTs;
      if (!gIrqGate.isSuppressed() && gFlipper.frameStarted()) {
        gFlipper.intrEn &= ~flip::kVsyncIntf1;
        wr32(h->mdss + uintptr_t(kMdp + kTopIntrEn - kMdss), gFlipper.intrEn);
        dsb();
      }
      PianoDpuVsyncCallback cb = gVsyncCallback;
      void *ctx = gVsyncContext;
      if (cb) cb(ctx, irqTs, seq);
      if (lock) IOSimpleLockUnlock(lock);
    }
    h->waiter.kick();
    return;
  }
  if (h->line.stray()) h->waiter.kick();   // a storm: the line is off at the GIC now, the waits poll
}

// The boot loader's table memory for the walk of a bank it translates (piano-dpu-smmu=3): pages mapped on demand, read only.
struct TablePage {
  uint64_t pa;
  IOMemoryMap *map;
};
TablePage gTablePages[16];
unsigned gTablePageCount;
uint64_t tableLoad64(uint64_t pa)
{
  if (pa & 7u) return 0;
  const uint64_t base = pa & ~0xfffull;
  uintptr_t va = 0;
  for (unsigned i = 0; i < gTablePageCount && !va; ++i)
    if (gTablePages[i].pa == base) va = uintptr_t(gTablePages[i].map->getVirtualAddress());
  if (!va && gTablePageCount < 16) {
    IOMemoryMap *map = mapIo(base, 0x1000);
    if (map) {
      gTablePages[gTablePageCount++] = {base, map};
      va = uintptr_t(map->getVirtualAddress());
    }
  }
  if (!va) return 0;
  return uint64_t(rd32(va + uintptr_t(pa & 0xfff))) | uint64_t(rd32(va + uintptr_t(pa & 0xfff) + 4)) << 32;
}

void publish(const char *what)
{
  if (!gOwner) return;
  OSString *s = OSString::withCString(what);
  if (s) {
    gOwner->setProperty("piano-dpu-b1b", s);
    s->release();
  }
}

}  // namespace

IOReturn scanoutRead(PianoDpuScanoutRequest *request, PianoDpuScanoutDiagnostics *diagnostics)
{
  if (!request || !request->read) return kIOReturnBadArgument;
  request->changed = false;
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (!lock) return kIOReturnNotFound;   // no flip engine
  IOLockLock(lock);

  const auto target = gFlipper.current;
  const auto state = gFlipper.state;
  const auto generation = [] { return gFlipper.st.flips + gFlipper.st.reshows + gFlipper.st.toBoot; };
  const auto sample = [] {
    const auto &t = gFlipper.current;
    const auto &st = gFlipper.st;
    return PianoDpuScanoutSample{true, t.surface, t.base, t.stride, uint32_t(gFlipper.state), st.flips, st.reshows, st.toBoot};
  };
  const uint64_t before = generation();
  if (diagnostics) diagnostics->before = sample();
  const int shown = gFlipper.slots.shown;
  Cookie *cookie = nullptr;
  uint64_t offset = 0;
  if (target.surface && state == flip::State::ready && unsigned(shown) < smmu::kSlots) {
    if (target.ubwc) {
      IOLockUnlock(lock);
      return kIOReturnUnsupported;
    }
    cookie = static_cast<Cookie *>(gFlipper.slots.slot[shown].cookie);
  }
  if (cookie) {
    offset = (target.base - smmu::slotIova(unsigned(shown))) +
             uint64_t(target.sourceY) * target.stride + uint64_t(target.sourceX) * 4;
    __atomic_add_fetch(&cookie->references, 1, __ATOMIC_RELAXED);
  }
  const bool boot = flip::sameTarget(target, flip::Target{}) && gFlipper.slots.pending < 0;
  IOLockUnlock(lock);
  if (!cookie && !boot) return kIOReturnNotReadable;

  IOMemoryMap *map = cookie ? cookie->alias : nullptr;
  IOMemoryMap *temporary = nullptr;
  if (cookie && !map) {
    temporary = cookie->memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
    map = temporary;
  }
  request->error = request->read(request->context, cookie ? cookie->surface : nullptr, map, offset, target.stride,
                                 cookie ? target.sourceWidth : 0, cookie ? target.sourceHeight : 0);
  if (temporary) temporary->release();
  gHw.surfaceRelease(cookie);
  if (request->error) return kIOReturnSuccess;

  IOLockLock(lock);
  const bool stable = state == gFlipper.state && before == generation() && flip::sameTarget(target, gFlipper.current);
  request->changed = !stable;
  if (diagnostics) {
    diagnostics->after = sample();
    if (!stable) diagnostics->busy = PianoDpuScanoutBusy::changed;
  }
  IOLockUnlock(lock);
  return kIOReturnSuccess;
}

// The flip and slice workers share CTL_FLUSH. Hold this lock from staging through the latch.
IOLock *flipTransactionLock()
{
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (lock) return lock;
  IOLock *fresh = IOLockAlloc();
  if (!fresh) return nullptr;
  if (__atomic_compare_exchange_n(&gLock, &lock, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fresh;
  IOLockFree(fresh);
  return lock;
}

void flipInvalidateCleanEpochs()
{
  gFlipper.invalidateCleanEpochs();
}

uint32_t flipUnderrunEpoch()
{
  return __atomic_load_n(&gHw.underrunEpoch, __ATOMIC_ACQUIRE);
}

uint32_t flipPendingUnderruns(bool clear)
{
  const uint32_t bits = clear ? __atomic_fetch_and(&gHw.sticky, ~flip::kUnderrunBits, __ATOMIC_ACQ_REL)
                              : __atomic_load_n(&gHw.sticky, __ATOMIC_ACQUIRE);
  return bits & flip::kUnderrunBits;
}

bool flipPanelBegin()
{
  if (IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) {
    IOLockLock(lock);
    const bool wasPaused = __atomic_load_n(&gPanelPaused, __ATOMIC_ACQUIRE);
    if (!wasPaused && gFlipper.state == flip::State::ready) {
      gFlipper.hold();
      // Unstage DMA0/DMA1 cleanly while INTF1/2 and VSync IRQ are still active so
      // VBIF AXI halt, cold::capture(), and cold::powerOn() never see live cursor IOVAs.
      (void)gFlipper.parkCursorForSleep();
    }
    __atomic_store_n(&gPanelPaused, true, __ATOMIC_RELEASE);   // drain the current flip, then reject new ones while the panel worker runs
    const uint32_t spiIntid = pianoirq::intid(flip::kSpiMdss);
    const bool drained = gIrqGate.beginSuppress(
        []() -> uint32_t {
          uint32_t saved = 0u;
          gHw.withIntrLock([&] {
            (void)gFlipper.vblank.disable();
            gFlipper.intrEn &= ~flip::kVsyncIntf1;
            if (gHw.mdss) {
              saved = (gFlipper.state == flip::State::ready)
                          ? gFlipper.intrEn
                          : rd32(gHw.mdss + uintptr_t(kMdp + kTopIntrEn - kMdss));
              wr32(gHw.mdss + uintptr_t(kMdp + kTopIntrEn - kMdss), 0u);
              (void)rd32(gHw.mdss + uintptr_t(kMdp + kTopIntrEn - kMdss));
              dsb();
            }
          });
          return saved;
        },
        [](bool enabled) {
          const IOReturn rc = armcpu_spi_set_enabled(spiIntid, enabled);
          if (rc != kIOReturnSuccess) {
            note("vsync: armcpu_spi_set_enabled(%u, %s) failed (%#x)",
                 spiIntid, enabled ? "true" : "false", unsigned(rc));
            return false;
          }
          return true;
        },
        [](uint32_t us) { IODelay(us); },
        gHw.attached);
    if (!drained) {
      note("vsync: SPI %u (INTID %u) handler still active (%u) after 50 ms drain before MDSS off",
           flip::kSpiMdss, spiIntid, gIrqGate.activeCount());
    }
    IOLockUnlock(lock);
    return drained;
  }
  return false;
}

void flipPanelEnd(bool paused, bool woke)
{
  if (IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) {
    IOLockLock(lock);
    const uint32_t spiIntid = pianoirq::intid(flip::kSpiMdss);
    const bool stormTripped = __atomic_load_n(&gHw.line.tripped, __ATOMIC_ACQUIRE);
    const bool irqResumed = gIrqGate.endSuppress(
        paused, gHw.attached, stormTripped,
        [](uint32_t savedEn) {
          gHw.withIntrLock([savedEn] {
            if (!gHw.mdss) return;
            const uint32_t targetEn = (gFlipper.state == flip::State::ready) ? gFlipper.intrEn : savedEn;
            wr32(gHw.mdss + uintptr_t(kMdp + kTopIntrEn - kMdss), targetEn);
            (void)rd32(gHw.mdss + uintptr_t(kMdp + kTopIntrEn - kMdss));
            dsb();
          });
        },
        [](bool enabled) {
          const IOReturn rc = armcpu_spi_set_enabled(spiIntid, enabled);
          if (rc != kIOReturnSuccess) {
            note("vsync: armcpu_spi_set_enabled(%u, %s) failed (%#x)",
                 spiIntid, enabled ? "true" : "false", unsigned(rc));
            return false;
          }
          return true;
        });
    if (!paused) {
      gFlipper.invalidateCleanEpochs();
      if (woke) {
        gFlipper.notePanelWake();
        static uint64_t gLoggedSuppressedHits = 0;
        const uint64_t totalBlocked = gIrqGate.blockedHits();
        if (totalBlocked > gLoggedSuppressedHits) {
          const uint64_t delta = totalBlocked - gLoggedSuppressedHits;
          gLoggedSuppressedHits = totalBlocked;
          note("vsync: suppressed %llu spurious SPI %u (INTID %u) deliveries across sleep (total %llu)",
               (unsigned long long)delta, flip::kSpiMdss, spiIntid, (unsigned long long)totalBlocked);
        }
      }
      if (!irqResumed) {
        note("vsync: SPI %u (INTID %u) failed to re-enable on panel resume", flip::kSpiMdss, spiIntid);
      }
    }
    __atomic_store_n(&gPanelPaused, paused, __ATOMIC_RELEASE);
    IOLockUnlock(lock);
    gWatch.kick();
  }
}

bool flipFunction(const OSSymbol *name, void *request, void *handoff, IOReturn *result)
{
  const OSSymbol *ours = __atomic_load_n(&gSymbol, __ATOMIC_ACQUIRE);
  if (!name || !ours || !name->isEqualTo(ours)) return false;
  PianoDpuFlipRequest *r = static_cast<PianoDpuFlipRequest *>(request);
  *result = kIOReturnSuccess;
  if (!r || r->size < sizeof(PianoDpuFlipRequest) || r->version != kPianoDpuFlipVersion) {
    if (r && pianoDpuFlipResultFits(r->size)) r->result = kPianoDpuFlipVersionMismatch;
    *result = kIOReturnBadArgument;
    return true;
  }
  if (!__atomic_load_n(&gServing, __ATOMIC_ACQUIRE)) {   // not serving: nothing on the panel but the boot framebuffer
    r->result = r->surface ? kPianoDpuFlipOff : kPianoDpuFlipShown;
    r->latchUs = r->workUs = 0;
    r->latched = 0;
    r->latchTimeAbs = r->latchSeq = 0;
    return true;
  }
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  IOLockLock(lock);
  if (__atomic_load_n(&gPanelPaused, __ATOMIC_ACQUIRE)) {
    r->result = kPianoDpuFlipPaused;
    r->latchUs = r->workUs = 0;
    r->latched = 0;
    r->latchTimeAbs = r->latchSeq = 0;
    IOLockUnlock(lock);
    return true;
  }
  struct LastIdleCursor {
    bool valid = false;
    const void *surface = nullptr;
    uint64_t offset = 0;
    int32_t srcX = 0, srcY = 0, srcW = 0, srcH = 0;
    int32_t dstX = 0, dstY = 0;
    bool matches(const PianoDpuFlipRequest &r) const
    {
      return valid && surface == r.cursorSurface && offset == r.cursorOffset &&
             srcX == r.cursorSrcX && srcY == r.cursorSrcY && srcW == r.cursorSrcW && srcH == r.cursorSrcH &&
             dstX == r.cursorDstX && dstY == r.cursorDstY;
    }
    void record(const PianoDpuFlipRequest &r)
    {
      valid = true;
      surface = r.cursorSurface;
      offset = r.cursorOffset;
      srcX = r.cursorSrcX;
      srcY = r.cursorSrcY;
      srcW = r.cursorSrcW;
      srcH = r.cursorSrcH;
      dstX = r.cursorDstX;
      dstY = r.cursorDstY;
    }
    void clear() { *this = LastIdleCursor{}; }
  };
  static LastIdleCursor gLastIdleCursor;
  const bool before = gFlipper.watching();
  gFlipper.request(*r, reinterpret_cast<uintptr_t>(handoff) == kPianoDpuFlipProducerComplete);
  const bool after = gFlipper.watching();
  if (gFlipper.state != flip::State::ready) __atomic_store_n(&gServing, false, __ATOMIC_RELEASE);
  bool cursorChanged = false;
  if (r->result == kPianoDpuFlipShown) {
    if (r->flags & kPianoDpuFlipFlagCursorPresent) {
      if (!gLastIdleCursor.matches(*r)) {
        gLastIdleCursor.record(*r);
        cursorChanged = true;
      }
    } else {
      gLastIdleCursor.clear();
    }
  }
  IOLockUnlock(lock);
  if (r->result == kPianoDpuFlipShown) {
    if (cursorChanged) dpuSlicesIdleEvent(kDpuIdleCursor);
    else if (r->surface && r->latched && !(r->flags & kPianoDpuFlipFlagCursorOnlyReuse))
      dpuSlicesIdleEvent(kDpuIdleDirtyFrame);
  }
  if (after && !before) gWatch.kick();
  return true;
}

bool vsyncFunction(const OSSymbol *name, void *request, IOReturn *result)
{
  if (!name) return false;
  const OSSymbol *ours = __atomic_load_n(&gVsyncSymbol, __ATOMIC_ACQUIRE);
  if (ours ? !name->isEqualTo(ours) : !name->isEqualTo(kPianoDpuVsyncFunction)) return false;
  PianoDpuVsyncRequest *r = static_cast<PianoDpuVsyncRequest *>(request);
  if (!r || r->size < sizeof(PianoDpuVsyncRequest) || r->version != kPianoDpuVsyncVersion) {
    *result = kIOReturnBadArgument;
    return true;
  }
  if (!ensureIntrLock()) {
    *result = kIOReturnNoMemory;
    return true;
  }
  *result = kIOReturnSuccess;
  gHw.withIntrLock([&] {
    const bool serving = __atomic_load_n(&gServing, __ATOMIC_ACQUIRE);
    const bool paused = __atomic_load_n(&gPanelPaused, __ATOMIC_ACQUIRE);
    const bool live = serving && !paused && gHw.irqLive();
    switch (r->op) {
      case kPianoDpuVsyncRegister:
        gVsyncCallback = r->callback;
        gVsyncContext = r->context;
        if (!r->callback) {
          gFlipper.vblankKeepFrames = 0;
          gFlipper.vblank.idleLeft = 0;
          if (!gFlipper.vblank.flipBusy && gFlipper.vblank.enabled) {
            gFlipper.vblank.enabled = false;
            gFlipper.intrEn &= ~flip::kVsyncIntf1;
            if (!paused && !gIrqGate.isSuppressed() && gHw.mdss && gFlipper.state == flip::State::ready) {
              wr32(gHw.mdss + uintptr_t(kMdp + kTopIntrEn - kMdss), gFlipper.intrEn);
              dsb();
            }
          }
        }
        break;
      case kPianoDpuVsyncActivity: {
        const uint32_t defaultFrames = kPianoDpuVsyncOffDelayMs * (kModes[0].hz ? kModes[0].hz : 120u) / 1000u;
        const uint32_t frames = r->idleFrames ? r->idleFrames : defaultFrames;
        gFlipper.vblankKeepFrames = frames;
        if (live && gFlipper.vblank.activity(frames)) {
          wr32(gHw.mdss + uintptr_t(kMdp + flip::kTopIntrClear - kMdss), flip::kVsyncIntf1);
          gFlipper.intrEn |= flip::kVsyncIntf1;
          wr32(gHw.mdss + uintptr_t(kMdp + kTopIntrEn - kMdss), gFlipper.intrEn);
          dsb();
        }
        break;
      }
      case kPianoDpuVsyncDisable:
        gFlipper.vblankKeepFrames = 0;
        gFlipper.vblank.idleLeft = 0;
        if (!gFlipper.vblank.flipBusy && gFlipper.vblank.enabled) {
          gFlipper.vblank.enabled = false;
          gFlipper.intrEn &= ~flip::kVsyncIntf1;
          if (!paused && !gIrqGate.isSuppressed() && gHw.mdss && gFlipper.state == flip::State::ready) {
            wr32(gHw.mdss + uintptr_t(kMdp + kTopIntrEn - kMdss), gFlipper.intrEn);
            dsb();
          }
        }
        break;
      case kPianoDpuVsyncQuery:
        break;
      default:
        *result = kIOReturnBadArgument;
        return;
    }
    r->timestampAbs = gVsyncTimeAbs;
    r->seq = gVsyncSeq;
    r->irqLive = live ? 1u : 0u;
    r->active = gFlipper.vblank.enabled ? 1u : 0u;
  });
  return true;
}

bool flipStatsSnapshot(flip::Stats &stats, flip::CleanQualification &clean)
{
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (!lock) return false;
  IOLockLock(lock);
  stats = gFlipper.st;
  if (gFlipper.cfg.cleanSkip) {
    clean.policy = gFlipper.cfg.forceFullClean ? 0 : int(gFlipper.cfg.cleanSkipPolicy ? gFlipper.cfg.cleanSkipPolicy : 1u);
    clean.serving = gFlipper.state == flip::State::ready;
    clean.pendingUnderruns = flipPendingUnderruns(false);
  }
  IOLockUnlock(lock);
  return true;
}

namespace {

int cleanSkipSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  IOLockLock(lock);
  int value = gFlipper.cfg.forceFullClean ? 0 : int(gFlipper.cfg.cleanSkipPolicy ? gFlipper.cfg.cleanSkipPolicy : 1u);
  IOLockUnlock(lock);
  const int err = sysctl_handle_int(oid, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 0 && value != 1 && value != 2) return EINVAL;
  IOLockLock(lock);
  if (value == 0) {
    gFlipper.cfg.forceFullClean = true;
  } else {
    gFlipper.cfg.forceFullClean = false;
    gFlipper.cfg.cleanSkipPolicy = uint32_t(value);
  }
  ++gFlipper.st.cleanPolicyWrites;
  // Restart epoch qualification even for a slot that is idle during the control.
  flipInvalidateCleanEpochs();
  IOLockUnlock(lock);
  return 0;
}

void registerCleanSkipSysctl()
{
  static struct sysctl_oid oid;
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oid.oid_name = "piano_dpu_clean_skip";
  oid.oid_handler = cleanSkipSysctl;
  oid.oid_fmt = "I";
  oid.oid_descr = "PianoDpu WC-clean policy (0 full clean, 1 strict WC, 2 pmap-WC fallback)";
  oid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oid);
}

}  // namespace

bool flipDisplayRateVote(unsigned hz)
{
  if (hz != 120u && (hz != 60u || !__atomic_load_n(&gServing, __ATOMIC_ACQUIRE))) return false;
  OSDictionary *match = IOService::serviceMatching("MuyuThermal");
  if (!match) return false;
  IOService *thermal = IOService::copyMatchingService(match);
  match->release();
  if (!thermal) return false;
  bool sent = false;
  if (!thermal->isInactive()) {
    // Provision worst-case 1.0x uncompressed display bandwidth even with UBWC4 enabled:
    // high-entropy WebGL2/Canvas2D frames compress near 1.0x (plus metadata fetch), so
    // assuming 2.0x compression under-votes DDR/MM0 under heavy GPU contention.
    const uint64_t bwKbps = muyu_bus_calc_display_bw_kbps(kPanelWidth, kPanelHeight, 4u, hz, 100u);
    const uint64_t full = muyu_bus_calc_display_bw_kbps(kPanelWidth, kPanelHeight, 4u, 120u, 100u);
    const uint64_t peakKbps = idlerefresh::scanPeak(full);
    const uintptr_t flags = 1u;  // active, no LLCC requirement
    if (const OSSymbol *sym = OSSymbol::withCStringNoCopy("muyu-bus-vote")) {
      sent = thermal->callPlatformFunction(sym, false,
                                           reinterpret_cast<void *>(uintptr_t(MUYU_BUS_CLIENT_DISPLAY)),
                                           reinterpret_cast<void *>(uintptr_t(bwKbps)),
                                           reinterpret_cast<void *>(uintptr_t(peakKbps)),
                                           reinterpret_cast<void *>(flags)) == kIOReturnSuccess;
      sym->release();
    }
  }
  thermal->release();
  return sent;
}

void flipRun(IOService *owner, const Survey &s, const SmmuSurvey &m, uint32_t smmuLevel)
{
  const auto bootArg = [](const char *name, uint32_t fallback) -> uint32_t {
    MuyuConfig::Options opts;
    opts.adtPath = "/arm-io/dpu";
    return MuyuConfig::get(name, fallback, opts);
  };
  gOwner = owner;
  flip::Config &cfg = gFlipper.cfg;
  cfg.level = bootArg("piano-dpu-flip", 4);
  if (cfg.level < 1) cfg.level = 1;
  if (cfg.level > 4) cfg.level = 4;
  cfg.irq = bootArg("piano-dpu-irq", 1) != 0;
  cfg.clean = bootArg("piano-dpu-clean", 1);
  if (cfg.clean > 2) cfg.clean = 2;
  cfg.cleanSkipPolicy = flip::readCleanSkip(cfg.level, bootArg);
  cfg.cleanSkip = cfg.cleanSkipPolicy != 0;
  cfg.flush = bootArg("piano-dpu-flush", 0);
  cfg.underrun = bootArg("piano-dpu-underrun", 1) != 0;
  cfg.latchMs = bootArg("piano-dpu-latch", 84);
  if (cfg.latchMs < 10) cfg.latchMs = 10;
  if (cfg.latchMs > 500) cfg.latchMs = 500;
  cfg.summaryS = bootArg("piano-dpu-status", 0) ? 60 : 0;
  cfg.watchS = bootArg("piano-dpu-watch", 10);
  if (cfg.watchS > 3600) cfg.watchS = 3600;
  cfg.cleanThreads = bootArg("piano-dpu-clean-threads", 2);
  if (cfg.cleanThreads < 1) cfg.cleanThreads = 1;
  if (cfg.cleanThreads > kMaxCleanThreads) cfg.cleanThreads = kMaxCleanThreads;
  if ((cfg.cleanThreads > 1 || cfg.level == 4) && !gCleanLock) gCleanLock = IOLockAlloc();   // level 4: the sysctl may raise it
  if (!gCleanLock) cfg.cleanThreads = 1;
  else if (cfg.cleanThreads > 1) ensureCleanWorkers(cfg.cleanThreads - 1);
  cfg.cadenceS = bootArg("piano-dpu-cadence", cfg.summaryS ? 10 : 0);
  if (cfg.cadenceS > 3600) cfg.cadenceS = 3600;
  cfg.cursorEnabled = bootArg("piano-dpu-cursor", 1) != 0;
  cfg.ubwcEnabled = bootArg("piano-dpu-ubwc", 2) != 0;
  cfg.cursorDiagnostics = bootArg("piano-dpu-cursor-diagnostics", 0) != 0;
  cfg.cursorRewriteCtl = bootArg("piano-dpu-cursor-rewrite-ctl", 0) != 0;
  cfg.cursorCopyQos = bootArg("piano-dpu-cursor-copy-qos", 0) != 0;
  cfg.cursorFullClean = bootArg("piano-dpu-cursor-full-clean", 0) != 0;
  cfg.cursorStraightAlpha =
      bootArg("piano-dpu-cursor-straight-alpha", 1) != 0 && bootArg("piano-dpu-cursor-premul-alpha", 0) == 0;
  cfg.cursorWarmupUbwcFlips = bootArg("piano-dpu-cursor-warmup", cursor::kDefaultUbwcWarmupFlips);
  if (cfg.cursorWarmupUbwcFlips > 256u) cfg.cursorWarmupUbwcFlips = 256u;
  cfg.cursorLab = bootArg("piano-dpu-cursor-lab", 0) != 0;
  cfg.directScanout.enabled = bootArg("piano-dpu-direct-scanout", 0) != 0;
  cfg.yuvQseed.yuvEnabled = bootArg("piano-dpu-yuv", 0) != 0;
  cfg.yuvQseed.qseedExactEnabled = bootArg("piano-dpu-qseed-exact", 0) != 0;
  cfg.compose.multiLayerEnabled = bootArg("piano-dpu-multilayer", 0) != 0;
  cfg.compose.reserveExternalDpPipes = true;
  cfg.compose.strictVigForUbwc = true;
  cfg.v3DirectScanoutLive = cfg.directScanout.enabled;
  cfg.v3YuvLive = cfg.yuvQseed.yuvEnabled;
  cfg.v3QseedExactLive = cfg.yuvQseed.qseedExactEnabled;
  cfg.v3MultiLayerLive = cfg.compose.multiLayerEnabled;
  cfg.cursorRewriteCtlLive = cfg.cursorRewriteCtl;
  cfg.cursorCopyQosLive = cfg.cursorCopyQos;
  cfg.cursorFullCleanLive = cfg.cursorFullClean;
  cfg.cursorEnabledLive = cfg.cursorEnabled;
  cfg.cursorPipeLive = 0;
  cfg.cursorPipe = 0;
  cfg.runtimeControlsInitialized = true;
  gHw.cleanPolicy = cfg.clean;
  gHw.cleanSkip = cfg.cleanSkip;
  gHw.cleanThreads = cfg.cleanThreads;
  if (cfg.level == 4) registerCleanThreadsSysctl(&gHw.cleanThreads, &cfg.cleanThreads);
  if (cfg.level == 4) registerV3GateSysctls(&cfg);
  if (cfg.level == 4 && (cfg.cursorEnabled || cfg.cursorLab)) registerCursorControlSysctls(&cfg);
  stage(6, "B1b: zero-copy flips");
  note("B1b: piano-dpu-flip=%u irq=%u clean=%u flush=%#x underrun=%u latch=%u ms watch=%u s smmu=%u clean-threads=%u cadence=%u s cursor=%u ubwc=%u multilayer=%u cursor-diag=%u cursor-rewrite-ctl=%u cursor-copy-qos=%u cursor-full-clean=%u cursor-blend=%s cursor-warmup=%u cursor-lab=%u",
       cfg.level, cfg.irq, cfg.clean, cfg.flush, cfg.underrun, cfg.latchMs, cfg.watchS, smmuLevel, cfg.cleanThreads, cfg.cadenceS,
       cfg.cursorEnabled, cfg.ubwcEnabled, cfg.compose.multiLayerEnabled, cfg.cursorDiagnostics, cfg.cursorRewriteCtl, cfg.cursorCopyQos, cfg.cursorFullClean,
       cfg.cursorStraightAlpha ? "straight(0x602)" : "premul(0x600)", cfg.cursorWarmupUbwcFlips, cfg.cursorLab);
  IOMemoryMap *mdss = mapIo(kMdss, kMdp + kMdpBytes - kMdss);
  if (!mdss) {
    stage(-6, "B1b: the MDSS/DPU block does not map");
    publish("failed: no mapping");
    return;
  }
  IOMemoryMap *p0 = nullptr, *pb = nullptr;
  auto discardMaps = [&]() {
    gHw.mdss = gHw.smmu0 = gHw.bank = 0;
    OSSafeReleaseNULL(p0);
    OSSafeReleaseNULL(pb);
    OSSafeReleaseNULL(mdss);
  };
  gHw.mdss = uintptr_t(mdss->getVirtualAddress());
  // The SMMU pages: page 0, and the bank the survey found for stream 0x800 (its page is the only one ever stored to).
  bool identity = false;
  const SmmuEntry *e = nullptr;
  for (unsigned i = 0; i < m.count && !e; ++i)
    if (smrCovers(m.found[i].smr, kStreamDpu)) e = &m.found[i];
  if (cfg.level >= 3 && e && !m.error && ((e->s2cr >> 16) & 3u) == 0 && (e->s2cr & 0xffu) < m.banks) {
    p0 = mapIo(kSmmu, 0x1000);
    gHw.bankOff = (m.pages + (e->s2cr & 0xffu)) * 4096;
    pb = gHw.bankOff + 0x1000 <= kSmmuBytes ? mapIo(kSmmu + gHw.bankOff, 0x1000) : nullptr;
    if (!p0 || !pb) {
      discardMaps();
      stage(-6, "B1b: the SMMU's page 0 or the DPU bank's page does not map");
      publish("failed: SMMU pages");
      return;
    }
    gHw.smmu0 = uintptr_t(p0->getVirtualAddress());
    gHw.bank = uintptr_t(pb->getVirtualAddress());
    if (route(m) == Route::bankOn) {
      if (smmuLevel >= 3) {
        unsigned walks = 0;
        uint64_t bad = 0;
        identity = flip::splashIdentity(e->bank, tableLoad64, &walks, &bad);
        // The walk is the only consumer of these temporary page mappings.
        while (gTablePageCount) {
          auto &page = gTablePages[--gTablePageCount];
          OSSafeReleaseNULL(page.map);
          page.pa = 0;
        }
        if (identity) note("B1b: the boot loader's tables map the boot framebuffer to itself (%u walks)", walks);
        else note("B1b: the boot loader's tables do NOT map the boot framebuffer to itself (first at iova %#llx, %u walks)", (unsigned long long)bad, walks);
      } else {
        note("B1b: the DPU's bank translates (the boot loader's tables): piano-dpu-smmu=3 walks them before it is taken over");
      }
    }
  }
  IOLock *lock = flipTransactionLock();
  const OSSymbol *symbol = OSSymbol::withCStringNoCopy(kPianoDpuFlipFunction);
  const OSSymbol *vsyncSym = OSSymbol::withCStringNoCopy(kPianoDpuVsyncFunction);
  if (!lock || !ensureIntrLock() || !symbol || !vsyncSym) {
    OSSafeReleaseNULL(symbol);
    OSSafeReleaseNULL(vsyncSym);
    discardMaps();
    stage(-6, "B1b: no lock");
    publish("failed: no lock");
    return;
  }
  __atomic_store_n(&gSymbol, symbol, __ATOMIC_RELEASE);
  __atomic_store_n(&gVsyncSymbol, vsyncSym, __ATOMIC_RELEASE);
  if (cfg.cleanSkip) {
    registerCleanSkipSysctl();
    note("piano-dpu-clean-skip=%u: %s; machdep.piano_dpu_clean_skip selects 0/1/2",
         cfg.cleanSkipPolicy,
         cfg.cleanSkipPolicy == 2u ? "pmap-WC policy" : "strict WC policy");
  }
  gFlipper.pages = static_cast<uint64_t *>(IOMalloc(smmu::kSlotPages * sizeof(uint64_t)));   // kept for the boot
  stage(7, cfg.level == 1 ? "B1b step 1: the boot framebuffer's addresses flushed again"
           : cfg.level == 2 ? "B1b step 2: the boot framebuffer shifted by 64 rows and back"
           : cfg.level == 3 ? "B1b step 3: the DPU's SMMU bank in place and a test pattern"
                            : "B1b step 4: the DPU's SMMU bank in place and flips for NativeGopDisplay");
  IOLockLock(lock);
  const bool ok = gFlipper.ladder(s, m, identity);
  const bool ready = gFlipper.state == flip::State::ready;
  IOLockUnlock(lock);
  note("B1b: %llu DPU stores, %llu SMMU stores (all to bank page %#x), %llu refused stores", (unsigned long long)gHw.stores,
       (unsigned long long)gHw.smmuStores, gHw.bankOff, (unsigned long long)gHw.refusedStores);
  char what[160];
  snprintf(what, sizeof what, "step %u %s%s%s", cfg.level, ok ? (ready ? "serving" : "passed") : "failed", gFlipper.failure ? ": " : "",
           gFlipper.failure ? gFlipper.failure : "");
  publish(what);
  if (!ok) {
    stage(-7, "B1b: a step failed (the lines above say which); the boot framebuffer stays");
    return;
  }
  stage(8, ready ? "B1b: serving" : "B1b: done");
  if (!ready) return;
  __atomic_store_n(&gServing, true, __ATOMIC_RELEASE);
  bool busVoteSent = flipDisplayRateVote(120u);
  // The watch: every piano-dpu-watch s while a surface is on the panel, else asleep until one is (an idle desktop on the boot
  // framebuffer wakes nothing here).
  for (;;) {
    const uint32_t seen = gWatch.now();   // before the look: a surface shown after it wakes the wait below
    IOLockLock(lock);
    const bool paused = __atomic_load_n(&gPanelPaused, __ATOMIC_ACQUIRE);
    if (!paused) gFlipper.watch();
    const bool watching = !paused && gFlipper.watching();
    const bool failed = gFlipper.state == flip::State::failed;
    bool labRearmed = false;
    if (failed && gFlipper.cfg.cursorLab && gFlipper.revertComplete &&
        __atomic_exchange_n(&gFlipper.cfg.cursorRearmPending, 0u, __ATOMIC_ACQ_REL)) {
      gFlipper.state = flip::State::off;
      gFlipper.failure = nullptr;
      gFlipper.revertComplete = false;
      gFlipper.rearmDeferredLogged = false;
      gFlipper.cursorFaults.resetAll();
      gFlipper.consecutiveNonCursorUnderruns = 0;
      gFlipper.wakeGraceFlips = 0;
      labRearmed = gFlipper.ladder(s, m, identity);
      note("B1b: cursor lab rearm %s", labRearmed ? "ready" : "failed");
    }
    const bool failedAfterRearm = gFlipper.state == flip::State::failed;
    if (labRearmed) __atomic_store_n(&gServing, true, __ATOMIC_RELEASE);
    if (failedAfterRearm) __atomic_store_n(&gServing, false, __ATOMIC_RELEASE);
    IOLockUnlock(lock);
    if (labRearmed) busVoteSent = flipDisplayRateVote(120u);
    if (!busVoteSent && !failedAfterRearm) busVoteSent = flipDisplayRateVote(120u);
    if (failedAfterRearm && !labRearmed) {
      // Panel remains awake scanning the linear boot framebuffer after B1b revert: keep the
      // uncompressed active display bus vote instead of dropping it to zero.
      if (busVoteSent) flipDisplayRateVote(120u);
      IOLockLock(lock);
      gFlipper.summary(true);
      IOLockUnlock(lock);
      snprintf(what, sizeof what, "off for the boot: %s", gFlipper.failure ? gFlipper.failure : "?");
      publish(what);
      stage(-8, "B1b: off for the boot (copies); the revert lines above say why");
      return;
    }
    gWatch.wait(seen, watching ? cfg.watchS * 1000 : 3600u * 1000);
  }
}

}  // namespace pianodpu
