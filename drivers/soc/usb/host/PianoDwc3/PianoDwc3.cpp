// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang. See ORIGIN.toml.
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <LogLine.h>
#include <Sm8750PowerContract.h>
#include <Sm8750SmmuLock.h>
#include "XhciHost.h"
#include "StandalonePolicy.h"
#include "SmmuIdentity.h"
#include "SmmuStream.h"
#include "Dwc3Gadget.h"
#include "DeviceLease.h"
#include "UsbNet.h"
#include "UsbIdle.h"
#include "UsbCold.h"
#include "UsbSleepClocks.h"
#include "NcmLab.h"
#include "../common/PianoIrq.h"
#include <IOKit/IOMessage.h>
#include <sys/sysctl.h>

SYSCTL_DECL(_kern);

extern "C" IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled);
extern "C" void piano_s2idle_set_usb_quiesced(bool quiesced);

namespace {
using namespace pianousbhost;
using namespace pianousb;
using namespace pianohw;
struct DeviceArgs {
  uint32_t smmu = 2, pid = kProduct, delay = 0;
  bool utmi = true, handoff = false, sleepClk = true;
} gArgs;

uint32_t arg(const char *key, uint32_t fallback = 0)
{
  uint32_t value;
  return PE_parse_boot_argn(key, &value, sizeof value) ? value : fallback;
}

void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  erhai_log::vlogf("PianoDwc3: ", fmt, ap);
  va_end(ap);
}

#include "UsbMmio.inc"
#include "UsbDma.inc"

IOLock *deviceGate;
DeviceLease lease;
DomainOwner domain;
bool claimed, network;
pianoirq::Waiter activity;
bool suspending, deviceStopping;
uint32_t gTakeoverEpoch;
bool gSleepCycle, gWakeForceSoftReset;
SleepPowerState gSleepPower;
IONotifier *sleepNotifier;
IOService *gDeviceService;
volatile uint32_t gNcmMode = uint32_t(pianousbhost::ncmlab::defaultNcmMode());
struct sysctl_oid gNcmOid;
struct sysctl_oid gIdleOid;
volatile uint32_t gIdleMsOverride = 0;   // kern.piano_usb_idle_ms (0=auto, 1..1000 ms for pure NCM open tier)
pianoirq::SpiLine gIrqLine;
Region gIrqRegs;                         // pre-mapped page containing GEVNTSIZ (0xc408) & GEVNTCOUNT (0xc40c)
volatile uint32_t gIrqMode = 0;          // piano-usb-irq (0=polled default, 1=SPI 133 IRQ)
volatile uint32_t gIrqArmed = 0;         // 1 while primary IRQ handler may touch GEVNTCOUNT/GEVNTSIZ
volatile uint32_t gIrqDead = 0;          // 1 after MissGuard trips (falls back to polled mode)
volatile uint64_t gIrqHits = 0;
volatile uint64_t gIrqStrays = 0;
pianoirq::MissGuard gIrqMiss = pianoirq::missGuard(3);

pianousbhost::ncmlab::NcmMode readNcmModeArg()
{
  char buf[16] = {};
  const bool hasNcm = PE_parse_boot_arg_str("piano-usb-ncm", buf, sizeof buf);
  uint32_t legacy = 0;
  const bool hasLegacy = PE_parse_boot_argn("piano-usb-net", &legacy, sizeof legacy);
  return pianousbhost::ncmlab::parseNcmMode(hasNcm ? buf : nullptr, hasLegacy, legacy);
}

int ncmModeSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gNcmMode, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value < 0 || value > 2) return EINVAL;
  const auto mode = pianousbhost::ncmlab::ncmModeFromInt(uint32_t(value));
  __atomic_store_n(&gNcmMode, uint32_t(mode), __ATOMIC_RELEASE);
  if (gDeviceService) {
    gDeviceService->setProperty("piano-usb-ncm", pianousbhost::ncmlab::ncmModeName(mode));
  }
  note("kern.piano_usb_ncm set to %s (%d); descriptor enable/disable applies on next reboot/reload",
       pianousbhost::ncmlab::ncmModeName(mode), value);
  activity.kick();
  return 0;
}

void registerNcmSysctl()
{
  gNcmOid.oid_parent = &sysctl__kern_children;
  gNcmOid.oid_number = OID_AUTO;
  gNcmOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gNcmOid.oid_name = "piano_usb_ncm";
  gNcmOid.oid_handler = ncmModeSysctl;
  gNcmOid.oid_fmt = "I";
  gNcmOid.oid_descr = "USB CDC-NCM lab mode (0=off, 1=force-on, 2=auto)";
  gNcmOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gNcmOid);
}

int idleMsSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gIdleMsOverride, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value < 0 || value > 1000) return EINVAL;
  __atomic_store_n(&gIdleMsOverride, uint32_t(value), __ATOMIC_RELEASE);
  if (gDeviceService) gDeviceService->setProperty("piano-usb-idle-ms", uint32_t(value), 32);
  note("kern.piano_usb_idle_ms set to %d (0=auto)", value);
  activity.kick();
  return 0;
}

void registerIdleSysctl()
{
  gIdleOid.oid_parent = &sysctl__kern_children;
  gIdleOid.oid_number = OID_AUTO;
  gIdleOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gIdleOid.oid_name = "piano_usb_idle_ms";
  gIdleOid.oid_handler = idleMsSysctl;
  gIdleOid.oid_fmt = "I";
  gIdleOid.oid_descr = "USB-NCM idle wait override in ms (0=auto, 1..1000)";
  gIdleOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gIdleOid);
}

bool irqUsable()
{
  return __atomic_load_n(&gIrqMode, __ATOMIC_ACQUIRE) != 0 &&
         !gArgs.handoff &&
         !__atomic_load_n(&gIrqDead, __ATOMIC_ACQUIRE) &&
         gIrqRegs.va != 0 &&
         gIrqLine.live();
}

void dwc3IrqPrimary(void *)
{
  if (!__atomic_load_n(&gIrqArmed, __ATOMIC_ACQUIRE) || !gIrqRegs.va) {
    if (gIrqLine.stray()) __atomic_store_n(&gIrqArmed, 0u, __ATOMIC_RELEASE);
    return;
  }
  const uintptr_t cntAddr = gIrqRegs.va + (dwc3::GEVNTCOUNT & 0xfffu);
  const uintptr_t sizAddr = gIrqRegs.va + (dwc3::GEVNTSIZ & 0xfffu);
  const uint32_t count = rd32(cntAddr);
  const uint32_t siz = rd32(sizAddr);
  if (dwc3IrqAction(count, siz) == IrqAction::mask) {
    wr32(sizAddr, siz | dwc3::GEVNTSIZ_INTMASK);
    dsb();
    __atomic_fetch_add(&gIrqHits, 1ull, __ATOMIC_RELAXED);
    activity.kick();
    return;
  }
  __atomic_fetch_add(&gIrqStrays, 1ull, __ATOMIC_RELAXED);
  if (gIrqLine.stray()) {
    __atomic_store_n(&gIrqArmed, 0u, __ATOMIC_RELEASE);
    wr32(sizAddr, siz | dwc3::GEVNTSIZ_INTMASK);
    dsb();
    activity.kick();
  }
}

IOReturn sleepNotice(void *, void *, natural_t msg, IOService *, void *, vm_size_t)
{
  IOLockLock(deviceGate);
  if (msg == kIOMessageSystemWillSleep) suspending = true;
  if (msg == kIOMessageSystemWillNotSleep || msg == kIOMessageSystemHasPoweredOn) suspending = false;
  IOLockUnlock(deviceGate);
  activity.kick();
  return kIOReturnSuccess;
}

struct DeviceHal {
  uint8_t echo[Layout::kOutBytes];
  unsigned pending = 0;
  bool clocked() { return gHal.glueClocked() && !gMapFailures; }
  uint32_t rd(uint32_t off) { return load(kDwc3 + off); }
  void wr(uint32_t off, uint32_t value) { store(kDwc3 + off, value); }
  void barrier() { dsb(); }
  void udelay(unsigned us) { if (us >= 1000) IOSleep(us / 1000); else IODelay(us); }
  uint64_t nowUs()
  {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
  }
  uint8_t *dma() { return gDma.va; }
  uint64_t dmaPhys() { return gDma.bus; }
  unsigned rxSpace(unsigned) { return pending ? 0 : sizeof echo; }
  void rxData(unsigned, const uint8_t *src, unsigned len)
  {
    if (len > sizeof echo || pending) return;
    memcpy(echo, src, len);
    pending = len;
  }
  unsigned txFill(unsigned, uint8_t *dst, unsigned cap)
  {
    if (pending > cap) return 0;
    const unsigned n = pending;
    memcpy(dst, echo, n);
    pending = 0;
    return n;
  }
  void lineState(unsigned, uint16_t state) { if (!state) pending = 0; }
  void note(const char *fmt, ...)
  {
    va_list ap;
    va_start(ap, fmt);
    erhai_log::vlogf("PianoDwc3: ", fmt, ap);
    va_end(ap);
  }
  unsigned netTxNext(uint8_t *dst, unsigned cap) { return pianonet::txNext(dst, cap); }
  unsigned netRxSpace() { return pianonet::rxSpace(); }
  bool netRxFrame(const uint8_t *src, unsigned len) { return pianonet::rxFrame(src, len); }
  void netRxDone() { pianonet::rxDone(); }
  void netLink(bool up, uint32_t bps) { pianonet::link(up, bps); }
};
DeviceHal device;
Gadget<DeviceHal> gadget;

struct SleepPowerHal {
  uint32_t gcc(uint32_t off) { return load(kGcc + off); }
  void gccWrite(uint32_t off, uint32_t v) { store(kGcc + off, v); }
  uint32_t tcsrUsb2() { return load(kTcsrUsb2ClkRef); }
  void tcsrUsb2Write(uint32_t v) { store(kTcsrUsb2ClkRef, v); }
  uint32_t tcsrUsb3() { return load(kTcsrUsb3ClkRef); }
  void tcsrUsb3Write(uint32_t v) { store(kTcsrUsb3ClkRef, v); }
  void udelay(unsigned us) { IODelay(us); }
};

void irqDisarm()
{
  const bool wasArmed = __atomic_exchange_n(&gIrqArmed, 0u, __ATOMIC_ACQ_REL) != 0;
  if (gIrqRegs.va && device.clocked()) {
    wr32(gIrqRegs.va + (dwc3::GEVNTSIZ & 0xfffu), dwc3::GEVNTSIZ_INTMASK | Layout::kEventBytes);
    dsb();
  }
  if (wasArmed && gIrqLine.up) (void)armcpu_spi_set_enabled(gIrqLine.id, false);
}

void irqArm()
{
  if (!irqUsable() || suspending || __atomic_load_n(&deviceStopping, __ATOMIC_ACQUIRE) ||
      !lease.canPoll() || !device.clocked()) {
    irqDisarm();
    return;
  }
  const bool wasArmed = __atomic_load_n(&gIrqArmed, __ATOMIC_ACQUIRE) != 0;
  __atomic_store_n(&gIrqArmed, 1u, __ATOMIC_RELEASE);
  wr32(gIrqRegs.va + (dwc3::GEVNTSIZ & 0xfffu), Layout::kEventBytes);
  dsb();
  if (!wasArmed) (void)armcpu_spi_set_enabled(gIrqLine.id, true);
}

enum class TakeoverStep : uint8_t {
  none,
  warm,
  domain,
  park,
  utmiClocks,
  qsUtmi,
  softReset,
  postResetWarm,
  netFifo,
  gadgetInit,
  qsSession,
  gadgetRun,
};

constexpr unsigned kMaxTakeoverAttempts = 5;
constexpr unsigned kRetryBackoffMs[kMaxTakeoverAttempts] = {500, 1000, 2000, 4000, 0};
TakeoverStep gFailStep = TakeoverStep::none;
char gFailReason[160] = "none";
char gDiagLine[256] = "";
char gPhyFallbackState[64] = "not-needed";
bool gPhyFallbackTried = false;

void setFail(TakeoverStep step, const char *fmt, ...)
{
  gFailStep = step;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(gFailReason, sizeof gFailReason, fmt, ap);
  va_end(ap);
}

bool isPhyClockFailure(TakeoverStep step)
{
  return step == TakeoverStep::park || step == TakeoverStep::utmiClocks ||
         step == TakeoverStep::softReset || step == TakeoverStep::postResetWarm ||
         step == TakeoverStep::gadgetInit || step == TakeoverStep::gadgetRun;
}

void formatDiagLocked(char *out, size_t cap)
{
  const uint32_t gdsc = load(kGcc + kGccUsb30Gdsc);
  const uint32_t mst = load(kGcc + kGccUsb30Master);
  const uint32_t slp = load(kGcc + kGccUsb30Sleep);
  const uint32_t utmi = load(kGcc + kGccUsb30MockUtmi);
  const uint32_t noc = load(kGcc + kGccCfgNocUsb3Axi);
  const uint32_t agg = load(kGcc + kGccAggreUsb3Axi);
  const uint32_t tcsr2 = load(kTcsrUsb2ClkRef);
  const uint32_t eud = load(kEudEnable);
  uint32_t gctl = 0, gsts = 0, dctl = 0, dsts = 0, qsGen = 0, qsHs = 0, qsSs = 0;
  const bool clocked = gHal.glueClocked() && !gMapFailures;
  if (clocked) {
    gctl = device.rd(dwc3::GCTL);
    gsts = device.rd(dwc3::GSTS);
    dctl = device.rd(dwc3::DCTL);
    dsts = device.rd(dwc3::DSTS);
    qsGen = load(kQscratch + kQsGeneralCfg);
    qsHs = load(kQscratch + kQsHsPhyCtrl);
    qsSs = load(kQscratch + kQsSsPhyCtrl);
  }
  uint32_t fsr = 0;
  if (gIdentityReady && gSmmu.va) {
    Sm8750AppsSmmuGuard guard(0x55484231u);
    if (guard.held) fsr = smmuRd(gIdentity.cb() + kCbFsr);
  }
  snprintf(out, cap,
           "clk=%u mapfail=%u gdsc=%08x mst=%08x slp=%08x utmi=%08x noc=%08x agg=%08x "
           "tcsr2=%08x eud=%08x gctl=%08x gsts=%08x dctl=%08x dsts=%08x "
           "qs=%08x/%08x/%08x cmd=%08x fsr=%08x",
           clocked ? 1u : 0u, gMapFailures, gdsc, mst, slp, utmi, noc, agg,
           tcsr2, eud, gctl, gsts, dctl, dsts,
           qsGen, qsHs, qsSs, gadget.stats.lastCmdFailure, fsr);
}

bool domainInfo(DomainInfo &info, const char **why = nullptr)
{
  if (!domain.borrow() || !gIdentityReady) {
    if (why) *why = "domain-not-ready";
    return false;
  }
  Sm8750AppsSmmuGuard guard(0x55484231u);
  if (!guard.held) {
    if (why) *why = "smmu-lock-timeout";
    return false;
  }
  info.state = uint32_t(domain.state);
  info.table = gIdentityPa;
  info.slot = gIdentity.slot;
  info.bank = gIdentity.bank;
  info.asid = gIdentity.asid;
  info.fsr = smmuRd(gIdentity.cb() + kCbFsr);
  info.net = network && lease.canPoll() && gadget.netLinkUp();
  info.configured = lease.state == kHoDevice && gadget.configured();
  if (info.fsr & kFsrFaults) {
    if (why) *why = "domain-fsr-fault";
    return false;
  }
  if (!validDomain(info, kFsrFaults)) {
    if (why) *why = "domain-invalid";
    return false;
  }
  if (smmuRd(0x800 + 4 * info.slot) != (0x80000000u | kUsbStream)) {
    if (why) *why = "smmu-smr-changed";
    return false;
  }
  if ((smmuRd(0xc00 + 4 * info.slot) & kS2crFields) != info.bank) {
    if (why) *why = "smmu-s2cr-changed";
    return false;
  }
  uint64_t stamp = 0;
  if (identityOwners(gIdentity, smmuRd, stamp)) {
    if (why) *why = "smmu-owner-conflict";
    return false;
  }
  if (!verifySmmuIdentity(gIdentity, info.table, smmuRd, [](uint32_t, uint32_t, uint32_t, uint32_t) {})) {
    if (why) *why = "smmu-verify-failed";
    return false;
  }
  return true;
}

bool sessionWord(uint32_t off, uint32_t set, uint32_t clear = 0)
{
  if (!device.clocked()) return false;
  const uint64_t pa = kQscratch + off;
  const uint32_t before = load(pa);
  if (before == ~0u || !device.clocked()) return false;
  const uint32_t value = (before | set) & ~clear;
  store(pa, value);
  if (!device.clocked()) return false;
  const uint32_t after = load(pa);
  const uint32_t mask = set | clear;
  return after != ~0u && (after & mask) == (set & ~clear);
}

bool warmDeviceWhy(char *why, size_t cap)
{
  auto bad = [&](const char *fmt, ...) {
    if (why && cap) {
      va_list ap;
      va_start(ap, fmt);
      vsnprintf(why, cap, fmt, ap);
      va_end(ap);
    }
    return false;
  };
  if (gMapFailures) return bad("map-failures(%u)", gMapFailures);
  if (!device.clocked()) return bad("glue-unclocked");
  const uint32_t gsnpsid = device.rd(dwc3::GSNPSID);
  const uint32_t ip = gsnpsid >> 16;
  if (ip != 0x5533 && ip != 0x3331 && ip != 0x3332) return bad("bad-gsnpsid(%08x)", gsnpsid);
  const uint32_t hw3 = device.rd(dwc3::GHWPARAMS3);
  const unsigned in = (hw3 >> 18) & 31;
  if (in < 3) return bad("too-few-in-eps(%u)", in);
  const uint32_t gctl = device.rd(dwc3::GCTL);
  if (dwc3::roleOf(gctl) != dwc3::ROLE_DEVICE) return bad("not-device-role(gctl=%08x)", gctl);
  const uint32_t gsts = device.rd(dwc3::GSTS);
  if (gsts & kGstsCurmodMask) return bad("curmod-not-device(gsts=%08x)", gsts);
  return true;
}

bool warmDevice() { return warmDeviceWhy(nullptr, 0); }

bool takeover()
{
  irqDisarm();
  gFailStep = TakeoverStep::none;
  strlcpy(gFailReason, "none", sizeof gFailReason);
  char whyBuf[96] = "";
  if (!warmDeviceWhy(whyBuf, sizeof whyBuf)) {
    setFail(TakeoverStep::warm, "warm:%s", whyBuf);
    return false;
  }
  DomainInfo info;
  const char *domWhy = nullptr;
  if (!domainInfo(info, &domWhy)) {
    setFail(TakeoverStep::domain, "domain:%s (fsr=%08x)", domWhy ? domWhy : "unknown", info.fsr);
    return false;
  }
  device.pending = 0;
  gadget.bind(&device, 1, uint16_t(gArgs.pid), 0, network);
  bool parkOk = parkDevice(device, gadget);
  bool forcedReset = false;
  if (!parkOk) {
    // Only during bounded wake recovery from kHoUnsafe (and never with EUD active or
    // outside device role) allow DCTL.CSFTRST to recover a core whose DEVCTRLHLT stuck.
    if (gWakeForceSoftReset && device.clocked() && gadget.deviceRole() && load(kEudEnable) == 0) {
      forcedReset = true;
      note("park unconfirmed during wake recovery; attempting bounded soft reset");
    } else {
      setFail(TakeoverStep::park, "park:failed (clocked=%u gctl=%08x dctl=%08x dsts=%08x)",
              device.clocked() ? 1u : 0u, device.clocked() ? device.rd(dwc3::GCTL) : 0u,
              device.clocked() ? device.rd(dwc3::DCTL) : 0u, device.clocked() ? device.rd(dwc3::DSTS) : 0u);
      return false;
    }
  }
  auto setupUtmi = [&]() -> bool {
    const char *clkWhy = nullptr;
    if (!ensureDeviceUtmiClocks(gHal, &clkWhy)) {
      setFail(TakeoverStep::utmiClocks, "utmi-clocks:%s", clkWhy ? clkWhy : "failed");
      return false;
    }
    if (gArgs.utmi) {
      if (!sessionWord(kQsGeneralCfg, kQsPipeUtmiClkDis)) {
        setFail(TakeoverStep::qsUtmi, "qs:utmi-dis (gen=%08x)", device.clocked() ? load(kQscratch + kQsGeneralCfg) : 0u);
        return false;
      }
      IODelay(100);
      if (!sessionWord(kQsGeneralCfg, kQsPipeUtmiClkSel | kQsPipe3PhystatusSw)) {
        setFail(TakeoverStep::qsUtmi, "qs:utmi-sel (gen=%08x)", device.clocked() ? load(kQscratch + kQsGeneralCfg) : 0u);
        return false;
      }
      IODelay(100);
      if (!sessionWord(kQsGeneralCfg, 0, kQsPipeUtmiClkDis)) {
        setFail(TakeoverStep::qsUtmi, "qs:utmi-en (gen=%08x)", device.clocked() ? load(kQscratch + kQsGeneralCfg) : 0u);
        return false;
      }
    }
    return true;
  };
  if (!forcedReset && !setupUtmi()) return false;
  uint32_t waited = 0;
  if (!gadget.softReset((device.rd(dwc3::GSNPSID) >> 16) != 0x5533, &waited)) {
    setFail(TakeoverStep::softReset, "softreset:failed (waited=%uus gctl=%08x dctl=%08x dsts=%08x)",
            waited, device.clocked() ? device.rd(dwc3::GCTL) : 0u,
            device.clocked() ? device.rd(dwc3::DCTL) : 0u, device.clocked() ? device.rd(dwc3::DSTS) : 0u);
    return false;
  }
  if (!warmDeviceWhy(whyBuf, sizeof whyBuf)) {
    setFail(TakeoverStep::postResetWarm, "post-reset:%s", whyBuf);
    return false;
  }
  if (forcedReset && !setupUtmi()) return false;
  if (network) {
    using namespace dwc3;
    const auto hw = device.rd(GHWPARAMS3);
    const unsigned in = (hw >> 18) & 31, total = (hw >> 12) & 63;
    if (in < kNetInEndpoints || total < in + kNetInEndpoints) {
      setFail(TakeoverStep::netFifo, "net:ep-count (in=%u total=%u)", in, total);
      return false;
    }
    uint8_t packets[TxFifoPlan::kMax] = {};
    packets[notifyEp(0)] = packets[kNetNotifyEp] = 1;
    packets[bulkEp(0)] = 4;
    packets[kNetBulkEp] = 12;
    const auto ip = device.rd(GSNPSID) >> 16;
    const auto fifo0 = device.rd(GTXFIFOSIZ0);
    const auto plan = planTxFifos(packets, kNetInEndpoints, fifo0,
        txFifoRamWords(device.rd(GHWPARAMS1), device.rd(GHWPARAMS6), device.rd(GHWPARAMS7)),
        txFifoWordBytes(device.rd(GHWPARAMS0), device.rd(GHWPARAMS6), ip == 0x3332), ip != 0x5533);
    if (plan.error) {
      setFail(TakeoverStep::netFifo, "net:txfifo:%s (fifo0=%08x)", plan.error, fifo0);
      return false;
    }
    gadget.setTxFifoPlan(plan);
  }
  if (!gadget.init()) {
    setFail(TakeoverStep::gadgetInit, "gadget-init (cmdfail=%08x gctl=%08x)", gadget.stats.lastCmdFailure,
            device.clocked() ? device.rd(dwc3::GCTL) : 0u);
    (void)parkDevice(device, gadget);
    gadget.setWedged(true);   // keep wedged across failed post-reset init so recovery is retried (ref erhai 7035e4c4)
    return false;
  }
  if (!sessionWord(kQsSsPhyCtrl, kQsLane0PwrPresent)) {
    setFail(TakeoverStep::qsSession, "qs:ss-lane0 (ss=%08x)", device.clocked() ? load(kQscratch + kQsSsPhyCtrl) : 0u);
    (void)parkDevice(device, gadget);
    gadget.setWedged(true);
    return false;
  }
  if (!sessionWord(kQsHsPhyCtrl, kQsUtmiOtgVbusValid | kQsSwSessvldSel)) {
    setFail(TakeoverStep::qsSession, "qs:hs-vbus (hs=%08x)", device.clocked() ? load(kQscratch + kQsHsPhyCtrl) : 0u);
    (void)parkDevice(device, gadget);
    gadget.setWedged(true);
    return false;
  }
  if (!gadget.run(50)) {
    setFail(TakeoverStep::gadgetRun, "gadget-run (cmdfail=%08x dctl=%08x dsts=%08x)",
            gadget.stats.lastCmdFailure, device.clocked() ? device.rd(dwc3::DCTL) : 0u,
            device.clocked() ? device.rd(dwc3::DSTS) : 0u);
    (void)parkDevice(device, gadget);
    gadget.setWedged(true);   // keep wedged across failed post-reset run so recovery is retried (ref erhai 7035e4c4)
    return false;
  }
  strlcpy(gFailReason, "ok", sizeof gFailReason);
  return true;
}

void worker(void *ctx, wait_result_t)
{
  auto *service = static_cast<IOService *>(ctx);
  for (unsigned t = 0; t < gArgs.delay * 10 && !__atomic_load_n(&deviceStopping, __ATOMIC_ACQUIRE); ++t)
    IOSleep(100);
  if (__atomic_load_n(&deviceStopping, __ATOMIC_ACQUIRE)) { service->release(); return; }
  const auto ncmMode = pianousbhost::ncmlab::ncmModeFromInt(__atomic_load_n(&gNcmMode, __ATOMIC_ACQUIRE));
  const bool net = pianousbhost::ncmlab::ncmEnabledInGadget(ncmMode) && pianonet::init(&gadget.netStats) &&
                   pianonet::startThread(service);
  IOLockLock(deviceGate);
  network = net;
  IOLockUnlock(deviceGate);
  service->setProperty("piano-usb-net", net);
  service->setProperty("piano-usb-ncm", pianousbhost::ncmlab::ncmModeName(ncmMode));
  if (net) {
    service->setProperty("piano-usb-ncm-ip", pianousbhost::ncmlab::kLabTabletCidr);
    service->setProperty("piano-usb-ncm-mac", pianousbhost::ncmlab::kLabDeviceMacStr);
    note("CDC-NCM lab link enabled (mode=%s, tablet=%s, mac=%s)",
         pianousbhost::ncmlab::ncmModeName(ncmMode), pianousbhost::ncmlab::kLabTabletCidr,
         pianousbhost::ncmlab::kLabDeviceMacStr);
  }
  uint32_t previous = ~0u;
  uint64_t last = nowMs();
  uint64_t lastIrqHits = __atomic_load_n(&gIrqHits, __ATOMIC_RELAXED);
  bool lastWoke = false;
  bool irqReportedActive = irqUsable();
  unsigned takeoverAttempts = 0;
  uint64_t nextTakeoverMs = 0;
  uint32_t seenEpoch = 0;
  bool reportedWaitingClocks = false;
  service->setProperty("piano-usb-irq-active", irqReportedActive);
  for (;;) {
    const uint32_t seen = activity.now();
    unsigned delay = 100;
    bool irqNow = false;
    bool irqFellBack = false;
    bool publishFail = false;
    bool publishOk = false;
    bool publishWaitingClocks = false;
    char failCopy[sizeof gFailReason] = "";
    char diagCopy[sizeof gDiagLine] = "";
    char phyCopy[sizeof gPhyFallbackState] = "";
    unsigned attemptSnap = 0;
    bool ranPhyFallback = false;
    bool phyFallbackOk = false;
    IOLockLock(deviceGate);
    if (__atomic_load_n(&deviceStopping, __ATOMIC_ACQUIRE)) {
      irqDisarm();
      IOLockUnlock(deviceGate);
      service->release();
      return;
    }
    if (seenEpoch != gTakeoverEpoch) {
      seenEpoch = gTakeoverEpoch;
      takeoverAttempts = 0;
      nextTakeoverMs = 0;
      reportedWaitingClocks = false;
    }
    if (!suspending && lease.awake && lease.state == kHoStarting) {
      if (!device.clocked()) {
        if (!reportedWaitingClocks) {
          reportedWaitingClocks = true;
          publishWaitingClocks = true;
          formatDiagLocked(gDiagLine, sizeof gDiagLine);
          strlcpy(diagCopy, gDiagLine, sizeof diagCopy);
        }
      } else {
        const uint64_t now = nowMs();
        if (now >= nextTakeoverMs) {
          ++takeoverAttempts;
          attemptSnap = takeoverAttempts;
          if (takeover()) {
            lease.noteTakeoverOk();
            gSleepCycle = false;
            gWakeForceSoftReset = false;
            takeoverAttempts = 0;
            nextTakeoverMs = 0;
            reportedWaitingClocks = false;
            publishOk = true;
            strlcpy(phyCopy, gPhyFallbackState, sizeof phyCopy);
          } else {
            formatDiagLocked(gDiagLine, sizeof gDiagLine);
            if (!gArgs.handoff && !gPhyFallbackTried && isPhyClockFailure(gFailStep)) {
              gPhyFallbackTried = true;
              ranPhyFallback = true;
              const char *phyWhy = nullptr;
              phyFallbackOk = coldEusb2Phy(gHal, &phyWhy);
              snprintf(gPhyFallbackState, sizeof gPhyFallbackState, "%s",
                       phyFallbackOk ? "ok" : (phyWhy ? phyWhy : "failed"));
            }
            strlcpy(failCopy, gFailReason, sizeof failCopy);
            strlcpy(diagCopy, gDiagLine, sizeof diagCopy);
            strlcpy(phyCopy, gPhyFallbackState, sizeof phyCopy);
            publishFail = true;
            if (!gArgs.handoff && takeoverAttempts < kMaxTakeoverAttempts) {
              const unsigned backoff = kRetryBackoffMs[takeoverAttempts - 1];
              nextTakeoverMs = now + backoff;
              if (backoff < delay) delay = backoff;
            } else {
              lease.noteTakeoverFailed(gSleepCycle);
              gWakeForceSoftReset = false;
            }
          }
        } else {
          const uint64_t rem = nextTakeoverMs - now;
          if (rem < delay) delay = unsigned(rem);
        }
      }
    }
    if (lease.canPoll()) {
      if (!device.clocked() || !gadget.deviceRole() || gadget.wedged()) {
        irqDisarm();
        const GlitchAction action = gadget.wedged() ? lease.noteWedged() : lease.notePollGlitch();
        if (action == GlitchAction::reinit) {
          ++gTakeoverEpoch;
          gWakeForceSoftReset = true;
          gPhyFallbackTried = false;
          if (network) pianonet::link(false, 0);
          delay = 10;
        } else if (action == GlitchAction::unsafe) {
          if (network) pianonet::link(false, 0);
        } else if (action == GlitchAction::debounce) {
          delay = 10;
        }
      } else {
        lease.notePollOk();
        const uint64_t hits = __atomic_load_n(&gIrqHits, __ATOMIC_RELAXED);
        if (hits != lastIrqHits) {
          lastIrqHits = hits;
          gIrqMiss.delivered();
        }
        if (!lastWoke && irqUsable() && __atomic_load_n(&gIrqArmed, __ATOMIC_ACQUIRE)) {
          const uint32_t evCount = rd32(gIrqRegs.va + (dwc3::GEVNTCOUNT & 0xfffu));
          const uint32_t evSiz = rd32(gIrqRegs.va + (dwc3::GEVNTSIZ & 0xfffu));
          if (dwc3IrqAction(evCount, evSiz) == IrqAction::mask && gIrqMiss.miss()) {
            __atomic_store_n(&gIrqDead, 1u, __ATOMIC_RELEASE);
            irqDisarm();
            irqFellBack = true;
          }
        }
        if (gadget.poll()) last = nowMs();
        gadget.tick();
        gadget.pump();
        if (!gadget.configured()) device.pending = 0;
        irqArm();
        irqNow = irqUsable();
        const uint64_t elapsed = nowMs() - last;
        const UsbActivity a{gadget.configured(), bool(gadget.lineState[0] & 1), gadget.netLinkUp(), gadget.ep0Active(),
                            device.pending != 0 || (network && pianonet::txPending()),
                            (device.rd(dwc3::DSTS) >> 18) & 15, elapsed, elapsed};
        delay = dwc3WaitMs(a, irqNow, __atomic_load_n(&gIdleMsOverride, __ATOMIC_ACQUIRE));
      }
    } else {
      irqDisarm();
    }
    const uint32_t status = lease.state | (lease.canPoll() && gadget.configured() ? 256u : 0u);
    if (network && lease.state == kHoUnsafe && previous != status) pianonet::link(false, 0);
    IOLockUnlock(deviceGate);
    if (irqFellBack) {
      note("irq: SPI %u missed %u pending events, falling back to polled mode",
           pianoirq::kSpiDwc3, gIrqMiss.total);
    } else if (irqReportedActive && !irqNow && lease.canPoll() && gIrqLine.tripped) {
      note("irq: SPI %u disabled by storm guard (%llu strays), falling back to polled mode",
           pianoirq::kSpiDwc3, (unsigned long long)__atomic_load_n(&gIrqStrays, __ATOMIC_RELAXED));
    }
    if (irqReportedActive != irqNow) {
      irqReportedActive = irqNow;
      service->setProperty("piano-usb-irq-active", irqNow);
    }
    if (publishWaitingClocks) {
      note("waiting for USB30 glue clocks [%s]", diagCopy);
      service->setProperty("piano-usb-fail-reason", "waiting-clocks");
      service->setProperty("piano-usb-diag", diagCopy);
    } else if (publishOk) {
      if (attemptSnap > 1 || strcmp(phyCopy, "not-needed") != 0)
        note("takeover succeeded on attempt %u (phy-fallback=%s)", attemptSnap, phyCopy);
      service->setProperty("piano-usb-fail-reason", "ok");
      service->setProperty("piano-usb-attempts", uint32_t(attemptSnap), 32);
      service->setProperty("piano-usb-phy-fallback", phyCopy);
    } else if (publishFail) {
      note("takeover attempt %u/%u failed: %s [%s]%s%s", attemptSnap,
           gArgs.handoff ? 1u : kMaxTakeoverAttempts, failCopy, diagCopy,
           ranPhyFallback ? "; phy-fallback=" : "", ranPhyFallback ? phyCopy : "");
      service->setProperty("piano-usb-fail-reason", failCopy);
      service->setProperty("piano-usb-diag", diagCopy);
      service->setProperty("piano-usb-attempts", uint32_t(attemptSnap), 32);
      service->setProperty("piano-usb-phy-fallback", phyCopy);
    }
    if (previous != status) {
      service->setProperty("piano-usb-state", handoffStateName(status & 255));
      service->setProperty("piano-usb-configured", (status & 256) != 0);
      previous = status;
    }
    lastWoke = activity.wait(seen, delay);
    if (lastWoke) last = nowMs();
  }
}
} // namespace

void pianonet::usbKick() { activity.kick(); }

class PianoDwc3 : public IOService {
  OSDeclareDefaultStructors(PianoDwc3)
 public:
  IOService *probe(IOService *provider, SInt32 *score) override
  {
    if (arg("piano-usb", 2) < 2 || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
    return IOService::probe(provider, score);
  }

  bool start(IOService *provider) override
  {
    if (!IOService::start(provider) || __atomic_exchange_n(&claimed, true, __ATOMIC_ACQ_REL)) return false;
    deviceGate = IOLockAlloc();
    gPageLock = IOLockAlloc();
    auto fail = [&]() {
      irqDisarm();
      if (sleepNotifier) { sleepNotifier->remove(); sleepNotifier = nullptr; }
      if (gIdleOid.oid_parent) { sysctl_unregister_oid(&gIdleOid); gIdleOid.oid_parent = nullptr; }
      if (gNcmOid.oid_parent) { sysctl_unregister_oid(&gNcmOid); gNcmOid.oid_parent = nullptr; }
      gDeviceService = nullptr;
      if (deviceGate) { IOLockFree(deviceGate); deviceGate = nullptr; }
      if (gPageLock) { IOLockFree(gPageLock); gPageLock = nullptr; }
      return false;
    };
    gArgs.handoff = arg("piano-usb-handoff") == 1;
    gArgs.sleepClk = arg("piano-usb-sleep-clk", 1) == 1;
    gArgs.pid = arg("piano-usb-pid", kProduct) & 0xffff;
    gArgs.utmi = arg("piano-usb-utmi", 1) != 0;
    gArgs.delay = arg("piano-usb-delay");
    const uint32_t irqArg = arg("piano-usb-irq", 0) != 0 ? 1u : 0u;
    if (irqArg && gArgs.handoff) {
      note("irq: piano-usb-irq=1 ignored with piano-usb-handoff=1 (SPI %u reserved for PianoUsbHost); using polled mode",
           pianoirq::kSpiDwc3);
      __atomic_store_n(&gIrqMode, 0u, __ATOMIC_RELEASE);
    } else {
      __atomic_store_n(&gIrqMode, irqArg, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&gIdleMsOverride, clampIdleOverrideMs(arg("piano-usb-idle-ms", 0)), __ATOMIC_RELEASE);
    const auto initialNcmMode = readNcmModeArg();
    __atomic_store_n(&gNcmMode, uint32_t(initialNcmMode), __ATOMIC_RELEASE);
    gDeviceService = this;
    registerNcmSysctl();
    registerIdleSysctl();
    if (!deviceGate || !gPageLock || gArgs.delay > 600 || arg("piano-usb-smmu", 2) != 2 ||
        (!warmDevice() && !(arg("piano-usb-cold") == 1 && coldDevice(gHal) && warmDevice())) || !domain.begin()) {
      note("requires device role, clocks and identity S1");
      return fail();
    }
    domain.finish(smmuSetup(2), gIdentityTx.held);
    if (!domain.borrow() || !dmaAlloc(Layout::kBytes)) return fail();
    if (__atomic_load_n(&gIrqMode, __ATOMIC_ACQUIRE) != 0) {
      if (!mapRegion(gIrqRegs, kDwc3 + 0xc000, 0x1000)) {
        note("irq: failed to pre-map DWC3 event registers; falling back to polled mode");
        __atomic_store_n(&gIrqMode, 0u, __ATOMIC_RELEASE);
      } else {
        if (device.clocked()) {
          wr32(gIrqRegs.va + (dwc3::GEVNTSIZ & 0xfffu), dwc3::GEVNTSIZ_INTMASK | Layout::kEventBytes);
          dsb();
        }
        const IOReturn rc = gIrqLine.attach(pianoirq::intid(pianoirq::kSpiDwc3), false, dwc3IrqPrimary, nullptr);
        if (rc == kIOReturnSuccess) {
          (void)armcpu_spi_set_enabled(gIrqLine.id, false);
          note("irq: SPI %u (INTID %u, level) attached, readback %#x router %#llx (target_cpu=%u req=%#llx spread=%u)",
               pianoirq::kSpiDwc3, gIrqLine.id, gIrqLine.readback, (unsigned long long)gIrqLine.router,
               gIrqLine.targetCpu, (unsigned long long)gIrqLine.requestedRouter, gIrqLine.spreadApplied ? 1u : 0u);
        } else {
          note("irq: SPI %u attach failed (%#x); falling back to polled mode", pianoirq::kSpiDwc3, rc);
          __atomic_store_n(&gIrqMode, 0u, __ATOMIC_RELEASE);
        }
      }
    }
    setProperty("piano-usb", arg("piano-usb", 2), 32);
    setProperty("piano-usb-sleep-clk", gArgs.sleepClk);
    setProperty("piano-usb-irq", __atomic_load_n(&gIrqMode, __ATOMIC_ACQUIRE), 32);
    setProperty("piano-usb-idle-ms", __atomic_load_n(&gIdleMsOverride, __ATOMIC_ACQUIRE), 32);
    if (sm8750power::join(this) != kIOReturnSuccess) { PMstop(); return fail(); }
    sleepNotifier = registerPrioritySleepWakeInterest(sleepNotice, this, nullptr);
    thread_t t = nullptr;
    retain();
    if (kernel_thread_start(worker, this, &t) != KERN_SUCCESS) { release(); PMstop(); return fail(); }
    thread_deallocate(t);
    registerService();
    return true;
  }

  void stop(IOService *provider) override
  {
    if (sleepNotifier) { sleepNotifier->remove(); sleepNotifier = nullptr; }
    if (gIdleOid.oid_parent) { sysctl_unregister_oid(&gIdleOid); gIdleOid.oid_parent = nullptr; }
    if (gNcmOid.oid_parent) { sysctl_unregister_oid(&gNcmOid); gNcmOid.oid_parent = nullptr; }
    gDeviceService = nullptr;
    PMstop();
    IOLockLock(deviceGate);
    __atomic_store_n(&deviceStopping, true, __ATOMIC_RELEASE);
    irqDisarm();
    // A borrower may still own the shared stream. Leave its DMA mappings
    // pinned and never reset a controller that was handed off.
    if (lease.canPoll() && device.clocked()) (void)parkDevice(device, gadget);
    lease.awake = false;
    if (network) pianonet::link(false, 0);
    IOLockUnlock(deviceGate);
    activity.kick();
    IOService::stop(provider);
  }

  IOReturn setPowerState(unsigned long state, IOService *) override
  {
    IOLockLock(deviceGate);
    piano_s2idle_set_usb_quiesced(false);
    const bool on = state == sm8750power::kOn;
    if (!on && lease.state == kHoReleased) {
      suspending = true;
      IOLockUnlock(deviceGate);
      const IOReturn cancelRet = sm8750power::cancelSystemSleep("PianoDwc3", "controller on loan");
      if (sleepCancelResetsFlag(cancelRet == kIOReturnSuccess, cancelRet == kIOReturnNotReady)) {
        IOLockLock(deviceGate);
        suspending = false;
        IOLockUnlock(deviceGate);
      }
      return sm8750power::kAckNow;
    }
    WakeRecovery recovery = WakeRecovery::none;
    uint32_t recoveryCount = 0;
    uint32_t stateBefore = lease.state;
    SleepPowerHal sleepHal;
    SleepPowerResult downRes;
    SleepWakeResult wakeRes;
    bool triedSleepPark = false;
    bool parkHalted = false;
    uint32_t stateAfterPark = lease.state;
    if (on) {
      // Clear any pending suspending flag under deviceGate even if lease.awake is already true
      // (covers cancelled/unexecuted sleep requests; unlike erhai's deferred gSleepAsk mailbox,
      // PianoDwc3 parks synchronously under deviceGate).
      suspending = false;
      wakeRes = sleepPowerResume(sleepHal, gArgs.sleepClk, gSleepPower);
      if (!wakeRes.skipped && wakeRes.usb30WasCollapsed) {
        gWakeForceSoftReset = true;
        gPhyFallbackTried = false;
      }
      recovery = lease.onWake();
      recoveryCount = lease.wakeRecoveries;
      if (recovery == WakeRecovery::recovered) {
        ++gTakeoverEpoch;
        gSleepCycle = true;
        gWakeForceSoftReset = true;
        gPhyFallbackTried = false;
        strlcpy(gPhyFallbackState, "not-needed", sizeof gPhyFallbackState);
      }
    }
    if (!on) irqDisarm();
    if (!on && lease.canPoll()) {
      triedSleepPark = true;
      parkHalted = lease.onSleepPark(parkDevice(device, gadget));
      stateAfterPark = lease.state;
      downRes = sleepPowerSuspend(sleepHal, gArgs.sleepClk, parkHalted, lease.state, gSleepPower);
      piano_s2idle_set_usb_quiesced(parkHalted && downRes.ok() && !downRes.rolledBack &&
          downRes.branchesGated == kSleepBranchCount && downRes.after.enableMask() == 0 &&
          downRes.after.offMask() == (1u << kSleepBranchCount) - 1u);
      gSleepCycle = true;
      gWakeForceSoftReset = !parkHalted;
      ++gTakeoverEpoch;
    } else if (!on && lease.state == kHoStarting) {
      gSleepCycle = true;
    }
    if (!on && network && lease.state != kHoReleased) pianonet::link(false, 0);
    const bool unsafe = !on && lease.state == kHoUnsafe;
    lease.awake = on;
    activity.kick();
    IOLockUnlock(deviceGate);
    if (on && !wakeRes.skipped) {
      note("sleep-clk wake: ok=%u gdsc=%u(was=%u) clk=%u(%u) to=%#x "
           "pre=g%08x/%08x p%08x/%08x en%02x/off%02x t%u/%u "
           "post=g%08x/%08x p%08x/%08x en%02x/off%02x t%u/%u",
           wakeRes.ok() ? 1u : 0u, wakeRes.gdscOn ? 1u : 0u, wakeRes.usb30WasCollapsed ? 1u : 0u,
           wakeRes.clocksOn ? 1u : 0u, wakeRes.branchesEnabled, wakeRes.timeoutOffset,
           wakeRes.before.gdsc[0], wakeRes.before.gdscCfg[0], wakeRes.before.gdsc[1], wakeRes.before.gdscCfg[1],
           wakeRes.before.enableMask(), wakeRes.before.offMask(),
           (wakeRes.before.tcsrUsb2 & kTcsrClkRefEnable) ? 1u : 0u,
           (wakeRes.before.tcsrUsb3 & kTcsrClkRefEnable) ? 1u : 0u,
           wakeRes.after.gdsc[0], wakeRes.after.gdscCfg[0], wakeRes.after.gdsc[1], wakeRes.after.gdscCfg[1],
           wakeRes.after.enableMask(), wakeRes.after.offMask(),
           (wakeRes.after.tcsrUsb2 & kTcsrClkRefEnable) ? 1u : 0u,
           (wakeRes.after.tcsrUsb3 & kTcsrClkRefEnable) ? 1u : 0u);
    }
    if (!on && gArgs.sleepClk && triedSleepPark) {
      if (downRes.skipped) {
        note("sleep-clk suspend: skipped=%s halt=%u state=%s",
             downRes.skipReason ? downRes.skipReason : "unknown", parkHalted ? 1u : 0u,
             handoffStateName(stateAfterPark));
      } else {
        note("sleep-clk suspend: ok=%u gated=%u retention-prep=%u/%u tcsr=%u/%u rb=%u(%u) to=%#x "
             "pre=g%08x/%08x p%08x/%08x en%02x/off%02x t%u/%u "
             "post=g%08x/%08x p%08x/%08x en%02x/off%02x t%u/%u",
             downRes.ok() ? 1u : 0u, downRes.branchesGated, downRes.gdscsPrepared, kSleepGdscCount,
             downRes.usb2Cleared ? 1u : 0u, downRes.usb3Cleared ? 1u : 0u,
             downRes.rolledBack ? 1u : 0u, downRes.rollbackOk ? 1u : 0u, downRes.timeoutOffset,
             downRes.before.gdsc[0], downRes.before.gdscCfg[0], downRes.before.gdsc[1], downRes.before.gdscCfg[1],
             downRes.before.enableMask(), downRes.before.offMask(),
             (downRes.before.tcsrUsb2 & kTcsrClkRefEnable) ? 1u : 0u,
             (downRes.before.tcsrUsb3 & kTcsrClkRefEnable) ? 1u : 0u,
             downRes.after.gdsc[0], downRes.after.gdscCfg[0], downRes.after.gdsc[1], downRes.after.gdscCfg[1],
             downRes.after.enableMask(), downRes.after.offMask(),
             (downRes.after.tcsrUsb2 & kTcsrClkRefEnable) ? 1u : 0u,
             (downRes.after.tcsrUsb3 & kTcsrClkRefEnable) ? 1u : 0u);
      }
    }
    if (recovery == WakeRecovery::recovered) {
      note("wake recovery %u/%u from %s: scheduling clean re-init",
           recoveryCount, DeviceLease::kMaxWakeRecoveries, handoffStateName(stateBefore));
    } else if (recovery == WakeRecovery::exhausted) {
      note("wake recovery exhausted (%u/%u) in %s: staying idle",
           recoveryCount, DeviceLease::kMaxWakeRecoveries, handoffStateName(stateBefore));
    }
    if (unsafe) (void)sm8750power::cancelSystemSleep("PianoDwc3", "gadget halt unconfirmed");
    return sm8750power::kAckNow;
  }

  IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *a, void *b, void *c, void *token) override
  {
    if (!name || (!name->isEqualTo(kDomainFsrFunction) && !name->isEqualTo(kDomainFunction) && !name->isEqualTo(kHandoffFunction)))
      return IOService::callPlatformFunction(name, wait, a, b, c, token);
    if (!deviceGate || !gArgs.handoff) return kIOReturnUnsupported;
    IOLockLock(deviceGate);
    if (__atomic_load_n(&deviceStopping, __ATOMIC_ACQUIRE)) {
      IOLockUnlock(deviceGate);
      return kIOReturnOffline;
    }
    bool ok = false;
    if (name->isEqualTo(kDomainFsrFunction)) {
      if (a && lease.canInspect(token) && domain.borrow() && gIdentityReady) {
        Sm8750AppsSmmuGuard guard(0x55484231u);
        if (guard.held && smmuRd(0x800 + 4 * gIdentity.slot) == (0x80000000u | kUsbStream) &&
            (smmuRd(0xc00 + 4 * gIdentity.slot) & kS2crFields) == gIdentity.bank) {
          *static_cast<uint32_t *>(a) = smmuRd(gIdentity.cb() + kCbFsr);
          ok = true;
        }
      }
    } else if (name->isEqualTo(kDomainFunction)) {
      ok = a && lease.awake && domainInfo(*static_cast<DomainInfo *>(a));
    } else if (b && uintptr_t(a) <= kAskCancel && !(suspending && uintptr_t(a) == kAskRelease)) {
      ok = lease.request(uint32_t(uintptr_t(a)), token, [] {
        irqDisarm();
        DomainInfo info;
        if (!domainInfo(info) || !parkDevice(device, gadget)) return false;
        if (network) pianonet::link(false, 0);
        return true;
      }, takeover);
      *static_cast<uint32_t *>(b) = lease.state;
    }
    IOLockUnlock(deviceGate);
    return ok ? kIOReturnSuccess : kIOReturnNotReady;
  }
};
OSDefineMetaClassAndStructors(PianoDwc3, IOService)
