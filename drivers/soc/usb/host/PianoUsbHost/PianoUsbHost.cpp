// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi Pad 7 Pro (muyu), SM8635. MuyuPower owns GLINK and UCSI.
// See ../MUYU-USB-VALIDATION.md for the hardware sources and boot matrix.
//   piano-usbhost=1  a read-only survey, logged as "PianoUsbHost: ..." lines: the Type-C state (PMIC Type-C block and the eUSB2
//                    repeater over the SPMI observer channel), the USB power
//                    domains and clocks, the DWC3 role (GCTL.PRTCAPDIR), PHY and glue words, the xHCI capability words (only with
//                    the core powered and clocked), the xHCI operational/port words and extended capabilities (only in host/OTG
//                    mode), the QMP PHY's Type-C mux and PCS words (only with its power domain and clocks on), and the role the
//                    policy of would choose
//   piano-usbhost=2  the same, then a watch: the Type-C state, the core's role and the PHY's mux re-read every
//                    piano-usbhost-period ms for piano-usbhost-watch s; a line for every change (plug, unplug, orientation)
// Levels 1 and 2 write nothing: every MMIO access is a load (UsbHostSurvey.h has no store); the only store is the SPMI observer
// channel's read command.
//   piano-usbhost=5  (H5) the survey, then host mode with our own minimal xHCI probe (XhciHost.h, host-tested): the SMMU stream
//                    0x40 through a bypass bank (PianoDwc3's SmmuStream.h; in start(), on the matching thread), the DWC3 switched
//                    to host (the device controller stopped, the VBUS/session override cleared and the UTMI clock selected as the
//                    PIPE clock only with the glue clocks re-read on, DCTL.CSFTRST, PRTCAPDIR host), halt + HCRST, a command ring and
//                    an event ring in a non-cacheable DMA region, a No-Op command (completion code 1, its TRB's address), the root
//                    ports' power and connection, optionally a USB 2 port reset; a port watch; then halt + HCRST, and with
//                    piano-usbhost-back=S back to device mode after S s. Polled: no interrupt is enabled.
//   piano-usbhost=6  (H6 preparation, path A1) the same switch (and by default the No-Op probe first), then Apple's own AppleUSBXHCI
//                    on our PianoUsbHostNub (QcomDwc3's nub: usb-host0, the core's first 32 KiB, bus-number 0, interrupt source 0
//                    over SPI 133 or polled) through the codeless personality of tooling/k27/kext/PianoUsbHostStack.json, with the
//                    stream 0x40 identity-mapped write-back (SmmuIdentity.h) for coherency; the host stack's resource gate
//                    PianoUsbHostStack published first (the stack is linked only with PIANO_USBHOST_STACK=1, and its
//                    IOResources personalities wait for that gate). With piano-usbhost-a2=1 the client is **our own**
//                    PianoXhciHost instead (path A2: package/PianoXhciHost, three overrides of the collection's AppleUSBXHCI -
//                    always-on power, and the 64-bit register read/write pair a DWC3 needs; linked with PIANO_USBHOST_A2=1,
//                    whose collection has no A1 personality, so only one client can ever match the nub).
// With piano-usb >= 2, standalone levels 5 and 6 become a read-only survey.
// Other arguments: piano-usbhost-delay=S (wait first, default 0), piano-usbhost-xhci=0|1|2 (default 1; 2 walks the xHCI registers
// in device mode too), piano-usbhost-qmp=0 (skip the PHY), piano-usbhost-spmi=0|1 (default 1, 0 when piano-power is set: MuyuPower
// reads the same Type-C block on its own schedule and one observer channel serves one reader at a time), piano-usbhost-watch=S
// (default 300; at levels 5/6 the host session's port watch), piano-usbhost-period=MS (default 500, at least 100); levels 5/6:
// piano-usbhost-back=S (0: stay in host mode), -csr=0|1|2 (GCTL soft reset: never, always, Linux's rule; default 2), -utmi=0|1
// (default 1), -reset=0|1 (a connected USB 2 port reset, default 0), -smmu=0|1|2 (none, bypass, identity; default 1 at level 5,
// 2 at level 6), -slots=N (default 8); level 6: -attach=0|1|2 (nub only, the personality, a direct allocation; default 1),
// -irq=0|1 (polled, SPI 133; default 1; -attach=3 tries the personality and then the allocation, one boot for both),
// -probe=0|1 (our No-Op probe before Apple's driver, default 1), -a2=0|1 (default 0:
// Apple's class itself; 1: our PianoXhciHost subclass, which needs a PIANO_USBHOST_A2=1 collection).
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSNumber.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/sysctl.h>
#include "ControllerLoan.h"
#include "QmpPhy.h"
#include <Sm8750PowerContract.h>
#include <IOKit/IOMessage.h>
#include "UsbDomain.h"
#include "UsbHostSurvey.h"
#include "XhciHost.h"
#include "XhciPeripheralPower.h"
#include "HubResume.h"
#include "StandalonePolicy.h"
#include "SmmuIdentity.h"
#include <Sm8750SmmuLock.h>
#include "AppleDmaReadback.h"
#include "HostTrace.h"
#include "NubInterrupt.h"
#include "SmmuStream.h"
#include "ChargerPmic.h"
#include "../common/PianoIrq.h"
#include "UcsiClient.h"       // levels 3/4: the UCSI client (H4)
#include "DisplayPortWitness.h"
#include "PortRole.h"         // the witnesses and the role switch
#include "NcmLab.h"           // D1 wired CDC-NCM lab mode policy
#include "UsbHandoff.h"       // PianoDwc3's side of the hand-off (package/PianoDwc3)
#include <Sm8750UsbcContract.h>   // MuyuPower's USB-C relay (UCSI)
#include <Sm8750AdspContract.h>   // MuyuPower's USB-C port events (the port notifications, read only)
#include "MuyuAdspGlink.h"
#include "MuyuPowerClient.h"

SYSCTL_DECL(_kern);

using namespace pianousbhost;
using sm8750power::Window;

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
volatile int32_t piano_usbhost_stage = 0;
// The kernel's serialized PMIC SDAM access (the boot stages and the sleep forensics use it too).
int piano_sdam_read8(uint16_t ppid, uint8_t reg, uint8_t *val);
int piano_sdam_write8(uint16_t ppid, uint8_t reg, uint8_t val);
// The same write for the panic flow: it gives up when the SPMI lock stays taken for 2 ms (a CPU the panic stopped holds it).
int piano_sdam_write8_now(uint16_t ppid, uint8_t reg, uint8_t val);
IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled);
boolean_t pmap_valid_address(uint64_t addr);
}

namespace {


struct Args {
  bool train, sinkHost;
  uint32_t level, delay, xhci, qmp, spmi, watch, period;
  uint32_t diagnosticSeconds, back, csr, utmi, reset, smmu, slots, attach, irq, ir12, probe, a2, repeater, qmpMux;   // levels 5 and 6
  uint32_t handoff, debounce, uor;                                    // levels 3 and 4
  uint32_t adsp, diag, power;
  ncmlab::NcmMode ncmMode;
};
Args gArgs;
uint64_t gHostDeadline;

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}


void readArgs()
{
  gArgs.level = bootArg("piano-usbhost", standalone::defaultHostLevel(true));
  gArgs.delay = bootArg("piano-usbhost-delay", standalone::defaultHostDelay(true, gArgs.level >= 1 && gArgs.level <= 6 ? gArgs.level : 2));
  if (gArgs.delay > 600) gArgs.delay = 600;
  gArgs.xhci = bootArg("piano-usbhost-xhci", 1);
  if (gArgs.xhci > 2) gArgs.xhci = 2;
  gArgs.qmp = bootArg("piano-usbhost-qmp", 1);
  gArgs.train = gArgs.qmp && bootArg("piano-usbhost-qmp-init", 0) == 1;
  gArgs.sinkHost = bootArg("piano-usbhost-sinkhost", 0) == 1;
  gArgs.spmi = bootArg("piano-usbhost-spmi", 1);
  gArgs.watch = bootArg("piano-usbhost-watch", 300);
  if (gArgs.watch > 3600) gArgs.watch = 3600;
  gArgs.period = bootArg("piano-usbhost-period", 500);
  if (gArgs.period < 100) gArgs.period = 100;
  if (gArgs.period > 60000) gArgs.period = 60000;
  gArgs.diagnosticSeconds = bootArg("piano-usbhost-diagnostic-seconds", 60);
  gArgs.back = bootArg("piano-usbhost-back", 0);
  if (gArgs.back > 3600) gArgs.back = 3600;
  gArgs.csr = bootArg("piano-usbhost-csr", 2);
  if (gArgs.csr > 2) gArgs.csr = 2;
  gArgs.utmi = bootArg("piano-usbhost-utmi", standalone::defaultUtmiAsPipe(true) ? 1u : 0u) != 0;
  gArgs.reset = bootArg("piano-usbhost-reset", 0) != 0;
  gArgs.smmu = bootArg("piano-usbhost-smmu", gArgs.level == 6 ? 2 : 1);
  if (gArgs.smmu > 2) gArgs.smmu = 2;
  gArgs.slots = bootArg("piano-usbhost-slots", 8);
  if (gArgs.slots < 1) gArgs.slots = 1;
  if (gArgs.slots > 255) gArgs.slots = 255;
  gArgs.attach = bootArg("piano-usbhost-attach", 1);   // 0 nub only, 1 the personality, 2 an allocation by name, 3 one then the other
  if (gArgs.attach > 3) gArgs.attach = 1;
  gArgs.irq = bootArg("piano-usbhost-irq", 1) != 0;
  gArgs.ir12 = bootArg("piano-usbhost-ir12", standalone::defaultIr12Poll(true) ? 1u : 0u) != 0;
  // piano-usbhost-a2=1 (level 6): the controller class is our own PianoXhciHost (path A2: five overrides of the collection's
  // AppleUSBXHCI), linked only into a PIANO_USBHOST_A2=1 collection. 0: Apple's class itself (A1).
  const uint32_t effectiveLevel = (gArgs.level >= 1 && gArgs.level <= 6) ? gArgs.level : 2;
  gArgs.probe = bootArg("piano-usbhost-probe", standalone::defaultHostProbe(true, effectiveLevel) ? 1u : 0u) != 0;
  gArgs.a2 = bootArg("piano-usbhost-a2", standalone::defaultUseA2(true) ? 1u : 0u) != 0;
  gArgs.repeater = bootArg("piano-usbhost-repeater", 1) != 0;
  gArgs.qmpMux = bootArg("piano-usbhost-qmp-mux", standalone::defaultQmpMux(true) ? 1u : 0u) != 0;
  gArgs.adsp = bootArg("piano-usbhost-adsp", standalone::defaultAdspMode(true, effectiveLevel));
  if (gArgs.adsp > 2) gArgs.adsp = 2;
  gArgs.diag = bootArg("piano-usbhost-diag", 0) != 0;
  gArgs.power = bootArg("muyu-power", 2);
  if (gArgs.power > 2) gArgs.power = 2;
  gArgs.handoff = bootArg("piano-usbhost-handoff", 0);   // levels 3/4: 0 the decision only, 5 host with our probe, 6 with Apple's xHCI
  if (gArgs.handoff != 5 && gArgs.handoff != 6) gArgs.handoff = 0;
  gArgs.debounce = bootArg("piano-usbhost-debounce", 1000);
  if (gArgs.debounce > 10000) gArgs.debounce = 10000;
  gArgs.uor = bootArg("piano-usbhost-uor", 0);           // 1 requests DFP once per eligible PD epoch
  if (gArgs.uor != 1) gArgs.uor = 0;
  if (gArgs.handoff && (gArgs.level == 3 || gArgs.level == 4)) {
    gArgs.smmu = bootArg("piano-usbhost-smmu", 2);
    if (gArgs.smmu > 2) gArgs.smmu = 2;
  }
  char ncmBuf[16] = {};
  const bool hasNcm = PE_parse_boot_arg_str("piano-usb-ncm", ncmBuf, sizeof ncmBuf);
  uint32_t legacyNet = 0;
  const bool hasLegacyNet = PE_parse_boot_argn("piano-usb-net", &legacyNet, sizeof legacyNet);
  gArgs.ncmMode = ncmlab::parseNcmMode(hasNcm ? ncmBuf : nullptr, hasLegacyNet, legacyNet);
}
// The level that runs: 1 and 2 (read only), 3 (the port notifications), 4 (the UCSI client too), 5 (our xHCI probe), 6 (Apple's xHCI
// on our nub); anything else runs as 2.
uint32_t runLevel(uint32_t level) { return level >= 1 && level <= 6 ? level : 2; }

// One log line, through the shared splitter (LogLine.h): a line longer than the console keeps goes out in pieces.
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  erhai_log::vlogf("PianoUsbHost: ", fmt, ap);
  va_end(ap);
}

void stage(int32_t value, const char *what)
{
  piano_usbhost_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

#include "UsbMmio.inc"

uintptr_t pageVa(uint64_t pa)
{
  PageGuard guard;
  return pageVaLocked(pa);
}

void unmapAll()
{
  PageGuard guard;
  const unsigned count = __atomic_exchange_n(&gPageCount, 0u, __ATOMIC_SEQ_CST);
  while (__atomic_load_n(&gPageReaders, __ATOMIC_SEQ_CST)) IOSleep(1);
  for (unsigned i = 0; i < count; ++i) gPages[i].map->release();
}

// ------------------------------------------------------------------------------------------------------------ SPMI (read only)
Region gCore, gCnfg, gObsv, gRepChnl;

void unmapRegion(Region &r)
{
  if (r.map) r.map->release();
  r = {};
}

uintptr_t windowBase(Window w) { return w == Window::core ? gCore.va : w == Window::cnfg ? gCnfg.va : gObsv.va; }
uint32_t ioRd(void *, Window w, uint32_t offset) { return rd32(windowBase(w) + offset); }
// The observer channel's command word: the read request itself (SpmiObserver.h). No PMIC register is written.
void ioWr(void *, Window w, uint32_t offset, uint32_t value)
{
  __asm__ volatile("str %w0, [%1]" ::"r"(value), "r"(windowBase(w) + offset) : "memory");
}
void ioDelay(void *, unsigned us) { IODelay(us); }
const sm8750power::Io gIo = {nullptr, ioRd, ioWr, ioDelay};

struct Spmi {
  bool up = false;
  sm8750power::Arbiter arbiter;
  sm8750power::ChargerLayout charger;
  int repeaterApid = -1;
  uint32_t repeaterOwner = 0xff;
};
Spmi gSpmi;

bool spmiByte(int apid, uint8_t reg, uint8_t &value)
{
  return sm8750power::spmiRead(gIo, apid, reg, &value, 1) == sm8750power::ReadResult::ok;
}

struct RepeaterSaved {
  bool valid = false;
  uint8_t tuning[sizeof erhaiusb::repeater / sizeof erhaiusb::repeater[0]] = {};
};
RepeaterSaved gRepSaved;

bool spmiWriteByte(const Region &chnl, uint8_t reg, uint8_t val, uint32_t &statusOut)
{
  if (!chnl.va) return false;
  statusOut = 0;
  const auto r = sm8750spmi::write(
      [&](uint32_t off) { return rd32(chnl.va + off); },
      [&](uint32_t off, uint32_t v) {
        wr32(chnl.va + off, v);
        dsb();
      },
      [](unsigned us) { IODelay(us); }, reg, &val, 1, &statusOut);
  return r == sm8750spmi::Result::ok;
}

bool repeaterSetHost(bool host, bool allowMap = true)
{
  if (!gArgs.repeater) {
    note("repeater: %s mode skipped (piano-usbhost-repeater=0)", host ? "host" : "device");
    return true;
  }
  if (!gSpmi.up || gSpmi.repeaterApid < 0 || gSpmi.repeaterOwner != 0) {
    note("repeater: %s mode skipped (up=%u apid=%d owner=%u)", host ? "host" : "device", gSpmi.up, gSpmi.repeaterApid,
         gSpmi.repeaterOwner);
    return false;
  }
  if ((!gCore.va && !mapRegion(gCore, sm8750power::kSpmiCore, sm8750power::kSpmiCoreBytes)) ||
      (!gCnfg.va && !mapRegion(gCnfg, sm8750power::kSpmiCnfg, sm8750power::kSpmiCnfgBytes)) ||
      (!gObsv.va && !mapRegion(gObsv, sm8750power::kSpmiObsv, sm8750power::kSpmiObsvBytes))) {
    note("repeater: SPMI observer windows do not map");
    return false;
  }
  const uint64_t chnlPa = pianohw::kSpmiChnl + uint64_t(gSpmi.repeaterApid) * pianohw::kSpmiChnlStride;
  note("repeater: %s mode: apid %d chnl %#llx", host ? "host" : "device", gSpmi.repeaterApid, (unsigned long long)chnlPa);
  if (!gRepChnl.va && (!allowMap || !mapRegion(gRepChnl, chnlPa, 0x1000))) {
    note("repeater: SPMI write channel %#llx %s", (unsigned long long)chnlPa, allowMap ? "does not map" : "not mapped");
    return false;
  }
  const size_t n = sizeof erhaiusb::repeater / sizeof erhaiusb::repeater[0];
  bool ok = true;
  uint32_t errSt = 0;
  uint8_t errReg = 0;
  auto wrRep = [&](uint8_t reg, uint8_t val) {
    if (!ok) return;
    if (!spmiWriteByte(gRepChnl, reg, val, errSt)) {
      ok = false;
      errReg = reg;
    }
  };
  uint8_t feCur = 0, fvCur = 0;
  if (!spmiByte(gSpmi.repeaterApid, kRepForceEn5, feCur) || !spmiByte(gSpmi.repeaterApid, kRepForceVal5, fvCur)) {
    note("repeater: %s mode refused (force registers unreadable)", host ? "host" : "device");
    return false;
  }
  if (host) {
    if (!gRepSaved.valid) {
      bool savedOk = true;
      for (size_t i = 0; i < n; ++i)
        if (!spmiByte(gSpmi.repeaterApid, erhaiusb::repeater[i].reg, gRepSaved.tuning[i])) savedOk = false;
      if (!savedOk) { note("repeater: host mode refused (cannot save board tuning)"); return false; }
      gRepSaved.valid = true;
    }
    for (size_t i = 0; i < n; ++i) wrRep(erhaiusb::repeater[i].reg, erhaiusb::repeater[i].value);
    wrRep(kRepForceEn5, standalone::repeaterForceByte(feCur, true));
    wrRep(kRepForceVal5, standalone::repeaterForceByte(fvCur, true));
  } else {
    wrRep(kRepForceEn5, standalone::repeaterForceByte(feCur, false));
    wrRep(kRepForceVal5, standalone::repeaterForceByte(fvCur, false));
    if (gRepSaved.valid) {
      for (size_t i = 0; i < n; ++i) wrRep(erhaiusb::repeater[i].reg, gRepSaved.tuning[i]);
    }
  }
  uint8_t st = 0xff, en = 0xff, fe = 0xff, fv = 0xff;
  const bool rb = spmiByte(gSpmi.repeaterApid, kRepStatus, st) && spmiByte(gSpmi.repeaterApid, kRepEnable, en) &&
                  spmiByte(gSpmi.repeaterApid, kRepForceEn5, fe) && spmiByte(gSpmi.repeaterApid, kRepForceVal5, fv);
  bool verified = rb && ok && (((fe & kRepForce19p2) != 0) == host) && (((fv & kRepForce19p2) != 0) == host);
  for (size_t i = 0; i < n && verified && (host || gRepSaved.valid); ++i) {
    uint8_t actual = 0;
    const uint8_t expected = host ? erhaiusb::repeater[i].value : gRepSaved.tuning[i];
    verified = spmiByte(gSpmi.repeaterApid, erhaiusb::repeater[i].reg, actual) && actual == expected;
  }
  if (verified && !host) gRepSaved.valid = false;
  note("repeater: %s mode %s (err reg %#x st %#x) -> status %02x enable %02x force_en_5 %02x force_val_5 %02x%s",
       host ? "host" : "device", verified ? "verified" : "FAILED", errReg, errSt, st, en, fe, fv, rb ? "" : " (readback failed)");
  if (host && !verified) {
    note("repeater: host configuration did not verify; restoring device settings");
    (void)repeaterSetHost(false, allowMap);
  }
  return verified;
}

constexpr uint8_t kDcdcOtgStatus = 0x09, kDcdcCmdOtg = 0x40, kDcdcOtgCfg = 0x53;


void logDcdcOtg(const char *when)
{
  if (!gSpmi.up || !gSpmi.charger.found || gSpmi.charger.dcdc.apid < 0) return;
  uint8_t st = 0xff, cmd = 0xff, cfg = 0xff;
  const int a = gSpmi.charger.dcdc.apid;
  const bool ok = spmiByte(a, kDcdcOtgStatus, st) && spmiByte(a, kDcdcCmdOtg, cmd) && spmiByte(a, kDcdcOtgCfg, cfg);
  note("dcdc (%s): addr %#x apid %d ee%u otg_status %02x cmd_otg %02x otg_cfg %02x%s", when,
       gSpmi.charger.dcdc.address, a, gSpmi.charger.dcdc.owner, st, cmd, cfg, ok ? "" : " (partial read)");
}

IOService *gStandaloneService = nullptr;
volatile uint32_t gStandaloneStop = 0;       // 0 running, 1 halt/restart, 2 panic
volatile uint32_t gStandaloneHwArmed = 0;    // 1 while repeater overrides are armed
volatile uint32_t gStandaloneRestored = 0;   // 1 once restore executed for current session
pianoirq::Waiter gStandaloneWake;

inline bool standaloneStopRequested() { return __atomic_load_n(&gStandaloneStop, __ATOMIC_ACQUIRE) != 0; }

void standaloneSleep(uint32_t ms)
{
  const uint32_t seen = gStandaloneWake.now();
  if (!standaloneStopRequested()) gStandaloneWake.wait(seen, ms);
}

void standaloneRestoreHardware(const char *why, bool allowMap)
{
  // A host switch failure must not tear down the battery transport.
  if (!gArgs.power) muyuadsp::muyu_adsp_request_stop();
  if (!__atomic_load_n(&gStandaloneHwArmed, __ATOMIC_ACQUIRE)) return;
  uint32_t expected = 0;
  if (!__atomic_compare_exchange_n(&gStandaloneRestored, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
    return;
  logDcdcOtg("host-exit");
  repeaterSetHost(false, allowMap);
  __atomic_store_n(&gStandaloneHwArmed, 0u, __ATOMIC_RELEASE);
  note("standalone: hardware restored (%s)", why);
}

bool spmiUp()
{
  using namespace sm8750power;
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes)) {
    note("spmi: the arbiter windows do not map");
    return false;
  }
  gSpmi.arbiter = spmiArbiter(gIo);
  if (!gSpmi.arbiter.v7) {
    note("spmi: arbiter version %#x, %u APIDs: not the v7 layout, not read", gSpmi.arbiter.version, gSpmi.arbiter.count);
    return false;
  }
  gSpmi.charger = discoverCharger(gIo, gSpmi.arbiter);
  if (!gSpmi.charger.found) {
    note("spmi: charger PMIC: %s", gSpmi.charger.why);
    return false;
  }
  const Apid rep = spmiFindApid(gIo, gSpmi.arbiter, uint16_t(pianohw::kRepeaterPpid));
  gSpmi.repeaterApid = rep.apid;
  gSpmi.repeaterOwner = rep.owner;
  note("spmi: arbiter %#x, %u APIDs; PMIH010x model %#x, charger %#x (subtype %#x), Type-C block %#x (APID %d, owner EE %u); "
       "eUSB2 repeater APID %d (owner EE %u)",
       gSpmi.arbiter.version, gSpmi.arbiter.count, gSpmi.charger.model, gSpmi.charger.charger.address, gSpmi.charger.subtype,
       gSpmi.charger.typec.address, gSpmi.charger.typec.apid, gSpmi.charger.typec.owner, gSpmi.repeaterApid, gSpmi.repeaterOwner);
  char scan[256] = "";
  size_t pos = 0;
  for (uint16_t addr = 0x2600; addr <= 0x2f00; addr += 0x100) {
    const Apid b = spmiFindApid(gIo, gSpmi.arbiter, uint16_t(kChargerSid << 8 | (addr >> 8)));
    if (b.apid < 0) continue;
    uint8_t kind[2] = {0xff, 0xff};
    (void)spmiRead(gIo, b.apid, 4, kind, 2);
    if (pos < sizeof scan)
      pos += size_t(snprintf(scan + pos, sizeof scan - pos, "%s%04x=%02x/%02x(%d,ee%u)", pos ? " " : "", addr, kind[0], kind[1],
                             b.apid, b.owner));
  }
  if (pos) note("spmi: SID 7 2600..2f00: %s", scan);
  return true;
}

Typec readTypec()
{
  Typec t;
  if (!gSpmi.up) return t;
  const int a = gSpmi.charger.typec.apid;
  uint8_t six[6] = {};
  if (sm8750power::spmiRead(gIo, a, kTcSnkStatus, six, 6) != sm8750power::ReadResult::ok) return t;
  t.snk = six[0];
  t.src = six[2];
  t.smState = six[3];
  t.smStatus = six[4];
  t.misc = six[5];
  t.ok = spmiByte(a, kTcLegacy, t.legacy) && spmiByte(a, kTcUusb, t.uusb) && spmiByte(a, kTcRtStatus, t.rt) &&
         spmiByte(a, kTcModeCfg, t.mode) && spmiByte(a, kTcVconn, t.vconn) && spmiByte(a, kTcCcout, t.ccout);
  return t;
}

// ------------------------------------------------------------------------------------------------------------- the report
void reportClocks(const Clocks &c)
{
  note("GCC usb30 gdsc %08x master %08x sleep %08x mock_utmi %08x cfg_noc_axi %08x aggre_axi %08x: core %s", c.usb30Gdsc, c.master,
       c.sleep, c.mockUtmi, c.cfgNoc, c.aggre, c.coreOn ? "powered and clocked" : "NOT powered/clocked (its registers are not loaded)");
  note("GCC usb3 phy gdsc %08x aux %08x com_aux %08x pipe %08x; TCSR clkref usb2 %08x usb3 %08x: QMP PHY %s", c.phyGdsc, c.aux,
       c.comAux, c.pipe, c.clkrefUsb2, c.clkrefUsb3, c.phyOn ? "powered and clocked" : "NOT powered/clocked (not loaded)");
}

void reportCore(const Core &k)
{
  if (!k.read) {
    note("DWC3: not read (the core is not powered/clocked)");
    return;
  }
  note("DWC3 %s GSNPSID %08x GVERSION %08x: GCTL %08x PRTCAPDIR %u = %s%s, GSTS %08x (current mode %s)", ipName(k.gsnpsid), k.gsnpsid,
       k.gversion, k.gctl, prtcap(k.gctl), prtcapName(prtcap(k.gctl)), (k.gctl & kGctlCoreSoftReset) ? ", core soft reset held" : "",
       k.gsts, (k.gsts & kGstsCurmodMask) == 1 ? "host" : (k.gsts & kGstsCurmodMask) == 0 ? "device" : "other");
  note("DWC3 GUSB2PHYCFG %08x (susphy %u enblslpm %u) GUSB3PIPECTL %08x (susphy %u ux_exit_px %u dis_rxdet_inp3 %u) GUCTL %08x "
       "GSBUSCFG0 %08x; device DCTL %08x DSTS %08x",
       k.gusb2phycfg, (k.gusb2phycfg & kGusb2PhySusphy) != 0, (k.gusb2phycfg & kGusb2PhyEnblslpm) != 0, k.gusb3pipectl,
       (k.gusb3pipectl & kGusb3PipeSusphy) != 0, (k.gusb3pipectl & kGusb3PipeUxExitPx) != 0,
       (k.gusb3pipectl & kGusb3PipeDisRxDetInP3) != 0, k.guctl, k.gsbuscfg0, k.dctl, k.dsts);
  note("QSCRATCH general %08x (UTMI clock as PIPE clock: %s) hs_phy %08x ss_phy %08x: VBUS/session override %u of 3 bits (%s)",
       k.qsGeneral, utmiAsPipe(k) ? "yes" : "no", k.qsHsPhy, k.qsSsPhy, vbusOverride(k),
       vbusOverride(k) == 3 ? "device role" : vbusOverride(k) == 0 ? "host role or untouched" : "mixed");
}

void reportXhci(const Xhci &x)
{
  if (!x.caps) {
    note("xHCI: not read (%s)", x.why);
    return;
  }
  note("xHCI caps %08x %08x %08x %08x %08x %08x %08x %08x: %s", x.cap[0], x.cap[1], x.cap[2], x.cap[3], x.cap[4], x.cap[5],
       x.cap[6], x.cap[7], x.sane ? "an xHCI" : "NOT an xHCI's (nothing followed)");
  if (!x.sane) return;
  note("xHCI version %x.%02x, caplength %#x, %u slots, %u interrupters, %u ports, AC64 %u CSZ %u PPC %u, xECP %#x, doorbells %#x, "
       "runtime %#x",
       x.hciVersion >> 8, x.hciVersion & 0xff, x.capLength, x.maxSlots, x.maxIntrs, x.maxPorts, x.ac64, x.csz, x.ppc, x.xecp * 4,
       x.dbOff, x.rtsOff);
  if (!x.walked) {
    note("xHCI: operational and port registers not read (%s)", x.why);
    return;
  }
  note("xHCI USBCMD %08x USBSTS %08x (%s%s%s) PAGESIZE %08x CONFIG %08x", x.usbCmd, x.usbSts,
       (x.usbSts & kUsbStsHalted) ? "halted" : "running", (x.usbSts & kUsbStsCnr) ? ", not ready" : "",
       (x.usbSts & kUsbStsHce) ? ", host controller error" : "", x.pageSize, x.config);
  char ids[160];
  size_t n = 0;
  ids[0] = 0;
  for (unsigned i = 0; i < x.xcapCount && n < sizeof ids; ++i)
    n += size_t(snprintf(ids + n, sizeof ids - n, "%s%u %s", i ? ", " : "", x.xcapIds[i], xcapName(x.xcapIds[i])));
  note("xHCI extended capabilities: %s%s%s", ids, *x.why ? "; " : "", x.why);
  for (unsigned i = 0; i < x.protocolCount; ++i) {
    const Protocol &p = x.protocols[i];
    note("xHCI protocol USB %x.%02x (name %08x): ports %u..%u", p.major, p.minor, p.name, p.portOffset,
         p.portCount ? p.portOffset + p.portCount - 1 : p.portOffset);
  }
  for (unsigned i = 0; i < x.portCount; ++i) {
    const uint32_t v = x.portsc[i];
    note("xHCI port %u PORTSC %08x: connected %u enabled %u power %u reset %u over-current %u, link state %u, speed %s", i + 1, v,
         (v & kPortCcs) != 0, (v & kPortPed) != 0, (v & kPortPp) != 0, (v & kPortPr) != 0, (v & kPortOca) != 0, portLinkState(v),
         speedName(portSpeed(v)));
  }
}

void reportQmp(const Qmp &q, const Clocks &c)
{
  if (!q.read) {
    note("QMP combo PHY: not read (%s)", gArgs.qmp ? (c.phyOn ? "?" : "its power domain or clocks are off") : "piano-usbhost-qmp=0");
    return;
  }
  note("QMP DP_COM mode %08x (%s) sw_reset %08x power_down %08x swi %08x typec %08x (%s, %s) typec_pwrdn %08x reset_ovrd %08x",
       q.phyMode, qmpModeName(q.phyMode), q.swReset, q.powerDown, q.swi, q.typec,
       (q.typec & kTypecPortSelectMux) ? "software lane select" : "lane select from the PHY's own input",
       orientationName(qmpOrientation(q.typec)), q.typecPwrdn, q.resetOvrd);
  note("QMP USB3 PCS sw_reset %08x status1 %08x (%s) power_down %08x start %08x; DP PHY pd_ctl %08x mode %08x", q.pcsSwReset,
       q.pcsStatus1, (q.pcsStatus1 & kPcsPhyStatus) ? "PHY not ready" : "PHY ready", q.pcsPowerDown, q.pcsStart, q.dpPdCtl, q.dpMode);
}

void reportTypec(const Typec &t, const TypecView &v)
{
  if (!t.ok) {
    note("Type-C: not read (%s)", gArgs.spmi ? "the SPMI read failed" : "piano-usbhost-spmi=0");
    return;
  }
  note("Type-C snk %02x src %02x sm_state %02x sm_status %02x misc %02x legacy %02x u_usb %02x "
       "rt %02x mode %02x (%s) vconn %02x ccout %02x",
       t.snk, t.src, t.smState, t.smStatus, t.misc, t.legacy, t.uusb, t.rt, t.mode, portModeName(t.mode), t.vconn, t.ccout);
  if (!v.attached) {
    note("Type-C: nothing attached%s%s", v.vbus ? " (VBUS detected)" : "", v.water ? ", water detected" : "");
    return;
  }
  note("Type-C: attached on CC%u, %s: %s%s; VBUS %s%s%s", v.cc, v.sourceMode ? "we are the source" : "we are the sink",
       partnerName(v.partner), v.rpMa ? (v.rpMa == 3000 ? ", Rp 3.0 A" : v.rpMa == 1500 ? ", Rp 1.5 A" : ", Rp default USB") : "",
       v.vbus ? "detected" : "absent", (t.smStatus & kSmVsafe5v) ? " (vSafe5V)" : "", v.vbusError ? ", VBUS error" : "");
}

void reportRepeater()
{
  if (!gSpmi.up || gSpmi.repeaterApid < 0) {
    note("eUSB2 repeater: not read");
    return;
  }
  uint8_t st = 0, en = 0, fe = 0, fv = 0;
  const int a = gSpmi.repeaterApid;
  bool ok = spmiByte(a, kRepStatus, st) && spmiByte(a, kRepEnable, en) && spmiByte(a, kRepForceEn5, fe) && spmiByte(a, kRepForceVal5, fv);
  for (const auto &setting : erhaiusb::repeater) {
    uint8_t value;
    if (!spmiByte(a, setting.reg, value)) { ok = false; break; }
    note("repeater tuning [%02x] = %02x (board %02x)", setting.reg, value, setting.value);
  }
  if (!ok) {
    note("eUSB2 repeater: a read failed");
    return;
  }
  note("eUSB2 repeater status %02x enable %02x force_en_5 %02x force_val_5 %02x (%s)",
       st, en, fe, fv, ((fe & kRepForce19p2) && (fv & kRepForce19p2)) ? "host: 19.2 MHz forced" : "device setting");
}

// One compact line: the summary property and the watch's comparison.
void summary(const TypecView &v, bool typecOk, const Clocks &c, const Core &k, const Qmp &q, const RoleDecision &r,
             char *line, size_t size)
{
  const Orientation o = orientation(v, q);
  char tc[96];
  if (!typecOk) snprintf(tc, sizeof tc, "typec unread");
  else if (!v.attached) snprintf(tc, sizeof tc, "typec detached vbus %u", v.vbus);
  else
    snprintf(tc, sizeof tc, "typec cc%u %s %s vbus %u", v.cc, v.sourceMode ? "source" : "sink",
             v.partner == Partner::source ? "rp" : v.partner == Partner::usbDevice ? "rd" : v.partner == Partner::audio ? "audio" : "other",
             v.vbus);
  snprintf(line, size, "%s | core %s%s%s | phy %s%s | orientation %s%s | role %s", tc,
           c.coreOn ? "on " : "off", c.coreOn && k.read ? prtcapName(prtcap(k.gctl)) : "",
           c.coreOn && k.read ? (vbusOverride(k) == 3 ? " override" : "") : "", c.phyOn ? "on " : "off",
           q.read ? qmpModeName(q.phyMode) : "", o.known ? orientationName(o.pmic ? o.pmic : o.gpio ? o.gpio : o.qmp) : "-",
           o.known && !o.agree ? " (witnesses DISAGREE)" : "", roleName(r.role));
}

// ---------------------------------------------------------------------------------------------- levels 5 and 6: the hardware
#include "UsbDma.inc"

// ------------------------------------------------------------------------------------------------- levels 5 and 6: the steps
bool ssActive, standaloneHeld;
SsTrial trial;
unsigned trainedCC;
bool panReservesPhy()
{
  muyuadsp::PmicGlinkSnapshot s;
  muyu_power_port_snapshot(&s);
  return s.panSeen && s.panMux != pianoucsi::kMuxUsb3;
}

bool trainStopped(unsigned cc, bool forceUsb2 = false)
{
  if (!gArgs.train) return true;
  QmpDiag diag{};
  const Training result = qmpUp(gHal, forceUsb2 ? 0 : cc, panReservesPhy(), &diag);
  ssActive = result == Training::usb3;
  trainedCC = cc;
  note("cliffs QMP cc%u: %s (stage=%s mode=%#x typec=%#x pcs=%#x mux=%#x pipe=%#x)",
       cc, ssActive ? "PIPE" : result == Training::usb2 ? "UTMI" : "unsafe",
       diag.stage, diag.phyMode, diag.typec, diag.pcsStatus1, diag.pipeMux, diag.usb3Pipe);
  return result != Training::unsafe;
}
HostPolicy policy()
{
  HostPolicy p;
  p.coreSoftReset = gArgs.csr;
  p.utmiAsPipe = gArgs.train || gArgs.utmi != 0;
  return p;
}

bool hostSwitchLogged(SwitchResult &sw)
{
  const bool continuous = standalone::isContinuousStandalone(true, gArgs.level, gArgs.back);
  if (!standalone::hostSwitchAllowed(continuous, gHostDeadline, nowMs())) {
    stage(-10, "host switch refused without a live deadline");
    return false;
  }
  stage(10, "host switch: the device controller stopped, the glue (override off, UTMI as PIPE), soft reset, PRTCAPDIR host");
  sw = hostSwitch(gHal, policy());
  const CoreWords &f = sw.found, &n = sw.now;
  note("host switch: %s GSNPSID %08x GVERSION %08x; found GCTL %08x (PRTCAPDIR %u) DCTL %08x (run/stop %u, halted %u in %u us) GEVNTSIZ "
       "%08x, override %u of 3, UTMI as PIPE %u; DCTL.CSFTRST %s in %u us, GCTL soft reset %s",
       ipName(sw.gsnpsid), sw.gsnpsid, sw.gversion, f.gctl, prtcap(f.gctl), f.dctl, sw.wasRunning, sw.devHalted, sw.haltUs, f.gevntsiz,
       unsigned((f.qsHs & pianohw::kQsUtmiOtgVbusValid) != 0) + unsigned((f.qsHs & pianohw::kQsSwSessvldSel) != 0) +
           unsigned((f.qsSs & pianohw::kQsLane0PwrPresent) != 0),
       unsigned(utmiAsPipeBits(f.qsGeneral)), sw.csftrst ? "cleared" : "-", sw.csftrstUs, sw.gctlReset ? "pulsed 100 ms" : "not needed");
  note("host switch: now GCTL %08x (PRTCAPDIR %u) GSTS %08x (CURMOD %u after %u us) GUSB2PHYCFG %08x GUSB3PIPECTL %08x GUCTL %08x; "
       "QSCRATCH general %08x hs %08x ss %08x; %u stores (%u QSCRATCH, each after the clocks read on): %s",
       n.gctl, prtcap(n.gctl), n.gsts, n.gsts & 3u, sw.curmodUs, n.gusb2, n.gusb3, n.guctl, n.qsGeneral, n.qsHs, n.qsSs, sw.stores,
       sw.glueStores, sw.ok ? "host mode" : sw.why);
  note("host switch: as Linux's host: GCTL clock gating %s%s, GUCTL1 %08x (RESUME_OPMODE_HS_HOST %u PARKMODE_DISABLE %u), "
       "GRXTHRCFG %08x (found %08x, PKTCNTSEL cleared %u), GUSB2PHYCFG SUSPHY %u ENBLSLPM %u",
       (n.gctl & kGctlDsblClkGtng) ? "off" : "ON", sw.clockGatingOff ? " (turned off here)" : "", n.guctl1,
       (n.guctl1 & kGuctl1ResumeOpmodeHsHost) != 0, (n.guctl1 & kGuctl1ParkmodeDisable) == kGuctl1ParkmodeDisable,
       n.grxthrcfg, f.grxthrcfg, unsigned(sw.rxThrCleared), (n.gusb2 & kGusb2PhySusphy) != 0,
       (n.gusb2 & kGusb2PhyEnblslpm) != 0);
  if (!sw.ok) stage(-10, sw.why);
  return sw.ok;
}

struct Probe {
  Xhci x;
  Rings rings;
  bool running = false, noopOk = false;
};

// Our own xHCI probe up to a running controller and the No-Op command (stages 11..17). False: stopped at a stage (logged).
bool xhciProbe(Probe &pr)
{
  stage(11, "xHCI capabilities");
  pr.x = readCaps(gHal);
  const Xhci live = surveyXhci(surveyClocks(load), surveyCore(surveyClocks(load), load), 1, load);   // the walk: protocols per port
  pr.x.protocolCount = live.protocolCount;
  for (unsigned i = 0; i < live.protocolCount; ++i) pr.x.protocols[i] = live.protocols[i];
  RingLayout l = ringLayout(pr.x, gArgs.slots);
  note("xHCI version %x.%02x, caplength %#x, %u slots (%u used), %u ports, %u scratchpad buffers, ERST max %u, AC64 %u CSZ %u PPC %u; "
       "doorbells %#x runtime %#x; protocols %u; region %#x bytes%s%s",
       pr.x.hciVersion >> 8, pr.x.hciVersion & 0xff, pr.x.capLength, pr.x.maxSlots, l.slots, pr.x.maxPorts, hcsScratchpads(pr.x.cap[2]),
       hcsErstMax(pr.x.cap[2]), pr.x.ac64, pr.x.csz, pr.x.ppc, pr.x.dbOff, pr.x.rtsOff, pr.x.protocolCount, l.bytes, l.error ? ": " : "",
       l.error ? l.error : "");
  if (l.error) {
    stage(-11, l.error);
    return false;
  }
  stage(12, "DMA region");
  if (!dmaAlloc(l.bytes)) {
    stage(-12, "no 64 KiB aligned contiguous DMA region");
    return false;
  }
  note("dma: %#x bytes at %#llx (%s), %s %p", gDma.bytes, (unsigned long long)gDma.bus,
       gDma.below4g ? "below 4 GiB: the 64-bit halves' order cannot matter" : "above 4 GiB: high halves first",
       gDma.map ? "write-combined CPU mapping" : "coherent WB CPU mapping", gDma.va);
  pr.rings.l = l;
  pr.rings.bus = gDma.bus;
  stage(13, "xHCI halt and HCRST");
  const ResetResult rs = xhciReset(gHal, pr.x);
  note("xHCI reset: USBCMD %08x USBSTS %08x (was running %u; CNR %u us, halt %u us, HCRST + CNR %u us): %s", rs.usbcmd, rs.usbsts,
       rs.wasRunning, rs.cnrUs, rs.haltUs, rs.resetUs, rs.ok ? "ok" : rs.why);
  if (!rs.ok) {
    stage(-13, rs.why);
    return false;
  }
  stage(14, "xHCI rings: DCBAA, command ring, event ring, ERST, scratchpads");
  const InitResult in = xhciInit(gHal, pr.x, pr.rings);
  note("xHCI rings: DCBAAP %#llx CRCR %#llx ERSTBA %#llx ERDP %#llx CONFIG %08x PAGESIZE %08x USBSTS %08x: %s",
       (unsigned long long)in.dcbaap, (unsigned long long)in.crcr, (unsigned long long)in.erstba, (unsigned long long)in.erdp, in.config,
       in.pageSize, in.usbsts, in.ok ? "read back" : in.why);
  if (!in.ok) {
    stage(-14, in.why);
    return false;
  }
  stage(15, "root port power");
  const PortsResult ports = portsUp(gHal, pr.x);
  note("ports: %u, %u switched on (PPC %u)", ports.count, ports.powered, pr.x.ppc);
  stage(16, "run (RS 1, polled: no interrupt enabled)");
  const RunResult run = xhciRun(gHal, pr.x);
  note("xHCI run: USBCMD %08x USBSTS %08x after %u us: %s", run.usbcmd, run.usbsts, run.waitedUs, run.ok ? "running" : run.why);
  if (!run.ok) {
    stage(-16, run.why);
    return false;
  }
  pr.running = true;
  stage(17, "No-Op command");
  const NoopResult n = noop(gHal, pr.x, pr.rings);
  note("No-Op: event %08x %08x %08x %08x: type %u code %u for TRB %#llx (expected %#llx) after %u us, %u other events (ports %#x), "
       "USBSTS %08x: %s",
       n.completion.d[0], n.completion.d[1], n.completion.d[2], n.completion.d[3], n.completion.type(), n.completion.code(),
       (unsigned long long)n.completion.pointer(), (unsigned long long)n.trb, n.waitedUs, n.other, n.portEvents, n.usbsts,
       n.ok ? "PASS" : n.why);
  if (!n.ok) stage(-17, n.why);
  pr.noopOk = n.ok;
  return n.ok;
}

// The supported protocols as the switch left the controller (loads only), kept in x for the port lines, each with its dword 2: for
// USB 2, what the controller offers for link power management (HLC, BLC). Linux turns hardware LPM off on this controller
// (snps,usb2-lpm-disable); Apple's xHCI decides by itself, and the watch's PORTPMSC shows what it chose (HLE, L1S).
void protocolLines(Xhci &x)
{
  const Xhci walk = surveyXhci(surveyClocks(load), surveyCore(surveyClocks(load), load), 1, load);
  x.protocolCount = walk.protocolCount;
  for (unsigned i = 0; i < walk.protocolCount; ++i) x.protocols[i] = walk.protocols[i];
  for (unsigned i = 0; i < x.protocolCount; ++i) {
    const Protocol &p = x.protocols[i];
    char lpm[96] = "";
    if (p.major == 2)
      snprintf(lpm, sizeof lpm, "; USB 2 LPM: HLC %u BLC %u (Linux: hardware LPM off)", (p.ports & kProtoHlc) != 0,
               (p.ports & kProtoBlc) != 0);
    note("xHCI protocol USB %x.%02x ports %u..%u: dword 2 %08x%s", p.major, p.minor, p.portOffset,
         p.portCount ? p.portOffset + p.portCount - 1 : p.portOffset, p.ports, lpm);
  }
  if (!walk.walked) note("xHCI protocols: not walked (%s)", walk.why);
}

void portLine(const Xhci &x, unsigned port, uint32_t v, const char *what)
{
  note("port %u (USB %u)%s%s PORTSC %08x: connected %u enabled %u power %u reset %u over-current %u, link state %u, speed %s, changes %03x",
       port, portMajor(x, port), *what ? " " : "", what, v, (v & kPortCcs) != 0, (v & kPortPed) != 0, (v & kPortPp) != 0,
       (v & kPortPr) != 0, (v & kPortOca) != 0, portLinkState(v), speedName(portSpeed(v)), (v & kPortChangeBits) >> 17);
}

// The root ports: each one's state; a connected USB 2 port reset (piano-usbhost-reset=1); the change bits acknowledged.
void portsReport(Probe &pr, char *summaryOut, size_t size)
{
  stage(18, "root ports: connection (and, with piano-usbhost-reset=1, a USB 2 port reset)");
  size_t used = 0;
  summaryOut[0] = 0;
  const unsigned count = pr.x.maxPorts < 16 ? pr.x.maxPorts : 16;
  for (unsigned i = 1; i <= count; ++i) {
    const uint32_t v = gHal.rd(portscAt(pr.x, i));
    portLine(pr.x, i, v, "");
    const char *state = (v & kPortCcs) ? "connected" : "-";
    if ((v & kPortCcs) && gArgs.reset && portMajor(pr.x, i) == 2) {
      const PortResetResult r = portReset(gHal, pr.x, i);
      note("port %u: reset: PORTSC %08x -> %08x in %u ms: %s%s%s", i, r.before, r.after, r.waitedMs, r.ok ? "enabled, " : r.why,
           r.ok ? speedName(portSpeed(r.after)) : "", r.ok ? " speed" : "");
      state = r.ok ? speedName(portSpeed(r.after)) : "reset failed";
    } else {
      portAck(gHal, pr.x, i, v);
    }
    if (used < size) used += size_t(snprintf(summaryOut + used, size - used, "%s%u:%s", i > 1 ? " " : "", i, state));
  }
  uint32_t ports = 0;
  const unsigned events = drainEvents(gHal, pr.x, pr.rings, &ports);
  if (events) note("events: %u more (port status changes for ports %#x), acknowledged", events, ports);
}

// The host session's watch: PORTSC re-read every period, a line per change; events drained.
void portWatch(Probe &pr, uint32_t seconds)
{
  if (!seconds) return;
  stage(19, "port watch (plug and unplug now)");
  const unsigned count = pr.x.maxPorts < 16 ? pr.x.maxPorts : 16;
  uint32_t last[16] = {};
  for (unsigned i = 1; i <= count; ++i) last[i - 1] = gHal.rd(portscAt(pr.x, i)) & ~kPortChangeBits;
  const uint64_t start = nowMs(), end = gHostDeadline ? gHostDeadline : start + uint64_t(seconds) * 1000;
  unsigned changes = 0;
  while (nowMs() < end) {
    IOSleep(gArgs.period);
    uint32_t ports = 0;
    drainEvents(gHal, pr.x, pr.rings, &ports);
    for (unsigned i = 1; i <= count; ++i) {
      const uint32_t v = gHal.rd(portscAt(pr.x, i));
      if ((v & ~kPortChangeBits) == last[i - 1] && !(v & kPortChangeBits)) continue;
      const uint64_t at = nowMs() - start;
      char what[32];
      snprintf(what, sizeof what, "+%llu.%01llu s:", (unsigned long long)(at / 1000), (unsigned long long)(at % 1000 / 100));
      if ((v & ~kPortChangeBits) != last[i - 1]) {
        ++changes;
        portLine(pr.x, i, v, what);
      }
      last[i - 1] = v & ~kPortChangeBits;
      if ((v & kPortCcs) && !(v & kPortPed) && (v & kPortCsc) && gArgs.reset && portMajor(pr.x, i) == 2) {
        const PortResetResult r = portReset(gHal, pr.x, i);
        note("port %u: reset: PORTSC %08x -> %08x in %u ms: %s%s", i, r.before, r.after, r.waitedMs, r.ok ? "enabled, " : r.why,
             r.ok ? speedName(portSpeed(r.after)) : "");
        last[i - 1] = gHal.rd(portscAt(pr.x, i)) & ~kPortChangeBits;
      } else {
        portAck(gHal, pr.x, i, v);
      }
    }
  }
  note("port watch done: %u changes in %u s; USBSTS %08x", changes, seconds, gHal.rd(xhciAt(pr.x).op + kOpUsbSts));
}

// The end of a host session: the controller halted and reset (it forgets the rings); with piano-usbhost-back, device mode.
bool hostEnd(Probe *pr, const SwitchResult &sw, bool back)
{
  // A failed RUN acknowledgement can still leave RS=1. Stop every probed
  // controller, including partial starts, before changing role.
  if (pr && pr->x.sane) {
    const StopResult st = xhciStop(gHal, pr->x);
    note("xHCI stop: halted and reset: USBSTS %08x: %s", st.usbsts, st.ok ? "ok" : st.why);
    if (!st.ok) { stage(-20, "xHCI stop unconfirmed: device reclaim forbidden"); return false; }
    pr->running = false;
  }
  if (!back) {
    note("host mode kept (piano-usbhost-back=0): the core stays in the host role until the next boot");
    return true;
  }
  if (ssActive && !qmpDown(gHal, panReservesPhy())) { stage(-20, "QMP teardown unconfirmed"); return false; }
  ssActive = false;
  stage(20, "back to device mode (piano-usbhost-back)");
  const BackResult b = backToDevice(gHal, sw, policy());
  note("back: GCTL %08x (PRTCAPDIR %u) GUSB2PHYCFG %08x GUSB3PIPECTL %08x GUCTL %08x QSCRATCH hs %08x ss %08x; GCTL soft reset %u, "
       "override restored %u; %u stores: %s",
       b.now.gctl, prtcap(b.now.gctl), b.now.gusb2, b.now.gusb3, b.now.guctl, b.now.qsHs, b.now.qsSs, b.gctlReset, b.overrideRestored,
       b.stores, b.ok ? "device role (PianoDwc3's takeover programs the rest)" : b.why);
  note("back: GUCTL1 %08x (found %08x), GRXTHRCFG %08x (found %08x), GCTL clock gating %s (found %s)", b.now.guctl1,
       sw.found.guctl1, b.now.grxthrcfg, sw.found.grxthrcfg, (b.now.gctl & kGctlDsblClkGtng) ? "off" : "on",
       (sw.found.gctl & kGctlDsblClkGtng) ? "off" : "on");
  if (!b.ok) stage(-20, b.why);
  if (gArgs.level <= 4) return b.ok && repeaterSetHost(false, true);
  standaloneRestoreHardware("host-exit", true);
  return b.ok;
}

}  // namespace

// --------------------------------------------------------------------------------------------- level 6: PianoUsbHostNub (A1)
// The provider Apple's AppleUSBXHCI gets instead of a PCI device, after QcomDwc3's QcomDwc3Nub (BSD-2-Clause-Patent; facts and
// shape, written anew): the core's first 32 KiB as device memory 0, the name usb-host0, a 4-byte bus-number 0, and interrupt
// source 0 in the IOService terms an IOInterruptEventSource uses (type, register, enable, disable). The line is SPI 133 through
// ArmCpu's armcpu_spi_attach (PianoIrq.h's SpiLine: one handler per INTID, no detach): enable/disable are the distributor's
// set-enable / clear-enable bits (write-one, no read-modify-write). With piano-usbhost-irq=0, when the line is taken (PianoDwc3's
// piano-usb-irq=1), or after a storm (20000 entries in 100 ms: the line off for good), a thread calls the handler every millisecond
// while the source is enabled, with interrupts off as a primary handler would run, and is parked otherwise. The source itself
// (register, unregister, enable, disable, the deliveries in flight) is NubInterrupt.h.
class PianoUsbHostNub : public IOService {
  OSDeclareDefaultStructors(PianoUsbHostNub)

 public:
  IOReturn getInterruptType(int source, int *interruptType) override;
  IOReturn registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refCon) override;
  IOReturn unregisterInterrupt(int source) override;
  IOReturn enableInterrupt(int source) override;
  IOReturn disableInterrupt(int source) override;
};
OSDefineMetaClassAndStructors(PianoUsbHostNub, IOService)

namespace {

constexpr const char *kStackGate = "PianoUsbHostStack";   // the IOResources gate of the stack's resource personalities
struct NubIrq {
  pianousbhost::NubSource<IOInterruptAction, OSObject, IOService> src;
  volatile bool polled, pollThread, lineTried;
  pianoirq::SpiLine line;
  pianoirq::StormGuard storm;
  pianoirq::Waiter pollWake;
  volatile uint64_t entries, strays, polls;
  unsigned logged;   // registrations logged (the first few of a boot)
  pianousbhost::NubSource<IOInterruptAction, OSObject, IOService> extra[2];
  pianoirq::Waiter extraWake;
  volatile bool extraThread;
  uintptr_t clockPage;
  uint32_t readers;
  bool teardown;
  volatile uintptr_t rtVa;
  volatile uint32_t portActive;
  volatile uint32_t hotBoost;
  volatile uint64_t extraPolls[2];
};
NubIrq gNubIrq;

bool irqClocked(NubIrq &q)
{
  using namespace pianohw;
  const auto page = __atomic_load_n(&q.clockPage, __ATOMIC_ACQUIRE);
  if (!page || __atomic_load_n(&q.teardown, __ATOMIC_SEQ_CST)) return false;
  auto rd = [page](unsigned offset) { return rd32(page + (offset & 4095)); };
  return gdscOn(rd(kGccUsb30Gdsc)) && branchOn(rd(kGccUsb30Master)) && branchOn(rd(kGccUsb30Sleep)) &&
         branchOn(rd(kGccCfgNocUsb3Axi)) && branchOn(rd(kGccAggreUsb3Axi));
}

void lineMask()
{
  NubIrq &q = gNubIrq;
  if (!q.line.up) return;
  (void)armcpu_spi_set_enabled(q.line.id, false);
  dsb();
}
void lineUnmask()
{
  NubIrq &q = gNubIrq;
  if (!q.line.up || q.line.tripped || !q.src.live() || !irqClocked(q)) return;
  (void)armcpu_spi_set_enabled(q.line.id, true);
  dsb();
  if (!q.src.live() || !irqClocked(q)) lineMask();
}
void nubSleep(unsigned ms) { IOSleep(ms); }
void nubDelay(unsigned ms) { IODelay(ms * 1000u); }
// Delivery off, the line masked, nothing in flight; endSession closes the session as well (enables are refused until appleUp opens
// the next one). Apple's own unregisterInterrupt never closes it: its work loop registers source 0 again within the same session.
bool nubQuiesce(bool endSession, bool allowSleep = true)
{
  NubIrq &q = gNubIrq;
  if (endSession) __atomic_store_n(&q.teardown, true, __ATOMIC_SEQ_CST);
  lineMask();
  void (*waitFn)(unsigned) = allowSleep ? nubSleep : nubDelay;
  const unsigned budgetMs = allowSleep ? 1000u : 50u;
  bool ok = endSession ? q.src.close(waitFn, budgetMs) : q.src.quiesce(waitFn, budgetMs);
  for (unsigned i = 0; i < 2u; ++i) {
    const bool eok = endSession ? q.extra[i].close(waitFn, budgetMs) : q.extra[i].quiesce(waitFn, budgetMs);
    ok = ok && eok;
  }
  q.extraWake.kick();
  if (endSession) {
    lineMask();
    __atomic_store_n(&q.rtVa, uintptr_t(0), __ATOMIC_RELEASE);
    for (unsigned i = 0; i < budgetMs && __atomic_load_n(&q.readers, __ATOMIC_SEQ_CST); ++i) waitFn(1);
    if (__atomic_load_n(&q.readers, __ATOMIC_SEQ_CST)) ok = false;
  }
  return ok;
}

volatile uint32_t gStandaloneXhciLive = 0;
volatile uint32_t gStandaloneXhciStopped = 0;
Xhci gStandaloneXhci{};

void standaloneQuiesceXhci(const char *why, bool allowSleep)
{
  if (!__atomic_load_n(&gStandaloneXhciLive, __ATOMIC_ACQUIRE)) return;
  uint32_t expected = 0;
  if (!__atomic_compare_exchange_n(&gStandaloneXhciStopped, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
    return;
  (void)nubQuiesce(true, allowSleep);
  if (gStandaloneXhci.sane) {
    const StopResult st = xhciStop(gHal, gStandaloneXhci);
    note("xHCI stop (%s): USBSTS %08x: %s", why, st.usbsts, st.ok ? "ok" : st.why);
  }
  __atomic_store_n(&gStandaloneXhciLive, 0u, __ATOMIC_RELEASE);
}

// Primary interrupt context (ArmCpu's handler, before the EOI): Apple's filter runs here and disables the source until its work
// loop has run (IOFilterInterruptEventSource's disableInterruptOccurred calls disableInterrupt below).
void nubPrimary(void *)
{
  NubIrq &q = gNubIrq;
  pianoirq::bump(q.entries);
  if (q.storm.stray(mach_absolute_time())) {
    // A line that does not stop: off at the distributor for good (on every entry, in case an enable re-enabled it while the guard
    // tripped), and the poll thread takes the source over.
    const bool first = !q.line.tripped;
    q.line.disable();
    if (first) {
      q.polled = true;
      q.pollWake.kick();
    }
    return;
  }
  if (!irqClocked(q) || !q.src.deliver()) {
    pianoirq::bump(q.strays);
    lineMask();
  } else if (gArgs.ir12 && __atomic_load_n(&q.portActive, __ATOMIC_ACQUIRE) == 0u) {
    __atomic_store_n(&q.hotBoost, 1u, __ATOMIC_RELEASE);
    q.extraWake.kick();
  }
}
void nubPoll(void *, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-usbhost-poll");
  NubIrq &q = gNubIrq;
  for (;;) {
    const uint32_t seen = q.pollWake.now();
    if (!q.polled || !q.src.live()) {   // parked until an enable (or the storm fallback) kicks it
      q.pollWake.wait(seen, 60000);
      continue;
    }
    IOSleep(1);
    const boolean_t was = ml_set_interrupts_enabled(FALSE);
    const bool ran = irqClocked(q) && q.src.deliver();
    ml_set_interrupts_enabled(was);
    if (ran) pianoirq::bump(q.polls);
  }
}
void startPollThread()
{
  NubIrq &q = gNubIrq;
  if (q.pollThread) return;
  thread_t t = nullptr;
  if (kernel_thread_start(nubPoll, nullptr, &t) == KERN_SUCCESS) {
    thread_deallocate(t);
    q.pollThread = true;
  } else {
    note("nub: no poll thread: a polled source would never be delivered");
  }
}
void nubIr12Poll(void *, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-usbhost-ir12");
  NubIrq &q = gNubIrq;
  unsigned burst = 0;
  uint64_t ioHotUntilMs = 0;
  uint64_t plugHotUntilMs = 0;
  for (;;) {
    const uint32_t seen = q.extraWake.now();
    __atomic_add_fetch(&q.readers, 1u, __ATOMIC_SEQ_CST);
    const uintptr_t rt = __atomic_load_n(&q.rtVa, __ATOMIC_ACQUIRE);
    const bool live1 = q.extra[0].live();
    const bool live2 = q.extra[1].live();
    if (!rt || (!live1 && !live2) || !irqClocked(q)) {
      __atomic_sub_fetch(&q.readers, 1u, __ATOMIC_SEQ_CST);
      burst = 0;
      ioHotUntilMs = 0;
      plugHotUntilMs = 0;
      q.extraWake.wait(seen, rt && (live1 || live2) ? 20 : 60000);
      continue;
    }
    bool delivered = false;
    if (live1) {
      const uint32_t iman1 = rd32(rt + kRtIr0 + 0x20u + kIrIman);
      const uint32_t erdp1Lo = rd32(rt + kRtIr0 + 0x20u + kIrErdp);
      if ((iman1 & kImanIp) != 0 || (erdp1Lo & kErdpEhb) != 0) {
        const boolean_t was = ml_set_interrupts_enabled(FALSE);
        const bool ran = q.extra[0].deliver(1);
        ml_set_interrupts_enabled(was);
        if (ran) {
          pianoirq::bump(q.extraPolls[0]);
          delivered = true;
        }
      }
    }
    if (live2 && irqClocked(q)) {
      const uint32_t iman2 = rd32(rt + kRtIr0 + 0x40u + kIrIman);
      const uint32_t erdp2Lo = rd32(rt + kRtIr0 + 0x40u + kIrErdp);
      if ((iman2 & kImanIp) != 0 || (erdp2Lo & kErdpEhb) != 0) {
        const boolean_t was = ml_set_interrupts_enabled(FALSE);
        const bool ran = q.extra[1].deliver(2);
        ml_set_interrupts_enabled(was);
        if (ran) {
          pianoirq::bump(q.extraPolls[1]);
          delivered = true;
        }
      }
    }
    __atomic_sub_fetch(&q.readers, 1u, __ATOMIC_SEQ_CST);
    if (delivered) ++burst;
    const bool boosted = __atomic_exchange_n(&q.hotBoost, 0u, __ATOMIC_ACQ_REL) != 0u;
    const uint64_t now = nowMs();
    if (delivered || boosted) {
      ioHotUntilMs = now + standalone::kIr12IoWindowMs;
      plugHotUntilMs = now + standalone::kIr12HotWindowMs;
    }
    const bool ioHot = ioHotUntilMs != 0 && now < ioHotUntilMs;
    const bool plugHot = plugHotUntilMs != 0 && now < plugHotUntilMs;
    const bool active = __atomic_load_n(&q.portActive, __ATOMIC_ACQUIRE) != 0;
    const uint32_t waitUs = standalone::ir12PollWaitUs(active, delivered, burst, ioHot, plugHot);
    if (waitUs != 0u) {
      burst = 0;
      q.extraWake.waitUs(seen, waitUs);
    }
  }
}
void startExtraPollThread()
{
  NubIrq &q = gNubIrq;
  if (q.extraThread) return;
  thread_t t = nullptr;
  if (kernel_thread_start(nubIr12Poll, nullptr, &t) == KERN_SUCCESS) {
    thread_deallocate(t);
    q.extraThread = true;
  } else {
    note("nub: no ir1/ir2 poll thread: secondary interrupters would never be delivered");
  }
}
const char *nubPath()
{
  const NubIrq &q = gNubIrq;
  return !q.polled        ? "SPI 133"
         : q.line.tripped ? "polled (SPI 133 stormed)"
         : gArgs.irq      ? "polled (SPI 133 taken)"
                          : "polled (piano-usbhost-irq=0)";
}

}  // namespace

IOReturn PianoUsbHostNub::getInterruptType(int source, int *interruptType)
{
  const int maxSource = gArgs.ir12 ? 2 : 0;
  if (source < 0 || source > maxSource || !interruptType) return kIOReturnNoInterrupt;
  *interruptType = kIOInterruptTypeLevel;
  return kIOReturnSuccess;
}

// IOInterruptController's rule: a source starts disabled; enableInterrupt delivers. Called at every IOInterruptEventSource creation
// and every time one is added to a work loop again.
IOReturn PianoUsbHostNub::registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refCon)
{
  NubIrq &q = gNubIrq;
  if (source == 1 || source == 2) {
    if (!gArgs.ir12 || !handler) return kIOReturnNoInterrupt;
    auto &s = q.extra[source - 1];
    if (s.registered()) return kIOReturnNoResources;
    startExtraPollThread();
    if (!s.install(target, handler, refCon, this)) return kIOReturnNoResources;
    if (q.logged < 16) {
      q.logged++;
      note("nub: interrupt %d registered (%llu, %llu unregistered) by %s: ir%d poll", source,
           (unsigned long long)s.registers, (unsigned long long)s.unregisters,
           target ? target->getMetaClass()->getClassName() : "?", source);
    }
    return kIOReturnSuccess;
  }
  if (source != 0 || !handler) return kIOReturnNoInterrupt;
  if (q.src.registered()) return kIOReturnNoResources;
  if (gArgs.irq && !q.lineTried) {
    // The first registration of the boot takes the line unless PianoDwc3 has it (piano-usb-irq=1). There is no detach: the line
    // stays ours, masked whenever the source is not enabled.
    q.lineTried = true;
    uint64_t window = 0;
    nanoseconds_to_absolutetime(100 * 1000 * 1000ull, &window);
    q.storm = pianoirq::stormGuard(window, 20000);
    const IOReturn r = q.line.attach(pianoirq::intid(pianohw::kDwc3Spi), false, nubPrimary, nullptr);
    if (r == kIOReturnSuccess)
      note("nub: SPI %u (INTID %u, level) attached, readback %#x router %#llx (target_cpu=%u req=%#llx spread=%u); masked until enabled",
           pianohw::kDwc3Spi, q.line.id, q.line.readback, (unsigned long long)q.line.router, q.line.targetCpu,
           (unsigned long long)q.line.requestedRouter, q.line.spreadApplied ? 1u : 0u);
    else
      note("nub: SPI %u not attached (%#x: taken by PianoDwc3's piano-usb-irq=1?): polled every 1 ms", pianohw::kDwc3Spi, r);
  }
  lineMask();   // registered disabled: until enableInterrupt
  q.polled = !q.line.live();
  startPollThread();
  if (!q.src.install(target, handler, refCon, this)) return kIOReturnNoResources;
  if (q.logged < 8) {
    q.logged++;
    note("nub: interrupt 0 registered (%llu, %llu unregistered) by %s: %s", (unsigned long long)q.src.registers,
         (unsigned long long)q.src.unregisters, target ? target->getMetaClass()->getClassName() : "?", nubPath());
  }
  return kIOReturnSuccess;
}

IOReturn PianoUsbHostNub::unregisterInterrupt(int source)
{
  NubIrq &q = gNubIrq;
  if (source == 1 || source == 2) {
    auto &s = q.extra[source - 1];
    if (s.foreign(this)) return kIOReturnSuccess;
    return s.remove(this, nubSleep, 1000) ? kIOReturnSuccess : kIOReturnBusy;
  }
  if (source != 0) return kIOReturnNoInterrupt;
  if (q.src.foreign(this)) return kIOReturnSuccess;   // an earlier session's event source, freed late
  lineMask();
  return q.src.remove(this, nubSleep, 1000) ? kIOReturnSuccess : kIOReturnBusy;
}

IOReturn PianoUsbHostNub::enableInterrupt(int source)
{
  NubIrq &q = gNubIrq;
  if (source == 1 || source == 2) {
    auto &s = q.extra[source - 1];
    if (!s.enable(this)) return s.registered() ? kIOReturnNotReady : kIOReturnNoInterrupt;
    q.extraWake.kick();
    return kIOReturnSuccess;
  }
  if (source != 0) return kIOReturnNoInterrupt;
  if (!q.src.enable(this)) return q.src.registered() ? kIOReturnNotReady : kIOReturnNoInterrupt;
  if (q.polled) q.pollWake.kick();
  else lineUnmask();
  return kIOReturnSuccess;
}

IOReturn PianoUsbHostNub::disableInterrupt(int source)
{
  NubIrq &q = gNubIrq;
  if (source == 1 || source == 2) {
    auto &s = q.extra[source - 1];
    if (s.foreign(this)) return kIOReturnSuccess;
    s.disable(this);
    return kIOReturnSuccess;
  }
  if (source != 0) return kIOReturnNoInterrupt;
  if (q.src.foreign(this)) return kIOReturnSuccess;
  q.src.disable(this);
  lineMask();
  return kIOReturnSuccess;
}

namespace {

PianoUsbHostNub *gNub;
AppleTeardown gAppleTeardown;
pianoirq::Waiter gPortWake;
bool sleepRequested, hostBusy, sleepBlocked;
IONotifier *hostNotifier;
bool sleeping() { return __atomic_load_n(&sleepRequested, __ATOMIC_SEQ_CST); }

bool loanMediaPresent()
{
  if (!gNub) return false;
  auto *it = IORegistryIterator::iterateOver(gNub, gIOServicePlane, kIORegistryIterateRecursively);
  if (!it) return true;
  bool busy = false;
  while (auto *entry = it->getNextObject()) {
    IOService *disk = OSDynamicCast(IOService, entry);
    if (disk && disk->metaCast("IOMedia") && (!disk->isInactive() || disk->isOpen())) {
      busy = true;
      break;
    }
  }
  busy |= !it->isValid();
  it->release();
  return busy;
}

void sleepRequest(bool off)
{
  __atomic_store_n(&sleepRequested, off, __ATOMIC_SEQ_CST);
  if (!off) __atomic_store_n(&sleepBlocked, false, __ATOMIC_RELEASE);
  gPortWake.kick();
  gStandaloneWake.kick();
}

IOReturn hostNotice(void *, void *, natural_t msg, IOService *, void *, vm_size_t)
{
  if (msg == kIOMessageSystemWillSleep) sleepRequest(true);
  if (msg == kIOMessageSystemWillNotSleep || msg == kIOMessageSystemHasPoweredOn) sleepRequest(false);
  return kIOReturnSuccess;
}

IOService *gAppleXhci;   // retained once seen
UsbPowerInputs gNubPowerInputs{};
NubPowerProfile gNubPower = selectNubPowerProfile(gNubPowerInputs);

// The nub, attached to the platform expert as QcomDwc3 does (the provider chain Apple's family sees above a PCI controller ends
// at the platform too). Not registered yet. Publishes Apple IOUSBHostFamily / AppleUSBXHCI power and LPM properties.
PianoUsbHostNub *makeNub()
{
  PianoUsbHostNub *nub = OSTypeAlloc(PianoUsbHostNub);
  IODeviceMemory *range = IODeviceMemory::withRange(kXhci, kXhciBytes);
  const OSObject *object = range;
  OSArray *ranges = range ? OSArray::withObjects(&object, 1) : nullptr;
  OSData *zero = OSData::withBytes("\0\0\0\0", 4);
  const uint8_t builtInByte = gNubPower.builtIn ? 1u : 0u;
  OSData *builtInData = OSData::withBytes(&builtInByte, 1);
  bool ok = nub && nub->init() && ranges && zero && builtInData;
  if (ok) {
    nub->setDeviceMemory(ranges);
    nub->setName("usb-host0");
    nub->setProperty("bus-number", zero);
    // snps,usb2-lpm-disable (XHCI_HW_LPM_DISABLE): keep AppleUSBXHCI off USB 2.0 hardware LPM.
    nub->setProperty("UsbHostControllerUSB2LPMPolicy", uint64_t(0), 32);
    nub->setProperty("built-in", builtInData);
    nub->setProperty("AAPL,current-available", gNubPower.currentAvailableMa, 32);
    nub->setProperty("AAPL,current-extra", gNubPower.currentExtraMa, 32);
    nub->setProperty("AAPL,max-port-current", gNubPower.maxCurrentPerPortMa, 32);
    nub->setProperty("AAPL,current-in-sleep", gNubPower.sleepCurrentAvailableMa, 32);
    nub->setProperty("AAPL,current-available-in-sleep", gNubPower.sleepCurrentAvailableMa, 32);
    nub->setProperty("AAPL,max-port-current-in-sleep", gNubPower.sleepMaxPortCurrentMa, 32);
    nub->setProperty("u1-init-disable", gNubPower.disableU1Init);
    nub->setProperty("u2-init-disable", gNubPower.disableU2Init);
    nub->setProperty("piano-usbhost-nub", "DWC3 usb@a600000 xHCI window, SPI 133");
    note("nub: power src %u avail %u mA extra %u mA max %u mA sleep %u mA u1_dis %u u2_dis %u",
         unsigned(gNubPower.source), gNubPower.currentAvailableMa, gNubPower.currentExtraMa,
         gNubPower.maxCurrentPerPortMa, gNubPower.sleepCurrentAvailableMa,
         unsigned(gNubPower.disableU1Init), unsigned(gNubPower.disableU2Init));
    ok = nub->attach(IOService::getPlatform());
  }
  OSSafeReleaseNULL(builtInData);
  OSSafeReleaseNULL(ranges);
  OSSafeReleaseNULL(range);
  OSSafeReleaseNULL(zero);
  if (!ok) OSSafeReleaseNULL(nub);
  return nub;
}

IOService *copyClient(IOService *nub)
{
  IOService *found = nullptr;
  if (OSIterator *it = nub->getClientIterator()) {
    while (OSObject *o = it->getNextObject())
      if ((found = OSDynamicCast(IOService, o))) {
        found->retain();
        break;
      }
    it->release();
  }
  return found;
}

// What Apple's stack enumerated: how many IOUSBHostDevice services, the last one's vendor and product (QcomDwc3's hostStats).
unsigned usbDevices(uint32_t *vidPid)
{
  unsigned count = 0;
  OSDictionary *match = IOService::serviceMatching("IOUSBHostDevice");
  OSIterator *devices = match ? IOService::getMatchingServices(match) : nullptr;
  while (OSObject *o = devices ? devices->getNextObject() : nullptr) {
    IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
    bool ours = false;
    for (IORegistryEntry *parent = e; parent; parent = parent->getParentEntry(gIOServicePlane))
      if (parent == gNub) { ours = true; break; }
    if (!ours) continue;
    ++count;
    OSNumber *vendor = e ? OSDynamicCast(OSNumber, e->getProperty("idVendor")) : nullptr;
    OSNumber *product = e ? OSDynamicCast(OSNumber, e->getProperty("idProduct")) : nullptr;
    if (vendor && product) *vidPid = vendor->unsigned32BitValue() << 16 | (product->unsigned32BitValue() & 0xffffu);
  }
  OSSafeReleaseNULL(devices);
  OSSafeReleaseNULL(match);
  return count;
}

// ---- the hand-off's trace across a reset (HostTrace.h): PMIC SDAM2, the PMIC's PON log, the next boot's report
constexpr const char *kPanicAction = "IOPlatformPanicAction", *kHaltRestartAction = "IOPlatformHaltRestartAction";
struct TraceStore {
  bool panicking = false;   // set by the panic action: from then on a write never waits on the SPMI lock past 2 ms
  void operator()(unsigned off, uint8_t v) const
  {
    const uint8_t reg = uint8_t(erhaiusb::traceSdamOffset + off);
    if (__atomic_load_n(&panicking, __ATOMIC_ACQUIRE)) (void)piano_sdam_write8_now(erhaiusb::traceSdamPpid, reg, v);
    else (void)piano_sdam_write8(erhaiusb::traceSdamPpid, reg, v);
  }
};
trace::Writer<TraceStore> gTrace;
const char *gLoanEndReason = "none";   // the last loan's END reason (loanEndName)
uint8_t gPonPos = 0xff;   // the PON log's push position at this boot's start
thread_call_t gTraceTick;
uint64_t gTraceFastUntil;   // root ports sampled every 20 ms until a device enumerated or this time

void traceArm()
{
  uint64_t deadline = 0;
  clock_interval_to_deadline(trace::kTickMs, kMillisecondScale, &deadline);
  thread_call_enter_delayed(gTraceTick, deadline);
}
// The time byte every 500 ms while the hand-off runs, from a thread call: it keeps counting while the loan's thread is stuck.
void traceTick(thread_call_param_t, thread_call_param_t)
{
  const uint64_t now = nowMs();
  gTrace.tick(now);
  if (gTrace.running() && (gTrace.step & trace::kStepMask) < trace::kDevice && now - gTrace.beginMs < 25500) traceArm();
}
void traceBegin(int vbus, bool diagnostic)
{
  gTrace.begin(nowMs(), vbus, diagnostic, gPonPos);
  gLoanEndReason = "none";
  gTraceFastUntil = 0;
  if (gTraceTick) traceArm();
}
void traceStep(trace::Step s) { gTrace.advance(s, nowMs()); }
// The loan just ended: its steps with their times, the END reason and how it came back, in the registry, where a reader finds
// them after the return (the log has lost the loan's first lines by then).
void publishLoan(IOService *self, const char *result)
{
  char line[3 * trace::kLineMax];
  const size_t n = trace::loanLine(line, sizeof line, gTrace);
  snprintf(line + n, sizeof line - n, "; END %s; RETURN %s", gLoanEndReason, result);
  self->setProperty("piano-usbhost-last-loan", line);
}
// What Apple's driver does with the attached device, from our side: the root ports' state and the enumerated devices (reads only).
void traceSample(const Xhci &x)
{
  using namespace trace;
  const uint64_t now = nowMs();
  for (unsigned i = 1; i <= x.maxPorts && i <= 16; ++i) {
    const uint32_t v = gHal.rd(portscAt(x, i));
    if (v & kPortCcs) gTrace.advance((v & kPortPr) ? kPortReset : (v & kPortPed) ? kPortEnabled : kPortConnect, now);
  }
  uint32_t vidPid = 0;
  if ((gTrace.step & kStepMask) >= kPortEnabled && usbDevices(&vidPid)) gTrace.advance(kDevice, now);
}

// The PON log's push position now and the first bytes pushed after the previous boot's loan began, which begin with the reset that
// ended it (read only, SPMI observer).
void ponRead(trace::Previous &p, uint8_t *pushed, unsigned capacity)
{
  using namespace sm8750power;
  using namespace trace;
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes))
    return;
  const Arbiter a = spmiArbiter(gIo);
  int apid[kPonMaxBlocks] = {-1, -1};
  unsigned mapped = 0;
  while (a.v7 && mapped < kPonMaxBlocks && mapped < sizeof erhaiusb::ponLogPpids / sizeof erhaiusb::ponLogPpids[0] &&
         (apid[mapped] = spmiFindApid(gIo, a, erhaiusb::ponLogPpids[mapped]).apid) >= 0)
    ++mapped;
  uint8_t header[3];
  if (!mapped || spmiReadStable(gIo, apid[0], kPonCount, header, sizeof header) != ReadResult::ok) return;
  p.ponNow = ponPosition(header, mapped);
  p.ponBlocks = header[0] + 1u;
  const unsigned size = p.ponBlocks * kPonBlockBytes;
  if (p.ponNow < 0 || !p.outstanding() || p.bytes[2] >= size) return;
  const unsigned all = ponPushed(p.bytes[2], unsigned(p.ponNow), p.ponBlocks), n = all < capacity ? all : capacity;
  for (unsigned i = 0; i < n; ++i) {
    unsigned block = 0;
    uint8_t reg = 0;
    ponAt((p.bytes[2] + i) % size, block, reg);
    if (spmiRead(gIo, apid[block], reg, &pushed[i], 1) != ReadResult::ok) return;
  }
  p.ponRecords = pushed;
  p.ponRecordBytes = n;
}

// At the start of the boot: the previous boot's trace reported (and published while it names a reset during a loan), then cleared.
__attribute__((noinline)) void traceBoot(IOService *self)
{
  using namespace trace;
  Previous p;
  bool read = true;
  for (unsigned i = 0; i < kBytes && read; ++i)
    read = !piano_sdam_read8(erhaiusb::traceSdamPpid, uint8_t(erhaiusb::traceSdamOffset + i), &p.bytes[i]);
  uint8_t pushed[kPonReportBytes];
  ponRead(p, pushed, sizeof pushed);
  gPonPos = p.ponNow < 0 ? 0xff : uint8_t(p.ponNow);
  if (!read) {
    note("trace: SDAM2 %#x..%#x does not read: no trace this boot", erhaiusb::traceSdamOffset, erhaiusb::traceSdamOffset + kBytes - 1);
    return;
  }
  char line[kLineMax + 1];
  reportLine(line, sizeof line, p);
  note("%s", line);
  if (ponLine(line, sizeof line, p)) note("%s", line);
  if (p.outstanding()) {
    char text[2 * kLineMax];
    const size_t n = describe(text, sizeof text, p);
    if (n + 2 < sizeof text) {
      text[n] = ';';
      text[n + 1] = ' ';
      describePon(text + n + 2, sizeof text - n - 2, p);
    }
    self->setProperty("piano-usbhost-last-reset", text);
    self->setProperty("piano-usbhost-last-step", p.bytes[0], 8);
  }
  for (unsigned i = 0; i < kBytes; ++i) (void)piano_sdam_write8(erhaiusb::traceSdamPpid, uint8_t(erhaiusb::traceSdamOffset + i), 0);
  gTraceTick = thread_call_allocate(traceTick, nullptr);
}

// The controller class level 6 attaches to the nub: Apple's own (path A1) or our three-override subclass (path A2,
// piano-usbhost-a2=1), each with the kext that defines it.
const char *controllerClass() { return gArgs.a2 ? "PianoXhciHost" : "AppleUSBXHCI"; }
const char *controllerKext() { return gArgs.a2 ? "com.unixnu.driver.PianoXhciHost" : "com.apple.driver.usb.AppleUSBXHCI"; }

// The controller class's kext and metaclass: Apple's is loaded on demand (its libraries: IOUSBHostFamily, IOAccessoryManager,
// IOPortFamily, ...); ours is in the collection and loaded at boot (it names those libraries itself), so the load is a no-op.
bool controllerClassPresent()
{
  const OSReturn loaded = OSKextLoadKextWithIdentifier(controllerKext());
  const OSSymbol *name = OSSymbol::withCString(controllerClass());
  const OSMetaClass *meta = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
  if (name) name->release();
  note("%s: kext load %#x, class %s (instance size %u)%s", controllerClass(), loaded, meta ? "registered" : "NOT registered",
       meta ? meta->getClassSize() : 0,
       meta ? (gArgs.a2 ? " (path A2: our subclass of the collection's AppleUSBXHCI; 3976 = 0xf88 is the original's size)" : "")
            : (gArgs.a2 ? ": this collection has no PianoXhciHost (PIANO_USBHOST_A2=1 links it)"
                        : ": the host stack is not in this kernel collection (PIANO_USBHOST_STACK=1)"));
  return meta != nullptr;
}

// piano-usbhost-attach=2: the class by name, as QcomDwc3 starts its subclass (init, attach, start), without one.
IOService *attachDirect(PianoUsbHostNub *nub)
{
  OSObject *object = OSMetaClass::allocClassWithName(controllerClass());
  IOService *driver = OSDynamicCast(IOService, object);
  if (!driver) {
    note("attach: allocClassWithName(%s) gave %s: an abstract class?%s", controllerClass(), object ? "no IOService" : "nothing",
         gArgs.a2 ? " (our own subclass is concrete: a missing class means it is not in this collection)"
                  : " (A1 cannot work then; path A2 gives a concrete subclass: piano-usbhost-a2=1)");
    OSSafeReleaseNULL(object);
    return nullptr;
  }
  OSDictionary *table = OSDictionary::withCapacity(4);
  if (table) {
    const char *const pairs[3][2] = {{"IOClass", controllerClass()}, {"IOProviderClass", "PianoUsbHostNub"},
                                     {"CFBundleIdentifier", controllerKext()}};
    for (const auto &pair : pairs) {
      const OSSymbol *value = OSSymbol::withCStringNoCopy(pair[1]);
      if (value) {
        table->setObject(pair[0], value);
        value->release();
      }
    }
  }
  const bool initialised = driver->init(table);
  OSSafeReleaseNULL(table);
  bool started = false;
  if (initialised && driver->attach(nub)) {
    started = driver->start(nub);
    if (!started) driver->detach(nub);
  }
  note("attach: %s allocated (%u bytes), init %u, start %s", controllerClass(), driver->getMetaClass()->getClassSize(), initialised,
       started ? "true" : "FALSE");
  if (!started) {
    driver->release();
    return nullptr;
  }
  driver->registerService();
  return driver;   // retained (allocation reference)
}

struct AppleState {
  uint32_t usbcmd, usbsts, portsc[4], pmsc[2], hlpmc[2], power, devices, vidPid, mfindex, iman;
  uint64_t dcbaap, erstba, erdp;
};
AppleState appleState(const Xhci &x)
{
  AppleState s = {};
  const XhciAt at = xhciAt(x);
  s.usbcmd = load(at.op + kOpUsbCmd);
  s.usbsts = load(at.op + kOpUsbSts);
  for (unsigned i = 0; i < 4 && i < x.maxPorts; ++i) s.portsc[i] = load(portscAt(x, i + 1));
  for (unsigned i = 0; i < 2 && i < x.maxPorts; ++i) {
    s.pmsc[i] = load(portscAt(x, i + 1) + kPortPmsc);
    s.hlpmc[i] = load(portscAt(x, i + 1) + kPortHlpmc);
  }
  s.dcbaap = rd64(gHal, at.op + kOpDcbaap);
  s.erstba = rd64(gHal, at.rt + kRtIr0 + kIrErstba);
  s.erdp = rd64(gHal, at.rt + kRtIr0 + kIrErdp) & ~0xfull;
  s.mfindex = load(at.rt + kRtMfindex);
  s.iman = load(at.rt + kRtIr0 + kIrIman);
  s.power = gAppleXhci ? uint32_t(gAppleXhci->getPowerState()) : ~0u;
  s.devices = usbDevices(&s.vidPid);
  return s;
}
void appleLine(const char *when, const AppleState &s)
{
  const NubIrq &q = gNubIrq;
  note("Apple xHCI %s: USBCMD %08x USBSTS %08x IMAN %08x MFINDEX %04x PORTSC %08x %08x ERDP %#llx; power state %d; "
       "USB devices %u (last %04x:%04x)", when, s.usbcmd, s.usbsts, s.iman, s.mfindex, s.portsc[0], s.portsc[1],
       (unsigned long long)s.erdp, int(s.power), s.devices, s.vidPid >> 16, s.vidPid & 0xffff);
  note("Apple xHCI %s: DCBAAP %#llx ERSTBA %#llx (%s); interrupt %s: %llu entries %llu strays %llu polls %llu delivered, %llu enables "
       "(%llu refused) %llu disables, %llu registered %llu unregistered (ir1 %llu ir2 %llu)",
       when, (unsigned long long)s.dcbaap, (unsigned long long)s.erstba,
       ((s.dcbaap | s.erstba | s.erdp) >> 32) ? "64-bit" : "below 4 GiB",
       q.src.registers ? nubPath() : "not registered", (unsigned long long)q.entries, (unsigned long long)q.strays,
       (unsigned long long)q.polls, (unsigned long long)q.src.delivered, (unsigned long long)q.src.enables,
       (unsigned long long)q.src.refused, (unsigned long long)q.src.disables, (unsigned long long)q.src.registers,
       (unsigned long long)q.src.unregisters, (unsigned long long)q.extraPolls[0], (unsigned long long)q.extraPolls[1]);
  note("Apple xHCI %s: PORTPMSC %08x %08x (hardware LPM %u %u, L1S %u %u) PORTHLPMC %08x %08x", when, s.pmsc[0], s.pmsc[1],
       (s.pmsc[0] & kPmscHle) != 0, (s.pmsc[1] & kPmscHle) != 0, s.pmsc[0] & kPmscL1sMask, s.pmsc[1] & kPmscL1sMask, s.hlpmc[0],
       s.hlpmc[1]);
}

// Where Apple's controller sits in the power plane: a child that needs its parent's power stays at state 0 when it has no parent
// or the parent is off (IOServicePM). Registry reads only: no PM call that takes the PM work loop's gate.
void applePmLine(const char *when)
{
  if (!gAppleXhci) return;
  IORegistryEntry *link = gAppleXhci->getParentEntry(gIOPowerPlane);
  IOService *parent = link ? OSDynamicCast(IOService, link->getParentEntry(gIOPowerPlane)) : nullptr;
  note("Apple xHCI %s: power state %u, power plane %s, parent %s (power state %ld)", when, unsigned(gAppleXhci->getPowerState()),
       gAppleXhci->inPlane(gIOPowerPlane) ? "yes" : "NO", parent ? parent->getName() : "-",
       parent ? long(parent->getPowerState()) : -1L);
}

// Level 6 after the switch: the gate, the nub, Apple's xHCI on it (stages 30..32); appleTick is one sample of the watch (stage 33).
bool appleUp(uint64_t rtPa)
{
  if (rtPa < kXhci || rtPa > kXhci + kXhciBytes - 0x80 || (rtPa & 4095) > 0xf80) return false;
  const auto clock = pageVa(pianohw::kGcc + pianohw::kGccUsb30Gdsc);
  const auto rt = pageVa(rtPa);
  if (!clock || !rt || !gHal.glueClocked()) return false;
  __atomic_store_n(&gNubIrq.clockPage, clock, __ATOMIC_RELEASE);
  __atomic_store_n(&gNubIrq.teardown, false, __ATOMIC_SEQ_CST);
  gNubIrq.src.open();
  gNubIrq.extra[0].open();
  gNubIrq.extra[1].open();
  const uintptr_t rtVa = rt + (rtPa & 4095);
  __atomic_store_n(&gNubIrq.portActive, 1u, __ATOMIC_RELEASE);
  __atomic_store_n(&gNubIrq.rtVa, rtVa, __ATOMIC_RELEASE);
  stage(30, "the host stack's gate resource PianoUsbHostStack (IOUSBHostFamily's and IOUSBMassStorageDriver's resource personalities)");
  IOService::publishResource(kStackGate);
  // AppleUSBHostResources and AppleUSBHostResourcesTypeC share one match category on IOResources: one of them starts.
  IOService *resources = nullptr;
  const char *const names[2] = {"AppleUSBHostResources", "AppleUSBHostResourcesTypeC"};
  for (unsigned i = 0; i < 2 && !resources; ++i) {
    OSDictionary *match = IOService::serviceMatching(names[i]);
    resources = match ? IOService::waitForMatchingService(match, (i ? 1ull : 10ull) * kSecondScale) : nullptr;
    OSSafeReleaseNULL(match);
  }
  note("stack: %s %s", resources ? resources->getMetaClass()->getClassName() : "AppleUSBHostResources",
       resources ? "up (IOUSBHostFamily loaded through the gate)" :
                   "not up within 11 s (no IOUSBHostFamily in this kernel collection: PIANO_USBHOST_STACK=1, or its personality's gate)");
  const bool resourcesReady = resources != nullptr;
  OSSafeReleaseNULL(resources);
  if (!resourcesReady || !controllerClassPresent()) return false;
  const OSObject *cable = IOService::getResourceService()->getProperty("AppleUSBCableType");
  const OSString *cableName = OSDynamicCast(OSString, cable);   // an OSSymbol too
  note("stack: resource AppleUSBCableType %s", cableName ? cableName->getCStringNoCopy() : cable ? "(not a string)" : "(none)");
  stage(31, "PianoUsbHostNub: usb-host0, the core's first 32 KiB, bus-number 0, interrupt source 0");
  gAppleTeardown.reset();
  gNubPowerInputs.superSpeedActive = !gArgs.train || ssActive;
  gNubPower = selectNubPowerProfile(gNubPowerInputs);
  gNub = makeNub();
  if (!gNub) {
    stage(-31, "the nub could not be made or attached");
    return false;
  }
  note("nub: %s attached to the platform expert (memory %#llx + %#x, interrupt 0 = %s)", gNub->getName(), (unsigned long long)kXhci,
       kXhciBytes, gArgs.irq ? "SPI 133 through ArmCpu, polled if PianoDwc3 has it" : "polled (piano-usbhost-irq=0)");
  char what[160] = "nub only (piano-usbhost-attach=0)";
  if (gArgs.attach == 1)
    snprintf(what, sizeof what, "%s through its personality (registerService)", controllerClass());
  else if (gArgs.attach == 2)
    snprintf(what, sizeof what, "%s allocated by name, init/attach/start (no personality)", controllerClass());
  else if (gArgs.attach == 3)
    snprintf(what, sizeof what, "%s through its personality, then allocated by name if no client matched (one boot answers both)",
             controllerClass());
  stage(32, what);
  if (gArgs.attach == 0) {
    note("attach: none (piano-usbhost-attach=0): the nub is not registered");
  } else if (gArgs.attach == 2) {
    gAppleXhci = attachDirect(gNub);
  } else {
    gNub->registerService();
    for (unsigned i = 0; i < 100 && !gAppleXhci; ++i) {
      IOSleep(100);
      gAppleXhci = copyClient(gNub);
    }
    note("attach: %s", gAppleXhci ? "a client on the nub" :
         gArgs.attach == 3 ? "no client within 10 s (the personality did not match, or its start failed): allocating the class by "
                             "name now (piano-usbhost-attach=3)"
                           : "no client within 10 s (the personality did not match, or its start failed: "
                             "piano-usbhost-attach=2 logs the allocation and start)");
    // piano-usbhost-attach=3: one boot answers both questions - did IOKit matching find our personality, and does the class's
    // start() accept this nub at all (the matching path keeps IOKit's own reasons out of sight).
    if (!gAppleXhci && gArgs.attach == 3) note("attach: no direct fallback while asynchronous matching may still own the nub");
  }
  if (gAppleXhci)
    note("attach: client %s, power state %u", gAppleXhci->getMetaClass()->getClassName(), unsigned(gAppleXhci->getPowerState()));
  if (!gAppleXhci) return false;
  return strcmp(gAppleXhci->getMetaClass()->getClassName(), controllerClass()) == 0;
}

volatile uint32_t gAppleStarted;
void appleStartThread(void *arg, wait_result_t)
{
  const uint64_t rtPa = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(arg));
  const bool ok = appleUp(rtPa);
  __atomic_store_n(&gAppleStarted, ok ? 1u : 2u, __ATOMIC_RELEASE);
}
// Wait for appleStartThread to complete its own bounded waits so no orphan thread can attach
// AppleUSBXHCI to a controller already returned to PianoDwc3 (erhai 335dc45b).
int appleUpBounded(uint64_t, const Xhci &x)
{
  __atomic_store_n(&gAppleStarted, 0u, __ATOMIC_RELEASE);
  const uint64_t rtPa = xhciAt(x).rt;
  (void)pageVa(rtPa);
  thread_t t = nullptr;
  if (kernel_thread_start(appleStartThread, reinterpret_cast<void *>(uintptr_t(rtPa)), &t) != KERN_SUCCESS) return 0;
  thread_deallocate(t);
  while (!__atomic_load_n(&gAppleStarted, __ATOMIC_ACQUIRE)) {
    IOSleep(10);
    traceSample(x);
  }
  return __atomic_load_n(&gAppleStarted, __ATOMIC_ACQUIRE) == 1 ? 1 : 0;
}

struct AppleWatch {
  AppleState last;
  uint64_t start, lastLine;
  standalone::PortTracker portTracker;
  muyuadsp::MuyuAdspStatus lastAdsp;
  muyuadsp::PmicGlinkSnapshot lastGlink;
  bool adspSnapValid = false;
  uint64_t lastDiagErdp = 0;
  unsigned diagDumps = 0;
  pianohubresume::SweepState hubSweep;
};
unsigned gLastQmpOrient = 0;

uint8_t gDiagPage[4096];

bool readPhysBytes(uint64_t physAddr, void *out, uint32_t len)
{
  if (!len || len > 4096u) return false;
  const uint64_t physPage = physAddr & ~0xfffull;
  const unsigned off = unsigned(physAddr & 0xfffull);
  if (!physPage || off + len > 4096u || !pmap_valid_address(physPage)) return false;
  IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(physPage, 0x1000, kIODirectionIn);
  if (!md || md->prepare() != kIOReturnSuccess) {
    if (md) md->release();
    return false;
  }
  const IOByteCount got = md->readBytes(off, out, len);
  md->complete();
  md->release();
  return got == len;
}

void logSmmuFaultState(const char *when, bool onlyOnFault = false)
{
  if (!gIdentityReady || !gSmmu.va) return;
  static uint32_t lastFaultFsr = 0;
  static uint64_t lastFaultFar = 0;
  static bool hasFaultLogged = false;
  const uint32_t cb = gIdentity.cb();
  const uint32_t fsr = smmuRd(cb + kCbFsr);
  if (onlyOnFault && (fsr & kFsrFaults) == 0) return;
  const uint64_t far = uint64_t(smmuRd(cb + kCbFar)) | (uint64_t(smmuRd(cb + kCbFar + 4u)) << 32);
  const uint32_t fsynr0 = smmuRd(cb + kCbFsynr0);
  if (onlyOnFault && hasFaultLogged && fsr == lastFaultFsr && far == lastFaultFar) return;
  if (fsr & kFsrFaults) {
    lastFaultFsr = fsr;
    lastFaultFar = far;
    hasFaultLogged = true;
  }
  note("xHCI diag %s: smmu bank %u fsr %08x (faults %08x) far %#llx fsynr0 %08x",
       when, gIdentity.bank, fsr, fsr & kFsrFaults, static_cast<unsigned long long>(far), fsynr0);
}

void logTransferRingWindow(const char *when, uint64_t trbPtr)
{
  const uint64_t base = trbPtr & ~0xffull;
  const unsigned off = unsigned(base & 0xfffull);
  const unsigned remain = 4096u - off;
  const unsigned toRead = remain < 80u ? remain : 80u;
  uint8_t buf[80];
  if (!readPhysBytes(base, buf, toRead)) {
    note("xHCI diag %s: transfer ring %#llx unreadable (trbPtr %#llx)", when,
         static_cast<unsigned long long>(base), static_cast<unsigned long long>(trbPtr));
    return;
  }
  note("xHCI xfer %s: transfer ring window at %#llx (stopped ptr %#llx):", when,
       static_cast<unsigned long long>(base), static_cast<unsigned long long>(trbPtr));
  const unsigned nTrb = toRead / 16u;
  for (unsigned k = 0; k < nTrb; ++k) {
    uint32_t w[4] = {};
    memcpy(w, buf + k * 16u, sizeof w);
    const uint64_t ptr = uint64_t(w[0]) | (uint64_t(w[1]) << 32);
    const unsigned type = (w[3] >> 10) & 0x3fu;
    const unsigned cycle = w[3] & 1u;
    const unsigned chain = (w[3] >> 4) & 1u;
    const unsigned ioc = (w[3] >> 5) & 1u;
    const unsigned intr = (w[2] >> 22) & 0x3ffu;
    note("  xtrb[%#llx]: ptr=%#llx d2=%08x d3=%08x (type=%u C=%u CH=%u IOC=%u intr=%u)",
         static_cast<unsigned long long>(base + k * 16u), static_cast<unsigned long long>(ptr), w[2], w[3],
         type, cycle, chain, ioc, intr);
  }
}

void logEventRingTail(const char *when, uint64_t erdp, uint64_t *lastStoppedPtr = nullptr)
{
  if (lastStoppedPtr) *lastStoppedPtr = 0;
  const uint64_t erdpAddr = erdp & ~0xfull;
  const uint64_t erdpPage = erdpAddr & ~0xfffull;
  if (!readPhysBytes(erdpPage, gDiagPage, sizeof gDiagPage)) {
    note("xHCI diag %s: ERDP %#llx page %#llx unreadable", when,
         static_cast<unsigned long long>(erdpAddr), static_cast<unsigned long long>(erdpPage));
    return;
  }
  const unsigned cursor = unsigned(erdpAddr & 0xff0u) / 16u;
  unsigned indices[12] = {};
  unsigned count = 0;
  for (unsigned i = 0; i < 256u; ++i) {
    const unsigned idx = (cursor + i) & 255u;
    const uint8_t *p = gDiagPage + idx * 16u;
    if (!(p[0] | p[1] | p[2] | p[3] | p[4] | p[5] | p[6] | p[7] |
          p[8] | p[9] | p[10] | p[11] | p[12] | p[13] | p[14] | p[15]))
      continue;
    if (count < 12u) {
      indices[count++] = idx;
    } else {
      for (unsigned k = 1; k < 12u; ++k) indices[k - 1] = indices[k];
      indices[11] = idx;
    }
  }
  note("xHCI diag %s: ERDP %#llx (slot %u), %u tail TRB(s):", when,
       static_cast<unsigned long long>(erdpAddr), cursor, count);
  for (unsigned n = 0; n < count; ++n) {
    const unsigned idx = indices[n];
    uint32_t w[4] = {};
    memcpy(w, gDiagPage + idx * 16u, sizeof w);
    const uint64_t ptr = uint64_t(w[0]) | (uint64_t(w[1]) << 32);
    const unsigned code = (w[2] >> 24) & 0xffu;
    const unsigned type = (w[3] >> 10) & 0x3fu;
    const unsigned ep = (w[3] >> 16) & 0x1fu;
    const unsigned slot = (w[3] >> 24) & 0xffu;
    if (lastStoppedPtr && type == 32u && code == 27u && ptr != 0) *lastStoppedPtr = ptr;
    note("  trb[%u]: type=%u code=%u slot=%u ep=%u ptr=%#llx d2=%08x d3=%08x",
         idx, type, code, slot, ep, static_cast<unsigned long long>(ptr), w[2], w[3]);
  }
}

void logInterruptersAndRings(const char *when, const Xhci &x, uint64_t erdp0)
{
  const XhciAt at = xhciAt(x);
  for (unsigned ir = 0; ir < 3u; ++ir) {
    const uint64_t irBase = at.rt + kRtIr0 + uint64_t(ir) * 0x20u;
    const uint32_t iman = load(irBase + kIrIman);
    const uint32_t imod = load(irBase + 0x04u);
    const uint32_t erstsz = load(irBase + 0x08u);
    const uint64_t erstba = rd64(gHal, irBase + kIrErstba);
    const uint64_t erdp = rd64(gHal, irBase + kIrErdp);
    uint64_t eBase = 0;
    uint32_t eSz = 0;
    uint32_t ew[4] = {};
    const uint64_t erstAddr = erstba & ~0xfull;
    if (readPhysBytes(erstAddr, ew, sizeof ew)) {
      eBase = uint64_t(ew[0]) | (uint64_t(ew[1]) << 32);
      eSz = ew[2] & 0xffffu;
    }
    note("xHCI ir%u %s: IMAN %08x IMOD %08x ERSTSZ %08x ERSTBA %#llx (e0=%#llx/%u) ERDP %#llx",
         ir, when, iman, imod, erstsz, static_cast<unsigned long long>(erstba),
         static_cast<unsigned long long>(eBase), eSz, static_cast<unsigned long long>(erdp));
    if (ir == 1u || ir == 2u) {
      const uint64_t irPageAddr = (erdp & ~0xfffull);
      if (irPageAddr && readPhysBytes(irPageAddr, gDiagPage, sizeof gDiagPage)) {
        unsigned nonZero = 0;
        unsigned logged = 0;
        for (unsigned idx = 0; idx < 256u; ++idx) {
          const uint8_t *p = gDiagPage + idx * 16u;
          if (!(p[0] | p[1] | p[2] | p[3] | p[4] | p[5] | p[6] | p[7] |
                p[8] | p[9] | p[10] | p[11] | p[12] | p[13] | p[14] | p[15]))
            continue;
          ++nonZero;
        }
        note("xHCI ir%u ring %s: %u non-zero TRB(s) in page %#llx", ir, when, nonZero,
             static_cast<unsigned long long>(irPageAddr));
        for (unsigned idx = 0; idx < 256u && logged < 8u; ++idx) {
          const uint8_t *p = gDiagPage + idx * 16u;
          if (!(p[0] | p[1] | p[2] | p[3] | p[4] | p[5] | p[6] | p[7] |
                p[8] | p[9] | p[10] | p[11] | p[12] | p[13] | p[14] | p[15]))
            continue;
          uint32_t w[4] = {};
          memcpy(w, p, sizeof w);
          const uint64_t ptr = uint64_t(w[0]) | (uint64_t(w[1]) << 32);
          const unsigned code = (w[2] >> 24) & 0xffu;
          const unsigned type = (w[3] >> 10) & 0x3fu;
          const unsigned ep = (w[3] >> 16) & 0x1fu;
          const unsigned slot = (w[3] >> 24) & 0xffu;
          note("  ir%u[%u]: type=%u code=%u slot=%u ep=%u ptr=%#llx d2=%08x d3=%08x",
               ir, idx, type, code, slot, ep, static_cast<unsigned long long>(ptr), w[2], w[3]);
          ++logged;
        }
      }
    }
  }
  uint64_t lastStoppedPtr = 0;
  logEventRingTail(when, erdp0, &lastStoppedPtr);
  if (lastStoppedPtr) logTransferRingWindow(when, lastStoppedPtr);
}

void logXhciTree(const char *when)
{
  if (!gAppleXhci) return;
  unsigned logged = 0;
  auto dumpEntry = [&](IORegistryEntry *e, unsigned depth) {
    if (!e || logged >= 16u) return;
    ++logged;
    const auto u32Prop = [&](const char *key) -> int64_t {
      OSNumber *num = OSDynamicCast(OSNumber, e->getProperty(key));
      return num ? int64_t(num->unsigned32BitValue()) : -1;
    };
    IOService *svc = OSDynamicCast(IOService, e);
    const int64_t port = u32Prop("port");
    const int64_t pst = u32Prop("PortStatus");
    const int64_t vid = u32Prop("idVendor");
    const int64_t pid = u32Prop("idProduct");
    const int64_t addr = u32Prop("USB Address");
    const int64_t cls = u32Prop("bDeviceClass");
    const int64_t cfg = u32Prop("bNumConfigurations");
    const int64_t loc = u32Prop("locationID");
    const uint64_t stBits = svc ? uint64_t(svc->getState()) : 0ull;
    OSString *pname = OSDynamicCast(OSString, e->getProperty("USB Product Name"));
    note("xHCI tree %s [d%u]: %s \"%s\" busy=%u port=%lld pst=%#llx vid=%#llx pid=%#llx addr=%lld cls=%lld cfg=%lld loc=%#llx st=%#llx%s%s",
         when, depth, e->getMetaClass()->getClassName(), e->getName(), svc ? svc->getBusyState() : 0u,
         static_cast<long long>(port), static_cast<long long>(pst), static_cast<long long>(vid),
         static_cast<long long>(pid), static_cast<long long>(addr), static_cast<long long>(cls),
         static_cast<long long>(cfg), static_cast<long long>(loc), static_cast<unsigned long long>(stBits),
         pname ? " name=" : "", pname ? pname->getCStringNoCopy() : "");
  };
  OSIterator *it1 = gAppleXhci->getChildIterator(gIOServicePlane);
  if (!it1) return;
  while (OSObject *o1 = it1->getNextObject()) {
    IORegistryEntry *e1 = OSDynamicCast(IORegistryEntry, o1);
    dumpEntry(e1, 1);
    if (!e1 || logged >= 16u) continue;
    if (OSIterator *it2 = e1->getChildIterator(gIOServicePlane)) {
      while (OSObject *o2 = it2->getNextObject()) {
        IORegistryEntry *e2 = OSDynamicCast(IORegistryEntry, o2);
        dumpEntry(e2, 2);
        if (!e2 || logged >= 16u) continue;
        if (OSIterator *it3 = e2->getChildIterator(gIOServicePlane)) {
          while (OSObject *o3 = it3->getNextObject()) {
            dumpEntry(OSDynamicCast(IORegistryEntry, o3), 3);
            if (logged >= 16u) break;
          }
          it3->release();
        }
        if (logged >= 16u) break;
      }
      it2->release();
    }
    if (logged >= 16u) break;
  }
  it1->release();
}

void syncQmpOrientation(bool attached, unsigned cc, const char *when)
{
  if (gArgs.train || gArgs.level <= 4 || !gArgs.qmpMux || !gArgs.qmp || !attached || (cc != 1u && cc != 2u)) return;
  const Clocks clks = surveyClocks(load);
  if (!clks.phyOn || panReservesPhy() || (load(kQmp + kDpComPhyMode) & kPhyModeDp)) return;
  const uint32_t cur = load(kQmp + kDpComTypec);
  gLastQmpOrient = qmpOrientation(cur);
  const auto plan = standalone::planQmpOrientationMux(gArgs.qmpMux != 0, clks.phyOn, cur, attached, cc);
  if (!plan.shouldWrite) return;
  store(kQmp + kDpComTypec, plan.nextWord);
  const uint32_t after = load(kQmp + kDpComTypec);
  gLastQmpOrient = qmpOrientation(after);
  note("QMP typec mux %s: %08x -> %08x (CC%u %s)", when, cur, after, cc, orientationName(plan.targetOrientation));
}

void publishStandaloneStatus(const AppleState &st, const standalone::PortSnapshot &ps,
                             const muyuadsp::MuyuAdspStatus *adspSt, const muyuadsp::PmicGlinkSnapshot *glink)
{
  if (!gStandaloneService) return;
  char status[384];
  const char *role = standaloneStopRequested() ? "stopping" : gAppleXhci ? "active" : "starting";
  const char *tcState = !ps.valid ? "unread" : !ps.attached ? "detached" : ps.sourceMode ? "source" : "sink";
  const char *tcPartner = (!ps.valid || !ps.attached) ? "-"
                          : ps.partner == Partner::usbDevice ? "rd"
                          : ps.partner == Partner::poweredCableDevice ? "rd+ra"
                          : ps.partner == Partner::source ? "rp"
                          : ps.partner == Partner::audio ? "audio"
                          : "other";
  char adspPart[128] = "";
  if (gArgs.adsp >= 1 && adspSt && glink) {
    snprintf(adspPart, sizeof adspPart, " | adsp st=%d ch=%u pan=%u ucsi=%u vbus=%u partner=%s orient=%u",
             adspSt->stage, glink->channelUp ? 1u : 0u, glink->panEnabled ? 1u : 0u, glink->ucsiReady ? 1u : 0u,
             glink->ucsiProvider ? 1u : 0u, pianoucsi::partnerTypeName(glink->ucsiPartnerType),
             glink->effectiveOrientation);
  }
  snprintf(status, sizeof status,
           "host %s | typec cc%u %s %s vbus %u otg %02x | qmp %s | devices %u (%04x:%04x) | irq %s%s", role, ps.cc,
           tcState, tcPartner, ps.vbus, ps.dcdcOtg, orientationName(gLastQmpOrient), st.devices, st.vidPid >> 16,
           st.vidPid & 0xffffu, gNubIrq.src.registers ? nubPath() : "-", adspPart);
  gStandaloneService->setProperty("piano-usbhost-status", status);
}

void appleTypecTick(AppleWatch &w, const char *when, bool force, const AppleState &st)
{
  bool adspChanged = false;
  muyuadsp::MuyuAdspStatus adspSt;
  muyuadsp::PmicGlinkSnapshot glink;
  if (gArgs.adsp >= 1) {
    muyuadsp::muyu_adsp_snapshot(&adspSt);
    muyu_power_port_snapshot(&glink);
    adspChanged = !w.adspSnapValid || adspSt.stage != w.lastAdsp.stage || adspSt.error != w.lastAdsp.error ||
                  glink.channelUp != w.lastGlink.channelUp || glink.panEnabled != w.lastGlink.panEnabled ||
                  glink.panOrientation != w.lastGlink.panOrientation || glink.ucsiReady != w.lastGlink.ucsiReady ||
                  glink.ucsiConnected != w.lastGlink.ucsiConnected || glink.ucsiProvider != w.lastGlink.ucsiProvider ||
                  glink.ucsiPartnerType != w.lastGlink.ucsiPartnerType ||
                  glink.effectiveOrientation != w.lastGlink.effectiveOrientation;
    if (adspChanged) {
      const int absStage = adspSt.stage < 0 ? -adspSt.stage : adspSt.stage;
      note("ADSP %s: stage=%d (%s) err=%d ch=%u pan=%u(o%u) ucsi=%u conn=%u vbus=%u partner=%s orient=%u glink rx=%u tx=%u",
           when, adspSt.stage, muyuadsp::muyu_adsp_stage_name(absStage), adspSt.error, glink.channelUp ? 1u : 0u,
           glink.panEnabled ? 1u : 0u, glink.panOrientation, glink.ucsiReady ? 1u : 0u, glink.ucsiConnected ? 1u : 0u,
           glink.ucsiProvider ? 1u : 0u, pianoucsi::partnerTypeName(glink.ucsiPartnerType), glink.effectiveOrientation,
           adspSt.glinkIn, adspSt.glinkOut);
      w.lastAdsp = adspSt;
      w.lastGlink = glink;
      w.adspSnapValid = true;
    }
  }

  bool tcOk = false;
  TypecView tv;
  standalone::PortEvent ev = standalone::PortEvent::none;
  if (gSpmi.up) {
    const Typec tc = readTypec();
    uint8_t otg = 0xff;
    if (gSpmi.charger.found && gSpmi.charger.dcdc.apid >= 0) (void)spmiByte(gSpmi.charger.dcdc.apid, kDcdcOtgStatus, otg);
    if (tc.ok) {
      tcOk = true;
      tv = decodeTypec(tc);
      ev = w.portTracker.update(tv, tc.mode, tc.vconn, otg);
      if (ev != standalone::PortEvent::none || force) {
        note("Type-C %s [%s]: cc%u %s %s snk %02x src %02x misc %02x sm %02x mode %02x (%s) vconn %02x dcdc_otg %02x", when,
             standalone::portEventName(ev), tv.cc, tv.attached ? (tv.sourceMode ? "source" : "sink") : "detached",
             tv.attached ? partnerName(tv.partner) : "-", tc.snk, tc.src, tc.misc, tc.smStatus, tc.mode,
             portModeName(tc.mode), tc.vconn, otg);
      }
    }
  }

  const unsigned resolvedOrient = standalone::resolveStandaloneOrientation(
      glink.ucsiConnected, glink.ucsiOrientation, glink.panOrientation, tcOk && tv.attached, tcOk ? tv.cc : 0u);
  const bool anyAttached = (gArgs.adsp >= 1 && (glink.ucsiConnected || glink.panOrientation != 0u)) || (tcOk && tv.attached);
  if (ev != standalone::PortEvent::none || adspChanged || force) {
    syncQmpOrientation(anyAttached, resolvedOrient, when);
    publishStandaloneStatus(st, w.portTracker.last, gArgs.adsp >= 1 ? &adspSt : nullptr, gArgs.adsp >= 1 ? &glink : nullptr);
  }
}
void appleWatchBegin(const Xhci &x, AppleWatch &w)
{
  stage(33, "watch of Apple's xHCI (registers from our side, interrupt counts, IOUSBHostDevice services)");
  w.last = appleState(x);
  appleLine("+0 s", w.last);
  applePmLine("+0 s");
  {
    const uint32_t active = ((w.last.portsc[0] | w.last.portsc[1]) & kPortCcs) != 0 ? 1u : 0u;
    const uint32_t prev = __atomic_exchange_n(&gNubIrq.portActive, active, __ATOMIC_ACQ_REL);
    if (active && !prev) gNubIrq.extraWake.kick();
  }
  appleTypecTick(w, "+0 s", true, w.last);
  w.start = w.lastLine = nowMs();
}
// One sample: a line when something changed, or every 30 s.
void appleTick(const Xhci &x, AppleWatch &w)
{
  const AppleState s = appleState(x);
  const AppleState &last = w.last;
  const bool changed = s.usbcmd != last.usbcmd || (s.usbsts & ~kUsbStsEint) != (last.usbsts & ~kUsbStsEint) ||
                       s.portsc[0] != last.portsc[0] || s.portsc[1] != last.portsc[1] || s.dcbaap != last.dcbaap ||
                       s.erstba != last.erstba || s.power != last.power || s.devices != last.devices || s.vidPid != last.vidPid ||
                       (((s.pmsc[0] ^ last.pmsc[0]) | (s.pmsc[1] ^ last.pmsc[1])) & ~kPmscL1sMask) != 0;   // L1S alone: the 30 s line
  char when[32];
  const uint64_t at = nowMs() - w.start;
  snprintf(when, sizeof when, "+%llu.%01llu s", (unsigned long long)(at / 1000), (unsigned long long)(at % 1000 / 100));
  if (changed || nowMs() - w.lastLine >= 30000) {
    appleLine(when, s);
    if (s.power != last.power) applePmLine(when);
    w.lastLine = nowMs();
  }
  const bool devChanged = s.devices != last.devices || s.vidPid != last.vidPid;
  appleTypecTick(w, when, false, s);
  const bool attached = ((s.portsc[0] | s.portsc[1]) & kPortCcs) != 0;
  {
    const uint32_t active = attached ? 1u : 0u;
    const uint32_t prev = __atomic_exchange_n(&gNubIrq.portActive, active, __ATOMIC_ACQ_REL);
    if (active && !prev) gNubIrq.extraWake.kick();
  }
  if (!attached) {
    w.diagDumps = 0;
    w.hubSweep.reset();
  } else if (gAppleXhci) {
    pianohubresume::sweepHostHubs(gAppleXhci, w.hubSweep);
  }
  const bool stateEvent = s.portsc[0] != last.portsc[0] || s.portsc[1] != last.portsc[1] ||
                          devChanged || (s.power == 3 && last.power != 3);
  if (gArgs.diag) {
    const bool erdpAttached = attached && (s.erdp != last.erdp) && w.diagDumps < 6u;
    if (stateEvent || erdpAttached) {
      if (erdpAttached) ++w.diagDumps;
      logSmmuFaultState(when, false);
      w.lastDiagErdp = s.erdp;
      logInterruptersAndRings(when, x, s.erdp);
      logXhciTree(when);
    }
  } else if (stateEvent) {
    logSmmuFaultState(when, true);
  }
  if (devChanged) {
    if (gArgs.adsp >= 1) {
      muyuadsp::MuyuAdspStatus adspSt;
      muyuadsp::PmicGlinkSnapshot glink;
      muyuadsp::muyu_adsp_snapshot(&adspSt);
      muyu_power_port_snapshot(&glink);
      publishStandaloneStatus(s, w.portTracker.last, &adspSt, &glink);
    } else {
      publishStandaloneStatus(s, w.portTracker.last, nullptr, nullptr);
    }
  }
  w.last = s;
}
// The end of Apple's session: the nub terminated (Apple's family stops its devices and the controller), then halted and reset.
void appleTerminate(void *arg, wait_result_t)
{
  auto *nub = static_cast<PianoUsbHostNub *>(arg);
  const bool ok = nub->terminate(kIOServiceSynchronous);
  gAppleTeardown.onThreadDone(ok);
  nub->release();
}
bool appleNubDetached(PianoUsbHostNub *nub)
{
  if (!nub) return true;
  if (!nub->isInactive()) return false;
  IOService *client = copyClient(nub);
  const bool hasClient = client != nullptr;
  OSSafeReleaseNULL(client);
  return !hasClient;
}
// Whether Apple's stack has released the prior session's nub (XNU bounds synchronous terminate at 15 s).
// No new host session starts while !appleGone(); callers defer and retry cleanly (erhai cd82b82c).
// Failed terminate() or failed kernel_thread_start() perform bounded retries followed by async detach
// so host mode can recover cleanly without permanent wedge or UAF.
bool appleGone(bool allowRetry = true)
{
  const auto action = gAppleTeardown.evaluate(gNub != nullptr, appleNubDetached(gNub), allowRetry);
  switch (action) {
    case AppleGoneAction::alreadyGone:
      return true;
    case AppleGoneAction::wait:
      return false;
    case AppleGoneAction::releaseClean:
      OSSafeReleaseNULL(gAppleXhci);
      OSSafeReleaseNULL(gNub);
      gAppleTeardown.reset();
      return true;
    case AppleGoneAction::retrySpawn: {
      const auto prev = gAppleTeardown.load();
      gAppleTeardown.beginSpawn(true);
      thread_t thread = nullptr;
      gNub->retain();
      if (kernel_thread_start(appleTerminate, gNub, &thread) != KERN_SUCCESS) {
        gNub->release();
        gAppleTeardown.onSpawnFailed();
        note("usb-a2b nub terminate retry %u/%u failed to start thread (prev=%u)",
             gAppleTeardown.retries, AppleTeardown::kMaxRetries, unsigned(prev));
      } else {
        thread_deallocate(thread);
        note("usb-a2b nub terminate retry %u/%u started (prev=%u)",
             gAppleTeardown.retries, AppleTeardown::kMaxRetries, unsigned(prev));
      }
      return false;
    }
    case AppleGoneAction::forceDetach:
      note("usb-a2b nub terminate exhausted after %u retries (state=%u); detaching and releasing nub",
           gAppleTeardown.retries, unsigned(gAppleTeardown.load()));
      if (!gNub->isInactive()) (void)gNub->terminate(kIOServiceRequired);
      OSSafeReleaseNULL(gAppleXhci);
      OSSafeReleaseNULL(gNub);
      gAppleTeardown.reset();
      return true;
  }
  return false;
}
// Apple's driver is stopped with its interrupt still delivered (a device's slots and endpoints are torn down with commands whose
// completions are events), and the session's delivery is closed after it. With allowSlowTeardown=true (handoff mode), the
// controller is halted and reset even if Apple's terminate takes > 5 s so PianoDwc3 reclaims the core while appleGone() gates
// the next host session (erhai 335dc45b). xhciStop() failure is never ignored: returning false prevents hostEnd() and reclaim
// from touching an unstopped controller.
bool appleDown(const Xhci &x, bool allowSlowTeardown = false)
{
  const auto closed = [](bool ok) {
    if (!nubQuiesce(true)) {
      note("usb-a2b interrupt delivery drain unconfirmed; controller held");
      return false;
    }
    return ok;
  };
  bool gone = true;
  if (gNub) {
    if (gAppleTeardown.load() != AppleTermState::running) {
      gAppleTeardown.beginSpawn(false);
      thread_t thread = nullptr;
      gNub->retain();
      if (kernel_thread_start(appleTerminate, gNub, &thread) != KERN_SUCCESS) {
        gNub->release();
        gAppleTeardown.onSpawnFailed();
        if (!allowSlowTeardown) {
          note("usb-a2b Apple terminate thread start failed; controller/DMA held for boot guard");
          return closed(false);
        }
      } else {
        thread_deallocate(thread);
        const uint64_t end = nowMs() + 5000;
        while (gAppleTeardown.load() == AppleTermState::running && nowMs() < end) IOSleep(10);
      }
    }
    gone = appleGone(false);
    if (!gone) {
      if (!allowSlowTeardown) {
        note("usb-a2b Apple termination unconfirmed; controller/DMA held for boot guard");
        return closed(false);
      }
      note("usb-a2b Apple termination still draining/incomplete (state=%u); halting xHCI for device return, next host session waits",
           unsigned(gAppleTeardown.load()));
    } else {
      note("usb-a2b nub terminated: Apple stop completed");
    }
  }
  const bool nubClosed = closed(true);
  if (!nubClosed) return false;
  const StopResult st = xhciStop(gHal, x);
  note("xHCI stop: USBSTS %08x: %s", st.usbsts, st.ok ? "ok" : st.why);
  const bool ok = appleDownSafe(nubClosed, gone, allowSlowTeardown, st.ok);
  if (!ok) stage(-20, "xHCI stop unconfirmed: device reclaim forbidden");
  return ok;
}

unsigned standaloneCC()
{
  const auto tc = decodeTypec(readTypec());
  unsigned cc = tc.attached ? tc.cc : 0;
  if (!gArgs.adsp) return cc;
  muyuadsp::PmicGlinkSnapshot s;
  muyu_power_port_snapshot(&s);
  if (!s.ucsiReady || !s.ucsiConnected || !s.ucsiStatusAtMs || nowMs() > s.ucsiStatusAtMs + 3000) return cc;
  if (!usbMux(s.panSeen, s.panMux)) return 0;
  const unsigned witnesses[] = {s.ucsiOrientation, s.panOrientation};
  for (unsigned w : witnesses) {
    if (cc && w && cc != w) return 0;
    if (w) cc = w;
  }
  return cc;
}

bool appleStack(const Xhci &x, uint32_t seconds)
{
  const bool up = appleUp(xhciAt(x).rt);
  const bool continuous = standalone::isContinuousStandalone(true, gArgs.level, gArgs.back);
  if (continuous && gArgs.attach != 0 && !up) {
    note("appleStack: controller did not attach; aborting continuous host session");
    return false;
  }
  AppleWatch w;
  appleWatchBegin(x, w);
  trial.start(nowMs(), ssActive);
  const uint64_t end = continuous ? 0 : (gHostDeadline ? gHostDeadline : w.start + uint64_t(seconds) * 1000);
  while (standalone::sessionContinue(continuous, standaloneStopRequested(), end, nowMs()) ||
         (!standaloneStopRequested() && loanMediaPresent())) {
    standaloneSleep(trial.until && gArgs.period > 100 ? 100 : gArgs.period);
    if (standaloneStopRequested()) break;
    const bool suspend = sleeping();
    if (suspend || gArgs.train) {
      const unsigned cc = suspend ? trainedCC : standaloneCC();
      if (!gHal.glueClocked()) { standaloneHeld = true; return false; }
      bool connected = false;
      if (trial.until)
        for (unsigned i = 1; i <= x.maxPorts; ++i) connected |= (gHal.rd(portscAt(x, i)) & kPortCcs) != 0;
      const bool fallback = !suspend && cc == trainedCC && trial.expired(nowMs(), connected);
      if (suspend || fallback || cc != trainedCC) {
        if (loanMediaPresent()) {
          if (suspend) __atomic_store_n(&sleepBlocked, true, __ATOMIC_RELEASE);
          continue;
        }
        if (!appleDown(x) || (ssActive && !qmpDown(gHal, panReservesPhy()))) {
          __atomic_store_n(&sleepBlocked, true, __ATOMIC_RELEASE);
          standaloneHeld = true;
          return false;
        }
        ssActive = false;
        __atomic_store_n(&hostBusy, false, __ATOMIC_SEQ_CST);
        while (sleeping() && !standaloneStopRequested()) standaloneSleep(100);
        if (standaloneStopRequested()) break;
        __atomic_store_n(&hostBusy, true, __ATOMIC_SEQ_CST);
        if (sleeping() || !replayHostGlue(gHal) ||
            (!gArgs.train && gArgs.utmi && !pipeSelect(gHal, false)) ||
            !trainStopped(suspend ? standaloneCC() : cc, fallback)) {
          standaloneHeld = true;
          return false;
        }
        if (!appleUp(xhciAt(x).rt)) return false;
        trial.start(nowMs(), ssActive);
        w = AppleWatch{};
        appleWatchBegin(x, w);
      }
    }
    appleTick(x, w);
  }
  return true;
}

// Levels 5 and 6 after the survey: one host session; *line gets its one-line summary (the piano-usbhost-host property).
__attribute__((noinline)) void hostSession(char *line, size_t size)
{
  const uint32_t session = gArgs.back;
  const bool continuous = standalone::isContinuousStandalone(true, gArgs.level, session);
  gHostDeadline = session ? nowMs() + uint64_t(session) * 1000 : 0;
  __atomic_store_n(&gStandaloneRestored, 0u, __ATOMIC_RELEASE);
  if (standalone::shouldRunAdspSurvey(true, gArgs.adsp)) {
    muyuadsp::MuyuAdspSurvey sv;
    (void)muyuadsp::muyu_adsp_survey(&sv);
    note("adsp survey: mapped %d part %d items %#x slave %d aoss %#x rsc %#x crash \"%s\"",
         sv.mapped, sv.partition, sv.items, sv.slave, sv.aoss, sv.rscId, sv.crash);
  }
  if (gArgs.power > 0 || (gArgs.adsp != 1 &&
      (standalone::shouldStartAdspGlink(true, gArgs.adsp) || muyuadsp::adspClientRequested())))
    muyu_power_host_ready();
  if (!repeaterSetHost(true, true)) { snprintf(line, size, "repeater FAILED"); return; }
  logDcdcOtg("host-enter");
  __atomic_store_n(&gStandaloneHwArmed, 1u, __ATOMIC_RELEASE);
  SwitchResult sw;
  if (!hostSwitchLogged(sw)) {
    snprintf(line, size, "switch FAILED (%s)", sw.why);
    if (gArgs.back && sw.stores) hostEnd(nullptr, sw, true);
    else standaloneRestoreHardware("switch-failed", true);
    return;
  }
  if (gArgs.train && !trainStopped(standaloneCC())) {
    standaloneHeld = true;
    snprintf(line, size, "QMP unconfirmed, controller held");
    return;
  }
  if (gArgs.level == 5) {
    Probe pr;
    const bool ok = xhciProbe(pr);
    char ports[96] = "-";
    if (pr.running) {
      portsReport(pr, ports, sizeof ports);
      portWatch(pr, session);
    }
    hostEnd(&pr, sw, gArgs.back != 0);
    snprintf(line, size, "switch ok | No-Op %s | ports %s | smmu %s | dma %s | %s", ok ? "PASS" : pr.running ? "FAIL" : "not reached",
             ports, gArgs.smmu == 2 ? "identity" : gArgs.smmu ? "bypass" : "untouched", !gDma.va ? "none" : gDma.below4g ? "<4G" : ">4G",
             gArgs.back ? "back to device" : "host kept");
    return;
  }
  const Xhci x = readCaps(gHal);
  if (!x.sane) {
    stage(-11, "the capability words are not an xHCI's");
    snprintf(line, size, "switch ok | xHCI capability words not sane");
    if (gArgs.back) hostEnd(nullptr, sw, true);
    else standaloneRestoreHardware("caps-failed", true);
    return;
  }
  const char *probe = "skipped";
  if (gArgs.probe) {
    Probe pr;
    probe = xhciProbe(pr) ? "PASS" : pr.running ? "FAIL" : "not reached";
    if (pr.running) {
      const StopResult st = xhciStop(gHal, pr.x);
      note("xHCI stop before %s: halted and reset: USBSTS %08x: %s", gArgs.a2 ? "our subclass of Apple's driver" : "Apple's driver",
           st.usbsts, st.ok ? "ok" : st.why);
    }
  }
  gStandaloneXhci = x;
  __atomic_store_n(&gStandaloneXhciStopped, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gStandaloneXhciLive, 1u, __ATOMIC_RELEASE);
  gNubPowerInputs = {};
  gNubPowerInputs.vbusDirection = 1;
  gNubPowerInputs.superSpeedActive = !gArgs.train || ssActive;
  gNubPowerInputs.sc8541LimitMa = 1250;
  gNubPower = selectNubPowerProfile(gNubPowerInputs);
  const bool ran = appleStack(x, session);
  if (standaloneHeld) { snprintf(line, size, "controller held after park or replay failure"); return; }
  uint32_t vidPid = 0;
  const unsigned devices = usbDevices(&vidPid);
  const char *modeEnd = gArgs.back                  ? "back to device"
                        : !ran                      ? "attach failed -> device"
                        : standaloneStopRequested() ? "shutdown"
                        : continuous                ? "host active"
                                                    : "host kept";
  snprintf(line, size, "switch ok | probe %s | nub %s | %s %s | USB devices %u (last %04x:%04x) | interrupt %s | %s", probe,
           gNub ? "up" : "none", controllerClass(), gAppleXhci ? "attached" : "not attached", devices, vidPid >> 16,
           vidPid & 0xffff, gNubIrq.src.registers ? nubPath() : "-", modeEnd);
  if (gArgs.back) {
    __atomic_store_n(&gStandaloneXhciLive, 0u, __ATOMIC_RELEASE);
    standaloneHeld = !appleDown(x) || !hostEnd(nullptr, sw, true);
  } else if (continuous) {
    if (!ran) {
      __atomic_store_n(&gStandaloneXhciLive, 0u, __ATOMIC_RELEASE);
      standaloneHeld = !appleDown(x) || !hostEnd(nullptr, sw, true);
    } else if (standaloneStopRequested()) {
      standaloneQuiesceXhci("shutdown", true);
      standaloneRestoreHardware("shutdown", false);
    }
  }
}

// ------------------------------------------------------------------------------------- levels 3 and 4: the port manager (H3/H4)
// Altmode events are delivered by the existing PMIC GLINK owner.
struct RelayMessage {
  uint32_t length;
  uint8_t kind;   // 0 UCSI, 1 port notification
  uint8_t data[SM8750_USBC_MAX_MESSAGE];
};
constexpr unsigned kRelayRing = 8;
struct RelayRx {
  IOSimpleLock *lock;
  RelayMessage ring[kRelayRing];
  unsigned head, count, dropped;
  volatile uint32_t ready, generation, stateMoves;
};
RelayRx gRx;


void rxPush(uint8_t kind, const uint8_t *data, uint32_t length)
{
  if (!gRx.lock || length > SM8750_USBC_MAX_MESSAGE) return;
  IOSimpleLockLock(gRx.lock);
  if (gRx.count < kRelayRing) {
    RelayMessage &m = gRx.ring[(gRx.head + gRx.count) % kRelayRing];
    m.kind = kind;
    m.length = length;
    memcpy(m.data, data, length);
    gRx.count++;
  } else {
    gRx.dropped++;
  }
  IOSimpleLockUnlock(gRx.lock);
  gPortWake.kick();
}
bool rxPop(RelayMessage &out)
{
  IOSimpleLockLock(gRx.lock);
  const bool any = gRx.count != 0;
  if (any) {
    out = gRx.ring[gRx.head];
    gRx.head = (gRx.head + 1) % kRelayRing;
    gRx.count--;
  }
  IOSimpleLockUnlock(gRx.lock);
  return any;
}
void observation(Sm8750UsbcObservation *out, const muyuadsp::PmicGlinkSnapshot &snapshot)
{
  *out = {};
  out->version = SM8750_USBC_OBSERVATION_VERSION;
  out->owned = 1;
  out->ready = snapshot.channelUp && snapshot.ucsiReady;
  out->valid = snapshot.ucsiStatusBytes >= 9;
  out->generation = snapshot.generation;
  out->seq = snapshot.ucsiStatusSeq;
  out->updated_ms = snapshot.ucsiStatusAtMs;
  out->expires_ms = snapshot.ucsiStatusAtMs + 3000;
  out->ucsi_version = snapshot.ucsiVersion;
  out->connector = 1;
  out->status_bytes = snapshot.ucsiStatusBytes;
  memcpy(out->status, snapshot.ucsiStatusRaw, sizeof out->status);
}
extern "C" void sm8750_usbc_observation(Sm8750UsbcObservation *out)
{
  if (!out) return;
  muyuadsp::PmicGlinkSnapshot state;
  muyu_power_port_snapshot(&state);
  observation(out, state);
}
void usbcWake(void *) { gPortWake.kick(); }
// MuyuPower's port events (Sm8750AdspContract.h): each port notification as received (at most its first 32 bytes, the whole of it).
void portEvent(void *, const Sm8750PortEvent *e)
{
  rxPush(1, e->data, e->length < SM8750_PORT_EVENT_MAX ? e->length : SM8750_PORT_EVENT_MAX);
}

// Sleeps until woken or the deadline (ms since boot; 0: no timeout at all).
void portWait(uint32_t seen, uint64_t deadline)
{
  if (deadline) {
    const uint64_t now = nowMs();
    gPortWake.wait(seen, deadline > now ? uint32_t(deadline - now < 600000 ? deadline - now : 600000) : 1);
    return;
  }
  assert_wait((event_t)(uintptr_t)&gPortWake.gen, THREAD_UNINT);
  if (gPortWake.now() != seen) clear_wait(current_thread(), THREAD_AWAKENED);
  else thread_block(THREAD_CONTINUE_NULL);
}

// ---- PianoDwc3 (UsbHandoff.h)
IOService *gDwc3;
// The ask's answer: PianoDwc3's state (kHoOff when it is not there or the switch is off on its side).
void dwc3Find()
{
  if (!gDwc3) {
    if (OSDictionary *match = IOService::serviceMatching("PianoDwc3")) {
      gDwc3 = IOService::copyMatchingService(match);
      match->release();
    }
  }
}
uint32_t dwc3Ask(uint32_t ask, uint32_t waitMs)
{
  dwc3Find();
  if (!gDwc3) return pianousb::kHoOff;
  uint32_t state = pianousb::kHoOff;
  const IOReturn r = gDwc3->callPlatformFunction(pianousb::kHandoffFunction, false, reinterpret_cast<void *>(uintptr_t(ask)), &state,
                                                 reinterpret_cast<void *>(uintptr_t(waitMs)), gStandaloneService);
  return r == kIOReturnSuccess ? state : uint32_t(pianousb::kHoOff);
}

bool sharedDomain(bool baseline)
{
  dwc3Find();
  pianousb::DomainInfo info;
  const bool ok =
      gDwc3 && gDwc3->callPlatformFunction(pianousb::kDomainFunction, false, &info, nullptr, nullptr, nullptr) == kIOReturnSuccess;
  note("usb-a2b borrower domain %s bank %u ASID %u CDC %u net %u baseline-required %u", ok ? "ready" : "NOT ready",
       info.bank, info.asid, info.configured, info.net, baseline);
  note("usb-a2b domain fault raw %08x fault_bits %08x", info.fsr, info.fsr & kFsrFaults);
  return ok && (!baseline || (info.configured && info.net));
}
volatile uint32_t gLoanRequest;
uint64_t gLoanRequestAt;
int loanSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gLoanRequest, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 1 || !gArgs.handoff || (!gArgs.diagnosticSeconds || gArgs.diagnosticSeconds > 3600) ||
      !bootArg("piano-usbhost-test-loan", 0)) {
    return EINVAL;
  }
  __atomic_store_n(&gLoanRequestAt, nowMs() + 2000, __ATOMIC_RELEASE);
  uint32_t expected = 0;
  if (!__atomic_compare_exchange_n(&gLoanRequest, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return EBUSY;
  gPortWake.kick();
  return 0;
}
struct sysctl_oid gLoanOid;
void registerLoanSysctl()
{
  gLoanOid.oid_parent = &sysctl__kern_children;
  gLoanOid.oid_number = OID_AUTO;
  gLoanOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gLoanOid.oid_name = "piano_usbhost_loan";
  gLoanOid.oid_handler = loanSysctl;
  gLoanOid.oid_fmt = "I";
  gLoanOid.oid_descr = "Request one bounded USB diagnostic loan";
  gLoanOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gLoanOid);
}
ControllerLoan gLoan;
bool gReturnSafe = true;
const char *gLoanFailure = "none";

void loanFailure(const char *step)
{
  gLoanFailure = step;
  note("usb-a2d loan FAIL step=%s stage=%d now-ms=%llu deadline-ms=%llu [PianoUsbLoanA2d]", step,
       piano_usbhost_stage, (unsigned long long)nowMs(), (unsigned long long)gLoan.deadline);
}

// ---- the live host session (the switch's "host")
struct LiveHost {
  bool active = false;
  SwitchResult sw;
  Probe pr;
  Xhci x;
  AppleWatch apple;
  uint64_t epoch = 0, nextPoll = 0, start = 0;
  unsigned cc = 0;
  uint64_t usb2Epoch = 0;
  uint32_t last[16] = {};
  unsigned changes = 0, sessions = 0;
  bool reclaimPending = false;
  bool reclaimHoldLogged = false;
};
LiveHost gLive;

// Host mode now (the switch, then our probe or Apple's xHCI). False: it did not work and the core is back in device mode.
bool liveUp(LiveHost &h)
{
  h.sessions++;
  gReturnSafe = true;
  if (gLoan.deadline && nowMs() >= gLoan.deadline) { loanFailure("loan-deadline"); return false; }
  if (gArgs.handoff == 6) {
    if (!sharedDomain(false)) { loanFailure("shared-domain"); return false; }
    if (!controllerClassPresent()) { loanFailure("apple-class"); return false; }
  }
  note("hand-off: host session %u: %s", h.sessions,
       gArgs.handoff == 6 ? "the switch, then Apple's xHCI on the nub" : "the switch, then our xHCI probe");
  // Bound setup only; a normal connected session has no expiry.
  gHostDeadline = gLoan.deadline ? gLoan.deadline : nowMs() + 25000;
  traceStep(trace::kSwitch);
  if (!repeaterSetHost(true, true)) {
    loanFailure("eusb2-repeater-host");
    gReturnSafe = !gRepSaved.valid;
    return false;
  }
  if (gArgs.level == 3 || gArgs.level == 4)
    __atomic_store_n(&gStandaloneHwArmed, 1u, __ATOMIC_RELEASE);
  h.sw = {};
  if (!hostSwitchLogged(h.sw)) {
    loanFailure("dwc3-role-switch");
    if (h.sw.stores) gReturnSafe = hostEnd(nullptr, h.sw, true);
    else gReturnSafe = repeaterSetHost(false, true);
    return false;
  }
  if (!trainStopped(h.cc, h.usb2Epoch == h.epoch)) {
    loanFailure("qmp-unsafe");
    gReturnSafe = false;
    return false;
  }
  if (gArgs.handoff == 6) {
    h.x = readCaps(gHal);
    if (!h.x.sane) {
      stage(-11, "the capability words are not an xHCI's");
      loanFailure("xhci-capabilities");
      gReturnSafe = hostEnd(nullptr, h.sw, true);
      return false;
    }
    protocolLines(h.x);
    if (gArgs.probe) {
      Probe pr;
      traceStep(trace::kProbe);
      bool ok = xhciProbe(pr);
      if (pr.running) {
        const StopResult st = xhciStop(gHal, pr.x);
        note("xHCI stop before Apple's driver: halted and reset: USBSTS %08x: %s", st.usbsts, st.ok ? "ok" : st.why);
        if (!st.ok) { loanFailure("h5-stop"); gReturnSafe = false; return false; }
        pr.running = false;
        traceStep(trace::kProbeStopped);
      }
      if (!ok) {
        loanFailure("h5-probe");
        gReturnSafe = hostEnd(&pr, h.sw, true);
        return false;
      }
    }
    traceStep(trace::kApple);
    const int started = nowMs() >= gHostDeadline ? 0 : appleUpBounded(gHostDeadline, h.x);
    if (started != 1) {
      loanFailure(started < 0 ? "apple-start-unconfirmed" : "apple-start");
      if (started < 0) { gReturnSafe = false; note("usb-a2b Apple start unconfirmed; held for boot guard"); }
      else gReturnSafe = appleDown(h.x, true) && hostEnd(nullptr, h.sw, true);
      return false;
    }
    if (gArgs.level == 3 || gArgs.level == 4) {
      gStandaloneXhci = h.x;
      __atomic_store_n(&gStandaloneXhciStopped, 0u, __ATOMIC_RELEASE);
      __atomic_store_n(&gStandaloneXhciLive, 1u, __ATOMIC_RELEASE);
    }
    const XhciAt at = xhciAt(h.x);
    const uint64_t readyEnd = nowMs() + 1000;
    while ((gHal.rd(at.op + kOpUsbSts) & kUsbStsHalted) && nowMs() < readyEnd && nowMs() < gHostDeadline) IOSleep(10);
    bool portsPowered = h.x.maxPorts != 0;
    for (unsigned i = 1; i <= h.x.maxPorts; ++i) {
      const uint32_t port = gHal.rd(portscAt(h.x, i));
      portsPowered &= !h.x.ppc || (port & kPortPp);
      portLine(h.x, i, port, "Apple root port:");
    }
    const uint32_t cmd = gHal.rd(at.op + kOpUsbCmd), sts = gHal.rd(at.op + kOpUsbSts);
    const char *notReady = !(cmd & kUsbCmdRun) ? "apple-run" : (sts & kUsbStsHalted) ? "apple-halted" :
                          !portsPowered ? "apple-root-power" : nowMs() >= gHostDeadline ? "apple-ready-deadline" : nullptr;
    if (notReady) {
      note("usb-a2d Apple ready USBCMD %08x USBSTS %08x ports %u PPC %u powered %u", cmd, sts, h.x.maxPorts, h.x.ppc, portsPowered);
      loanFailure(notReady);
      gReturnSafe = appleDown(h.x, true) && hostEnd(nullptr, h.sw, true);
      return false;
    }
    const AppleDmaReadback dma = appleDmaReadback(gHal, h.x);
    const char *dmaFailure = dma.failure(gDram);
    note("usb-a2d Apple DMA readable-covered %u DCBAAP %#llx ERSTBA %#llx ERDP %#llx CRCR-raw %#llx "
         "(pointer read-as-zero; not an address) [PianoUsbDmaReadbackA2d]",
         !dmaFailure, (unsigned long long)dma.dcbaap, (unsigned long long)dma.erstba, (unsigned long long)dma.erdp,
         (unsigned long long)dma.crcr);
    if (dmaFailure) {
      loanFailure(dmaFailure);
      gReturnSafe = appleDown(h.x, true) && hostEnd(nullptr, h.sw, true);
      return false;
    }
    traceStep(trace::kAppleUp);
    gTraceFastUntil = nowMs() + 10000;
    appleWatchBegin(h.x, h.apple);
  } else {
    h.pr = Probe();
    if (!xhciProbe(h.pr)) {
      loanFailure("h5-probe");
      gReturnSafe = hostEnd(&h.pr, h.sw, true);
      return false;
    }
    char ports[96];
    portsReport(h.pr, ports, sizeof ports);
    note("hand-off: host ports %s", ports);
    h.x = h.pr.x;
    if ((gArgs.level == 3 || gArgs.level == 4) && h.pr.running) {
      gStandaloneXhci = h.x;
      __atomic_store_n(&gStandaloneXhciStopped, 0u, __ATOMIC_RELEASE);
      __atomic_store_n(&gStandaloneXhciLive, 1u, __ATOMIC_RELEASE);
    }
    const unsigned count = h.x.maxPorts < 16 ? h.x.maxPorts : 16;
    for (unsigned i = 1; i <= count; ++i) h.last[i - 1] = gHal.rd(portscAt(h.x, i)) & ~kPortChangeBits;
  }
  h.active = true;
  gLoan.started();
  note("usb-a2b loan HOST deadline-ms %llu root-port-up", (unsigned long long)gLoan.deadline);
  h.start = nowMs();
  trial.start(h.start, ssActive);
  h.nextPoll = h.start + gArgs.period;
  h.changes = 0;
  return true;
}

// One pass of the host session's watch (every piano-usbhost-period ms while it lasts): our probe's ports (a line per change, a new
// USB 2 connection reset with piano-usbhost-reset=1), or one sample of Apple's xHCI.
void livePoll(LiveHost &h)
{
  if (gArgs.handoff == 6) {
    appleTick(h.x, h.apple);
    return;
  }
  uint32_t ports = 0;
  drainEvents(gHal, h.pr.x, h.pr.rings, &ports);
  const unsigned count = h.x.maxPorts < 16 ? h.x.maxPorts : 16;
  for (unsigned i = 1; i <= count; ++i) {
    const uint32_t v = gHal.rd(portscAt(h.x, i));
    if ((v & ~kPortChangeBits) == h.last[i - 1] && !(v & kPortChangeBits)) continue;
    const uint64_t at = nowMs() - h.start;
    char what[32];
    snprintf(what, sizeof what, "+%llu.%01llu s:", (unsigned long long)(at / 1000), (unsigned long long)(at % 1000 / 100));
    if ((v & ~kPortChangeBits) != h.last[i - 1]) {
      ++h.changes;
      portLine(h.x, i, v, what);
    }
    h.last[i - 1] = v & ~kPortChangeBits;
    if ((v & kPortCcs) && !(v & kPortPed) && (v & kPortCsc) && gArgs.reset && portMajor(h.x, i) == 2) {
      const PortResetResult r = portReset(gHal, h.x, i);
      note("port %u: reset: PORTSC %08x -> %08x in %u ms: %s%s", i, r.before, r.after, r.waitedMs, r.ok ? "enabled, " : r.why,
           r.ok ? speedName(portSpeed(r.after)) : "");
      h.last[i - 1] = gHal.rd(portscAt(h.x, i)) & ~kPortChangeBits;
    } else {
      portAck(gHal, h.x, i, v);
    }
  }
}

// Device mode again: the controller halted and reset, the core back in the device role (each glue store behind its clock gate).
bool liveDown(LiveHost &h)
{
  if (!h.active) return true;
  h.active = false;
  traceStep(trace::kReturn);
  note("hand-off: host session %u ends after %llu s (%u port changes): back to device mode", h.sessions,
       (unsigned long long)((nowMs() - h.start) / 1000), h.changes);
  if (gArgs.handoff == 6) {
    appleLine("at the end", appleState(h.x));
    applePmLine("at the end");
    gReturnSafe = appleDown(h.x, true) && hostEnd(nullptr, h.sw, true);
  } else {
    gReturnSafe = hostEnd(&h.pr, h.sw, true);
  }
  return gReturnSafe;
}

// ---- the published view
const char *orientationWord(unsigned o) { return o == 1 ? "normal" : o == 2 ? "reverse" : "-"; }

// Copy the property under IORegistry locking so a concurrent setProperty() in PianoDwc3 cannot free it mid-read.
ncmlab::NcmMode readDwc3NcmMode()
{
  ncmlab::NcmMode mode = gArgs.ncmMode;
  if (gDwc3) {
    if (OSObject *obj = gDwc3->copyProperty("piano-usb-ncm")) {
      if (OSString *ms = OSDynamicCast(OSString, obj)) {
        mode = ncmlab::parseNcmMode(ms->getCStringNoCopy());
      }
      obj->release();
    }
  }
  return mode;
}

void publishPort(IOService *self, bool ucsiOn, const PortWitnesses &w, const PortView &v,
                 const RoleSwitch &rs, char *line, size_t size)
{
  using namespace pianoucsi;
  char ucsi[200];
  if (!ucsiOn) snprintf(ucsi, sizeof ucsi, "off (level 3: port notifications only)");
  else snprintf(ucsi, sizeof ucsi, "MuyuPower: %s", w.ucsiReady ? "fresh" : "waiting/stale");
  self->setProperty("piano-usbhost-ucsi", ucsi);
  char port[220];
  if (!v.known) snprintf(port, sizeof port, "unknown (no witness yet)");
  else if (!v.connected) snprintf(port, sizeof port, "nothing attached");
  else
    snprintf(port, sizeof port, "%s%s%s, %s, %s", w.ucsiReady ? partnerTypeName(w.ucsi.partnerType) : "a partner",
             w.ucsiReady && (w.ucsi.partnerFlags & kPartnerFlagUsb) ? " (USB)" : "",
             w.ucsiReady && (w.ucsi.partnerFlags & kPartnerFlagAltMode) ? " (alt mode)" : "",
             v.vbus == 1 ? "we source VBUS" : v.vbus == 0 ? "we sink" : "power direction unknown",
             w.ucsiReady ? powerModeName(w.ucsi.powerMode) : w.panSeen ? muxName(w.pan.mux) : "-");
  self->setProperty("piano-usbhost-port", port);
  char orient[160];
  snprintf(orient, sizeof orient, "%s (UCSI %s, port notification %s, PMIC %s)%s", orientationWord(v.orientation),
           !w.ucsiReady ? "-" : w.ucsiVersion >= kV2_0 ? orientationWord(v.ucsiO) : "- (1.x)", orientationWord(v.panO),
           orientationWord(v.pmicO), v.orientationKnown && !v.agree ? ": the witnesses DISAGREE" : "");
  self->setProperty("piano-usbhost-orientation", orient);
  self->setProperty("piano-usbhost-role", roleName(v.role.role));
  self->setProperty("piano-usbhost-role-why", v.role.why);
  self->setProperty("piano-usbhost-vbus", v.vbus == 1 ? "source" : v.vbus == 0 ? "sink" : "-");
  char hand[120];
  if (!rs.enabled)
    snprintf(hand, sizeof hand, "off (piano-usbhost-handoff=0)%s", v.role.role == Role::host ? ": would switch to host" : "");
  else
    snprintf(hand, sizeof hand, "%s: controller %s, %u to host, %u to device, %u failed", gArgs.handoff == 6 ? "Apple's xHCI" : "our probe",
             roleName(rs.current), rs.toHost, rs.toDevice, rs.failures);
  self->setProperty("piano-usbhost-handoff", hand);
  self->setProperty("piano-usbhost-ncm", ncmlab::ncmModeName(readDwc3NcmMode()));
  snprintf(line, size, "ucsi %s | port %s | orientation %s%s | vbus %s | role %s | hand-off %s",
           !ucsiOn ? "off" : w.ucsiReady ? "shared fresh" : "shared waiting/stale",
           !v.known ? "?" : !v.connected ? "empty" : w.ucsiReady ? partnerTypeName(w.ucsi.partnerType) : "connected",
           orientationWord(v.orientation), v.orientationKnown && !v.agree ? " (DISAGREE)" : "",
           v.vbus == 1 ? "source" : v.vbus == 0 ? "sink" : "-", roleName(v.role.role), !rs.enabled ? "off" : roleName(rs.current));
  self->setProperty("piano-usbhost-summary", line);
}

__attribute__((noinline)) void publishPortChange(IOService *self, bool ucsiOn, const PortWitnesses &w,
                                                  const PortView &v, const RoleSwitch &rs, char (&lastLine)[400])
{
  char line[400];
  publishPort(self, ucsiOn, w, v, rs, line, sizeof line);
  if (strcmp(line, lastLine)) {
    note("port: %s", line);
    strlcpy(lastLine, line, sizeof lastLine);
  }
}

void describeDisplayPort(const DisplayPortWitness &v, char (&line)[192])
{
  snprintf(line, sizeof line,
           "state=%s epoch=%llu notices=%u cc=%u mux=%u svid=%04x pin=%u lanes=%u hpd=%u last_irq=%u",
           v.name(), (unsigned long long)v.epoch, v.notices, v.cc, v.mux, v.svid, v.pin, v.lanes, v.hpd, v.lastIrq);
}

__attribute__((noinline)) void publishDisplayPort(IOService *self, const muyuadsp::PmicGlinkSnapshot &snap,
                                                  bool fresh, DisplayPortWitness &lastDisplay, bool &publishedDisplay)
{
  // The relay queue is a wakeup, not an authority to program the PHY.
  // Publish a single coherent snapshot even for HPD-only changes.
  const auto display = displayPortWitness(snap, fresh);
  if (!publishedDisplay || !(display == lastDisplay)) {
    char line[192];
    describeDisplayPort(display, line);
    self->setProperty("muyu-usbc-display", line);
    lastDisplay = display;
    publishedDisplay = true;
  }
}

// The debug cable often leaves DWC3 in device mode and the level 3/4
// manager inactive. Read the same snapshot on demand, without starting
// another role monitor, negotiating power, or requesting the controller.
int displayPortSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  muyuadsp::PmicGlinkSnapshot s{};
  muyu_power_port_snapshot(&s);
  Sm8750UsbcObservation observed{};
  observation(&observed, s);
  char line[192];
  describeDisplayPort(displayPortWitness(s, sm8750_usbc_observation_fresh(&observed, nowMs())), line);
  return SYSCTL_OUT(req, line, strlen(line) + 1u);
}

struct sysctl_oid gDisplayPortOid;
void registerDisplayPortSysctl()
{
  gDisplayPortOid = {};
  gDisplayPortOid.oid_parent = &sysctl__kern_children;
  gDisplayPortOid.oid_number = OID_AUTO;
  gDisplayPortOid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gDisplayPortOid.oid_name = "muyu_dp_port";
  gDisplayPortOid.oid_handler = displayPortSysctl;
  gDisplayPortOid.oid_fmt = "A";
  gDisplayPortOid.oid_descr = "Read-only Muyu USB-C DisplayPort notification, no AUX or role change";
  gDisplayPortOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gDisplayPortOid);
}

// Levels 3 and 4: runs for the rest of the boot.
__attribute__((noinline)) void portManager(IOService *self)
{
  if (gArgs.level != 3 && gArgs.level != 4) {
    (void)self;
    note("port manager: unavailable without MuyuPower (use piano-usbhost=1/2/5/6)");
    return;
  }
  using namespace pianoucsi;
  const bool ucsiOn = gArgs.level == 4 || gArgs.handoff;
  stage(40, "port manager: MuyuPower port events and shared connector status");
  gRx.lock = IOSimpleLockAlloc();
  if (!gRx.lock) return;
  static const Sm8750PortClient portClient = {portEvent};
  const auto stopping = [self] { return standaloneStopRequested() || self->isInactive(); };
  const int portSlot = registerPort([] { return sm8750_port_events(&portClient, nullptr); }, stopping, standaloneSleep);
  if (portSlot == kPortStopped || stopping()) return;
  if (portSlot == kPortTimedOut) { stage(-40, "MuyuPower PAN registration timed out after 10 s"); return; }
  if (portSlot < 0) { stage(-40, "PAN registration refused"); return; }
  note("port events: slot %d, %u seen", portSlot, sm8750_port_seen());
  const uint32_t usbLevel = bootArg("piano-usb", 2);
  const bool dwc3Owns = usbLevel >= 2;
  RoleSwitch rs;
  PanSettle settle;
  rs.enabled = gArgs.handoff != 0;
  rs.debounceMs = gArgs.debounce;
  PortWitnesses w;
  PortView v;
  bool ready = false;
  uint32_t panLogged = 0;
  PortNotification lastPan{};
  DisplayPortWitness lastDisplay{};
  bool publishedDisplay = false;
  char lastLine[400] = "";
  if (gArgs.handoff == 6) {
    // Resolve the real library closure while CDC still runs. A missing class
    // must never consume a controller loan or erase its own failure evidence.
    if (!controllerClassPresent()) { stage(-40, "A2 class unavailable before release"); return; }
  }
  bool ucsiWakeOk = false;
  if (ucsiOn) {
    ucsiWakeOk = sm8750_usbc_wake_attach(usbcWake, nullptr);
    if (!ucsiWakeOk) note("UCSI wake unavailable, polling");
    muyu_power_set_usb_role_monitor(true);
  }
  if (gArgs.handoff && bootArg("piano-usbhost-test-loan", 0)) registerLoanSysctl();
  Sm8750UsbcObservation previous = {};
  uint64_t epoch = 0;
  stage(41, "port manager: running (event-driven)");
  bool first = true;   // the properties from the start ("waiting for MuyuPower's DSP channel")
  for (;;) {
    const uint32_t seen = gPortWake.now();
    if (stopping()) return;
    const uint64_t now = nowMs();
    if (sleeping() && !gLive.active) {
      __atomic_store_n(&hostBusy, gLoan.phase == LoanPhase::held, __ATOMIC_SEQ_CST);
      portWait(seen, now + 100);
      first = true;
      continue;
    }
    bool viewDirty = first;
    first = false;
    // Messages from the relay.
    RelayMessage msg;
    while (rxPop(msg)) {
      const PortNotification p = decodePort(msg.data, msg.length);
      if (msg.length != 32 || !p.ok || p.port != 0) continue;
      // With UCSI enabled the ring is only a wakeup/log. It may contain
      // an older PAN than the owner's atomic snapshot (or a prior cable).
      if (!ucsiOn) {
        w.panSeen = true;
        w.pan = p;
        viewDirty = true;
      }
      if (p.orientation != lastPan.orientation || p.mux != lastPan.mux ||
          p.svid != lastPan.svid || p.dp != lastPan.dp || panLogged < 4) {
        panLogged++;
        note("port: notification: port %u, orientation %u (%s), mux %u (%s), SVID %#06x%s, %u bytes", p.port, p.orientation,
             portOrientation(p.orientation) == 0 ? "normal" : portOrientation(p.orientation) == 1 ? "reverse" : "none",
             p.mux, muxName(p.mux), p.svid, p.svid == kSvidDp ? " (DisplayPort: B8)" : "", msg.length);
        lastPan = p;
      }
    }
    if (ucsiOn) {
      Sm8750UsbcObservation observed = {};
      muyuadsp::PmicGlinkSnapshot snap;
      muyu_power_port_snapshot(&snap);
      observation(&observed, snap);
      // The queue wakes the worker. Only the owner's atomic commit authorizes a loan.
      if (epoch != snap.epoch) {
        if (!gLive.active && gLoan.phase == LoanPhase::device) {
          gLoan.disconnected();
          rs.failedThisConnection = false;
        }
        epoch = snap.epoch;
        viewDirty = true;
        rs.wantedSince = now;
      }
      if (w.panSeen != snap.panSeen || w.pan.mux != snap.panMux ||
          w.pan.orientation != (snap.panOrientation ? snap.panOrientation - 1 : 0xff)) viewDirty = true;
      w.panSeen = snap.panSeen;
      w.pan.mux = snap.panMux;
      w.pan.orientation = snap.panOrientation ? snap.panOrientation - 1 : 0xff;
      w.pan.svid = snap.panSvid;
      const bool fresh = observePort(w, observed, now);
      publishDisplayPort(self, snap, fresh, lastDisplay, publishedDisplay);
      if (fresh != ready || observed.generation != previous.generation || observed.seq != previous.seq) {

        ready = fresh;
        viewDirty = true;
        note("usb-a2c UCSI shared fresh %u owned %u ready %u gen %u seq %u connector %u connected %u provider %u partner %u "
             "[PianoUsbUcsiSharedA2c]",
             fresh, observed.owned, observed.ready, observed.generation, observed.seq, observed.connector,
             w.ucsi.connected, w.ucsi.provider, w.ucsi.partnerType);
      }
      previous = observed;
    }
    if (viewDirty) {
      const PortView nv = portView(w);
      if (nv.role.role != v.role.role || nv.connected != v.connected || nv.known != v.known)
        note("role: %s: %s%s", roleName(nv.role.role), nv.role.why,
             !rs.enabled && nv.role.role == Role::host ? " (would switch to host: piano-usbhost-handoff=0)" : "");
      v = nv;
      publishPortChange(self, ucsiOn, w, v, rs, lastLine);
    }
    // A diagnostic request is allowed once only after CDC + ssh baseline;
    // it does not claim to have negotiated VBUS or a Type-C host partner.
    bool diagnostic = __atomic_load_n(&gLoanRequest, __ATOMIC_ACQUIRE) == 1;
    if (ready && rs.enabled && dwc3Owns && gArgs.sinkHost && gArgs.uor == 1 && !gLive.active && !sleeping() &&
        v.agree && usbMux(w.panSeen, w.pan.mux) && v.vbus == 0 && w.ucsi.partnerType == kPartnerDfp && w.ucsi.powerMode == kModePd)
      (void)muyu_power_request_dock_host(epoch);
    const bool hostWitness = hostGate(ready, v, gArgs.sinkHost) && v.orientationKnown &&
        panAllowsLoan(w.panSeen, w.pan.mux, v.panO, v.orientation);
    const bool settling = settle.waiting(gLive.active && !gLoan.diagnostic && ready && v.connected &&
        v.role.role == Role::host && (v.vbus == 1 || gArgs.sinkHost) && epoch == gLive.epoch &&
        w.panSeen && usbMux(true, w.pan.mux) && v.ucsiO == gLive.cc && !v.agree, now);
    const ncmlab::NcmMode activeNcm = readDwc3NcmMode();
    // In piano-usb-ncm=1 (forceOn), keep device/NCM mode pinned and refuse/return from host mode.
    const bool ncmForcesDevice = (activeNcm == ncmlab::NcmMode::forceOn);
    SwitchAction a = rs.step((!ncmForcesDevice && (hostWitness || settling)) ? Role::host : Role::device, v.connected, now);
    if (!v.connected && !diagnostic) {
      if (canRetryUnplugReclaim(gLive.reclaimPending, gLive.active, gReturnSafe)) {
        const bool reclaimed = dwc3Ask(pianousb::kAskReclaim, 5000) == pianousb::kHoDevice;
        note("hand-off: controller reclaim retried on unplug: %s", reclaimed ? "device" : "still no role");
        if (reclaimed) {
          gLive.reclaimPending = false;
          gLive.reclaimHoldLogged = false;
          gLoan.phase = LoanPhase::device;
          gTrace.end();
          publishLoan(self, "device after reclaim retry");
        }
      } else if (gLive.reclaimPending && !gLive.active && !gReturnSafe && !gLive.reclaimHoldLogged) {
        gLive.reclaimHoldLogged = true;
        note("hand-off: controller reclaim withheld on unplug: !gReturnSafe (waiting until controller is safe)");
      }
      gLoan.disconnected();
    }
    if (bootArg("piano-usbhost-test-loan", 0)) a = SwitchAction::none;
    if (diagnostic && ready && w.ucsiReady && gLoan.phase == LoanPhase::idle &&
        nowMs() >= __atomic_load_n(&gLoanRequestAt, __ATOMIC_ACQUIRE)) {
      a = SwitchAction::toHost;
    }
    bool deferred = false;
    LoanEnd reason = LoanEnd::none;
    if (gLive.active) {
      if (!gHal.glueClocked()) {
        __atomic_store_n(&sleepBlocked, true, __ATOMIC_RELEASE);
        portWait(seen, now + 100);
        continue;
      }
      uint32_t ports = 0, fsr = 0;
      for (unsigned i = 1; i <= gLive.x.maxPorts; ++i) ports |= gHal.rd(portscAt(gLive.x, i));
      const bool readable = gDwc3 && gDwc3->callPlatformFunction(pianousb::kDomainFsrFunction, false,
          &fsr, nullptr, nullptr, gStandaloneService) == kIOReturnSuccess;
      const bool present = ports & kPortCcs;
      reason = loanFault(gHal.rd(xhciAt(gLive.x).op + kOpUsbSts), ports, readable, fsr & kFsrFaults);
      if (reason == LoanEnd::none && sleeping()) reason = LoanEnd::suspend;
      if (reason == LoanEnd::none && !gLoan.diagnostic && !settling && ready && v.connected && v.role.role == Role::host &&
          (!v.agree || epoch != gLive.epoch || v.orientation != gLive.cc)) reason = LoanEnd::retrain;
      if (reason == LoanEnd::none) reason = gLoan.end(nowMs(), ready, v.connected, hostWitness || settling, present);
      if (reason == LoanEnd::none && !gLoan.diagnostic && trial.expired(nowMs(), present)) {
        gLive.usb2Epoch = epoch;
        reason = LoanEnd::retrain;
      }
      if (reason == LoanEnd::none && a == SwitchAction::toDevice && !gLoan.diagnostic) reason = LoanEnd::release;
      if (loanMustDefer(reason, true) && loanMediaPresent()) {
        deferred = true;
        if (sleeping()) __atomic_store_n(&sleepBlocked, true, __ATOMIC_RELEASE);
        reason = LoanEnd::none;
        a = SwitchAction::none;
      }
      if (reason != LoanEnd::none) {
        gLoanEndReason = loanEndName(reason);
        note("usb-a2b loan END reason %s present %u", gLoanEndReason, present);
        a = SwitchAction::toDevice;
      } else if (gLoan.diagnostic) a = SwitchAction::none;
    }
    if (a == SwitchAction::toHost && !sleeping()) {
      // Retry cleanly when PianoDwc3 is not ready or prior AppleUSBXHCI teardown (up to XNU 15 s) is still draining (erhai cd82b82c).
      if (!dwc3Owns || !sharedDomain(diagnostic) || !appleGone()) {
        rs.defer(nowMs() + 2000);
      } else if (gLoan.begin(nowMs(), gArgs.diagnosticSeconds <= 3600 ? gArgs.diagnosticSeconds * 1000 : 0, diagnostic)) {
        __atomic_store_n(&hostBusy, true, __ATOMIC_SEQ_CST);
        gReturnSafe = true;
        gLive.reclaimHoldLogged = false;
        gLive.epoch = epoch;
        gLive.cc = v.orientation;
        note("usb-a2b loan BEGIN budget-s %u diagnostic %u VBUS-witness %d", diagnostic ? gArgs.diagnosticSeconds : 0, diagnostic, v.vbus);
        __atomic_store_n(&gLoanRequest, 2u, __ATOMIC_RELEASE);
        traceBegin(v.vbus, diagnostic);
        traceStep(trace::kRelease);
        uint32_t st = dwc3Ask(pianousb::kAskRelease, 2000);
        // Not done in time: cancelled. A release the USB thread already took is waited out, and a released controller is lent
        // (or reclaimed below when the start fails), never left parked.
        if (st == pianousb::kHoDevice || st == pianousb::kHoReleasing) st = dwc3Ask(pianousb::kAskCancel, 5000);
        // Device side busy in cold start, wake, or reclaim: retry in 2 s instead of barring host mode until replug (erhai 8cdb78d1).
        const bool dwc3Busy = (st == pianousb::kHoStarting || st == pianousb::kHoReclaiming || st == pianousb::kHoDevice);
        const bool free = pianousb::handoffCoreFree(true, st);
        note("hand-off: release: %s%s", pianousb::handoffStateName(st), dwc3Busy ? " (busy; retry in 2 s)" : "");
        if (dwc3Busy) {
          gLoan.returning();
          gLoan.returned(true, true, true);
          gLoan.disconnected();
          gTrace.end();
          rs.defer(nowMs() + 2000);
        } else {
          gLoanFailure = "none";
          if (!free) loanFailure("gadget-release");
          else traceStep(trace::kReleased);
          muyuadsp::PmicGlinkSnapshot check;
          muyu_power_port_snapshot(&check);
          Sm8750UsbcObservation finalStatus = {};
          observation(&finalStatus, check);
          const bool eligible = !stopping() && !sleeping() && check.epoch == epoch && (diagnostic ||
              (sm8750_usbc_observation_fresh(&finalStatus, nowMs()) && check.ucsiConnected &&
               (!check.ucsiOrientation || check.ucsiOrientation == gLive.cc) &&
               panAllowsLoan(check.panSeen, check.panMux, check.panOrientation, gLive.cc)));
          gNubPowerInputs = {};
          gNubPowerInputs.vbusDirection = diagnostic ? -1 : v.vbus;
          gNubPowerInputs.sinkHost = gArgs.sinkHost;
          gNubPowerInputs.sc8541LimitMa = 1250;
          gNubPowerInputs.pdPartnerSourceMa = (v.vbus == 0) ? 1500 : 0;
          gNubPowerInputs.externalPowerPresent = (v.vbus == 0);
          gNubPowerInputs.diagnostic = diagnostic;
          gNubPower = selectNubPowerProfile(gNubPowerInputs);
          const bool ok = free && eligible && liveUp(gLive);
          if (!ok) {
            gLoan.returning();
            bool reclaimed = st == pianousb::kHoDevice;
            const bool reclaimAllowed = (free && gReturnSafe) || (!free && st == pianousb::kHoUnsafe);
            if (reclaimAllowed)
              reclaimed = dwc3Ask(pianousb::kAskReclaim, 5000) == pianousb::kHoDevice;
            gLive.reclaimPending = !reclaimed && (free || st == pianousb::kHoUnsafe);
            gLive.reclaimHoldLogged = false;
            gLoan.returned(gReturnSafe, gReturnSafe, reclaimed);
            if (gLoan.phase == LoanPhase::device) gTrace.end();
            note("usb-a2b loan FAILED return %s step=%s", gLoan.phase == LoanPhase::device ? "device" : "HELD for boot guard", gLoanFailure);
            publishLoan(self, gLoan.phase == LoanPhase::device ? "device after a failed start" : "held for the boot guard");
          }
          rs.done(a, ok);
          // A PAN/UCSI change or entering sleep during start says nothing about the connection (erhai cd82b82c).
          if ((!eligible || sleeping()) && gLoan.phase == LoanPhase::device && !diagnostic) {
            gLoan.disconnected();
            rs.failedThisConnection = false;
            rs.defer(nowMs() + (sleeping() ? 2000 : 250));
          }
        }
      } else {
        rs.done(a, false);
      }
    } else if (a == SwitchAction::toDevice && gLoan.returning()) {
      const bool stopped = liveDown(gLive);
      // Only ask PianoDwc3 to reclaim once appleDown+hostEnd confirmed xHCI halted/reset (gReturnSafe);
      // appleGone() gates the next host session (erhai 335dc45b).
      const bool safeToReturn = stopped && gReturnSafe;
      const bool reclaimed = safeToReturn && dwc3Ask(pianousb::kAskReclaim, 5000) == pianousb::kHoDevice;
      gLive.reclaimPending = !reclaimed;
      gLive.reclaimHoldLogged = false;
      gLoan.returned(safeToReturn, safeToReturn, reclaimed);
      if (reclaimed) gTrace.end();
      rs.done(a, reclaimed);
      const bool retry = reclaimed && (reason == LoanEnd::retrain || reason == LoanEnd::suspend);
      if (retry) { gLoan.disconnected(); rs.wantedSince = nowMs(); }
      rs.failedThisConnection = !retry && (loanEndBars(reason) || !reclaimed);
      note("usb-a2b loan RETURN %s domain-pinned %u", reclaimed ? "device" : "FAILED held for boot guard", sharedDomain(false));
      publishLoan(self, reclaimed ? "device" : "held for the boot guard");
    }
    if (!gLive.active && gLoan.phase != LoanPhase::held) __atomic_store_n(&hostBusy, false, __ATOMIC_SEQ_CST);
    if (gLive.active && nowMs() >= gLive.nextPoll) {
      livePoll(gLive);
      gLive.nextPoll = nowMs() + gArgs.period;
    }
    const bool fast = gLive.active && nowMs() < gTraceFastUntil && (gTrace.step & trace::kStepMask) < trace::kDevice;
    if (fast) traceSample(gLive.x);
    // Sleep until woken or the next deadline (none: no timer at all).
    uint64_t deadline = 0;
    const auto earliest = [&deadline](uint64_t t) { if (t && (!deadline || t < deadline)) deadline = t; };
    earliest(rs.deadline());
    if (settling) earliest(settle.deadline);
    if (ucsiOn && !ucsiWakeOk) earliest(nowMs() + 250);
    if (gLive.active) {
      earliest(gLive.nextPoll);
      if (!deferred && !gLoan.diagnostic) earliest(trial.until);
      if (!deferred) earliest(gLoan.deadline);
    }
    if (fast) earliest(nowMs() + 20);
    if (diagnostic && gLoan.phase == LoanPhase::idle) {
      const uint64_t at = __atomic_load_n(&gLoanRequestAt, __ATOMIC_ACQUIRE);
      earliest(at > nowMs() ? at : nowMs() + 2000);
    }
    portWait(seen, deadline);
  }
}

}  // namespace

// ------------------------------------------------------------------------------------------------------------ the service
class PianoUsbHost : public IOService {
  OSDeclareDefaultStructors(PianoUsbHost)
  void run();
  static void thread(void *self, wait_result_t);
  bool displayPortRegistered = false;

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  IOReturn setProperties(OSObject *properties) override;
  void stop(IOService *provider) override
  {
    if (displayPortRegistered) {
      sysctl_unregister_oid(&gDisplayPortOid);
      displayPortRegistered = false;
    }
    __atomic_store_n(&gStandaloneStop, 1u, __ATOMIC_RELEASE);
    gStandaloneWake.kick();
    gPortWake.kick();
    if (hostNotifier) { hostNotifier->remove(); hostNotifier = nullptr; }
    if (gArgs.level >= 3) PMstop();
    muyu_power_bind_host(nullptr);
    IOService::stop(provider);
  }
  IOReturn setPowerState(unsigned long state, IOService *) override
  {
    if (state == sm8750power::kOn) { sleepRequest(false); return sm8750power::kAckNow; }
    sleepRequest(true);
    for (unsigned i = 0; i < 80 && __atomic_load_n(&hostBusy, __ATOMIC_SEQ_CST) &&
         !__atomic_load_n(&sleepBlocked, __ATOMIC_ACQUIRE); ++i) IOSleep(10);
    if (__atomic_load_n(&hostBusy, __ATOMIC_SEQ_CST) || __atomic_load_n(&sleepBlocked, __ATOMIC_ACQUIRE)) {
      const IOReturn cancelRet = sm8750power::cancelSystemSleep("PianoUsbHost", "media or controller still active");
      if (pianousb::sleepCancelResetsFlag(cancelRet == kIOReturnSuccess, cancelRet == kIOReturnNotReady)) sleepRequest(false);
    }
    return sm8750power::kAckNow;
  }
  IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2, void *param3,
                                void *param4) override;
};

OSDefineMetaClassAndStructors(PianoUsbHost, IOService)

// The platform's halt/restart and panic actions (IOPlatformActions.cpp; the property's number is the priority): an orderly halt or
// restart, or a panic, during a loan is marked in the trace before the reset, so the next boot tells them from a reset of its own.
// macOS runs the halt/restart actions at the shutdown's paging-off stage and again at the restart (IOPMrootDomain.cpp,
// handlePlatformHaltRestart); the panic actions only from the panic flow (IOPlatformExpert.cpp, PEHaltRestartInternal's panic
// types), and a restart that a panic began skips the halt actions, so both bits set is a panic after an orderly restart began.
IOReturn PianoUsbHost::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                            void *param3, void *param4)
{
  if (functionName && functionName->isEqualTo(kPanicAction)) {
    __atomic_store_n(&gStandaloneStop, 2u, __ATOMIC_RELEASE);
    __atomic_store_n(&gTrace.write.panicking, true, __ATOMIC_RELEASE);
    gTrace.mark(trace::kPanicked);
    return kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo(kHaltRestartAction)) {
    __atomic_store_n(&gStandaloneStop, 1u, __ATOMIC_RELEASE);
    gStandaloneWake.kick();
    gPortWake.kick();
    standaloneQuiesceXhci("halt-restart", false);
    standaloneRestoreHardware("halt-restart", false);
    gTrace.mark(trace::kHalted);
    return kIOReturnSuccess;
  }
  return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

IOService *PianoUsbHost::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if ((!gArgs.level && !gArgs.power) || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

IOReturn PianoUsbHost::setProperties(OSObject *properties)
{
  return muyu_power_properties(OSDynamicCast(OSDictionary, properties));
}

bool PianoUsbHost::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  if (!gPageLock && !(gPageLock = IOLockAlloc())) return false;
  if (!gArgs.level && gArgs.power > 0) {
    // Keep the legacy power properties without starting a USB worker.
    gStandaloneService = this;
    muyu_power_bind_host(this);
    if (gArgs.power > 0) setProperty("muyu-power", gArgs.power, 32);
    setProperty(kPanicAction, 1000, 32);
    setProperty(kHaltRestartAction, 1000, 32);
    registerService();
    return true;
  }
  note("start: piano-usbhost=%u delay=%u xhci=%u qmp=%u spmi=%u watch=%u period=%u (DWC3 %#llx, QMP %#llx)",
       gArgs.level, gArgs.delay, gArgs.xhci, gArgs.qmp, gArgs.spmi, gArgs.watch, gArgs.period, (unsigned long long)kXhci,
       (unsigned long long)kQmp);
  const uint32_t asked = gArgs.level;
  gArgs.level = runLevel(asked);
  if (gArgs.level != asked)
    note("piano-usbhost=%u: levels 1 to 6 exist; running 2", asked);
  const uint32_t usb = bootArg("piano-usb", 2);
  const bool powerWaitsForHost = asked >= 5 && asked <= 6 && usb < 2;
  if (gArgs.level >= 5 && usb >= 2) {
    note("Standalone host mode refused while PianoDwc3 owns the controller");
    gArgs.level = 1;
  }
  // Levels 3/4: the port manager. Only PianoDwc3 can loan its pinned S1.
  if ((gArgs.level == 3 || gArgs.level == 4) && gArgs.handoff && usb >= 2 && !bootArg("piano-usb-handoff", 0)) {
    note("piano-usbhost-handoff=%u refused: PianoDwc3 owns the controller (piano-usb=%u) without piano-usb-handoff=1: the decision only",
         gArgs.handoff, usb);
    gArgs.handoff = 0;
  }
  if (gArgs.level == 3 || gArgs.level == 4) {
    note("level %u: MuyuPower owns UCSI; handoff %u", gArgs.level, gArgs.handoff);
    if (gArgs.handoff && usb >= 2) {
      note("usb-a2b shared domain: PianoDwc3 is the sole initializer; borrower waits for ready");
      if (gArgs.smmu != 2) { note("usb-a2b loan refused: requires shared S1"); gArgs.handoff = 0; }
      // SPI 133: the nub takes it at Apple's first registration unless PianoDwc3 has it (piano-usb-irq=1), then it polls.
    } else if (gArgs.handoff) {
      note("role handoff requires PianoDwc3 and its shared domain");
      gArgs.handoff = 0;
    }
  } else if (gArgs.level <= 2) {
    note("level %u: loads only, nothing written (the SPMI observer's read command is the only store)", gArgs.level);
  } else {
    note("level %u: %s; back=%u csr=%u utmi=%u reset=%u smmu=%u slots=%u%s", gArgs.level,
         gArgs.level == 5 ? "host mode with our own xHCI probe (writes the core, its glue and the xHCI; polled)"
                          : gArgs.a2 ? "host mode with our PianoXhciHost on PianoUsbHostNub (path A2: three overrides of the "
                                       "collection's AppleUSBXHCI)"
                                     : "host mode with Apple's AppleUSBXHCI on PianoUsbHostNub (path A1: no subclass)",
         gArgs.back, gArgs.csr, gArgs.utmi, gArgs.reset, gArgs.smmu, gArgs.slots, gArgs.level == 6 ? "" : "");
    if (gArgs.level == 6) {
      note("level 6: attach=%u irq=%u probe=%u a2=%u repeater=%u qmp_mux=%u adsp=%u diag=%u (%s)", gArgs.attach, gArgs.irq,
           gArgs.probe, gArgs.a2, gArgs.repeater, gArgs.qmpMux, gArgs.adsp, gArgs.diag,
           gArgs.a2 ? "our own subclass: slot 292 power on, slot 419 read64 low-high, slot 421 write64 high-low"
                    : "Apple's class itself, whose 64-bit write reaches a 4-byte helper in this collection");
    }
    if (gArgs.smmu) {
      stage(9, gArgs.smmu == 2 ? "SMMU: stream 0x40 through an identity-mapped write-back context bank"
                               : "SMMU: stream 0x40 through a bypass bank");
      if (!smmuSetup(gArgs.smmu)) {
        stage(-9, "SMMU: no route for stream 0x40: host mode not tried (piano-usbhost-smmu=0 leaves the SMMU as the firmware left it)");
        gArgs.level = 1;
      }
    } else {
      note("smmu: stream %#x left as the firmware left it (piano-usbhost-smmu=0)", pianohw::kUsbStream);
    }
  }
  gStandaloneService = this;
  muyu_power_bind_host(this);
  if (powerWaitsForHost && gArgs.level < 5) muyu_power_host_ready();
  if (gArgs.power > 0) setProperty("muyu-power", gArgs.power, 32);
  if (gArgs.smmu == 2 && !gDram.count) smmudram::collectXnu(gDram);
  setProperty("piano-usbhost", gArgs.level, 32);
  if (gArgs.level >= 3) {
    if (sm8750power::join(this) != kIOReturnSuccess) {
      PMstop();
      muyu_power_bind_host(nullptr);
      gStandaloneService = nullptr;
      if (powerWaitsForHost) muyu_power_host_ready();
      if (gPageLock) { IOLockFree(gPageLock); gPageLock = nullptr; }
      return false;
    }
    hostNotifier = registerPrioritySleepWakeInterest(hostNotice, this, nullptr);
    setProperty(kPanicAction, 1000, 32);
    setProperty(kHaltRestartAction, 1000, 32);
    registerService();   // installs the two actions; the status item finds the published trace by matching
  }
  thread_t t = nullptr;
  retain();
  if (kernel_thread_start(&PianoUsbHost::thread, this, &t) != KERN_SUCCESS) {
    release();
    stage(-1, "no thread");
    if (powerWaitsForHost) muyu_power_host_ready();
    if (gPageLock) { IOLockFree(gPageLock); gPageLock = nullptr; }
    return false;
  }
  if (bootArg("muyu-dp-observe", 0) == 1u) {
    registerDisplayPortSysctl();
    displayPortRegistered = true;
  }
  thread_deallocate(t);
  return true;
}

void PianoUsbHost::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-usbhost");
  auto *host = static_cast<PianoUsbHost *>(self);
  host->run();
  host->release();
}

void PianoUsbHost::run()
{
  if (gArgs.delay) {
    note("waiting %u s", gArgs.delay);
    for (uint32_t s = 0; s < gArgs.delay && !standaloneStopRequested(); ++s) standaloneSleep(1000u);
    if (standaloneStopRequested()) return;
  }
  if (gArgs.level == 3 || gArgs.level == 4) traceBoot(this);
  stage(1, "Type-C: the PMIC's Type-C block and the eUSB2 repeater over SPMI (read only)");
  if (gArgs.spmi) gSpmi.up = spmiUp();
  else note("spmi: skipped (piano-usbhost-spmi=0%s)", bootArg("piano-power", 0) ? ", the default with piano-power set" : "");
  Typec t = readTypec();
  TypecView v = decodeTypec(t);
  reportTypec(t, v);
  reportRepeater();

  note("SBU mux: %s at i2c%u address %#x", erhaiusb::muxName, erhaiusb::muxBus, erhaiusb::muxAddress);

  stage(3, "GCC: the USB power domains and clocks (read only)");
  Clocks c = surveyClocks(load);
  reportClocks(c);

  stage(4, "DWC3: role, PHY and glue words; xHCI capability words (only if powered and clocked)");
  Core k = surveyCore(c, load);
  reportCore(k);
  const Xhci x = surveyXhci(c, k, gArgs.xhci, load);
  reportXhci(x);

  stage(5, "QMP combo PHY: the Type-C mux and PCS words (only if powered and clocked)");
  Qmp q = surveyQmp(c, gArgs.qmp != 0, load);
  reportQmp(q, c);

  const Orientation o = orientation(v, q);
  note("orientation: PMIC %s, PHY %s: %s", orientationName(o.pmic), orientationName(o.qmp),
       !o.known ? "no cable (nothing to compare)" : o.agree ? "the witnesses agree" : "the witnesses DISAGREE");
  RoleInput in;
  in.typecValid = t.ok;
  in.typec = v;
  const RoleDecision r = decideRole(in);
  note("role: the policy would choose %s: %s (%s)", roleName(r.role), r.why,
       gArgs.level >= 5 ? "levels 5 and 6 take the host role whatever the cable says" : "level 1 changes nothing");
  char line[360];
  summary(v, t.ok, c, k, q, r, line, sizeof line);
  setProperty("piano-usbhost-survey", line);
  note("summary: %s", line);
  if (gArgs.level == 2 && gArgs.watch) {
    // Save the initial summary before reusing `line` for SPMI lock / host output.
  }
  {   // the SPMI lock every kext shares (Sm8750Spmi.h): this kext's transactions and waits, and every kext's
    char saved[240];
    if (gArgs.level == 2 && gArgs.watch) strlcpy(saved, line, sizeof saved);
    sm8750spmi::format(line, sizeof line);
    note("%s", line);
    if (gArgs.level == 2 && gArgs.watch) strlcpy(line, saved, sizeof line);
  }

  if (gArgs.level == 5 || gArgs.level == 6) {
    __atomic_store_n(&hostBusy, true, __ATOMIC_SEQ_CST);
    hostSession(line, 200);
    __atomic_store_n(&hostBusy, standaloneHeld, __ATOMIC_SEQ_CST);
    setProperty("piano-usbhost-host", line);
    note("host summary: %s", line);
  }
  if (gArgs.level == 3 || gArgs.level == 4) {
    // liveUp/liveDown and Apple polling still need the SPMI observer.
    if (!gArgs.handoff) {
      gSpmi.up = false;
      unmapRegion(gCore);
      unmapRegion(gCnfg);
      unmapRegion(gObsv);
    }

    portManager(this);    // the rest of the boot (returns only when the relay refused us)
  }

  if (gArgs.level == 2 && gArgs.watch) {
    stage(6, "watch: the port, the orientation line, the core's role and the PHY's mux, re-read (read only)");
    const uint64_t start = nowMs(), end = start + uint64_t(gArgs.watch) * 1000;
    unsigned changes = 0, samples = 0;
    char last[240];
    strlcpy(last, line, sizeof last);
    while (nowMs() < end) {
      IOSleep(gArgs.period);
      t = readTypec();
      v = decodeTypec(t);
      c = surveyClocks(load);
      k = surveyCore(c, load);
      q = surveyQmp(c, gArgs.qmp != 0, load);
      in.typecValid = t.ok;
      in.typec = v;
      summary(v, t.ok, c, k, q, decideRole(in), line, sizeof line);
      ++samples;
      if (strcmp(line, last) != 0) {
        ++changes;
        const uint64_t at = nowMs() - start;
        note("change +%llu.%01llu s: %s", (unsigned long long)(at / 1000), (unsigned long long)(at % 1000 / 100), line);
        if (t.ok) note("change: Type-C snk %02x src %02x misc %02x sm_status %02x mode %02x", t.snk, t.src, t.misc, t.smStatus, t.mode);
        strlcpy(last, line, sizeof last);
      }
    }
    note("watch done: %u samples, %u changes in %u s", samples, changes, gArgs.watch);
  }
  stage(7, "done");
  note("done: %llu MMIO loads, %llu MMIO stores; %u pages mapped, %u map failures", (unsigned long long)gLoads, (unsigned long long)gStores,
       gPageCount, gMapFailures);
  if (!standaloneStopRequested() && !standaloneHeld) {
    unmapAll();
    unmapRegion(gRepChnl);
    unmapRegion(gCore);
    unmapRegion(gCnfg);
    unmapRegion(gObsv);
  }
}
