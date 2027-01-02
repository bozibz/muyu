// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone ADSP + PMIC GLINK ("PMIC_RTR_ADSP_APPS") + UCSI/PAN runtime for Xiaomi Pad 7 Pro
// (muyu, SM8635 cliffs). Boots DTB (PAS 36) & ADSP (PAS 1) from modem_a/modem_b /image via NativeUfs,
// brings up SMEM, SMP2P, AOSS QMP load_state "adsp", RPMh lcx.lvl/lmx.lvl proxy votes, IPCC SPI 229
// (with polling fallback), and GLINK PMIC_RTR_ADSP_APPS driven by PmicGlinkUcsi.
#include "MuyuAdspGlink.h"
#include "MuyuAdspBoot.h"
#include "AdspRailHandover.h"
#include "AdspSleepState.h"
#include "CliffsDdrStats.h"
#include "AdspPowerClients.h"
#include "CliffsVxMonitor.h"
#include "AudioChannel.h"
#include "PmicChannel.h"
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMessage.h>
#include <libkern/c++/OSSymbol.h>
#include <LogLine.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <stdarg.h>
#include <sys/errno.h>

extern "C" {
boolean_t pmap_valid_address(uint64_t addr);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router);
IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled);
struct piano_rpmh_cmd {
  uint32_t addr;
  uint32_t data;
  uint32_t wait;
};
int piano_rpmh_write_batch(uint32_t state, const struct piano_rpmh_cmd *cmds, uint32_t count);
int piano_rpmh_set_adsp_handover(bool ready);
int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);
void thread_set_thread_name(thread_t thread, const char *name);
#include "MuyuAdspHw.h"
#include "MuyuAdspFirmware.h"
#include "MuyuSensorsBoard.h"
#include "FatVolume.h"
#include "QcomFastrpcProto.h"
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomQmp.h"
#include "QcomQrtr.h"
#include "QcomRpmh.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "SensorsLoad.h"
#include "SensorsRpc.h"
#include "Sm8750Scm.h"
}
#define SM8750_SCM_LOCK_KERNEL
#include <Sm8750ScmLock.h>
#include <Sm8750SmmuLock.h>
#include "SmmuStream.h"
#include "AdspProgress.h"

namespace muyuadsp {

namespace {

constexpr uint32_t kIpccConfig = 0x08u, kIpccClearOnRecvRd = 1u << 0;
constexpr uint32_t kIpccSend = 0x0cu, kIpccRecvId = 0x10u;
constexpr uint32_t kIpccRecvEnable = 0x14u, kIpccRecvDisable = 0x18u, kIpccRecvClear = 0x1cu;
constexpr uint32_t kIpccNone = 0xffffffffu;

constexpr uint32_t ipccId(uint32_t client, uint32_t signal) { return (client << 16) | (signal & 0xffffu); }

constexpr uint32_t kEvSmp2p = 1u << 0;
constexpr uint32_t kEvGlink = 1u << 1;
constexpr uint32_t kEvAop = 1u << 2;
constexpr uint32_t kEvSend = 1u << 4;
constexpr uint32_t kEvStop = 1u << 5;

constexpr uint32_t kPmicIntentSize = 1024u;
constexpr uint32_t kPmicIntentCount = 8u;

MuyuAdspConfig buildAdspConfig()
{
  MuyuAdspConfig cfg;
  cfg.stopStep = adspBootArg("piano-usbhost-adsp-stop", 0);
  cfg.qmp = adspBootArg("piano-usbhost-adsp-qmp", 1) != 0;
  cfg.rpmh = adspBootArg("piano-usbhost-adsp-rpmh", 1) != 0;
  cfg.mapMode = adspBootArg("piano-usbhost-adsp-map", 0);
  if (cfg.mapMode > 2) cfg.mapMode = 0;
  if (!PE_parse_boot_argn("piano-usbhost-adsp-fw", cfg.fwDir, sizeof cfg.fwDir)) cfg.fwDir[0] = 0;
  return cfg;
}

MuyuAdspConfig gCfg;
struct Window {
  IOMemoryMap *map = nullptr;
  volatile uint8_t *va = nullptr;
};

bool mapWindow(Window &w, uint64_t base, uint64_t size, IOOptionBits cache = kIOMapInhibitCache)
{
  if (w.va) return true;
  IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
  w.map = memory ? memory->map(kIOMapAnywhere | cache) : nullptr;
  if (memory) memory->release();
  w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
  return w.va != nullptr;
}

void unmapWindow(Window &w)
{
  if (w.map) w.map->release();
  w = {};
}

uint32_t rd(const Window &w, uint64_t at)
{
  uint32_t v = 0;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(w.va + at) : "memory");
  return v;
}
void wr(const Window &w, uint64_t at, uint32_t value)
{
  __asm__ volatile("str %w0, [%1]" : : "r"(value), "r"(w.va + at) : "memory");
  __asm__ volatile("dsb sy" : : : "memory");
}

void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void say(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  erhai_log::vlogf("MuyuAdspCore: ", fmt, ap);
  va_end(ap);
}

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000ULL;
}

uint64_t nowUs(void *)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000ULL;
}

void sleepUs(void *, uint32_t us)
{
  if (us >= 1000u) IOSleep(us / 1000u);
  else IODelay(us);
}

// ---- shared status & protocol state ----
IOLock *gStateLock = nullptr;
IOLock *gScmLock = nullptr;
IOLock *gQmpTxLock = nullptr;
MuyuAdspStatus gStatus;
// serviceGlink drops gStateLock before running the charger policy. Its
// synchronous send must rejoin the same critical section as ssrSend,
// sendAudio, QRTR and qcom_glink_poll (including protocol replies).
struct PmicTxGuard {
  PmicTxGuard() { IOLockLock(gStateLock); }
  ~PmicTxGuard() { IOLockUnlock(gStateLock); }
  PmicTxGuard(const PmicTxGuard &) = delete;
  PmicTxGuard &operator=(const PmicTxGuard &) = delete;
};
PmicChannel<PmicTxGuard> gPmic;

Window gSmemW, gMutex, gIpcc, gAoss, gRsc;
QcomSmem gSmem;
QcomSmemPartition gPart;
bool gHavePart = false;
QcomSmp2p gP2p;
int gStopEntry = -1;
bool gSleepStateRequested = false, gSleepStateLive = false;
AdspSleepState gSleepState;
CliffsVxMonitor gVx;
void publishSleepState();
QcomQmp gQmp;
QcomGlink gGlink;
QcomGlinkChannel *gPmicChannel = nullptr;
uint8_t gPmicStorage[kPmicIntentSize * kPmicIntentCount];
// A diagnostic channel only. No transport registration in ordinary boots.
static bool gReadPowerClients;
// The worker updates gRails outside gStateLock. The platform callback only
// consumes the published result after both proxy votes have been released.
static bool gPowerHandoverReady;
static QcomGlinkChannel *gSleepMon;
static uint8_t gSleepMonStorage[2 * AdspPowerClients::kBytes];
static AdspPowerClients::Report gPowerClients;
static uint32_t gPowerPeer;
static bool gPowerRequested, gPowerPending, gPowerReceived;
bool gGlinkStarted = false;
bool gDoorbellsOn = false;
bool gIrqAttached = false;
uint32_t gIrqActive, gIrqBlocked = 1;
IpccDemuxTable gIpccDemux;
bool gOwnDtb, gOwnDsp;
uint32_t gSurveyBusy;
GlinkProgress gLinkProgress;
volatile uint32_t gPending = 0;
volatile uint32_t gStopRequested = 0;
volatile uint32_t gStarted = 0;
uint32_t gCurrentStep = 0;

bool stopRequested() { return __atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE) != 0; }

void noteText(const char *prefix, const char *text)
{
  if (!gStateLock) return;
  IOLockLock(gStateLock);
  snprintf(gStatus.text, sizeof gStatus.text, "%s%s", prefix ? prefix : "", text ? text : "");
  IOLockUnlock(gStateLock);
}

void setStage(int32_t s)
{
  if (gStateLock) IOLockLock(gStateLock);
  gStatus.stage = s;
  if (gStateLock) IOLockUnlock(gStateLock);
  say("step %d done: %s", s, muyu_adsp_stage_name(s));
}

void failStage(int32_t s, int32_t err)
{
  char copy[96];
  if (gStateLock) IOLockLock(gStateLock);
  gStatus.error = err;
  gStatus.stage = -s;
  strlcpy(copy, gStatus.text, sizeof copy);
  if (gStateLock) IOLockUnlock(gStateLock);
  say("FAILED at step %d (%s): error %d%s%s", s, muyu_adsp_stage_name(s), err, copy[0] ? ", " : "", copy);
}

bool beginStep(int32_t step, const char *detail)
{
  if (stopRequested()) return false;
  if (gCfg.stopStep && step >= static_cast<int32_t>(gCfg.stopStep)) {
    say("step %d (%s) stopped by piano-usbhost-adsp-stop=%u", step, muyu_adsp_stage_name(step), gCfg.stopStep);
    return false;
  }
  gCurrentStep = static_cast<uint32_t>(step);
  say("step %d (%s): begin%s%s", step, muyu_adsp_stage_name(step), detail[0] ? ": " : "", detail);
  return true;
}

void wake(uint32_t bits)
{
  __atomic_fetch_or(&gPending, bits, __ATOMIC_RELEASE);
  thread_wakeup_prim((event_t)(uintptr_t)&gPending, FALSE, THREAD_AWAKENED);
}

// Sleep up to ms, waking immediately on muyu_adsp_request_stop() without polling MMIO.
void sleepStoppableMs(uint32_t ms)
{
  if (!ms || stopRequested()) return;
  uint64_t deadline = 0;
  clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
  while (!stopRequested()) {
    assert_wait_deadline((event_t)(uintptr_t)&gPending, THREAD_UNINT, deadline);
    if (stopRequested()) {
      clear_wait(current_thread(), THREAD_AWAKENED);
      return;
    }
    if (thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT) return;
  }
}

// Primary interrupt handler for IPCC SPI 229 (INTID 261): no locks, no allocation, no logs.
void ipccIrq(void *)
{
  __atomic_add_fetch(&gIrqActive, 1u, __ATOMIC_SEQ_CST);
  if (__atomic_load_n(&gIrqBlocked, __ATOMIC_SEQ_CST)) {
    __atomic_sub_fetch(&gIrqActive, 1u, __ATOMIC_SEQ_CST);
    return;
  }
  uint32_t bits = 0;
  for (unsigned n = 0; n < 32u; ++n) {
    const uint32_t id = rd(gIpcc, kIpccRecvId);
    if (id == kIpccNone) break;
    if (id == ipccId(MUYU_ADSP_IPCC_CLIENT_LPASS, MUYU_ADSP_IPCC_SIG_SMP2P)) {
      bits |= kEvSmp2p;
      wr(gIpcc, kIpccRecvClear, id);
    } else if (id == ipccId(MUYU_ADSP_IPCC_CLIENT_LPASS, MUYU_ADSP_IPCC_SIG_GLINK_QMP)) {
      bits |= kEvGlink;
      wr(gIpcc, kIpccRecvClear, id);
    } else if (id == ipccId(MUYU_ADSP_IPCC_CLIENT_AOP, MUYU_ADSP_IPCC_SIG_GLINK_QMP)) {
      bits |= kEvAop;
      wr(gIpcc, kIpccRecvClear, id);
    } else {
      wr(gIpcc, kIpccRecvClear, id);
      if (!gIpccDemux.dispatch(id)) wr(gIpcc, kIpccRecvDisable, id);
    }
  }
  if (bits) {
    __atomic_fetch_add(&gStatus.doorbells, 1u, __ATOMIC_RELAXED);
    wake(bits);
  }
  __atomic_sub_fetch(&gIrqActive, 1u, __ATOMIC_SEQ_CST);
}

bool glinkRxPending()
{
  return gGlinkStarted && gGlink.rx.data && !gGlink.broken &&
         gLinkProgress.unread(*gGlink.rx.head, *gGlink.rx.tail);
}

uint32_t pollHardware()
{
  uint32_t bits = 0;
  if (gDoorbellsOn && gIpcc.va) {
    for (unsigned n = 0; n < 32u; ++n) {
      const uint32_t id = rd(gIpcc, kIpccRecvId);
      if (id == kIpccNone) break;
      wr(gIpcc, kIpccRecvClear, id);
      if (id == ipccId(MUYU_ADSP_IPCC_CLIENT_LPASS, MUYU_ADSP_IPCC_SIG_SMP2P)) bits |= kEvSmp2p;
      else if (id == ipccId(MUYU_ADSP_IPCC_CLIENT_LPASS, MUYU_ADSP_IPCC_SIG_GLINK_QMP)) bits |= kEvGlink;
      else if (id == ipccId(MUYU_ADSP_IPCC_CLIENT_AOP, MUYU_ADSP_IPCC_SIG_GLINK_QMP)) bits |= kEvAop;
      else (void)gIpccDemux.dispatch(id);
    }
    if (bits) __atomic_fetch_add(&gStatus.doorbells, 1u, __ATOMIC_RELAXED);
  }
  if (glinkRxPending()) bits |= kEvGlink;
  return bits;
}

uint32_t waitEvents(uint32_t ms)
{
  uint32_t waitMs = ms;
  if (!gIrqAttached && (!waitMs || waitMs > 20u)) waitMs = 20u;

  uint32_t bits = __atomic_exchange_n(&gPending, 0u, __ATOMIC_ACQ_REL);
  if (!gIrqAttached) bits |= pollHardware();
  else if (glinkRxPending()) bits |= kEvGlink;
  if (stopRequested()) bits |= kEvStop;
  if (bits) return bits;

  if (waitMs) {
    uint64_t deadline = 0;
    clock_interval_to_deadline(waitMs, kMillisecondScale, &deadline);
    assert_wait_deadline((event_t)(uintptr_t)&gPending, THREAD_UNINT, deadline);
  } else {
    assert_wait((event_t)(uintptr_t)&gPending, THREAD_UNINT);
  }

  bits = __atomic_exchange_n(&gPending, 0u, __ATOMIC_ACQ_REL);
  if (glinkRxPending()) bits |= kEvGlink;
  if (stopRequested()) bits |= kEvStop;
  if (bits) {
    clear_wait(current_thread(), THREAD_AWAKENED);
    return bits;
  }

  const wait_result_t r = thread_block(THREAD_CONTINUE_NULL);
  bits = __atomic_exchange_n(&gPending, 0u, __ATOMIC_ACQ_REL);
  if (glinkRxPending()) bits |= kEvGlink;
  if (stopRequested()) bits |= kEvStop;
  if (r == THREAD_AWAKENED || bits) return bits;
  // The primary handler owns IPCC RECV_ID/CLEAR when attached. Revisit
  // shared queues on the handshake deadline without stealing its events.
  if (gIrqAttached && gGlinkStarted && gLinkProgress.nextWait(nowMs(), 0u))
    return kEvAop | kEvSmp2p | kEvGlink;
  const uint32_t polled = pollHardware();
  return polled ? polled : (kEvAop | kEvSmp2p | kEvGlink);
}

void ring(uint32_t client, uint32_t signal) { wr(gIpcc, kIpccSend, ipccId(client, signal)); }
void kickAop(void *) { ring(MUYU_ADSP_IPCC_CLIENT_AOP, MUYU_ADSP_IPCC_SIG_GLINK_QMP); }
void kickGlink(void *)
{
  // Publish the new FIFO cursor before notifying the remote processor.
  __asm__ volatile("dmb oshst" ::: "memory");
  ring(MUYU_ADSP_IPCC_CLIENT_LPASS, MUYU_ADSP_IPCC_SIG_GLINK_QMP);
}
void kickSmp2p() { ring(MUYU_ADSP_IPCC_CLIENT_LPASS, MUYU_ADSP_IPCC_SIG_SMP2P); }

// ---- SMEM & TCSR hardware mutex ----
bool lockSmem()
{
  for (unsigned i = 0; i < 1000u; ++i) {
    wr(gMutex, 0, 1u);
    if (rd(gMutex, 0) == 1u) return true;
    IODelay(10);
  }
  return false;
}
void unlockSmem() { wr(gMutex, 0, 0u); }

int allocItem(uint16_t id, uint32_t size)
{
  if (!lockSmem()) return -16;
  const int rc = qcom_smem_alloc(&gSmem, &gPart, id, size);
  unlockSmem();
  return rc == QcomSmemExists ? 0 : rc;
}

volatile uint8_t *item(uint16_t id, uint32_t *size)
{
  uint32_t at = 0, bytes = 0;
  if (!gHavePart || qcom_smem_find(&gSmem, &gPart, id, &at, &bytes)) return nullptr;
  if (size) *size = bytes;
  return gSmemW.va + at;
}

void readCrashReason(char *out, size_t capacity)
{
  QcomSmemPartition global;
  uint32_t at = 0, size = 0;
  out[0] = 0;
  if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) ||
      qcom_smem_find(&gSmem, &global, MUYU_ADSP_ITEM_CRASH, &at, &size) || !size)
    return;
  size_t n = 0;
  for (; n + 1 < capacity && n < size; ++n) {
    const char c = static_cast<char>(gSmemW.va[at + n]);
    if (!c) break;
    out[n] = (c >= 32 && c < 127) ? c : '.';
  }
  out[n] = 0;
}

void noteCrash()
{
  char text[80];
  readCrashReason(text, sizeof text);
  if (text[0]) {
    noteText("crash: ", text);
    say("crash reason: %s", text);
  }
  if (gStateLock) {
    IOLockLock(gStateLock);
    strlcpy(gStatus.crash, text, sizeof gStatus.crash);
    IOLockUnlock(gStateLock);
  }
}

bool mapAll(int *whichOut)
{
  int which = 0;
  if (!mapWindow(gSmemW, MUYU_ADSP_SMEM, MUYU_ADSP_SMEM_SIZE)) which = 1;
  else if (!mapWindow(gMutex, MUYU_ADSP_MUTEX, 0x1000)) which = 2;
  else if (!mapWindow(gIpcc, MUYU_ADSP_IPCC, 0x1000)) which = 3;
  else if (!mapWindow(gAoss, MUYU_ADSP_AOSS, 0x1000)) which = 4;
  else if (!mapWindow(gRsc, MUYU_ADSP_RSC_DRV, 0x10000)) which = 5;
  if (whichOut) *whichOut = which;
  if (which) return false;
  gSmem = {gSmemW.va, MUYU_ADSP_SMEM_SIZE};
  return true;
}

void surveyImpl(MuyuAdspSurvey *s)
{
  *s = {};
  s->slave = -1;
  s->partition = qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, MUYU_ADSP_REMOTE_PID, &gPart);
  gHavePart = (s->partition == 0);
  if (gHavePart) {
    const uint16_t ids[5] = {MUYU_ADSP_ITEM_SMP2P_IN, MUYU_ADSP_ITEM_SMP2P_OUT, MUYU_ADSP_ITEM_GLINK_DESC,
                             MUYU_ADSP_ITEM_GLINK_TX, MUYU_ADSP_ITEM_GLINK_RX};
    for (unsigned i = 0; i < 5u; ++i) {
      if (item(ids[i], nullptr)) s->items |= 1u << i;
    }
  }
  QcomSmemPartition global;
  if (!qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global)) s->items |= 1u << 9;
  if (volatile uint8_t *in = item(MUYU_ADSP_ITEM_SMP2P_IN, nullptr)) {
    QcomSmp2p view = {};
    view.in = reinterpret_cast<volatile uint32_t *>(in);
    view.local_pid = 0;
    view.remote_pid = MUYU_ADSP_REMOTE_PID;
    const int index = qcom_smp2p_check_in(view.in, 0, MUYU_ADSP_REMOTE_PID) ? -1 : qcom_smp2p_find_in(&view, "slave-kernel");
    if (index >= 0) s->slave = static_cast<int32_t>(qcom_smp2p_in_value(&view, index));
  }
  const uint32_t up = 0xffffu;
  s->aoss = ((rd(gAoss, 0) == 0x4d41494cu) ? (1u << 12) : 0u) |
            ((rd(gAoss, 0x0c) == up) ? (1u << 8) : 0u) |
            ((rd(gAoss, 0x24) == up) ? (1u << 9) : 0u) |
            ((rd(gAoss, 0x14) == up) ? (1u << 10) : 0u) |
            ((rd(gAoss, 0x2c) == up) ? (1u << 11) : 0u);
  s->rscId = rd(gRsc, 0);
  readCrashReason(s->crash, sizeof s->crash);
  if (gStateLock) IOLockLock(gStateLock);
  gStatus.slave = s->slave;
  strlcpy(gStatus.crash, s->crash, sizeof gStatus.crash);
  if (gStateLock) IOLockUnlock(gStateLock);
}

// ---- RPMh proxy votes ----
bool readCmdDb(uint8_t *copy)
{
  Window db = {};
  if (!mapWindow(db, MUYU_ADSP_CMD_DB, MUYU_ADSP_CMD_DB_SIZE)) return false;
  for (uint64_t i = 0; i < MUYU_ADSP_CMD_DB_SIZE; i += 4) {
    const uint32_t w = rd(db, i);
    memcpy(copy + i, &w, 4);
  }
  unmapWindow(db);
  return true;
}

QcomRpmhResource gLcx, gLmx;
// Only the transport worker advances this state, including SMP2P callbacks.
RailHandover gRails;
bool gBootedForHandover = false;
void publishRailState();

int writeBatch(const uint32_t *addresses, const uint32_t *values, unsigned count, const char *why)
{
  if (!count || count > 3u) return -22;
  piano_rpmh_cmd batch[3];
  for (unsigned i = 0; i < count; ++i) batch[i] = {addresses[i], values[i], 1u};
  const int kr = piano_rpmh_write_batch(0u, batch, count);
  const int rc = kr == 0 ? 0 : kr == 6 ? -16 : kr == 49 ? -60 : -5;
  say("rsc: %s count %u v0=%u v1=%u rc=%d (kr=%d)", why, count, values[0], count > 1 ? values[1] : 0u, rc, kr);
  return rc;
}

int voteRails(uint32_t lcx, uint32_t lmx, const char *why)
{
  const uint32_t addrs[2] = {gLcx.address, gLmx.address};
  const uint32_t vals[2] = {lcx, lmx};
  return writeBatch(addrs, vals, 2u, why);
}

int vrmEnableImpl(const char *resource, uint32_t millivolts)
{
  if (!resource || !resource[0]) return -22;
  uint8_t *db = static_cast<uint8_t *>(IOMallocData(MUYU_ADSP_CMD_DB_SIZE));
  if (!db) return -12;
  QcomRpmhResource vrm = {};
  const bool found = readCmdDb(db) && !qcom_cmd_db_find(db, MUYU_ADSP_CMD_DB_SIZE, resource, &vrm);
  IOFreeData(db, MUYU_ADSP_CMD_DB_SIZE);
  if (!found || !vrm.address) return -2;
  VrmBatch batch;
  if (!vrmEncodeEnable(vrm.address, millivolts, &batch)) return -22;
  return writeBatch(batch.addrs, batch.vals, batch.count, resource);
}

int vrmDisableImpl(const char *resource)
{
  if (!resource || !resource[0]) return -22;
  uint8_t *db = static_cast<uint8_t *>(IOMallocData(MUYU_ADSP_CMD_DB_SIZE));
  if (!db) return -12;
  QcomRpmhResource vrm = {};
  const bool found = readCmdDb(db) && !qcom_cmd_db_find(db, MUYU_ADSP_CMD_DB_SIZE, resource, &vrm);
  IOFreeData(db, MUYU_ADSP_CMD_DB_SIZE);
  if (!found || !vrm.address) return -2;
  VrmBatch batch;
  if (!vrmEncodeDisable(vrm.address, &batch)) return -22;
  return writeBatch(batch.addrs, batch.vals, batch.count, resource);
}

// Startup-abort and teardown cleanup run outside the live handover path.
void dropVotes()
{
  if (!gRails.releaseOwed) return;
  const int rc = voteRails(0u, 0u, "proxy votes off (cleanup)");
  gRails.recordCleanup(rc);
  publishRailState();
}

// ---- SCM (kernel-wide sm8750_scm_owner + WFI latency hold via Sm8750ScmLock.h) ----
SM8750_SCM_KERNEL_LOCK(gScmShared, Sm8750ScmTagPower, "MuyuAdspCore");
Sm8750Scm gScm;
void scmLock(void *) {
  IOLockLock(gScmLock);
  sm8750_scm_kernel_take(&gScmShared);
}
void scmUnlock(void *) {
  sm8750_scm_kernel_give(&gScmShared);
  IOLockUnlock(gScmLock);
}
const Sm8750ScmOps gScmOps = {nullptr, Sm8750ScmSmcInstruction, nowUs, sleepUs, scmLock, scmUnlock, nullptr, nullptr};

template <typename F>
bool secureCall(const char *what, F call)
{
  say("smc: %s: calling", what);
  IOSleep(20);
  Sm8750SmcResult r = {};
  const uint64_t t0 = nowUs(nullptr);
  const Sm8750ScmStatus status = call(&r);
  const uint64_t us = nowUs(nullptr) - t0;
  if (gStateLock) IOLockLock(gStateLock);
  gStatus.scmX0 = r.x0;
  gStatus.scmX1 = r.x1;
  if (gStateLock) IOLockUnlock(gStateLock);
  say("smc: %s: %s (status %d x0 %lld x1 %#llx smcs %u irq %u wq %u busy %u; %llu us)", what,
      status == Sm8750ScmOk ? "ok" : "FAILED", static_cast<int>(status), static_cast<long long>(r.x0),
      static_cast<unsigned long long>(r.x1), r.calls, r.interrupted, r.waitq, r.busy, static_cast<unsigned long long>(us));
  return status == Sm8750ScmOk;
}

void shutdownPas(uint32_t pas)
{
  const uint64_t args[4] = {pas, 0, 0, 0};
  char what[32];
  snprintf(what, sizeof what, "PAS %u shutdown", pas);
  (void)secureCall(what, [&](Sm8750SmcResult *out) {
    return Sm8750ScmCall(&gScm, SM8750_SCM_FID(0, Sm8750ScmSvcPil, 0x06), SM8750_SCM_ARGS(1, 0, 0, 0, 0), args, out);
  });
}

void shutdownDsp(bool dtb, bool adsp)
{
  bool doAdsp = false, doDtb = false;
  if (gStateLock) IOLockLock(gStateLock);
  if (adsp && gOwnDsp) { doAdsp = true; gOwnDsp = false; }
  if (dtb && gOwnDtb) { doDtb = true; gOwnDtb = false; }
  if (gStateLock) IOLockUnlock(gStateLock);
  if (doAdsp) shutdownPas(MUYU_ADSP_PAS_ADSP);
  if (doDtb) shutdownPas(MUYU_ADSP_PAS_DTB);
}

void cleanToPoc(const void *start, size_t length)
{
  uint64_t ctr = 0;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15u);
  for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1);
       a < reinterpret_cast<uintptr_t>(start) + length; a += line) {
    __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
  }
  __asm__ volatile("dsb sy" ::: "memory");
}

struct Image {
  void *file = nullptr;
  uint64_t size = 0;
  QcomMdtImage mdt = {};
  IOBufferMemoryDescriptor *meta = nullptr;
  bool prepared = false;
};
Image gDtbImage, gAdspImage;

int fileRead(void *context, uint64_t offset, void *to, size_t length) { return muyu_adsp_fw_read(context, offset, to, length); }

void releaseImage(Image &img)
{
  if (img.file) muyu_adsp_fw_close(img.file);
  if (img.prepared) img.meta->complete();
  img.prepared = false;
  if (img.meta) img.meta->release();
  img.file = nullptr;
  img.meta = nullptr;
}

int openImage(Image &img, const char *path)
{
  int rc = muyu_adsp_fw_open(path, &img.file, &img.size);
  if (rc) {
    img.file = nullptr;
    return rc;
  }
  rc = qcom_mdt_parse(&img.mdt, img.size, fileRead, img.file);
  if (rc) releaseImage(img);
  return rc ? (1000 - rc) : 0;
}

int prepareMetadata(Image &img, uint64_t *phys)
{
  const uint64_t bytes = qcom_mdt_metadata_size(&img.mdt);
  img.meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
      kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), bytes, 0xfffffffffffff000ull);
  if (!img.meta || img.meta->prepare() != kIOReturnSuccess) return -12;
  img.prepared = true;
  uint8_t *va = static_cast<uint8_t *>(img.meta->getBytesNoCopy());
  if (!va || qcom_mdt_metadata(&img.mdt, fileRead, img.file, va, bytes)) return -5;
  cleanToPoc(va, bytes);
  *phys = img.meta->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
  say("metadata: %llu bytes at %#llx (%s)", static_cast<unsigned long long>(bytes),
      static_cast<unsigned long long>(*phys), img.mdt.relocatable ? "relocatable" : "fixed");
  return (*phys && !(*phys & 0xfffull)) ? 0 : -14;
}

IOOptionBits carveoutCache()
{
  return gCfg.mapMode == 1 ? kIOMapPostedWrite : gCfg.mapMode == 2 ? kIOMapInhibitCache : kIOMapWriteCombineCache;
}

void copyOut(volatile uint8_t *to, const uint8_t *from, uint64_t n)
{
  while (n && (reinterpret_cast<uintptr_t>(to) & 7u)) {
    *to++ = *from++;
    --n;
  }
  for (; n >= 8; n -= 8, to += 8, from += 8) {
    uint64_t v = 0;
    memcpy(&v, from, 8);
    *reinterpret_cast<volatile uint64_t *>(to) = v;
  }
  while (n--) *to++ = *from++;
}

void zeroOut(volatile uint8_t *to, uint64_t n)
{
  while (n && (reinterpret_cast<uintptr_t>(to) & 7u)) {
    *to++ = 0;
    --n;
  }
  for (; n >= 8; n -= 8, to += 8) *reinterpret_cast<volatile uint64_t *>(to) = 0;
  while (n--) *to++ = 0;
}

int loadSegments(Image &img, uint64_t base, uint64_t size)
{
  Window region = {};
  const uint64_t span = img.mdt.relocatable ? qcom_mdt_span(&img.mdt) : size;
  if (span < size) size = span;
  if (!mapWindow(region, base, size, carveoutCache())) return -12;
  constexpr size_t kChunk = 256 * 1024;
  uint8_t *bounce = static_cast<uint8_t *>(IOMallocData(kChunk));
  int rc = bounce ? 0 : -12;
  unsigned written = 0;
  for (unsigned i = 0; !rc && i < img.mdt.count; ++i) {
    const QcomMdtSegment &s = img.mdt.segment[i];
    uint64_t at = 0;
    if (!s.load) continue;
    if (qcom_mdt_place(&img.mdt, i, base, size, &at)) {
      rc = -7;
      break;
    }
    volatile uint8_t *to = region.va + at;
    for (uint64_t done = 0; !rc && done < s.file_size;) {
      const size_t n = s.file_size - done < kChunk ? static_cast<size_t>(s.file_size - done) : kChunk;
      if (muyu_adsp_fw_read(img.file, s.file_offset + done, bounce, n)) {
        rc = -5;
        break;
      }
      copyOut(to + done, bounce, n);
      done += n;
    }
    if (!rc && s.memory_size > s.file_size) zeroOut(to + s.file_size, s.memory_size - s.file_size);
    ++written;
  }
  __asm__ volatile("dsb sy" ::: "memory");
  if (bounce) IOFreeData(bounce, kChunk);
  unmapWindow(region);
  say("carveout %#llx + %#llx: %u segments written (%d)", static_cast<unsigned long long>(base),
      static_cast<unsigned long long>(size), written, rc);
  return rc;
}

int startImageHeld(Image &img, const char *name, uint32_t pas, uint64_t base, uint64_t size, int firstStep)
{
  char what[64];
  uint64_t phys = 0;
  if (!size || (base & 0xfffu) || (size & 0xfffu) || qcom_mdt_span(&img.mdt) > size) return -22;
  for (uint64_t off = 0; off < size; off += 4096u) {
    if (!pmap_valid_address(base + off)) continue;
    say("refusing firmware write to XNU-managed page %#llx", static_cast<unsigned long long>(base + off));
    return -22;
  }
  if (!beginStep(firstStep, name)) return 1;
  int rc = prepareMetadata(img, &phys);
  if (rc) return rc;
  setStage(firstStep);

  if (!beginStep(firstStep + 1, name)) return 1;
  snprintf(what, sizeof what, "PAS init_image (%s, PAS %u)", name, pas);
  if (!secureCall(what, [&](Sm8750SmcResult *r) { return Sm8750ScmPasInitImage(&gScm, pas, phys, r); })) return -1;
  if (gStateLock) IOLockLock(gStateLock);
  if (pas == MUYU_ADSP_PAS_DTB) gOwnDtb = true;
  else gOwnDsp = true;
  if (gStateLock) IOLockUnlock(gStateLock);
  setStage(firstStep + 1);

  if (img.mdt.relocatable) {
    if (!beginStep(firstStep + 2, name)) return 1;
    const uint64_t span = qcom_mdt_span(&img.mdt);
    snprintf(what, sizeof what, "PAS mem_setup (%s, %#llx + %#llx)", name, static_cast<unsigned long long>(base),
             static_cast<unsigned long long>(span));
    if (!secureCall(what, [&](Sm8750SmcResult *r) { return Sm8750ScmPasMemSetup(&gScm, pas, base, span, r); })) return -2;
    setStage(firstStep + 2);
  }

  if (!beginStep(firstStep + 3, name)) return 1;
  if ((rc = loadSegments(img, base, size))) return rc;
  setStage(firstStep + 3);

  if (!beginStep(firstStep + 4, name)) return 1;
  snprintf(what, sizeof what, "PAS auth_and_reset (%s, PAS %u)", name, pas);
  if (!secureCall(what, [&](Sm8750SmcResult *r) { return Sm8750ScmPasAuthAndReset(&gScm, pas, r); })) return -3;
  setStage(firstStep + 4);
  return 0;
}

int startImage(Image &img, const char *name, uint32_t pas, uint64_t base, uint64_t size, int firstStep)
{
  sm8750_scm_kernel_take(&gScmShared);
  const int rc = startImageHeld(img, name, pas, base, size, firstStep);
  sm8750_scm_kernel_give(&gScmShared);
  return rc;
}

// ---- events & PMIC GLINK protocol loop ----
uint32_t gSlave = 0;
// A retry must still refer to a healthy DSP signalling the same handover.
bool handoverStillValid()
{
  if (!gBootedForHandover || stopRequested() ||
      qcom_smp2p_check_in(gP2p.in, gP2p.local_pid, gP2p.remote_pid)) return false;
  const int index = qcom_smp2p_find_in(&gP2p, "slave-kernel");
  if (index < 0) return false;
  const uint32_t value = qcom_smp2p_in_value(&gP2p, index);
  return (value & (MUYU_ADSP_SMP2P_READY | MUYU_ADSP_SMP2P_HANDOVER | MUYU_ADSP_SMP2P_FATAL)) ==
         (MUYU_ADSP_SMP2P_READY | MUYU_ADSP_SMP2P_HANDOVER);
}

// Caller holds gStateLock. Quiesce the AP-owned slot before tearing down
// either mapping. A new DSP generation must not inherit a pending clear.
void detachSleepState()
{
  if (!gSleepStateLive) return;
  if (gSleepState.transition(gP2p, false, false)) kickSmp2p();
  gSleepStateLive = false;
}

void platformSleepState(bool entering)
{
  if (!gSleepStateRequested) return;
  IOLockLock(gStateLock);
  if (gSleepStateLive &&
      gSleepState.transition(gP2p, entering, entering && handoverStillValid())) kickSmp2p();
  IOLockUnlock(gStateLock);
  publishSleepState();
}

void reconcileRails()
{
  using Op = RailHandover::Operation;
  // At most one clear, one accept and one release. All calls are synchronous
  // and outside gStateLock. A failure reschedules on this worker, never the IRQ.
  for (unsigned step = 0; step < 3; ++step) {
    const auto action = gRails.next(nowMs());
    if (action.op == Op::none) break;
    if (action.op != Op::clear && !handoverStillValid()) {
      gRails.invalidate();
      publishRailState();
      continue;
    }
    const int rc = action.op == Op::release ? voteRails(0u, 0u, "proxy votes off")
                                            : piano_rpmh_set_adsp_handover(action.op == Op::accept);
    const bool ok = gRails.complete(action, rc, nowMs());
    say("rail handover generation=%u op=%s rc=%d accepted=%u owed=%u failures=%u",
        action.generation, action.op == Op::clear ? "clear" : action.op == Op::accept ? "accept" : "release",
        rc, unsigned(gRails.accepted), unsigned(gRails.releaseOwed), gRails.failures);
    publishRailState();
    if (!ok) break;
  }
}

void serviceSmp2p()
{
  if (!gP2p.in) {
    if (volatile uint8_t *in = item(MUYU_ADSP_ITEM_SMP2P_IN, nullptr)) {
      gP2p.in = reinterpret_cast<volatile uint32_t *>(in);
    } else {
      return;
    }
  }
  if (!gP2p.out) return;
  const uint8_t oldAck = gP2p.ssr_acked;
  uint32_t value = 0, changed = 0;
  if (qcom_smp2p_service(&gP2p, "slave-kernel", &value, &changed)) kickSmp2p();
  if (value != gSlave) say("slave-kernel bits %#x", value);
  gSlave = value;
  if (gStateLock) IOLockLock(gStateLock);
  gStatus.slave = static_cast<int32_t>(value);
  if (gStateLock) IOLockUnlock(gStateLock);

  if (changed & value & MUYU_ADSP_SMP2P_FATAL) {
    if (gStateLock) IOLockLock(gStateLock);
    gStatus.fatalReports++;
    if (gStateLock) IOLockUnlock(gStateLock);
    say("DSP reports FATAL error");
    noteCrash();
    gPmic.fatal();
  }
  const bool valid = gBootedForHandover && (value & MUYU_ADSP_SMP2P_READY) &&
                     (value & MUYU_ADSP_SMP2P_HANDOVER) && !(value & MUYU_ADSP_SMP2P_FATAL);
  if (oldAck != gP2p.ssr_acked || (gRails.signalled && !valid)) {
    if (gSleepStateRequested) {
      IOLockLock(gStateLock);
      detachSleepState();
      IOLockUnlock(gStateLock);
      publishSleepState();
    }
    gRails.invalidate();
    publishRailState();
  }
  if (valid && !gRails.signalled) {
    gRails.signal();
    publishRailState();
  }
  reconcileRails();
}

QcomGlinkChannel *gAudioChannel = nullptr;
uint8_t gAudioStorage[20 * 512];
// The stock LPASS edge offered 116 descriptors on adsp_apps at startup.
// Only this channel needs the larger table. These are peer IDs and sizes,
// independent of our 20 local receive buffers and the FastRPC listener.
QcomGlinkRemoteIntent gAudioPeerIntents[QCOM_GLINK_MAX_REMOTE_INTENTS];

// ---- Opt-in IPCRTR / QRTR / servloc / FastRPC compute_cb12 (MUYU_SENSORS_DEFAULT: 0 on 4K, 1 on mixed16k) ----
#ifndef MUYU_SENSORS_DEFAULT
#define MUYU_SENSORS_DEFAULT 0
#endif
constexpr uint32_t kQrtrLocalNode = 1u;
constexpr uint32_t kQrtrServlocPort = 1u;
constexpr uint32_t kQrtrIntentSize = 2048u;   // live-fdt.dts: intents = <0x800 5, 0x2000 3, 0x4400 2>
constexpr uint32_t kQrtrIntentCount = 5u;
constexpr uint32_t kFastrpcIntentSize = 0x188u; // 392 B (8-byte aligned >= SSR_INTENT_SIZE 0x181)
constexpr uint32_t kFastrpcIntentCount = 16u;   // leaves 8 slots free for dynamic intents (max 24)

const char *const kDomainAudio[] = {"avs/audio", nullptr};
const char *const kDomainRoot[] = {"kernel/elf_loader", "diag/diag", nullptr};
const char *const kDomainCharger[] = {"charger/charger", nullptr};
const char *const kDomainGps[] = {"gps/gps_service", nullptr};
const char *const kDomainSensors[] = {"sns/sensors", "qsh/sensors", "sensors/registry", nullptr};
const QcomPdDomain kDomainsSensors[] = {
    {"msm/adsp/audio_pd", 74u, kDomainAudio},
    {"msm/adsp/root_pd", 74u, kDomainRoot},
    {"msm/adsp/charger_pd", 74u, kDomainCharger},
    {"msm/adsp/sensor_pd", 74u, kDomainSensors},
    {"msm/cdsp/root_pd", 76u, nullptr},
    {"msm/modem/root_pd", 180u, kDomainGps},
};

volatile uint32_t gSensorsEnabled = 0;
volatile uint32_t gSensorsPaused = 0;
IOLock *gExtCbLock = nullptr;

inline bool sensorsEnabled()
{
  return __atomic_load_n(&gSensorsEnabled, __ATOMIC_ACQUIRE) != 0u;
}

QcomGlinkChannel *gQrtrChannel = nullptr;
uint8_t gQrtrStorage[kQrtrIntentSize * kQrtrIntentCount];
QcomQrtr gQrtr;
int32_t gQrtrStats[16] = {};
char gQrtrText[96] = {};
uint32_t gServlocAnswered = 0;
MuyuAdspQrtrSvcFn gExtSvcHook = nullptr;
void *gExtSvcHookCtx = nullptr;
MuyuAdspQrtrRxFn gExtDataHook = nullptr;
void *gExtDataHookCtx = nullptr;
struct ExtQrtrSlot {
  uint32_t port = 0;
  MuyuAdspQrtrRxFn fn = nullptr;
  void *ctx = nullptr;
  bool used = false;
};
ExtQrtrSlot gExtPorts[QCOM_QRTR_MAX_LOCAL];

// Bounded event ring so external QRTR callbacks NEVER execute while gStateLock is held.
// Lock order is strictly: gExtCbLock -> gStateLock (never reversed).
enum QrtrPendingKind : uint8_t {
  QrtrEvNone = 0,
  QrtrEvSvc = 1,
  QrtrEvPortRx = 2,
  QrtrEvDataHook = 3,
};
constexpr uint32_t kQrtrEvQueue = 16u;
struct QrtrPendingEvent {
  QrtrPendingKind kind = QrtrEvNone;
  uint32_t a = 0;       // svc or dst port
  uint32_t b = 0;       // instance or src node
  uint32_t node = 0;    // svc node or src port
  uint32_t port = 0;    // svc port
  int32_t added = 0;
  uint32_t len = 0;
  uint8_t data[QCOM_QRTR_MAX_PACKET];
};
QrtrPendingEvent gQrtrEvQ[kQrtrEvQueue];
uint32_t gQrtrEvHead = 0u;
uint32_t gQrtrEvCount = 0u;

void enqueueQrtrSvcLocked(uint32_t service, uint32_t instance, uint32_t node, uint32_t port, int added)
{
  if (gQrtrEvCount >= kQrtrEvQueue) return;
  QrtrPendingEvent &ev = gQrtrEvQ[(gQrtrEvHead + gQrtrEvCount) % kQrtrEvQueue];
  ev.kind = QrtrEvSvc;
  ev.a = service;
  ev.b = instance;
  ev.node = node;
  ev.port = port;
  ev.added = added;
  ev.len = 0u;
  gQrtrEvCount++;
}

void enqueueQrtrRxLocked(QrtrPendingKind kind, uint32_t port, uint32_t node, uint32_t from,
                         const uint8_t *data, uint32_t length)
{
  if (gQrtrEvCount >= kQrtrEvQueue || !data || length > QCOM_QRTR_MAX_PACKET) return;
  QrtrPendingEvent &ev = gQrtrEvQ[(gQrtrEvHead + gQrtrEvCount) % kQrtrEvQueue];
  ev.kind = kind;
  ev.a = port;
  ev.b = node;
  ev.node = from;
  ev.port = 0u;
  ev.added = 0;
  ev.len = length;
  if (length) memcpy(ev.data, data, length);
  gQrtrEvCount++;
}

void purgeQrtrPortEventsLocked(uint32_t port)
{
  for (uint32_t i = 0; i < gQrtrEvCount; ++i) {
    QrtrPendingEvent &ev = gQrtrEvQ[(gQrtrEvHead + i) % kQrtrEvQueue];
    if (ev.kind == QrtrEvPortRx && ev.a == port) ev.kind = QrtrEvNone;
  }
}

void drainQrtrEvents()
{
  IOLock *cbLock = __atomic_load_n(&gExtCbLock, __ATOMIC_ACQUIRE);
  IOLock *stLock = __atomic_load_n(&gStateLock, __ATOMIC_ACQUIRE);
  if (!cbLock || !stLock || !sensorsEnabled()) return;

  IOLockLock(cbLock);
  for (uint32_t n = 0; n < kQrtrEvQueue; ++n) {
    QrtrPendingEvent ev;
    ev.kind = QrtrEvNone;
    MuyuAdspQrtrSvcFn svcFn = nullptr;
    void *svcCtx = nullptr;
    MuyuAdspQrtrRxFn rxFn = nullptr;
    void *rxCtx = nullptr;

    IOLockLock(stLock);
    if (gQrtrEvCount == 0u) {
      IOLockUnlock(stLock);
      break;
    }
    ev = gQrtrEvQ[gQrtrEvHead];
    gQrtrEvHead = (gQrtrEvHead + 1u) % kQrtrEvQueue;
    gQrtrEvCount--;
    if (ev.kind == QrtrEvSvc) {
      svcFn = gExtSvcHook;
      svcCtx = gExtSvcHookCtx;
    } else if (ev.kind == QrtrEvPortRx) {
      for (unsigned i = 0; i < QCOM_QRTR_MAX_LOCAL; ++i) {
        if (gExtPorts[i].used && gExtPorts[i].port == ev.a) {
          rxFn = gExtPorts[i].fn;
          rxCtx = gExtPorts[i].ctx;
          break;
        }
      }
    } else if (ev.kind == QrtrEvDataHook) {
      rxFn = gExtDataHook;
      rxCtx = gExtDataHookCtx;
    }
    IOLockUnlock(stLock);

    if (ev.kind == QrtrEvSvc && svcFn) {
      svcFn(svcCtx, ev.a, ev.b, ev.node, ev.port, ev.added);
    } else if ((ev.kind == QrtrEvPortRx || ev.kind == QrtrEvDataHook) && rxFn) {
      rxFn(rxCtx, ev.a, ev.b, ev.node, ev.data, ev.len);
    }
  }
  IOLockUnlock(cbLock);
}

QcomGlinkChannel *gFastrpcChannel = nullptr;
uint8_t gFastrpcStorage[kFastrpcIntentSize * kFastrpcIntentCount];
QcomFastrpcState gFastrpc;

// ---- FastRPC adsp_default_listener reverse file service (muyu-sensors=1 only) ----
constexpr uint32_t kSsrTableCap = 256u * 1024u;
constexpr uint32_t kSsrSmmuTag = 0x53454e31u; // 'SEN1'

struct SsrPartition {
  uint32_t lun;
  uint64_t first;
  uint64_t cached;
  uint8_t block[4096];
};

IOLock *gSsrLock = nullptr;
RpcWake gSsrWake;                 // gSsrLock
RpcProgress gSsrProgress;         // listener, while holding gStateLock
bool gSsrTxWaiting = false;       // gStateLock, one FastRPC listener
uint32_t gSsrTxWaits = 0;
uint32_t gSsrInitOk = 0;
uint32_t gSsrRunning = 0;
uint32_t gSsrStarted = 0;
uint32_t gSsrBank = PS_CONTEXT_BANK;
uint32_t gSsrFrame = SSR_FRAME_DEFAULT;
uint32_t gSsrLadder = 1u;
uint32_t gSsrDeadlineS = SSR_DEADLINE_MS / 1000u;
uint32_t gSsrSmmuEnable = 1u;
uint64_t gSsrArenaPa = PS_ARENA_DEFAULT;
IOMemoryMap *gSsrArenaMap = nullptr;
uint8_t *gSsrArenaVa = nullptr;
uint8_t *gSsrBounce = nullptr;
uint8_t *gSsrShadow = nullptr;
uint8_t *gSsrTableBuf = nullptr;
uint32_t gSsrTableUsed = 0;
uint8_t *gSsrPack = nullptr;
uint32_t gSsrPackSize = 0;
int32_t gSsrPackState = -1;
char gSsrPackText[128] = "not read";
char gSsrLastLine[160] = {};
IOMemoryMap *gSsrSmmuMap = nullptr;
uintptr_t gSsrSmmuVa = 0;
SsrCore gSsr;

inline uint32_t ssrSmmuRd32(uint32_t off)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(gSsrSmmuVa + off) : "memory");
  return v;
}

inline void ssrSmmuWr32(uint32_t off, uint32_t v)
{
  __asm__ volatile("str %w0, [%1]" : : "r"(v), "r"(gSsrSmmuVa + off) : "memory");
  __asm__ volatile("dsb sy" : : : "memory");
}

void ssrWake()
{
  IOLock *lock = __atomic_load_n(&gSsrLock, __ATOMIC_ACQUIRE);
  if (!lock) return;
  IOLockLock(lock);
  gSsrWake.signal();
  IOLockWakeup(lock, &gSsrWake, false);
  IOLockUnlock(lock);
}

uint64_t ssrNowMs(void *) { return nowMs(); }

void ssrCheckProgress()
{
  if (!gSsr.attached || gSsr.status.stage < SsrStListen ||
      !__atomic_load_n(&gSsr.expected_ctx, __ATOMIC_ACQUIRE)) return;
  const uint64_t now = nowMs();
  // Only this listener arms and checks the heartbeat. Do not sample
  // the FIFOs once the startup window has ended.
  if (now < gSsr.attached_ms || now - gSsr.attached_ms >= 45000u || gSsrProgress.checks >= 3u) return;
  IOLock *lock = __atomic_load_n(&gStateLock, __ATOMIC_ACQUIRE);
  if (!lock) return;
  IOLockLock(lock);
  const auto &tx = gGlink.tx;
  const auto &rx = gGlink.rx;
  if (!gGlinkStarted || !gDoorbellsOn || !gIpcc.va || gGlink.broken || !gFastrpcChannel ||
      !gFastrpcChannel->up || !tx.head || !tx.tail || !rx.head || !rx.tail || stopRequested() ||
      (gStatus.slave & MUYU_ADSP_SMP2P_FATAL) || __atomic_load_n(&gSensorsPaused, __ATOMIC_ACQUIRE) ||
      __atomic_load_n(&gSsr.link_changes, __ATOMIC_ACQUIRE) != gSsr.seen_changes ||
      !__atomic_load_n(&gSsr.expected_ctx, __ATOMIC_ACQUIRE)) {
    IOLockUnlock(lock);
    return;
  }
  const uint32_t th = *tx.head, tt = *tx.tail, rh = *rx.head, rt = *rx.tail;
  const auto step = gSsrProgress.timeout(now, gSsr.attached_ms, gGlink.tx_messages,
                                         th, tt, tx.length, rh, rt, rx.length);
  if (step.ring) kickGlink(nullptr);
  const unsigned sent = gFastrpc.tx_count, replies = gFastrpc.rx_count, dropped = gGlink.dropped;
  const unsigned delayed = gGlink.done_deferred, retried = gGlink.done_retried;
  const unsigned invalid = gGlink.data_bad_intent, oversize = gGlink.data_oversize;
  // Snapshot under the same lock as every producer. Do not print inside
  // the transport lock, or walk the table on ordinary completed calls.
  struct Snapshot {
    char name[QCOM_GLINK_NAME];
    QcomGlinkTraffic traffic;
    unsigned count, busy, capacity;
  } stats[QCOM_GLINK_MAX_CHANNELS];
  unsigned n = 0;
  if (step.record) {
    for (const auto &c : gGlink.channel) {
      if (!c.used || !c.traffic.offered) continue;
      auto &s = stats[n++];
      strlcpy(s.name, c.name, sizeof s.name);
      s.traffic = c.traffic;
      s.count = s.busy = 0;
      s.capacity = c.remote_capacity;
      for (unsigned k = 0; k < c.remote_capacity; ++k) if (c.remote[k].valid) {
        ++s.count;
        s.busy += c.remote[k].busy != 0;
      }
    }
  }
  IOLockUnlock(lock);
  if (step.poll) wake(kEvGlink);
  if (step.record) {
    say("FastRPC progress calls=%u sent=%u rx=%u other=%u short=%u drop=%u txq=%u/%u rxq=%u/%u done=%u/%u bell=%u poll=%u",
        gSsr.status.calls, sent, replies, __atomic_load_n(&gSsr.unmatched, __ATOMIC_RELAXED),
        __atomic_load_n(&gSsr.short_responses, __ATOMIC_RELAXED), dropped, th, tt, rh, rt, delayed, retried,
        unsigned(step.ring), unsigned(step.poll));
    say("GLINK data bad_intent=%u oversize=%u slots=%u", invalid, oversize, QCOM_GLINK_INLINE_REMOTE_INTENTS);
    for (unsigned i = 0; i < n; ++i) {
      const auto &s = stats[i];
      const auto &t = s.traffic;
      say("GLINK peer %s offers=%u kept=%u busy=%u limited=%u replaced=%u duplicate=%u tx=%u done=%u rx=%u slots=%u",
          s.name, t.offered, s.count, s.busy, t.limited, t.replaced, t.duplicate, t.sent, t.returned, t.received, s.capacity);
    }
  }
}

void ssrWait(void *, uint32_t ms)
{
  IOLock *lock = __atomic_load_n(&gSsrLock, __ATOMIC_ACQUIRE);
  if (!lock || !ms) return;
  uint64_t deadline = 0;
  clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
  bool timedOut = false;
  IOLockLock(lock);
  if (!stopRequested()) gSsrWake.wait([&] {
    timedOut = IOLockSleepDeadline(lock, &gSsrWake, deadline, THREAD_UNINT) == THREAD_TIMED_OUT;
  });
  IOLockUnlock(lock);
  // Do not nest gStateLock inside gSsrLock (the RX callback holds them
  // in the opposite order).
  if (timedOut) ssrCheckProgress();
}

char gSsrLog[1024] = {};
uint32_t gSsrLogLen = 0;

void ssrTrace(void *, const char *line)
{
  if (!line) return;
  IOLock *lock = __atomic_load_n(&gSsrLock, __ATOMIC_ACQUIRE);
  if (lock) {
    IOLockLock(lock);
    strlcpy(gSsrLastLine, line, sizeof gSsrLastLine);
    if (gSsrLogLen + 2u < sizeof gSsrLog) {
      const char *shortLine = line;
      if (strncmp(shortLine, "[sensors] rpc ", 14) == 0) shortLine += 14;
      const size_t n = strlcpy(gSsrLog + gSsrLogLen, shortLine, sizeof gSsrLog - gSsrLogLen - 1u);
      gSsrLogLen += (n < sizeof gSsrLog - gSsrLogLen - 1u) ? static_cast<uint32_t>(n) : static_cast<uint32_t>(sizeof gSsrLog - gSsrLogLen - 2u);
      if (gSsrLogLen + 1u < sizeof gSsrLog) {
        gSsrLog[gSsrLogLen++] = '\n';
        gSsrLog[gSsrLogLen] = '\0';
      }
    }
    IOLockUnlock(lock);
  }
  say("%s", line);
}

void ssrPublish(void *)
{
  __asm__ volatile("dsb sy" : : : "memory");
}

int ssrSend(void *, const uint8_t *msg, uint32_t len)
{
  IOLock *lock = __atomic_load_n(&gStateLock, __ATOMIC_ACQUIRE);
  if (!lock) return -1;
  IOLockLock(lock);
  // The listener owns seen_changes. A new link between its previous
  // response and this send must not receive the old session's message.
  const uint32_t generation = gSsr.seen_changes;
  uint64_t deadline = 0;
  const auto send = [&]() -> int {
    if (stopRequested() || !gFastrpcChannel || !gFastrpcChannel->up || gGlink.broken ||
        (gStatus.slave & MUYU_ADSP_SMP2P_FATAL) ||
        __atomic_load_n(&gSensorsPaused, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gSsr.link_changes, __ATOMIC_ACQUIRE) != generation)
      return QcomGlinkNotOpen;
    return qcom_glink_send(&gGlink, gFastrpcChannel, msg, len);
  };
  const auto wait = [&]() -> CreditWait {
    if (!deadline) clock_interval_to_deadline(250, kMillisecondScale, &deadline);
    if (stopRequested() || mach_absolute_time() >= deadline) return CreditWait::Cancelled;
    // GLINK publishes intents under gStateLock. Atomically release the
    // lock while waiting, so an offer cannot race registration or stall RX.
    gSsrTxWaiting = true;
    const int reason = IOLockSleepDeadline(lock, &gSsrTxWaiting, deadline, THREAD_UNINT);
    gSsrTxWaiting = false;
    if (stopRequested()) return CreditWait::Cancelled;
    if (reason == THREAD_TIMED_OUT) return CreditWait::Deadline;
    return reason == THREAD_AWAKENED ? CreditWait::Woken : CreditWait::Cancelled;
  };
  const int rc = sendWhenWritable(gSsr.attached != 0, QcomGlinkAgain, send, wait);
  const unsigned waits = deadline ? ++gSsrTxWaits : 0u;
  if (rc == QcomGlinkOk) {
    gFastrpc.tx_count++;
    gSsrProgress.published(*gGlink.tx.head, gGlink.tx_messages, nowMs());
    if (len >= 24u) {
      uint32_t h = 0, sc = 0;
      memcpy(&h, msg + 16, 4);
      memcpy(&sc, msg + 20, 4);
      gFastrpc.last_handle = h;
      gFastrpc.last_sc = sc;
    }
  }
  IOLockUnlock(lock);
  if (rc == QcomGlinkOk) wake(kEvSend);
  if (waits && (waits <= 2u || rc != QcomGlinkOk))
    say("FastRPC: waited for GLINK credit count=%u result=%d", waits, rc);
  return rc == QcomGlinkOk ? 0 : -1;
}

int ssrPartitionRead(void *context, uint64_t offset, void *to, size_t length)
{
  SsrPartition *p = static_cast<SsrPartition *>(context);
  uint8_t *out = static_cast<uint8_t *>(to);
  while (length) {
    const uint64_t lba = offset / 4096u;
    const size_t within = static_cast<size_t>(offset % 4096u);
    if (!within && length >= 4096u) {
      const uint32_t n = (length / 4096u > 256u) ? 256u : static_cast<uint32_t>(length / 4096u);
      if (!native_ufs_part_read(p->lun, p->first + lba, n, out)) return -1;
      out += static_cast<size_t>(n) * 4096u;
      offset += static_cast<uint64_t>(n) * 4096u;
      length -= static_cast<size_t>(n) * 4096u;
      continue;
    }
    if (p->cached != lba) {
      p->cached = ~0ull;
      if (!native_ufs_part_read(p->lun, p->first + lba, 1u, p->block)) return -1;
      p->cached = lba;
    }
    const size_t take = (4096u - within < length) ? (4096u - within) : length;
    memcpy(out, p->block + within, take);
    out += take;
    offset += take;
    length -= take;
  }
  return 0;
}

int ssrLoadPackOnce()
{
  if (gSsrPackState == SL_OK && gSsrPack) return SsrPackOk;
  uint32_t lun = 0;
  uint64_t first = 0, blocks = 0;
  if (!native_ufs_part_find(SL_PARTITION, &lun, &first, &blocks)) {
    strlcpy(gSsrPackText, "no macos_esp yet", sizeof gSsrPackText);
    return SsrPackNotYet;
  }
  SsrPartition *part = IOMallocType(SsrPartition);
  FatVolume *vol = IOMallocType(FatVolume);
  int rc = SL_READ;
  if (part && vol) {
    part->lun = lun;
    part->first = first;
    part->cached = ~0ull;
    FatFile f{};
    if (fat_mount(vol, blocks * 4096ull, ssrPartitionRead, part)) {
      rc = SL_NOT_FAT;
    } else if (fat_open(vol, SL_PATH, &f) || f.directory) {
      rc = SL_NOT_FOUND;
    } else if (f.size > SL_MAX_BYTES || f.size < SSP_HEADER) {
      rc = f.size > SL_MAX_BYTES ? SL_TOO_BIG : SL_INVALID;
    } else {
      uint8_t *buf = static_cast<uint8_t *>(IOMallocData(f.size));
      if (!buf) {
        rc = SL_READ;
      } else {
        SspPack table{};
        uint32_t size = 0;
        rc = sl_load(vol, SL_PATH, buf, f.size, &size, &table);
        if (rc == SL_OK) {
          gSsrPack = buf;
          gSsrPackSize = size;
          const uint32_t bits = sl_contents(&table);
          snprintf(gSsrPackText, sizeof gSsrPackText, "ok:%u/%uB rc=%d jl=%d reg=%d soc=%d",
                   table.count, size, (bits & SL_HAS_REG_CONFIG) != 0,
                   (bits & SL_HAS_JSON_LIST) != 0, (bits & SL_HAS_REGISTRY) != 0,
                   (bits & SL_HAS_SOC0) != 0);
        } else {
          IOFreeData(buf, f.size);
        }
      }
    }
  }
  if (part) IOFreeType(part, SsrPartition);
  if (vol) IOFreeType(vol, FatVolume);
  gSsrPackState = rc;
  if (rc != SL_OK) {
    snprintf(gSsrPackText, sizeof gSsrPackText, "err:%s (%s)", sl_error_name(rc), SL_PATH);
    return (rc == SL_NOT_FOUND) ? SsrPackAbsent : SsrPackError;
  }
  say("FastRPC pack: %s", gSsrPackText);
  return SsrPackOk;
}

int ssrPackSize(void *, uint64_t *size)
{
  if (!size) return SsrPackError;
  const int rc = ssrLoadPackOnce();
  if (rc == SsrPackOk) *size = gSsrPackSize;
  return rc;
}

int ssrPackRead(void *, uint64_t offset, void *to, uint32_t length)
{
  if (!gSsrPack || !to || offset > gSsrPackSize || length > gSsrPackSize - offset) return -1;
  memcpy(to, gSsrPack + offset, length);
  return 0;
}

void *ssrAlloc(void *, uint32_t bytes)
{
  const uint32_t aligned = (bytes + 7u) & ~7u;
  if (!gSsrTableBuf || aligned > kSsrTableCap - gSsrTableUsed) return nullptr;
  void *p = gSsrTableBuf + gSsrTableUsed;
  gSsrTableUsed += aligned;
  return p;
}

int ssrPrepare(void *)
{
  if (!gSsrSmmuEnable) {
    say("FastRPC SMMU: left alone (muyu-sensors-smmu=0)");
    return 0;
  }
  if (!gSsrSmmuVa) {
    IODeviceMemory *m = IODeviceMemory::withRange(PS_SMMU_BASE, PS_SMMU_BYTES);
    IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    if (!map) return -12;
    gSsrSmmuMap = map;
    gSsrSmmuVa = map->getVirtualAddress();
  }
  Sm8750AppsSmmuGuard guard(kSsrSmmuTag);
  if (!guard.held) return -16;
  const uint16_t sids[4] = {
      PS_STREAM_A,
      static_cast<uint16_t>(PS_STREAM_A | PS_STREAM_A_MASK),
      PS_STREAM_B,
      static_cast<uint16_t>(PS_STREAM_B | PS_STREAM_B_MASK),
  };
  int required = -19;
  for (unsigned i = 0; i < 4u; ++i) {
    const pianowifi::SmmuPlan p = pianowifi::planSmmuStream(sids[i], PS_SMMU_BYTES, ssrSmmuRd32);
    const uint64_t deadline = nowMs() + 100u;
    const char *err = pianowifi::applySmmuStream(
        p, sids[i], ssrSmmuRd32, ssrSmmuWr32, [deadline] { return nowMs() >= deadline; });
    say("FastRPC SMMU stream %#x: %s (slot %u bank %u)", sids[i],
        err ? err : p.keep ? "kept bypass" : "bypass set", p.slot, p.bank);
    if (i == 0u) required = err ? -16 : 0;
  }
  return required;
}

int ssrTellable(void *)
{
  if (__atomic_load_n(&gSensorsPaused, __ATOMIC_ACQUIRE)) return 0;
  if (stopRequested()) return 0;
  IOLock *lock = __atomic_load_n(&gStateLock, __ATOMIC_ACQUIRE);
  if (!lock) return 0;
  IOLockLock(lock);
  const bool ok = gFastrpcChannel && gFastrpcChannel->up && !gGlink.broken &&
                  gStatus.slave >= 0 && !(gStatus.slave & MUYU_ADSP_SMP2P_FATAL);
  IOLockUnlock(lock);
  return ok ? 1 : 0;
}

const SsrOps gSsrOps = {
    nullptr,
    ssrNowMs,
    ssrSend,
    ssrWait,
    ssrTrace,
    ssrPublish,
    ssrPrepare,
    ssrPackSize,
    ssrPackRead,
    ssrAlloc,
    nullptr,
    ssrTellable,
};

void ssrThread(void *, wait_result_t)
{
  thread_set_thread_name(current_thread(), "muyu-fastrpc");
  __atomic_store_n(&gSsrRunning, 1u, __ATOMIC_RELEASE);
  // Defer touching the arena/SMMU only if explicitly requested via muyu-sensors-rpc-delay=S.
  const uint32_t delayS = adspBootArg("muyu-sensors-rpc-delay", 0u);
  for (uint32_t i = 0; i < delayS && !stopRequested(); ++i) {
    ssrWait(nullptr, 1000u);
  }
  IOLock *sl = __atomic_load_n(&gStateLock, __ATOMIC_ACQUIRE);
  if (sl) {
    IOLockLock(sl);
    // An already delivered UP needs no second generation. Never replay
    // a stale UP after the poller dropped the channel under this lock.
    if (gFastrpc.ch_up && !stopRequested() && !__atomic_load_n(&gSsr.link_up, __ATOMIC_ACQUIRE))
      ssr_core_channel(&gSsr, 1);
    IOLockUnlock(sl);
  }
  while (!stopRequested()) {
    if (__atomic_load_n(&gSensorsPaused, __ATOMIC_ACQUIRE)) {
      if (ssr_core_bringing_up(&gSsr)) ssr_core_abort(&gSsr, "paused for sleep");
      ssrWait(nullptr, 500u);
      continue;
    }
    if (!ssr_core_step(&gSsr)) break;
  }
  if (stopRequested() && ssr_core_bringing_up(&gSsr)) {
    ssr_core_abort(&gSsr, "stop requested");
  }
  __atomic_store_n(&gSsrRunning, 0u, __ATOMIC_RELEASE);
  thread_terminate(current_thread());
}

uint32_t gSsrStepDone = 0;

int ssrDoStep(int target)
{
  if (target >= 1 && gSsrStepDone < 1u) {
    uint64_t pa = 0;
    if (!PE_parse_boot_argn("muyu-sensors-arena", &pa, sizeof pa) &&
        !PE_parse_boot_argn("muyu-sensors-rpc-pa", &pa, sizeof pa)) {
      pa = PS_ARENA_DEFAULT;
    }
    gSsrArenaPa = pa;
    gSsrBank = adspBootArg("muyu-sensors-bank", PS_CONTEXT_BANK);
    gSsrFrame = adspBootArg("muyu-sensors-rpc-frame", SSR_FRAME_DEFAULT) & 7u;
    gSsrLadder = adspBootArg("muyu-sensors-rpc-ladder", 1u) ? 1u : 0u;
    gSsrDeadlineS = adspBootArg("muyu-sensors-rpc-deadline", SSR_DEADLINE_MS / 1000u);
    if (gSsrDeadlineS < 5u) gSsrDeadlineS = 5u;
    if (gSsrDeadlineS > 45u) gSsrDeadlineS = 45u;
    gSsrSmmuEnable = adspBootArg("muyu-sensors-smmu", 1u) ? 1u : 0u;
    if (!gSsrLock) {
      IOLock *l = IOLockAlloc();
      if (!l) return -12;
      __atomic_store_n(&gSsrLock, l, __ATOMIC_RELEASE);
    }
    if (!gSsrBounce) gSsrBounce = static_cast<uint8_t *>(IOMallocData(SSR_BOUNCE));
    if (!gSsrShadow) gSsrShadow = static_cast<uint8_t *>(IOMallocData(SSR_SHADOW_BYTES));
    if (!gSsrTableBuf) gSsrTableBuf = static_cast<uint8_t *>(IOMallocData(kSsrTableCap));
    if (!gSsrBounce || !gSsrShadow || !gSsrTableBuf) {
      strlcpy(gSsrPackText, "step1: buffer alloc failed", sizeof gSsrPackText);
      return -12;
    }
    gSsrTableUsed = 0;
    gSsrStepDone = 1u;
    strlcpy(gSsrPackText, "step1: bufs ok", sizeof gSsrPackText);
    say("FastRPC step1: bufs ok (pa=%#llx bank=%u)", static_cast<unsigned long long>(gSsrArenaPa), gSsrBank);
  }
  if (target >= 2 && gSsrStepDone < 2u) {
    const bool cdspEnabled = adspBootArg("muyu-cdsp", 0u) != 0u;
    const bool rangeOk = gSsrArenaPa != 0ull && (gSsrArenaPa & 0xfffu) == 0ull &&
                         gSsrArenaPa < 0x100000000ull &&
                         SSR_ARENA_BYTES <= 0x100000000ull - gSsrArenaPa;
    const bool p0 = rangeOk && (pmap_valid_address(gSsrArenaPa) != 0);
    const bool p1 = rangeOk && (pmap_valid_address(gSsrArenaPa + SSR_ARENA_BYTES - 1u) != 0);
    const int arenaRc = muyu_sensors_arena_check(
        gSsrArenaPa, SSR_ARENA_BYTES, cdspEnabled ? 1 : 0, p0 ? 1 : 0, p1 ? 1 : 0);
    if (arenaRc != MUYU_ARENA_OK) {
      if (arenaRc == MUYU_ARENA_ERR_CDSP) {
        snprintf(gSsrPackText, sizeof gSsrPackText, "step2: rej cdsp-overlap pa=%#llx cdsp=1",
                 static_cast<unsigned long long>(gSsrArenaPa));
      } else {
        snprintf(gSsrPackText, sizeof gSsrPackText, "step2: rej pa=%#llx p0=%d p1=%d",
                 static_cast<unsigned long long>(gSsrArenaPa), int(p0), int(p1));
      }
      say("FastRPC %s", gSsrPackText);
      return -22;
    }
    IODeviceMemory *mem = IODeviceMemory::withRange(gSsrArenaPa, SSR_ARENA_BYTES);
    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    if (mem) mem->release();
    if (!map) {
      strlcpy(gSsrPackText, "step2: arena map failed", sizeof gSsrPackText);
      return -12;
    }
    gSsrArenaMap = map;
    gSsrArenaVa = reinterpret_cast<uint8_t *>(map->getVirtualAddress());
    volatile uint64_t *z = reinterpret_cast<volatile uint64_t *>(gSsrArenaVa);
    for (uint64_t i = 0; i < SSR_ARENA_BYTES / 8u; ++i) z[i] = 0;
    __asm__ volatile("dsb sy" : : : "memory");
    gSsrStepDone = 2u;
    strlcpy(gSsrPackText, "step2: arena mapped+zeroed", sizeof gSsrPackText);
    say("FastRPC step2: arena %#llx mapped WC & zeroed", static_cast<unsigned long long>(gSsrArenaPa));
  }
  if (target >= 3 && gSsrStepDone < 3u) {
    const int prc = ssrLoadPackOnce();
    if (prc != SsrPackOk) {
      say("FastRPC step3: pack rc=%d (%s)", prc, gSsrPackText);
    } else {
      say("FastRPC step3: pack ok (%s)", gSsrPackText);
    }
    gSsrStepDone = 3u;
  }
  if (target >= 4 && gSsrStepDone < 4u) {
    const int src = ssrPrepare(nullptr);
    if (src) {
      snprintf(gSsrPackText, sizeof gSsrPackText, "step4: smmu err %d", src);
      return src;
    }
    gSsr.prepared = 1;
    gSsrStepDone = 4u;
    say("FastRPC step4: SMMU bypass ok");
  }
  if (target >= 5 && gSsrStepDone < 5u) {
    SsrConfig cfg{};
    cfg.arena = gSsrArenaVa;
    cfg.arena_pa = gSsrArenaPa;
    cfg.arena_size = SSR_ARENA_BYTES;
    cfg.bounce = gSsrBounce;
    cfg.process = 5u;
    cfg.bank = gSsrBank;
    cfg.log = 1u;
    cfg.frame = gSsrFrame;
    cfg.no_ladder = gSsrLadder ? 0u : 1u;
    cfg.deadline_ms = gSsrDeadlineS * 1000u;
    cfg.shadow = gSsrShadow;
    ssr_core_init(&gSsr, &gSsrOps, &cfg);
    gSsr.prepared = 1;
    __atomic_store_n(&gSsrInitOk, 1u, __ATOMIC_RELEASE);
    thread_t t = nullptr;
    if (kernel_thread_start(ssrThread, nullptr, &t) != KERN_SUCCESS) {
      strlcpy(gSsrPackText, "step5: thread start failed", sizeof gSsrPackText);
      return -12;
    }
    __atomic_store_n(&gSsrStarted, 1u, __ATOMIC_RELEASE);
    thread_deallocate(t);
    gSsrStepDone = 5u;
    say("FastRPC step5: listener thread started");
  }
  return 0;
}

void ssrStartIfEnabled()
{
  // Auto-start FastRPC listener when muyu-sensors=1 (override with muyu-sensors-rpc=0 to step manually).
  if (adspBootArg("muyu-sensors-rpc", 1u) != 0u) {
    (void)ssrDoStep(5);
  } else {
    strlcpy(gSsrPackText, "idle: set kern.muyu_fastrpc_go=1..5", sizeof gSsrPackText);
  }
}

void updateQrtrStatsLocked()
{
  gQrtrStats[1] = static_cast<int32_t>(gQrtr.rx_packets);
  gQrtrStats[2] = static_cast<int32_t>(gQrtr.rx_data);
  gQrtrStats[3] = static_cast<int32_t>(gQrtr.rx_bad);
  gQrtrStats[4] = static_cast<int32_t>(gQrtr.tx_packets);
  gQrtrStats[5] = static_cast<int32_t>(gQrtr.tx_refused);
  gQrtrStats[8] = gQrtr.hello_received ? static_cast<int32_t>(gQrtr.remote_node) : -1;
  gQrtrStats[9] = static_cast<int32_t>(gQrtr.remote_count);
  gQrtrStats[12] = static_cast<int32_t>(gQrtr.rx_unrouted);
  gQrtrStats[14] = static_cast<int32_t>(gQrtr.resumes_sent);
  if (gQrtr.hello_received && gQrtrStats[0] == 2) gQrtrStats[0] = 3;
  qcom_qrtr_format_services(&gQrtr, gQrtrText, sizeof gQrtrText);
}

int qrtrGlinkSendLocked(void *, const uint8_t *packet, uint32_t length)
{
  if (__atomic_load_n(&gSensorsPaused, __ATOMIC_ACQUIRE) != 0u) return -1;
  if (!gGlinkStarted || !gQrtrChannel || !gQrtrChannel->up || gGlink.broken) return -1;
  return qcom_glink_send(&gGlink, gQrtrChannel, packet, length) == QcomGlinkOk ? 0 : -1;
}

void qrtrLocatorReceive(void *, QcomQrtr *q, uint32_t port, uint32_t node,
                        uint32_t from, const uint8_t *data, uint32_t length)
{
  uint8_t answer[480];
  QcomQmiMessage m;
  uint32_t size = 0;
  gQrtrStats[6]++;
  if (!qcom_qmi_parse(data, length, &m)) {
    const uint8_t *name = qcom_qmi_tlv(&m, 0x01u, &size);
    if (name) gQrtrStats[13] = static_cast<int32_t>(size | (size ? (static_cast<uint32_t>(name[0]) << 8) : 0u));
  }
  const uint32_t n = qcom_servloc_answer(
      kDomainsSensors, static_cast<unsigned>(sizeof kDomainsSensors / sizeof kDomainsSensors[0]),
      data, length, answer, sizeof answer);
  if (n && !qcom_qrtr_send_data(q, port, node, from, answer, n)) {
    gQrtrStats[7]++;
    gServlocAnswered++;
    gFastrpc.servloc_seen = gServlocAnswered;
  }
}

void qrtrExtPortReceive(void *, QcomQrtr *, uint32_t port, uint32_t node,
                        uint32_t from, const uint8_t *data, uint32_t length)
{
  enqueueQrtrRxLocked(QrtrEvPortRx, port, node, from, data, length);
}

void qrtrExtServiceHook(void *, QcomQrtr *, uint32_t service, uint32_t instance,
                        uint32_t node, uint32_t port, int added)
{
  enqueueQrtrSvcLocked(service, instance, node, port, added);
}

void qrtrExtDataHook(void *, QcomQrtr *, uint32_t port, uint32_t node,
                     uint32_t from, const uint8_t *data, uint32_t length)
{
  enqueueQrtrRxLocked(QrtrEvDataHook, port, node, from, data, length);
}

void qrtrGlinkState(void *, QcomGlinkChannel *, int up)
{
  if (up) {
    gQrtrStats[10]++;
    qcom_qrtr_reset_link(&gQrtr);
    gQrtrStats[0] = 2;
    if (__atomic_load_n(&gSensorsPaused, __ATOMIC_ACQUIRE) == 0u) qcom_qrtr_start(&gQrtr);
    say("IPCRTR: link up (QRTR hello sent=%u)", gQrtr.hello_sent);
  } else {
    gQrtrStats[11]++;
    qcom_qrtr_reset_link(&gQrtr);
    gQrtrStats[0] = 1;
    say("IPCRTR: link down");
  }
  updateQrtrStatsLocked();
}

void qrtrGlinkReceive(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t length)
{
  (void)qcom_qrtr_receive(&gQrtr, data, length);
  updateQrtrStatsLocked();
}

void fastrpcGlinkState(void *, QcomGlinkChannel *, int up)
{
  gFastrpc.ch_up = up ? 1u : 0u;
  if (!up) {
    gFastrpc.stage = QcomFastrpcIdle;
    say("FastRPC: fastrpcglink-apps-dsp down");
  } else {
    say("FastRPC: fastrpcglink-apps-dsp up (compute_cb%u pd=%u sid=0x%x/0x%x bank=%u)",
        gFastrpc.cb, gFastrpc.pd_type, gFastrpc.sid_a, gFastrpc.sid_b, gSsrBank);
  }
  if (__atomic_load_n(&gSsrInitOk, __ATOMIC_ACQUIRE)) {
    ssr_core_channel(&gSsr, up);
    ssrWake();
  }
}

void fastrpcGlinkReceive(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t length)
{
  gFastrpc.rx_count++;
  uint64_t rctx = 0;
  int32_t rv = -1;
  if (qcom_fastrpc_parse_rsp(data, length, &rctx, &rv) == 0) {
    gFastrpc.last_rv = rv;
    if (rv != 0) gFastrpc.stage = QcomFastrpcFault;
  }
  if (__atomic_load_n(&gSsrInitOk, __ATOMIC_ACQUIRE)) {
    ssr_core_receive(&gSsr, data, length);
    ssrWake();
  }
}

AudioBinding gBinding;
const AudioClient *gClient = nullptr;  // worker only

void audioState(void *, QcomGlinkChannel *, int up)
{
  if (gClient) gClient->state(up);
}

void audioReceive(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t length)
{
  if (gClient) gClient->receive(data, length);
}

// All receive callbacks execute under gStateLock. Do not send unrequested
// operations, initiate a channel open or wait for the DSP in these callbacks.
static void sleepMonState(void *, QcomGlinkChannel *channel, int up)
{
  if (channel != gSleepMon) return;
  if (!up) {
    gPowerPeer = 0;
    if (gPowerPending) {
      gPowerPending = false;
      IOLockWakeup(gStateLock, &gPowerPending, true);
    }
  }
  say("sleepmon: channel up=%d", up);
}

static void sleepMonReceive(void *, QcomGlinkChannel *channel, const uint8_t *p, uint32_t n)
{
  if (channel != gSleepMon || !p || n < 12) return;
  const uint32_t version = AdspPowerClients::read32(p + 4);
  const uint32_t feature = AdspPowerClients::read32(p + 8);
  if (feature == 1 && !gPowerRequested && AdspPowerClients::frame(p, n, 1)) {
    gPowerPeer = version;
  } else if (feature == 2 && gPowerPending) {
    gPowerPending = false;
    gPowerReceived = AdspPowerClients::decode(p, n, gPowerPeer, gPowerClients);
    if (!gPowerReceived && AdspPowerClients::frame(p, n, 2)) {
      const uint8_t *agg = p + AdspPowerClients::kAggregate;
      say("sleepmon: rejected stats result=%u count=%u", unsigned(agg[96]), AdspPowerClients::read32(agg + 100));
    }
    IOLockWakeup(gStateLock, &gPowerPending, true);
  }
  say("sleepmon: rx bytes=%u declared=%u peer=%u feature=%u", n, AdspPowerClients::read32(p), version, feature);
}

// One read per diagnostic boot. A response has no transaction ID, so a
// timeout must never be followed by another query using this channel.
static void samplePowerClients()
{
  if (!gReadPowerClients || !gStateLock) return;
  IOLockLock(gStateLock);
  if (gPowerRequested || !__atomic_load_n(&gPowerHandoverReady, __ATOMIC_ACQUIRE) ||
      !gPowerPeer || !gSleepMon || !gSleepMon->up || gGlink.broken || stopRequested()) {
    const uint32_t peer = gPowerPeer;
    const bool sent = gPowerRequested;
    IOLockUnlock(gStateLock);
    say("sleepmon: skipped peer=%u sent=%u", peer, unsigned(sent));
    return;
  }
  // Client statistics only. Never take an arbitrary command from a boot arg.
  const uint32_t request[] = {16, 2, 2, 1};
  gPowerRequested = true;
  gPowerPending = true;
  const int rc = qcom_glink_send(&gGlink, gSleepMon, request, sizeof(request));
  if (!rc) {
    uint64_t deadline = 0;
    clock_interval_to_deadline(100, kMillisecondScale, &deadline);
    while (gPowerPending) {
      if (IOLockSleepDeadline(gStateLock, &gPowerPending, deadline, THREAD_UNINT) != THREAD_AWAKENED) break;
    }
  }
  gPowerPending = false;
  const bool received = gPowerReceived;
  IOLockUnlock(gStateLock);
  say("sleepmon: query rc=%d received=%u", rc, unsigned(received));
  if (!received) return;
  // After the one-shot reply this buffer is immutable until reboot.
  const auto &r = gPowerClients;
  say("sleepmon: ticks=%llu fmt=%u count=%u adsp=%llu/%llu snoc=%llu/%llu",
      r.ticks, r.format, r.count, r.ab, r.ib, r.snocAb, r.snocIb);
  for (unsigned i = 0; i < r.count; ++i) {
    const auto &c = r.list[i];
    say("sleepmon: %u id=%u valid=%u name=%s process=%s bw=%llu pct=%u power=%u lat=%u island=%#x",
        i, c.id, unsigned(c.valid), c.name, c.process, c.requested, c.percent, c.power, c.latency, c.island);
  }
}

void serviceGlink()
{
  if (!gStateLock) return;
  IOLockLock(gStateLock);
  if (!gGlinkStarted) { IOLockUnlock(gStateLock); return; }
  if (!gGlink.rx.data) {
    uint32_t size = 0;
    if (volatile uint8_t *rx = item(MUYU_ADSP_ITEM_GLINK_RX, &size)) {
      qcom_glink_set_rx(&gGlink, rx, size);
      say("GLINK: DSP RX FIFO ready (%u bytes)", size);
    }
  }
  if (gAudioChannel && !gClient) gClient = gBinding.attach(gAudioChannel->up);
  const bool wasAgreed = gGlink.version_agreed;
  if (gGlink.rx.head) gLinkProgress.beforePoll(*gGlink.rx.head);
  qcom_glink_poll(&gGlink);
  if (gQrtrChannel && !stopRequested() && !__atomic_load_n(&gSensorsPaused, __ATOMIC_ACQUIRE) &&
      retryQrtrStartup(gQrtr, gGlink, *gQrtrChannel))
    updateQrtrStatsLocked();
  if (gSsrTxWaiting) IOLockWakeup(gStateLock, &gSsrTxWaiting, false);
  if (gLinkProgress.negotiating && (gGlink.broken ||
      (gGlink.version_agreed && gPmicChannel && gPmicChannel->up &&
       (!sensorsEnabled() || (gFastrpcChannel && gFastrpcChannel->up && gQrtrChannel && gQrtrChannel->up)))))
    gLinkProgress.negotiating = false;
  if (!wasAgreed && gGlink.version_agreed) say("GLINK: version agreed (features %#x)", gGlink.features);
  const bool agreedNow = gGlink.version_agreed && gStatus.stage >= MuyuAdspReady && gStatus.stage < MuyuAdspGlink;
  const uint64_t now = nowMs();
  gStatus.glinkIn = gGlink.rx_messages;
  gStatus.glinkOut = gGlink.tx_messages;
  gStatus.versionAgreed = gGlink.version_agreed;
  gStatus.broken = gGlink.broken;
  gStatus.unknownOpens = gGlink.unknown_opens;
  if (gPmicChannel && gPmicChannel->up && gStatus.stage >= MuyuAdspGlink && gStatus.stage < MuyuAdspChannelUp)
    gStatus.stage = MuyuAdspChannelUp;
  const AudioClient *client = gClient;
  IOLockUnlock(gStateLock);
  if (agreedNow) setStage(MuyuAdspGlink);
  if (sensorsEnabled()) drainQrtrEvents();
  gPmic.service(now);
  if (client) client->tick();
}

void service(uint32_t bits)
{
  if (bits & kEvAop) {
    IOLock *lock = __atomic_load_n(&gStateLock, __ATOMIC_ACQUIRE);
    if (lock) {
      IOLockLock(lock);
      if (gQmp.ram && gAoss.va) {
        qcom_qmp_step(&gQmp);
        IOLockWakeup(lock, &gQmp, true);
      }
      IOLockUnlock(lock);
    }
  }
  if (bits & (kEvSmp2p | kEvGlink | kEvSend)) serviceSmp2p();
  if (bits & (kEvGlink | kEvSend)) serviceGlink();
}

template <typename F>
bool waitUntil(uint32_t ms, F done)
{
  uint64_t deadline = 0;
  clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
  while (!done() && !stopRequested()) {
    const uint64_t now = mach_absolute_time();
    if (now >= deadline) return done();
    uint64_t left = 0;
    absolutetime_to_nanoseconds(deadline - now, &left);
    service(waitEvents(static_cast<uint32_t>(left / 1000000ULL) + 1u));
  }
  return done();
}

bool enableDoorbells()
{
  const uint32_t enable[3] = {
      ipccId(MUYU_ADSP_IPCC_CLIENT_LPASS, MUYU_ADSP_IPCC_SIG_SMP2P),
      ipccId(MUYU_ADSP_IPCC_CLIENT_LPASS, MUYU_ADSP_IPCC_SIG_GLINK_QMP),
      ipccId(MUYU_ADSP_IPCC_CLIENT_AOP, MUYU_ADSP_IPCC_SIG_GLINK_QMP),
  };
  const uint32_t cfg = rd(gIpcc, kIpccConfig);
  if (cfg & kIpccClearOnRecvRd) wr(gIpcc, kIpccConfig, cfg & ~kIpccClearOnRecvRd);
  for (unsigned i = 0; i < 3u; ++i) wr(gIpcc, kIpccRecvDisable, enable[i]);
  for (unsigned n = 0; n < 32u; ++n) {
    const uint32_t id = rd(gIpcc, kIpccRecvId);
    if (id == kIpccNone) break;
    if (id != enable[0] && id != enable[1] && id != enable[2] && !gIpccDemux.hasHandler(id))
      wr(gIpcc, kIpccRecvDisable, id);
    wr(gIpcc, kIpccRecvClear, id);
  }
  uint32_t readback = 0;
  uint64_t router = 0;
  __atomic_store_n(&gIrqBlocked, 0u, __ATOMIC_SEQ_CST);
  const IOReturn rc = armcpu_spi_attach(MUYU_ADSP_IPCC_INTID, false, ipccIrq, nullptr, &readback, &router);
  if (rc == kIOReturnSuccess && (readback & 0x7u) == 0x3u) {
    gIrqAttached = true;
    say("irq: SPI %u (INTID %u) attached (readback %#x)", MUYU_ADSP_IPCC_SPI, MUYU_ADSP_IPCC_INTID, readback);
  } else {
    if (rc == kIOReturnSuccess) (void)armcpu_spi_set_enabled(MUYU_ADSP_IPCC_INTID, false);
    gIrqAttached = false;
    say("irq: SPI %u attach rc %#x readback %#x; falling back to 20 ms IPCC poll", MUYU_ADSP_IPCC_SPI, unsigned(rc), readback);
  }
  if (gStateLock) IOLockLock(gStateLock);
  gStatus.irqAttached = gIrqAttached ? 1u : 0u;
  for (unsigned i = 0; i < 3u; ++i) wr(gIpcc, kIpccRecvEnable, enable[i]);
  gIpccDemux.forEachRegisteredSignal([](uint32_t id) {
    wr(gIpcc, kIpccRecvClear, id);
    wr(gIpcc, kIpccRecvEnable, id);
  });
  gDoorbellsOn = true;
  if (gStateLock) IOLockUnlock(gStateLock);
  return true;
}

int openPair(Image &dtb, Image &adsp, const char *source, char *path, size_t size)
{
  const bool modem = !strcmp(source, "modem:");
  snprintf(path, size, modem ? "%sadsp_dtb" : "%s/adsp_dtb.mbn", source);
  int rc = openImage(dtb, path);
  if (rc) return rc;
  snprintf(path, size, modem ? "%sadsp" : "%s/adsp.mbn", source);
  if ((rc = openImage(adsp, path))) releaseImage(dtb);
  return rc;
}

int openFirmware(Image &dtb, Image &adsp, char *path, size_t size, const char *chosen)
{
  // Backoff waiting for NativeUfs modem_a/modem_b: 500 ms -> 1 s -> 2 s -> 3 s cap (~59 s max).
  // Previously {1, 2, 4, 8, 16, 30} s stalled 16-30 s past UFS readiness around the 15 s mark,
  // delaying AppleSmartBattery publication and keeping MuyuThermal at Profile::Unknown (80% X4).
  static const uint32_t pausesMs[] = {
      500,  500,  1000, 1000, 1000, 1000, 1000, 1000, 1000, 1000, 1000,
      2000, 2000, 2000, 2000, 2000,
      3000, 3000, 3000, 3000, 3000, 3000, 3000, 3000, 3000, 3000, 3000, 3000, 3000,
  };
  const char *source = (chosen && chosen[0]) ? chosen : "modem:";
  for (unsigned i = 0;; ++i) {
    if (stopRequested()) return EINTR;
    const int rc = openPair(dtb, adsp, source, path, size);
    if (!rc) {
      if (i) say("firmware readable after %u retries (%s)", i, path);
      return 0;
    }
    if (rc != ENOENT && rc != ENXIO && rc != EIO) return rc;
    if (i == sizeof pausesMs / sizeof pausesMs[0]) return rc;
    if (!i) say("firmware not readable yet (%s: %d); retrying (500ms-3s backoff, 59s max)", path, rc);
    sleepStoppableMs(pausesMs[i]);
  }
}

uint8_t *allocIntent(uint32_t size) { return static_cast<uint8_t *>(IOMallocData(size)); }
void freeIntent(uint8_t *data, uint32_t size) { IOFreeData(data, size); }

bool startGlink()
{
  say("GLINK: SMEM items 478/479 (%u B FIFO), channel PMIC_RTR_ADSP_APPS", MUYU_ADSP_GLINK_FIFO);
  int rc = allocItem(MUYU_ADSP_ITEM_GLINK_DESC, 32u);
  if (!rc) rc = allocItem(MUYU_ADSP_ITEM_GLINK_TX, MUYU_ADSP_GLINK_FIFO);
  uint32_t size = 0;
  volatile uint8_t *desc = item(MUYU_ADSP_ITEM_GLINK_DESC, nullptr);
  volatile uint8_t *txf = item(MUYU_ADSP_ITEM_GLINK_TX, &size);
  if (rc || !desc || !txf) {
    failStage(MuyuAdspGlink, rc ? rc : -2);
    return false;
  }
  volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(desc);
  const QcomGlinkFifo tx = {&d[1], &d[0], txf, size};
  const QcomGlinkFifo rx = {&d[3], &d[2], nullptr, 0};
  qcom_glink_init(&gGlink, tx, rx, kickGlink, nullptr);
  gGlink.dynamic_intents = 1u;
  gGlink.intent_alloc = allocIntent;
  gGlink.intent_free = freeIntent;
  gPmicChannel = gPmic.open(gGlink, kPmicIntentSize, kPmicIntentCount, gPmicStorage);
  if (!gPmicChannel) {
    failStage(MuyuAdspGlink, -12);
    return false;
  }
  if (muyuAudioStandalone() || (muyuAudioMode() & 2u)) {
    const QcomGlinkClient audioClient = {audioState, audioReceive};
    gAudioChannel = qcom_glink_channel(&gGlink, "adsp_apps", 512, 20, gAudioStorage,
                                       &audioClient, nullptr, 0);
    if (gAudioChannel && qcom_glink_remote_storage(gAudioChannel, gAudioPeerIntents, QCOM_GLINK_MAX_REMOTE_INTENTS))
      say("audio adsp_apps: using embedded peer table");
    say("audio adsp_apps %s", gAudioChannel ? "registered" : "registration failed");
  }
  if (sensorsEnabled()) {
    IOLockLock(gStateLock);
    qcom_qrtr_init(&gQrtr, kQrtrLocalNode, qrtrGlinkSendLocked, nullptr);
    qcom_qrtr_set_service_hook(&gQrtr, qrtrExtServiceHook, nullptr);
    qcom_qrtr_set_data_hook(&gQrtr, qrtrExtDataHook, nullptr);
    (void)qcom_qrtr_add_service(&gQrtr, QCOM_SERVLOC_SERVICE, QCOM_SERVLOC_INSTANCE,
                                kQrtrServlocPort, qrtrLocatorReceive, nullptr);
    for (unsigned i = 0; i < QCOM_QRTR_MAX_LOCAL; ++i) {
      if (gExtPorts[i].used && gExtPorts[i].fn) {
        (void)qcom_qrtr_add_service(&gQrtr, 0u, 0u, gExtPorts[i].port,
                                    qrtrExtPortReceive, &gExtPorts[i]);
      }
    }
    qcom_fastrpc_state_init(&gFastrpc);
    const QcomGlinkClient qrtrClient = {qrtrGlinkState, qrtrGlinkReceive};
    gQrtrChannel = qcom_glink_channel(&gGlink, "IPCRTR", kQrtrIntentSize, kQrtrIntentCount,
                                      gQrtrStorage, &qrtrClient, nullptr, 0);
    gQrtrStats[0] = gQrtrChannel ? 1 : -1;
    const QcomGlinkClient fastrpcClient = {fastrpcGlinkState, fastrpcGlinkReceive};
    gFastrpcChannel = qcom_glink_channel(&gGlink, MUYU_FASTRPC_CHANNEL, kFastrpcIntentSize,
                                         kFastrpcIntentCount, gFastrpcStorage,
                                         &fastrpcClient, nullptr, 0);
    updateQrtrStatsLocked();
    IOLockUnlock(gStateLock);
    say("sensors opt-in (muyu-sensors=1): IPCRTR %s, %s %s (cb%u pd=%u sid=0x%x/0x%x)",
        gQrtrChannel ? "registered" : "FAILED", MUYU_FASTRPC_CHANNEL,
        gFastrpcChannel ? "registered" : "FAILED", MUYU_FASTRPC_COMPUTE_CB,
        MUYU_FASTRPC_PD_SENSORS, MUYU_FASTRPC_SID_A, MUYU_FASTRPC_SID_B);
  }
  if (gReadPowerClients) {
    const QcomGlinkClient listener = {sleepMonState, sleepMonReceive};
    gSleepMon = qcom_glink_channel(&gGlink, "sleepmonglink-apps-adsp", AdspPowerClients::kBytes, 2,
                                   gSleepMonStorage, &listener, nullptr, 0);
    say("sleepmon: registered=%u", unsigned(gSleepMon != nullptr));
  }
  gLinkProgress.start(nowMs());
  gGlinkStarted = true;
  serviceGlink();
  return true;
}

bool coldStart(const MuyuAdspSurvey &surveyed)
{
  // If ADSP is already ready and healthy (warm reboot / pre-booted), skip PAS and attach directly.
  if (surveyed.slave > 0 && (surveyed.slave & MUYU_ADSP_SMP2P_READY) && !(surveyed.slave & MUYU_ADSP_SMP2P_FATAL)) {
    say("ADSP already running (slave-kernel %#x), attaching doorbells + GLINK directly", surveyed.slave);
    if ((surveyed.items & (1u << 1)) != 0) {
      if (volatile uint8_t *out = item(MUYU_ADSP_ITEM_SMP2P_OUT, nullptr)) {
        gP2p.out = reinterpret_cast<volatile uint32_t *>(out);
        gP2p.local_pid = 0;
        gP2p.remote_pid = MUYU_ADSP_REMOTE_PID;
      }
    } else if (allocItem(MUYU_ADSP_ITEM_SMP2P_OUT, QCOM_SMP2P_ITEM_BYTES) == 0) {
      qcom_smp2p_init_out(&gP2p, reinterpret_cast<volatile uint32_t *>(item(MUYU_ADSP_ITEM_SMP2P_OUT, nullptr)), 0,
                          MUYU_ADSP_REMOTE_PID);
      gStopEntry = qcom_smp2p_add_entry(&gP2p, "master-kernel");
    }
    setStage(MuyuAdspSmp2p);
    if (!beginStep(MuyuAdspDoorbells, "IPCC 0x406000")) return false;
    enableDoorbells();
    setStage(MuyuAdspDoorbells);
    gBootedForHandover = true;
    serviceSmp2p();
    setStage(MuyuAdspReady);
    return true;
  }

  Image &dtb = gDtbImage, &adsp = gAdspImage;
  char path[112] = "";
  const char *chosen = gCfg.fwDir[0] ? gCfg.fwDir : nullptr;
  if (!beginStep(MuyuAdspFirmware, chosen ? chosen : "modem_a/modem_b image/ via NativeUfs")) return false;
  int rc = openFirmware(dtb, adsp, path, sizeof path, chosen);
  if (rc) {
    noteText("fw: ", path);
    failStage(MuyuAdspFirmware, rc);
    return false;
  }
  gStatus.adspKib = static_cast<uint32_t>(adsp.size >> 10);
  say("firmware: %s (%u KiB, %u segs; DTB %u segs)", path, gStatus.adspKib, adsp.mdt.count, dtb.mdt.count);
  setStage(MuyuAdspFirmware);

  if (!beginStep(MuyuAdspSmp2p, "SMEM item 429 (TCSR mutex 3)")) {
    releaseImage(dtb);
    releaseImage(adsp);
    return false;
  }
  if ((rc = allocItem(MUYU_ADSP_ITEM_SMP2P_OUT, QCOM_SMP2P_ITEM_BYTES))) {
    failStage(MuyuAdspSmp2p, rc);
    releaseImage(dtb);
    releaseImage(adsp);
    return false;
  }
  uint32_t outBytes = 0;
  auto *out = reinterpret_cast<volatile uint32_t *>(item(MUYU_ADSP_ITEM_SMP2P_OUT, &outBytes));
  if (!out || outBytes < QCOM_SMP2P_ITEM_BYTES) {
    failStage(MuyuAdspSmp2p, -22);
    releaseImage(dtb);
    releaseImage(adsp);
    return false;
  }
  qcom_smp2p_init_out(&gP2p, out, 0, MUYU_ADSP_REMOTE_PID);
  gStopEntry = qcom_smp2p_add_entry(&gP2p, "master-kernel");
  if (gSleepStateRequested) {
    IOLockLock(gStateLock);
    const bool added = gSleepState.advertise(gP2p, outBytes);
    IOLockUnlock(gStateLock);
    say("SMP2P sleepstate advertised=%u mask=%#x", unsigned(added), AdspSleepState::kAwake);
  }
  setStage(MuyuAdspSmp2p);

  if (!beginStep(MuyuAdspDoorbells, "IPCC 0x406000 (SPI 229 / poll fallback)")) {
    releaseImage(dtb);
    releaseImage(adsp);
    return false;
  }
  enableDoorbells();
  kickSmp2p();
  setStage(MuyuAdspDoorbells);

  if (gCfg.qmp) {
    if (!beginStep(MuyuAdspLoadState, "AOSS QMP load_state=adsp")) {
      releaseImage(dtb);
      releaseImage(adsp);
      return false;
    }
    IOLock *qmpTxLock = __atomic_load_n(&gQmpTxLock, __ATOMIC_ACQUIRE);
    if (qmpTxLock) IOLockLock(qmpTxLock);
    auto stepQmpLocked = []() -> int {
      IOLock *stLock = __atomic_load_n(&gStateLock, __ATOMIC_ACQUIRE);
      if (stLock) IOLockLock(stLock);
      const int st = (gQmp.ram && gAoss.va) ? qcom_qmp_step(&gQmp) : QcomQmpBadDescriptor;
      if (stLock) IOLockUnlock(stLock);
      return st;
    };
    if (gStateLock) IOLockLock(gStateLock);
    qcom_qmp_init(&gQmp, reinterpret_cast<volatile uint32_t *>(gAoss.va), MUYU_ADSP_AOSS_SIZE, kickAop, nullptr);
    if (gStateLock) IOLockUnlock(gStateLock);
    int qmpState = stepQmpLocked();
    for (int phase = 0; phase < 4 && qmpState > 0 && qmpState != QcomQmpOpen; ++phase) {
      waitUntil(1000u, [&] {
        qmpState = stepQmpLocked();
        return qmpState == QcomQmpOpen || qmpState < 0;
      });
    }
    if (qmpState != QcomQmpOpen) {
      if (qmpTxLock) IOLockUnlock(qmpTxLock);
      failStage(MuyuAdspLoadState, qmpState);
      releaseImage(dtb);
      releaseImage(adsp);
      return false;
    }
    if (gStateLock) IOLockLock(gStateLock);
    (void)qcom_qmp_send(&gQmp, "{class: image, res: load_state, name: adsp, val: on}");
    if (gStateLock) IOLockUnlock(gStateLock);
    const bool qmpOk = waitUntil(1000u, [&] { return stepQmpLocked() == QcomQmpOpen; });
    if (!qmpOk) {
      if (gStateLock) IOLockLock(gStateLock);
      if (gQmp.ram && gAoss.va) qcom_qmp_abandon(&gQmp);
      if (gStateLock) IOLockUnlock(gStateLock);
      if (qmpTxLock) IOLockUnlock(qmpTxLock);
      failStage(MuyuAdspLoadState, -60);
      releaseImage(dtb);
      releaseImage(adsp);
      return false;
    }
    if (qmpTxLock) IOLockUnlock(qmpTxLock);
    say("qmp: AOP took load_state=adsp");
    setStage(MuyuAdspLoadState);
  }

  if (gCfg.rpmh) {
    if (!beginStep(MuyuAdspRails, "cmd-db lcx.lvl/lmx.lvl proxy votes")) {
      releaseImage(dtb);
      releaseImage(adsp);
      return false;
    }
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(MUYU_ADSP_CMD_DB_SIZE));
    uint32_t lcx = 0, lmx = 0;
    const bool ok = db && readCmdDb(db) && !qcom_cmd_db_find(db, MUYU_ADSP_CMD_DB_SIZE, "lcx.lvl", &gLcx) &&
                    !qcom_cmd_db_find(db, MUYU_ADSP_CMD_DB_SIZE, "lmx.lvl", &gLmx) &&
                    !qcom_rpmh_level_index(&gLcx, 0xffffffffu, &lcx) &&
                    !qcom_rpmh_level_index(&gLmx, 0xffffffffu, &lmx);
    if (db) IOFreeData(db, MUYU_ADSP_CMD_DB_SIZE);
    if (!ok) {
      failStage(MuyuAdspRails, -2);
      releaseImage(dtb);
      releaseImage(adsp);
      return false;
    }
    // Even a failed transaction may have reached one of the two rails.
    gRails.releaseOwed = true;
    if ((rc = voteRails(lcx, lmx, "proxy votes for ADSP start"))) {
      failStage(MuyuAdspRails, rc);
      dropVotes();
      releaseImage(dtb);
      releaseImage(adsp);
      return false;
    }
    setStage(MuyuAdspRails);
  }

  rc = startImage(dtb, "DTB", MUYU_ADSP_PAS_DTB, MUYU_ADSP_DTB_BASE, MUYU_ADSP_DTB_SIZE, MuyuAdspDtbMeta);
  if (rc) {
    if (rc < 0) {
      const int step = static_cast<int>(gCurrentStep);
      failStage(step, rc);
      if (step > MuyuAdspDtbInit) shutdownDsp(true, false);
      dropVotes();
    }
    releaseImage(dtb);
    releaseImage(adsp);
    return false;
  }

  rc = startImage(adsp, "ADSP", MUYU_ADSP_PAS_ADSP, MUYU_ADSP_IMAGE_BASE, MUYU_ADSP_IMAGE_SIZE, MuyuAdspMeta);
  if (rc) {
    if (rc < 0) {
      const int step = static_cast<int>(gCurrentStep);
      failStage(step, rc);
      shutdownDsp(true, step > MuyuAdspInit);
      dropVotes();
    }
    releaseImage(dtb);
    releaseImage(adsp);
    return false;
  }

  if (!beginStep(MuyuAdspReady, "SMP2P slave-kernel ready")) {
    releaseImage(dtb);
    releaseImage(adsp);
    return false;
  }
  gBootedForHandover = true;
  serviceSmp2p();
  const uint64_t began = mach_absolute_time();
  const bool ready = waitUntil(5000u, [] { return (gSlave & (MUYU_ADSP_SMP2P_READY | MUYU_ADSP_SMP2P_FATAL)) != 0; });
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
  gStatus.readyMs = static_cast<uint32_t>(ns / 1000000ULL);
  releaseImage(dtb);
  releaseImage(adsp);
  if (!ready || (gSlave & MUYU_ADSP_SMP2P_FATAL)) {
    noteCrash();
    failStage(MuyuAdspReady, ready ? -5 : -60);
    shutdownDsp(true, true);
    dropVotes();
    return false;
  }
  say("ready after %u ms", gStatus.readyMs);
  setStage(MuyuAdspReady);
  return true;
}

void unmapAll()
{
  gHavePart = false;
  gSmem = {};
  gPart = {};
  gP2p = {};
  gQmp = {};
  unmapWindow(gRsc);
  unmapWindow(gAoss);
  unmapWindow(gIpcc);
  unmapWindow(gMutex);
  unmapWindow(gSmemW);
}

void stopTransport()
{
  __atomic_store_n(&gIrqBlocked, 1u, __ATOMIC_SEQ_CST);
  if (gIrqAttached) (void)armcpu_spi_set_enabled(MUYU_ADSP_IPCC_INTID, false);
  while (__atomic_load_n(&gIrqActive, __ATOMIC_SEQ_CST)) IOSleep(1); // no-poll-exempt: one-time IRQ drain on transport stop
  bool ownDtb = false, ownDsp = false;
  Window aossUnmap = {}, ipccUnmap = {};
  if (gStateLock) IOLockLock(gStateLock);
  detachSleepState();
  gIrqAttached = gDoorbellsOn = gGlinkStarted = false;
  gStatus.irqAttached = 0;
  gQmp = {};
  aossUnmap = gAoss;
  gAoss = {};
  ipccUnmap = gIpcc;
  gIpcc = {};
  ownDtb = gOwnDtb;
  gOwnDtb = false;
  ownDsp = gOwnDsp;
  gOwnDsp = false;
  gBootedForHandover = false;
  gRails.invalidate();
  __atomic_store_n(&gPowerHandoverReady, false, __ATOMIC_RELEASE);
  if (sensorsEnabled()) {
    qcom_qrtr_reset_link(&gQrtr);
    gQrtrStats[0] = 0;
    gFastrpc.ch_up = 0u;
    gFastrpc.stage = QcomFastrpcIdle;
    updateQrtrStatsLocked();
  }
  qcom_glink_deinit(&gGlink);
  gAudioChannel = gPmicChannel = gQrtrChannel = gFastrpcChannel = nullptr;
  gSleepMon = nullptr;
  gPowerPeer = 0;
  if (gPowerPending) {
    gPowerPending = false;
    IOLockWakeup(gStateLock, &gPowerPending, true);
  }
  if (gStateLock) {
    IOLockWakeup(gStateLock, &gQmp, true);
    IOLockUnlock(gStateLock);
  }
  unmapWindow(ipccUnmap);
  unmapWindow(aossUnmap);
  if (sensorsEnabled()) drainQrtrEvents();
  if (gSleepStateRequested) publishSleepState();
  // Do not hold gStateLock across SMC/RPMh calls: secureCall() locks gStateLock.
  // Do not shut down an ADSP that was already running on entry.
  if (ownDsp) shutdownPas(MUYU_ADSP_PAS_ADSP);
  if (ownDtb) shutdownPas(MUYU_ADSP_PAS_DTB);
  reconcileRails();
  dropVotes();
  unmapAll();
}

bool startTransport()
{
  bool ready = false;
  for (unsigned attempt = 0; attempt < 4 && !stopRequested(); ++attempt) {
    if (attempt) {
      const unsigned delayMs = 250u << (attempt - 1u);
      say("startup retry %u in %u ms", attempt, delayMs);
      sleepStoppableMs(delayMs);
      if (stopRequested()) break;
      IOLockLock(gStateLock);
      gStatus.error = 0;
      IOLockUnlock(gStateLock);
    }
    if (!ready) {
      int which = 0;
      if (!mapAll(&which)) {
        failStage(MuyuAdspMapped, which);
        unmapAll();
        continue;
      }
      setStage(MuyuAdspMapped);
      MuyuAdspSurvey sv;
      surveyImpl(&sv);
      setStage(MuyuAdspSurveyed);
      if (!coldStart(sv)) {
        // Never replay PAS commands or defeat a diagnostic stop.
        if (gCfg.stopStep || gDoorbellsOn || gCurrentStep == MuyuAdspFirmware) break;
        continue;
      }
      ready = true;
    }
    if (!stopRequested() && startGlink()) return true;
  }
  return false;
}

void adspThread(void *, wait_result_t)
{
  thread_set_thread_name(current_thread(), "muyu-adsp-glink");
  if (!startTransport()) {
    stopTransport();
    return;
  }

  if (gSleepStateRequested) {
    // Leave a warm or pre-booted peer's existing table untouched. Only the
    // cold path above created the slot. Do not bind a missing or short peer.
    uint32_t inBytes = 0;
    auto *in = reinterpret_cast<volatile uint32_t *>(item(MUYU_ADSP_ITEM_SMP2P_IN, &inBytes));
    IOLockLock(gStateLock);
    gSleepStateLive = gDoorbellsOn && gIpcc.va && gP2p.in == in && inBytes >= QCOM_SMP2P_ITEM_BYTES &&
                      gSleepState.awake(gP2p) && gP2p.negotiated;
    IOLockUnlock(gStateLock);
    publishSleepState();
  }

  uint64_t lastLoopMs = nowMs();
  while (!stopRequested()) {
    const uint64_t now = nowMs();
    uint64_t dl = gPmic.deadline(now);
    if (gClient) dl = gClient->deadline(now, dl, now > lastLoopMs + 1500ULL ? now - lastLoopMs : 0);
    if (gRails.retryAt && (!dl || gRails.retryAt < dl)) dl = gRails.retryAt;
    lastLoopMs = now;
    uint32_t waitMs = 0;
    if (dl) waitMs = dl <= now ? 1u : static_cast<uint32_t>(dl - now > 1000ULL ? 1000u : dl - now);
    waitMs = gLinkProgress.nextWait(now, waitMs);
    const uint32_t bits = waitEvents(waitMs);
    if (bits & kEvStop || stopRequested()) break;
    service(bits | (dl ? kEvGlink : 0u));
  }
  if (gClient) gClient->shutdown([] { service(kEvGlink | kEvSend); });
  if (gPmicChannel && gPmicChannel->up && !gGlink.broken && gPmic.beginStop()) {
    const uint64_t stopDeadline = nowMs() + 500ULL;
    while (nowMs() < stopDeadline) {
      serviceGlink();
      if (!gPmic.pending() || gGlink.broken) break;
      (void)waitEvents(20u);
    }
    gPmic.endStop();
  }
  stopTransport();
  say("adspThread exiting (stop requested)");
}

}  // namespace

const char *muyu_adsp_stage_name(int s)
{
  switch (s) {
    case MuyuAdspIdle: return "idle";
    case MuyuAdspMapped: return "mapped";
    case MuyuAdspSurveyed: return "surveyed";
    case MuyuAdspFirmware: return "firmware";
    case MuyuAdspSmp2p: return "smp2p";
    case MuyuAdspDoorbells: return "doorbells";
    case MuyuAdspLoadState: return "load-state";
    case MuyuAdspRails: return "rails";
    case MuyuAdspDtbMeta: return "dtb-meta";
    case MuyuAdspDtbInit: return "dtb-init";
    case MuyuAdspDtbSetup: return "dtb-mem-setup";
    case MuyuAdspDtbLoad: return "dtb-load";
    case MuyuAdspDtbAuth: return "dtb-auth";
    case MuyuAdspMeta: return "adsp-meta";
    case MuyuAdspInit: return "adsp-init";
    case MuyuAdspSetup: return "adsp-mem-setup";
    case MuyuAdspLoad: return "adsp-load";
    case MuyuAdspAuth: return "adsp-auth";
    case MuyuAdspReady: return "ready";
    case MuyuAdspGlink: return "glink";
    case MuyuAdspChannelUp: return "channel-up";
    default: return "unknown";
  }
}

int muyu_adsp_survey(MuyuAdspSurvey *out)
{
  if (!out) return -22;
  *out = {};
  out->slave = -1;
  if (__atomic_exchange_n(&gSurveyBusy, 1u, __ATOMIC_SEQ_CST)) return -16;
  if (__atomic_load_n(&gStarted, __ATOMIC_SEQ_CST)) {
    __atomic_store_n(&gSurveyBusy, 0u, __ATOMIC_SEQ_CST);
    return -16;
  }
  int which = 0;
  if (mapAll(&which)) surveyImpl(out);
  else out->mapped = which;
  unmapAll();
  __atomic_store_n(&gSurveyBusy, 0u, __ATOMIC_SEQ_CST);
  return which ? -1 : 0;
}

bool registerAudio(const AudioClient *client)
{
  if (!gBinding.publish(client)) return false;
  wakeAudio();
  return true;
}

bool adspClientRequested() { return muyuAudioStandalone(); }
void wakeAudio() { wake(kEvSend); }
bool audioStopping() { return stopRequested(); }
bool audioStarted() { return __atomic_load_n(&gStarted, __ATOMIC_ACQUIRE) != 0; }
bool linkBroken() {
  if (!gStateLock) return true;
  IOLockLock(gStateLock); const bool broken = gGlink.broken; IOLockUnlock(gStateLock); return broken;
}
bool audioUp() {
  if (!gStateLock) return false;
  IOLockLock(gStateLock); const bool up = gGlinkStarted && gAudioChannel && gAudioChannel->up; IOLockUnlock(gStateLock); return up;
}
bool pmicUp() {
  if (!gStateLock) return false;
  IOLockLock(gStateLock); const bool up = gGlinkStarted && gPmicChannel && gPmicChannel->up; IOLockUnlock(gStateLock); return up;
}
uint32_t slaveBits() { return gSlave; }
int sendAudio(const void *data, uint32_t size)
{
  if (!data || !size || !gStateLock) return QcomGlinkNotOpen;
  IOLockLock(gStateLock);
  if (!gGlinkStarted || !gAudioChannel || !gAudioChannel->up) {
    IOLockUnlock(gStateLock);
    return QcomGlinkNotOpen;
  }
  const int rc = qcom_glink_send(&gGlink, gAudioChannel, data, size);
  IOLockUnlock(gStateLock);
  return rc;
}

}  // namespace muyuadsp

// Unconditionally wake the ADSP thread on system resume to drain any GLINK/SMP2P/AOP
// FIFO messages whose IPCC doorbell was cleared in s2idle.
extern "C" void muyu_adsp_wake_drain(void)
{
  if (__atomic_load_n(&muyuadsp::gStarted, __ATOMIC_ACQUIRE)) {
    muyuadsp::wake(muyuadsp::kEvGlink | muyuadsp::kEvSmp2p | muyuadsp::kEvAop);
  }
}

static int sendAopMessage(const char *msg, uint32_t len, uint32_t paddedBytes);

class MuyuAdspWakeAction : public IOService {
  OSDeclareDefaultStructors(MuyuAdspWakeAction)
 public:
  void monitor(bool entering) {
    auto &vx = muyuadsp::gVx;
    if (!vx.enabled) return;
    vx.transition(entering, [](const char *text, uint32_t bytes) {
      return sendAopMessage(text, 0, bytes);
    });
    char text[144];
    snprintf(text, sizeof text, "pending=%u request=%u restore=%u enter-rc=%d exit-rc=%d errors=%u",
             unsigned(vx.pending), vx.requests, vx.restores, vx.enterRc, vx.exitRc, vx.errors);
    setProperty("muyu-vx-monitor", text);
  }

  IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override {
    if (name && name->isEqualTo("IOPlatformSleepAction")) {
      muyuadsp::samplePowerClients();
      muyuadsp::platformSleepState(true);
      monitor(true);
      return kIOReturnSuccess;
    }
    if (name && name->isEqualTo("IOPlatformWakeAction")) {
      monitor(false);
      muyuadsp::platformSleepState(false);
      muyu_adsp_wake_drain();
      return kIOReturnSuccess;
    }
    return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
  }
};
OSDefineMetaClassAndStructors(MuyuAdspWakeAction, IOService)

// Run after the DPU's priority 90000 on entry and before it on resume.
// Keep the existing SMP2P notification and wake drain at priority 80000.
// All QMP work runs in thread context, outside the stopped-CPU loop.
class MuyuDdrObservation : public IOService {
  OSDeclareDefaultStructors(MuyuDdrObservation)
  muyuadsp::Window stats{};
  muyuadsp::CliffsDdrStats sample[2]{};
  bool pending = false;
  unsigned sequence = 0;

 public:
  bool start(IOService *provider) override {
    using Stats = muyuadsp::CliffsDdrStats;
    if (!IOService::start(provider)) return false;
    if (!muyuadsp::mapWindow(stats, Stats::kBase, Stats::kWindow, kIOMapInhibitCache | kIOMapReadOnly)) {
      muyuadsp::unmapWindow(stats);
      IOService::stop(provider);
      return false;
    }
    setProperty("muyu-ddr-sequence", sequence, 32);
    return true;
  }
  void stop(IOService *provider) override {
    muyuadsp::unmapWindow(stats);
    IOService::stop(provider);
  }
  IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override {
    const bool entering = name && name->isEqualTo("IOPlatformSleepAction");
    if (!entering && (!name || !name->isEqualTo("IOPlatformWakeAction")))
      return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
    if (pending == entering || !stats.va) return kIOReturnSuccess;
    pending = entering;
    auto &s = sample[entering ? 0 : 1];
    s.capture([](const char *message, uint32_t bytes) { return sendAopMessage(message, 0, bytes); },
              [this](uint32_t off) { return muyuadsp::rd(stats, off); },
              []() {
                uint64_t ticks = 0;
                __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r" (ticks) : : "memory");
                return ticks;
              });
    if (!entering) {
      const auto &a = sample[0];
      const auto &b = sample[1];
      char status[192];
      const bool entry = a.valid && setProperty("muyu-ddr-entry", sample[0].words, sizeof(a.words));
      const bool wake = b.valid && setProperty("muyu-ddr-wake", sample[1].words, sizeof(b.words));
      if (!entry) removeProperty("muyu-ddr-entry");
      if (!wake) removeProperty("muyu-ddr-wake");
      snprintf(status, sizeof status, "n=%u entry=%u,%d,%d,%llu wake=%u,%d,%d,%llu",
               ++sequence, unsigned(entry), a.syncRc, a.voteRc, a.ticks,
               unsigned(wake), b.syncRc, b.voteRc, b.ticks);
      setProperty("muyu-ddr-report", status);
      setProperty("muyu-ddr-sequence", sequence, 32);
    }
    return kIOReturnSuccess;
  }
};
OSDefineMetaClassAndStructors(MuyuDdrObservation, IOService)

namespace muyuadsp {
namespace {
MuyuAdspWakeAction *gWakeAction = nullptr;

void registerDdrObservation(IOService *resources)
{
  if (adspBootArg("muyu-ddr-mon", 0) != 1 || adspBootArg("piano-sleep-vx", 0) != 1) return;
  auto *svc = OSTypeAlloc(MuyuDdrObservation);
  if (!svc || !svc->init()) {
    OSSafeReleaseNULL(svc);
    return;
  }
  svc->setName("MuyuDdrObservation");
  svc->setProperty("IOPlatformSleepAction", 95000u, 32);
  svc->setProperty("IOPlatformWakeAction", 95000u, 32);
  if (!svc->attach(resources)) {
    svc->release();
    return;
  }
  if (!svc->start(resources)) {
    svc->detach(resources);
    svc->release();
    return;
  }
  svc->registerService();
  svc->release();
}

void publishSleepState()
{
  MuyuAdspWakeAction *svc = __atomic_load_n(&gWakeAction, __ATOMIC_ACQUIRE);
  if (!svc) return;
  IOLockLock(gStateLock);
  const AdspSleepState state = gSleepState;
  const bool live = gSleepStateLive && state.valid(gP2p);
  const bool awake = live && state.awake(gP2p);
  const int see = live && !qcom_smp2p_check_in(gP2p.in, 0, MUYU_ADSP_REMOTE_PID)
                    ? qcom_smp2p_find_in(&gP2p, "sleepstate_see") : -1;
  const int event = see < 0 ? -1 : int(qcom_smp2p_in_value(&gP2p, see) & 1u);
  IOLockUnlock(gStateLock);
  char text[152];
  snprintf(text, sizeof text, "slot=%d live=%u awake=%u pending=%u sleep=%u wake=%u errors=%u see=%d",
           state.slot, unsigned(live), unsigned(awake), unsigned(state.pending),
           state.sleeps, state.wakes, state.errors, event);
  svc->setProperty("muyu-adsp-sleepstate", text);
}

void publishRailState()
{
  __atomic_store_n(&gPowerHandoverReady, gRails.settled(), __ATOMIC_RELEASE);
  MuyuAdspWakeAction *svc = __atomic_load_n(&gWakeAction, __ATOMIC_ACQUIRE);
  if (!svc) return;
  char text[160];
  snprintf(text, sizeof(text), "gen=%u signal=%u accepted=%u clear=%u release-owed=%u failures=%u rc=%d",
           gRails.generation, unsigned(gRails.signalled), unsigned(gRails.accepted),
           unsigned(gRails.pendingClear), unsigned(gRails.releaseOwed), gRails.failures, gRails.lastError);
  svc->setProperty("muyu-adsp-rails", text);
}

void registerAdspWakeAction()
{
  if (__atomic_load_n(&gWakeAction, __ATOMIC_ACQUIRE)) return;
  IOService *resources = IOService::getResourceService();
  if (!resources) return;
  MuyuAdspWakeAction *svc = OSTypeAlloc(MuyuAdspWakeAction);
  if (!svc || !svc->init()) {
    OSSafeReleaseNULL(svc);
    return;
  }
  svc->setName("MuyuAdspWakeAction");
  if (gVx.enabled) svc->setProperty("muyu-vx-mode", gVx.rbsc ? "rbsc" : "cxpc");
  if (gSleepStateRequested || gVx.enabled || gReadPowerClients) svc->setProperty("IOPlatformSleepAction", 80000u, 32);
  svc->setProperty("IOPlatformWakeAction", 80000u, 32);
  if (!svc->attach(resources)) {
    svc->release();
    return;
  }
  if (!svc->start(resources)) {
    svc->detach(resources);
    svc->release();
    return;
  }
  __atomic_store_n(&gWakeAction, svc, __ATOMIC_RELEASE);
  if (gSleepStateRequested) publishSleepState();
  svc->monitor(false); // publish initial counters, no request pending
  svc->registerService();
  registerDdrObservation(resources);
}
}  // namespace

void muyu_adsp_start()
{
  uint32_t expected = 0;
  if (!__atomic_compare_exchange_n(&gStarted, &expected, 1u, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return;
  while (__atomic_load_n(&gSurveyBusy, __ATOMIC_SEQ_CST)) IOSleep(1); // no-poll-exempt: one-time startup wait for in-flight survey
  gCfg = buildAdspConfig();
  gSleepStateRequested = adspBootArg("muyu-adsp-sleepstate", 0) == 1;
  gReadPowerClients = adspBootArg("muyu-adsp-clients", 0) == 1 && adspBootArg("muyu-adsp-trace", 0) == 1;
  gVx.enabled = adspBootArg("muyu-vx-mon", 0) == 1 && adspBootArg("piano-sleep-vx", 0) == 1;
  gVx.rbsc = gVx.enabled && adspBootArg("muyu-vx-rbsc", 0) == 1;
  IOLock *stateLock = IOLockAlloc();
  IOLock *scmLock = IOLockAlloc();
  IOLock *cbLock = IOLockAlloc();
  IOLock *qmpTxLock = IOLockAlloc();
  if (!stateLock || !scmLock || !cbLock || !qmpTxLock) {
    if (stateLock) IOLockFree(stateLock);
    if (scmLock) IOLockFree(scmLock);
    if (cbLock) IOLockFree(cbLock);
    if (qmpTxLock) IOLockFree(qmpTxLock);
    failStage(MuyuAdspMapped, -12);
    return;
  }
  gScmLock = scmLock;
  __atomic_store_n(&gQmpTxLock, qmpTxLock, __ATOMIC_RELEASE);
  __atomic_store_n(&gExtCbLock, cbLock, __ATOMIC_RELEASE);
  __atomic_store_n(&gStateLock, stateLock, __ATOMIC_RELEASE);
  const uint32_t sensOn = (adspBootArg("muyu-sensors", MUYU_SENSORS_DEFAULT) != 0) ? 1u : 0u;
  if (sensOn) {
    qcom_fastrpc_state_init(&gFastrpc);
    ssrStartIfEnabled();
  }
  __atomic_store_n(&gSensorsEnabled, sensOn, __ATOMIC_RELEASE);
  Sm8750ScmInit(&gScm, &gScmOps);
  gScm.budget_us = 30u * 1000u * 1000u;
  thread_t t = nullptr;
  if (kernel_thread_start(adspThread, nullptr, &t) != KERN_SUCCESS) {
    __atomic_store_n(&gSensorsEnabled, 0u, __ATOMIC_RELEASE);
    IOLockFree(gQmpTxLock); __atomic_store_n(&gQmpTxLock, nullptr, __ATOMIC_RELEASE);
    IOLockFree(gExtCbLock); __atomic_store_n(&gExtCbLock, nullptr, __ATOMIC_RELEASE);
    IOLockFree(gScmLock); gScmLock = nullptr;
    IOLockFree(gStateLock); __atomic_store_n(&gStateLock, nullptr, __ATOMIC_RELEASE);
    failStage(MuyuAdspMapped, -7);
    return;
  }
  thread_deallocate(t);
  registerAdspWakeAction();
}

void muyu_adsp_request_stop(void)
{
  __atomic_store_n(&gStopRequested, 1u, __ATOMIC_RELEASE);
  // next2 can wait forever. Waking it alone leaves invoke() spinning
  // once ssrWait stops sleeping. Invalidate its reply before the wake.
  // Keep PMIC available for the worker's bounded shutdown flush.
  if (__atomic_load_n(&gSsrInitOk, __ATOMIC_ACQUIRE)) ssr_core_channel(&gSsr, 0);
  wake(kEvStop);
  ssrWake();
}

extern "C" int muyu_adsp_register_pmic(const MuyuPmicClient *client)
{
  if (__atomic_load_n(&gStarted, __ATOMIC_ACQUIRE)) return -1;
  return gPmic.bind(client) ? 0 : -1;
}

extern "C" void muyu_adsp_wake_pmic(void) { wake(kEvSend); }

void muyu_adsp_snapshot(MuyuAdspStatus *st)
{
  if (!st) return;
  if (!__atomic_load_n(&gStateLock, __ATOMIC_ACQUIRE)) {
    *st = MuyuAdspStatus();
    return;
  }
  IOLockLock(gStateLock);
  *st = gStatus;
  IOLockUnlock(gStateLock);
}

}  // namespace muyuadsp

extern "C" int muyu_adsp_ipcc_register_client(uint32_t client, uint32_t signal_mask,
                                              MuyuAdspIpccClientFn handler, void *context)
{
  const int rc = muyuadsp::gIpccDemux.registerClient(client, signal_mask, handler, context);
  if (rc != 0) return rc;
  IOLock *lock = __atomic_load_n(&muyuadsp::gStateLock, __ATOMIC_ACQUIRE);
  if (lock) {
    IOLockLock(lock);
    if (muyuadsp::gDoorbellsOn && muyuadsp::gIpcc.va) {
      for (uint32_t sig = 0u; sig < 32u; ++sig) {
        if (signal_mask & (1u << sig)) {
          const uint32_t id = muyuadsp::ipccId(client, sig);
          muyuadsp::wr(muyuadsp::gIpcc, muyuadsp::kIpccRecvClear, id);
          muyuadsp::wr(muyuadsp::gIpcc, muyuadsp::kIpccRecvEnable, id);
        }
      }
    }
    IOLockUnlock(lock);
  }
  return 0;
}

extern "C" int muyu_adsp_ipcc_unregister_client(uint32_t client, uint32_t signal_mask)
{
  int slot = -1;
  const int rc = muyuadsp::gIpccDemux.beginUnregister(client, signal_mask, &slot);
  if (rc != 0) return rc;
  IOLock *lock = __atomic_load_n(&muyuadsp::gStateLock, __ATOMIC_ACQUIRE);
  if (lock) {
    IOLockLock(lock);
    if (muyuadsp::gDoorbellsOn && muyuadsp::gIpcc.va) {
      for (uint32_t sig = 0u; sig < 32u; ++sig) {
        if (signal_mask & (1u << sig)) {
          const uint32_t id = muyuadsp::ipccId(client, sig);
          muyuadsp::wr(muyuadsp::gIpcc, muyuadsp::kIpccRecvDisable, id);
          muyuadsp::wr(muyuadsp::gIpcc, muyuadsp::kIpccRecvClear, id);
        }
      }
    }
    IOLockUnlock(lock);
  }
  while (!muyuadsp::gIpccDemux.isDrained(slot)) IOSleep(1); // no-poll-exempt: one-time IRQ drain on IPCC client unregister
  muyuadsp::gIpccDemux.finishUnregister(slot);
  return 0;
}

extern "C" int muyu_adsp_ipcc_send(uint32_t client, uint32_t signal)
{
  if (client > 0xffffu || signal > 0xffffu || muyuadsp::IpccDemuxTable::clientReserved(client)) return -22;
  IOLock *lock = __atomic_load_n(&muyuadsp::gStateLock, __ATOMIC_ACQUIRE);
  if (!lock) return -19;
  IOLockLock(lock);
  int rc = -19;
  if (muyuadsp::gDoorbellsOn && muyuadsp::gIpcc.va) {
    muyuadsp::ring(client, signal);
    rc = 0;
  }
  IOLockUnlock(lock);
  return rc;
}

extern "C" int muyu_adsp_qmp_send(const char *msg, uint32_t len)
{
  return sendAopMessage(msg, len, QCOM_QMP_MESSAGE);
}

static int sendAopMessage(const char *msg, uint32_t len, uint32_t paddedBytes)
{
  char text[QCOM_QMP_MESSAGE];
  const int copied = muyuadsp::qmpCopyMessage(msg, len, text, sizeof text);
  if (copied < 0) return copied;

  IOLock *qmpTxLock = __atomic_load_n(&muyuadsp::gQmpTxLock, __ATOMIC_ACQUIRE);
  IOLock *stateLock = __atomic_load_n(&muyuadsp::gStateLock, __ATOMIC_ACQUIRE);
  if (!qmpTxLock || !stateLock || muyuadsp::stopRequested()) return -19;

  IOLockLock(qmpTxLock);
  IOLockLock(stateLock);
  if (muyuadsp::stopRequested() || !muyuadsp::gDoorbellsOn || !muyuadsp::gAoss.va || !muyuadsp::gIpcc.va) {
    IOLockUnlock(stateLock);
    IOLockUnlock(qmpTxLock);
    return -19;
  }

  if (!muyuadsp::gQmp.ram) {
    qcom_qmp_init(&muyuadsp::gQmp,
                  reinterpret_cast<volatile uint32_t *>(muyuadsp::gAoss.va),
                  MUYU_ADSP_AOSS_SIZE,
                  muyuadsp::kickAop,
                  nullptr);
  }

  // Event-driven wait helper: sleeps directly until the 1000 ms deadline when IPCC SPI 229 IRQ
  // is attached (woken immediately by service() on kEvAop), or in 100 ms fallback slices only
  // when running without IRQ attachment.
  auto waitQmpState = [&](bool waitForOpen) -> int {
    uint64_t deadline = 0;
    clock_interval_to_deadline(1000u, kMillisecondScale, &deadline);
    int st = qcom_qmp_step(&muyuadsp::gQmp);
    while ((waitForOpen ? (st != QcomQmpOpen) : (st > 0 && st != QcomQmpOpen)) &&
           !muyuadsp::stopRequested() && muyuadsp::gDoorbellsOn &&
           muyuadsp::gAoss.va && muyuadsp::gQmp.ram) {
      if (mach_absolute_time() >= deadline) break;
      uint64_t wakeAt = deadline;
      if (!muyuadsp::gIrqAttached) {
        uint64_t fb = 0;
        clock_interval_to_deadline(100u, kMillisecondScale, &fb); // no-poll-exempt: bounded one-shot QMP fallback without IRQ
        if (fb < wakeAt) wakeAt = fb;
      }
      (void)IOLockSleepDeadline(stateLock, &muyuadsp::gQmp, wakeAt, THREAD_UNINT); // no-poll-exempt: event-driven kEvAop wakeup
      if (muyuadsp::stopRequested() || !muyuadsp::gDoorbellsOn || !muyuadsp::gAoss.va || !muyuadsp::gQmp.ram) {
        return -19;
      }
      st = qcom_qmp_step(&muyuadsp::gQmp);
    }
    return st;
  };

  // Ensure AOSS QMP channel is open (handles warm boot where ADSP skipped qcom_qmp_init).
  int st = waitQmpState(false);
  if (st != QcomQmpOpen) {
    IOLockUnlock(stateLock);
    IOLockUnlock(qmpTxLock);
    return (st < 0) ? st : -60;
  }

  const int qrc = qcom_qmp_send_padded(&muyuadsp::gQmp, text, paddedBytes);
  if (qrc != QcomQmpSending) {
    IOLockUnlock(stateLock);
    IOLockUnlock(qmpTxLock);
    return qrc;
  }

  // Wait up to 1000 ms for AOP to consume the mailbox (woken immediately by kEvAop).
  st = waitQmpState(true);

  int rc = 0;
  if (st != QcomQmpOpen) {
    if (muyuadsp::gAoss.va && muyuadsp::gQmp.ram) qcom_qmp_abandon(&muyuadsp::gQmp);
    rc = (st == -19) ? -19 : -60;
  }
  IOLockUnlock(stateLock);
  IOLockUnlock(qmpTxLock);

  if (rc == 0) {
    muyuadsp::say("qmp: AOP took '%s'", text);
  } else {
    muyuadsp::say("qmp: send '%s' failed (rc=%d)", text, rc);
  }
  return rc;
}

extern "C" int muyu_adsp_vrm_enable(const char *resource, uint32_t millivolts)
{
  return muyuadsp::vrmEnableImpl(resource, millivolts);
}

extern "C" int muyu_adsp_vrm_disable(const char *resource)
{
  return muyuadsp::vrmDisableImpl(resource);
}

extern "C" int muyu_adsp_sensors_enabled(void)
{
  return muyuadsp::sensorsEnabled() ? 1 : 0;
}

extern "C" int muyu_adsp_qrtr_register_port(uint32_t service, uint32_t instance, uint32_t port,
                                            MuyuAdspQrtrRxFn receive, void *context)
{
  if (!muyuadsp::sensorsEnabled() || !receive || port == QCOM_QRTR_PORT_CTRL) return -1;
  IOLock *cbLock = __atomic_load_n(&muyuadsp::gExtCbLock, __ATOMIC_ACQUIRE);
  IOLock *lock = __atomic_load_n(&muyuadsp::gStateLock, __ATOMIC_ACQUIRE);
  if (!cbLock || !lock) return -1;
  IOLockLock(cbLock);
  IOLockLock(lock);
  muyuadsp::ExtQrtrSlot *slot = nullptr;
  for (unsigned i = 0; i < QCOM_QRTR_MAX_LOCAL; ++i) {
    if (muyuadsp::gExtPorts[i].used && muyuadsp::gExtPorts[i].port == port) {
      slot = &muyuadsp::gExtPorts[i];
      break;
    }
    if (!muyuadsp::gExtPorts[i].used && !slot) slot = &muyuadsp::gExtPorts[i];
  }
  int rc = -1;
  if (slot) {
    slot->used = true;
    slot->port = port;
    slot->fn = receive;
    slot->ctx = context;
    if (muyuadsp::gQrtrChannel) {
      rc = qcom_qrtr_add_service(&muyuadsp::gQrtr, service, instance, port,
                                 muyuadsp::qrtrExtPortReceive, slot);
    } else {
      rc = 0;
    }
  }
  IOLockUnlock(lock);
  IOLockUnlock(cbLock);
  return rc;
}

extern "C" int muyu_adsp_qrtr_unregister_port(uint32_t port)
{
  if (!muyuadsp::sensorsEnabled() || port == QCOM_QRTR_PORT_CTRL) return -1;
  IOLock *cbLock = __atomic_load_n(&muyuadsp::gExtCbLock, __ATOMIC_ACQUIRE);
  IOLock *lock = __atomic_load_n(&muyuadsp::gStateLock, __ATOMIC_ACQUIRE);
  if (!cbLock || !lock) return -1;
  // Acquiring cbLock guarantees any in-flight callback for this port completes before return.
  IOLockLock(cbLock);
  IOLockLock(lock);
  int rc = -1;
  for (unsigned i = 0; i < QCOM_QRTR_MAX_LOCAL; ++i) {
    if (muyuadsp::gExtPorts[i].used && muyuadsp::gExtPorts[i].port == port) {
      muyuadsp::gExtPorts[i] = {};
      rc = 0;
      break;
    }
  }
  if (muyuadsp::gQrtrChannel) {
    (void)qcom_qrtr_remove_port(&muyuadsp::gQrtr, port);
  }
  muyuadsp::purgeQrtrPortEventsLocked(port);
  IOLockUnlock(lock);
  IOLockUnlock(cbLock);
  return rc;
}

extern "C" int muyu_adsp_qrtr_send_data(uint32_t from_port, uint32_t node, uint32_t port,
                                        const uint8_t *data, uint32_t length)
{
  if (!muyuadsp::sensorsEnabled() || !data || !length) return -1;
  if (__atomic_load_n(&muyuadsp::gSensorsPaused, __ATOMIC_ACQUIRE) != 0u) return -1;
  IOLock *lock = __atomic_load_n(&muyuadsp::gStateLock, __ATOMIC_ACQUIRE);
  if (!lock) return -1;
  IOLockLock(lock);
  int rc = -1;
  if (muyuadsp::gQrtrChannel && muyuadsp::gQrtrChannel->up && !muyuadsp::gGlink.broken) {
    rc = qcom_qrtr_send_data(&muyuadsp::gQrtr, from_port, node, port, data, length);
    muyuadsp::updateQrtrStatsLocked();
  }
  IOLockUnlock(lock);
  return rc;
}

extern "C" int muyu_adsp_qrtr_find_remote(uint32_t service, uint32_t *node_out, uint32_t *port_out)
{
  if (!muyuadsp::sensorsEnabled()) return -1;
  IOLock *lock = __atomic_load_n(&muyuadsp::gStateLock, __ATOMIC_ACQUIRE);
  if (!lock) return -1;
  IOLockLock(lock);
  const int idx = muyuadsp::gQrtrChannel ? qcom_qrtr_find_remote(&muyuadsp::gQrtr, service) : -1;
  if (idx >= 0) {
    if (node_out) *node_out = muyuadsp::gQrtr.remote[idx].node;
    if (port_out) *port_out = muyuadsp::gQrtr.remote[idx].port;
  }
  IOLockUnlock(lock);
  return idx >= 0 ? 0 : -1;
}

extern "C" void muyu_adsp_qrtr_set_service_hook(MuyuAdspQrtrSvcFn hook, void *context)
{
  if (!muyuadsp::sensorsEnabled()) return;
  IOLock *cbLock = __atomic_load_n(&muyuadsp::gExtCbLock, __ATOMIC_ACQUIRE);
  IOLock *lock = __atomic_load_n(&muyuadsp::gStateLock, __ATOMIC_ACQUIRE);
  if (!cbLock || !lock) return;
  IOLockLock(cbLock);
  IOLockLock(lock);
  muyuadsp::gExtSvcHook = hook;
  muyuadsp::gExtSvcHookCtx = context;
  if (hook && muyuadsp::gQrtrChannel) {
    for (uint32_t i = 0; i < muyuadsp::gQrtr.remote_count; ++i) {
      const auto &r = muyuadsp::gQrtr.remote[i];
      muyuadsp::enqueueQrtrSvcLocked(r.service, r.instance, r.node, r.port, 1);
    }
  } else if (!hook) {
    for (uint32_t i = 0; i < muyuadsp::gQrtrEvCount; ++i) {
      muyuadsp::QrtrPendingEvent &ev = muyuadsp::gQrtrEvQ[(muyuadsp::gQrtrEvHead + i) % muyuadsp::kQrtrEvQueue];
      if (ev.kind == muyuadsp::QrtrEvSvc) ev.kind = muyuadsp::QrtrEvNone;
    }
  }
  IOLockUnlock(lock);
  IOLockUnlock(cbLock);
  if (hook) muyuadsp::drainQrtrEvents();
}

extern "C" void muyu_adsp_qrtr_set_data_hook(MuyuAdspQrtrRxFn hook, void *context)
{
  if (!muyuadsp::sensorsEnabled()) return;
  IOLock *cbLock = __atomic_load_n(&muyuadsp::gExtCbLock, __ATOMIC_ACQUIRE);
  IOLock *lock = __atomic_load_n(&muyuadsp::gStateLock, __ATOMIC_ACQUIRE);
  if (!cbLock || !lock) return;
  IOLockLock(cbLock);
  IOLockLock(lock);
  muyuadsp::gExtDataHook = hook;
  muyuadsp::gExtDataHookCtx = context;
  IOLockUnlock(lock);
  IOLockUnlock(cbLock);
}

extern "C" uint32_t muyu_adsp_qrtr_servloc_answered(void)
{
  if (!muyuadsp::sensorsEnabled()) return 0u;
  return __atomic_load_n(&muyuadsp::gServlocAnswered, __ATOMIC_ACQUIRE);
}

extern "C" void muyu_adsp_sensors_set_power_paused(int paused)
{
  if (!muyuadsp::sensorsEnabled()) return;
  IOLock *lock = __atomic_load_n(&muyuadsp::gStateLock, __ATOMIC_ACQUIRE);
  if (!lock) return;
  const uint32_t next = paused ? 1u : 0u;
  __atomic_store_n(&muyuadsp::gSensorsPaused, next, __ATOMIC_RELEASE);
  IOLockLock(lock);
  muyuadsp::gFastrpc.paused = next;
  if (!next && muyuadsp::gQrtrChannel && muyuadsp::gQrtrChannel->up &&
      !muyuadsp::gQrtr.hello_sent && !muyuadsp::gGlink.broken) {
    qcom_qrtr_start(&muyuadsp::gQrtr);
    muyuadsp::updateQrtrStatsLocked();
  }
  IOLockUnlock(lock);
  muyuadsp::ssrWake();
}

extern "C" int muyu_adsp_fastrpc_step(int step)
{
  if (!muyuadsp::sensorsEnabled()) return -19;
  return muyuadsp::ssrDoStep(step);
}

extern "C" void muyu_adsp_sensors_get_status(muyuadsp::MuyuAdspSensorsStatus *out)
{
  if (!out) return;
  *out = muyuadsp::MuyuAdspSensorsStatus{};
  out->enabled = muyuadsp::sensorsEnabled() ? 1 : 0;
  out->paused = __atomic_load_n(&muyuadsp::gSensorsPaused, __ATOMIC_ACQUIRE) ? 1 : 0;
  out->fastrpcSidA = MUYU_FASTRPC_SID_A;
  out->fastrpcSidB = MUYU_FASTRPC_SID_B;
  out->fastrpcPdType = MUYU_FASTRPC_PD_SENSORS;
  out->fastrpcStats[2] = static_cast<int32_t>(muyuadsp::gSsrBank);
  if (!muyuadsp::sensorsEnabled()) return;
  IOLock *lock = __atomic_load_n(&muyuadsp::gStateLock, __ATOMIC_ACQUIRE);
  if (!lock) return;
  IOLockLock(lock);
  out->qrtrStage = muyuadsp::gQrtrStats[0];
  for (size_t i = 0; i < 16; ++i) out->qrtrStats[i] = muyuadsp::gQrtrStats[i];
  strlcpy(out->qrtrText, muyuadsp::gQrtrText, sizeof out->qrtrText);
  out->servlocAnswered = muyuadsp::gServlocAnswered;
  out->fastrpcStats[10] = static_cast<int32_t>(muyuadsp::gFastrpc.ch_up);
  IOLockUnlock(lock);
  if (__atomic_load_n(&muyuadsp::gSsrInitOk, __ATOMIC_ACQUIRE)) {
    const SsrStatus &st = muyuadsp::gSsr.status;
    out->fastrpcStats[0] = st.stage;
    out->fastrpcStats[1] = st.error;
    out->fastrpcStats[2] = static_cast<int32_t>(muyuadsp::gSsrBank);
    out->fastrpcStats[3] = static_cast<int32_t>(st.attaches);
    out->fastrpcStats[4] = static_cast<int32_t>(st.calls);
    out->fastrpcStats[5] = static_cast<int32_t>(st.opens);
    out->fastrpcStats[6] = static_cast<int32_t>(st.missing);
    out->fastrpcStats[7] = static_cast<int32_t>(st.reads);
    out->fastrpcStats[8] = static_cast<int32_t>(st.bytes / 1024u);
    out->fastrpcStats[9] = static_cast<int32_t>(st.heap_used);
    out->fastrpcStats[11] = static_cast<int32_t>(st.frame);
    out->fastrpcStats[12] = static_cast<int32_t>(st.inits);
    out->fastrpcStats[13] = st.release;
    out->fastrpcStats[14] = muyuadsp::gSsrPackState;
    out->fastrpcStats[15] = __atomic_load_n(&muyuadsp::gSsrStarted, __ATOMIC_ACQUIRE) ? 1 : 0;
    strlcpy(out->fastrpcNote, st.note, sizeof out->fastrpcNote);
    IOLock *sl = __atomic_load_n(&muyuadsp::gSsrLock, __ATOMIC_ACQUIRE);
    if (sl) {
      IOLockLock(sl);
      strlcpy(out->fastrpcPack, muyuadsp::gSsrPackText, sizeof out->fastrpcPack);
      strlcpy(out->fastrpcLastLine, muyuadsp::gSsrLastLine, sizeof out->fastrpcLastLine);
      strlcpy(out->fastrpcLog, muyuadsp::gSsrLog, sizeof out->fastrpcLog);
      IOLockUnlock(sl);
    }
  } else {
    strlcpy(out->fastrpcPack, muyuadsp::gSsrPackText, sizeof out->fastrpcPack);
  }
}
