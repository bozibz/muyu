// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Sm8750Bluetooth: the WCN7850's Bluetooth side on muyu (SM8635 cliffs: QUP1 SE2 "hsuart0" at 0x888000, SPI 584 / INTID 616, as a
// 4-wire UART to the chip, BT_EN on TLMM gpio156, the PMU's six rails shared with PianoWifi) for macOS 27, native at EL1. Facts
// and their sources: BtHw.h.
//   sm8750-bt=1  a read-only survey, logged as "Sm8750Bluetooth: ..." lines: the QUP1 vote word, the five branch clocks of the wrapper
//               and SE2, the SE2 clock source (RCG and its DFS levels), the UART's four pins and the PMU's WLAN_EN / SW_CTRL, the
//               wrapper's version and SE2's registers (only when all five branches run; never its FIFO windows), the SMMU entries
//               of the wrapper's stream 0x423, BT_EN's TLMM/SPMI state; then a summary and a verdict. A codec self check (no hardware)
//               shows the protocol code is in the kext. Nothing is written: every MMIO access is a load (GeniUart.h has no store); the
//               only store is the observer channel's read command.
//   sm8750-bt=2  power (BtBringup.h powerOn): the PMU lock, the six PMU rails through the helper shared with PianoWifi
//               (PianoWcnRails.h: voted over RPMh by whichever radio comes first, reference-counted), BT_EN (TLMM gpio156 with eGPIO
//               bit 12 handling) to the DT's state and high, the PMU's power-up time, SW_CTRL.
//   sm8750-bt=3  the UART (uartUp): the QUP1 votes under the shared GCC vote lock, SE2's protocol and FIFOs, its clock source (a DFS
//               level, or the RCG at 0x1e280 programmed for 115200 x 16), the engine at 115200 8N1 with RTS/CTS, polled FIFO, the
//               internal loopback self test, then gpio40..43 to qup1_se2.
//   sm8750-bt=4  the controller (controllerUp, QcaCodec.h): HCI_Reset, the QCA version, the WCN7850 frame and 3.2 Mbit/s, the rampatch
//               hmtbtfw20.tlv and the NVM hmtnv20.bin read at run time from the tablet's own bluetooth_a (never from this repository),
//               SoC logging off, HCI_Reset, the build label, the unit's address from the locally built ADT (private, never logged),
//               HCI_Reset again, Read Local Version. The controller then idles; no host stack yet.
// Levels are cumulative; the first failure leaves everything safe (BtBringup.h safeOff: the engine stopped, the pins inputs with
// pull-downs, BT_EN low, this driver's clock votes withdrawn, the rails put). Below sm8750-bt=2 the radio is never powered. From level
// 2 the driver joins the power tree (package/include/Sm8750PowerContract.h): system sleep takes the radio down the same way and the
// wake brings it back to the same level.
// Other arguments: sm8750-bt-delay=S (default 5 s when piano-wifi>=2, 2 s otherwise at level>=2), sm8750-bt-se=0, sm8750-bt-smmu=0,
// sm8750-bt-hwcg=1, sm8750-bt-spmi=0|1 (levels 2 and up read BT_EN regardless), sm8750-bt-baud=B (default 3200000),
// sm8750-bt-peri=0|1, sm8750-bt-ibs=0|1 (Tag 27 SIBS + runtime IBS), sm8750-bt-reset0=0, sm8750-bt-loop=0, sm8750-bt-addr=0|1,
// sm8750-bt-stop=N, sm8750-bt-sco-mode=1|0 (1 hardware mSBC<->PCM, 0 transparent), sm8750-bt-synth-le-ready=1|0.
// Level 5: sm8750-bt-lemask=1 ORs LE Data Length Change and LE PHY Update Complete into the host's LE Set Event Mask
// (bluetoothd's type-zero mask lacks both, and its LE link-ready state machine waits for them); machdep.sm8750_bt_lemask updates it.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSData.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#if __has_include(<new>)
#include <new>
#else
// The kernel has no <new>: XNU's own forward declaration (libkern/c++/safe_allocation.h).
void *operator new(size_t, void *) noexcept;
#endif
#include <Sm8750PowerContract.h>
#define PIANO_WCN_RAILS_KERNEL
#include <PianoWcnRails.h>
#include "BtBringup.h"
#include "Address.h"
#include "qbt_transport.h"
#include <sys/errno.h>
#include "BtFirmware.h"
#include "BtRpmh.h"
#include "ErhaiBtHciShim.h"
#include "ErhaiBtUartIrq.h"
#include "GeniUart.h"
#include "HciH4.h"
#include "QcaCodec.h"
#include "SpmiObserver.h"

using namespace sm8750bt;
using sm8750power::Window;

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
volatile int32_t sm8750_bt_stage = 0;
bool qbt_bt_trace_enabled = false;
bool qbt_bt_wait_baseline = false;
volatile uint32_t qbt_bt_lemask = 1;
volatile uint32_t qbt_bt_coex_clamp = 1;
volatile uint32_t qbt_bt_le_dedup = 1;

uint64_t qbt_bt_uptime_ms(void)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}
}

namespace {

struct Args {
  uint32_t level, delay, se, smmu, hwcg, spmi;
  uint32_t baud, peri, patchCfg, ibs, reset0, loop, release, blind, addr, stop, scoMode, synthLeReady, sleepOff;
  bool spmiDefaulted, delayDefaulted;
};
Args gArgs;

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}

void readArgs()
{
  gArgs.level = bootArg("sm8750-bt", 5);
  uint32_t v = 0;
  gArgs.delayDefaulted = !PE_parse_boot_argn("sm8750-bt-delay", &v, sizeof v);
  const bool wifiActive = bootArg("piano-wifi", 8) >= 2;
  gArgs.delay = gArgs.delayDefaulted ? (gArgs.level >= 2 ? (wifiActive ? 5u : 2u) : 0u) : v;
  if (gArgs.delay > 600) gArgs.delay = 600;
  gArgs.se = bootArg("sm8750-bt-se", 1);
  gArgs.smmu = bootArg("sm8750-bt-smmu", 1);
  gArgs.hwcg = bootArg("sm8750-bt-hwcg", 0);
  const bool wifiReadsBtEn = bootArg("piano-wifi-spmi", 0) != 0 || wifiActive;
  gArgs.spmiDefaulted = !PE_parse_boot_argn("sm8750-bt-spmi", &v, sizeof v);
  gArgs.spmi = gArgs.spmiDefaulted ? (wifiReadsBtEn && gArgs.level < 2 ? 0 : 1) : v;
  uint32_t baudVal = kOperBaud;
  const bool baudSet = PE_parse_boot_argn("sm8750-bt-baud", &baudVal, sizeof baudVal);
  gArgs.baud = baudSet && baudCode(baudVal) >= 0 && baudCode(baudVal) <= kBaudCodeMax ? baudVal : kOperBaud;
  gArgs.peri = bootArg("sm8750-bt-peri", 0);
  gArgs.patchCfg = bootArg("sm8750-bt-patchcfg", 1);
  uint32_t ibsVal = 0;
  const bool ibsSet = PE_parse_boot_argn("sm8750-bt-ibs", &ibsVal, sizeof ibsVal);
  gArgs.ibs = ibsSet ? ibsVal : 0;
  gArgs.reset0 = bootArg("sm8750-bt-reset0", 1);
  gArgs.loop = bootArg("sm8750-bt-loop", 1);
  gArgs.release = 0; // APPS DRV-2 shares rail votes with consumers outside WCN PMU.
  gArgs.blind = 0;   // Shared rail changes require a valid PMIC reading.
  uint32_t addrVal = 1;
  const bool addrSet = PE_parse_boot_argn("sm8750-bt-addr", &addrVal, sizeof addrVal);
  gArgs.addr = addrSet ? addrVal : 1;
  gArgs.stop = bootArg("sm8750-bt-stop", 0);
  gArgs.scoMode = bootArg("sm8750-bt-sco-mode", 1) ? 1u : 0u;
  gArgs.synthLeReady = bootArg("sm8750-bt-synth-le-ready", 1) ? 1u : 0u;
  gArgs.sleepOff = bootArg("sm8750-bt-sleep-off", 1) ? 1u : 0u;
  if (gArgs.level == 5) {
    // /dev/cu.BLTH presents an initialized H4 stream; runtime Qualcomm IBS bytes are
    // handled and stripped before forwarding frames to the POSIX TTY client.
    if (!baudSet) gArgs.baud = kOperBaud;
    if (!ibsSet) gArgs.ibs = 0;
    if (!addrSet) gArgs.addr = 1;
  }
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[erhai_log::kFormatBufSize];
  va_list ap;
  va_start(ap, fmt);
  const int n = vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  if (n < 0) line[0] = '\0';
  if (qbt_bt_trace_enabled) {
    const size_t used = strlen(line);
    if (used + 1 < sizeof line)
      snprintf(line + used, sizeof line - used, " [uptime_ms=%llu]", qbt_bt_uptime_ms());
  }
  erhai_log::logLine("Sm8750Bluetooth: ", line);
}

void stage(int32_t value, const char *what)
{
  sm8750_bt_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

// Explicit ldr/str, as the other piano kexts.
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

bool hwCancelled(void *);
void watchdogTrace(void *, wait_result_t)
{
  // Same fixed read-only SMCCC STATUS as the kernel's watchdog setup.
  // Firmware returns elapsed milliseconds since its last pet in a2 on success.
  for (unsigned seq = 1; seq <= 900 && !hwCancelled(nullptr); ++seq) {
    const uint64_t start = qbt_bt_uptime_ms();
    register uint64_t a0 __asm__("x0") = 0x86000006;
    register uint64_t a1 __asm__("x1") = 0;
    register uint64_t a2 __asm__("x2") = 0;
    register uint64_t a3 __asm__("x3") = 0;
    __asm__ volatile("smc #0" : "+r"(a0), "+r"(a1), "+r"(a2), "+r"(a3) : :
                     "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    const uint64_t r0 = a0, r1 = a1, r2 = a2, r3 = a3;
    const uint64_t end = qbt_bt_uptime_ms();
    if (!r0 && r2 <= end) {
      note("bt-reset-watchdog-v1: seq=%u sampled_ms=%llu call_ms=%llu a0=%llx a1=%llx a2=%llx a3=%llx age_ms=%llu last_pet_est_ms=%llu",
           seq, end, end - start, r0, r1, r2, r3, r2, end - r2);
    } else {
      note("bt-reset-watchdog-v1: seq=%u sampled_ms=%llu call_ms=%llu a0=%llx a1=%llx a2=%llx a3=%llx "
           "age_ms=unknown last_pet_est_ms=unknown",
           seq, end, end - start, r0, r1, r2, r3);
    }
    IOSleep(1000);
  }
}

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
// Level 1: GeniUart.h decides which addresses are loaded (host-tested); a page is mapped the first time one of its words is loaded.
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 32;
Page gPages[kMaxPages];
unsigned gPageCount, gMapFailures;
uint64_t gLoads;

uintptr_t pageVa(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].pa == base) return gPages[i].va;
  if (gPageCount == kMaxPages) return 0;
  IODeviceMemory *m = IODeviceMemory::withRange(base, 0x1000);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return 0;
  gPages[gPageCount] = {base, map, uintptr_t(map->getVirtualAddress())};
  return gPages[gPageCount++].va;
}

uint32_t load(uint64_t pa)
{
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return 0xffffffffu;
  }
  ++gLoads;
  return rd32(va + uintptr_t(pa & 0xfff));
}

void unmapAll()
{
  for (unsigned i = 0; i < gPageCount; ++i) gPages[i].map->release();
  gPageCount = 0;
}

// ------------------------------------------------------------------------------------------------------------------- SPMI
// The observer channel (reads, SpmiObserver.h) for level 1 and the rails; BT_EN's owner channel (writes) from level 2, mapped only for
// an APID owned by EE 0 and used only for BT_EN's five registers.
struct Region {
  IOMemoryMap *map;
  uintptr_t va;
};
Region gCore, gCnfg, gObsv;
unsigned gSpmiReads;

bool mapRegion(Region &r, uint64_t pa, uint64_t bytes)
{
  if (r.va) return true;
  const uint64_t base = pa & ~0xfffull, length = ((pa + bytes + 0xfff) & ~0xfffull) - base;
  IODeviceMemory *m = IODeviceMemory::withRange(base, length);
  r.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  r.va = r.map ? uintptr_t(r.map->getVirtualAddress()) + uintptr_t(pa - base) : 0;
  return r.va != 0;
}
void unmapRegion(Region &r)
{
  if (r.map) r.map->release();
  r = {};
}

uintptr_t windowBase(Window w) { return w == Window::core ? gCore.va : w == Window::cnfg ? gCnfg.va : gObsv.va; }
uint32_t ioRd(void *, Window w, uint32_t offset) { return rd32(windowBase(w) + offset); }
// The observer channel's command word: the read request itself (SpmiObserver.h). No PMIC register is written this way.
void ioWr(void *, Window w, uint32_t offset, uint32_t value)
{
  ++gSpmiReads;
  wr32(windowBase(w) + offset, value);
}
void ioDelay(void *, unsigned us) { IODelay(us); }
const sm8750power::Io gIo = {nullptr, ioRd, ioWr, ioDelay};
sm8750power::Arbiter gArbiter;

bool mapSpmi()
{
  using namespace sm8750power;
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes))
    return false;
  if (!gArbiter.v7) gArbiter = spmiArbiter(gIo);
  return gArbiter.v7;
}

// ------------------------------------------------------------------------------------------------------------- the report
const char *onOff(bool on) { return on ? "on" : "off"; }

void reportClocks(const Clocks &c)
{
  note("GCC QUP1 vote 0x52010 %08x: core %u s-ahb %u m-ahb %u core2x %u s2 %u", c.vote, (c.vote & kVoteCore) != 0,
       (c.vote & kVoteSAhb) != 0, (c.vote & kVoteMAhb) != 0, (c.vote & kVoteCore2x) != 0, (c.vote & kVoteS6) != 0);
  note("GCC branches: m-ahb %08x (%s) s-ahb %08x (%s) core %08x (%s) core2x %08x (%s) s2 %08x (%s): SE2 %s", c.cbcr[kBrMAhb],
       onOff(c.on[kBrMAhb]), c.cbcr[kBrSAhb], onOff(c.on[kBrSAhb]), c.cbcr[kBrCore], onOff(c.on[kBrCore]), c.cbcr[kBrCore2x],
       onOff(c.on[kBrCore2x]), c.cbcr[kBrS6], onOff(c.on[kBrS6]),
       c.seOn ? "clocked (its registers are read)" : "NOT clocked (its registers are not read)");
  note("GCC s2 rcg cmd %08x (%s) cfg %08x m %08x n %08x d %08x: source %u, %u Hz", c.rcgCmd, (c.rcgCmd >> 31) ? "root off" : "root on",
       c.rcgCfg, c.rcgM, c.rcgN, c.rcgD, (c.rcgCfg >> 8) & 7u, c.rcgHz);
  if (!c.dfs) {
    note("GCC s2 DFS off (cmd_dfsr %08x): the clock select chooses from the RCG table (7.3728 .. 120 MHz)", c.dfsCmd);
    return;
  }
  note("GCC s2 DFS on, level %u: %u %u %u %u %u %u %u %u Hz", c.dfsLevel, c.dfsHz[0], c.dfsHz[1], c.dfsHz[2], c.dfsHz[3], c.dfsHz[4],
       c.dfsHz[5], c.dfsHz[6], c.dfsHz[7]);
}

void reportPins(const Pins &p)
{
  for (unsigned i = 0; i < kPinCount; ++i) {
    const PinDecode d = decodePin(p.pin[i].cfg, p.pin[i].io);
    note("pin gpio%u %s: cfg %08x io %08x: function %u pull %s %u mA output %s, in %u out %u%s", kPins[i].gpio, kPins[i].name,
         p.pin[i].cfg, p.pin[i].io, d.function, pullName(d.pull), d.driveMa, d.outputEnable ? "enabled" : "disabled", d.in, d.out,
         pinAsDt(kPins[i], d) ? " (as the DT's state)" : " (not the DT's state)");
  }
}

void reportSe(const Se &s, const Clocks &c)
{
  if (!s.read) {
    note("SE2: not read (%s)", !gArgs.se ? "sm8750-bt-se=0" : c.seOn ? "?" : "its clocks are off: level 3 votes them first");
    return;
  }
  const FwRevision fw = decodeFwRevision(s.fwRevision);
  const Fifo tx = decodeFifo(s.hwParam0, s.qupVersion), rx = decodeFifo(s.hwParam1, s.qupVersion);
  note("QUP1 version %08x (%u.%u); SE2 firmware revision %08x: protocol %u (%s) version %u; FIFO interface %s; DMA mode %s",
       s.qupVersion, qupMajor(s.qupVersion), qupMinor(s.qupVersion), s.fwRevision, fw.protocol, protocolName(fw.protocol), fw.version,
       (s.ifDisable & kFifoIfDisable) ? "DISABLED (GSI only)" : "on", (s.dmaMode & kDmaModeOn) ? "SE DMA" : "FIFO");
  note("SE2 FIFOs: tx %u x %u bits, rx %u x %u bits; tx status %08x rx status %08x (%u bytes waiting); watermarks tx %u rx %u rfr %u",
       tx.depth, tx.widthBits, rx.depth, rx.widthBits, s.txFifoStatus, s.rxFifoStatus, rxBytes(decodeRxStatus(s.rxFifoStatus)), s.txWm,
       s.rxWm, s.rxRfrWm);
  const SerClk k = decodeSerClk(s.mClk);
  uint32_t levels[16];
  const unsigned n = clockLevels(c, levels, 16);
  const uint32_t src = (s.clkSel & 7u) < n ? levels[s.clkSel & 7u] : 0;
  note("SE2 clock: m %08x s %08x (%s, divider %u), select %u (%u Hz): %u baud at %u samples a bit", s.mClk, s.sClk,
       k.enabled ? "enabled" : "disabled", k.divider, s.clkSel & 7u, src, seBaud(s, src), sampling(s.qupVersion));
  note("SE2 UART: tx trans %08x (parity %s, CTS %s) rx trans %08x word %u/%u stop %u parity %08x/%08x stale %u loopback %08x "
       "io macro %08x manual rfr %08x (%s)",
       s.txTrans, (s.txTrans & kUartTxParityEn) ? "on" : "off", (s.txTrans & kUartCtsMask) ? "ignored" : "honoured", s.rxTrans,
       s.txWordLen, s.rxWordLen, s.txStopBits, s.txParity, s.rxParity, s.rxStale, s.loopback, s.ioMacro, s.manualRfr,
       (s.manualRfr & kRfrManual) ? ((s.manualRfr & kRfrNotReady) ? "RFR held not ready" : "RFR held ready") : "RFR by the engine");
  note("SE2 state: status %08x (main %s, secondary %s) m cmd %08x irq %08x/%08x, s cmd %08x irq %08x/%08x, ios %08x (rx line %u, "
       "cts %s), se irq en %08x, gsi %08x, dma tx %08x rx %08x (rx len %u), cgc %08x output %08x force %08x",
       s.status, (s.status & kMCmdActive) ? "busy" : "idle", (s.status & kSCmdActive) ? "busy" : "idle", s.mCmd0, s.mIrqStatus,
       s.mIrqEn, s.sCmd0, s.sIrqStatus, s.sIrqEn, s.ios, (s.ios & kIosRx) != 0, (s.ios & kIosCts) ? "high (deasserted)" : "low (asserted)",
       s.seIrqEn, s.gsiEventEn, s.dmaTxIrq, s.dmaRxIrq, s.dmaRxLenIn, s.cgc, s.outputCtrl, s.forceDefault);
}

void reportSmmu(const SmmuStream &m)
{
  if (m.error) {
    note("SMMU: %s (idr0 %08x idr1 %08x)", m.error, m.idr0, m.idr1);
    return;
  }
  note("SMMU idr0 %08x idr1 %08x: %u stream-match groups, %u banks, %u pages", m.idr0, m.idr1, m.groups, m.banks, m.pages);
  if (!m.count) {
    note("SMMU stream 0x%03x: no stream-match entry (SE DMA needs one; FIFO mode does not)", kStreamQup2);
    return;
  }
  for (unsigned i = 0; i < m.count; ++i) {
    const SmmuMatch &x = m.found[i];
    const uint32_t type = (x.s2cr >> 16) & 3u;
    const char *state = type == 1 ? "bypass"
                      : type == 2 ? "fault"
                      : (x.sctlr & 1u) ? "translate (bank with translation on)"
                                       : "translate (bank with translation off)";
    note("SMMU stream 0x%03x: group %u smr %08x s2cr %08x: %s", kStreamQup2, x.group, x.smr, x.s2cr, state);
  }
}

// The protocol code, linked into this kext, on canned data (no hardware): the request's bytes, a version reply, the file names.
H4Decoder gDecoder;   // a 1 KiB buffer: a global, constant-initialised, not on the kernel stack
bool codecSelfCheck(char *line, size_t size)
{
  uint8_t f[8], pc[10];
  const size_t n = cmdEdl(f, sizeof f, kEdlVersion);
  const size_t np = cmdPatchConfig(pc, sizeof pc);
  const uint8_t reply[] = {kH4Event, 0x0e, 18, 0x01, 0x00, 0xfc, 0x00, 0x19, 0x00, 0x13, 0x00, 0x00, 0x00, 0x01, 0x00,
                           0x00, 0x02, 0x00, 0x02, 0x21, 0x40};
  H4Decoder &dec = gDecoder;
  dec.reset();
  CommandComplete cc;
  QcaVersion v;
  bool ok = false;
  dec.feed(reply, sizeof reply, [&](uint8_t type, const uint8_t *p, size_t len) {
    if (p && type == kH4Event) ok = parseCommandComplete(p, len, cc) && parseVersion(cc, v);
  });
  char fw[24], nvm[24];
  ok = ok && n == 5 && np == 9 && v.romCode == kStockRom && rampatchName(fw, sizeof fw, v.romCode) &&
       nvmName(nvm, sizeof nvm, v.romCode, 0x2e);
  snprintf(line, size, "version request %02x %02x %02x %02x %02x, a canned reply decoded (rom 0x%02x, %s, %s): %s", f[0], f[1], f[2],
           f[3], f[4], v.romCode, ok ? fw : "-", ok ? nvm : "-", ok ? "ok" : "FAILED");
  return ok;
}

// ================================================================================== levels 2 and up: the windows and the writes
// Each block one window (level 1's page-at-a-time loads stay for the survey). hwRead/hwWrite refuse an offset outside the window.
struct WindowMap {
  const char *name;
  IOMemoryMap *map;
  uintptr_t va;
};
WindowMap gWin[kWinCount] = {{"gcc", nullptr, 0}, {"tlmm", nullptr, 0}, {"se2", nullptr, 0}, {"qup1", nullptr, 0}};

bool mapWindows()
{
  for (unsigned i = 0; i < kWinCount; ++i) {
    if (gWin[i].va) continue;
    IODeviceMemory *m = IODeviceMemory::withRange(kWinBase[i], kWinBytes[i]);
    IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    if (!map) {
      note("cannot map the %s window (%#llx + %#llx)", gWin[i].name, (unsigned long long)kWinBase[i], (unsigned long long)kWinBytes[i]);
      return false;
    }
    gWin[i].map = map;
    gWin[i].va = uintptr_t(map->getVirtualAddress());
  }
  return true;
}

// Every write kind is logged once with what it is; a repeat of the same kind is counted. The TX FIFO's words are never logged
// (they carry level 4's traffic, the unit's address among it).
unsigned gWrites, gBadAccess;
const char *gSeen[96];
unsigned gSeenCount, gSeenRepeats[96];

uint32_t hwRead(void *, unsigned win, uint32_t off)
{
  if (win >= kWinCount || !gWin[win].va || (off & 3) || off + 4 > kWinBytes[win]) {
    ++gBadAccess;
    return 0xffffffffu;
  }
  return rd32(gWin[win].va + off);
}

void hwWrite(void *, unsigned win, uint32_t off, uint32_t value, const char *what)
{
  if (win >= kWinCount || !gWin[win].va || (off & 3) || off + 4 > kWinBytes[win]) {
    ++gBadAccess;
    note("refused a write outside the %s window: +%#x (%s)", win < kWinCount ? gWin[win].name : "?", off, what);
    return;
  }
  wr32(gWin[win].va + off, value);
  dsb();
  ++gWrites;
  for (unsigned i = 0; i < gSeenCount; ++i)
    if (gSeen[i] == what) {
      ++gSeenRepeats[i];
      return;
    }
  if (gSeenCount < 96) {
    gSeen[gSeenCount] = what;
    gSeenRepeats[gSeenCount++] = 0;
  }
  if (win == kWinSe && off == kTxFifo) note("write se2+%#x: %s (values not logged)", off, what);
  else note("write %s+%#x = %08x: %s", gWin[win].name, off, value, what);
}

unsigned gWritesBefore, gKindsBefore;
void writeSummary(const char *level)
{
  char line[360];
  size_t n = 0;
  for (unsigned i = gKindsBefore; i < gSeenCount && n + 48 < sizeof line; ++i)
    if (gSeenRepeats[i]) n += size_t(snprintf(line + n, sizeof line - n, "%s%s x%u", n ? ", " : "", gSeen[i], gSeenRepeats[i] + 1));
  note("%s: %u writes (%u kinds, %u refused accesses in all)%s%s", level, gWrites - gWritesBefore, gSeenCount - gKindsBefore,
       gBadAccess, n ? "; repeated: " : "", n ? line : "");
  gWritesBefore = gWrites;
  gKindsBefore = gSeenCount;
}

void hwUdelay(void *, unsigned us) { IODelay(us); }
void hwMsleep(void *, unsigned ms) { IOSleep(ms); }
uint64_t hwNow(void *) { return nowUs(); }
void hwStep(void *, int step, const char *what)
{
  sm8750_bt_stage = step;
  note("step %d: %s", step, what);
}

// ---- PianoA830's lock words (Sm8750Rpmh.h, Sm8750GpuPower.c; PianoA830 is listed before this kext and named as a library in
// Sm8750Bluetooth.json, so the KC linker resolves both to A830's single copy, as for PianoWifi, PianoTouch, PianoKeyboard).
extern "C" {
extern volatile uint32_t sm8750_gcc_vote_owner;
extern volatile uint32_t sm8750_rpmh_drv2_owner;
struct piano_rpmh_cmd { uint32_t addr; uint32_t data; uint32_t wait; };
int piano_rpmh_write_batch(uint32_t state, const struct piano_rpmh_cmd *cmds, uint32_t count);
}
constexpr uint32_t kTag = PianoWcnTagBt;   // "BTH1" in every lock word
constexpr unsigned kLockStepUs = 10;

bool lockAcquire(volatile uint32_t *word, uint32_t *waits, unsigned steps)
{
  for (uint32_t n = 0;; ++n) {
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(word, &expected, kTag, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      *waits = n;
      return true;
    }
    if (n >= steps) {
      *waits = n;
      return false;
    }
    IODelay(kLockStepUs);
  }
}
void lockRelease(volatile uint32_t *word)
{
  uint32_t expected = kTag;
  __atomic_compare_exchange_n(word, &expected, 0u, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

// The QUP2 vote word is read-modify-written under A830's lock word (PianoTouch's protocol: 10 us steps, at most 50 ms).
// On timeout, return -EBUSY so callers skip/fail cleanly instead of mutating shared GCC 0x52010 locklessly.
bool gVoteLocked;
int hwVoteLock(void *, int take)
{
  if (!take) {
    if (gVoteLocked) lockRelease(&sm8750_gcc_vote_owner);
    gVoteLocked = false;
    return 0;
  }
  uint32_t waits = 0;
  gVoteLocked = lockAcquire(&sm8750_gcc_vote_owner, &waits, 5000);
  if (!gVoteLocked) {
    note("GCC vote lock held by %#x for 50 ms: refusing lockless update of 0x52010",
         __atomic_load_n(&sm8750_gcc_vote_owner, __ATOMIC_ACQUIRE));
    return -EBUSY;
  }
  if (waits)
    note("GCC vote lock taken after %u waits of %u us", waits, kLockStepUs);
  return 0;
}

// ---- the rails: cmd-db for the six resources, one VRM transaction on apps DRV-2 under the DRV-2 lock (BtRpmh.h), the regulators over
// the observer channel. Wrapped by the shared helper (PianoWcnRails.h), whose words are PianoA830's.
uint32_t gRailAddress[PIANO_WCN_VOTED_RAILS];
bool gCmdDbRead;

bool readCmdDb()
{
  if (gCmdDbRead) return true;
  uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
  IODeviceMemory *m = copy ? IODeviceMemory::withRange(kCmdDb, kCmdDbBytes) : nullptr;
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) {
    if (copy) IOFreeData(copy, kCmdDbBytes);
    note("cmd-db: cannot map %#llx or allocate its copy", (unsigned long long)kCmdDb);
    return false;
  }
  const uintptr_t va = uintptr_t(map->getVirtualAddress());
  for (uint32_t i = 0; i < kCmdDbBytes; i += 4) {
    const uint32_t w = rd32(va + i);
    memcpy(copy + i, &w, 4);
  }
  map->release();
  char line[300];
  size_t n = 0;
  bool all = true;
  for (unsigned i = 0; i < PIANO_WCN_VOTED_RAILS && n < sizeof line; ++i) {
    const char *name = piano_wcn_rail_table[i].cmd_db;
    const int rc = pianokeyboard::cmdDbFind(copy, kCmdDbBytes, name, &gRailAddress[i]);
    if (rc) gRailAddress[i] = 0;
    all = all && !rc;
    n += size_t(rc ? snprintf(line + n, sizeof line - n, "%s%s none (%d)", i ? ", " : "", name, rc)
                   : snprintf(line + n, sizeof line - n, "%s%s %#x", i ? ", " : "", name, gRailAddress[i]));
  }
  IOFreeData(copy, kCmdDbBytes);
  note("cmd-db: %s", line);
  gCmdDbRead = true;
  return all;
}

int wcnVrm(void *, const char *resource, const PianoWcnVrmCmd *cmds, unsigned count)
{
  for (unsigned i = 0; i < count; ++i) {
    if (cmds[i].reg != PianoWcnVrmVoltage && cmds[i].reg != PianoWcnVrmEnable && cmds[i].reg != PianoWcnVrmMode) return -22;
    if (cmds[i].reg == PianoWcnVrmEnable && cmds[i].value != 1) {
      note("VRM %s: cannot withdraw a shared DRV enable vote", resource);
      return -45;
    }
  }
  uint32_t base = 0;
  for (unsigned i = 0; i < PIANO_WCN_VOTED_RAILS; ++i)
    if (!strncmp(piano_wcn_rail_table[i].cmd_db, resource, 8)) base = gRailAddress[i];
  if (!base || !count || count > 3) {
    note("rsc: %s: no RPMh resource of that name (or invalid count %u), nothing sent", resource, count);
    return -19;
  }
  struct piano_rpmh_cmd batch[3];
  for (unsigned i = 0; i < count; ++i) batch[i] = {base + cmds[i].reg, cmds[i].value, 1u};
  const int kr = piano_rpmh_write_batch(0u, batch, count);
  const int rc = kr == 0 ? 0 : kr == 6 ? -16 : kr == 49 ? -60 : -5;
  note("rsc: %s (%#x): %u commands via piano_rpmh_write_batch %s (kr %d)", resource, base, count,
       rc == 0 ? "completed" : rc == -16 ? "NOT sent (busy)" : "NOT completed", kr);
  return rc;
}

int wcnPmic(void *, uint16_t ppid, uint8_t *status, uint8_t *enable, uint8_t *mode, uint16_t *millivolts)
{
  using namespace sm8750power;
  if (!mapSpmi()) return -19;
  const Apid found = spmiFindApid(gIo, gArbiter, ppid);
  if (found.apid < 0) return -19;
  uint8_t regs[7] = {};
  if (spmiRead(gIo, found.apid, 0x08, status, 1) != ReadResult::ok) return -5;
  if (spmiRead(gIo, found.apid, 0x40, regs, 7) != ReadResult::ok) return -5;
  *millivolts = uint16_t(uint16_t(regs[0]) | uint16_t(regs[1]) << 8);
  *mode = regs[5];
  *enable = regs[6];
  return 0;
}

int wcnPmicType(void *, uint16_t ppid, uint8_t *type)
{
  using namespace sm8750power;
  if (!mapSpmi()) return -19;
  const Apid found = spmiFindApid(gIo, gArbiter, ppid);
  if (found.apid < 0) return -19;
  return spmiRead(gIo, found.apid, 0x04, type, 1) == ReadResult::ok ? 0 : -5;
}

PIANO_WCN_KERNEL_RAILS(gWcn, PianoWcnTagBt, "Sm8750Bluetooth", wcnVrm, wcnPmic, wcnPmicType);

int hwPmuLock(void *, int take) { return piano_wcn_pmu_lock(&gWcn.rails, take); }
int hwRailsGet(void *)
{
  gWcn.rails.blind = int(gArgs.blind);
  if (!readCmdDb()) note("rails: not every resource is known; the helper refuses what it cannot vote");
  return piano_wcn_rails_get(&gWcn.rails, PIANO_WCN_BT);
}
// An unpatched PianoWifi votes the rails without the shared helper and is no owner in its word: while piano-wifi>=2 runs in
// this boot, nothing is withdrawn.
unsigned hwRailsPut(void *, bool release)
{
  const bool wifiAlone = bootArg("piano-wifi", 8) >= 2 && !(piano_wcn_rails_owners(&gWcn.rails) & PIANO_WCN_WLAN);
  return piano_wcn_rails_put(&gWcn.rails, PIANO_WCN_BT | (release && !wifiAlone ? unsigned(PIANO_WCN_RELEASE) : 0u));
}

volatile bool gAbort;
bool hwCancelled(void *) { return __atomic_load_n(&gAbort, __ATOMIC_ACQUIRE); }

const Hw gHw = {nullptr, hwRead, hwWrite, hwUdelay, hwMsleep, hwNow, hwVoteLock, hwPmuLock, hwRailsGet, hwRailsPut,
                hwCancelled, hwStep};

// ---- level 4's files: the partition opened once, a file read whole into memory once (the rampatch is 227 KiB) and sent from there.
struct FwCache {
  char name[24];
  uint8_t *data;
  uint32_t bytes;
};
FwCache gFw;

void fwDrop()
{
  if (gFw.data) IOFreeData(gFw.data, gFw.bytes);
  gFw = {};
}
int fwSize(void *, const char *name, uint32_t *bytes)
{
  const int rc = sm8750_bt_firmware_stat(name, bytes);
  note("firmware: %s %s", name, rc ? "not on the partition" : "found");
  return rc;
}
int fwRead(void *, const char *name, uint32_t offset, uint8_t *to, uint32_t n)
{
  if (strncmp(gFw.name, name, sizeof gFw.name)) {
    fwDrop();
    uint32_t bytes = 0;
    if (sm8750_bt_firmware_stat(name, &bytes) || !bytes || bytes > kFirmwareMaxBytes) return Sm8750BtFwRange;
    uint8_t *data = static_cast<uint8_t *>(IOMallocData(bytes));
    if (!data) return Sm8750BtFwNoMemory;
    const uint64_t t0 = nowUs();
    if (sm8750_bt_firmware_read(name, 0, data, bytes)) {
      IOFreeData(data, bytes);
      return Sm8750BtFwReadError;
    }
    gFw.data = data;
    gFw.bytes = bytes;
    strlcpy(gFw.name, name, sizeof gFw.name);
    note("firmware: image/%s, %u bytes, read in %llu ms (held in memory while it is sent)", name, bytes,
         (unsigned long long)((nowUs() - t0) / 1000));
  }
  if (uint64_t(offset) + n > gFw.bytes) return Sm8750BtFwRange;
  memcpy(to, gFw.data + offset, n);
  return 0;
}
const FwIo gFwIo = {nullptr, fwSize, fwRead};

// ---- Optional private bt-address. Check /arm-io/sm8750-bt, then /arm-io/piano-bt. Never log it.
uint8_t gAddress[6];
bool readAddress()
{
  const char *const nodes[] = {kAddressNode, kAddressNodeAlt};
  for (unsigned i = 0; i < 2; ++i) {
    IORegistryEntry *e = IORegistryEntry::fromPath(nodes[i], gIODTPlane);
    OSData *d = e ? OSDynamicCast(OSData, e->getProperty(kAddressProperty)) : nullptr;
    const bool copied = d && d->getLength() == 6;
    if (copied) memcpy(gAddress, d->getBytesNoCopy(), 6);
    if (e) e->release();
    if (copied && addressValid(gAddress)) return true;
  }
  if (gArgs.level != 5) return false;  // levels 1..4 retain their private-input-only contract
  IORegistryEntry *e = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  OSData *d = e ? OSDynamicCast(OSData, e->getProperty("unique-chip-id")) : nullptr;
  const bool ok = d && deriveAddress(static_cast<const uint8_t *>(d->getBytesNoCopy()), d->getLength(), gAddress);
  if (e) e->release();
  return ok;
}

Bringup gB;   // the port's buffers (3 KiB): a global, not on the kernel stack
uint8_t gNvm[kNvmMaxBytes];

Options bringupOptions(unsigned level, bool haveAddress)
{
  Options o;
  o.level = level;
  o.loopback = gArgs.loop != 0;
  o.release = gArgs.release != 0;
  o.stopAfter = int(gArgs.stop);
  o.setup.operBaud = gArgs.baud;
  o.setup.peri = gArgs.peri != 0;
  o.setup.patchConfig = gArgs.patchCfg != 0;
  o.setup.resetFirst = gArgs.reset0 != 0;
  o.setup.ibs = gArgs.ibs ? -1 : 0;
  o.setup.deepSleep = 0;
  o.setup.stopAfter = int(gArgs.stop);
  o.setup.address = haveAddress ? gAddress : nullptr;
  return o;
}

// ------------------------------------------------------------------------------------------------------ the levels' reports
void reportPower(const PowerState &s)
{
  const PianoWcnRails &w = gWcn.rails;
  if (w.step == PianoWcnStepVerify && !w.error) {
    note("rails: up already (state %#x): every rail read back enabled, nothing sent", piano_wcn_rails_owners(&w));
  } else {
    for (unsigned i = 0; i < PIANO_WCN_RAIL_COUNT; ++i) {
      const PianoWcnRail &t = piano_wcn_rail_table[i];
      const PianoWcnRailRecord &r = w.rail[i];
      if (!t.order) {
        note("rail %s %s (%s) ppid %03x: %u mV en %02x -> %u mV en %02x; never voted", t.supply, t.regulator, t.cmd_db, r.ppid,
             r.millivolts, r.enable, r.millivolts_after, r.enable_after);
        continue;
      }
      note("rail %s %s (%s) ppid %03x: before %s %u mV mode %02x en %02x -> sent mode %u%s%s -> after %s %u mV en %02x (rc %d)%s",
           t.supply, t.regulator, t.cmd_db, r.ppid, r.read ? "read" : "unread", r.millivolts, r.mode, r.enable, t.min_mode,
           r.voted ? ", voltage" : " (voltage kept)", r.sent_enable ? ", enable" : "", r.read_after ? "read" : "unread",
           r.millivolts_after, r.enable_after, r.rc, r.added ? " (enabled by this vote)" : "");
    }
  }
  note("rails: step %d error %d (%s); state %#x, PMU lock %#x; %u lock waits, max %u ms", w.step, w.error,
       w.error == PianoWcnRailRead ? "a rail could not be read" : w.error == PianoWcnRailVote ? "a vote was refused"
       : w.error == PianoWcnRailDropped ? "a rail came back lower" : w.error == PianoWcnBusy ? "the PMU lock stayed held" : "ok",
       piano_wcn_load(&piano_wcn_rails_state), piano_wcn_load(&piano_wcn_pmu_owner), w.contended, w.max_wait_ms);
  note("BT_EN (TLMM gpio%u): before cfg %08x io %08x (%s%s) -> after cfg %08x io %08x",
       kPins[kPinBtEn].gpio, s.btEnCfgBefore, s.btEnIoBefore,
       s.configured ? "output pull-down" : "not configured", s.wasHigh ? ", found high: low 100 ms first" : "",
       s.btEnCfgAfter, s.btEnIoAfter);
  if (s.failedCfg || s.failedIo)
    note("BT_EN: readback failed (cfg %08x io %08x)", s.failedCfg, s.failedIo);
  if (!s.error || s.error == kBtStopped)
    note("level 2: %s: rails up (state %#x), BT_EN %s, SW_CTRL in %u, WLAN_EN out %u (not ours)",
         s.error ? "stopped" : "done", piano_wcn_load(&piano_wcn_rails_state), s.high ? "high" : "low", s.swCtrlIo & 1u,
         (s.wlanEnIo >> 1) & 1u);
}

void reportUart(const UartState &u, const Port &p)
{
  note("level 3: GCC QUP1 votes %08x -> %08x (added %08x); branches m-ahb %08x s-ahb %08x core %08x core2x %08x s2 %08x after %u polls",
       u.voteBefore, u.voteAfter, u.added, u.cbcr[kBrMAhb], u.cbcr[kBrSAhb], u.cbcr[kBrCore], u.cbcr[kBrCore2x], u.cbcr[kBrS6],
       u.branchPolls);
  if (u.step == -kStepClocks) return;
  const FwRevision fw = decodeFwRevision(u.fwRevision);
  note("level 3: QUP1 version %08x; SE2 firmware %08x (protocol %u: %s); FIFO interface %s; FIFOs tx %u rx %u words of %u bits",
       u.qupVersion, u.fwRevision, fw.protocol, protocolName(fw.protocol), (u.ifDisable & kFifoIfDisable) ? "OFF" : "on", u.tx.depth,
       u.rx.depth, u.tx.widthBits);
  if (u.step == -kStepSeCheck) return;
  if (u.dfs)
    note("level 3: SE2 source: DFS on (cmd_dfsr %08x), level %u (%u Hz); the RCG is not written", u.dfsCmd, u.clock.level,
         u.clock.sourceHz);
  else
    note("level 3: SE2 source: RCG %u Hz -> %u Hz (cfg %08x -> %08x, update after %u polls)", u.rcgHzBefore, u.clock.sourceHz,
         u.rcgCfgBefore, u.rcgCfgAfter, u.rcgPolls);
  note("level 3: serial clock %u Hz / %u / %u = %u baud (%d ppm); %u set-up writes", u.clock.sourceHz, u.clock.divider,
       u.clock.sampling, u.clock.baud, u.clock.errorPpm, u.planWrites);
  if (u.loopBytes) note("level 3: loopback: %u of %u bytes echoed, %u wrong", u.loopEchoed, u.loopBytes, u.loopMismatch);
  if (u.pinsMuxed || u.step == kStepPins)
    note("level 3: pins gpio40 %08x gpio41 %08x gpio42 %08x gpio43 %08x; IOS %08x (rx line %u, cts %s); %u bytes drained", u.pinCfg[0],
         u.pinCfg[1], u.pinCfg[2], u.pinCfg[3], u.ios, (u.ios & kIosRx) != 0, (u.ios & kIosCts) ? "high: the controller is not ready"
                                                                                                 : "low: the controller is ready",
         u.drained);
  if (!u.error) note("level 3: done: UART at %u baud 8N1, RTS/CTS, polled FIFO (tx %u, rx %u words)", p.baud, p.txDepth, p.rxDepth);
}

void reportSetup(const SetupResult &r, const Port &p, bool haveAddress)
{
  note("level 4: version product %08x patch %04x rom %04x soc %08x (rom code 0x%02x); first reset %s", r.version.product,
       r.version.patch, r.version.rom, r.version.soc, r.version.romCode,
       !gArgs.reset0 ? "not sent" : r.reset0 == kSetupOk ? (r.reset0Status ? "answered with an error status" : "answered")
                                                         : setupErrorName(r.reset0));
  if (r.step < 0 && -r.step <= kStepVersion) return;
  note("level 4: %u bit/s%s; rampatch %s (%u bytes, %u segments, %s mode %u); board id %04x%s; NVM %s (%u bytes, %u segments, %u tags, "
       "hci %02x -> %02x, baud %02x -> %02x, sleep %02x -> %02x, sibs %02x -> %02x); %u acknowledgements, %u other events",
       r.baud, r.versionAtSpeed.soc ? " (the version read again there)" : "", r.rampatch, r.rampatchPlan.bytes, r.rampatchPlan.segments,
       r.rampatchPlan.kind == FwKind::elf ? "ELF" : "TLV", r.rampatchPlan.mode, r.boardId, r.boardIdRead ? "" : " (not read)",
       r.nvm[0] ? r.nvm : "-", r.nvmPlan.bytes, r.nvmPlan.segments, r.nvmInfo.tags, r.nvmInfo.hciBefore, r.nvmInfo.hciAfter,
       r.nvmInfo.baudBefore, r.nvmInfo.baudAfter, r.nvmInfo.sleepBefore, r.nvmInfo.sleepAfter, r.nvmInfo.sibsBefore,
       r.nvmInfo.sibsAfter, r.acks, r.unmatched);
  if (r.build[0]) note("level 4: build \"%s\"", r.build);
  if (r.addressRead)
    note("level 4: address: the controller started with %s; %s", r.addressIsNvmDefault ? "its NVM's default" : "another address",
         !haveAddress ? "no private address in this ADT (/arm-io/sm8750-bt): it stays (a host stack would see it unconfigured)"
         : r.addressSet ? (r.addressRewritten ? "the unit's own set and read back, lost by the reset, written again"
                                              : r.addressKept ? "the unit's own set and read back, kept over the reset"
                                                              : "the unit's own set and read back")
                        : "the unit's own NOT set");
  if (r.step == kStepLocalVersion && !r.error)
    note("level 4: HCI %u revision %04x, LMP %u subversion %04x, manufacturer %04x (%s)", r.local.hci, r.local.hciRevision, r.local.lmp,
         r.local.lmpSubversion, r.local.manufacturer, r.local.manufacturer == kManufacturerQualcomm ? "Qualcomm" : "NOT Qualcomm");
  note("uart: %llu bytes sent, %llu received, %u TX timeouts, %u cancels, %u aborts, %u IBS bytes, %u packets dropped", p.txBytes,
       p.rxBytes, p.txTimeouts, p.cancels, p.aborts, p.ibs, p.droppedPackets);
  if (r.error && r.error != kSetupStopped)
    note("level 4: FAILED at step %d (%s; last opcode %04x status %02x hardware error %02x)", -r.step, setupErrorName(r.error),
         r.lastOpcode, r.lastStatus, r.hardwareError);
  else if (!r.error)
    note("level 4: done: the controller is set up at %u bit/s", r.baud);
}

}  // namespace

// ------------------------------------------------------------------------------------------------------------ the service
class Sm8750Bluetooth : public IOService {
  OSDeclareDefaultStructors(Sm8750Bluetooth)
  void run();
  void survey();
  void levels(bool deferTransientResult = false);
  bool publishRadio();
  bool startTransport();
  void transportResult();
  void drainShimRx();
  bool observeAndStripRx(Port &p);
  bool flushRx(Port &p);
  void wakePeerForTx(Port &p);
  void publishStatsIfDue(const Port &p);
  void publishVoiceSummary(bool refresh = false);
  bool publishVoiceMedia(const char *name, const BtVoice::Summary &voice);
  void pump();
  void linkEvent(const uint8_t *event, size_t bytes);
  static void transportWake(void *);
  static int transportPower(void *, bool);
  static void thread(void *self, wait_result_t);
  IOLock *fLock = nullptr;
  bool fHardwareBusy = false;  // worker owns radio state outside fLock
  bool fWant = false, fSuspended = false, fUartSuspended = false, fJoined = false, fStopping = false, fThreadRunning = false;
  unsigned fRuns = 0;
  bool fTransport = false, fPowerRequest = false, fPowerOffRequest = false;
  int fBootError = EAGAIN;
  int fLastBringupRc = kBtOk;
  unsigned fWakeRetriesLeft = 0;
  IOService *fRadio = nullptr;
  uint64_t fNextStats = 0;
  struct H4StatsSnapshot {
    uint64_t rxBytes = 0, txBytes = 0, rxPackets = 0, txPackets = 0;
    uint64_t completions = 0, leReports = 0;
    size_t rawHave = 0;
    uint64_t backpressurePolls = 0;
    uint32_t txTimeouts = 0;
    uint64_t resyncs = 0, oversized = 0, ibs = 0;
    uint64_t sleepInds = 0, wakeInds = 0, wakeAcksRx = 0, wakeIndsSent = 0, wakeAcksSent = 0;
    uint64_t scoTxPackets = 0, scoRxPackets = 0, scoTxDropped = 0;
    uint32_t coexClamps = 0, coexRestores = 0;
    uint64_t coexSwallowed = 0, leScanDedupForced = 0;
    bool operator==(const H4StatsSnapshot &o) const = default;
  };
  H4StatsSnapshot fLastStatsSnap{};
  bool fStatsLogged = false;
  uint64_t fTxPackets = 0, fRxPackets = 0, fCompletions = 0, fLeReports = 0;
  uint64_t fScoTxPackets = 0, fScoRxPackets = 0, fScoLogs = 0, fErrEventsLogged = 0;
  // The LE link's events (bt-lemask1): connections (LE [Enhanced] Connection Complete), Data Length Change, PHY Update Complete,
  // Disconnection Complete; the first few are logged with status/handle/reason only (never an address).
  uint64_t fLeConnections = 0, fLeLengthChanges = 0, fLePhyUpdates = 0, fDisconnections = 0, fLinkEventsLogged = 0;
  bool fFirstTx = false, fFirstRx = false;
  H4Decoder fRxDecoder;
  QcaIbsState fIbs;
  uint64_t fIbsLogs = 0;
  ErhaiBtHciShim *fShim = nullptr;
  ErhaiBtUartIrq fUartIrq;
  bool fSessionActive = false;
  uint64_t fVoicePublished = 0;
  BtVoice::Publication fVoiceMedia;
  size_t fObserved = 0;
  uint64_t fShimRxDelivered = 0;

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
  using IOService::callPlatformFunction;
  IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                void *param3, void *param4) override;
  void systemWillShutdown(IOOptionBits specifier) override;
  void quiesce(const char *why, bool releaseRails = false);
  void tearDownRadio(int err, int powerResult = -1, bool releaseRails = false);
};

OSDefineMetaClassAndStructors(Sm8750Bluetooth, IOService)

IOService *Sm8750Bluetooth::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool Sm8750Bluetooth::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  qbt_bt_trace_enabled = bootArg("sm8750-bt-reset-trace", 0) == 1;
  qbt_bt_wait_baseline = gArgs.level == 5 && qbt_bt_trace_enabled &&
                        bootArg("sm8750-bt-wait-baseline", 0) == 1;
  qbt_bt_lemask = bootArg("sm8750-bt-lemask", 1) == 1 ? 1 : 0;
  qbt_bt_coex_clamp = bootArg("sm8750-bt-coex-clamp", 1) == 1 ? 1u : 0u;
  qbt_bt_le_dedup = bootArg("sm8750-bt-le-dedup", 1) == 1 ? 1u : 0u;
  if (gArgs.level == 5) {
    note("bt-lemask1: sm8750-bt-lemask=%u sm8750-bt-sco-mode=%u (1=hw mSBC<->PCM over HCI, 0=transparent) "
         "sm8750-bt-coex-clamp=%u sm8750-bt-le-dedup=%u",
         qbt_bt_lemask, gArgs.scoMode, qbt_bt_coex_clamp, qbt_bt_le_dedup);
  }
  if (qbt_bt_trace_enabled) {
    thread_t sampler = nullptr;
    const kern_return_t rc = kernel_thread_start(watchdogTrace, nullptr, &sampler);
    note("bt-reset-watchdog-v1: sampler rc=%d interval_ms=1000", rc);
    if (rc == KERN_SUCCESS) thread_deallocate(sampler);
  }
  note("start: sm8750-bt=%u delay=%u%s se=%u smmu=%u hwcg=%u spmi=%u (WCN7850 Bluetooth on QUP1 SE2 %#llx \"hsuart0\", SPI %u, BT_EN "
       "TLMM gpio%u)",
       gArgs.level, gArgs.delay, gArgs.delayDefaulted && gArgs.delay ? " (default)" : "", gArgs.se, gArgs.smmu,
       gArgs.hwcg, gArgs.spmi, (unsigned long long)kSe6, kSpiUart14, kPins[kPinBtEn].gpio);
  if (gArgs.level >= 2) {
    note("levels: 1 survey, 2 power%s%s (baud %u, peri %u, patchcfg %u, ibs %u, reset0 %u, loop %u, "
         "release %u, blind %u, addr %u, stop %u, sleep-off %u)",
         gArgs.level >= 3 ? ", 3 UART" : "", gArgs.level >= 4 ? ", 4 controller" : "", gArgs.baud, gArgs.peri, gArgs.patchCfg,
         gArgs.ibs, gArgs.reset0, gArgs.loop, gArgs.release, gArgs.blind, gArgs.addr, gArgs.stop, gArgs.sleepOff);
  }
  if (gArgs.level > 5) note("sm8750-bt=%u: levels above 5 are not implemented; running up to level 4", gArgs.level);
  note("level 1: loads only, nothing written (the SPMI observer's read command is the only store)");
  setProperty("sm8750-bt", gArgs.level, 32);
  fLock = IOLockAlloc();
  if (!fLock || !fUartIrq.init(fLock, &fWant)) {
    stage(-1, "no lock");
    return true;
  }
  if (gArgs.level >= 2) fJoined = sm8750power::join(this) == kIOReturnSuccess;   // kOff takes the radio down before a sleep
  fThreadRunning = true;
  thread_t t = nullptr;
  if (kernel_thread_start(&Sm8750Bluetooth::thread, this, &t) != KERN_SUCCESS) {
    fThreadRunning = false;
    stage(-1, "no thread");
    fBootError = ENOMEM;
    return true;
  }
  thread_deallocate(t);
  return true;
}

IOReturn Sm8750Bluetooth::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1,
                                               void *param2, void *param3, void *param4)
{
  if (functionName && functionName->isEqualTo("Sm8750BtSetWifiCoex")) {
    qbt_bt_set_wifi_coex(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(param1)));
    return kIOReturnSuccess;
  }
  return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

void Sm8750Bluetooth::stop(IOService *provider)
{
  __atomic_store_n(&gAbort, true, __ATOMIC_RELEASE);
  if (fLock) {
    IOLockLock(fLock);
    fStopping = true;
    if (fTransport) qbt_transport_cancel_baseline();
    fUartIrq.kick();
    while (fThreadRunning) IOLockSleep(fLock, &fThreadRunning, THREAD_UNINT);
    IOLockUnlock(fLock);
  }
  if (fJoined) PMstop();
  if (fTransport) qbt_transport_unregister_sysctls();
  fUartIrq.destroy();
  if (fShim) {
    fShim->~ErhaiBtHciShim();
    IOFreeData(fShim, sizeof(ErhaiBtHciShim));
    fShim = nullptr;
  }
  if (fRadio) {
    fRadio->terminate();
    fRadio->detach(IOService::getPlatform());
    fRadio->release();
    fRadio = nullptr;
  }
  if (fLock) {
    IOLockFree(fLock);
    fLock = nullptr;
  }
  IOService::stop(provider);
}

void Sm8750Bluetooth::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "sm8750-bt");
  static_cast<Sm8750Bluetooth *>(self)->run();
}

// The service's name is the actual IOServiceNameMatching contract in 26C5035r.
// Its three wire properties are OSData, not OSNumber or formatted address text.
bool Sm8750Bluetooth::publishRadio()
{
  if (!readAddress()) return false;
  IORegistryEntry *node = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane);
  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  uint32_t encoding = 3, baud = kOperBaud;
  bool ok = node && chosen && node->setProperty("local-mac-address", gAddress, 6) &&
            chosen->setProperty("mac-address-bluetooth0", gAddress, 6);
  if (node) {
    ok = ok && node->setProperty("transport-encoding", &encoding, sizeof encoding) &&
               node->setProperty("transport-speed", &baud, sizeof baud);
    node->release();
  }
  if (chosen) chosen->release();
  if (!ok) return false;
  IOService *radio = new IOService;
  if (!radio) return false;
  if (!radio->init()) { radio->release(); return false; }
  radio->setName("bluetooth");
  ok = radio->setProperty("device_type", "bluetooth") &&
       radio->setProperty("transport-encoding", &encoding, sizeof encoding) &&
       radio->setProperty("transport-speed", &baud, sizeof baud) &&
       radio->setProperty("local-mac-address", gAddress, 6);
  if (!ok || !radio->attach(IOService::getPlatform())) { radio->release(); return false; }
  fRadio = radio;
  radio->registerService();
  return true;
}

bool Sm8750Bluetooth::startTransport()
{
  void *shimMem = IOMallocZeroData(sizeof(ErhaiBtHciShim));
  if (!shimMem) {
    stage(-1, "no HCI shim buffer");
    return false;
  }
  fShim = ::new (shimMem) ErhaiBtHciShim();
  fShim->resetController();
  if (!publishRadio()) {
    stage(-500, "bt-path1: no valid address or bluetooth service; the H4 endpoint stays absent");
    return false;
  }
  {
    uint8_t randSeed[6] = {uint8_t(gAddress[0] ^ 0x01u), gAddress[1], gAddress[2],
                           gAddress[3], gAddress[4], gAddress[5]};
    fShim->setFallbackRandAddr(randSeed);
  }
  const qbt_transport_ops ops = {this, transportWake, transportPower};
  const int error = qbt_transport_init(&ops);
  if (error) {
    note("bt-path1: transport initialization failed (%d)", error);
    return false;
  }
  IOLockLock(fLock);
  fTransport = true;
  if (fStopping) qbt_transport_cancel_baseline();
  IOLockUnlock(fLock);
  publishResource("Sm8750BluetoothStack", this);
  note("bt-path1: bluetooth service published, address present, POSIX H4 endpoint requested at 3200000");
  return true;
}

void Sm8750Bluetooth::transportWake(void *context)
{
  static_cast<Sm8750Bluetooth *>(context)->fUartIrq.kick();
}

int Sm8750Bluetooth::transportPower(void *context, bool enabled)
{
  Sm8750Bluetooth *self = static_cast<Sm8750Bluetooth *>(context);
  IOLockLock(self->fLock);
  if (self->fSuspended || self->fStopping) { IOLockUnlock(self->fLock); return ENETDOWN; }
  if (!enabled) {
    self->fWant = false;
    self->fPowerRequest = false;
    self->fPowerOffRequest = true;
    self->fUartIrq.kick();
    IOLockUnlock(self->fLock);
    return 0;
  }
  self->fPowerOffRequest = false;
  // Re-run hardware bring-up when a previous bring-up or runtime TX failure left the controller down.
  if (!self->fHardwareBusy && (!gB.up || self->fBootError) && self->fBootError != EAGAIN) {
    self->fWant = true;
    self->fBootError = EAGAIN;
    if (self->fTransport) qbt_transport_boot_pending();
  } else {
    self->fPowerRequest = true;
  }
  self->fUartIrq.kick();
  IOLockUnlock(self->fLock);
  return 0;
}

namespace {
// The owner retains bytes the tty cannot take. portPoll refuses to pop a FIFO
// snapshot unless it fits here, including when portSend polls RX while waiting.
uint8_t gStream[QBT_TTY_FIFO_BYTES];
}

void Sm8750Bluetooth::transportResult()
{
  if (!fBootError) {
    const bool freshBringup = (gB.port.raw != gStream);
    gB.port.raw = gStream;
    gB.port.rawCap = sizeof gStream;
    // Reset shim/stream state only on a fresh bring-up so a repeated healthy power query keeps live LE handles intact.
    if (freshBringup) {
      gB.port.rawHave = 0;
      fObserved = 0;
      fRxDecoder.reset();
      fIbs.reset();
      fShim->resetController();
    }
    uint32_t rb = 0;
    const bool wasAtt = fUartIrq.attached;
    const IOReturn irc = fUartIrq.bindAndAttach(gWin[kWinSe].va, rb);
    if (!wasAtt) note("bt-irq: spi=%u intid=%u rc=%#x readback=%#x", kSpiUart14, kSpiUart14 + 32u, irc, rb);
    if (fUartIrq.attached) {
      gB.port.txWaitCtx = this;
      gB.port.txWait = [](void *ctx, bool waitingForFifo, uint64_t deadlineUs) -> bool {
        auto *self = static_cast<Sm8750Bluetooth *>(ctx);
        const size_t rxFree = !gB.port.raw ? ~size_t(0)
                            : (gB.port.rawHave < gB.port.rawCap ? (gB.port.rawCap - gB.port.rawHave) : 0u);
        return self->fUartIrq.waitTx(waitingForFifo, gB.port.txDepth,
                                     gB.port.rxOn && rxFree > 0u, nowUs(), deadlineUs, rxFree);
      };
    } else {
      gB.port.txWait = nullptr;
      gB.port.txWaitCtx = nullptr;
    }
  } else {
    gB.port.txWait = nullptr;
    gB.port.txWaitCtx = nullptr;
    fUartIrq.mask(true);
  }
  setProperty("sm8750-bt-irq-active", fUartIrq.attached);
  if (!fBootError) publishVoiceSummary();
  qbt_transport_boot_result(fBootError, gB.setup.build, kOperBaud);
  setProperty("sm8750-bt-host-ready", fBootError == 0);
  note("bt-path1: H4 controller %s error=%d (fixed 3200000, IBS runtime %s)",
       fBootError ? "unavailable" : "ready", fBootError, gArgs.ibs ? "enabled" : "disabled");
}

// LE Meta 0x3e: [0x3e][len][subevent][status][handle lo][handle hi]...; Disconnection Complete 0x05: [05][04][status][handle][reason].
void Sm8750Bluetooth::linkEvent(const uint8_t *ev, size_t bytes)
{
  const char *what = nullptr;
  unsigned status = 255, handle = 0xffff, extra = 0;
  if (bytes >= 6 && ev[0] == 0x3e && (ev[2] == 0x01 || ev[2] == 0x0a || ev[2] == 0x29)) {
    ++fLeConnections;
    what = "LE connection complete";
    status = ev[3];
    handle = le16(ev + 4) & 0xfffu;
    extra = bytes >= 7 ? ev[6] : 255;   // role
  } else if (bytes >= 13 && ev[0] == 0x3e && ev[2] == 0x07) {
    ++fLeLengthChanges;
    what = "LE data length change";
    status = 0;
    handle = le16(ev + 3) & 0xfffu;
    extra = le16(ev + 5);   // max TX octets
  } else if (bytes >= 8 && ev[0] == 0x3e && ev[2] == 0x0c) {
    ++fLePhyUpdates;
    what = "LE PHY update complete";
    status = ev[3];
    handle = le16(ev + 4) & 0xfffu;
    extra = ev[6];   // TX PHY
  } else if (bytes >= 6 && ev[0] == 0x05) {
    ++fDisconnections;
    what = "disconnection complete";
    status = ev[2];
    handle = le16(ev + 3) & 0xfffu;
    extra = ev[5];   // reason
  }
  if (what && ++fLinkEventsLogged <= 32)
    note("bt-lemask1: %s status=%02x handle=%03x %s=%u", what, status, handle,
         ev[0] == 0x05 ? "reason" : ev[2] == 0x07 ? "tx-octets" : ev[2] == 0x0c ? "tx-phy" : "role", extra);
  if (ev[0] == 0x2cu && bytes >= 19 && ++fScoLogs <= 32) {
    note("bt-sco: sync conn complete status=%02x handle=%03x type=%u rxLen=%u txLen=%u air=%02x",
         ev[2], le16(ev + 3) & 0xfffu, ev[11], le16(ev + 14), le16(ev + 16), ev[18]);
  } else if (ev[0] == kEvHardwareError && bytes >= 3 && ++fErrEventsLogged <= 32) {
    note("bt-err: hardware error code=%02x", ev[2]);
  } else if (ev[0] == kEvCommandStatus && bytes >= 6 && ev[2] != 0 && ++fErrEventsLogged <= 32) {
    note("bt-err: command status err=%02x opcode=%04x", ev[2], le16(ev + 4));
  } else if (ev[0] == kEvVendor && bytes >= 3 && ++fErrEventsLogged <= 32) {
    note("bt-err: vendor event len=%u sub=%02x b1=%02x b2=%02x",
         ev[1], ev[2], bytes >= 4 ? ev[3] : 0u, bytes >= 5 ? ev[4] : 0u);
  }
}

void Sm8750Bluetooth::drainShimRx()
{
  if (fShim->rxFramer.pos != 0 || !fShim->rxAvailable()) return;
  (void)fShim->drainRx([this](const uint8_t *buf, size_t len) -> size_t {
    const size_t n = qbt_transport_receive(buf, uint32_t(len));
    fShimRxDelivered += n;
    return n;
  });
}

bool Sm8750Bluetooth::observeAndStripRx(Port &p)
{
  for (unsigned pass = 0; pass < 8 && p.rawHave > fObserved; ++pass) {
    bool needWakeAck = false;
    bool failed = false;
    const size_t kept = h4ObserveStripIbs(fRxDecoder, fIbs, gStream, fObserved, p.rawHave - fObserved, needWakeAck,
                                         [&](uint8_t type, const uint8_t *packet, size_t bytes) {
                                           ++fRxPackets;
                                           if (type == kH4Event && bytes >= 5 && packet[0] == kEvCommandComplete) {
                                             ++fCompletions;
                                             if (le16(packet + 3) == 0x1005u && bytes >= 13 && packet[5] == 0x00u) {
                                               note("bt-sco: Read_Buffer_Size aclLen=%u scoLen=%u aclPkts=%u scoPkts=%u",
                                                    le16(packet + 6), packet[8], le16(packet + 9), le16(packet + 11));
                                             }
                                             if (fCompletions <= 24) {
                                               note("bt-path1: command complete opcode=%04x status=%02x", le16(packet + 3),
                                                    bytes > 5 ? packet[5] : 255);
                                               if (qbt_bt_trace_enabled)
                                                 note("bt-reset-phase: HCI RX complete opcode=%04x bytes=%zu",
                                                      le16(packet + 3), bytes);
                                             }
                                           }
                                           if (type == kH4Event && bytes >= 3 && packet[0] == 0x3e &&
                                               (packet[2] == 2 || packet[2] == 0x0d)) {
                                             ++fLeReports;
                                           }
                                           if (type == kH4Sco) ++fScoRxPackets;
                                           if (type == kH4Event) {
                                             linkEvent(packet, bytes);
                                             failed |= controllerFailed(packet, bytes);
                                           }
                                         });
    p.rawHave = fObserved + kept;
    fObserved = p.rawHave;
    if (failed || fRxDecoder.lost()) {
      note("bt-path1: the controller %s; the radio goes down",
           failed ? "says that it failed" : "sent what is no packet");
      tearDownRadio(EIO);
      return false;
    }
    if (!needWakeAck) break;
    const uint8_t ack = kIbsWakeAck;
    const int wrc = portSend(p, &ack, 1, 100);
    if (!wrc) ++fIbs.wakeAcksSent;
    if (fIbsLogs < 8) {
      ++fIbsLogs;
      note("bt-ibs: rx WAKE_IND -> tx WAKE_ACK rc=%d (sleep=%llu wake=%llu ackRx=%llu ackTx=%llu)", wrc, fIbs.sleepInds,
           fIbs.wakeInds, fIbs.wakeAcksRx, fIbs.wakeAcksSent);
    }
  }
  return true;
}

bool Sm8750Bluetooth::flushRx(Port &p)
{
  auto deliverToTty = [this](const uint8_t *buf, size_t len) -> size_t {
    const size_t n = qbt_transport_receive(buf, uint32_t(len));
    fShimRxDelivered += n;
    return n;
  };
  (void)fShim->drainHeldRx(deliverToTty);
  drainShimRx();
  if (!observeAndStripRx(p)) return false;
  while ((fObserved || fShim->rxFramer.evFlush || fShim->advRandFlushPos < fShim->advRandFlushLen) &&
         !(fShim->rxFramer.pos == 0 && !fShim->rxFramer.evFlush &&
           fShim->advRandFlushPos == fShim->advRandFlushLen && fShim->rxAvailable())) {
    const bool evFlushBefore = fShim->rxFramer.evFlush;
    const uint8_t evPosBefore = fShim->rxFramer.evPos;
    const size_t advFlushPosBefore = fShim->advRandFlushPos;
    const size_t advFlushLenBefore = fShim->advRandFlushLen;
    const size_t taken = fShim->forwardRealRx(gStream, fObserved, deliverToTty, nowUs());
    if (!taken && fShim->rxFramer.evFlush == evFlushBefore && fShim->rxFramer.evPos == evPosBefore &&
        fShim->advRandFlushPos == advFlushPosBefore && fShim->advRandFlushLen == advFlushLenBefore) {
      break;
    }
    if (taken) {
      memmove(gStream, gStream + taken, p.rawHave - taken);
      p.rawHave -= taken;
      fObserved -= taken;
    }
    drainShimRx();
    if (p.rawHave > fObserved && !observeAndStripRx(p)) return false;
  }
  return true;
}

void Sm8750Bluetooth::wakePeerForTx(Port &p)
{
  if (hwCancelled(nullptr)) return;
  (void)portPoll(p);
  if (!observeAndStripRx(p)) return;
  if (!fIbs.peerAsleep) return;
  const uint8_t ind = kIbsWakeInd;
  if (portSend(p, &ind, 1, 50) != 0) {
    if (fIbsLogs < 16) {
      ++fIbsLogs;
      note("bt-ibs: tx WAKE_IND send failed ios=%08x", detail::seRd(p, kGeniIos));
    }
    return;
  }
  ++fIbs.wakeIndsSent;
  fIbs.waitingAck = true;
  const uint64_t t0 = nowUs(), deadline = t0 + 50000;
  bool resent = false;
  while (fIbs.waitingAck && fIbs.peerAsleep && !hwCancelled(nullptr) && nowUs() < deadline) {
    (void)portPoll(p);
    if (!observeAndStripRx(p)) return;
    if (!fIbs.waitingAck || !fIbs.peerAsleep) break;
    const uint64_t now = nowUs();
    if (!resent && now >= t0 + 10000) {
      resent = true;
      if (!portSend(p, &ind, 1, 50)) ++fIbs.wakeIndsSent;
    }
    if (now < t0 + 2000)
      gHw.udelay(gHw.ctx, 200);
    else
      IOSleep(1); // no-poll-exempt: bounded 50 ms IBS WAKE_IND handshake wait
  }
  const uint32_t ios = detail::seRd(p, kGeniIos);
  const bool gotAck = !fIbs.waitingAck || !fIbs.peerAsleep;
  if (fIbsLogs < 8 || (!gotAck && fIbsLogs < 16)) {
    ++fIbsLogs;
    note("bt-ibs: tx WAKE_IND wait=%llums gotAck=%u ios=%08x (sleep=%llu wake=%llu ackRx=%llu txW=%llu)",
         (unsigned long long)((nowUs() - t0) / 1000), gotAck ? 1u : 0u, ios,
         fIbs.sleepInds, fIbs.wakeInds, fIbs.wakeAcksRx, fIbs.wakeIndsSent);
  }
  fIbs.waitingAck = false;
  if (gotAck || (ios & kIosCts) == 0) fIbs.peerAsleep = false;
}

// Packet status is controller metadata. A gap measures completed H4
// delivery to this host, not an RF loss or an audio latency estimate.
bool Sm8750Bluetooth::publishVoiceMedia(const char *name, const BtVoice::Summary &v)
{
  const auto &fmt = v.lastFormat;
  char data[832];
  const int n = snprintf(data, sizeof(data),
      "session=%llu opened=%u routes=%x last=%s accept=%u translated=%u type=%u air=%u "
      "hostMtu=%u hostPackets=%u txAir=%u rxAir=%u intervalUs=%u latencyMs=%u types=%x effort=%u "
      "tx=%llu txBytes=%llu rx=%llu rxBytes=%llu cleanRxBytes=%llu suspect=%llu missing=%llu partial=%llu empty=%llu "
      "oddPcm=%llu invalidHeader=%llu inconsistent=%llu txGapUs=%llu rxGapUs=%llu "
      "live=%u epoch=%llu dropped=%llu failed=%llu",
      v.serial, v.opened, v.routeMask, BtScoFormat::label(fmt.path), unsigned(fmt.passive),
      unsigned(fmt.translated), v.linkType, v.airMode, v.hostMtu, v.hostPackets, v.txAirBytes,
      v.rxAirBytes, v.intervalUs, fmt.latencyMs, fmt.packetTypes, fmt.effort, v.sent, v.txBytes,
      v.received, v.rxBytes, v.cleanRxBytes, v.possiblyInvalid, v.missing, v.partial, v.empty, v.oddPcm,
      v.invalidHeader, v.inconsistent, v.maxGapUs, v.maxRxGapUs,
      v.live, v.mediaEpoch, v.dropped, v.failedSends);
  return n > 0 && size_t(n) < sizeof(data) && setProperty(name, data);
}

// Keep the last non-empty, anonymous summary across controller resets.
void Sm8750Bluetooth::publishVoiceSummary(bool refresh)
{
  const auto &active = fShim->voice.current;
  if (!fBootError || fVoiceMedia.known)
    fVoiceMedia.update(active, refresh, [&](bool live) {
      return live ? publishVoiceMedia("sm8750-bt-voice-media", active) : setProperty("sm8750-bt-voice-media", "idle");
    });
  const auto &v = fShim->voice.previous;
  if (!v.serial || v.serial == fVoicePublished) return;
  char data[480];
  const int n = snprintf(data, sizeof(data),
      "session=%llu sent=%llu completed=%llu dropped=%llu returned=%llu cancelled=%llu "
      "unconfirmed=%llu ambiguous=%llu failed=%llu first=%x recent=%llx maxWaitUs=%llu maxGapUs=%llu",
      v.serial, v.sent, v.completed, v.dropped, v.returned, v.cancelled,
      v.outstandingAtClose, v.ambiguous, v.failedSends, v.firstError, v.recent, v.maxWaitUs, v.maxGapUs);
  if (n > 0 && size_t(n) < sizeof(data) && setProperty("sm8750-bt-last-voice", data) &&
      publishVoiceMedia("sm8750-bt-last-voice-media", v))
    fVoicePublished = v.serial;
}

void Sm8750Bluetooth::publishStatsIfDue(const Port &p)
{
  const uint64_t now = nowUs();
  publishVoiceSummary(now >= fNextStats);
  if (now < fNextStats) return;
  fNextStats = now + 5000000;
  setProperty("sm8750-bt-h4-rx-bytes", p.rxBytes, 64);
  setProperty("sm8750-bt-h4-tx-bytes", p.txBytes, 64);
  setProperty("sm8750-bt-h4-completions", fCompletions, 64);
  setProperty("sm8750-bt-h4-le-reports", fLeReports, 64);
  setProperty("sm8750-bt-h4-le-connections", fLeConnections, 64);
  setProperty("sm8750-bt-h4-le-length-changes", fLeLengthChanges, 64);
  setProperty("sm8750-bt-h4-le-phy-updates", fLePhyUpdates, 64);
  setProperty("sm8750-bt-h4-disconnections", fDisconnections, 64);
  setProperty("sm8750-bt-h4-le-masks", fShim->leMaskCount, 64);
  setProperty("sm8750-bt-h4-le-masks-patched", fShim->leMaskPatched, 64);
  setProperty("sm8750-bt-h4-le-mask-from", fShim->lastLeMaskFrom, 64);
  setProperty("sm8750-bt-h4-le-mask-to", fShim->lastLeMaskTo, 64);
  setProperty("sm8750-bt-h4-le-ready-synth", fShim->leReadySynth, 64);
  setProperty("sm8750-bt-lemask", (unsigned long long)qbt_bt_lemask, 32);
  setProperty("sm8750-bt-vsc-count", fShim->vscCount, 64);
  setProperty("sm8750-bt-h4-le-pb-fixed", fShim->leAclPbFixed, 64);
  setProperty("sm8750-bt-h4-adv-rand-replayed", fShim->advRandReplayed, 64);
  setProperty("sm8750-bt-h4-rand-injected", fShim->randAddrInjected, 64);
  setProperty("sm8750-bt-h4-rand-fallback", fShim->randAddrInjectFallback, 64);
  setProperty("sm8750-bt-h4-sco-dropped", fShim->scoTxDropped, 64);
  setProperty("sm8750-bt-h4-tx-oversized", fShim->txOversizedDropped, 64);
  setProperty("sm8750-bt-h4-le-evictions", fShim->leHandleEvictions, 64);
  setProperty("sm8750-bt-coex-clamp", (unsigned long long)__atomic_load_n(&qbt_bt_coex_clamp, __ATOMIC_RELAXED), 32);
  setProperty("sm8750-bt-coex-clamps", (unsigned long long)fShim->coex.clamps, 64);
  setProperty("sm8750-bt-coex-restores", (unsigned long long)fShim->coex.restores, 64);
  setProperty("sm8750-bt-coex-swallowed", fShim->coexSwallowed, 64);
  setProperty("sm8750-bt-le-dedup", (unsigned long long)__atomic_load_n(&qbt_bt_le_dedup, __ATOMIC_RELAXED), 32);
  setProperty("sm8750-bt-le-dedup-forced", fShim->leScanDedupForced, 64);
  fUartIrq.publish(this);
  setProperty("sm8750-bt-h4-backpressure", p.backpressurePolls, 64);
  const auto &framing = fRxDecoder.stats();
  setProperty("sm8750-bt-h4-resyncs", framing.resyncs, 64);
  setProperty("sm8750-bt-h4-oversized", framing.oversized, 64);
  setProperty("sm8750-bt-h4-ibs", framing.ibs, 64);
  const H4StatsSnapshot snap{
      p.rxBytes, p.txBytes, fRxPackets, fTxPackets,
      fCompletions, fLeReports,
      p.rawHave,
      p.backpressurePolls,
      p.txTimeouts,
      framing.resyncs, framing.oversized, framing.ibs,
      fIbs.sleepInds, fIbs.wakeInds, fIbs.wakeAcksRx, fIbs.wakeIndsSent, fIbs.wakeAcksSent,
      fScoTxPackets, fScoRxPackets, fShim->scoTxDropped,
      fShim->coex.clamps, fShim->coex.restores,
      fShim->coexSwallowed, fShim->leScanDedupForced,
  };
  if (!fStatsLogged || !(snap == fLastStatsSnap)) {
    fStatsLogged = true;
    fLastStatsSnap = snap;
    note("bt-path1: H4 stats rx=%llu tx=%llu packets=%llu/%llu completions=%llu LE-reports=%llu "
         "retained=%lu backpressure=%llu TX-timeouts=%u resyncs=%llu oversized=%llu "
         "IBS=%llu(s=%llu/w=%llu/a=%llu/txW=%llu/txA=%llu) SCO=%llu/%llu(drop=%llu) "
         "COEX=%u/%u/%llu DEDUP=%llu",
         p.rxBytes, p.txBytes, fRxPackets, fTxPackets, fCompletions, fLeReports,
         (unsigned long)p.rawHave, p.backpressurePolls, p.txTimeouts, framing.resyncs, framing.oversized,
         framing.ibs, fIbs.sleepInds, fIbs.wakeInds, fIbs.wakeAcksRx, fIbs.wakeIndsSent, fIbs.wakeAcksSent,
         fScoTxPackets, fScoRxPackets, fShim->scoTxDropped,
         fShim->coex.clamps, fShim->coex.restores, fShim->coexSwallowed, fShim->leScanDedupForced);
  }
}

void Sm8750Bluetooth::pump()
{
  Port &p = gB.port;
  const bool attached = qbt_transport_active();
  fShim->voiceAttached = attached;
  if (attached != fSessionActive) {
    fShim->resetSession(); // discard any partial frame started while detached
    fSessionActive = attached;
  }
  const uint64_t rxBefore = p.rxBytes;
  auto traceRx = [&]() {
    if (qbt_bt_trace_enabled && !fFirstRx && p.rxBytes > rxBefore) {
      fFirstRx = true;
      note("bt-reset-phase: runtime UART first RX bytes=%llu", p.rxBytes - rxBefore);
    }
  };
  const bool lemask = qbt_bt_lemask == 1;
  const bool coexClamp = __atomic_load_n(&qbt_bt_coex_clamp, __ATOMIC_ACQUIRE) == 1u;
  const bool leDedup = __atomic_load_n(&qbt_bt_le_dedup, __ATOMIC_RELAXED) == 1u;
  fShim->enableLeReadyEvents = lemask;
  fShim->coex.setWifiCoex(coexClamp);
  fShim->forceLeScanDedup = leDedup;
  fShim->synthesizeLeReadyEvents = (gArgs.synthLeReady != 0);
  fShim->hwMsbcOverHci = (gArgs.scoMode != 0);
  if (!flushRx(p)) return;
  (void)portPoll(p);
  traceRx();
  if (!flushRx(p)) return;
  if (!attached) {
    qbt_transport_finish_close();
  } else {
    size_t budget = QBT_TTY_FIFO_BYTES;
    while (budget > 0) {
      drainShimRx();
      const uint64_t scoDropsBefore = fShim->scoTxDropped;
      const int action = fShim->nextPacket([&](uint8_t *dst, uint32_t max) -> uint32_t {
        const uint32_t cap = max < budget ? max : uint32_t(budget);
        if (!cap) return 0;
        const uint32_t got = qbt_transport_tx_take(dst, cap);
        budget -= got;
        return got;
      }, nowUs(), fObserved || fShim->voiceRxPending(),
      [&](uint8_t *dst, uint32_t max, bool *prefix) -> uint32_t {
        const uint32_t cap = max < budget ? max : uint32_t(budget);
        const uint32_t got = qbt_transport_tx_take_sco(dst, cap, prefix);
        budget -= got;
        return got;
      });
      if (fShim->scoTxDropped != scoDropsBefore && ++fScoLogs <= 32) {
        note("bt-sco: dropped %llu TX SCO frame(s) (scoMtu=%u totalDrops=%llu)",
             fShim->scoTxDropped - scoDropsBefore, fShim->scoMtu, fShim->scoTxDropped);
      }
      if (!action) break;
      if (action == 2) {
        drainShimRx();
        continue;
      }
      wakePeerForTx(p);
      if (fBootError) return;
      if (fShim->voiceTx()) {
        if (!qbt_transport_active() || hwCancelled(nullptr)) break;
        if (fObserved && !flushRx(p)) return;
        // A blocked TTY must not repeatedly select a due voice packet
        // ahead of Disconnect or ACL. Retry the wire check after RX drains.
        if (fObserved || fShim->voiceRxPending()) break;
        if (!fShim->recheckVoice(nowUs())) continue;
      }
      const uint32_t n = uint32_t(fShim->outgoingBytes());
      const auto *wire = fShim->outgoing();
      if (fShim->sawLeMaskThisFrame && fShim->leMaskCount <= 16) {
        note("bt-lemask1: LE event mask %016llx -> %016llx (sm8750-bt-lemask=%u)",
             (unsigned long long)fShim->lastLeMaskFrom,
             (unsigned long long)fShim->lastLeMaskTo, lemask ? 1u : 0u);
      }
      const uint8_t txType = n > 0 ? wire[0] : 0;
      const uint8_t h0 = txType;
      const uint8_t h1 = n > 1 ? wire[1] : 0;
      const uint8_t h2 = n > 2 ? wire[2] : 0;
      const uint8_t h3 = n > 3 ? wire[3] : 0;
      if (txType == kH4Command && n >= 4) {
        const uint16_t op = le16(wire + 1);
        if (qbt_bt_trace_enabled && fTxPackets <= 24)
          note("bt-reset-phase: HCI TX queued opcode=%04x bytes=%u", op, n - 1);
        if ((op == 0x043du || op == 0x043eu || op == 0x0428u) && ++fScoLogs <= 32) {
          if ((op == 0x043du && n >= 4u + 59u) || (op == 0x043eu && n >= 4u + 63u)) {
            const size_t base = op == 0x043du ? 0u : 4u;
            const uint8_t *cp = wire + 4;
            note("bt-sco: tx op=%04x tx=%02x rx=%02x in=%02x/%02x/%02x out=%02x/%02x/%02x lat=%u pkt=%04x",
                 op, cp[base + 10u], cp[base + 15u], cp[base + 32u], cp[base + 50u], cp[base + 46u],
                 cp[base + 37u], cp[base + 51u], cp[base + 47u], le16(cp + base + 54u), le16(cp + base + 56u));
          } else if (op == 0x0428u) {
            note("bt-sco: tx op=0428 len=%u", n - 1);
          }
        }
      }
      const int rc = portSend(p, wire, n, 1000);
      if (rc == kBtCancelled) break;  // unstarted frame stays queued for after sleep/wake
      if (!rc) fIbs.peerAsleep = false;
      if (qbt_bt_trace_enabled && !fFirstTx && !rc) {
        fFirstTx = true;
        note("bt-reset-phase: runtime UART first TX bytes=%u", n);
      }
      traceRx();
      if (rc) {
        fShim->sendFailed();
        (void)portPoll(p);
        if (observeAndStripRx(p)) {
          const uint32_t ios = detail::seRd(p, kGeniIos);
          const uint32_t geni = detail::seRd(p, kGeniStatus);
          const uint32_t txSt = detail::seRd(p, kTxFifoStatus);
          const uint32_t rxSt = detail::seRd(p, kRxFifoStatus);
          note("bt-path1: H4 TX failed (%d); type=%02x len=%u hdr=%02x%02x%02x%02x ios=%08x(cts=%u,rx=%u) "
               "geni=%08x txFifo=%08x rxFifo=%08x asleep=%u raw=%lu sco=%llu/%llu",
               rc, txType, n, h0, h1, h2, h3, ios, (ios & kIosCts) != 0, (ios & kIosRx) != 0,
               geni, txSt, rxSt, fIbs.peerAsleep ? 1u : 0u, (unsigned long)p.rawHave,
               fScoTxPackets, fScoRxPackets);
          tearDownRadio(EIO);
        } else {
          note("bt-path1: H4 TX failed (%d) after controller failure", rc);
        }
        return;
      }
      ++fTxPackets;
      if (txType == kH4Sco) ++fScoTxPackets;
      fShim->consumeForwarded(nowUs());
      (void)portPoll(p);
      traceRx();
      if (!flushRx(p)) return;
    }
    if (fShim->coex.updatePending && !fShim->txPending() && !hwCancelled(nullptr)) {
      uint8_t coexCmd[kCoexSavedCmdMax];
      const size_t coexLen = fShim->coex.buildPendingUpdate(coexCmd, sizeof(coexCmd));
      if (coexLen > 0u) {
        wakePeerForTx(p);
        if (fBootError) return;
        const int crc = portSend(p, coexCmd, uint32_t(coexLen), 1000);
        if (!crc) {
          fIbs.peerAsleep = false;
          ++fTxPackets;
          note("bt-coex: sent synthetic op=%04x len=%zu clamp=%u clamps=%u restores=%u",
               le16(coexCmd + 1), coexLen, coexClamp ? 1u : 0u,
               fShim->coex.clamps, fShim->coex.restores);
        } else {
          fShim->coex.swallowOpcode = 0u;
          note("bt-coex: synthetic op=%04x TX failed (%d)", le16(coexCmd + 1), crc);
        }
        (void)portPoll(p);
        traceRx();
        if (!flushRx(p)) return;
      }
    }
    if (__atomic_load_n(&qbt_transport_drain_waiters, __ATOMIC_ACQUIRE)) {
      const bool wireIdle = !fShim->wirePending() &&
                            !(detail::seRd(p, kGeniStatus) & kMCmdActive) &&
                            !(detail::seRd(p, kTxFifoStatus) & kTxWordsMask);
      if (wireIdle) (void)qbt_transport_wire_idle();
    }
  }
  publishStatsIfDue(p);
}

void Sm8750Bluetooth::survey()
{
  char line[360];
  const bool codecOk = codecSelfCheck(line, sizeof line);
  note("codec self check: %s", line);

  stage(1, "GCC: the QUP1 wrapper's and SE2's clocks, the SE2 clock source (read only)");
  const Clocks c = surveyClocks(load, gArgs.hwcg != 0);
  reportClocks(c);

  stage(2, "TLMM: the UART's pins, WLAN_EN, SW_CTRL, and BT_EN (read only)");
  const Pins p = surveyPins(load);
  reportPins(p);

  stage(3, "QUP1 wrapper and SE2 (read only, only when clocked; never the FIFO windows)");
  const Se s = surveySe(c, gArgs.se != 0, load);
  reportSe(s, c);

  SmmuStream m;
  if (gArgs.smmu) {
    stage(4, "SMMU: the entries of the wrapper's stream 0x423 (read only)");
    m = surveySmmu(kStreamQup2, [](uint32_t off) { return load(kSmmu + off); });
    reportSmmu(m);
  } else {
    note("stage 4: SMMU skipped (sm8750-bt-smmu=0)");
  }

  if (gArgs.spmi) {
    stage(5, "SPMI arbiter v7 check (read only; BT_EN is TLMM gpio156)");
    gWcn.rails.bound_ms = 5000;
    const bool held = !piano_wcn_pmu_lock(&gWcn.rails, 1);
    const bool spmiOk = mapSpmi();
    if (held) piano_wcn_pmu_lock(&gWcn.rails, 0);
    gWcn.rails.bound_ms = 0;
    note("SPMI arbiter: %s (version %08x, %u APIDs)", spmiOk ? "v7 ready" : "unavailable", gArbiter.version, gArbiter.count);
  } else {
    note("stage 5: SPMI arbiter skipped (sm8750-bt-spmi=0)");
  }

  // The summary (one line, also the sm8750-bt-survey property) and what it means for the next levels.
  bool pinsAsDt = true;
  for (unsigned i = kPinCts; i <= kPinRx; ++i) pinsAsDt = pinsAsDt && pinAsDt(kPins[i], decodePin(p.pin[i].cfg, p.pin[i].io));
  const PinDecode bten = decodePin(p.pin[kPinBtEn].cfg, p.pin[kPinBtEn].io);
  const int level = bten.outputEnable ? (bten.out ? 1 : 0) : 0;
  const FwRevision fw = decodeFwRevision(s.fwRevision);
  const PinDecode wlan = decodePin(p.pin[kPinWlanEn].cfg, p.pin[kPinWlanEn].io);
  const PinDecode sw = decodePin(p.pin[kPinSwCtrl].cfg, p.pin[kPinSwCtrl].io);
  snprintf(line, sizeof line,
           "bt_en %s tlmm gpio%u | wlan_en %u sw_ctrl %u | se2 %s%s | uart pins %s | smmu 0x423 %s | codec %s",
           level ? "high" : "low", kPins[kPinBtEn].gpio, wlan.out, sw.in,
           c.seOn ? "clocked" : "unclocked", s.read ? (fw.protocol == kProtoUart ? " uart" : " NOT-uart") : "",
           pinsAsDt ? "as dt" : "not as dt",
           !gArgs.smmu ? "skipped" : m.error ? "?" : !m.count ? "none" : ((m.found[0].s2cr >> 16) & 3u) == 1 ? "bypass" : "translate",
           codecOk ? "ok" : "FAILED");
  setProperty("sm8750-bt-survey", line);
  note("summary: %s", line);
  if (s.read && fw.protocol != kProtoUart)
    note("verdict: SE2 does not carry the UART protocol (protocol %u): stop", fw.protocol);
  else
    note("verdict: level 3 %s; level 2 %s", c.seOn ? "finds SE2 clocked already" : "votes SE2's clocks first",
         level == 1 ? "finds BT_EN already high (something powered the Bluetooth side)" : "raises BT_EN after the shared rails");
  stage(6, "the survey is done");
  note("level 1: %llu MMIO loads, 0 MMIO stores; %u SPMI observer reads; %u pages mapped, %u map failures", (unsigned long long)gLoads,
       gSpmiReads, gPageCount, gMapFailures);
  // The SPMI lock every kext shares (Sm8750Spmi.h): this kext's transactions and waits, and every kext's.
  sm8750spmi::format(line, sizeof line);
  note("%s", line);
  unmapAll();
}

// One climb of the ladder (at start, and after every wake), with exclusive hardware ownership; a pending sleep ends it at once (gAbort).
void Sm8750Bluetooth::levels(bool deferTransientResult)
{
  unsigned level = gArgs.level > 4 ? 4 : gArgs.level;
  gB.port.raw = nullptr;
  gB.port.rawHave = 0;
  fObserved = 0;
  fRxDecoder.reset();
  fIbs.reset();
  fBootError = EIO;
  fLastBringupRc = kBtOk;
  ++fRuns;
  note("levels 2..%u: climb %u%s", level, fRuns, fRuns > 1 ? " (after a wake)" : "");
  if (!mapWindows()) {
    stage(-200, "levels 2+: the windows could not be mapped; nothing was written");
    if (fTransport) transportResult();
    return;
  }
  if (level >= 4) {
    const char *partition = nullptr;
    int rc = Sm8750BtFwNotReady;
    for (unsigned i = 0; i < 30 && rc == Sm8750BtFwNotReady && !hwCancelled(nullptr); ++i) {
      rc = sm8750_bt_firmware_open(&partition);
      if (rc == Sm8750BtFwNotReady)
        for (unsigned t = 0; t < 10 && !hwCancelled(nullptr); ++t) IOSleep(100); // no-poll-exempt: bounded 1 s retry wait for firmware partition readiness
    }
    if (rc) {
      note("level 4 not run: no firmware partition (%d: %s); %s", rc, sm8750_bt_firmware_error(rc),
           fTransport ? "level 5 refused before power/UART" : "continuing only to level 3");
      if (fTransport) {
        stage(-500, "bt-path3: firmware unavailable; no power/UART/controller attempted");
        transportResult();
        return;
      }
      level = 3;
    }
  }
  const bool haveAddress = level >= 4 && gArgs.addr && readAddress();
  if (level >= 4) note("level 4: %s", haveAddress ? "a private address is in this ADT: it will be set (never logged)"
                                                  : gArgs.addr ? "no usable private address in this ADT: the NVM's default stays"
                                                               : "sm8750-bt-addr=0: the NVM's default stays");
  if (fTransport && !haveAddress) {
    stage(-500, "bt-path1: controller identity unavailable; bring-up refused");
    transportResult();
    return;
  }
  const Options o = bringupOptions(level, haveAddress);
  stage(200, "level 2: the shared rails and BT_EN");
  int rc = powerOn(gB, gHw, o);
  reportPower(gB.power);
  writeSummary("level 2");
  if (rc) {
    stage(gB.power.step, rc == kBtStopped ? "level 2 stopped here on request" : "level 2 stopped here");
    if (rc != kBtStopped)
      note("level 2: FAILED at step %d (%s): BT_EN low, the rails put; nothing above this level ran", -gB.power.step,
           bringupErrorName(rc));
  }
  if (!rc && level >= 3) {
    stage(300, "level 3: the UART (clocks, source, engine, loopback, pins)");
    rc = uartUp(gB, gHw, o);
    reportUart(gB.uart, gB.port);
    writeSummary("level 3");
    if (rc) {
      stage(gB.uart.step, rc == kBtStopped ? "level 3 stopped here on request" : "level 3 stopped here");
      if (rc != kBtStopped)
        note("level 3: FAILED at step %d (%s): the UART stopped, BT_EN low, clocks and rails back", -gB.uart.step, bringupErrorName(rc));
    }
  }
  if (!rc && level >= 4) {
    stage(400, "level 4: the controller (HCI over the UART)");
    rc = controllerUp(gB, gHw, o, gFwIo, gNvm, sizeof gNvm);
    reportSetup(gB.setup, gB.port, haveAddress);
    writeSummary("level 4");
    fwDrop();
    sm8750_bt_firmware_close();
    if (rc && rc != kBtStopped) stage(-401, "level 4 stopped before the controller was set up");
  }
  memset(gAddress, 0, sizeof gAddress);
  gB.up = !rc;
  char state[160];
  snprintf(state, sizeof state, "level %u %s step %d%s%s", level, !rc ? "up" : rc == kBtStopped ? "stopped" : "FAILED",
           !rc ? (level >= 4 ? gB.setup.step : level >= 3 ? gB.uart.step : gB.power.step) : sm8750_bt_stage, rc ? " " : "",
           rc ? bringupErrorName(rc) : "");
  setProperty("sm8750-bt-state", state);
  note("state: %s; rails %#x", state, piano_wcn_load(&piano_wcn_rails_state));
  if (!rc) stage(int32_t(level * 100 + 99), "the ladder reached its level");
  fLastBringupRc = rc;
  fBootError = !rc && level == 4 && gB.setup.step == kStepLocalVersion ? 0 : EIO;
  if (fTransport) {
    if (fBootError) {
      Options offOpts = bringupOptions(4, false);
      offOpts.release = offOpts.release || deferTransientResult;
      safeOff(gB, gHw, offOpts);
    }
    if (!deferTransientResult || !fBootError || !isTransientWakeError(rc)) transportResult();
  }
}

void Sm8750Bluetooth::run()
{
  auto finishRunUnlocked = [&]() {
    if (fLock) {
      IOLockLock(fLock);
      fThreadRunning = false;
      IOLockWakeup(fLock, &fThreadRunning, false);
      IOLockUnlock(fLock);
    }
  };
  if (gArgs.delay) {
    note("waiting %u s", gArgs.delay);
    for (uint32_t ms = 0; ms < gArgs.delay * 1000 && !hwCancelled(nullptr); ms += 100) IOSleep(100);
  }
  if (hwCancelled(nullptr) || (gArgs.level == 5 && !startTransport())) {
    finishRunUnlocked();
    return;
  }
  if (qbt_bt_wait_baseline) {
    note("bt-reset-baseline-v1: waiting for saved baseline");
    qbt_transport_wait_for_baseline();
    note("bt-reset-baseline-v1: released");
  }
  if (qbt_bt_trace_enabled) note("bt-reset-phase: delayed hardware survey begin");
  survey();
  if (gArgs.level < 2 || hwCancelled(nullptr)) {
    unmapRegion(gCore);
    unmapRegion(gCnfg);
    unmapRegion(gObsv);
    finishRunUnlocked();
    return;
  }
  IOLockLock(fLock);
  fWant = !fSuspended && !fStopping;
  for (;;) {
    while (!fStopping &&
           (fSuspended || fHardwareBusy || (!fWant && !fPowerRequest && !fPowerOffRequest && (!fTransport || fBootError)))) {
      if (fTransport && !qbt_transport_active()) {
        if (fSessionActive) {
          fShim->resetSession();
          publishVoiceSummary();
          fSessionActive = false;
        }
        qbt_transport_finish_close();
      }
      IOLockSleep(fLock, &fWant, THREAD_UNINT);
    }
    if (fStopping) break;
    if (fPowerOffRequest) {
      fPowerOffRequest = false;
      tearDownRadio(ENETDOWN, 0);
      continue;
    }
    if (fWant) {
      fWant = false;
      fPowerRequest = false;
      const bool deferTransient = fWakeRetriesLeft > 0;
      if (qbt_bt_trace_enabled) note("bt-reset-phase: hardware bring-up begin");
      fHardwareBusy = true;
      IOLockUnlock(fLock);
      levels(deferTransient);
      IOLockLock(fLock);
      fHardwareBusy = false;
      IOLockWakeup(fLock, &fHardwareBusy, false);
      if (fStopping || hwCancelled(nullptr)) continue;
      if (fBootError && fWakeRetriesLeft > 0 && isTransientWakeError(fLastBringupRc)) {
        const unsigned retryNo = (kWakeRetryMax - fWakeRetriesLeft) + 1u;
        --fWakeRetriesLeft;
        const uint32_t backoffMs = wakeRetryBackoffMs(retryNo);
        note("wake re-init transient failure (%d: %s); retry %u/%u in %u ms",
             fLastBringupRc, bringupErrorName(fLastBringupRc), retryNo, kWakeRetryMax, backoffMs);
        fWant = true;
        if (fTransport) qbt_transport_boot_pending();
        IOLockUnlock(fLock);
        for (uint32_t ms = 0; ms < backoffMs && !hwCancelled(nullptr); ms += 25u) IOSleep(25u); // no-poll-exempt: bounded exponential backoff for wake retry
        IOLockLock(fLock);
        if (fStopping || fSuspended || hwCancelled(nullptr)) {
          fWakeRetriesLeft = 0;
          continue;
        }
      } else {
        fWakeRetriesLeft = 0;
      }
      if (qbt_bt_trace_enabled) note("bt-reset-phase: hardware bring-up end error=%d", fBootError);
    }
    // A BlueTool request on an initialized controller only acknowledges the
    // current result. It never races or repeats firmware download.
    if (fPowerRequest) {
      fPowerRequest = false;
      transportResult();
    }
    bool slept = false, fastYield = false;
    if (fTransport && !fBootError && gB.up && !__atomic_load_n(&gAbort, __ATOMIC_ACQUIRE)) {
      const uint32_t obs = fUartIrq.wake.load();
      const uint64_t rxBefore = gB.port.rxBytes, txBefore = fTxPackets,
                     txBytesBefore = gB.port.txBytes, shimBefore = fShimRxDelivered;
      fHardwareBusy = true;
      IOLockUnlock(fLock);
      pump();
      IOLockLock(fLock);
      fHardwareBusy = false;
      IOLockWakeup(fLock, &fHardwareBusy, false);
      if (fStopping || hwCancelled(nullptr)) continue;
      const bool rxPending = !fBootError && gB.uart.clocked && (detail::seRd(gB.port, kRxFifoStatus) & kRxWordsMask) != 0;
      const bool drainPending = __atomic_load_n(&qbt_transport_drain_waiters, __ATOMIC_ACQUIRE) != 0;
      const bool attached = qbt_transport_active();
      const bool waitingForRx = attached && fShim->waitingForVoiceRx(fObserved != 0);
      const bool txWork = attached && fShim->hasTxWork(fObserved != 0);
      const bool coexReady = attached && fShim->coex.updatePending && !fShim->coex.swallowOpcode && !fShim->txPending();
      const bool idle = !fStopping && !fWant && !fPowerRequest && !fPowerOffRequest && !fSuspended && !fBootError &&
                        !__atomic_load_n(&gAbort, __ATOMIC_ACQUIRE) &&
                        !gB.port.rawHave && !qbt_transport_tx_pending() && !drainPending &&
                        !txWork && !waitingForRx && !fShim->hasDrainableRx() && !coexReady &&
                        !(attached && fShim->voice.queued()); // timed SCO work uses the existing 1 ms fallback
      slept = fUartIrq.sleepIfIdle(idle, obs, rxPending);
      const bool rxNow = !slept && !fSuspended && gB.uart.clocked &&
                         (detail::seRd(gB.port, kRxFifoStatus) & kRxWordsMask) != 0;
      // Never put stalled/backpressured shim RX buffers into fastYield: let IOSleep(1) pace retries.
      fastYield = !slept && (gB.port.rxBytes != rxBefore || fTxPackets != txBefore || gB.port.txBytes != txBytesBefore ||
                             fShimRxDelivered != shimBefore || txWork || coexReady ||
                             fStopping || fWant || fPowerRequest || fPowerOffRequest || fSuspended ||
                             fUartIrq.wake.load() != obs ||
                             (rxNow && gB.port.rawHave < gB.port.rawCap));
    }
    if (!slept && !fStopping) {
      IOLockUnlock(fLock);
      if (!fastYield) IOSleep(1); // no-poll-exempt: GeniUart.h polled fallback if IRQ unattached, draining TX, or RX-backpressured
      IOLockLock(fLock);
    }
  }
  if (gB.up) tearDownRadio(ENETDOWN);
  fThreadRunning = false;
  IOLockWakeup(fLock, &fThreadRunning, false);
  IOLockUnlock(fLock);
}

void Sm8750Bluetooth::tearDownRadio(int err, int powerResult, bool releaseRails)
{
  gB.port.txWait = nullptr;
  gB.port.txWaitCtx = nullptr;
  fUartIrq.mask(true);
  Options offOpts = bringupOptions(gArgs.level, false);
  offOpts.release = offOpts.release || releaseRails;
  safeOff(gB, gHw, offOpts);
  gB.port.raw = nullptr;
  gB.port.rawHave = 0;
  fObserved = 0;
  fRxDecoder.reset();
  fIbs.reset();
  fBootError = err;
  fUartSuspended = false;
  setProperty("sm8750-bt-host-ready", false);
  if (fTransport) {
    fShim->resetController();
    publishVoiceSummary();
    fSessionActive = false;
    qbt_transport_power_result(false, powerResult >= 0 ? powerResult : err, nullptr, kOperBaud);
    qbt_transport_finish_close();
  }
}

// Off: whatever runs stops at its next poll, then everything this driver holds is let go (BtBringup.h safeOff). Synchronous: the
// engine's cancels, one SPMI write, the vote word and at most six rail transactions.
void Sm8750Bluetooth::quiesce(const char *why, bool releaseRails)
{
  __atomic_store_n(&gAbort, true, __ATOMIC_RELEASE);
  IOLockLock(fLock);
  while (fHardwareBusy) IOLockSleep(fLock, &fHardwareBusy, THREAD_UNINT);
  const bool wasUp = gB.up;
  tearDownRadio(ENETDOWN, -1, releaseRails);
  fSuspended = true;
  __atomic_store_n(&gAbort, false, __ATOMIC_RELEASE);
  IOLockUnlock(fLock);
  note("%s: the radio is off (%s; BT_EN low, the UART stopped, the clock votes and the rails let go, release=%u; rails state %#x)", why,
       wasUp ? "it was up" : "it was not up", unsigned(releaseRails || gArgs.release != 0),
       piano_wcn_load(&piano_wcn_rails_state));
}

IOReturn Sm8750Bluetooth::setPowerState(unsigned long state, IOService *)
{
  if (!fLock || gArgs.level < 2) return sm8750power::kAckNow;
  if (state == sm8750power::kOff) {
    __atomic_store_n(&gAbort, true, __ATOMIC_RELEASE);
    IOLockLock(fLock);
    while (fHardwareBusy) IOLockSleep(fLock, &fHardwareBusy, THREAD_UNINT);
    if (fSuspended) {
      __atomic_store_n(&gAbort, false, __ATOMIC_RELEASE);
      IOLockUnlock(fLock);
      return sm8750power::kAckNow;
    }
    const bool forceOff = (gArgs.sleepOff != 0);
    if (sleepMode(fTransport && !fBootError, gB.up, gB.power.high, gB.power.railsHeld, gB.port.baud, forceOff) == SleepMode::kParkUart) {
      fUartIrq.mask(true);
      const int rc = uartSuspend(gB, gHw);
      if (rc == kBtOk) {
        fSuspended = true;
        fUartSuspended = true;
        __atomic_store_n(&gAbort, false, __ATOMIC_RELEASE);
        const size_t buffered = gB.port.rawHave;
        IOLockUnlock(fLock);
        note("system sleep: UART parked at %u baud (BT_EN high, rails %#x kept, %zu RX bytes buffered)", gB.port.baud,
             piano_wcn_load(&piano_wcn_rails_state), buffered);
        return sm8750power::kAckNow;
      }
    }
    IOLockUnlock(fLock);
    quiesce("system sleep", forceOff);
    return sm8750power::kAckNow;
  }
  IOLockLock(fLock);
  while (fHardwareBusy) IOLockSleep(fLock, &fHardwareBusy, THREAD_UNINT);
  if (fSuspended) {
    if (fUartSuspended) {
      fUartSuspended = false;
      fHardwareBusy = true;
      const Options opts = bringupOptions(4, false);
      IOLockUnlock(fLock);
      // Do not hold fLock across blocking uartResume() polls/delays; keep fSuspended=true
      // and fHardwareBusy=true until uartResume() finishes so run() cannot call pump().
      const int rc = uartResume(gB, gHw, opts);
      IOLockLock(fLock);
      fHardwareBusy = false;
      IOLockWakeup(fLock, &fHardwareBusy, false);
      if (fStopping) {
        IOLockUnlock(fLock);
        return sm8750power::kAckNow;
      }
      fSuspended = false;
      if (rc == kBtOk) {
        fIbs.peerAsleep = (gArgs.ibs != 0);
        fIbs.waitingAck = false;
        uint32_t rb = 0;
        (void)fUartIrq.bindAndAttach(gWin[kWinSe].va, rb);
        fUartIrq.kick();
        const uint32_t ios = gB.uart.ios;
        const uint32_t baud = gB.port.baud;
        IOLockUnlock(fLock);
        note("system wake: UART restored at %u baud (IOS %08x, BT_EN high, rails %#x)", baud, ios,
             piano_wcn_load(&piano_wcn_rails_state));
        return sm8750power::kAckNow;
      }
      tearDownRadio(EIO);
      fWant = true;
      fBootError = EAGAIN;
      const unsigned retriesLeft = kWakeRetryMax;
      fWakeRetriesLeft = retriesLeft;
      if (fTransport) qbt_transport_boot_pending();
      fUartIrq.kick();
      IOLockUnlock(fLock);
      note("system wake: UART resume FAILED (%d: %s); radio off, retrying bring-up (retries=%u)",
           rc, bringupErrorName(rc), retriesLeft);
      return sm8750power::kAckNow;
    }
    fSuspended = false;
    fWant = true;
    fBootError = EAGAIN;
    fWakeRetriesLeft = gArgs.sleepOff ? kWakeRetryMax : 0u;
    if (fTransport) qbt_transport_boot_pending();
    fUartIrq.kick();
    note("wake: the ladder climbs again to level %u (retries=%u)", gArgs.level > 4 ? 4 : gArgs.level, fWakeRetriesLeft);
  }
  IOLockUnlock(fLock);
  return sm8750power::kAckNow;
}

void Sm8750Bluetooth::systemWillShutdown(IOOptionBits specifier)
{
  if (fLock && gArgs.level >= 2) quiesce("shutdown or restart");
  IOService::systemWillShutdown(specifier);
}
