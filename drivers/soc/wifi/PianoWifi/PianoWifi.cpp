// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi: the Qualcomm WCN7850 (Hamilton 2.0, 17cb:1107) Wi-Fi of muyu (SM8635 cliffs, PCIe0) for macOS 27, native at EL1. Design, ladder and test plan:
// Facts and their sources: WifiHw.h. This is level 1 only:
//   piano-wifi=1   a read-only survey of what the boot stages left of the Wi-Fi path, logged as "PianoWifi: ..." lines: the PCIe0 and
//                  PHY power domains, block resets, branch clocks and their votes (GCC), the PHY's reference clock gate (TCSR), the
//                  WLAN_EN / SW_CTRL / PERST# / CLKREQ# / WAKE# pins (TLMM), the controller (PARF, DBI, iATU) and the PHY (PCS) only
//                  when they are powered and clocked, the SMMU stream-match entries of streams 0x1400/0x1401, the RPMh resources
//                  of the PMU's and the PHY's supplies (the AOP command database, memory). Nothing is written: every MMIO access of
//                  this level is a load (WifiSurvey.h has no store at all); the endpoint's configuration space is never read.
//   piano-wifi-spmi=1  adds the supplies' PMIC regulators and the BT_EN / sleep clock pins over the SPMI arbiter's observer channel:
//                  the only stores are the observer channel's read commands (as PianoPower's and PianoInput's read-only levels),
//                  never a PMIC register. Off by default, so piano-wifi=1 alone stores nothing at all.
//   piano-wifi=2   power: the six PMU rails by RPMh (mode NPM, the voltage piano's DT asks for, enable) with the PMIC read back
//                  before and after, PERST# low, CLKREQ# to its PCIe function, WLAN_EN low 150 ms then high, the PMU's 50 ms,
//                  SW_CTRL read. The PHY's two LDOs (one of them the UFS PHY's PLL) are read, never voted.
//   piano-wifi=3   the link: the GDSCs, the RCG sources, the branch votes (under PianoA830's GCC vote lock), the TCSR reference
//                  gate, the block resets, the PARF set-up, the QMP v6 PHY sequence, the BDF-to-SID entry of the endpoint, the root
//                  port, PERST# released, the LTSSM, L0, the configuration window, `17cb:1107`, the memory window, BAR0, and the
//                  SMMU stream 0x1401 through a bypass context bank.
//   piano-wifi=4   MHI: the DMA window, the MHI registers in BAR0, `image/kiwi/amss20.bin` read at run time from the tablet's own
//                  modem_a, BHI (the boot loader), the MHI contexts, BHIe (the rest of the image), mission mode.
//   piano-wifi=5   QMI: the chip's two IPC router channels over MHI, the router itself, and the WLAN firmware's QMI service — the
//                  radio's and the chip's capability, the indication registration, the host capability, the firmware's memory
//                  regions answered out of the same window, the regulatory database and the China-region board file in 6 KiB
//                  segments, the PHY and auxiliary microcodes by address, the trace configuration, and the firmware's ready
//                  indication. Every file is read at run time from the tablet's own modem_a.
//   piano-wifi=6   the station's first half: the copy engine's rings over BAR0 (the pipes level 5 described to the firmware),
//                  the host transport's handshake (its ready message, the firmware's message interface connected, set-up
//                  complete), that interface's service-ready and ready events, the host's initialisation with this chip's
//                  resource configuration, a station virtual device, and then a **passive scan**: the networks it finds are
//                  logged (the address masked unless piano-wifi-bssid=1) and published as the property piano-wifi-scan, which
//                  PianoWifiEthernet's en0 and tooling/native/piano-wifi read. The scan is stopped and the virtual device
//                  deleted before the level ends. No association, no keys and no data path: those are levels 7 and 8.
//                  piano-wifi=6 implies the mode message of level 5 (the firmware's radio must be running), so it switches
//                  piano-wifi-mode on by itself.
// Levels are cumulative and each one stops the ladder where it fails, leaving WLAN_EN low and PERST# asserted. Other arguments:
// piano-wifi-delay=S (wait S seconds first, default 0), piano-wifi-repeat=S with piano-wifi-samples=N (resample the MMIO part every
// S s, N times, default 3, one summary line each), piano-wifi-hwcg=1 (count a hardware-gated, voted branch under HW_CTL that reads
// CLK_OFF as running), piano-wifi-smmu=0 / piano-wifi-cmddb=0 (skip those reads), piano-wifi-gen=N (the target link speed, default
// 2), piano-wifi-physeq=0 (only the PHY sequence's frame writes), piano-wifi-rcg=0 (leave the aux/rchng sources alone),
// piano-wifi-blind=0 (hardcoded off), piano-wifi-release=0 (hardcoded off), piano-wifi-stop=N (return after step N),
// piano-wifi-dma=M (DMA window in MiB; default 128 with IOVA / 64 without at level >= 5, 24 at level < 5),
// piano-wifi-fwtimeout=MS (the deadline of each MHI phase, default 20000), piano-wifi-qmitimeout=MS (the deadline of each level 5
// step, default 10000), piano-wifi-iova=1 (give the endpoint's stream a translating context bank whose 32-bit window maps the DMA
// window, instead of the bypass bank of level 3: the only way to hand this chip a 32-bit address, since piano's XNU memory is all
// above 4 GiB), piano-wifi-mode=1 (level 5 also sends the firmware's options, the host's copy-engine configuration and the mode,
// which is level 6's doorway), piano-wifi-shadow=1 (the shadow register list in that configuration),
// piano-wifi-wmitimeout=MS (the deadline of each level 6 step, default 10000), piano-wifi-scanwait=MS (how long the scan itself
// may take, default 12000), piano-wifi-l6pre=N (the radio's set-up between the firmware's ready event and level 6's virtual
// device, default kPreDailyDefault = 9892799: bit 0 the hardware mode, 1 the radio's six parameters, 2 the channel list of its regulatory event,
// 3 a device address that is never all zeros, 4 wait for that event first, 5 pace the commands apart, 6 no scan at all — docs
// §10.27) with piano-wifi-l6regwait/l6pace/l6hold (2000, 50, 8000 ms),
// piano-wifi-short=1 (level 6 only: request channels 1, 6 and 11 where allowed),
// piano-wifi-batch=1 (levels 6 and 7 with band=0: scan the 2.4 GHz list in groups of at most three),
// piano-wifi-compare=1/2/3 (1, 6, 11: separate 350 ms, combined 350 ms or combined 150 ms), 4 (1, 11, 6 at 350 ms),
// piano-wifi-first=N (scan this allowed 2.4 GHz channel first), piano-wifi-l7target=t<32 hex digits>
// (level 7 only: select a single WPA2 AP by its SSID+BSSID digest, no keys or saved profile),
// piano-wifi-band=N (1 both bands, 0 only 2.4 GHz), piano-wifi-bssid=1 (print a network's whole
// address in the log instead of its first three bytes), piano-wifi-noc=0 (no PCIe NoC vote), and level 4's four switches of the
// 2026-11-12 fourth round (WifiPbl.h, docs §10.23), each the A/B of a default: piano-wifi-socreset=0 (no chip power-on reset before
// BHI), piano-wifi-msi=0 (MSI left off), piano-wifi-ctxearly=1 (the MHI context registers before the doorbell too),
// piano-wifi-ras=0 (no TLP counters). After wifi-4a (2026-11-12: mission mode at 477 ms, then the firmware's crash dump
// environment 2 s later while one console line held this thread; docs §10.24), three more, each the A/B of a default:
// piano-wifi-rddm=0 (no crash dump: by default the dump's segments are given to the chip before the boot, as the MHI host does,
// and read back and decoded when the firmware dies), piano-wifi-defer=0 (every line printed when it happens: by default the lines
// from the boot loader's doorbell to the end of the ladder are held in memory and printed afterwards, so that the console never
// stalls the host while the firmware waits for it; since the sixth round a helper thread prints them at every phase change and
// within a second), piano-wifi-wake=0 (no device wake doorbell at mission mode), and piano-wifi-deadline=MS (the hard deadline of
// each of levels 4, 5 and 6, default 60000). Default is piano-wifi=8 (piano-wifi=0 declines in probe() and maps nothing).
//
// Power (package/include/Sm8750PowerContract.h): the radio is off unless piano-wifi>=2, since nothing below that level votes a
// rail or releases PERST#. From level 2 on the driver joins the power tree, and its only power state change is to stop the
// radio on a suspend: the scan is stopped, the virtual device deleted, the copy engine's rings disabled, WLAN_EN taken low and
// PERST# asserted. The rails stay voted (Bluetooth shares them); wake restart behavior is controlled by sleepOff. The stop waits for the ladder's own
// thread instead of racing it, so setPowerState answers with a deadline and acknowledges when it is done.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>   // gIODTPlane: /chosen/mac-address-wifi0
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <Sm8750PowerContract.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#include <sys/kern_control.h>
#include <sys/kpi_mbuf.h>
#include "PianoWifiNet.h"
#include "PianoWifiRadio.h"
#include "SmmuStream.h"
#include "WifiAwdlBridge.h"
#include "WifiBa.h"
#include "WifiBringup.h"
#include "WifiChannels.h"
#include "WifiDp.h"
#include "WifiFirmware.h"
#include "WifiLink.h"
#include "WifiMhi.h"
#include "WifiNet.h"
#include "WifiPbl.h"
#include "WifiProfile.h"
#include "WifiRddm.h"
#include "WifiSmmuWindow.h"
static_assert(pianowifi::kWifiSmmuCbGranule == pianowifi::kWifiIommuGranule,
              "Wi-Fi SMMU context-bank and IOVA granules must match");
#include <Sm8750SmmuLock.h>
#include "WifiSta.h"
#include "WifiNameScan.h"
#include "WifiRetryPolicy.h"
#include "WifiAssocSnapshot.h"
#include "WifiPs.h"
#include "WifiScanPolicy.h"
#include "WifiUserControl.h"
#include "WifiSurvey.h"
#include "WifiWlfw.h"
#define PIANO_WCN_RAILS_KERNEL
#include <PianoWcnRails.h>   // the PMU's six rails, shared with PianoBluetooth

using namespace pianowifi;

namespace { WifiUserControl gUserControl; WifiBootPower gBootPower; }

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
volatile int32_t piano_wifi_stage = 0;
// WifiProfileFile.c: the join profile out of its root-only file (0, ENOENT for no file, else the reason in *problem).
int piano_wifi_profile_read_file(struct piano_wifi_profile *out, struct piano_wifi_profile_stamp *stamp, const char **problem);
int piano_wifi_profile_file_stamp(struct piano_wifi_profile_stamp *stamp);
// XNU's (osfmk/arm64): the bytes left on the current thread's kernel stack (or the interrupt stack it is on).
vm_offset_t ml_stack_remaining(void);
// ArmCpu (ARMPlatformStandIn): GICv3 SPI attach/enable for DesignWare iMSI (SPI 141, INTID 173, level-high).
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback,
                           uint64_t *router);
IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled);
}

namespace {

struct Args {
  uint32_t level, spmi, smmu, cmddb, hwcg, delay, repeat, samples;
  uint32_t gen, physeq, rcg, blind, release, stop, dmaMib, fwTimeoutMs;
  uint32_t iova, mode, shadow, l6dp, hwcc, qmiTimeoutMs;
  uint32_t wmiTimeoutMs, scanWaitMs, band, bssid, shortScan, batchScan;
  uint32_t l6pre, l6regwait, l6pace, l6hold;
  uint32_t noc, socreset, msi, irq, msiMode, msiWatchdogMs, dpMsi, ctxearly, ras;
  uint32_t rddm, q6dump, rxdmaDiag, q6peek, dpFull23, pmkSleepClk, defer, wake;
  uint32_t deadlineMs;
  uint32_t l7, l7wait, l7hold, l7tries, l7scans, l7frame, l7step, l7file, l7cands;
  bool nativeBoot, currentJoinReceipt;
  char l7Target[36];
  bool l7Probe;
  uint32_t l8, l8status, l8blocks, l8tracems;
  uint32_t sleepOff, rejoin, dropTest, clientWaitMs, l2Sleep, m3Sleep, coherent, parkEvent;
  uint32_t aspm, csum, tso, awdl;
  uint32_t restart, restartCap, crashTest, fastRestart, haltWatch, en0, ps, psIdleMs, psTxExit, l8stats, bgScanS, phy, apple80211;
  uint32_t rxba, reoPool, kickoutEnds, pollUs;
  uint32_t cal, fwlog, mlo, qmiStock, w53, w54, wmiInitExt, l6rxsel, rxHash, rxHashPdev, rxHashPostVdev;
  char country[3];   // piano-wifi-country=XX: the radio's country; empty keeps the firmware's own domain
};
Args gArgs;
// The country every pass of the ladder puts the radio in: piano-wifi-country's, then the last one a SET 51 of the
// front end had the firmware confirm (a restart's pass asks for it again). Only the radio's thread writes it.
char gCountryWanted[3];

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}

void readArgs()
{
  gArgs.level = bootArg("piano-wifi", 8);
  gArgs.spmi = bootArg("piano-wifi-spmi", 0);
  gArgs.smmu = bootArg("piano-wifi-smmu", 1);
  gArgs.cmddb = bootArg("piano-wifi-cmddb", 1);
  gArgs.hwcg = bootArg("piano-wifi-hwcg", 0);
  gArgs.delay = bootArg("piano-wifi-delay", 0);
  if (gArgs.delay > 600) gArgs.delay = 600;
  gArgs.repeat = bootArg("piano-wifi-repeat", 0);
  if (gArgs.repeat > 3600) gArgs.repeat = 3600;
  gArgs.samples = bootArg("piano-wifi-samples", 3);
  if (gArgs.samples > 100) gArgs.samples = 100;
  gArgs.gen = bootArg("piano-wifi-gen", kDefaultGen);
  if (!gArgs.gen || gArgs.gen > kMaxGen) gArgs.gen = kDefaultGen;
  gArgs.physeq = bootArg("piano-wifi-physeq", 1);
  gArgs.rcg = bootArg("piano-wifi-rcg", 1);
  gArgs.blind = 0;   // Shared rail changes require a valid PMIC reading.
  gArgs.release = 0; // The platform shares DRV votes with consumers outside the WCN PMU.
  gArgs.stop = bootArg("piano-wifi-stop", 0);
  uint32_t iovaOverride = 0;
  const bool hasIovaOverride = PE_parse_boot_argn("piano-wifi-iova", &iovaOverride, sizeof(iovaOverride));
  gArgs.iova = iovaEnabled(gArgs.level, hasIovaOverride, iovaOverride) ? 1u : 0u;
  // Level 5 needs the firmware's regions, the two microcodes and the router's buffers in the same window as level 4's image.
  const uint32_t dmaDefault = (gArgs.level >= 5 ? (gArgs.iova ? kDmaWindowBytesL5 : (64u << 20)) : kDmaWindowBytes) >> 20;
  gArgs.dmaMib = bootArg("piano-wifi-dma", dmaDefault);
  if (gArgs.dmaMib < 12 || gArgs.dmaMib > 128) gArgs.dmaMib = dmaDefault;
  gArgs.dmaMib &= ~1u;   // whole 2 MiB blocks: the window's own mapping (piano-wifi-iova) maps it in blocks of that size
  gArgs.fwTimeoutMs = bootArg("piano-wifi-fwtimeout", 20000);
  if (gArgs.fwTimeoutMs < 1000 || gArgs.fwTimeoutMs > 60000) gArgs.fwTimeoutMs = 20000;
  // Level 6 needs the firmware's radio running, which is what level 5's last three messages do.
  gArgs.mode = bootArg("piano-wifi-mode", gArgs.level >= 6 ? 1 : 0);
  gArgs.shadow = bootArg("piano-wifi-shadow", gArgs.level >= 6 ? 1 : 0);
  gArgs.l6dp = bootArg("piano-wifi-l6dp", 1);
  // Default hwcc=1, as the stock driver programs it (hal_cookie_conversion_reg_cfg_generic_be). The earlier default of 0 was
  // a precaution for the unpopulated SPT pages, but every hwcc=0 run (Boot 58A..59B) asserted in the Level 6 scan while all
  // 17 comparable hwcc=1 runs finished it (tools/wifi/boot/wifi-boot-matrix.py). piano-wifi-hwcc=0 stays available for A/B.
  gArgs.hwcc = bootArg("piano-wifi-hwcc", 1);
  gArgs.qmiTimeoutMs = bootArg("piano-wifi-qmitimeout", kWlfwTimeoutMs);
  if (gArgs.qmiTimeoutMs < 1000 || gArgs.qmiTimeoutMs > 60000) gArgs.qmiTimeoutMs = kWlfwTimeoutMs;
  gArgs.wmiTimeoutMs = bootArg("piano-wifi-wmitimeout", kWmiTimeoutMs);
  if (gArgs.wmiTimeoutMs < 1000 || gArgs.wmiTimeoutMs > 60000) gArgs.wmiTimeoutMs = kWmiTimeoutMs;
  gArgs.scanWaitMs = bootArg("piano-wifi-scanwait", kScanWaitMsDefault);
  if (gArgs.scanWaitMs < 1000 || gArgs.scanWaitMs > 60000) gArgs.scanWaitMs = kScanWaitMsDefault;
  gArgs.band = bootArg("piano-wifi-band", 1);
  gArgs.shortScan = bootArg("piano-wifi-short", 0);
  gArgs.batchScan = bootArg("piano-wifi-batch", 0);
  gArgs.bssid = bootArg("piano-wifi-bssid", 0);
  // piano-wifi-l6pre=N: which of the radio's set-up steps level 6 does between the firmware's ready event and its virtual
  // device (P22, docs section 10.27). Bit 0 the hardware mode, 1 the radio's six parameters, 2 the channel list, 3 a usable
  // virtual-device address, 4 wait for the regulatory event first, 5 pace the commands apart, 6 no scan (hold after the
  // virtual device instead, so that a death cannot be blamed on the scan). Default: everything but the last.
  gArgs.l6pre = bootArg("piano-wifi-l6pre", kPreDailyDefault);
  gArgs.w53 = bootArg("piano-wifi-w53", 0) ? 1u : 0u;
  gArgs.w54 = bootArg("piano-wifi-w54", 0);
  gArgs.wmiInitExt = bootArg("piano-wifi-wmiinit-ext", 16);
  gArgs.fwlog = bootArg("piano-wifi-fwlog", 0);
  gArgs.mlo = bootArg("piano-wifi-mlo", 1) != 0 ? 1u : 0u;
  gArgs.qmiStock = bootArg("piano-wifi-qmi-stock", 1) == 1 ? 1u : 0u;
  gArgs.l6rxsel = bootArg("piano-wifi-l6rxsel", uint32_t(HttRxSelMode::Kiwi112));
  if (gArgs.l6rxsel > uint32_t(HttRxSelMode::Qwz68)) gArgs.l6rxsel = 0;
  gArgs.rxHash = bootArg("piano-wifi-rxhash", uint32_t(WmiRxHashMode::KiwiGro));
  if (gArgs.rxHash > uint32_t(WmiRxHashMode::KiwiGro)) gArgs.rxHash = 0;
  gArgs.rxHashPdev = bootArg("piano-wifi-rxhash-pdev", kWmiPdevIdSoc);
  if (gArgs.rxHashPdev > 2u) gArgs.rxHashPdev = kWmiPdevIdSoc;
  gArgs.rxHashPostVdev = bootArg("piano-wifi-rxhash-postvdev", 1) == 1 ? 1u : 0u;
  gArgs.l6regwait = bootArg("piano-wifi-l6regwait", kPreRegWaitMsDefault);
  gArgs.l6pace = bootArg("piano-wifi-l6pace", kPrePaceMsDefault);
  gArgs.l6hold = bootArg("piano-wifi-l6hold", kPreHoldMsDefault);
  // piano-wifi-noc=0: no vote for the PCIe NoC's bus clock manager (SN4) before level 3's clocks (the A/B test of docs §10.21)
  gArgs.noc = bootArg("piano-wifi-noc", 1);
  // The fourth round's alignments with the chip's own host (docs §10.23, WifiPbl.h), each on by default and each with its A/B:
  // piano-wifi-socreset=0: no chip-side power-on reset before BHI (the whole recipe of ath12k's power-up and its BHIe vector words;
  //   since docs §10.24 the MHI host's own receive-vector clear runs either way, as the crash dump's table follows it);
  gArgs.socreset = bootArg("piano-wifi-socreset", 1);
  // piano-wifi-msi=0: the endpoint's MSI left off (by default one vector into a sink page of the DMA window, as the host boots it);
  gArgs.msi = bootArg("piano-wifi-msi", 1);
  // piano-wifi-irq=1 (daily default): MSI event-driven wakeup; explicit =0 keeps polled waitForTx().
  gArgs.irq = bootArg("piano-wifi-irq", 1) ? 1u : 0u;
  // piano-wifi-msi-mode: 0 = legacy DW iMSI SPI 141 (INTID 173), 1 = SM8635 int_global_int SPI 140 (INTID 172),
  // 2 = SM8635 native GICv3 MBI (daily default; GICD_SETSPI_NSR 0x17110040, edge-rising INTID 800..831; fails closed if MBIS==0).
  gArgs.msiMode = bootArg("piano-wifi-msi-mode", kWifiMsiModeMbi);
  if (gArgs.msiMode > kWifiMsiModeMbi) gArgs.msiMode = kWifiMsiModeLegacySpi141;
  // piano-wifi-msi-watchdog-ms: idle safety watchdog (ms) when native GICv3 MBI (mode 2) and DP SRNG MSIs are live
  // (default 250 -> 4 Hz max idle wake; clamped to [100, 1000]; bgScan remains capped at 32 ms).
  gArgs.msiWatchdogMs = clampMsiMbiWatchdogMs(bootArg("piano-wifi-msi-watchdog-ms", kMsiMbiWatchdogDefaultMs));
  // piano-wifi-dp-msi=1 (daily default): WCN7850 SRNG MSI1 programming; explicit =0 keeps SRNGs polled.
  gArgs.dpMsi = bootArg("piano-wifi-dp-msi", 1) ? 1u : 0u;
  // piano-wifi-ctxearly=1: the MHI context registers written before the doorbell as well (the 2026-11-12 boots did; the MHI host
  //   writes them only once the device reports READY, which level 4 does in any case);
  gArgs.ctxearly = bootArg("piano-wifi-ctxearly", 0);
  // piano-wifi-ras=0: no TLP counters on the two ends of the link (diagnostic only)
  gArgs.ras = bootArg("piano-wifi-ras", 1);
  // After wifi-4a (docs §10.24), each on by default with its A/B:
  // piano-wifi-rddm=0: no crash dump segments for the chip (WifiRddm.h);
  gArgs.rddm = bootArg("piano-wifi-rddm", 1);
  // piano-wifi-q6dump=MASK: opt-in targeted Q6-SRAM dump inside RDDM crashReport (bit0 HRAM, bit1 rx/dst hw, bit2 region/allow, bit3 rx3buf/halmac, bit4 clkvote/clkobj).
  gArgs.q6dump = bootArg("piano-wifi-q6dump", 0);
  // piano-wifi-rxdmadiag=MASK: opt-in read-only BAR0 dumps (bit0: RXDMA 88-word ctl + stage timeline; bit1: H2/H3 18-block UMAC/RXOLE/0xe093/0xe095; bit2: H2-rem/WBM/WMAC-RXPCU 17-block snapshot).
  gArgs.rxdmaDiag = bootArg("piano-wifi-rxdmadiag", 0);
  // piano-wifi-q6peek=MASK: opt-in synchronous QMI 0x0030 snapshots (bit0: r2 0xe0943000 + tp 0x0147f300; bit1: rx0/1/3 R0 +0x30..+0x4c + H5 12-block UMAC/WCSS/DMAC/s_pmm_r2; bit2: R2 8-block DMAC_CMN/DMAC_M0-M1/GLOTIM/SLP_TMR + PMK8550 GPIO1..4 SPMI; bit3: R4 4-block WBM2RXDMA_LINK/RXDMA2REO_CMD/RXDMA_ERR_DST/dst0 R0).
  gArgs.q6peek = bootArg("piano-wifi-q6peek", 0);
  // piano-wifi-dp-full23=1: opt-in 23-ring host DP init (+TCL4/WBM2SW5/REO2SW5..8) and CE4_SRC=256 alignment.
  gArgs.dpFull23 = bootArg("piano-wifi-dp-full23", 0) == 1 ? 1u : 0u;
  // piano-wifi-pmk-sleep-clk=0: opt-out of default PMK8550 GPIO3 (0x0ba, owner EE0) func1 alt_sleep_clk (32.768 kHz) recovery (Boot 85B).
  gArgs.pmkSleepClk = bootArg("piano-wifi-pmk-sleep-clk", 1) != 0 ? 1u : 0u;
  // piano-wifi-defer=3 (daily default): held during levels 4 and 5, then printed at once; =0 prints at once; =2 held until stop.
  gArgs.defer = bootArg("piano-wifi-defer", 3);
  // piano-wifi-wake=0: no device wake doorbell at mission mode.
  gArgs.wake = bootArg("piano-wifi-wake", 1);
  // piano-wifi-deadline=MS: the hard deadline of each of levels 4, 5 and 6 as a whole (default 60000; level 6 at least its own
  // overall bound and 5 s more). Every wait inside a level has its own shorter bound; this one ends the level whatever it waits for,
  // and the log's helper thread reports a ladder that is past it without coming back (the desk-dev8n boot of 2026-11-12 held its
  // lines from the doorbell on and printed nothing for 30 minutes).
  gArgs.deadlineMs = bootArg("piano-wifi-deadline", 60000);
  if (gArgs.deadlineMs < 10000 || gArgs.deadlineMs > 600000) gArgs.deadlineMs = 60000;
  // Level 7, the join (WifiSta.h): piano-wifi-l7=N its switches (WifiSta.h kStaFlag*; default
  // 0x3f), piano-wifi-l7wait=MS how long it waits for the join profile after the scan (default 600000: a RAM probe's profile
  // is written over the USB shell after the boot), piano-wifi-l7hold=MS how long an association is watched (default 30000; 0
  // until a suspend), piano-wifi-l7tries=N the tries of each frame (3), piano-wifi-l7scans=N the scans of its own when the
  // network is not in the list (2), piano-wifi-l7frame=MS the wait for each answer (500; the association's is twice that),
  // piano-wifi-l7step=MS the wait for a command's answer (3000).
  gArgs.l7 = bootArg("piano-wifi-l7", kStaFlagsDailyDefault);
  gArgs.l7wait = bootArg("piano-wifi-l7wait", kAssocProfileWaitMs);
  if (gArgs.l7wait > 3600000) gArgs.l7wait = kAssocProfileWaitMs;
  // Level 8 keeps the association until a suspend by default (the station is for use, not a watch); level 7 watches 30 s.
  const uint32_t holdDefault = gArgs.level >= 8 ? 0 : kAssocHoldMs;
  gArgs.l7hold = bootArg("piano-wifi-l7hold", holdDefault);
  if (gArgs.l7hold > 3600000) gArgs.l7hold = holdDefault;
  gArgs.l7tries = bootArg("piano-wifi-l7tries", kAssocFrameTries);
  if (!gArgs.l7tries || gArgs.l7tries > 10) gArgs.l7tries = kAssocFrameTries;
  gArgs.l7scans = bootArg("piano-wifi-l7scans", 3);
  if (gArgs.l7scans > 10) gArgs.l7scans = 3;
  // piano-wifi-l7file=0: the profile only through the sysctl (by default the kext also reads the root-only profile file
  // itself while it waits, every 2 s: a RAM probe's Data may have no helper); piano-wifi-l7cands=N: how many access points of
  // the profile's name are tried in turn (4, at most 6).
  // Daily Wi-Fi starts from airportd's SET20 (default 1); explicit =0 restores file/kernel-only RAM probe mode.
  gArgs.nativeBoot = bootArg("piano-wifi-native-boot", 1) != 0;
  // On by default: the join helper's fallback then follows the current association, not any SET20 of this boot.
  gArgs.currentJoinReceipt = bootArg("piano-wifi-join-current", 1) == 1;
  gArgs.l7file = !gArgs.nativeBoot && bootArg("piano-wifi-l7file", 1);
  gArgs.l7Probe = gArgs.level == 7 && !gArgs.nativeBoot &&
                  PE_parse_boot_argn("piano-wifi-l7target", gArgs.l7Target, sizeof gArgs.l7Target);
  if (gArgs.l7Probe) gArgs.l7file = 0;
  gArgs.l7cands = bootArg("piano-wifi-l7cands", 8);
  if (!gArgs.l7cands || gArgs.l7cands > kStaCandidatesMax) gArgs.l7cands = 8;
  gArgs.l7frame = bootArg("piano-wifi-l7frame", kAssocFrameWaitMs);
  if (gArgs.l7frame < 50 || gArgs.l7frame > 10000) gArgs.l7frame = kAssocFrameWaitMs;
  gArgs.l7step = bootArg("piano-wifi-l7step", 3000);
  if (gArgs.l7step < 200 || gArgs.l7step > 30000) gArgs.l7step = 3000;
  // Level 8, the data path (WifiDp.h, docs §13.6) and the network boundary (PianoWifiNet.h, §13.7): piano-wifi-l8=N its
  // switches (WifiDp.h kL8*, default 0x17), piano-wifi-l8status=MS how often its counters are logged while associated
  // (5000; 0 only at the association's end).
  gArgs.l8 = bootArg("piano-wifi-l8", kL8Default);
  gArgs.l8status = bootArg("piano-wifi-l8status", 5000);
  if (gArgs.l8status && gArgs.l8status < 500) gArgs.l8status = 500;
  // After boot 10c (the tablet reset right after the firmware's mode, with the rings programmed at level 6's start and none of
  // the lines printed): piano-wifi-l8blocks=N programs the data path's register blocks 0..N only (WifiDp.h DpBlock: 0 reads
  // only, 7 all, the default), and piano-wifi-l8tracems=MS how long the ladder waits after each block's line, printed at once
  // (not held) so that the console and the kernel log have it before the block's first access (5; 0 no wait: the blocks run
  // between the firmware's mode and the copy engine).
  gArgs.l8blocks = bootArg("piano-wifi-l8blocks", kDpBlocks - 1);
  if (gArgs.l8blocks >= kDpBlocks) gArgs.l8blocks = kDpBlocks - 1;
  gArgs.l8tracems = bootArg("piano-wifi-l8tracems", 5);
  if (gArgs.l8tracems > 2000) gArgs.l8tracems = 5;
  // For daily use (after boot 10i): piano-wifi-sleepoff=1 powers the radio off at a system sleep, as every level before 8 does
  // (and it stays off until the next boot); by default at level 8 the radio stays on through the sleep (suspend-to-idle: the
  // chip keeps its association by itself, or the rejoin below takes it up again at the wake). piano-wifi-rejoin=0: when an
  // association ends (the access point's deauthentication, a beacon miss, a kickout, the 802.1X client's LEAVE, a join that
  // fails) the level ends, as before; by default at level 8 it joins again from the profile, after 2, 5, 10, 20, 30 and then
  // 60 s. piano-wifi-droptest=S: a test, S s after the port first opens the station drops its association itself (our own
  // deauthentication, as the access point's would), once, so that one unattended boot shows the rejoin.
  // piano-wifi-sleepoff=2 (level 8's default since boot 10k, whose firmware died during a 60 s sleep with the radio kept on,
  // as the chip's own host powers it down at a suspend): the radio is stopped and powered down at a system sleep and brought
  // up again from level 2 at the wake (the restart below); 1 stops it until the next boot; 0 keeps it on (10k).
  gArgs.sleepOff = bootArg("piano-wifi-sleepoff", gArgs.level >= 8 ? 2 : 1);
  if (gArgs.sleepOff > 2) gArgs.sleepOff = gArgs.level >= 8 ? 2 : 1;
  // piano-wifi-l2-sleep=1 (daily default): ordered PCIe0 L2 suspend; explicit =0 restores legacy teardown.
  // ELBI+0x04 PME_Turn_Off is verified on SM8635 (kPmeTurnOffVerifiedSm8635 == true).
  gArgs.l2Sleep = bootArg("piano-wifi-l2-sleep", 1) == 1 ? 1u : 0u;
  // piano-wifi-m3-sleep=1: opt-in MHI M3/M0 firmware keepalive across s2idle (default 0).
  // Bypasses PCIe0 L2/PME_Turn_Off while firmware stays in M3; automatically falls back to cold
  // restart (with l2-sleep=1 if enabled) on any M3/M0 timeout, dead firmware, or inaccessible BAR.
  gArgs.m3Sleep = bootArg("piano-wifi-m3-sleep", 0) == 1 ? 1u : 0u;
  // piano-wifi-coherent=1 (daily default): hardware-coherent DMA maintenance skip when iova=1 and SMMU_IDR0.CTTW==1;
  // explicit =0 restores every legacy cleanToPoc() call.
  gArgs.coherent = bootArg("piano-wifi-coherent", 1) == 1 ? 1u : 0u;
  // piano-wifi-park-event=1 (daily default): event-driven IOLockSleepDeadline for stopRadio()/parkRadio()/user-OFF ack waits
  // (mechanism: erhai-full commit d98f342d; clean-room). Note: restartWait() already uses WifiParkGate + gParkLock (4767085).
  // Explicit =0 restores legacy IOSleep(10) ack loops.
  gArgs.parkEvent = bootArg("piano-wifi-park-event", 1) == 1 ? 1u : 0u;
  // piano-wifi-aspm=1 (daily default): SM8635 PCIe ASPM L1/L1.2 (L1SS) after MHI bringup (fails closed if unsupported);
  // explicit =0 disables.
  gArgs.aspm = bootArg("piano-wifi-aspm", 1) == 1 ? 1u : 0u;
  // piano-wifi-csum=0 disables hardware TCP/UDP checksum offload (default 1, fail-safe).
  gArgs.csum = bootArg("piano-wifi-csum", 1) != 0 ? 1u : 0u;
  // piano-wifi-tso=1 reserved; TX segmentation is not implemented yet, so TSO stays fail-closed off.
  gArgs.tso = 0u;
  // Native BSD AirDrop (awdl0 / PianoAirLink) defaults on (Z66 live-verified); piano-wifi-awdl=0 disables cleanly.
  gArgs.awdl = bootArg("piano-wifi-awdl", 1) != 0 ? 1u : 0u;
  gArgs.rejoin = bootArg("piano-wifi-rejoin", gArgs.level >= 8 ? 1 : 0);
  gArgs.dropTest = bootArg("piano-wifi-droptest", 0);
  if (gArgs.dropTest > 3600) gArgs.dropTest = 0;
  // piano-wifi-clientwait=MS (level 8, default 30000; 0 off): a WPA2 profile is handed to the join only once an 802.1X client
  // is connected to the port, waited for up to MS on each join; then the join goes ahead anyway (the rejoin retries a missed
  // handshake). The installed boot of 2026-11-14 (ESP v3) associated with no client: its three message 1s were counted only
  // and the access point dropped us after 3.3 s (reason 15) while launchd was still respawning the supplicant.
  gArgs.clientWaitMs = bootArg("piano-wifi-clientwait", gArgs.level >= 8 ? 30000 : 0);
  if (gArgs.clientWaitMs > 600000) gArgs.clientWaitMs = 30000;
  // The restart (level 8, after boot 10k): piano-wifi-restart=0 ends the ladder as before when the firmware dies or a level
  // fails; by default the radio is powered down (WLAN_EN low, PERST# asserted, the rails given back) and the ladder runs again
  // from level 2 after 1, 5, 15, 30, 60 and then 120 s, at most piano-wifi-restarts=N times in a row (6) without the port
  // opening in between (then not until the next wake), and at once at the wake from a system sleep (piano-wifi-sleepoff=2).
  // piano-wifi-crashtest=S: a test, S s after the port first opens on a pass a restart began, the chip is asked once for its
  // crash dump environment (MHI's SoC reset request, as the MHI host forces a dump), so that one boot shows a crash's restart.
  gArgs.restart = bootArg("piano-wifi-restart", gArgs.level >= 8 ? 1 : 0);
  gArgs.cal = bootArg("piano-wifi-cal", 1);
  // Align with erhai: let macOS UI freely toggle Wi-Fi when native-boot is active; explicit =1 forces boot-on.
  gBootPower.enabled = bootArg("piano-wifi-boot-on", gArgs.nativeBoot ? 0 : 1) != 0;
  gArgs.restartCap = bootArg("piano-wifi-restarts", 6);
  if (!gArgs.restartCap || gArgs.restartCap > 100) gArgs.restartCap = 6;
  gArgs.crashTest = bootArg("piano-wifi-crashtest", 0);
  if (gArgs.crashTest > 3600) gArgs.crashTest = 0;
  // piano-wifi-fastrestart=0: every restart scans as the boot does (level 6's two passive scans, about 5 s). By default a restart
  // at a wake or after the firmware died skips them and joins the network of the last open port directly (its access point and
  // channel); a fast join that does not open the port ends the pass, and the next restart scans.
  gArgs.fastRestart = bootArg("piano-wifi-fastrestart", 1);
  // piano-wifi-haltwatch=1 (a probe; off by default since boot 10o answered it: 0 services unacknowledged and 0 power changes
  // at +8 s and +20 s): from this driver's shutdown notice, a helper thread names at
  // +8 s and +20 s the services whose shutdown is not acknowledged yet and those with a power change in progress: macOS's own
  // "Halt/Restart Timed Out" (30 s, every reboot of the 27.3 line, with or without this driver) names nothing.
  gArgs.haltWatch = bootArg("piano-wifi-haltwatch", 0);
  // piano-wifi-en0 (default 1 at level 8 since boot 10o-en0, 0 below): the station takes PianoNullEthernet's address and
  // PianoWifiEthernet its en0 (the null stands down); 0 keeps Wi-Fi a second interface of its own address (en2).
  gArgs.en0 = bootArg("piano-wifi-en0", gArgs.level >= 8 ? 1 : 0);
  // For daily use on battery (boot 10q): piano-wifi-ps=1 (daily default; explicit =0 opts out) turns the station's power save on
  // once the port is open (it dozes between beacons after piano-wifi-psidle=MS without traffic, default 200); the root-only sysctl
  // machdep.piano_wifi_ps turns it on (1) or off (0) at run time, each change logged. piano-wifi-l8stats=0: no firmware device
  // counters with the status lines (by default they are asked for at each one, and the rates over its interval are printed with them).
  gArgs.ps = bootArg("piano-wifi-ps", 1) ? 1 : 0;
  gArgs.psIdleMs = staPsSanitizeIdleMs(bootArg("piano-wifi-psidle", kStaPsIdleDefaultMs));
  // Optional host-driven TX exit-PS (0 = firmware-managed via TX_WAKE_THRESHOLD=1 + INACTIVITY_TIME;
  // 1 = also send WMI_STA_POWERSAVE_MODE(0) on TX activity and re-enter after psidle ms).
  gArgs.psTxExit = bootArg("piano-wifi-ps-txexit", 0) ? 1 : 0;
  gArgs.l8stats = bootArg("piano-wifi-l8stats", 1);
  // piano-wifi-phy=N (boot 10r): the most wanted PHY of a join: 0 legacy (54 Mbit/s), 1 HT, 2 HT/VHT, 3 HE (default). The
  // root-only sysctl machdep.piano_wifi_phy changes it at run time and makes the station join again with it.
  gArgs.phy = bootArg("piano-wifi-phy", kPhyHe);
  if (gArgs.phy > kPhyHe) gArgs.phy = kPhyHe;
  // piano-wifi-rxba=N (boot 10s, WifiBa.h): the access point's block-ack requests (it asks for them on an HT, VHT or HE
  // association): 0 not answered, 1 accepted without A-MSDUs, 2 declined, 3 accepted with A-MSDUs as asked (default);
  // machdep.piano_wifi_rxba changes it at run time (the station joins again). piano-wifi-reopool=0: every
  // join's reorder queues alternate between two blocks of the window as up to 10r, rather than fresh memory of the pool.
  gArgs.rxba = bootArg("piano-wifi-rxba", kBaModeAcceptAmsdu);
  if (gArgs.rxba > kBaModeAcceptAmsdu) gArgs.rxba = kBaModeAcceptAmsdu;
  gArgs.reoPool = bootArg("piano-wifi-reopool", 1) ? 1 : 0;
  // piano-wifi-kickout-ends=1 (2026-11-20, WIFI-DEAF-REJOIN.md): the firmware's kickout ends the association, as before
  gArgs.kickoutEnds = bootArg("piano-wifi-kickout-ends", 0) ? 1 : 0;
  // piano-wifi-poll-us=US (level 8, default 500 us during active traffic, backing off to 2000 us when idle).
  gArgs.pollUs = bootArg("piano-wifi-poll-us", 500);
  if (gArgs.pollUs < 100 || gArgs.pollUs > 2000) gArgs.pollUs = 500;
  // piano-wifi-bgscan=S (review of ee9980a, #3): a background scan every S s while associated, its list published for the
  // menu's snapshot; by default 120 with the menu binding on (piano-wifi-apple80211=1), 0 (only a fast pass's one) without.
  gArgs.apple80211 = bootArg("piano-wifi-apple80211", 1);
  gArgs.bgScanS = bootArg("piano-wifi-bgscan", gArgs.apple80211 ? 120 : 0);
  if (gArgs.bgScanS && gArgs.bgScanS < 30) gArgs.bgScanS = 30;
  if (gArgs.sleepOff == 2 && !(gArgs.level >= 8 && gArgs.restart)) gArgs.sleepOff = 1;   // no restart: nothing brings it back
  // piano-wifi-country=XX: two capital letters (daily default "CN"). An explicit invalid/empty override (e.g. =0)
  // keeps the firmware's own regulatory domain.
  char country[4] = {};
  if (PE_parse_boot_argn("piano-wifi-country", country, sizeof country)) {
    if (countryValid(country) && !country[2]) {
      gArgs.country[0] = country[0];
      gArgs.country[1] = country[1];
    }
  } else {
    gArgs.country[0] = 'C';
    gArgs.country[1] = 'N';
  }
  for (unsigned i = 0; i < 3; ++i) gCountryWanted[i] = gArgs.country[i];
}

uint64_t nowMs();

// 2026-11-20 (WIFI-DEAF-REJOIN.md): how the last association ended when it was not ours (StaDisconnect; 0: ours or none). The
// next join then scans before its choice.
uint32_t gRejoinScanCause = 0;
bool gRejoinNeedRescan = false;

// ---- the ladder's stack (boots 10c, 10d and 10d-ctl, 2026-11-14) ----
// The ladder's thread has XNU's 16 KiB kernel stack. Level 6 inlined two whole-object resets (Link and HttRx, about 12 KiB of
// temporaries) and overflowed it as it began: "Invalid kernel stack pointer (probable overflow)" in the mailbox. The objects
// are reset in place now (renew, WifiHw.h) and tooling/k27/check-kext-stack.py bounds the thread's own frames in the build;
// on the tablet the least free stack seen at any log line (and at level 8's turns) is reported at each level's start.
constexpr vm_offset_t kStackBytes = 16384;
thread_t gLadderThread;
vm_offset_t gStackStart = kStackBytes, gStackLeast = kStackBytes;
int32_t gStackLeastAt;
inline void stackMark()
{
  if (!gLadderThread || current_thread() != gLadderThread) return;
  const vm_offset_t left = ml_stack_remaining();
  if (left < gStackLeast) {
    gStackLeast = left;
    gStackLeastAt = piano_wifi_stage;
  }
}

// ---- the log, and why part of it waits (wifi-4a, 2026-11-12) ----
// IOLog goes to the console, and the console can hold the calling thread for seconds while the rest of the boot prints (wifi-4a:
// the line after "changed +477 ms" took 2027 ms to come out, while the root volume mounted and launchd started; the firmware
// reached mission mode at 477 ms and was in its crash dump environment when the next register read came, at 2503 ms). The host is
// the only one who can answer the firmware, so from the boot loader's doorbell to the end of the ladder this thread's lines are
// kept in a heap buffer, each with how long after the doorbell it was written, and never printed by this thread while it runs.
// A helper thread prints them (deferPrinter): at every phase change (a stage, a level 4 phase, a level 5 or 6 step), and any line
// held longer than kDeferAgeMs, so the console's stalls hold the helper and never the ladder, and a ladder that hangs still has
// its lines out within a second (desk-dev8n, 2026-11-12: the lines were printed only at the ladder's end, the ladder never ended,
// and nothing came for 30 minutes). The same helper watches each level's hard deadline (piano-wifi-deadline) and says so when the
// ladder is past it. Other threads (the power hook) print at once. piano-wifi-defer=0 prints everything as it happens.
// 480 lines: level 5 now has a line per answer (the board file alone is 21 segments) before level 6's lines.
constexpr unsigned kDeferLines = 480, kDeferBytes = 300;   // 144 000 bytes of heap while the ladder runs
constexpr unsigned kDeferTickMs = 50, kDeferAgeMs = 1000, kWatchGraceMs = 2000, kWatchRepeatMs = 30000, kWatchLines = 20;
char *gDeferBuf;
unsigned gDeferCount, gDeferDropped;   // gDeferCount: lines written (the ladder's thread only, published with a release store)
unsigned gDeferPrinted;                // lines printed (claimed one at a time, so the helper and the last flush never repeat one)
uint64_t gDeferSince;
thread_t gDeferThread;
uint32_t gDeferPhase;                  // bumped at every phase change: the helper prints what is held
uint32_t gPrinterRun, gPrinterExited;  // exited: 0 running, 1 returned, 2 helper owns final free
// The current level's hard deadline (ms since boot; 0 none), for the ladder's own checks and the helper's watch.
uint64_t gLevelDeadline;
uint32_t gLevelNow;
// Lines of the ladder's thread printed at once instead of held (level 8's register blocks, after boot 10c): the held ones are
// printed first, in order, so the kernel log has everything up to the block about to be touched.
volatile uint32_t gSyncNotes;
// piano-wifi-defer=3: held while the firmware starts (levels 4 and 5, where a console stall once let the firmware die) and
// printed at once from level 6's start on (after boot 10c, whose last lines were held when the tablet reset).
volatile uint32_t gSyncAfterLevel5;
unsigned deferPrintHeld(const char *buffer);

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  stackMark();
  char line[erhai_log::kFormatBufSize];
  va_list ap;
  va_start(ap, fmt);
  const int n = vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  if (n < 0) line[0] = '\0';
  if (gDeferBuf && current_thread() == gDeferThread && (gSyncNotes || gSyncAfterLevel5)) {
    deferPrintHeld(gDeferBuf);
    const size_t used = strlen(line);
    if (used + 1 < sizeof line)
      snprintf(line + used, sizeof line - used, " [+%llu ms, printed at once]", (unsigned long long)(nowMs() - gDeferSince));
    erhai_log::logLine("PianoWifi: ", line);
    return;
  }
  if (gDeferBuf && current_thread() == gDeferThread) {
    // A ring of kDeferLines: a line is written over only once the helper has printed it (level 8 runs for minutes after the
    // ladder's start, and its lines would not fit a buffer that is only filled once).
    const unsigned n = gDeferCount;
    // (a margin of 8 lines: a slot the helper has claimed and is still printing is never written over)
    if (n - __atomic_load_n(&gDeferPrinted, __ATOMIC_ACQUIRE) < kDeferLines - 8) {
      snprintf(gDeferBuf + (n % kDeferLines) * kDeferBytes, kDeferBytes, "%s [+%llu ms]", line,
               (unsigned long long)(nowMs() - gDeferSince));
      __atomic_store_n(&gDeferCount, n + 1, __ATOMIC_RELEASE);   // the helper reads the line only after this
    } else {
      ++gDeferDropped;
    }
    return;
  }
  erhai_log::logLine("PianoWifi: ", line);
}

// Prints held lines from `buffer` that nobody has printed yet, each claimed first; returns how many this call printed.
unsigned deferPrintHeld(const char *buffer)
{
  unsigned printed = 0;
  for (;;) {
    unsigned at = __atomic_load_n(&gDeferPrinted, __ATOMIC_ACQUIRE);
    const unsigned count = __atomic_load_n(&gDeferCount, __ATOMIC_ACQUIRE);
    if (at >= count) return printed;
    if (!__atomic_compare_exchange_n(&gDeferPrinted, &at, at + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
    erhai_log::logLine("PianoWifi: ", buffer + (at % kDeferLines) * kDeferBytes);
    ++printed;
  }
}

// The helper: held lines out at every phase change and when one has waited kDeferAgeMs; the level's hard deadline watched.
void deferPrinter(void *arg, wait_result_t)
{
  char *buffer = static_cast<char *>(arg);
  uint32_t phase = __atomic_load_n(&gDeferPhase, __ATOMIC_ACQUIRE);
  uint64_t pendingSince = 0, lastWatch = 0;
  unsigned watches = 0;
  while (__atomic_load_n(&gPrinterRun, __ATOMIC_ACQUIRE)) {
    IOSleep(lastWatch ? 1000 : kDeferTickMs);   // a ladder past its deadline is only watched, once a second
    const uint64_t now = nowMs();
    const uint32_t nowPhase = __atomic_load_n(&gDeferPhase, __ATOMIC_ACQUIRE);
    const bool pending = __atomic_load_n(&gDeferPrinted, __ATOMIC_ACQUIRE) < __atomic_load_n(&gDeferCount, __ATOMIC_ACQUIRE);
    if (!pending) pendingSince = 0;
    else if (!pendingSince) pendingSince = now;
    if (pending && (nowPhase != phase || now - pendingSince >= kDeferAgeMs)) {
      phase = nowPhase;
      deferPrintHeld(buffer);
      pendingSince = 0;
    }
    const uint64_t deadline = __atomic_load_n(&gLevelDeadline, __ATOMIC_ACQUIRE);
    const bool due = !lastWatch || now - lastWatch >= kWatchRepeatMs;
    if (deadline && now > deadline + kWatchGraceMs && watches < kWatchLines && due) {
      lastWatch = now;
      ++watches;
      deferPrintHeld(buffer);
      IOLog("PianoWifi: watchdog: level %u is %llu ms past its hard deadline (piano-wifi-deadline) and the ladder's thread has "
            "not come back; last stage %d, %u line(s) held so far (all printed above)\n",
            __atomic_load_n(&gLevelNow, __ATOMIC_ACQUIRE), (unsigned long long)(now - deadline), piano_wifi_stage,
            __atomic_load_n(&gDeferCount, __ATOMIC_ACQUIRE));
    }
  }
  if (__atomic_exchange_n(&gPrinterExited, 1u, __ATOMIC_ACQ_REL) == 2u)
    IOFreeData(buffer, kDeferLines * kDeferBytes);
}

void deferStart()
{
  if (!gArgs.defer || gDeferBuf || __atomic_load_n(&gPrinterExited, __ATOMIC_ACQUIRE) == 2u) return;
  char *buffer = static_cast<char *>(IOMallocData(kDeferLines * kDeferBytes));
  if (!buffer) {
    note("log: no buffer to hold the lines while the firmware starts: they are printed as they come");
    return;
  }
  gDeferCount = gDeferDropped = gDeferPrinted = 0;
  gDeferSince = nowMs();
  gDeferThread = current_thread();
  __atomic_store_n(&gPrinterRun, 1u, __ATOMIC_RELEASE);
  __atomic_store_n(&gPrinterExited, 0u, __ATOMIC_RELEASE);
  // piano-wifi-defer=2: no helper (the fifth round's way: everything at the ladder's end, and no watch of the deadlines), the
  // A/B should the helper's console traffic ever be suspected of disturbing the firmware's start.
  thread_t printer = nullptr;
  const bool helper = gArgs.defer != 2 && kernel_thread_start(&deferPrinter, buffer, &printer) == KERN_SUCCESS;
  if (helper) thread_deallocate(printer);
  else __atomic_store_n(&gPrinterExited, 1u, __ATOMIC_RELEASE);
  note("log: from here until the ladder stops, this thread's lines are held with their time since now and printed by %s "
       "(piano-wifi-defer=0 prints them at once)",
       helper              ? "a helper thread at every phase change and within a second"
       : gArgs.defer == 2 ? "this thread when the ladder stops (piano-wifi-defer=2: no helper thread, no deadline watch)"
                          : "this thread when the ladder stops (no helper thread)");
  gDeferBuf = buffer;
}

void deferFlush()
{
  char *buffer = gDeferBuf;
  if (!buffer) return;
  gDeferBuf = nullptr;   // from here note() prints again
  __atomic_store_n(&gPrinterRun, 0u, __ATOMIC_RELEASE);
  // The helper may be inside IOLog (the console stalls it, not us); what it has not claimed yet is printed here.
  const uint64_t until = nowMs() + 3000;
  while (!__atomic_load_n(&gPrinterExited, __ATOMIC_ACQUIRE) && nowMs() < until) IOSleep(kDeferTickMs);
  const unsigned before = __atomic_load_n(&gDeferPrinted, __ATOMIC_ACQUIRE);
  const unsigned here = deferPrintHeld(buffer);
  IOLog("PianoWifi: log: %u line(s) held for %llu ms, %u printed by the helper thread and %u now%s\n", gDeferCount,
        (unsigned long long)(nowMs() - gDeferSince), before, here,
        __atomic_load_n(&gPrinterExited, __ATOMIC_ACQUIRE) ? "" : " (the helper is still inside the console: its buffer is kept)");
  if (gDeferDropped)
    IOLog("PianoWifi: log: %u line(s) came while %u held ones were not printed yet and were not kept\n", gDeferDropped,
          kDeferLines);
  uint32_t running = 0;
  if (!__atomic_compare_exchange_n(&gPrinterExited, &running, 2u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    IOFreeData(buffer, kDeferLines * kDeferBytes);
}

// A phase change: the helper prints what is held (a stage, a level 4 phase, a level 5 or 6 step).
void deferPhase() { __atomic_add_fetch(&gDeferPhase, 1u, __ATOMIC_ACQ_REL); }

void noteDrain()
{
  if (!gDeferBuf || current_thread() != gDeferThread) return;
  deferPhase();
  const uint64_t until = nowMs() + 5000;
  while (gDeferCount - __atomic_load_n(&gDeferPrinted, __ATOMIC_ACQUIRE) > kDeferLines / 4 && nowMs() < until)
    IOSleep(kDeferTickMs);
}

void reportStack(const char *where)
{
  if (!gLadderThread) return;
  stackMark();
  note("stack: %lu of %lu bytes free at the thread's start, the least so far %lu (at stage %d); %s", (unsigned long)gStackStart,
       (unsigned long)kStackBytes, (unsigned long)gStackLeast, gStackLeastAt, where);
}

void stage(int32_t value, const char *what)
{
  piano_wifi_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
  deferPhase();
}

// Each of levels 4, 5 and 6 begins with its hard deadline (piano-wifi-deadline); every wait of the level ends once it is passed
// (levelLate), and the helper thread reports a ladder that does not come back from it.
void levelBegin(uint32_t level, uint32_t ms)
{
  __atomic_store_n(&gLevelNow, level, __ATOMIC_RELEASE);
  __atomic_store_n(&gLevelDeadline, nowMs() + ms, __ATOMIC_RELEASE);
}
void levelEnd() { __atomic_store_n(&gLevelDeadline, uint64_t(0), __ATOMIC_RELEASE); }
extern volatile uint32_t gStopRequested;
extern const char *volatile gStopWhy;
bool levelLate()
{
  // A stop asked for (a suspend, a shutdown) ends every wait of levels 4 to 6 as their hard deadline does: a restart's bring-up
  // that a system sleep interrupts gives the chip up at once (the power hook waits for the ladder to park the radio).
  if (__atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE) || gUserControl.radioStop()) return true;
  const uint64_t deadline = __atomic_load_n(&gLevelDeadline, __ATOMIC_ACQUIRE);
  return deadline && nowMs() > deadline;
}

// Explicit ldr, as PianoDwc3 and PianoPower do. The only store helper of this file is spmiWr (the observer channel's command).
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
// The survey decides which addresses it loads (WifiSurvey.h, host-tested); a page is mapped the first time one of its words is
// loaded, so a block the gates keep the survey off is not even mapped.
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 64;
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

// ------------------------------------------------------------------------------------------------------------- SPMI (observer)
// The arbiter's windows (SpmiObserver.h): the core and owner tables read through load(); EE 0's observer channels through one
// mapping of the whole window, made before the first command (spmiObserverMapped) and retained through the ladder: every observer
// command is a Sm8750Spmi.h transaction under the SPMI lock every kext shares, with interrupts masked, where nothing may map a page
// (load()'s pages are mapped on first use). The one kind of store, the observer channel's read command, is refused for any other
// window or offset. The counts change inside the lock's hold.
unsigned gSpmiStores, gSpmiRefused;
IOMemoryMap *gObsvMap;
uintptr_t gObsvVa;
unsigned gObsvUsers;
struct ObserverAccess {
  ObserverAccess() { __atomic_add_fetch(&gObsvUsers, 1u, __ATOMIC_SEQ_CST); }
  ~ObserverAccess() { __atomic_sub_fetch(&gObsvUsers, 1u, __ATOMIC_SEQ_CST); }
};
bool spmiObserverMapped()
{
  if (__atomic_load_n(&gObsvVa, __ATOMIC_ACQUIRE)) return true;
  IODeviceMemory *m = IODeviceMemory::withRange(kSpmiObsv, kSpmiObsvBytes);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) {
    ++gMapFailures;
    return false;
  }
  IOMemoryMap *expected = nullptr;
  if (!__atomic_compare_exchange_n(&gObsvMap, &expected, map, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    map->release();   // another thread's mapping won: wait bounded for its address
    for (unsigned i = 0; i < 10000u; ++i) {
      if (__atomic_load_n(&gObsvVa, __ATOMIC_ACQUIRE)) return true;
      IODelay(1);
    }
    return false;
  }
  __atomic_store_n(&gObsvVa, uintptr_t(map->getVirtualAddress()), __ATOMIC_RELEASE);
  return true;
}
uint32_t spmiRd(void *, Window w, uint32_t off)
{
  if (w == Window::obsv) {
    ObserverAccess access;
    const uintptr_t va = __atomic_load_n(&gObsvVa, __ATOMIC_SEQ_CST);
    if (!va || off >= kSpmiObsvBytes || (off & 3)) return 0xffffffffu;   // a status of "done, failed": the read ends at once
    ++gLoads;
    return rd32(va + off);
  }
  return load((w == Window::core ? kSpmiCore : kSpmiCnfg) + off);
}
void spmiWr(void *, Window w, uint32_t off, uint32_t value)
{
  if (w != Window::obsv || off % kObsvStride != kObsvCmd || off >= kSpmiObsvBytes || (value >> 27) != kOpExtReadL) {
    ++gSpmiRefused;
    return;
  }
  ObserverAccess access;
  const uintptr_t va = __atomic_load_n(&gObsvVa, __ATOMIC_SEQ_CST);
  if (!va) {
    ++gSpmiRefused;
    return;
  }
  ++gSpmiStores;
  __asm__ volatile("str %w0, [%1]" ::"r"(value), "r"(va + uintptr_t(off)) : "memory");
}
// The SPMI lock's counts (Sm8750Spmi.h), one line a report.
void reportSpmiLock(const char *when)
{
  char line[512];
  sm8750spmi::format(line, sizeof line);
  note("%s: %s", when, line);
}
void spmiDelay(void *, unsigned us) { IODelay(us); }
const Io gSpmi = {nullptr, spmiRd, spmiWr, spmiDelay};

// ------------------------------------------------------------------------------------------------------------- the report
const char *onOff(bool on) { return on ? "on" : "off"; }

void reportClocks(const ClockState &c)
{
  note("GCC pcie0 gdsc %08x cfg %08x (%s) phy gdsc %08x cfg %08x (%s) collapse vote %08x (pcie0 %s, phy %s)", c.gdsc, c.gdscCfg,
       onOff(gdscOn(c.gdsc)), c.phyGdsc, c.phyGdscCfg, onOff(gdscOn(c.phyGdsc)), c.collapse,
       (c.collapse & kCollapsePcie0) ? "collapsed" : "released", (c.collapse & kCollapsePcie0Phy) ? "collapsed" : "released");
  char line[512];
  size_t n = 0;
  for (unsigned i = 0; i < kResetCount && n < sizeof line; ++i)
    n += size_t(snprintf(line + n, sizeof line - n, "%s%s %08x%s", i ? ", " : "", kResets[i].name, c.bcr[i],
                         resetAsserted(c.bcr[i]) ? " (asserted)" : ""));
  note("GCC resets: %s", line);
  note("GCC votes 0x52008 %08x 0x52000 %08x", c.vote8, c.vote0);
  n = 0;
  for (unsigned i = 0; i < kBranchCount && n < sizeof line; ++i)
    n += size_t(snprintf(line + n, sizeof line - n, "%s%s %08x %s%s%s", i ? ", " : "", kBranches[i].name, c.cbcr[i],
                         branchOff(c.cbcr[i]) ? "off" : "on", (c.voteMask >> i) & 1 ? " voted" : "",
                         (c.idleMask >> i) & 1 ? " hw-idle" : ""));
  note("GCC branches: %s", line);
  note("GCC aux rcg %08x/%08x rchng rcg %08x/%08x pipe mux %08x (%s); TCSR pcie0 clkref %08x (%s)", c.auxRcg, c.auxCfg, c.rchngRcg,
       c.rchngCfg, c.pipeMux, (c.pipeMux & 3) == 0 ? "PHY" : (c.pipeMux & 3) == 2 ? "TCXO" : "?", c.clkref,
       (c.clkref & 1) ? "enabled" : "disabled");
}

void reportPins(const Survey &s)
{
  for (unsigned i = 0; i < kPinCount; ++i) {
    const PinDecode d = decodePin(s.pins[i].cfg, s.pins[i].io);
    note("pin %s gpio%u: cfg %08x io %08x: function %u pull %s %u mA output %s, out %u in %u", kPins[i].name, kPins[i].gpio,
         s.pins[i].cfg, s.pins[i].io, d.function, pullName(d.pull), d.driveMa, d.outputEnable ? "enabled" : "disabled", d.out, d.in);
  }
}

void reportController(const ControllerState &r)
{
  if (!r.parfRead) {
    note("controller not read (%s): PARF, DBI and iATU not touched", r.skipped ? r.skipped : "?");
    return;
  }
  note("PARF sys %08x pm %08x pm_stts %08x phy_ctrl %08x ltssm %08x (enable %u, state %#x) int_all %08x status %08x", r.sysCtrl,
       r.pmCtrl, r.pmStts, r.phyCtrl, r.ltssm, (r.ltssm & kParfLtssmEnable) ? 1u : 0u, r.ltssm & kLtssmMask, r.intAll, r.status);
  note("PARF dbi base %08x%08x slave space %08x%08x atu base %08x%08x device type %08x bdf-to-sid %08x (%s)", r.dbiBaseHi,
       r.dbiBase, r.slvSpaceHi, r.slvSpace, r.atuBaseHi, r.atuBase, r.deviceType, r.bdfToSid, (r.bdfToSid & 1) ? "bypass" : "table");
  if (!r.dbiRead) {
    note("DBI not read (%s)", r.skipped ? r.skipped : "?");
    return;
  }
  note("DBI id %08x command %08x class %08x buses %08x; port debug0 %08x (LTSSM %#x %s) debug1 %08x (link %s)", r.id, r.command,
       r.classRev, r.busNumbers, r.debug0, r.debug0 & kLtssmMask, ltssmName(r.debug0), r.debug1,
       (r.debug1 & kPortDebug1LinkUp) ? "up" : "down");
  note("DBI pcie cap at %#x: link cap %08x control/status %08x (Gen%u x%u)", r.expCap, r.linkCap, r.linkCtlSta, linkSpeed(r),
       linkWidth(r));
  for (unsigned i = 0; i < 2; ++i)
    note("iATU outbound %u: ctrl1 %08x ctrl2 %08x (%s) base %08x limit %08x target %08x", i, r.atuCtrl1[i], r.atuCtrl2[i],
         (r.atuCtrl2[i] & kAtuCtrl2Enable) ? "enabled" : "disabled", r.atuBase0[i], r.atuLimit[i], r.atuTarget[i]);
}

void reportPhy(const PhyState &p)
{
  if (!p.read) {
    note("PHY not read (%s)", p.skipped ? p.skipped : "?");
    return;
  }
  note("PHY pcs sw_reset %08x status1 %08x (%s) power_down %08x start %08x", p.swReset, p.status1,
       (p.status1 & kPcsPhyStatus) ? "not ready" : "ready", p.powerDown, p.start);
}

void reportSmmu()
{
  const uint16_t streams[2] = {kStreamRoot, kStreamEndpoint};
  const SmmuStreams s = surveySmmu(streams, kSmmuBytes, [](uint32_t off) { return load(kSmmu + off); });
  note("SMMU idr0 %08x idr1 %08x: %u stream-match groups, %u banks, %u pages%s%s", s.idr0, s.idr1, s.groups, s.banks, s.pages,
       s.error ? ": " : "", s.error ? s.error : "");
  for (unsigned k = 0; k < 2 && !s.error; ++k) {
    if (!s.count[k]) note("SMMU stream %#x: no stream-match entry (the firmware left none)", streams[k]);
    for (unsigned i = 0; i < s.count[k]; ++i) {
      const SmmuMatch &m = s.found[k][i];
      note("SMMU stream %#x: group %u smr %08x s2cr %08x (%s, bank %u, sctlr %08x)", streams[k], m.group, m.smr, m.s2cr,
           s2crType(m.s2cr), m.s2cr & 0xffu, m.sctlr);
    }
  }
}

// What levels 2 and up need from level 1: each rail's RPMh address (cmd-db) and the PPID its regulator answered on (the SPMI
// survey, which also settles the LDO page rule). 0 means "not found", and a rail without both is never voted.
uint32_t gRailAddress[kRailCount];
uint16_t gRailPpid[kRailCount];
int gRailApid[kRailCount];   // Valid only with the corresponding nonzero PPID.
// The PCIe NoC's bus clock manager (WifiHw.h, kNocBcmName): its RPMh address and aux data from cmd-db, and whether our vote stands.
struct NocBcm {
  uint32_t address = 0, vote = 0;
  BcmAux aux;
  int rc = -2;
  bool voted = false;
};
NocBcm gNoc;

void reportCmdDb()
{
  uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
  if (!copy) {
    note("cmd-db: no memory for its copy");
    return;
  }
  // memory, not MMIO: one mapping of the whole region (PianoKeyboard's way), copied out word by word and released
  IODeviceMemory *m = IODeviceMemory::withRange(kCmdDb, kCmdDbBytes);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) {
    IOFreeData(copy, kCmdDbBytes);
    note("cmd-db: cannot map %#llx", (unsigned long long)kCmdDb);
    return;
  }
  const uintptr_t va = uintptr_t(map->getVirtualAddress());
  for (uint32_t i = 0; i < kCmdDbBytes; i += 4) {
    const uint32_t w = rd32(va + i);
    memcpy(copy + i, &w, 4);
  }
  map->release();
  char line[512];
  size_t n = 0;
  static const char *const kExtra[] = {"rfclka1", "SN4"};   // the RF reference clock of mainline's MTP, the PCIe NoC BCM (PAGANI)
  for (unsigned i = 0; i < kRailCount + 2 && n < sizeof line; ++i) {
    const char *name = i < kRailCount ? kRails[i].cmdDb : kExtra[i - kRailCount];
    uint32_t address = 0;
    const int rc = cmdDbFind(copy, kCmdDbBytes, name, &address);
    if (i < kRailCount) gRailAddress[i] = rc ? 0 : address;
    n += size_t(rc ? snprintf(line + n, sizeof line - n, "%s%s none (%d)", i ? ", " : "", name, rc)
                   : snprintf(line + n, sizeof line - n, "%s%s %#x", i ? ", " : "", name, address));
  }
  gNoc.rc = cmdDbBcm(copy, kCmdDbBytes, kNocBcmName, &gNoc.address, gNoc.aux);
  IOFreeData(copy, kCmdDbBytes);
  note("cmd-db: %s", line);
  if (!gNoc.rc)
    note("cmd-db: %s (the PCIe NoC's bus clock manager) %#x: unit %u, width %u, clock domain %u", kNocBcmName, gNoc.address,
         gNoc.aux.unit, gNoc.aux.width, gNoc.aux.domain);
  else
    note("cmd-db: %s (the PCIe NoC's bus clock manager): %s (%d)", kNocBcmName,
         gNoc.rc == -4 ? "no aux data (unit, width): a vote would be the smallest one" : "not found", gNoc.rc);
}

// Discover the physical regulator endpoints used for the PMU requests.
// A rail with no regulator although the arbiter maps one of its pages: its reads failed, or its identity read as another kind (the
// 01:19 probe, v34p: ldof3's TYPE 0x00 and smpi7's 0x04 with an "ok" status), so the survey found no regulator for that rail.
bool railUnread(const PmicSurvey &s)
{
  for (unsigned i = 0; i < kRailCount; ++i) {
    const RailState &st = s.rails[i];
    if (st.reg()) continue;
    if ((st.primary.present && st.primary.result != ReadResult::ok) || (st.alternate.present && st.alternate.result != ReadResult::ok) ||
        st.unexpected())
      return true;
  }
  return false;
}

void reportPmic()
{
  PmicSurvey s;
  bzero(gRailPpid, sizeof(gRailPpid));
  if (!spmiObserverMapped()) {
    note("SPMI: the observer window %#llx does not map: no regulator read", (unsigned long long)kSpmiObsv);
    return;
  }
  surveyPmic(gSpmi, s);
  // The 23:03 and 23:18 probes (charging level 2, the DSP started at once, PianoThermal's ADC rounds): a regulator's reads kept
  // failing for longer than spmiRead's retries, and level 2 then had no PPID for that rail (step -201); at 01:19 two identities read
  // as the wrong kind with an "ok" status. The survey again, 100 ms apart, for up to 3 s while any mapped regulator stays unread
  // or of another kind than its rail's.
  unsigned again = 0;
  while (again < 30 && s.arbiter.v7 && railUnread(s)) {
    IOSleep(100);
    ++again;
    s = PmicSurvey();
    surveyPmic(gSpmi, s);
  }
  if (again)
    note("SPMI: the regulator survey taken %u more time(s), 100 ms apart: %s", again,
         railUnread(s) ? "a mapped regulator is still unreadable or of another kind" : "every mapped regulator read");
  if (!s.arbiter.v7) {
    note("SPMI: arbiter version %08x, %u peripherals: not v7, not read", s.arbiter.version, s.arbiter.count);
    return;
  }
  for (unsigned i = 0; i < kRailCount; ++i) {
    const Rail &r = kRails[i];
    const RailState &st = s.rails[i];
    const PmicPeripheral *p = st.reg();
    if (!p) {
      note("rail %s %s (%s): no regulator found (ppid %03x %s type %02x read %s%s)", r.supply, r.regulator, r.cmdDb, st.primary.ppid,
           st.primary.present ? "present" : "absent", st.primary.type, resultName(st.primary.result),
           r.ldo ? (st.alternate.present ? ", alternate present" : ", alternate absent") : "");
      continue;
    }
    // PMIC5 / PMIC5-Gen2 regulators (pmxr2230, pmr735a, pm8550vs) on primary pages encode VSET as little-endian mV.
    if (st.chosen != 0 || (r.smps ? !isSmps(p->type) : !isLdo(p->type))) {
      note("rail %s: unexpected PMIC peripheral %03x type %02x/%02x", r.cmdDb, p->ppid, p->type, p->subtype);
      continue;
    }
    gRailPpid[i] = p->ppid;
    gRailApid[i] = p->apid;
    note("rail %s %s (%s): ppid %03x apid %d owner %u type %02x/%02x status %02x (%s) %u mV mode %02x en %02x (%s), DT %u mV%s",
         r.supply, r.regulator, r.cmdDb, p->ppid, p->apid, p->owner, p->type, p->subtype, p->status, p->ready() ? "ready" : "not ready",
         p->millivolts(), p->regs40[5], p->regs40[6], p->enabled() ? "enabled" : "disabled", r.millivolts,
         st.chosen == 1 ? " (SM8550 page rule)" : "");
  }
  if constexpr (kPmicPinCount > 0) {
    for (unsigned i = 0; i < kPmicPinCount; ++i) {
      const PmicPeripheral &p = s.pins[i];
      if (!p.read) {
        note("pmic pin %s: ppid %03x %s", kPmicPins[i].name, p.ppid, p.present ? "not readable" : "absent");
        continue;
      }
      note("pmic pin %s: ppid %03x type %02x/%02x status %02x mode %02x vin %02x pull %02x src %02x out %02x en %02x", kPmicPins[i].name,
           p.ppid, p.type, p.subtype, p.status, p.regs40[0], p.regs40[1], p.regs40[2], p.regs40[4], p.regs40[5], p.regs40[6]);
    }
  }
  if ((gArgs.q6peek & 4u) != 0) {
    PmicPeripheral gpios[kPmk8550GpioPinCount];
    surveyPmk8550Gpios(gSpmi, s.arbiter, gpios, &s.commands, &s.typeUnstable);
    for (unsigned i = 0; i < kPmk8550GpioPinCount; ++i) {
      const PmicPeripheral &p = gpios[i];
      if (!p.read) {
        note("q6peek pmk8550 %s: ppid %03x apid %d owner %u %s (read %s)", kPmk8550GpioPins[i].name, p.ppid, p.apid,
             p.owner, p.present ? "not readable" : "absent", resultName(p.result));
        continue;
      }
      note("q6peek pmk8550 %s: ppid %03x apid %d owner %u type %02x/%02x status %02x mode %02x vin %02x pull %02x src %02x out %02x en %02x",
           kPmk8550GpioPins[i].name, p.ppid, p.apid, p.owner, p.type, p.subtype, p.status, p.regs40[0], p.regs40[1],
           p.regs40[2], p.regs40[4], p.regs40[5], p.regs40[6]);
    }
  }
  note("SPMI: %u observer read commands, %u refused stores; TYPE reads: %u tried again for a regulator of the expected kind, %u "
       "read two different values", s.commands, gSpmiRefused, s.typeRetries, s.typeUnstable);
  reportSpmiLock("SPMI");
}

// Configure PMK8550 GPIO3 (0x0ba, owner EE0) to func1 alt_sleep_clk (32.768 kHz) at Level 2+ (caller holds PMU lock).
void ensurePmk8550SleepClk(const char *stageName)
{
  if (gArgs.pmkSleepClk == 0) return;
  if (!spmiObserverMapped()) {
    note("pmk8550_sleep_clk (%s): SPMI observer window not mapped", stageName);
    return;
  }
  const Arbiter arb = spmiArbiter(gSpmi);
  Pmk8550SleepClkResult res;
  unsigned cmds = 0, unstable = 0;
  auto writeByte = [](int apid, uint8_t reg, uint8_t val, uint32_t *statusOut) -> bool {
    if (apid < 0 || uint32_t(apid) >= kSpmiMaxApids) return false;
    const uint64_t chnlPa = kSpmiChnl + uint64_t(apid) * kSpmiChnlStride;
    IODeviceMemory *m = IODeviceMemory::withRange(chnlPa, kSpmiChnlStride);
    IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    if (!map) return false;
    const uintptr_t va = uintptr_t(map->getVirtualAddress());
    const auto r = sm8750spmi::write(
        [va](uint32_t off) { return rd32(va + uintptr_t(off)); },
        [va](uint32_t off, uint32_t v) {
          __asm__ volatile("str %w0, [%1]\ndsb sy" ::"r"(v), "r"(va + uintptr_t(off)) : "memory");
        },
        [](unsigned us) { IODelay(us); }, reg, &val, 1, statusOut);
    map->release();
    return r == sm8750spmi::Result::ok;
  };
  configurePmk8550SleepClk(gSpmi, arb, writeByte, res, &cmds, &unstable);
  note("pmk8550_sleep_clk (%s): ok=%u apid=%d owner=%u writes=%u before(mode=%02x vin=%02x pull=%02x src=%02x out=%02x en=%02x) "
       "after(mode=%02x vin=%02x pull=%02x src=%02x out=%02x en=%02x) why=%s fail_reg=%02x fail_st=%08x",
       stageName, unsigned(res.ok), res.before.apid, res.before.owner, res.writesDone, res.before.regs40[0], res.before.regs40[1],
       res.before.regs40[2], res.before.regs40[4], res.before.regs40[5], res.before.regs40[6], res.after.regs40[0],
       res.after.regs40[1], res.after.regs40[2], res.after.regs40[4], res.after.regs40[5], res.after.regs40[6], res.why,
       res.failReg, res.failStatus);
}

// One line for ioreg and for the repeated samples.
void summary(const Survey &s, char *line, size_t size)
{
  const ClockState &c = s.clocks;
  const PinDecode en = decodePin(s.pins[kPinWlanEn].cfg, s.pins[kPinWlanEn].io),
                  perst = decodePin(s.pins[kPinPerst].cfg, s.pins[kPinPerst].io),
                  sw = decodePin(s.pins[kPinSwCtrl].cfg, s.pins[kPinSwCtrl].io);
  snprintf(line, size, "pcie0 %s phy %s branches-off %03x wlan_en %u/%u perst %u/%u sw_ctrl %u link %s ltssm %#x phystatus %s",
           onOff(gdscOn(c.gdsc)), onOff(gdscOn(c.phyGdsc)), c.offMask, en.out, en.in, perst.out, perst.in, sw.in,
           s.controller.dbiRead ? (linkUp(s.controller) ? "up" : "down") : "unread",
           s.controller.parfRead ? s.controller.ltssm & kLtssmMask : 0xffu,
           s.phy.read ? ((s.phy.status1 & kPcsPhyStatus) ? "not-ready" : "ready") : "unread");
}

// ================================================================================= levels 2 and up: the windows and the writes
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

// Levels above 1 write, so each block is mapped as one window (level 1's page-at-a-time loads stay for the survey). hwRead and
// hwWrite refuse an offset outside the window: an offset that came from the hardware (all ones while the endpoint does not answer)
// must never reach Device memory unaligned or out of range, which is a panic.
struct WindowMap {
  uint64_t pa;
  uint32_t bytes;
  const char *name;
  IOMemoryMap *map;
  uintptr_t va;
};
WindowMap gWin[kWinCount] = {
  {kGcc, 0x80000, "gcc", nullptr, 0},
  {kTlmm, 0xc0000, "tlmm", nullptr, 0},
  {kTcsrPcie0ClkRef & ~0xfffull, 0x1000, "tcsr", nullptr, 0},
  {kParf, uint32_t(kParfBytes), "parf", nullptr, 0},
  {kPhy, uint32_t(kPhyBytes), "phy", nullptr, 0},
  {kDbi, uint32_t(kDbiBytes), "dbi", nullptr, 0},
  {kAtu, uint32_t(kAtuBytes), "atu", nullptr, 0},
  {kConfig, 0x1000, "cfg", nullptr, 0},
};

bool mapWindow(WindowMap &w)
{
  if (w.va) return true;
  IODeviceMemory *m = IODeviceMemory::withRange(w.pa, w.bytes);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return false;
  w.map = map;
  w.va = uintptr_t(map->getVirtualAddress());
  return true;
}

bool mapWindows()
{
  for (unsigned i = 0; i < kWinCount; ++i)
    if (!mapWindow(gWin[i])) {
      note("cannot map the %s window (%#llx + %#x)", gWin[i].name, (unsigned long long)gWin[i].pa, gWin[i].bytes);
      return false;
    }
  return true;
}

void msiIrqDisarm(const char *why);

void unmapWindows()
{
  msiIrqDisarm("unmapWindows");
  for (unsigned i = 0; i < kWinCount; ++i)
    if (gWin[i].map) {
      gWin[i].map->release();
      gWin[i].map = nullptr;
      gWin[i].va = 0;
    }
}

// Every write is logged once with what it is and why; a repeat of the same kind (the 126 PHY sequence writes, the 256 cleared
// BDF-to-SID words) is counted instead of logged again.
unsigned gWrites, gBadAccess;
const char *gSeen[64];
unsigned gSeenCount, gSeenRepeats[64];

uint32_t hwRead(void *, unsigned win, uint32_t off)
{
  if (win >= kWinCount || !gWin[win].va || (off & 3) || off + 4 > gWin[win].bytes) {
    ++gBadAccess;
    return 0xffffffffu;
  }
  return rd32(gWin[win].va + off);
}

void hwWrite(void *, unsigned win, uint32_t off, uint32_t value, const char *what)
{
  if (win >= kWinCount || !gWin[win].va || (off & 3) || off + 4 > gWin[win].bytes) {
    ++gBadAccess;
    note("refused a write outside the %s window: +%#x = %08x (%s)", win < kWinCount ? gWin[win].name : "?", off, value, what);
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
  if (gSeenCount < 64) {
    gSeen[gSeenCount] = what;
    gSeenRepeats[gSeenCount++] = 0;
  }
  note("write %s+%#x = %08x: %s", gWin[win].name, off, value, what);
}

// The writes of the level just finished (the counts are deltas, so each level's line stands on its own).
unsigned gWritesBefore, gKindsBefore;
void writeSummary(const char *level)
{
  char line[512];
  size_t n = 0;
  for (unsigned i = gKindsBefore; i < gSeenCount && n + 40 < sizeof line; ++i)
    if (gSeenRepeats[i]) n += size_t(snprintf(line + n, sizeof line - n, "%s%s x%u", n ? ", " : "", gSeen[i], gSeenRepeats[i] + 1));
  note("%s: %u writes (%u kinds, %u refused accesses in all)%s%s", level, gWrites - gWritesBefore, gSeenCount - gKindsBefore,
       gBadAccess, n ? "; repeated: " : "", n ? line : "");
  gWritesBefore = gWrites;
  gKindsBefore = gSeenCount;
}

void hwUdelay(void *, unsigned us) { IODelay(us); }
void hwMsleep(void *, unsigned ms) { IOSleep(ms); }
uint64_t hwNow(void *) { return nowMs(); }
void hwStep(void *, int step, const char *what)
{
  piano_wifi_stage = step;
  note("step %d: %s", step, what);
}

// ---- PianoA830's lock words (package/PianoA830/adreno830/platform/sm8750/Sm8750Rpmh.h and Sm8750GpuPower.c): one 32-bit word
// each, 0 = free, else the holder's tag. PianoA830 is listed before PianoWifi in configs/k27-native-kexts.txt and is named as a
// library in PianoWifi.json, so the KC linker (no weak imports) resolves both to A830's single copy, the way PianoPower,
// PianoKeyboard (DRV-2) and PianoTouch (the GCC vote words) do.
extern "C" {
extern volatile uint32_t sm8750_gcc_vote_owner;
extern volatile uint32_t sm8750_rpmh_drv2_owner;
struct piano_rpmh_cmd { uint32_t addr; uint32_t data; uint32_t wait; };
int piano_rpmh_write_batch(uint32_t state, const struct piano_rpmh_cmd *cmds, uint32_t count);
}
constexpr uint32_t kTag = 0x57494649;   // "WIFI"
// Sm8750GpuPower.c sm8750_gcc_vote_owner spin step (upstream PianoWifi.cpp)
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

// The GCC vote words and the collapse word are read-modify-written under A830's lock word (PianoTouch's protocol: 10 us steps, at
// most 50 ms; a holder that keeps it longer than that is reported and the update goes ahead, as the bits are only ever set).
int hwVoteLock(void *, int take)
{
  if (!take) {
    lockRelease(&sm8750_gcc_vote_owner);
    return 0;
  }
  uint32_t waits = 0;
  if (lockAcquire(&sm8750_gcc_vote_owner, &waits, 5000)) {
    if (waits) note("GCC vote lock taken after %u waits of %u us", waits, kLockStepUs);
    return 0;
  }
  note("GCC vote lock held by %#x for 50 ms: the votes are set anyway (bits are only ever set)",
       __atomic_load_n(&sm8750_gcc_vote_owner, __ATOMIC_ACQUIRE));
  return 0;
}

// ---- one RPMh transaction on apps DRV-2, under the DRV-2 lock (the protocol of PianoA830's Sm8750Rpmh.h, as PianoPower and
// PianoKeyboard run it): an idle ACTIVE TCS, its commands, the trigger, completion polled for at most 100 ms, the TCS reclaimed.
// A TCS that did not complete is left alone and never used again.
// Nothing under the lock sleeps or logs (P17, wifi-l5ib 2026-11-12: one of our rail transactions, which slept 1 ms per poll and
// printed its line before letting the lock go, spanned PianoA830's whole 2 s wait for it, and the GPU's bring-up failed with
// "the DRV-2 lock was not free"): completion is polled every 10 us against a 100 ms clock, the reclaim clears WAIT_FOR_CMPL with
// the rest (PianoA830 takes a TCS only when it reads 0), and the line comes after the release, with how long the lock was held.
struct RscLayout {
  uint32_t tcsStride, cmdStride, irqStatus, irqClear, waitForCmpl, control, status, cmdEnable, cmdMsgid, cmdAddr, cmdData;
};
constexpr RscLayout rscLayoutFor(uint32_t drvId)
{
  return ((drvId >> 16) & 0xff) >= 3 ? RscLayout{672, 24, 0x04, 0x08, 0x20, 0x24, 0x28, 0x2c, 0x34, 0x38, 0x3c}
                                     : RscLayout{672, 20, 0x04, 0x08, 0x10, 0x14, 0x18, 0x1c, 0x30, 0x34, 0x38};
}
IOMemoryMap *gRscMap;
uintptr_t gRscVa;
RscLayout gRsc;
uint32_t gRscId;

bool mapRsc()
{
  if (gRscVa) return true;
  IODeviceMemory *m = IODeviceMemory::withRange(kRscDrv2, kRscDrv2Bytes);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) {
    note("rsc: cannot map apps DRV-2 (%#llx)", (unsigned long long)kRscDrv2);
    return false;
  }
  gRscMap = map;
  gRscVa = uintptr_t(map->getVirtualAddress());
  gRscId = rd32(gRscVa);
  gRsc = rscLayoutFor(gRscId);
  note("rsc: apps DRV-2 id %#x (version %u.%u: %s layout), TCS block +%#x", gRscId, (gRscId >> 16) & 0xff, (gRscId >> 8) & 0xff,
       ((gRscId >> 16) & 0xff) >= 3 ? "v3" : "v2", kRscTcsBlock);
  return true;
}

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

// The survey has mapped the observer and verified each APID's peripheral identity.
// All callers run under the PMU lock. This function may also run under the DRV lock.
int hwPmic(void *, uint16_t ppid, uint8_t *status, uint8_t *enable, uint8_t *mode, uint16_t *millivolts)
{
  if (!ppid) return -19;
  for (unsigned i = 0; i < kRailCount; ++i) {
    if (gRailPpid[i] != ppid) continue;
    uint8_t regs[7];
    if (spmiRead(gSpmi, gRailApid[i], 0x08, status, 1) != ReadResult::ok ||
        spmiRead(gSpmi, gRailApid[i], 0x40, regs, sizeof(regs)) != ReadResult::ok) return -5;
    *millivolts = uint16_t(regs[0] | (uint16_t(regs[1]) << 8));
    *mode = regs[5];
    *enable = regs[6];
    return 0;
  }
  return -19;
}

// One transaction of `count` commands of the resource at `base`, the DRV-2 lock around it and the line after it.
int rpmhSend(const char *resource, uint32_t base, const VrmCmd *cmds, unsigned count, uint16_t ppid = 0, uint32_t *applied = nullptr)
{
  if (!base || !cmds || !count || count > 3) return -22;
  const uint64_t taken = nowUs();
  int rc = 0;
  VrmCmd needed[3];
  if (applied) {
    *applied = 0;
    uint8_t status = 0, enable = 0, mode = 0;
    uint16_t mv = 0;
    rc = hwPmic(nullptr, ppid, &status, &enable, &mode, &mv);
    unsigned n = 0;
    for (unsigned i = 0; !rc && i < count; ++i) {
      const VrmCmd &cmd = cmds[i];
      if ((cmd.reg == kVrmVoltage && mv < cmd.value) ||
          (cmd.reg == kVrmMode && mode < cmd.value) ||
          (cmd.reg == kVrmEnable && !(enable & 0x80u)))
        needed[n++] = cmd;
    }
    cmds = needed;
    count = n;
  }
  if (!rc && count) {
    piano_rpmh_cmd batch[3];
    for (unsigned i = 0; i < count; ++i) batch[i] = {base + cmds[i].reg, cmds[i].value, 1u};
    const int kr = piano_rpmh_write_batch(0u, batch, count);
    rc = kr == 0 ? 0 : kr == 6 ? -16 : kr == 49 ? -60 : -5;
    if (!rc && applied)
      for (unsigned i = 0; i < count; ++i) *applied |= 1u << (cmds[i].reg / 4u);
  }
  const uint64_t heldUs = nowUs() - taken;
  if (!count) {
    if (rc) note("SPMI %s: recheck failed (%d), no vote sent", resource, rc);
    return rc;
  }
  note("rsc: %s (%#x): %u command(s) via piano_rpmh_write_batch %s in %llu us",
       resource, base, count, rc == 0 ? "completed" : rc == -16 ? "NOT sent (busy)" : "NOT completed",
       (unsigned long long)heldUs);
  return rc;
}

// One Wi-Fi PMU client, serialized by the cross-radio PMU lock.
uint32_t gAppliedPmuFields;
int hwVrm(void *, const char *resource, const VrmCmd *cmds, unsigned count, uint32_t *address)
{
  if (!gRscVa || !cmds || !count || count > 3) return -22;
  uint32_t base = 0;
  uint16_t ppid = 0;
  for (unsigned i = 0; i < kRailCount; ++i) {
    const char *a = kRails[i].cmdDb, *b = resource;
    unsigned k = 0;
    while (k < 8 && a[k] && a[k] == b[k]) ++k;
    if (k == 8 || a[k] == b[k]) {
      base = gRailAddress[i];
      ppid = gRailPpid[i];
      break;
    }
  }
  if (address) *address = base;
  if (!base) {
    note("rsc: %s: no RPMh resource of that name in cmd-db, nothing sent", resource);
    return -19;
  }
  for (unsigned i = 0; i < count; ++i) {
    const uint32_t reg = cmds[i].reg;
    if (reg != kVrmEnable && reg != kVrmMode && reg != kVrmVoltage) return -22;
    if (reg == kVrmEnable && cmds[i].value != 1) {
      note("VRM %s: cannot withdraw a shared DRV enable vote", resource);
      return -45;
    }
  }
  return rpmhSend(resource, base, cmds, count, ppid, &gAppliedPmuFields);
}

// The PCIe NoC's bus clock manager (WifiHw.h): voted before level 3's clocks, as pcie-qcom votes its "pcie-mem" path, at the
// peak of the link level 3 trains (Gen x 2 lanes; average 0, as pcie-qcom asks); withdrawn (commit, not valid) wherever the chip
// is given up. A cmd-db entry without aux data gets the smallest vote that keeps the NoC on.
void nocVote(bool on)
{
  if (!gArgs.noc || (!on && !gNoc.voted)) return;
  if (!gNoc.address || (gNoc.rc && gNoc.rc != -4)) {
    if (on) note("PCIe NoC: %s is not in cmd-db (%d): not voted; the chip's DMA may not reach memory", kNocBcmName, gNoc.rc);
    return;
  }
  const uint64_t kbps = on ? uint64_t(kPcieLanes) * pcieLaneKbps(gArgs.gen) : 0;
  uint32_t peak = on ? bcmVote(kbps, gNoc.aux.unit, gNoc.aux.width, kNocBusWidth) : 0;
  const bool smallest = on && !peak;
  if (smallest) peak = 1;
  const VrmCmd cmd = {0, bcmCommand(0, peak)};
  const int rc = rpmhSend(kNocBcmName, gNoc.address, &cmd, 1);
  note("PCIe NoC: %s %s: peak %llu kB/s (Gen%u x%u) -> vote %u%s (unit %u, width %u, bus width %u), command %08x: %s (%d)",
       kNocBcmName, on ? "voted" : "withdrawn", (unsigned long long)kbps, gArgs.gen, kPcieLanes, peak,
       smallest ? " (the smallest: no aux data)" : "", gNoc.aux.unit, gNoc.aux.width, kNocBusWidth, cmd.value,
       rc ? "NOT taken" : "taken", rc);
  if (!rc) {
    gNoc.voted = on;
    gNoc.vote = peak;
  }
}

void hwBusRelease(void *) { nocVote(false); }
const Hw gHw = {nullptr, hwRead, hwWrite, hwUdelay, hwMsleep, hwNow, hwVoteLock, hwVrm, hwPmic, hwStep};
const Hw gHwL2 = {nullptr, hwRead, hwWrite, hwUdelay, hwMsleep, hwNow, hwVoteLock, hwVrm, hwPmic, hwStep, hwBusRelease};

// The rails helper both radios run (PianoWcnRails.h; its words are PianoA830's): this driver's own VRM transaction (hwVrm, under
// the DRV-2 lock) and regulator read (hwPmic, the observer channel); the PPIDs from level 1's survey. The PMU lock also keeps
// PianoBluetooth's SPMI reads of the same peripherals out of ours.
int wcnVrm(void *, const char *resource, const PianoWcnVrmCmd *cmds, unsigned count)
{
  VrmCmd c[3];
  if (!cmds || !count || count > 3) return -22;
  for (unsigned i = 0; i < count; ++i) c[i] = {cmds[i].reg, cmds[i].value};
  return hwVrm(nullptr, resource, c, count, nullptr);
}
PIANO_WCN_KERNEL_RAILS(gWcn, PianoWcnTagWifi, "PianoWifi", wcnVrm, hwPmic, nullptr);
// Wi-Fi no longer runs on the rails: its owner bit back (with piano-wifi-release=1 the last owner withdraws the helper's enables).
unsigned wcnPutOwners() { return piano_wcn_rails_put(&gWcn.rails, PIANO_WCN_WLAN | (gArgs.release ? unsigned(PIANO_WCN_RELEASE) : 0u)); }
void wcnPut() { (void)wcnPutOwners(); }
// Collapse PCIe0 and its PHY after WLAN_EN is low and PERST# is asserted.
PcieSleepState pcieDownNow()
{
  if (!gWin[kWinGcc].va || !gWin[kWinTcsr].va || !gWin[kWinParf].va) return {};
  return pciePowerDown(gHw);
}
PcieSleepState pcieDownNowL2()
{
  if (!gWin[kWinGcc].va || !gWin[kWinTcsr].va || !gWin[kWinParf].va) {
    nocVote(false);
    return {};
  }
  return pciePowerDown(gHwL2);
}
// A level from 3 up gave the chip up: the PCIe NoC's vote goes (PCIe0 is Wi-Fi's alone), the rails' owner bit with it.
bool gChipHeld;   // level 2 came up and nothing has given the chip up since (the restart powers it down only then)
PcieSleepState chipRelease()
{
  nocVote(false);
  wcnPut();
  gChipHeld = false;
  return pcieDownNow();
}
void chipPut() { (void)chipRelease(); }

Options options()
{
  Options o;
  o.level = gArgs.level;
  o.gen = gArgs.gen;
  o.physeq = gArgs.physeq;
  o.rcg = gArgs.rcg;
  o.blind = gArgs.blind;
  o.release = gArgs.release;
  o.stopAfter = int(gArgs.stop);
  o.l2Sleep = gArgs.l2Sleep;
  return o;
}

// ------------------------------------------------------------------------------------------------------ the levels' reports
void reportPower(const PowerState &p)
{
  for (unsigned i = 0; i < kRailCount; ++i) {
    const Rail &rail = kRails[i];
    const RailVote &r = p.rails[i];
    if (!rail.order) {
      note("rail %s %s (%s): %u mV en %02x -> %u mV en %02x; never voted (%s)", rail.supply, rail.regulator, rail.cmdDb,
           r.millivolts, r.enable, r.millivoltsAfter, r.enableAfter, rail.shared);
      continue;
    }
    note("rail %s %s (%s) %#x: before %s %u mV mode %02x en %02x -> sent mode %u%s%s -> after %s %u mV mode %02x en %02x (rc %d)",
         rail.supply, rail.regulator, rail.cmdDb, r.address, r.read ? "read" : "unread", r.millivolts, r.mode, r.enable,
         rail.minMode, r.voted ? ", voltage" : " (voltage kept)", r.sentEnable ? ", enable" : "",
         r.readAfter ? "read" : "unread", r.millivoltsAfter, r.modeAfter, r.enableAfter, r.rc);
  }
  note("pins: WLAN_EN cfg %08x io %08x, PERST# cfg %08x io %08x, CLKREQ# cfg %08x io %08x, SW_CTRL io %08x (in %u)", p.wlanEnCfg,
       p.wlanEnIo, p.perstCfg, p.perstIo, p.clkreqCfg, p.clkreqIo, p.swCtrlIo, p.swCtrlIo & 1u);
  note("level 2: %u rails with a voltage, %u left at theirs; step %d (%s)", p.voted, p.kept, p.step,
       p.error ? errorName(p.error) : "done");
}

void reportLink(const LinkState &l)
{
  note("GCC: collapse %08x -> %08x, pcie0 gdsc %08x cfg %08x, phy gdsc %08x cfg %08x after %u polls", l.collapseBefore,
       l.collapseAfter, l.gdsc, l.gdscCfg, l.phyGdsc, l.phyGdscCfg, l.gdscPolls);
  note("GCC: votes 0x52008 %08x 0x52000 %08x, aux rcg %08x/%08x rchng rcg %08x/%08x pipe mux %08x, clkref %08x, branches-off %03x",
       l.vote8, l.vote0, l.auxRcg, l.auxCfg, l.rchngRcg, l.rchngCfg, l.pipeMux, l.clkref, l.branchOff);
  note("GCC: resets pcie0 %08x pcie0_phy %08x; pipe cbcr %08x", l.bcr[0], l.bcr[1], l.pipeCbcr);
  note("PARF: device type %08x phy_ctrl %08x dbi base %08x atu base %08x slave space hi %08x sys %08x ltssm %08x", l.parfDeviceType,
       l.parfPhyCtrl, l.parfDbiBase, l.parfAtuBase, l.parfSlvSpaceHi, l.parfSysCtrl, l.parfLtssm);
  note("PARF/DBI SM8635: parf+0x2c4 %08x -> %08x, dbi+0x714 %08x -> %08x", l.parf2c4Before, l.parf2c4After, l.dbi714Before,
       l.dbi714After);
  note("PHY: %u writes, PCS status1 %08x (%s) after %u polls of 100 us", l.phyWrites, l.pcsStatus,
       (l.pcsStatus & kPcsPhyStatus) ? "not ready" : "ready", l.phyPolls);
  note("PARF: BDF-to-SID hash of %#x is %u, entry %08x, cfg %08x (%s)", kEndpointRid, l.sidHash, l.sidEntry, l.sidCfg,
       (l.sidCfg & kParfBdfToSidBypass) ? "bypass" : "table");
  note("root port: id %08x buses %08x command %08x pcie cap %#x link ctl2 %08x; PERST# low %u ms", l.rootId, l.busNumbers,
       l.rootCommand, l.expCap, l.linkCtl2, l.perstLowMs);
  note("root port: windows as found: I/O %04x upper %08x, prefetchable %08x upper %08x:%08x; closed: I/O %04x, prefetchable %08x",
       l.ioBefore, l.ioUpperBefore, l.prefBefore, l.prefBaseHiBefore, l.prefLimitHiBefore, l.io, l.pref);
  note("link: debug0 %08x (LTSSM %#x %s) debug1 %08x (%s) status %08x (Gen%u x%u) after %u ms", l.debug0, l.debug0 & kLtssmMask,
       ltssmName(l.debug0), l.debug1, (l.debug1 & kPortDebug1LinkUp) ? "up" : "down", l.linkStatus, (l.linkStatus >> 16) & 0xfu,
       (l.linkStatus >> 20) & 0x3fu, l.linkMs);
  note("endpoint: id %08x (%s) class %08x subsystem %08x pcie cap %#x msi cap %#x after %u polls", l.endpointId,
       idIsEndpoint(l.endpointId) ? "17cb:1107, the WCN7850" : "not the WCN7850", l.endpointClass, l.endpointSubsys,
       l.endpointCap, l.endpointMsiCap, l.endpointPolls);
  note("BAR0: mask %08x -> %llu KiB at %#llx (value %08x), command %08x; iATU ctrl2 %08x/%08x, memory base/limit %08x", l.barMask,
       (unsigned long long)(l.barBytes / 1024), (unsigned long long)l.barAddress, l.barValue, l.command, l.atuCtrl2[0],
       l.atuCtrl2[1], l.memBaseLimit);
  note("level 3: step %d (%s)", l.step, l.error ? errorName(l.error) : "done");
}

// =========================================================================================== level 3's tail: the SMMU stream
// The endpoint's stream (0x1401) through a bypass context bank, exactly as PianoDwc3 gives stream 0x40 and NativeUfs the UFS one
// (SmmuStream.h): a free group and a free bank, nothing of an existing UFS / GPU / USB entry touched, and an entry the firmware
// already left that bypasses is kept as it is. piano-wifi-smmu=2 does the root port's stream (0x1400) as well; 0 skips both.
IOMemoryMap *gSmmuMap;
uintptr_t gSmmuVa;
unsigned gEndpointBank = ~0u, gSmmuPages = 0;   // stream 0x1401's bypass bank (level 3's tail), for the fault report
bool gSmmuReady, gIovaReady;

uint32_t smmuRead(uint32_t off) { return rd32(gSmmuVa + off); }

// Mapped on demand, by level 3's tail and by level 5's window (which needs it even with piano-wifi-smmu=0).
bool mapSmmu()
{
  if (gSmmuVa) return true;
  IODeviceMemory *m = IODeviceMemory::withRange(kSmmu, kSmmuBytes);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) {
    note("SMMU: cannot map %#llx", (unsigned long long)kSmmu);
    return false;
  }
  gSmmuMap = map;
  gSmmuVa = uintptr_t(map->getVirtualAddress());
  return true;
}

bool smmuStream(uint16_t stream)
{
  if (!mapSmmu()) return false;
  SmmuPlan p = {};
  const char *failure = nullptr;
  uint32_t rbSmr = 0, rbS2cr = 0;
  {
    Sm8750AppsSmmuGuard smmuGuard(0x57494630u);
    if (!smmuGuard.held) {
      p.error = "apps SMMU lock timeout";
    } else {
      p = planSmmuStream(stream, kSmmuBytes, smmuRead);
      if (!p.error) {
        const uint64_t deadline = nowMs() + 100;
        failure = applySmmuStream(p, stream, smmuRead, [](uint32_t off, uint32_t v) { wr32(gSmmuVa + off, v); dsb(); },
                                  [deadline] { return nowMs() >= deadline; });
        rbSmr = smmuRead(0x800 + 4 * p.slot);
        rbS2cr = smmuRead(0xc00 + 4 * p.slot);
      }
    }
  }
  note("SMMU stream %#x: groups %u banks %u pages %u; %s slot %u (smr %08x s2cr %08x sctlr %08x cbar %08x cba2r %08x) -> %s bank %u%s%s",
       stream, p.groups, p.banks, p.pages, p.reuse ? "existing entry" : "free", p.slot, p.smr, p.s2cr, p.sctlr, p.cbar, p.cba2r,
       p.keep ? "keep" : "bypass", p.bank, p.error ? ": " : "", p.error ? p.error : "");
  if (p.error) return false;
  note("SMMU stream %#x: %s (slot %u: smr %08x s2cr %08x)", stream, failure ? failure : p.keep ? "left as it was" : "bypass set",
       p.slot, rbSmr, rbS2cr);
  if (!failure && stream == kStreamEndpoint) {
    gEndpointBank = p.bank;
    gSmmuPages = p.pages;
  }
  return failure == nullptr;
}

// ================================================================================================== level 4: DMA, BAR0, MHI
// The DMA window: one physically contiguous range below 2^36 (what ath12k and the 13T's cnss2 both allow this chip), the cacheable
// alias cleaned out of the caches once and then only ever reached through a write-combined mapping, as PianoDwc3's gadget memory
// is: the endpoint's stream bypasses the SMMU, so a bus address is a physical address and nothing keeps the two views coherent.
constexpr uint32_t kMaxDmaBlocks = 64;   // up to 128 MiB in 2 MiB blocks
IOBufferMemoryDescriptor *gDmaBuffer;
IOMemoryMap *gDmaMap;
Arena gArena;
uint64_t gDmaPa;
uint64_t gDmaBlockPa[kMaxDmaBlocks];
uint32_t gDmaBlockCount;
uint32_t gDmaSegments;

void cleanToPoc(const void *start, size_t length)
{
  uint64_t ctr = 0;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15);
  for (uintptr_t a = uintptr_t(start) & ~(line - 1); a < uintptr_t(start) + length; a += line)
    __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
  dsb();
}

extern IOBufferMemoryDescriptor *gIovaTable;
bool gSmmuCttw;

bool useCoherentDma()
{
  return coherentDmaActive(gArgs.coherent != 0, gArgs.iova != 0,
                           __atomic_load_n(&gSmmuCttw, __ATOMIC_ACQUIRE),
                           __atomic_load_n(&gIovaTable, __ATOMIC_ACQUIRE) != nullptr);
}

void syncDmaForDevice(const void *start, size_t length)
{
  if (shouldCleanForDma(useCoherentDma())) {
    cleanToPoc(start, length);
    return;
  }
  dsb();
}

void syncDmaForCpu(const void *start, size_t length)
{
  if (shouldCleanForDma(useCoherentDma())) {
    cleanToPoc(start, length);
    return;
  }
  mhidetail::dmaRmb();
}

void dpSyncForDevice(void *, const void *start, uint32_t length)
{
  syncDmaForDevice(start, size_t(length));
}

void dpSyncForCpu(void *, const void *start, uint32_t length)
{
  syncDmaForCpu(start, size_t(length));
}

bool tryAllocDmaWindow(uint32_t mib)
{
  const uint64_t bytes = uint64_t(mib) << 20;
  const uint32_t wantBlocks = uint32_t(bytes / kIovaBlockBytes);
  if (!mib || wantBlocks == 0 || wantBlocks > kMaxDmaBlocks) return false;
  IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
      kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), bytes,
      0x0000000fffe00000ull);   // 36 bits, 2 MiB aligned
  if (!buffer) {
    note("dma: no %u MiB window below 2^36", mib);
    return false;
  }
  if (buffer->prepare() != kIOReturnSuccess) {
    buffer->release();
    note("dma: the %u MiB window could not be prepared", mib);
    return false;
  }
  // XNU prepare() splits physical segments at MAX_UPL_SIZE_BYTES (64 MiB); walk and coalesce adjacent runs into 2 MiB blocks.
  uint8_t *cached = static_cast<uint8_t *>(buffer->getBytesNoCopy());
  uint64_t firstPa = 0, runPa = 0, runLen = 0, offset = 0;
  uint32_t segCount = 0, blockCount = 0;
  bool contiguousAll = true;
  bool blocksOk = (cached != nullptr);
  auto flushRun = [&](uint64_t rPa, uint64_t rLen) -> bool {
    if (!rPa || !rLen) return false;
    if ((rPa & (kIovaBlockBytes - 1)) || (rLen & (kIovaBlockBytes - 1)) || rPa + rLen > (1ull << 36)) return false;
    for (uint64_t off = 0; off < rLen; off += kIovaBlockBytes) {
      if (blockCount >= kMaxDmaBlocks) return false;
      gDmaBlockPa[blockCount++] = rPa + off;
    }
    return true;
  };
  while (blocksOk && offset < bytes) {
    IOByteCount segLen = 0;
    const uint64_t segPa = buffer->getPhysicalSegment(IOByteCount(offset), &segLen, kIOMemoryMapperNone);
    if (!segPa || !segLen) {
      blocksOk = false;
      break;
    }
    if (segLen > bytes - offset) segLen = IOByteCount(bytes - offset);
    ++segCount;
    if (runLen == 0) {
      firstPa = segPa;
      runPa = segPa;
      runLen = segLen;
    } else if (segPa == runPa + runLen) {
      runLen += segLen;
    } else {
      contiguousAll = false;
      if (!flushRun(runPa, runLen)) {
        blocksOk = false;
        break;
      }
      runPa = segPa;
      runLen = segLen;
    }
    offset += segLen;
  }
  if (blocksOk && runLen > 0) blocksOk = flushRun(runPa, runLen);
  if (!blocksOk || offset != bytes || blockCount != wantBlocks || (!gArgs.iova && !contiguousAll)) {
    buffer->complete();
    buffer->release();
    gDmaBlockCount = 0;
    gDmaSegments = 0;
    note("dma: %u MiB window not usable (pa %#llx offset %llu/%llu segs %u contig %u blocks %u/%u)", mib,
         (unsigned long long)firstPa, (unsigned long long)offset, (unsigned long long)bytes, segCount,
         unsigned(contiguousAll), blockCount, wantBlocks);
    return false;
  }
  bzero(cached, size_t(bytes));
  syncDmaForDevice(cached, size_t(bytes));
  gDmaMap = nullptr;
  uint8_t *va = cached;
  gDmaBuffer = buffer;
  gDmaPa = firstPa;
  gDmaBlockCount = blockCount;
  gDmaSegments = segCount;
  gArgs.dmaMib = mib;
  // piano-wifi-iova=1: the chip's addresses are the 32-bit window's, which the SMMU translates to gDmaBlockPa[] (iovaWindow()
  // below, called once stream 0x1401 has its bank); otherwise they are physical, which only works while the stream bypasses.
  arenaInit(gArena, va, gArgs.iova ? uint64_t(kIovaWindowBase) : firstPa, uint32_t(bytes));
  note("dma: %u MiB at %#llx (%u seg(s), %s, %u x 2 MiB blocks, cached %p, coherent=%u), the endpoint's addresses are %s", mib,
       (unsigned long long)firstPa, segCount, contiguousAll ? "contiguous" : "multi-run", blockCount, va,
       unsigned(useCoherentDma()),
       gArgs.iova ? "this window's 32-bit addresses (stream 0x1401 translates)" : "physical (stream 0x1401 bypasses)");
  return true;
}

bool dmaWindow()
{
  if (gArena.va) return true;
  if (tryAllocDmaWindow(gArgs.dmaMib)) return true;
  if (gArgs.dmaMib > 96) {
    note("dma: retrying with 96 MiB after %u MiB allocation could not satisfy 2 MiB block layout", gArgs.dmaMib);
    if (tryAllocDmaWindow(96)) return true;
  }
  if (gArgs.dmaMib > 64) {
    note("dma: retrying with 64 MiB after %u MiB allocation could not satisfy 2 MiB block layout", gArgs.dmaMib);
    return tryAllocDmaWindow(64);
  }
  return false;
}

// ---- the 32-bit window for the endpoint's stream (WifiSmmuWindow.h), with piano-wifi-iova=1 ----
// The page table is a buffer of its own, not part of the window: the chip can reach every byte of the window, and its own
// translation tables must not be among them. The table is cacheable and cleaned to the point of coherency once, as the SMMU's
// walker is not coherent with the CPU's caches (the bank walks non-cacheable).
IOBufferMemoryDescriptor *gIovaTable;
iova::Window gIovaWindow;
iova::Plan gIovaPlan;
bool gMbiIovaMapped;

bool iovaWindow()
{
  if (!mapSmmu()) return false;
  if (!gDmaBlockCount) {
    note("iova: no DMA blocks available");
    return false;
  }
  const bool wantMbiPage = (gArgs.msiMode == kWifiMsiModeMbi);
  const uint64_t tableBytes = wantMbiPage ? iova::kTableBytesWithMsi : iova::kTableBytes;
  IOBufferMemoryDescriptor *table = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
      kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), tableBytes,
      0x0000000ffffff000ull);   // 36 bits, 4 KiB aligned
  if (!table || table->prepare() != kIOReturnSuccess) {
    if (table) table->release();
    note("iova: no page table of %llu bytes", (unsigned long long)tableBytes);
    return false;
  }
  IOByteCount contiguous = 0;
  const uint64_t tablePa = table->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
  uint64_t *words = static_cast<uint64_t *>(table->getBytesNoCopy());
  if (!tablePa || !words || contiguous < tableBytes) {
    table->complete();
    table->release();
    note("iova: the page table is not usable (pa %#llx)", (unsigned long long)tablePa);
    return false;
  }
  if (!iova::buildWindowBlocks(gIovaWindow, words, words + 512, tablePa, gDmaBlockPa, gDmaBlockCount, kIovaWindowBase)) {
    table->complete();
    table->release();
    note("iova: the window (%#x + %u MiB over %u blocks, first %#llx) does not fit the rule", kIovaWindowBase, gArgs.dmaMib,
         gDmaBlockCount, (unsigned long long)gDmaPa);
    return false;
  }
  gMbiIovaMapped = false;
  if (wantMbiPage) {
    const uint64_t l3Pa = tablePa + 2ull * kWifiIommuGranule;
    if (iova::mapDevicePage4k(gIovaWindow, words + 1024, l3Pa, kIovaMsiDoorbellBase, kGicdSetSpiNsrPage) &&
        iova::translate(gIovaWindow, kIovaMsiDoorbellBase + kGicdSetSpiNsrOffset) == kGicdSetSpiNsr) {
      gMbiIovaMapped = true;
      note("iova: mapped MBI Device-nGnRnE page %#x -> %#llx (doorbell %#x -> %#llx)",
           kIovaMsiDoorbellBase, (unsigned long long)kGicdSetSpiNsrPage,
           kIovaMsiDoorbellBase + kGicdSetSpiNsrOffset, (unsigned long long)kGicdSetSpiNsr);
    } else {
      note("iova: failed to map MBI Device-nGnRnE page %#x -> %#llx; mode 2 will fail closed",
           kIovaMsiDoorbellBase, (unsigned long long)kGicdSetSpiNsrPage);
    }
  }
  const uint32_t idr0Pre = smmuRead(iova::kIdr0);
  const bool skipTableClean = coherentPageTableSkip(gArgs.coherent != 0, gArgs.iova != 0, idr0Pre);
  if (shouldCleanForDma(skipTableClean)) cleanToPoc(words, size_t(tableBytes));
  else dsb();
  auto dropTable = [&]() {
    table->complete();
    table->release();
  };
  // The self-check before the chip is given any of these addresses: every block translates to where the block really is.
  for (uint32_t block = 0; block < gIovaWindow.blocks; ++block) {
    const uint64_t at = uint64_t(gIovaWindow.base) + uint64_t(block) * kIovaBlockBytes;
    if (iova::translate(gIovaWindow, at) == gDmaBlockPa[block]) continue;
    note("iova: the table does not translate %#llx: the window is not usable", (unsigned long long)at);
    dropTable();
    return false;
  }
  const char *failure = nullptr;
  uint32_t rbSctlr = 0, rbCba2r = 0, rbCbar = 0, rbTtbr0Hi = 0, rbTtbr0Lo = 0, rbTcr = 0, rbTcr2 = 0, rbMair0 = 0, rbFsr = 0;
  uint32_t rbSmr = 0, rbS2cr = 0;
  {
    Sm8750AppsSmmuGuard smmuGuard(0x57494630u);
    if (!smmuGuard.held) {
      gIovaPlan.error = "apps SMMU lock timeout";
    } else {
      gIovaPlan = iova::plan(kStreamEndpoint, kSmmuBytes, [](uint32_t off) { return smmuRead(off); });
      if (!gIovaPlan.error) {
        if (skipTableClean && !gIovaPlan.cttw) cleanToPoc(words, size_t(tableBytes));   // fail closed if CTTW cleared
        const bool verifyMair0 = (gArgs.coherent != 0 && gArgs.iova != 0 && gIovaPlan.cttw);
        const uint64_t deadline = nowMs() + 100;
        failure = iova::apply(gIovaPlan, kStreamEndpoint, tablePa, [](uint32_t off) { return smmuRead(off); },
                              [](uint32_t off, uint32_t v) { wr32(gSmmuVa + off, v); dsb(); },
                              [deadline] { return nowMs() >= deadline; }, tableBytes, verifyMair0);
        const uint32_t cb = gIovaPlan.cb;
        rbSctlr = smmuRead(cb + iova::kCbSctlr);
        rbCba2r = smmuRead(iova::cba2rOffset(gIovaPlan.bank));
        rbCbar = smmuRead(iova::cbarOffset(gIovaPlan.bank));
        rbTcr = smmuRead(cb + iova::kCbTcr);
        rbTcr2 = smmuRead(cb + iova::kCbTcr2);
        rbMair0 = smmuRead(cb + iova::kCbMair0);
        if (failure) {
          rbTtbr0Hi = smmuRead(cb + iova::kCbTtbr0Hi);
          rbTtbr0Lo = smmuRead(cb + iova::kCbTtbr0Lo);
          rbFsr = smmuRead(cb + iova::kCbFsr);
          wr32(gSmmuVa + cb + iova::kCbSctlr, 0);   // the bank off again: the stream never pointed at it
          dsb();
        } else {
          rbSmr = smmuRead(0x800 + 4 * gIovaPlan.slot);
          rbS2cr = smmuRead(0xc00 + 4 * gIovaPlan.slot);
        }
      }
    }
  }
  note("iova: window %#x + %u MiB -> %#llx in %u blocks of 2 MiB (%u seg(s)), table at %#llx; SMMU groups %u "
       "banks %u pages %u: %s slot %u bank %u (output %u bits)",
       gIovaWindow.base, gIovaWindow.bytes >> 20, (unsigned long long)gDmaPa, gIovaWindow.blocks, gDmaSegments,
       (unsigned long long)tablePa, gIovaPlan.groups, gIovaPlan.banks, gIovaPlan.pages,
       gIovaPlan.reuse ? "the stream's own" : "free", gIovaPlan.slot, gIovaPlan.bank, iova::kPaBits[gIovaPlan.pasize]);
  if (gIovaPlan.error) {
    note("iova: no context bank for stream %#x: %s", kStreamEndpoint, gIovaPlan.error);
    dropTable();
    return false;
  }
  if (failure) {
    note("iova: stream %#x did not take the window: %s", kStreamEndpoint, failure);
    note("iova: bank %u read back: sctlr %08x (wrote %08x) cba2r %08x (1) cbar %08x (%08x) ttbr0 %08x:%08x (%08x:%08x) tcr %08x (%08x) "
         "tcr2 %08x mair0 %08x (%08x) fsr %08x",
         gIovaPlan.bank, rbSctlr, iova::kSctlrWindow, rbCba2r, rbCbar, iova::kCbarStage1, rbTtbr0Hi, rbTtbr0Lo,
         iova::ttbr0Hi(tablePa, gIovaPlan.bank), uint32_t(tablePa), rbTcr, iova::kTcrWindow, rbTcr2, rbMair0,
         iova::kMair0Wb, rbFsr);
    dropTable();
    return false;
  }
  __atomic_store_n(&gSmmuCttw, gIovaPlan.cttw, __ATOMIC_RELEASE);
  __atomic_store_n(&gIovaTable, table, __ATOMIC_RELEASE);
  note("iova: stream %#x translates through bank %u (smr %08x s2cr %08x sctlr %08x tcr %08x tcr2 %08x mair0 %08x cbar %08x cba2r %08x cttw=%u coherent=%u)",
       kStreamEndpoint, gIovaPlan.bank, rbSmr, rbS2cr, rbSctlr, rbTcr, rbTcr2, rbMair0, rbCbar, rbCba2r,
       unsigned(gIovaPlan.cttw), unsigned(useCoherentDma()));
  return true;
}

IOMemoryMap *gBarMap;
uintptr_t gBarVa;
uint32_t gBarBytes;

bool mapBar(uint64_t pa, uint32_t bytes)
{
  if (gBarVa) return true;
  if (!pa || !bytes || bytes > 0x400000) return false;
  IODeviceMemory *m = IODeviceMemory::withRange(pa, bytes);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return false;
  gBarMap = map;
  gBarVa = uintptr_t(map->getVirtualAddress());
  gBarBytes = bytes;
  return true;
}

uint32_t barRd(void *, uint32_t off)
{
  if ((off & 3) || off + 4 > gBarBytes) {
    ++gBadAccess;
    return 0xffffffffu;
  }
  return rd32(gBarVa + off);
}
void barWr(void *, uint32_t off, uint32_t value)
{
  if ((off & 3) || off + 4 > gBarBytes) {
    ++gBadAccess;
    return;
  }
  dsb();   // order prior DMA ring/descriptor/payload stores before an MMIO doorbell (WC or coherent)
  wr32(gBarVa + off, value);
  dsb();
}
const MhiIo gMhiIo = {nullptr, barRd, barWr};

// The chip's own registers above 0x80000 through its remap window; level 4 reads only the SoC version, for the log, and level 6
// reaches the copy engine's rings the same way. One thread owns the window (this driver polls and never takes an interrupt), so
// the two accesses of a windowed read or write are never interleaved with another's.
uint32_t chipRead(uint32_t address)
{
  if (address < kChipWindowStart) return barRd(nullptr, address);
  barWr(nullptr, kChipWindowReg, kChipWindowEnable | ((address >> kChipWindowShift) & kChipWindowMask));
  (void)barRd(nullptr, kChipWindowReg);
  return barRd(nullptr, kChipWindowStart + (address & kChipWindowRange));
}
void chipWrite(uint32_t address, uint32_t value)
{
  if (address < kChipWindowStart) {
    barWr(nullptr, address, value);
    return;
  }
  barWr(nullptr, kChipWindowReg, kChipWindowEnable | ((address >> kChipWindowShift) & kChipWindowMask));
  (void)barRd(nullptr, kChipWindowReg);
  barWr(nullptr, kChipWindowStart + (address & kChipWindowRange), value);
}
uint32_t chipIoRead(void *, uint32_t address) { return chipRead(address); }
void chipIoWrite(void *, uint32_t address, uint32_t value) { chipWrite(address, value); }
const ChipIo gChipIo = {nullptr, chipIoRead, chipIoWrite};

// ---- level 4's diagnostics (P16, 2026-11-12: the boot loader never took the image, BHI status ffffffff, error ef0e0003) ----
// The MHI register block as the chip has it, eight words a line: the core registers, BHI (the serial number at +0x40 masked: it is
// per unit) and BHIe. Reads only, of registers both MHI hosts read.
void dumpRegs(const char *when, const char *what, uint32_t base, uint32_t bytes, uint32_t masked)
{
  for (uint32_t off = 0; off < bytes; off += 32) {
    char line[120];
    size_t n = 0;
    for (uint32_t k = off; k < off + 32 && k < bytes && n + 10 < sizeof line; k += 4)
      n += size_t(k == masked ? snprintf(line + n, sizeof line - n, " --------")
                              : snprintf(line + n, sizeof line - n, " %08x", barRd(nullptr, base + k)));
    note("level 4: %s: %s +%02x:%s", when, what, off, line);
  }
}
void dumpMhi(const char *when, const MhiBoot &b)
{
  dumpRegs(when, "MHI", 0, kMhiCoreDumpBytes, ~0u);
  dumpRegs(when, "BHI", b.bhi, kBhiDumpBytes, kBhiSerialNumber);
  dumpRegs(when, "BHIe", b.bhie, kBhieDumpBytes, ~0u);
}

// What level 4's loop watches besides the state machine, one line whenever any of it changes (at most kSnapLines lines).
struct MhiSnap {
  uint32_t status = 0, ee = 0, bhi = 0, err = 0, bhie = 0;
  bool operator!=(const MhiSnap &o) const { return status != o.status || ee != o.ee || bhi != o.bhi || err != o.err || bhie != o.bhie; }
};
constexpr unsigned kSnapLines = 48;
MhiSnap mhiSnap(const MhiBoot &b)
{
  MhiSnap s;
  s.status = barRd(nullptr, kMhiStatus);
  s.ee = barRd(nullptr, b.bhi + kBhiExecEnv);
  s.bhi = barRd(nullptr, b.bhi + kBhiStatus);
  s.err = barRd(nullptr, b.bhi + kBhiErrCode);
  s.bhie = barRd(nullptr, b.bhie + kBhieTxVecStatus);
  return s;
}
void noteSnap(const char *when, uint64_t ms, const MhiSnap &s)
{
  note("level 4: %s +%llu ms: MHISTATUS %08x (state %#x%s%s), EE %08x, BHI status %08x, error code %08x, BHIe status %08x", when,
       (unsigned long long)ms, s.status, (s.status >> kMhiStateShift) & 0xffu, (s.status & kMhiStatusReady) ? ", ready" : "",
       (s.status & kMhiStatusSysErr) ? ", SYSERR" : "", s.ee, s.bhi, s.err, s.bhie);
}

// The chip's power-on reset before BHI (WifiPbl.h chipPowerOnReset: ath12k's whole power-up recipe), then the MHI host's clear of
// the receive vector block. chipRead/chipWrite write the window register before every access, so the window the global reset
// clears needs nothing restored here.
void chipPowerOn(MhiBoot &b)
{
  ChipReset r;
  chipPowerOnReset(gChipIo, [](unsigned ms) { IOSleep(ms); }, b.bhi, r);
  const unsigned rx = mhiClearRxVectors(b);
  note("level 4: chip power-on reset: chip LTSSM %08x -> %08x (%u writes), GCC hot reset %08x -> %08x, interrupts cleared, QFPROM "
       "power %08x -> %08x (VDD4BLOW %s), BHIe vector words cleared, Q6 cookie %08x",
       r.ltssmBefore, r.ltssm, r.ltssmWrites, r.hotResetBefore, r.hotReset, r.qfpromBefore, r.qfprom,
       (r.qfpromBefore & kChipQfpromVdd4Blow) ? (r.qfprom & kChipQfpromVdd4Blow ? "was on, still on" : "was on, now off")
                                              : "was off",
       r.cookie);
  note("level 4: chip power-on reset: warm entry %08x -> %08x, reset cause %08x, global reset %08x -> %08x%s, MHISTATUS %08x -> "
       "%08x after MHICTRL's reset, EE %08x; %u receive vector words cleared",
       r.warm, r.warmAfter, r.cause, r.globalBefore, r.globalAfter, r.linkLost ? " (the link went down)" : "", r.mhiStatusBefore,
       r.mhiStatusAfter, r.ee, rx);
}

// What the boot loader reports it read from the chip's fuses (WifiPbl.h bhiIdentity): counts and a digest, never the values.
void noteIdentity(const char *when, const MhiBoot &b)
{
  if (b.bhi + kBhiOemPkHash + 4 * kBhiOemPkHashWords > b.reglen) return;
  const BhiIdentity id = bhiIdentity([](uint32_t off) { return barRd(nullptr, off); }, b.bhi);
  note("level 4: BHI identity %s: MSM hardware ID %u of %u words non-zero, OEM public key hash %u of %u non-zero (%u all ones), "
       "digest %08x",
       when, id.hwIdNonZero, kBhiMsmHwIdWords, id.pkHashNonZero, kBhiOemPkHashWords, id.pkHashAllOnes, id.digest);
}

// ---- the fourth round's diagnostics (docs §10.23): the MSI sink, the TLP counters of both ends, the image as the chip reads it ----
// The sink: one page of the DMA window, filled with a pattern; the endpoint's MSI points at it (all advertised vectors, base data
// kMsiSinkData with low 5 bits zero for up to 32 vectors), so any word that changed is a write the chip made into the window.
constexpr uint32_t kMsiSinkFill = 0xa5a5a5a5u;
constexpr uint16_t kMsiSinkData = 0x4d40;
uint8_t *gMsiSinkVa;
uint64_t gMsiSinkBus;
uint64_t gMsiSinkPageBus;
uint16_t gMsiDataBase = kMsiSinkData;
MsiSetup gMsi;
RasDes gRasRoot, gRasEndpoint;

// ---- DesignWare PCIe root-complex iMSI (mode 0: SPI 141, mode 1: SPI 140) & GICv3 MBI (mode 2: INTID 800..831) ----
// Pre-mapped uncached DBI page (covering 0x800..0xfff MSI regs) so the primary ISR never touches gWin/gHal locks.
static_assert(kDwMsiAddrLo >= 0x800u && kDwMsiStatus0 + 4u <= kDbiBytes, "DW iMSI regs must fit inside DBI 0x800..0xfff");
IOLock *gMsiDiagLock;
IOMemoryMap *gMsiDbiMap;
uintptr_t gMsiDbiVa;
IOMemoryMap *gMsiEpCfgMap;
uintptr_t gMsiEpCfgVa;
IOMemoryMap *gGicdMap;
uintptr_t gGicdVa;
volatile uint32_t gMsiDiagLive;         // 1 while PCIe clocks are up and DBI/cfg diag reads are safe
WifiMsiIrq gMsiIrqState;                // exclusively owned by primary ISR in mode 0/1
volatile uint32_t gIrqWake;             // set in primary ISR, consumed under gTxLock in waitForTx()
volatile uint32_t gMsiActiveMode;       // resolved active mode (0/1/2)
volatile uint32_t gMsiActiveSpi = kDwMsiSpi;
volatile uint32_t gMsiActiveIntid = kDwMsiIntid;
volatile uint32_t gMsiIrqSpiRegistered; // 1 once legacy/mode-1 armcpu_spi_attach() succeeded
volatile uint32_t gMsiIrqSpiRegIntid;   // INTID passed to armcpu_spi_attach() in mode 0/1
volatile uint32_t gMbiSpiRegisteredMask;// bitmask of vec 0..31 registered via armcpu_spi_attach(800+vec, true, ...)
volatile uint32_t gMbiSpiAttachedMask;  // bitmask of vec 0..31 currently enabled for MBI mode 2
volatile uint32_t gMbiUnconsumedRun;    // consecutive MBI IRQs without waitForTx() consuming gIrqWake
volatile uint32_t gMsiIrqHwArmed;       // 1 while DBI MSI receiver is unparked (PCIe clocks guaranteed on)
volatile uint32_t gMsiIrqAttached;      // 1 while receiver is live and not in storm fallback
volatile uint32_t gMsiIrqStormFallback; // 1 once storm fallback disabled receiver
volatile uint32_t gMsiIrqStormLogged;
volatile uint32_t gMsiIrqVectors;
volatile uint64_t gMsiIrqCount;
volatile uint64_t gMsiIrqEmpty;
volatile uint32_t gEffectiveIrqWatchdogMs;

void msiIrqWakeWaiter();

bool ensureGicdTyper(uint32_t *outTyper)
{
  if (!__atomic_load_n(&gGicdVa, __ATOMIC_ACQUIRE)) {
    IODeviceMemory *m = IODeviceMemory::withRange(kGicdBase, kWifiIommuGranule);
    IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    if (!map) return false;
    gGicdMap = map;
    __atomic_store_n(&gGicdVa, uintptr_t(map->getVirtualAddress()), __ATOMIC_RELEASE);
  }
  const uintptr_t gicd = __atomic_load_n(&gGicdVa, __ATOMIC_ACQUIRE);
  if (!gicd) return false;
  if (outTyper) *outTyper = rd32(gicd + kGicdTyperOffset);
  return true;
}

bool ensureMsiDbiMap()
{
  if (__atomic_load_n(&gMsiDbiVa, __ATOMIC_ACQUIRE)) return true;
  IODeviceMemory *m = IODeviceMemory::withRange(kDbi, kDbiBytes);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return false;
  gMsiDbiMap = map;
  __atomic_store_n(&gMsiDbiVa, uintptr_t(map->getVirtualAddress()), __ATOMIC_RELEASE);
  return true;
}

bool ensureMsiEpCfgMap()
{
  if (__atomic_load_n(&gMsiEpCfgVa, __ATOMIC_ACQUIRE)) return true;
  IODeviceMemory *m = IODeviceMemory::withRange(kConfig, kWifiIommuGranule);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return false;
  gMsiEpCfgMap = map;
  __atomic_store_n(&gMsiEpCfgVa, uintptr_t(map->getVirtualAddress()), __ATOMIC_RELEASE);
  return true;
}

void setMsiDiagLive(bool live)
{
  if (gMsiDiagLock) IOLockLock(gMsiDiagLock);
  __atomic_store_n(&gMsiDiagLive, live ? 1u : 0u, __ATOMIC_RELEASE);
  if (gMsiDiagLock) IOLockUnlock(gMsiDiagLock);
}

void mbiDisableAllVectors()
{
  const uint32_t mask = __atomic_load_n(&gMbiSpiRegisteredMask, __ATOMIC_ACQUIRE);
  for (uint32_t vec = 0; vec < kMsiMbiVecCount; ++vec) {
    if (mask & (1u << vec)) (void)armcpu_spi_set_enabled(mbiIntidForVector(vec), false);
  }
  __atomic_store_n(&gMbiSpiAttachedMask, 0u, __ATOMIC_RELEASE);
}

void msiPrimaryIrq(void *)
{
  const uintptr_t base = __atomic_load_n(&gMsiDbiVa, __ATOMIC_ACQUIRE);
  if (!base) return;
  const uint32_t status = rd32(base + kDwMsiStatus0);
  const WifiMsiIrqAction act = msiIrqStatusClear(gMsiIrqState, status);
  if (act.clearBits) {
    wr32(base + kDwMsiStatus0, act.clearBits);   // W1C: drop level-high line before EOI
    dsb();
  }
  __atomic_store_n(&gMsiIrqCount, gMsiIrqState.irqs, __ATOMIC_RELEASE);
  __atomic_store_n(&gMsiIrqEmpty, gMsiIrqState.empty, __ATOMIC_RELEASE);
  __atomic_store_n(&gMsiIrqVectors, gMsiIrqState.vectors, __ATOMIC_RELEASE);
  if (act.disableReceiver) {
    wr32(base + kDwMsiEnable0, 0u);
    wr32(base + kDwMsiMask0, kDwMsiAllVectors);
    dsb();
    __atomic_store_n(&gMsiIrqStormFallback, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gMsiIrqAttached, 0u, __ATOMIC_RELEASE);
  }
  if (act.wake) {
    msiIrqSignalWake(&gIrqWake);
    msiIrqWakeWaiter();
  }
}

void mbiPrimaryIrq(void *ctx)
{
  const uint32_t vec = uint32_t(uintptr_t(ctx)) & 0x1fu;
  if (__atomic_load_n(&gMsiIrqStormFallback, __ATOMIC_ACQUIRE)) return;
  __atomic_fetch_add(&gMsiIrqCount, 1ull, __ATOMIC_RELEASE);
  __atomic_fetch_or(&gMsiIrqVectors, 1u << vec, __ATOMIC_RELEASE);
  const uint32_t run = __atomic_add_fetch(&gMbiUnconsumedRun, 1u, __ATOMIC_ACQ_REL);
  if (run > kDwMsiEmptyStormLimit) {
    __atomic_store_n(&gMsiIrqStormFallback, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gMsiIrqAttached, 0u, __ATOMIC_RELEASE);
  }
  msiIrqSignalWake(&gIrqWake);
  msiIrqWakeWaiter();
}

void msiIrqDisarm(const char *why)
{
  setMsiDiagLive(false);
  const bool wasAttached = __atomic_exchange_n(&gMsiIrqAttached, 0u, __ATOMIC_ACQ_REL) != 0u;
  const bool wasHwArmed = __atomic_exchange_n(&gMsiIrqHwArmed, 0u, __ATOMIC_ACQ_REL) != 0u;
  const uint32_t regIntid = __atomic_load_n(&gMsiIrqSpiRegIntid, __ATOMIC_ACQUIRE);
  if (gMsiIrqSpiRegistered && regIntid) (void)armcpu_spi_set_enabled(regIntid, false);
  const uint32_t mbiMask = __atomic_load_n(&gMbiSpiRegisteredMask, __ATOMIC_ACQUIRE);
  if (mbiMask) mbiDisableAllVectors();
  const uintptr_t base = __atomic_load_n(&gMsiDbiVa, __ATOMIC_ACQUIRE);
  if (wasHwArmed && base) {
    wr32(base + kDwMsiEnable0, 0u);
    wr32(base + kDwMsiMask0, kDwMsiAllVectors);
    wr32(base + kDwMsiAddrLo, kDwMsiAddrLoParked);
    wr32(base + kDwMsiAddrHi, kDwMsiAddrHiParked);
    dsb();
    const uint32_t stale = rd32(base + kDwMsiStatus0);
    if (stale) {
      wr32(base + kDwMsiStatus0, stale);
      dsb();
    }
  }
  msiIrqClearWake(&gIrqWake);
  __atomic_store_n(&gMbiUnconsumedRun, 0u, __ATOMIC_RELEASE);
  if (wasAttached || wasHwArmed)
    note("msi-irq: disarmed mode=%u SPI %u (INTID %u) before %s (irqs=%llu empty=%llu vectors=0x%08x storm=%u)",
         __atomic_load_n(&gMsiActiveMode, __ATOMIC_ACQUIRE),
         __atomic_load_n(&gMsiActiveSpi, __ATOMIC_ACQUIRE),
         __atomic_load_n(&gMsiActiveIntid, __ATOMIC_ACQUIRE),
         why ? why : "teardown",
         (unsigned long long)__atomic_load_n(&gMsiIrqCount, __ATOMIC_ACQUIRE),
         (unsigned long long)__atomic_load_n(&gMsiIrqEmpty, __ATOMIC_ACQUIRE),
         __atomic_load_n(&gMsiIrqVectors, __ATOMIC_ACQUIRE),
         __atomic_load_n(&gMsiIrqStormFallback, __ATOMIC_ACQUIRE));
}

void srngMsiDisarmOnStorm();

void msiIrqCheckStormFallback()
{
  if (!__atomic_load_n(&gMsiIrqStormFallback, __ATOMIC_ACQUIRE)) return;
  if (__atomic_exchange_n(&gMsiIrqStormLogged, 1u, __ATOMIC_ACQ_REL)) return;
  const uint32_t regIntid = __atomic_load_n(&gMsiIrqSpiRegIntid, __ATOMIC_ACQUIRE);
  if (gMsiIrqSpiRegistered && regIntid) (void)armcpu_spi_set_enabled(regIntid, false);
  if (__atomic_load_n(&gMbiSpiRegisteredMask, __ATOMIC_ACQUIRE)) mbiDisableAllVectors();
  srngMsiDisarmOnStorm();
  note("msi-irq: storm fallback detected (>%u); mode=%u SPI %u masked, falling back to polling",
       kDwMsiEmptyStormLimit,
       __atomic_load_n(&gMsiActiveMode, __ATOMIC_ACQUIRE),
       __atomic_load_n(&gMsiActiveSpi, __ATOMIC_ACQUIRE));
}

bool mbiIrqArmVectors()
{
  const uint32_t wantMask = mbiActiveVecMask(gArgs.dpFull23 != 0);
  uint32_t regMask = __atomic_load_n(&gMbiSpiRegisteredMask, __ATOMIC_ACQUIRE);
  uint32_t enabledMask = 0u;
  gMsiIrqState.reset();
  __atomic_store_n(&gMsiIrqCount, 0ull, __ATOMIC_RELEASE);
  __atomic_store_n(&gMsiIrqEmpty, 0ull, __ATOMIC_RELEASE);
  __atomic_store_n(&gMsiIrqVectors, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gMsiIrqStormFallback, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gMsiIrqStormLogged, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gMbiUnconsumedRun, 0u, __ATOMIC_RELEASE);
  msiIrqClearWake(&gIrqWake);

  for (uint32_t vec = 0; vec < kMsiMbiVecCount; ++vec) {
    const uint32_t bit = 1u << vec;
    if (!(wantMask & bit)) continue;
    const uint32_t intid = mbiIntidForVector(vec);
    if (!(regMask & bit)) {
      uint32_t readback = 0;
      uint64_t router = 0;
      const IOReturn rc = armcpu_spi_attach(intid, true, mbiPrimaryIrq,
                                            reinterpret_cast<void *>(uintptr_t(vec)), &readback, &router);
      if (rc == kIOReturnSuccess) {
        regMask |= bit;
        __atomic_store_n(&gMbiSpiRegisteredMask, regMask, __ATOMIC_RELEASE);
      }
      if (rc != kIOReturnSuccess || (readback & 0x7u) != 0x7u) {
        mbiDisableAllVectors();
        note("level 4: msi-irq(mbi): INTID %u (vec %u) attach failed rc=%#x readback=%#x want=0x7 (registered=0x%08x); failing closed",
             intid, vec, unsigned(rc), readback, regMask);
        return false;
      }
    } else {
      const IOReturn rc = armcpu_spi_set_enabled(intid, true);
      if (rc != kIOReturnSuccess) {
        mbiDisableAllVectors();
        note("level 4: msi-irq(mbi): INTID %u (vec %u) re-enable failed rc=%#x; failing closed",
             intid, vec, unsigned(rc));
        return false;
      }
    }
    enabledMask |= bit;
  }
  __atomic_store_n(&gMbiSpiAttachedMask, enabledMask, __ATOMIC_RELEASE);
  note("level 4: msi-irq(mbi): attached edge-rising SPI %u..%u (INTID %u..%u) mask=0x%08x",
       kMsiMbiSpiBase, kMsiMbiSpiBase + kMsiMbiVecCount - 1u,
       kMsiMbiIntidBase, kMsiMbiIntidBase + kMsiMbiVecCount - 1u, enabledMask);
  return true;
}

void msiIrqArm(uint64_t msiBus, const WifiMsiModeConfig &cfg)
{
  if (!gArgs.irq || !msiBus) return;
  // Pre-map the full page-aligned uncached DBI window once before attaching so the ISR never acquires locks or maps memory.
  if (gMsiDiagLock) IOLockLock(gMsiDiagLock);
  const bool dbiOk = ensureMsiDbiMap();
  if (gMsiDiagLock) IOLockUnlock(gMsiDiagLock);
  if (!dbiOk) {
    note("level 4: msi-irq: cannot pre-map DBI MSI page (%#llx + %#x); staying polled",
         (unsigned long long)kDbi, uint32_t(kDbiBytes));
    return;
  }
  const uintptr_t base = __atomic_load_n(&gMsiDbiVa, __ATOMIC_ACQUIRE);
  const uint32_t prevIntid = __atomic_load_n(&gMsiIrqSpiRegIntid, __ATOMIC_ACQUIRE);
  if (gMsiIrqSpiRegistered && prevIntid) (void)armcpu_spi_set_enabled(prevIntid, false);
  gMsiIrqState.reset();
  __atomic_store_n(&gMsiIrqCount, 0ull, __ATOMIC_RELEASE);
  __atomic_store_n(&gMsiIrqEmpty, 0ull, __ATOMIC_RELEASE);
  __atomic_store_n(&gMsiIrqVectors, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gMsiIrqStormFallback, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gMsiIrqStormLogged, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gMbiUnconsumedRun, 0u, __ATOMIC_RELEASE);
  msiIrqClearWake(&gIrqWake);

  // Unpark DBI iMSI receiver onto msiBus, unmask and enable all 32 vectors, and clear any stale latched status.
  wr32(base + kDwMsiEnable0, 0u);
  wr32(base + kDwMsiMask0, kDwMsiAllVectors);
  dsb();
  const uint32_t stale = rd32(base + kDwMsiStatus0);
  if (stale) {
    wr32(base + kDwMsiStatus0, stale);
    dsb();
  }
  wr32(base + kDwMsiAddrLo, uint32_t(msiBus & 0xffffffffu));
  wr32(base + kDwMsiAddrHi, uint32_t(msiBus >> 32));
  wr32(base + kDwMsiMask0, 0u);
  wr32(base + kDwMsiEnable0, kDwMsiAllVectors);
  dsb();
  __atomic_store_n(&gMsiIrqHwArmed, 1u, __ATOMIC_RELEASE);
  __atomic_store_n(&gMsiActiveMode, cfg.mode, __ATOMIC_RELEASE);
  __atomic_store_n(&gMsiActiveSpi, cfg.spi, __ATOMIC_RELEASE);
  __atomic_store_n(&gMsiActiveIntid, cfg.intid, __ATOMIC_RELEASE);

  if (!gMsiIrqSpiRegistered || prevIntid != cfg.intid) {
    uint32_t readback = 0;
    uint64_t router = 0;
    const IOReturn rc = armcpu_spi_attach(cfg.intid, false, msiPrimaryIrq, nullptr, &readback, &router);
    if (rc == kIOReturnSuccess && (readback & 0x7u) == 0x3u) {
      __atomic_store_n(&gMsiIrqSpiRegIntid, cfg.intid, __ATOMIC_RELEASE);
      __atomic_store_n(&gMsiIrqSpiRegistered, 1u, __ATOMIC_RELEASE);
      __atomic_store_n(&gMsiIrqAttached, 1u, __ATOMIC_RELEASE);
      note("level 4: msi-irq: mode=%u attached SPI %u (INTID %u, level-high) readback %#x router %#llx addr %#llx",
           cfg.mode, cfg.spi, cfg.intid, readback, (unsigned long long)router, (unsigned long long)msiBus);
      return;
    }
    if (rc == kIOReturnSuccess) {
      __atomic_store_n(&gMsiIrqSpiRegIntid, cfg.intid, __ATOMIC_RELEASE);
      __atomic_store_n(&gMsiIrqSpiRegistered, 1u, __ATOMIC_RELEASE);
      (void)armcpu_spi_set_enabled(cfg.intid, false);
    }
    msiIrqDisarm("attach failure");
    note("level 4: msi-irq: mode=%u SPI %u attach failed (rc=%#x readback=%#x); staying polled",
         cfg.mode, cfg.spi, unsigned(rc), readback);
    return;
  }

  const IOReturn rc = armcpu_spi_set_enabled(cfg.intid, true);
  if (rc == kIOReturnSuccess) {
    __atomic_store_n(&gMsiIrqAttached, 1u, __ATOMIC_RELEASE);
    note("level 4: msi-irq: mode=%u re-enabled SPI %u (INTID %u) addr %#llx",
         cfg.mode, cfg.spi, cfg.intid, (unsigned long long)msiBus);
  } else {
    msiIrqDisarm("re-enable failure");
    note("level 4: msi-irq: mode=%u SPI %u re-enable failed (rc=%#x); staying polled", cfg.mode, cfg.spi, unsigned(rc));
  }
}

uint32_t cfgRd(uint32_t off) { return hwRead(nullptr, kWinCfg, off); }
void msiWr(uint32_t off, uint32_t v) { hwWrite(nullptr, kWinCfg, off, v, "endpoint MSI capability / command"); }
void cfgWr(uint32_t off, uint32_t v) { hwWrite(nullptr, kWinCfg, off, v, "endpoint TLP counter control"); }
uint32_t dbiRd(uint32_t off) { return hwRead(nullptr, kWinDbi, off); }
void dbiWr(uint32_t off, uint32_t v) { hwWrite(nullptr, kWinDbi, off, v, "root port TLP counter control"); }

void msiSink(const LinkState &link)
{
  uint64_t sinkBus = 0;
  uint8_t *va = arenaAlloc(gArena, kWifiIommuGranule, &sinkBus);
  if (!va) {
    note("level 4: msi: no room for the sink page");
    return;
  }
  for (uint32_t i = 0; i < kWifiIommuGranule; i += 4) *reinterpret_cast<volatile uint32_t *>(va + i) = kMsiSinkFill;
  dsb();
  uint32_t gicdTyper = 0;
  bool gicdOk = false;
  if (gMsiDiagLock) IOLockLock(gMsiDiagLock);
  (void)ensureMsiDbiMap();
  (void)ensureMsiEpCfgMap();
  gMsiSinkVa = va;
  gMsiSinkPageBus = sinkBus;
  gMsiSinkBus = sinkBus;
  gMsiDataBase = kMsiSinkData;
  gicdOk = ensureGicdTyper(&gicdTyper);
  if (gMsiDiagLock) IOLockUnlock(gMsiDiagLock);
  const bool gicdMbisOk = gicdOk && gicdTyperHasMbis(gicdTyper);
  WifiMsiModeConfig cfg = resolveMsiModeConfig(gArgs.msiMode, kMsiSinkData, gicdMbisOk,
                                               gArgs.iova != 0, gMbiIovaMapped, kIovaMsiDoorbellBase);
  if (cfg.failClosed) {
    note("level 4: msi-irq: requested mode=%u failed closed (%s); falling back to mode 0 sink/polled",
         gArgs.msiMode, cfg.reason ? cfg.reason : "unavailable");
  }

  // Park DesignWare iMSI receiver before programming endpoint MSI.
  hwWrite(nullptr, kWinDbi, kDwMsiEnable0, 0u, "DW MSI enable0 off");
  hwWrite(nullptr, kWinDbi, kDwMsiMask0, kDwMsiAllVectors, "DW MSI mask0 all");
  hwWrite(nullptr, kWinDbi, kDwMsiAddrLo, kDwMsiAddrLoParked, "DW MSI addr lo parked");
  hwWrite(nullptr, kWinDbi, kDwMsiAddrHi, kDwMsiAddrHiParked, "DW MSI addr hi parked");

  bool mbiArmed = false;
  uint64_t targetBus = sinkBus;
  uint16_t targetData = kMsiSinkData;
  if (cfg.useMbi && gArgs.irq) {
    // Attach edge-rising MBI handlers BEFORE pointing the endpoint at GICD_SETSPI_NSR.
    if (mbiIrqArmVectors()) {
      mbiArmed = true;
      targetBus = cfg.targetBus;
      targetData = cfg.dataBase;
    } else {
      note("level 4: msi-irq(mbi): failing closed to sink page / polled");
      cfg.useMbi = false;
      cfg.failClosed = true;
      cfg.mode = kWifiMsiModeLegacySpi141;
      cfg.spi = kDwMsiSpi;
      cfg.intid = kDwMsiIntid;
      cfg.dataBase = kMsiSinkData;
    }
  }

  MsiSetup msiLocal;
  const bool on = msiEnable(msiLocal, cfgRd, msiWr, link.endpointMsiCap, targetBus, targetData);
  if (gMsiDiagLock) IOLockLock(gMsiDiagLock);
  gMsi = msiLocal;
  if (on) {
    gMsiSinkBus = targetBus;
    gMsiDataBase = targetData;
  }
  __atomic_store_n(&gMsiDiagLive, 1u, __ATOMIC_RELEASE);
  if (gMsiDiagLock) IOLockUnlock(gMsiDiagLock);
  if (on) {
    note("level 4: msi: cap %#x control %04x -> %04x (%s addresses), address %08x:%08x data %04x, command %08x: %u vector(s) (mode %u)",
         msiLocal.cap, msiLocal.ctlBefore, msiLocal.ctl, msiLocal.is64 ? "64-bit" : "32-bit", msiLocal.addressHi,
         msiLocal.addressLo, msiLocal.data, msiLocal.command, msiLocal.vectors, cfg.mode);
    note("level 4: msi: target bus %#llx (sink page bus %#llx, data_base %#x)",
         (unsigned long long)targetBus, (unsigned long long)sinkBus, uint32_t(targetData));
  } else {
    note("level 4: msi: cap %#x control %04x -> %04x (%s addresses), address %08x:%08x data %04x, command %08x: not enabled: %s",
         msiLocal.cap, msiLocal.ctlBefore, msiLocal.ctl, msiLocal.is64 ? "64-bit" : "32-bit", msiLocal.addressHi,
         msiLocal.addressLo, msiLocal.data, msiLocal.command, msiLocal.why);
    if (mbiArmed) {
      mbiDisableAllVectors();
      mbiArmed = false;
    }
  }

  if (mbiArmed) {
    __atomic_store_n(&gMsiActiveMode, cfg.mode, __ATOMIC_RELEASE);
    __atomic_store_n(&gMsiActiveSpi, cfg.spi, __ATOMIC_RELEASE);
    __atomic_store_n(&gMsiActiveIntid, cfg.intid, __ATOMIC_RELEASE);
    __atomic_store_n(&gMsiIrqAttached, 1u, __ATOMIC_RELEASE);
  } else if (on && gArgs.irq && !cfg.failClosed) {
    msiIrqArm(targetBus, cfg);
  } else {
    __atomic_store_n(&gMsiActiveMode, cfg.mode, __ATOMIC_RELEASE);
    __atomic_store_n(&gMsiActiveSpi, cfg.spi, __ATOMIC_RELEASE);
    __atomic_store_n(&gMsiActiveIntid, cfg.intid, __ATOMIC_RELEASE);
    note("level 4: msi-irq: DBI iMSI parked (piano-wifi-irq=%u, msi_on=%u, msi_mode=%u, fail_closed=%u)",
         gArgs.irq, on ? 1u : 0u, gArgs.msiMode, cfg.failClosed ? 1u : 0u);
  }
}

// What the chip wrote into the sink: the first changed words (an MSI write is one word, the data in its low half).
void msiSinkReport(const char *when)
{
  if (!gMsiSinkVa) return;
  unsigned changed = 0, first = ~0u;
  uint32_t firstValue = 0;
  for (uint32_t i = 0; i < kWifiIommuGranule; i += 4) {
    const uint32_t v = *reinterpret_cast<volatile uint32_t *>(gMsiSinkVa + i);
    if (v == kMsiSinkFill) continue;
    if (!changed++) {
      first = i;
      firstValue = v;
    }
  }
  if (!changed) {
    note("dma: msi sink %s: untouched (no write from the chip reached the window%s)", when,
         gMsi.enabled ? "" : "; MSI was not enabled");
  } else {
    const uint32_t vectors = gMsi.vectors ? gMsi.vectors : 1u;
    const uint16_t low = uint16_t(firstValue & 0xffffu);
    const uint16_t mask = uint16_t(~(vectors - 1u));
    const bool isMsi = (low & mask) == (gMsi.data & mask);
    if (isMsi)
      note("dma: msi sink %s: %u word(s) changed, the first at +%#x = %08x (MSI vector %u): the chip's writes reach the window",
           when, changed, first, firstValue, unsigned(low & (vectors - 1u)));
    else
      note("dma: msi sink %s: %u word(s) changed, the first at +%#x = %08x (not the MSI data): the chip's writes reach the window",
           when, changed, first, firstValue);
  }
  // Only probe a separate cached alias when a distinct WC mapping was used and saw no MSI writes.
  if (!changed && gDmaMap && gDmaBuffer && gMsiSinkPageBus >= gArena.bus && (gMsiSinkPageBus - gArena.bus) + kWifiIommuGranule <= gArena.bytes) {
    const uint8_t *cached = static_cast<const uint8_t *>(gDmaBuffer->getBytesNoCopy()) + (gMsiSinkPageBus - gArena.bus);
    unsigned cChanged = 0, cFirst = ~0u;
    uint32_t cVal = 0;
    for (uint32_t i = 0; i < kWifiIommuGranule; i += 4) {
      const uint32_t v = *reinterpret_cast<const volatile uint32_t *>(cached + i);
      if (v == kMsiSinkFill) continue;
      if (!cChanged++) {
        cFirst = i;
        cVal = v;
      }
    }
    if (cChanged)
      note("dma: msi sink %s (CACHED alias): %u word(s) differ from fill, first +%#x = %08x (wc[0]=%08x)", when, cChanged,
           cFirst, cVal, *reinterpret_cast<volatile uint32_t *>(gMsiSinkVa));
    else
      note("dma: msi sink %s (CACHED alias): all fill (%08x)", when, kMsiSinkFill);
  }
  if (gMsi.cap && (gMsi.ctlBefore & kMsiCtlMask)) {
    const uint32_t maskOff = gMsi.cap + (gMsi.is64 ? 0x10u : 0xcu);
    note("dma: msi cap %#x %s: ctl %04x mask %08x pending %08x", gMsi.cap, when, cfgRd(gMsi.cap) >> 16, cfgRd(maskOff),
         cfgRd(maskOff + 4));
  }
}

void rasArm()
{
  if (!gArgs.ras) return;
  gRasRoot.at = rasDesFind(dbiRd);
  gRasEndpoint.at = rasDesFind(cfgRd);
  rasDesArm(gRasRoot, dbiRd, dbiWr);
  rasDesArm(gRasEndpoint, cfgRd, cfgWr);
  note("level 4: TLP counters: root port %s%#x (%u of %u on), endpoint %s%#x (%u of %u on)", gRasRoot.at ? "at " : "none ",
       gRasRoot.at, __builtin_popcount(gRasRoot.on), kRasEventCount, gRasEndpoint.at ? "at " : "none ", gRasEndpoint.at,
       __builtin_popcount(gRasEndpoint.on), kRasEventCount);
}

void rasLine(const char *who, const RasDes &r)
{
  if (!r.at) return;
  char line[300];
  size_t n = 0;
  for (unsigned i = 0; i < kRasEventCount && n + 24 < sizeof line; ++i)
    n += size_t(((r.on >> i) & 1u) ? snprintf(line + n, sizeof line - n, " %s %u", kRasEvents[i].name, r.delta[i])
                                   : snprintf(line + n, sizeof line - n, " %s -", kRasEvents[i].name));
  note("dma: TLPs since the doorbell, %s:%s", who, line);
}

void rasReport()
{
  if (!gArgs.ras) return;
  rasDesRead(gRasRoot, dbiRd, dbiWr);
  rasDesRead(gRasEndpoint, cfgRd, cfgWr);
  rasLine("root port", gRasRoot);
  rasLine("endpoint", gRasEndpoint);
  if (!gRasRoot.at) return;
  // The reading (§8.4): reads from the chip, and what went back. A 512 KiB image is about a thousand reads of 512 bytes.
  const uint32_t reads = rasDelta(gRasRoot, 7, 0x0c), data = rasDelta(gRasRoot, 7, 0x07), bare = rasDelta(gRasRoot, 7, 0x06);
  if (!rasOn(gRasRoot, 7, 0x0c)) return;
  if (!reads)
    note("dma: the root port received no read request from the chip: the boot loader refused before it fetched anything");
  else
    note("dma: the chip asked for data %u time(s); the root port answered with %u completion(s) with data and %u without (%s)",
         reads, data, bare, bare ? "errors: a read the SMMU or the NoC refused" : data ? "the reads were served" : "no answer");
}

// The image as the chip reads it: the boot loader's buffer and the file's parts in the window, read through its write-combined
// mapping (DRAM), against the stock file's identity.
struct ImageParts {
  Span spans[1 + kMhiMaxSegments];
  unsigned count = 0, fileFrom = 0;   // the file is spans[fileFrom .. count)
  uint32_t bytes = 0;
};
ImageParts gImage;
constexpr uint32_t kBounceBytes = 16384;

void imageHash(const char *when, bool whole)
{
  if (!gImage.count) return;
  uint8_t *bounce = static_cast<uint8_t *>(IOMallocData(kBounceBytes));
  if (!bounce) return note("firmware: %s: no buffer to hash the image through", when);
  auto copy = [](uint8_t *to, const uint8_t *from, uint32_t n) { memcpy(to, from, n); };
  uint8_t sbl[32], file[32];
  hashSpans(gImage.spans, 1, bounce, kBounceBytes, copy, sbl);
  const bool sblStock = sha256Same(sbl, kAmssStockSblSha256);
  if (!whole) {
    IOFreeData(bounce, kBounceBytes);
    note("firmware: %s: the boot loader in the window %s (sha256 %02x%02x%02x%02x...)", when,
         sblStock ? "is still the stock file's first 512 KiB" : "is NOT the stock file's first 512 KiB", sbl[0], sbl[1], sbl[2],
         sbl[3]);
    return;
  }
  // The whole file: the boot loader's buffer is its first 512 KiB, the segments the rest (peach's split; WCN7850's layout would
  // carry the whole file in the segments, and the line says so).
  hashSpans(gImage.spans + gImage.fileFrom, gImage.count - gImage.fileFrom, bounce, kBounceBytes, copy, file);
  IOFreeData(bounce, kBounceBytes);
  const bool fileStock = gImage.bytes == kAmssStockBytes && sha256Same(file, kAmssStockSha256);
  note("firmware: %s: boot loader sha256 %02x%02x%02x%02x... (%s), the file as the window holds it, %u bytes, sha256 "
       "%02x%02x%02x%02x... (%s)",
       when, sbl[0], sbl[1], sbl[2], sbl[3], sblStock ? "the stock file's first 512 KiB" : "NOT the stock boot loader", gImage.bytes,
       file[0], file[1], file[2], file[3], fileStock ? "matches the board firmware manifest" : "board firmware digest mismatch");
}

// After a failed level 4: where the chip's DMA went. The PCI status and AER words of both ends (a request the root complex
// refused leaves "received master/target abort" or an AER bit in the endpoint; a completion that never came, a completion
// timeout), the controller's interrupt status, the SMMU's global fault (an unmatched stream: sGFSYNR1 holds the stream it came
// with) and the endpoint bank's fault registers. Reads only.
uint32_t aerAt(unsigned win)
{
  uint32_t at = kExtCapStart;
  for (unsigned guard = 0; at >= kExtCapStart && at + 0x14 <= 0x1000 && guard < 32; ++guard) {
    const uint32_t h = hwRead(nullptr, win, at);
    if (!h || h == 0xffffffffu) return 0;
    if ((h & 0xffffu) == kExtCapAer) return at;
    at = (h >> 20) & 0xffcu;
  }
  return 0;
}
void dmaReport(const LinkState &link)
{
  const uint32_t epAer = aerAt(kWinCfg), rpAer = aerAt(kWinDbi), epStatus = hwRead(nullptr, kWinCfg, 0x04);
  note("dma: endpoint command/status %08x%s, device control/status %08x; AER%s uncorrectable %08x correctable %08x", epStatus,
       (epStatus & kStatusErrorBits) ? " (error bits set)" : "", link.endpointCap ? hwRead(nullptr, kWinCfg, link.endpointCap + 0x08) : 0,
       epAer ? "" : " (no capability)", epAer ? hwRead(nullptr, kWinCfg, epAer + kAerUncorrectable) : 0,
       epAer ? hwRead(nullptr, kWinCfg, epAer + kAerCorrectable) : 0);
  note("dma: root port command/status %08x, secondary status %04x, device control/status %08x, BAR0 %08x BAR1 %08x mem %08x; "
       "AER%s uncorrectable %08x correctable %08x; PARF interrupt status %08x; DW MSI addr %08x:%08x en0 %08x st0 %08x",
       hwRead(nullptr, kWinDbi, kDbiCommand), hwRead(nullptr, kWinDbi, 0x1c) >> 16,
       link.expCap ? hwRead(nullptr, kWinDbi, link.expCap + 0x08) : 0, hwRead(nullptr, kWinDbi, 0x10), hwRead(nullptr, kWinDbi, 0x14),
       hwRead(nullptr, kWinDbi, kDbiMemBaseLimit),
       rpAer ? "" : " (no capability)", rpAer ? hwRead(nullptr, kWinDbi, rpAer + kAerUncorrectable) : 0,
       rpAer ? hwRead(nullptr, kWinDbi, rpAer + kAerCorrectable) : 0, hwRead(nullptr, kWinParf, kParfIntAllStatus),
       hwRead(nullptr, kWinDbi, 0x824), hwRead(nullptr, kWinDbi, 0x820), hwRead(nullptr, kWinDbi, 0x828),
       hwRead(nullptr, kWinDbi, 0x830));
  note("dma: PARF sys %08x 2c4 %08x 1a8 %08x 350 %08x 358 %08x 35c %08x 634 %08x; DBI 714 %08x; in-iATU 0=%08x/%08x 1=%08x/%08x",
       hwRead(nullptr, kWinParf, kParfSysCtrl), hwRead(nullptr, kWinParf, kParfLinkCtrl),
       hwRead(nullptr, kWinParf, kParfAxiMstrWrAddrHalt), hwRead(nullptr, kWinParf, kParfDbiBase),
       hwRead(nullptr, kWinParf, kParfSlvSpace), hwRead(nullptr, kWinParf, kParfSlvSpaceHi),
       hwRead(nullptr, kWinParf, kParfAtuBase), hwRead(nullptr, kWinDbi, kDbiLaneSkew),
       hwRead(nullptr, kWinAtu, 0x100), hwRead(nullptr, kWinAtu, 0x104),
       hwRead(nullptr, kWinAtu, 0x300), hwRead(nullptr, kWinAtu, 0x304));
  if (!gSmmuVa) return;
  note("dma: SMMU sCR0 %08x, global fault sGFSR %08x sGFSYNR0 %08x sGFSYNR1 %08x (stream %#x) sGFSYNR2 %08x sGFAR %08x:%08x",
       smmuRead(0x000), smmuRead(0x048), smmuRead(0x050), smmuRead(0x054), smmuRead(0x054) & 0xffffu, smmuRead(0x058),
       smmuRead(0x044), smmuRead(0x040));
  const bool window = gArgs.iova && !gIovaPlan.error && gIovaPlan.cb;
  const unsigned bank = window ? gIovaPlan.bank : gEndpointBank;
  if (bank == ~0u) return;
  const uint32_t cb = window ? gIovaPlan.cb : (gSmmuPages + bank) * kWifiIommuGranule;
  note("dma: SMMU bank %u (%s): sctlr %08x tcr %08x tcr2 %08x mair0 %08x cbar %08x cba2r %08x fsr %08x far %08x:%08x fsynr0 %08x",
       bank, window ? "the 32-bit window" : "bypass", smmuRead(cb + iova::kCbSctlr), smmuRead(cb + iova::kCbTcr),
       smmuRead(cb + iova::kCbTcr2), smmuRead(cb + iova::kCbMair0), smmuRead(iova::cbarOffset(bank)),
       smmuRead(iova::cba2rOffset(bank)), smmuRead(cb + iova::kCbFsr), smmuRead(cb + 0x064), smmuRead(cb + 0x060),
       smmuRead(cb + 0x068));
}

MhiContexts gContexts;
Ipcr gIpcr;                       // level 5's two channels, planned by level 4 before the boot when level 5 follows
bool gIpcrPlanned;
uint32_t gMhiRegLen;
MhiBoot gBoot;                   // level 4's register layout (BHI, BHIe), for the crash report of any later level
const LinkState *gLinkState;      // for dmaReport after a crash

struct ChipQuiesce {
  bool done = false;
  bool msiOff = false;
  ChipReset reset;
};
ChipQuiesce gQuiesce;
PcieAspmState gAspm;

void aspmRestoreNow(const char *why)
{
  if (!gAspm.active) return;
  const bool ok = pcieAspmRestore(gHwL2, gAspm);
  note("pcie0 ASPM restore (%s): %s", why, ok ? "restored before transition" : "skipped (controller inaccessible)");
}

void chipQuiesce()
{
  renew(gQuiesce);
  aspmRestoreNow("chipQuiesce");
  if (!gLinkState || !gBarVa || !gWin[kWinDbi].va || !gWin[kWinGcc].va || !gWin[kWinCfg].va ||
      !pcieAccessible(gHwL2) || !(hwRead(nullptr, kWinDbi, kPortDebug1) & kPortDebug1LinkUp))
    return;
  if (gMsi.enabled && gMsi.cap) {
    msiWr(gMsi.cap, cfgRd(gMsi.cap) & ~(uint32_t(kMsiCtlEnable) << 16));
    gQuiesce.msiOff = true;
  }
  chipSwReset(gChipIo, [](unsigned ms) { IOSleep(ms); }, gQuiesce.reset);
  gQuiesce.done = true;
}

template <class EndpointOff>
PcieSuspend pcieSuspendNow(PowerState &power, const Options &opt, EndpointOff endpointOff)
{
  chipQuiesce();
  PcieSuspend st;
  if (gWin[kWinGcc].va && gWin[kWinTcsr].va && gWin[kWinParf].va && gWin[kWinDbi].va) {
    st = pcieSuspend(gHwL2, power, opt, endpointOff, kPmeTurnOffVerifiedSm8635, &gAspm);
  } else {
    safeOffOrdered(gHwL2, power, opt);
    endpointOff();
    st.down = pcieDownNowL2();
  }
  const char *pmeState = !st.l2.accessible ? "ctrl-down"
                         : !st.l2.linkUp ? "link-down"
                         : st.l2.skippedUnverified ? "skipped-unverified(ELBI+0x04)"
                         : st.l2.sent ? (st.l2.reached ? "sent+l2"
                                                       : (st.l2.clearedOnTimeout ? "sent+timeout(cleared)" : "sent+timeout"))
                         : "skipped";
  IOLog("PianoWifi: pcie0 suspend (l2-sleep=1): chip reset %u (msi off %u, global %08x -> %08x%s), "
        "pme %s (ELBI+0x04 %08x -> %08x%s, LTSSM %08x -> %08x [%#x -> %#x], PM_STTS %08x -> %08x, %u polls); "
        "PERST# 1ms -> WLAN_EN low; SN4 withdrawn %u; down %u gdsc %08x/%08x clkref %08x\n",
        gQuiesce.done, gQuiesce.msiOff, gQuiesce.reset.globalBefore, gQuiesce.reset.globalAfter,
        gQuiesce.reset.linkLost ? " linkLost" : "", pmeState,
        st.l2.elbiBefore, st.l2.elbiAfter, st.l2.clearedStale ? " stale-cleared" : "",
        st.l2.ltssmBefore, st.l2.ltssmAfter,
        st.l2.ltssmBefore & kLtssmMask, st.l2.ltssmAfter & kLtssmMask,
        st.l2.pmSttsBefore, st.l2.pmSttsAfter, st.l2.polls,
        st.down.busReleased, st.down.ok(), st.down.gdscAfter, st.down.phyGdscAfter, st.down.clkrefAfter);
  return st;
}

// ---- the crash dump (WifiRddm.h, docs §10.24) ----
// Given to the chip before the boot loader's doorbell, right after the receive block's clear, as the MHI host gives its table in
// the power-up's preparation; read back once the firmware reports its crash dump environment or a system error.
Rddm gRddm;
bool gRddmArmed, gCrashReported;
constexpr uint32_t kRddmEnterMs = 1000, kRddmWaitMs = 3000, kRddmRearmMs = 1500;

void rddmSetup(const MhiBoot &b)
{
  if (!gArgs.rddm) {
    note("level 4: crash dump: not given to the chip (piano-wifi-rddm=0): a firmware that dies cannot say why");
    return;
  }
  if (!rddmPlan(gRddm, gArena, kRddmBytes)) {
    note("level 4: crash dump: the DMA window has no room for %u KiB of segments: not given to the chip", kRddmBytes / 1024);
    return;
  }
  rddmArm(gRddm, gMhiIo, b.bhie, uint32_t(nowMs() * 2654435761u) | 1u);
  gRddmArmed = true;
  note("level 4: crash dump: %u segments of %u KiB from bus %#llx, the vector table at %#llx (%u bytes), given to the chip "
       "before the boot with session %#x (receive status %08x)",
       gRddm.segments, gRddm.segBytes / 1024, (unsigned long long)gRddm.segBus[0], (unsigned long long)gRddm.tableBus,
       gRddm.tableBytes, gRddm.seq, barRd(nullptr, b.bhie + kBhieRxVecStatus));
}

// Whether the device has written anything into the first segment's first page yet (the re-arm below only happens to a dump that
// never started).
bool rddmTouched()
{
  if (!gRddm.segments) return false;
  for (uint32_t i = 0; i < 4096; i += 8)
    if (*reinterpret_cast<volatile uint64_t *>(gRddm.seg[0] + i)) return true;
  return false;
}

// Compact Q6-SRAM crash registers and stack scan around err_param1 when Q6-SRAM.bin is present in the dump.
void dumpQ6SramCrash(const Rddm &r, uint64_t fileOff, uint64_t fileSize, uint8_t *scratch, uint32_t serial)
{
  if (!scratch || fileSize < 0x164000ull) return;
  auto copy = [](uint8_t *to, const uint8_t *from, uint32_t n) { memcpy(to, from, n); };
  auto rd32 = [&](uint32_t pos) { return rddmdetail::get32(scratch + pos); };
  uint32_t regs[20] = {};
  if (rddmRead(r, fileOff + 0x0e9e8ull, scratch, 80, copy) == 80) {
    for (unsigned i = 0; i < 20; ++i) regs[i] = rd32(4 * i);
    note("crash: q6 regs[0..9]:  %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x", rd32(0), rd32(4), rd32(8), rd32(12),
         rd32(16), rd32(20), rd32(24), rd32(28), rd32(32), rd32(36));
    note("crash: q6 regs[10..19]: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x", rd32(40), rd32(44), rd32(48), rd32(52),
         rd32(56), rd32(60), rd32(64), rd32(68), rd32(72), rd32(76));
  }
  uint32_t p0 = 0, p1 = 0, p2 = 0;
  if (rddmRead(r, fileOff + 0x0eb2cull, scratch, 12, copy) == 12) {
    p0 = rd32(0);
    p1 = rd32(4);
    p2 = rd32(8);
    note("crash: q6 err params: %08x %08x %08x", p0, p1, p2);
  }
  if (rddmRead(r, fileOff + 0x1630acull, scratch, 36, copy) == 36)
    note("crash: q6 summary: %08x %08x %08x %08x %08x %08x %08x %08x %08x", rd32(0), rd32(4), rd32(8), rd32(12), rd32(16),
         rd32(20), rd32(24), rd32(28), rd32(32));
  if (rddmRead(r, fileOff + 0x0ee98ull, scratch, 80, copy) == 80) {
    char out[81] = {};
    if (rddmdetail::text(scratch, 80, out, sizeof out) > 0) {
      rddmMask(out, serial);
      note("crash: q6 exipc: \"%s\"", out);
    }
  }
  const uint32_t targetPc = (p1 >= 0x01000000u && p1 < 0x02400000u) ? p1
                          : (p0 >= 0x01000000u && p0 < 0x02400000u) ? p0 : 0u;
  const uint64_t skipOff = (targetPc == p1) ? 0x0eb30ull : 0x0eb2cull;
  if (targetPc) {
    unsigned hits = 0;
    for (uint64_t off = 0; off < fileSize && hits < 4; off += kRddmScratchBytes) {
      const uint64_t rem = fileSize - off;
      const uint32_t chunk = rem > kRddmScratchBytes ? kRddmScratchBytes : uint32_t(rem);
      const uint32_t got = rddmRead(r, fileOff + off, scratch, chunk, copy);
      for (uint32_t pos = 0; pos + 4 <= got && hits < 4; pos += 4) {
        if (rd32(pos) != targetPc) continue;
        const uint64_t hit = off + pos;
        if (hit == skipOff) continue;
        const uint64_t winStart = hit >= 32 ? hit - 32 : 0;
        uint8_t win[96] = {};
        const uint64_t winAvail = fileSize - winStart;
        const uint32_t want = winAvail > sizeof win ? uint32_t(sizeof win) : uint32_t(winAvail);
        const uint32_t wgot = rddmRead(r, fileOff + winStart, win, want, copy);
        uint32_t w[24] = {};
        for (unsigned k = 0; k < 24 && (k + 1) * 4 <= wgot; ++k) w[k] = rddmdetail::get32(win + k * 4);
        note("crash: q6 hit#%u @%#llx (-0x20): %08x %08x %08x %08x %08x %08x %08x %08x", hits, (unsigned long long)hit, w[0],
             w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        note("crash: q6 hit#%u @%#llx (+0x00): %08x %08x %08x %08x %08x %08x %08x %08x", hits, (unsigned long long)hit, w[8],
             w[9], w[10], w[11], w[12], w[13], w[14], w[15]);
        note("crash: q6 hit#%u @%#llx (+0x20): %08x %08x %08x %08x %08x %08x %08x %08x", hits, (unsigned long long)hit,
             w[16], w[17], w[18], w[19], w[20], w[21], w[22], w[23]);
        ++hits;
      }
    }
  }
  // The firmware's receive ring tables and refill entries (WifiRddm.h): found by their callback and self pointer, no guessing.
  {
    auto read = [&](uint64_t off, uint8_t *to, uint32_t n) { return rddmRead(r, fileOff + off, to, n, copy) == n; };
    auto wordsAt = [&](uint32_t addr, uint32_t *w, unsigned count) {
      uint8_t buf[0x80] = {};
      const uint32_t bytes = 4 * count;
      if (bytes > sizeof buf || addr < kQ6SramBase || uint64_t(addr) - kQ6SramBase + bytes > fileSize || !read(addr - kQ6SramBase, buf, bytes))
        return false;
      for (unsigned i = 0; i < count; ++i) w[i] = rddmdetail::get32(buf + 4 * i);
      return true;
    };
    uint32_t rings[16] = {};
    const unsigned found = rddmFindQ6RxRings(read, fileSize, kQ6SramBase, scratch, kRddmScratchBytes, rings, 16);
    note("crash: q6 rx rings: %u found", found);
    for (unsigned k = 0; k < found; ++k) {
      uint32_t w[30] = {};
      if (!wordsAt(rings[k], w, 30)) continue;
      const uint32_t ctx = w[0];
      const int64_t rel = int64_t(rings[k]) - int64_t(ctx) - kQ6RxRingArrayAt;
      const int idx = (rel >= 0 && rel % kQ6RxRingBytes == 0 && rel / kQ6RxRingBytes < 8) ? int(rel / kQ6RxRingBytes) : -1;
      for (unsigned row = 0; row < 4; ++row) {
        const unsigned n = row == 3 ? 6 : 8;
        note("crash: q6 rx ring @%08x ctx %08x idx %d [+%02x]: %08x %08x %08x %08x %08x %08x %08x %08x", rings[k], ctx, idx,
             row * 0x20, w[row * 8], w[row * 8 + 1], w[row * 8 + 2], w[row * 8 + 3], w[row * 8 + 4], w[row * 8 + 5],
             n > 6 ? w[row * 8 + 6] : 0u, n > 7 ? w[row * 8 + 7] : 0u);
      }
    }
    // Dump rx_ctxt + 0xae0..0xb5f (timer flags at +0xaf4/+0xaf8, SW2HW timer +0xb00, dest/err timer +0xb20) per unique rx_ctxt.
    uint32_t ctxSeen[4] = {};
    unsigned ctxCount = 0;
    for (unsigned k = 0; k < found && ctxCount < 4; ++k) {
      uint32_t ctx = 0;
      if (!wordsAt(rings[k], &ctx, 1) || ctx < kQ6SramBase) continue;
      bool dup = false;
      for (unsigned j = 0; j < ctxCount; ++j) dup = dup || ctxSeen[j] == ctx;
      if (dup) continue;
      ctxSeen[ctxCount++] = ctx;
      uint32_t cw[32] = {};
      if (!wordsAt(ctx + 0xae0u, cw, 32)) continue;
      for (unsigned row = 0; row < 4; ++row)
        note("crash: q6 rx_ctxt @%08x [+%03x]: %08x %08x %08x %08x %08x %08x %08x %08x", ctx, 0xae0u + row * 0x20u,
             cw[row * 8], cw[row * 8 + 1], cw[row * 8 + 2], cw[row * 8 + 3], cw[row * 8 + 4], cw[row * 8 + 5],
             cw[row * 8 + 6], cw[row * 8 + 7]);
    }
    auto dumpSram = [&](const char *tag, uint32_t addr, unsigned totalWords) {
      if ((addr & 3u) != 0 || addr < kQ6SramBase || addr >= kQ6SramBase + 0x400000u ||
          uint64_t(addr) - kQ6SramBase + 4ull * totalWords > fileSize)
        return false;
      for (unsigned offWords = 0; offWords < totalWords; offWords += 8) {
        uint32_t row[8] = {};
        const unsigned n = totalWords - offWords < 8u ? totalWords - offWords : 8u;
        if (!wordsAt(addr + offWords * 4u, row, n)) return false;
        note("crash: %s @%08x [+%03x]: %08x %08x %08x %08x %08x %08x %08x %08x", tag, addr, offWords * 4u,
             row[0], row[1], row[2], row[3], row[4], row[5], row[6], row[7]);
      }
      return true;
    };
    if (ctxCount > 0) {
      const uint32_t ctx = ctxSeen[0];
      uint32_t rx0HwAddr = 0, rx1HwAddr = 0, rx3HwAddr = 0, dst0HwAddr = 0;
      uint32_t r0[30] = {}, r1[30] = {}, r3[30] = {};
      if (wordsAt(ctx + kQ6RxRingArrayAt, r0, 30) && (r0[3] & 3u) == 0 && r0[3] >= kQ6SramBase &&
          r0[3] < kQ6SramBase + 0x400000u) {
        rx0HwAddr = r0[3];
        dumpSram("q6 rx_ring[0].hw", r0[3], 38);
      }
      if (wordsAt(ctx + kQ6RxRingArrayAt + kQ6RxRingBytes, r1, 30)) {
        rx1HwAddr = r1[3];
        dumpSram("q6 rx_ring[1].hw", r1[3], 38);
        dumpSram("q6 rx_ring[1].ring", r1[4], 64);
      }
      if (wordsAt(ctx + kQ6RxRingArrayAt + 3u * kQ6RxRingBytes, r3, 30) && (r3[3] & 3u) == 0 &&
          r3[3] >= kQ6SramBase && r3[3] < kQ6SramBase + 0x400000u) {
        rx3HwAddr = r3[3];
        dumpSram("q6 rx_ring[3].hw", r3[3], 38);
      }
      uint32_t dst0[32] = {};
      if (wordsAt(ctx + 0x610u, dst0, 32)) {
        dst0HwAddr = dst0[1];
        for (unsigned row = 0; row < 4; ++row)
          note("crash: q6 dst_ring[0] @%08x [+%02x]: %08x %08x %08x %08x %08x %08x %08x %08x", ctx + 0x610u,
               row * 0x20u, dst0[row * 8], dst0[row * 8 + 1], dst0[row * 8 + 2], dst0[row * 8 + 3],
               dst0[row * 8 + 4], dst0[row * 8 + 5], dst0[row * 8 + 6], dst0[row * 8 + 7]);
        dumpSram("q6 dst_ring[0].hw", dst0[1], 38);
        uint32_t dst0RingBase = 0;
        if ((dst0HwAddr & 3u) == 0 && dst0HwAddr >= kQ6SramBase && dst0HwAddr < kQ6SramBase + 0x400000u &&
            wordsAt(dst0HwAddr + 0x08u, &dst0RingBase, 1))
          dumpSram("q6 dst_ring[0].ring", dst0RingBase, 64);
      }
      auto readPtrWord = [&](uint32_t hwAddr, uint32_t off, uint32_t &ptrAddr, uint32_t &ptrVal) {
        ptrAddr = 0;
        ptrVal = 0xffffffffu;
        if ((hwAddr & 3u) == 0 && hwAddr >= kQ6SramBase && hwAddr < kQ6SramBase + 0x400000u &&
            wordsAt(hwAddr + off, &ptrAddr, 1) && (ptrAddr & 3u) == 0 && ptrAddr >= kQ6SramBase &&
            ptrAddr < kQ6SramBase + 0x400000u)
          (void)wordsAt(ptrAddr, &ptrVal, 1);
      };
      uint32_t rx0TpAddr = 0, rx0TpVal = 0xffffffffu, rx1TpAddr = 0, rx1TpVal = 0xffffffffu,
               rx3TpAddr = 0, rx3TpVal = 0xffffffffu, dst0HpAddr = 0, dst0HpVal = 0xffffffffu, rx3R0Reg = 0;
      readPtrWord(rx0HwAddr, 0x20u, rx0TpAddr, rx0TpVal);
      readPtrWord(rx1HwAddr, 0x20u, rx1TpAddr, rx1TpVal);
      readPtrWord(rx3HwAddr, 0x20u, rx3TpAddr, rx3TpVal);
      readPtrWord(dst0HwAddr, 0x28u, dst0HpAddr, dst0HpVal);
      if ((rx3HwAddr & 3u) == 0 && rx3HwAddr >= kQ6SramBase && rx3HwAddr < kQ6SramBase + 0x400000u)
        (void)wordsAt(rx3HwAddr + 0x68u, &rx3R0Reg, 1);
      note("crash: q6 rxdma ptrs: rx1_tp[@%08x]=%08x dst0_hp[@%08x]=%08x rx0_tp[@%08x]=%08x rx3_tp[@%08x]=%08x rx3_r0=%08x",
           rx1TpAddr, rx1TpVal, dst0HpAddr, dst0HpVal, rx0TpAddr, rx0TpVal, rx3TpAddr, rx3TpVal, rx3R0Reg);
      dumpSram("q6 rx_ctxt_tail", ctx + 0xbc0u, 64);
    }
    // Walk Hexagon FP chain (regs[1]) and dump 256 B raw stack starting at SP (regs[0]).
    RddmQ6Frame bt[16] = {};
    const unsigned nBt = rddmWalkQ6Frames(read, fileSize, kQ6SramBase, regs[1], bt, 16);
    if (nBt) {
      for (unsigned i = 0; i < nBt; ++i)
        note("crash: q6 bt #%u: fp=%08x lr=%08x", i, bt[i].fp, bt[i].lr);
    }
    const uint32_t spBase = regs[0] & ~3u;
    if (spBase >= kQ6SramBase && uint64_t(spBase) - kQ6SramBase + 256 <= fileSize) {
      for (unsigned row = 0; row < 8; ++row) {
        uint32_t sw[8] = {};
        if (!wordsAt(spBase + row * 0x20u, sw, 8)) break;
        note("crash: q6 sp %08x [+%02x]: %08x %08x %08x %08x %08x %08x %08x %08x", spBase, row * 0x20u, sw[0], sw[1],
             sw[2], sw[3], sw[4], sw[5], sw[6], sw[7]);
      }
    }
    const uint32_t chain[2] = {0xfc, 0x4};
    uint32_t refill = 0;
    if (!rddmQ6Follow(read, fileSize, kQ6SramBase, kQ6RefillRoot, chain, 2, &refill)) {
      note("crash: q6 refill chain: unreadable");
    } else {
      note("crash: q6 refill base %08x", refill);
      for (uint32_t id = 0; id < kQ6RefillIds; ++id) {
        uint32_t w[32] = {};
        const uint32_t at = refill + kQ6RefillStride * id;
        if (!wordsAt(at, w, 32)) continue;
        for (unsigned row = 0; row < 4; ++row)
          note("crash: q6 refill[%u] @%08x [+%02x]: %08x %08x %08x %08x %08x %08x %08x %08x", id, at, row * 0x20, w[row * 8],
               w[row * 8 + 1], w[row * 8 + 2], w[row * 8 + 3], w[row * 8 + 4], w[row * 8 + 5], w[row * 8 + 6], w[row * 8 + 7]);
      }
    }
    uint32_t seen[6] = {};
    unsigned seenCount = 0;
    for (unsigned i = 0; i < 20 && seenCount < 6; ++i) {
      const uint32_t v = regs[i];
      if (v < kQ6SramBase || v >= kQ6SramBase + 0x400000u) continue;
      bool dup = false;
      for (unsigned j = 0; j < seenCount; ++j) dup = dup || seen[j] == v;
      if (dup) continue;
      seen[seenCount++] = v;
      uint32_t w[16] = {};
      const uint32_t at = (v & ~0xfu) - 0x20;
      if (!wordsAt(at, w, 16)) continue;
      note("crash: q6 ptr %08x [-20]: %08x %08x %08x %08x %08x %08x %08x %08x", v, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
      note("crash: q6 ptr %08x [+00]: %08x %08x %08x %08x %08x %08x %08x %08x", v, w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15]);
    }
    if (gArgs.q6dump) {
      auto emitRange = [&](const char *tag, uint32_t addr, uint32_t bytes, bool skipZero) {
        unsigned skipped = 0, sinceDrain = 0;
        const unsigned rows = rddmDumpSramRows(
            read, fileSize, kQ6SramBase, addr, bytes, skipZero,
            [&](uint32_t rowAddr, const uint32_t w[8]) {
              note("crash: q6dump %s @%08x: %08x %08x %08x %08x %08x %08x %08x %08x", tag, rowAddr, w[0], w[1], w[2], w[3],
                   w[4], w[5], w[6], w[7]);
              if (++sinceDrain >= 32u) {
                noteDrain();
                sinceDrain = 0;
              }
            },
            &skipped);
        noteDrain();
        note("crash: q6dump %s: %u rows, %u zero rows skipped, dropped %u", tag, rows, skipped, gDeferDropped);
      };
      if (gArgs.q6dump & 1u) emitRange("hram", 0x0147f000u, 0xf000u, true);
      if (gArgs.q6dump & 2u) emitRange("rxhw", 0x015189e0u, 0xe60u, false);
      if (gArgs.q6dump & 4u) {
        emitRange("region", 0x01561800u, 0x600u, false);
        emitRange("allow", 0x01533940u, 0x100u, false);
      }
      if (gArgs.q6dump & 8u) {
        emitRange("rx3buf", 0x014a9880u, 0x1080u, false);
        emitRange("halmac", 0x015345e0u, 0x40u, false);
        for (unsigned mac = 0; mac < 2u; ++mac) {
          uint32_t ptr = 0;
          if (wordsAt(0x015345f8u + mac * 4u, &ptr, 1) && ptr >= kQ6SramBase &&
              uint64_t(ptr & ~3u) - kQ6SramBase + 0x20u <= fileSize)
            emitRange(mac == 0u ? "halmac0" : "halmac1", ptr & ~3u, 0x20u, false);
        }
      }
      if (gArgs.q6dump & 16u) {
        emitRange("clkvote", 0x014052a0u, 0x20u, false);
        uint32_t ptr = 0;
        if (wordsAt(0x014052a0u, &ptr, 1) && ptr >= kQ6SramBase &&
            uint64_t(ptr & ~3u) - kQ6SramBase + 0x20u <= fileSize)
          emitRange("clkobj", ptr & ~3u, 0x20u, false);
      }
    }
  }
}

// The firmware died (`when` says where): what MHI and BHI say, the dump once the chip has written it, its decode, and where the
// chip's DMA went. Once per boot; bounded by kRddmEnterMs + kRddmWaitMs.
void crashReport(const char *when)
{
  if (gCrashReported) return;
  gCrashReported = true;
  // The firmware is dead: nothing waits on this host any more, and the crash's own lines must never be the ones a full buffer
  // drops, so the held lines come out first and these are printed as they are written.
  deferFlush();
  const MhiBoot &b = gBoot;
  MhiHealth h = mhiHealth(gMhiIo, b.bhi);
  note("crash: %s: MHISTATUS %08x (state %#x%s), EE %s, BHI error code %08x, debug %08x %08x %08x, receive status %08x", when,
       h.status, h.state, h.sysErr ? ", SYSERR" : "", mhiEeName(h.ee), barRd(nullptr, b.bhi + kBhiErrCode),
       barRd(nullptr, b.bhi + kBhiErrDbg1), barRd(nullptr, b.bhi + kBhiErrDbg2), barRd(nullptr, b.bhi + kBhiErrDbg3),
       barRd(nullptr, b.bhie + kBhieRxVecStatus));
  const uint64_t start = nowMs();
  while (!h.rddm && !h.gone && nowMs() - start < kRddmEnterMs) {   // a system error comes first; the dump environment follows
    IOSleep(5);
    h = mhiHealth(gMhiIo, b.bhi);
  }
  if (!h.rddm) note("crash: the chip is not in its crash dump environment after %llu ms (EE %s%s)",
                    (unsigned long long)(nowMs() - start), mhiEeName(h.ee), h.gone ? ", MHISTATUS all ones" : "");
  if (!gRddmArmed) {
    note("crash: no dump segments were given to the chip: the reason cannot be read back");
  } else {
    uint32_t poll = kRddmWaiting;
    bool rearmed = false;
    while (nowMs() - start < kRddmEnterMs + kRddmWaitMs) {
      poll = rddmPoll(gRddm, gMhiIo, b.bhie);
      if (poll != kRddmWaiting) break;
      // A dump that never started by now: the table given once more with a new session (the device may only look at the doorbell
      // in its dump environment). Never while data is arriving.
      if (!rearmed && h.rddm && nowMs() - start >= kRddmRearmMs && !rddmTouched()) {
        rddmArm(gRddm, gMhiIo, b.bhie, gRddm.seq + 0x101u);
        rearmed = true;
      }
      IOSleep(5);
    }
    note("crash: dump %s after %llu ms: receive status %08x (session %s%s)", rddmPollName(poll),
         (unsigned long long)(nowMs() - start), gRddm.status, rddmSessionMatches(gRddm) ? "ours" : "not ours",
         rearmed ? "; the table was given once more" : "");
    uint8_t *scratch = static_cast<uint8_t *>(IOMallocData(kRddmScratchBytes));
    RddmReport *rep = static_cast<RddmReport *>(IOMallocData(sizeof(RddmReport)));
    if (!scratch || !rep) {
      note("crash: no memory to decode the dump");
    } else {
      const uint32_t serial = barRd(nullptr, b.bhi + kBhiSerialNumber);
      rddmDecode(gRddm, scratch, [](uint8_t *to, const uint8_t *from, uint32_t n) { memcpy(to, from, n); }, serial, *rep);
      note("crash: dump: %u of %u segment(s) hold data, the data ends at +%#llx", rep->segmentsWithData, gRddm.segments,
           (unsigned long long)rep->dataEnd);
      if (rep->header) {
        note("crash: dump header: version %#x, %u bytes (%s), %u entr%s", rep->version, rep->headerBytes,
             rep->sizeFirst ? "the size first" : "the version first", rep->entries, rep->entries == 1 ? "y" : "ies");
        for (uint32_t i = 0; i < rep->files; ++i) {
          const RddmFile &f = rep->file[i];
          note("crash: file %u: \"%s\" (\"%s\"), %llu bytes at +%#llx%s, device address %#llx", i, f.name, f.description,
               (unsigned long long)f.size, (unsigned long long)f.offset, f.inDump ? "" : " (not inside the segments)",
               (unsigned long long)f.base);
        }
      } else if (rep->why) {
        note("crash: dump header not decoded (%s): first words %08x %08x", rep->why, rep->word0, rep->word1);
      }
      if (rep->reason[0])
        note("crash: the firmware's failure reason (file \"%s\"): \"%s\"", rep->file[rep->reasonFile].name, rep->reason);
      else if (rep->reasonFile >= 0)
        note("crash: the failure reason file \"%s\" is empty", rep->file[rep->reasonFile].name);
      if (rep->header) {
        for (uint32_t i = 0; i < rep->files; ++i) {
          const RddmFile &f = rep->file[i];
          if (f.inDump && f.base == 0x1400000ull && f.size >= 0x164000ull) {
            dumpQ6SramCrash(gRddm, f.offset, f.size, scratch, serial);
            break;
          }
        }
      }
      for (unsigned i = 0; i < rep->strings; ++i)
        note("crash: error-like text in the first segment at +%#llx: \"%s\"", (unsigned long long)rep->string[i].at,
             rep->string[i].text);
      if (!rep->reason[0] && rep->dataEnd)
        note("crash: %u error-like string(s) in the first segment, %u shown; nothing else of the dump is printed",
             rep->candidates, rep->strings);
    }
    if (scratch) IOFreeData(scratch, kRddmScratchBytes);
    if (rep) IOFreeData(rep, sizeof(RddmReport));
  }
  dumpMhi("at the crash", b);
  if (gLinkState) dmaReport(*gLinkState);   // the SMMU's fault registers say whether the chip's DMA left the window
  msiSinkReport("at the crash");
}

struct FirmwarePlan {
  FwLayout layout;
  uint32_t bytes = 0, segments = 0, tableEntries = 0;
  uint64_t sblBus = 0, tableBus = 0, contextBus = 0, segmentBus[kMhiMaxSegments] = {};
  const char *partition = nullptr;
  const char *directory = nullptr;
  int rc = 0;
};

// The image straight from the tablet's own modem_a into the DMA window: the boot loader into its buffer, each 512 KiB segment into
// its own, then the BHIe vector table. The file is never held whole in the heap and nothing of it is logged.
bool loadFirmware(FirmwarePlan &plan)
{
  plan.rc = piano_wifi_firmware_open(&plan.partition);
  for (unsigned waited = 0; plan.rc == PianoWifiFwNotReady && waited < 150; ++waited) {
    if (!waited) note("firmware: waiting for NativeUfs to publish modem_a");
    IOSleep(100);
    plan.rc = piano_wifi_firmware_open(&plan.partition);
  }
  if (plan.rc) {
    note("firmware: no partition (%d: %s)", plan.rc,
         plan.rc == PianoWifiFwNotReady ? "NativeUfs has not published it yet" : "not mounted");
    return false;
  }
  plan.rc = piano_wifi_firmware_stat(kAmssName, &plan.bytes, &plan.directory);
  if (plan.rc) {
    note("firmware: %s not found on %s (%d)", kAmssName, plan.partition, plan.rc);
    return false;
  }
  uint8_t magic[kElfMagicBytes] = {};
  const bool haveMagic = plan.bytes > kMhiSblBytes &&
                         !piano_wifi_firmware_read(kAmssName, kMhiSblBytes, magic, sizeof magic);
  if (!firmwareLayoutFromMagic(haveMagic ? magic : nullptr, plan.bytes, kMhiSblBytes, plan.layout)) {
    note("firmware: %s (%u bytes) has no usable layout", kAmssName, plan.bytes);
    return false;
  }
  note("firmware: %s/%s on %s, %u bytes: boot loader %u bytes, %s image %u bytes at %u", plan.directory, kAmssName,
       plan.partition, plan.bytes, plan.layout.sblBytes, plan.layout.split ? "a second ELF" : "the whole file",
       plan.layout.imageBytes, plan.layout.imageOffset);
  plan.segments = (plan.layout.imageBytes + kMhiSegBytes - 1) / kMhiSegBytes;
  if (plan.segments > kMhiMaxSegments) {
    note("firmware: %u segments of 512 KiB is more than the %u this driver plans for", plan.segments, kMhiMaxSegments);
    return false;
  }
  uint8_t *sbl = arenaAlloc(gArena, kMhiSblBytes, &plan.sblBus);
  if (!sbl) return note("firmware: the DMA window has no room for the boot loader"), false;
  if (piano_wifi_firmware_read(kAmssName, plan.layout.sblOffset, sbl, plan.layout.sblBytes))
    return note("firmware: the boot loader could not be read"), false;
  // The parts as the chip will read them, for the identity check below and the one after a failure (§10.23): the boot loader's
  // buffer, then the segments. With peach's split the file is the buffer and the segments; with one image it is the segments.
  renew(gImage);
  gImage.spans[gImage.count++] = Span{sbl, plan.layout.sblBytes};
  uint64_t addresses[kMhiMaxSegments] = {};
  for (uint32_t i = 0; i < plan.segments; ++i) {
    uint8_t *segment = arenaAlloc(gArena, kMhiSegBytes, &plan.segmentBus[i]);
    if (!segment) return note("firmware: the DMA window has no room for segment %u", i), false;
    const uint32_t done = i * kMhiSegBytes, left = plan.layout.imageBytes - done;
    if (piano_wifi_firmware_read(kAmssName, plan.layout.imageOffset + done, segment, left < kMhiSegBytes ? left : kMhiSegBytes))
      return note("firmware: segment %u could not be read", i), false;
    addresses[i] = plan.segmentBus[i];
    gImage.spans[gImage.count++] = Span{segment, left < kMhiSegBytes ? left : kMhiSegBytes};
  }
  gImage.fileFrom = plan.layout.split ? 0 : 1;
  gImage.bytes = plan.bytes;
  BhieEntry *table = reinterpret_cast<BhieEntry *>(arenaAlloc(gArena, 4096, &plan.tableBus));
  if (!table) return note("firmware: the DMA window has no room for the vector table"), false;
  plan.tableEntries = bhieTable(table, 4096 / sizeof(BhieEntry), addresses, plan.layout.imageBytes, kMhiSegBytes);
  if (!plan.tableEntries) return note("firmware: the vector table does not fit"), false;
  dsb();
  note("firmware: in the window: boot loader at %#llx, %u segments, vector table at %#llx (%u entries)",
       (unsigned long long)plan.sblBus, plan.segments, (unsigned long long)plan.tableBus, plan.tableEntries);
  imageHash("in the window", true);
  return true;
}

static __attribute__((noinline)) void dumpSblFailureState()
{
  auto isSblPtr = [](uint32_t p, uint32_t bytes) {
    return !(p & 3u) && p >= 0x01790000u && p <= 0x017c0000u - bytes;
  };
  note("level 4: sbl mhi_int: ctrl=%08x chdb0=%08x erdb0=%08x mask_ctrl=%08x mask_erdb0=%08x; erdb0=%08x:%08x erdb1=%08x:%08x",
       chipRead(0x01e0e000u), chipRead(0x01e0e008u), chipRead(0x01e0e018u), chipRead(0x01e0e090u), chipRead(0x01e0e0a8u),
       chipRead(0x01e0e804u), chipRead(0x01e0e800u), chipRead(0x01e0e80cu), chipRead(0x01e0e808u));
  note("level 4: sbl ce9_hw: src=%08x/%08x dst=%08x/%08x st=%08x/%08x src_cfg=%08x %08x %08x",
       chipRead(0x01b92400u), chipRead(0x01b92404u), chipRead(0x01b93400u), chipRead(0x01b93404u),
       chipRead(0x01b93408u), chipRead(0x01b9340cu), chipRead(0x01b92000u), chipRead(0x01b92004u),
       chipRead(0x01b92008u));

  const uint32_t probe = chipRead(0x017af588u);
  const uint32_t ctxPtr = chipRead(0x017b3ee8u);
  note("level 4: sbl sram probe: 0x017af588=%08x (expect 0179760c) ctxPtr=%08x sm=%08x/%08x", probe, ctxPtr,
       chipRead(0x017b3ee0u), chipRead(0x017b3ee4u));
  if (probe != 0x0179760cu) return;

  note("level 4: sbl errlog: %08x %08x %08x %08x %08x %08x", chipRead(0x017af58cu), chipRead(0x017af590u),
       chipRead(0x017af594u), chipRead(0x017af598u), chipRead(0x017af59cu), chipRead(0x017af5a0u));
  note("level 4: sbl heap: base=%08x last=%08x req=%08x used=%08x limit=%08x", chipRead(0x017b456cu),
       chipRead(0x017b4570u), chipRead(0x017b4574u), chipRead(0x017b4578u), chipRead(0x017b457cu));
  note("level 4: sbl atu: ctrl=%08x:%08x+%08x:%08x data=%08x:%08x+%08x:%08x", chipRead(0x017b3f04u),
       chipRead(0x017b3f00u), chipRead(0x017b3f0cu), chipRead(0x017b3f08u), chipRead(0x017b3f1cu),
       chipRead(0x017b3f18u), chipRead(0x017b3f24u), chipRead(0x017b3f20u));

  if (isSblPtr(ctxPtr, 0x360u)) {
    note("level 4: sbl mhi_ctx: ner=%u nch=%u nhwer=%u heap=%08x/%08x state=%08x pend=%08x link=%08x",
         chipRead(ctxPtr + 0x1cu), chipRead(ctxPtr + 0x20u), chipRead(ctxPtr + 0x24u), chipRead(ctxPtr + 0x78u),
         chipRead(ctxPtr + 0x7cu), chipRead(ctxPtr + 0x224u), chipRead(ctxPtr + 0x228u), chipRead(ctxPtr + 0x2f8u));
    note("level 4: sbl mhi_range: cb=%08x:%08x cl=%08x:%08x db=%08x:%08x dl=%08x:%08x", chipRead(ctxPtr + 0x94u),
         chipRead(ctxPtr + 0x90u), chipRead(ctxPtr + 0x9cu), chipRead(ctxPtr + 0x98u), chipRead(ctxPtr + 0xa4u),
         chipRead(ctxPtr + 0xa0u), chipRead(ctxPtr + 0xacu), chipRead(ctxPtr + 0xa8u));
    const uint32_t ccBuf = chipRead(ctxPtr + 0xc8u);
    const uint32_t ecBuf = chipRead(ctxPtr + 0xd8u);
    const uint32_t erArr = chipRead(ctxPtr + 0xdcu);
    const uint32_t crBuf = chipRead(ctxPtr + 0xe8u);
    note("level 4: sbl mhi_ptrs: cca=%08x:%08x cc=%08x eca=%08x:%08x ec=%08x era=%08x crc=%08x:%08x cr=%08x",
         chipRead(ctxPtr + 0xc4u), chipRead(ctxPtr + 0xc0u), ccBuf, chipRead(ctxPtr + 0xd4u),
         chipRead(ctxPtr + 0xd0u), ecBuf, erArr, chipRead(ctxPtr + 0xe4u), chipRead(ctxPtr + 0xe0u), crBuf);
    note("level 4: sbl cr0: state=%08x base=%08x:%08x ring=%08x rp=%08x wp=%08x elems=%08x",
         chipRead(ctxPtr + 0x120u), chipRead(ctxPtr + 0x134u), chipRead(ctxPtr + 0x130u), chipRead(ctxPtr + 0x138u),
         chipRead(ctxPtr + 0x140u), chipRead(ctxPtr + 0x144u), chipRead(ctxPtr + 0x148u));
    if (isSblPtr(crBuf, 44u)) {
      note("level 4: sbl cr_buf[0..5]: %08x %08x %08x %08x %08x %08x", chipRead(crBuf + 0u), chipRead(crBuf + 4u),
           chipRead(crBuf + 8u), chipRead(crBuf + 12u), chipRead(crBuf + 16u), chipRead(crBuf + 20u));
      note("level 4: sbl cr_buf[6..10]: %08x %08x %08x %08x %08x", chipRead(crBuf + 24u), chipRead(crBuf + 28u),
           chipRead(crBuf + 32u), chipRead(crBuf + 36u), chipRead(crBuf + 40u));
    }
    if (isSblPtr(ecBuf, 44u)) {
      note("level 4: sbl ec_buf[0..5]: %08x %08x %08x %08x %08x %08x", chipRead(ecBuf + 0u), chipRead(ecBuf + 4u),
           chipRead(ecBuf + 8u), chipRead(ecBuf + 12u), chipRead(ecBuf + 16u), chipRead(ecBuf + 20u));
      note("level 4: sbl ec_buf[6..10]: %08x %08x %08x %08x %08x", chipRead(ecBuf + 24u), chipRead(ecBuf + 28u),
           chipRead(ecBuf + 32u), chipRead(ecBuf + 36u), chipRead(ecBuf + 40u));
    }
    if (isSblPtr(ccBuf, 32u)) {
      note("level 4: sbl cc_buf[0..7]: %08x %08x %08x %08x %08x %08x %08x %08x", chipRead(ccBuf + 0u),
           chipRead(ccBuf + 4u), chipRead(ccBuf + 8u), chipRead(ccBuf + 12u), chipRead(ccBuf + 16u),
           chipRead(ccBuf + 20u), chipRead(ccBuf + 24u), chipRead(ccBuf + 28u));
    }
    if (isSblPtr(erArr, 8u)) {
      const uint32_t er0 = chipRead(erArr), er1 = chipRead(erArr + 4u);
      note("level 4: sbl er_arr: [0]=%08x [1]=%08x", er0, er1);
      if (isSblPtr(er0, 0x60u)) {
        note("level 4: sbl er0: state=%08x base=%08x:%08x ring=%08x rp=%08x wp=%08x elems=%08x",
             chipRead(er0 + 0x30u), chipRead(er0 + 0x44u), chipRead(er0 + 0x40u), chipRead(er0 + 0x48u),
             chipRead(er0 + 0x50u), chipRead(er0 + 0x54u), chipRead(er0 + 0x58u));
      }
    }
  }

  const uint32_t ce9 = chipRead(0x017b3ea8u);
  note("level 4: sbl ce9: handle=%08x ce10=%08x", ce9, chipRead(0x017b3eacu));
  if (isSblPtr(ce9, 0x28u)) {
    const uint32_t src = chipRead(ce9 + 0x18u);
    const uint32_t dst = chipRead(ce9 + 0x1cu);
    const uint32_t st = chipRead(ce9 + 0x20u);
    auto dumpRing16 = [&](uint32_t r, const char *tag) {
      if (!isSblPtr(r, 0x54u)) return;
      const uint32_t n = chipRead(r + 0x1cu), hp = chipRead(r + 0x20u), tp = chipRead(r + 0x24u);
      const uint32_t base = chipRead(r + 0x48u);
      note("level 4: sbl ce9_%s: ptr=%08x n=%u hp=%u tp=%u base=%08x", tag, r, n, hp, tp, base);
      if (!isSblPtr(base, 96u)) return;
      for (uint32_t i = 0; i < 6; ++i) {
        const uint32_t a = base + i * 16u;
        note("level 4: sbl ce9_%s[%u]: %08x %08x %08x %08x", tag, i, chipRead(a), chipRead(a + 4u),
             chipRead(a + 8u), chipRead(a + 12u));
      }
    };
    dumpRing16(src, "src");
    if (isSblPtr(dst, 0x54u)) {
      const uint32_t n = chipRead(dst + 0x1cu), hp = chipRead(dst + 0x20u), tp = chipRead(dst + 0x24u);
      const uint32_t base = chipRead(dst + 0x48u);
      note("level 4: sbl ce9_dst: ptr=%08x n=%u hp=%u tp=%u base=%08x", dst, n, hp, tp, base);
      if (isSblPtr(base, 48u)) {
        note("level 4: sbl ce9_dst[0..3]: %08x:%08x %08x:%08x %08x:%08x %08x:%08x", chipRead(base + 0u),
             chipRead(base + 4u), chipRead(base + 8u), chipRead(base + 12u), chipRead(base + 16u),
             chipRead(base + 20u), chipRead(base + 24u), chipRead(base + 28u));
        note("level 4: sbl ce9_dst[4..5]: %08x:%08x %08x:%08x", chipRead(base + 32u), chipRead(base + 36u),
             chipRead(base + 40u), chipRead(base + 44u));
      }
    }
    dumpRing16(st, "st");
  }
  note("level 4: sbl msi_val@0x017b34b0=%08x; ep_dbi cmd=%08x msi50=%08x msi54=%08x msi58=%08x",
       chipRead(0x017b34b0u), chipRead(0x01e00004u), chipRead(0x01e00050u), chipRead(0x01e00054u), chipRead(0x01e00058u));
  for (uint32_t r = 0; r < 4; ++r) {
    const uint32_t a = 0x01e1f000u + r * 0x200u;
    note("level 4: sbl ep_iatu[%u]: c1=%08x c2=%08x base=%08x:%08x lim=%08x:%08x tgt=%08x:%08x", r,
         chipRead(a + 0x00u), chipRead(a + 0x04u), chipRead(a + 0x0cu), chipRead(a + 0x08u),
         chipRead(a + 0x20u), chipRead(a + 0x10u), chipRead(a + 0x18u), chipRead(a + 0x14u));
  }
}

static __attribute__((noinline)) void logBhiErr(const char *where, uint32_t bhi)
{
  const MhiHealth h = mhiHealth(gMhiIo, bhi);
  const uint32_t errCode = bhi ? barRd(nullptr, bhi + kBhiErrCode) : 0;
  const uint32_t dbg1 = bhi ? barRd(nullptr, bhi + kBhiErrDbg1) : 0;
  const uint32_t dbg2 = bhi ? barRd(nullptr, bhi + kBhiErrDbg2) : 0;
  const uint32_t dbg3 = bhi ? barRd(nullptr, bhi + kBhiErrDbg3) : 0;
  note("%s: BHI err %08x (%08x %08x %08x) MHISTATUS %08x EE %s", where, errCode, dbg1, dbg2, dbg3, h.status,
       mhiEeName(h.ee));
}

int level4(const LinkState &link, PowerState &power, const Options &opt)
{
  if (!mapBar(link.barAddress, link.barBytes > kBar0BytesExpected ? kBar0BytesExpected : link.barBytes)) {
    note("level 4: BAR0 (%#llx + %u) could not be mapped", (unsigned long long)link.barAddress, link.barBytes);
    return -14;
  }
  note("level 4: BAR0 mapped (%#llx + %#x); MHIREGLEN %08x, BHIOFF %08x, BHIEOFF %08x, MHISTATUS %08x",
       (unsigned long long)link.barAddress, gBarBytes, barRd(nullptr, kMhiRegLen), barRd(nullptr, kMhiBhiOff),
       barRd(nullptr, kMhiBhieOff), barRd(nullptr, kMhiStatus));
  MhiBoot boot;
  if (!mhiOpen(boot, gMhiIo, gBarBytes)) {
    note("level 4: the MHI register layout is not usable (reglen %08x bhi %08x bhie %08x): %s", boot.reglen, boot.bhi, boot.bhie,
         mhiFailName(boot.error));
    safeOff(gHw, power, opt);
    return -5;
  }
  gMhiRegLen = boot.reglen;
  gBoot = boot;
  gLinkState = &link;
  const uint32_t version = chipRead(kChipTcsrSocHwVersion);
  note("level 4: BHI at %#x, BHIe at %#x, EE %s, state %#x; chip TCSR version %08x (major %u)", boot.bhi, boot.bhie,
       mhiEeName(mhiEeRead(boot)), mhiStateRead(boot), version, (version >> 8) & 0xfu);
  noteIdentity("at the start", boot);
  FirmwarePlan plan;
  if (!loadFirmware(plan)) {
    piano_wifi_firmware_close();
    safeOff(gHw, power, opt);
    return -2;
  }
  if (gArgs.level < 5) piano_wifi_firmware_close();   // level 5 reads its own files from the same partition
  MhiContexts &contexts = gContexts;
  uint64_t contextBus = 0;
  uint8_t *contextVa = arenaAlloc(gArena, kMhiContextBytes, &contextBus);
  if (!contextVa || !mhiContextsPlan(contexts, contextVa, contextBus, kMhiContextBytes)) {
    note("level 4: no room for the MHI contexts");
    safeOff(gHw, power, opt);
    return -12;
  }
  // What the chip's own host does before the doorbell (WifiPbl.h, docs §10.23): its power-on reset of the chip, the receive
  // vector block cleared, MSI enabled; the MHI context registers only once the device reports READY (the loop below does that in
  // any case), unless piano-wifi-ctxearly=1 asks for the 2026-11-12 order.
  if (gArgs.socreset) {
    chipPowerOn(boot);
    noteIdentity("after the chip's reset", boot);
  } else {
    // The MHI host's own clear of the receive block (its power-on values are undefined) comes before the crash dump's table in
    // any case; chipPowerOn has it after the chip's reset.
    note("level 4: %u receive vector words cleared (no chip reset: piano-wifi-socreset=0)", mhiClearRxVectors(boot));
  }
  rddmSetup(boot);
  if (gArgs.msi) msiSink(link);
  // Level 5's two channels: their rings and buffers now, out of the same window, so that nothing but doorbells and the start
  // commands is left for after mission mode (the MHI host initialises every context its configuration names before the
  // power-up; mhiContextsPlan wrote the two channels' fixed fields).
  if (gArgs.level >= 5) {
    gIpcrPlanned = ipcrPlan(gIpcr, gArena, contexts);
    note("level 4: channels %u and %u %s", kChanIpcrOut, kChanIpcrIn,
         gIpcrPlanned ? "planned before the boot (state disabled, burst mode disabled, the data event ring)"
                      : "could not be planned: the DMA window has no room (level 5 will stop)");
  }
  const uint64_t mhiHostBase = gArgs.iova ? uint64_t(kIovaWindowBase) : 0ull;
  const uint64_t mhiHostLimit = gArgs.iova ? (uint64_t(kIovaWindowBase) + (uint64_t(gArgs.dmaMib) << 20) - 1ull) : kMhiHostLimit;
  dsb();
  if (gArgs.ctxearly) mhiContextsProgram(contexts, gMhiIo, boot.reglen, mhiHostBase, mhiHostLimit);
  note("level 4: contexts at %#llx (channels %u, event rings %u: control at %#llx, data at %#llx, command ring at %#llx (%u elems); "
       "host range %#llx..%#llx), %s",
       (unsigned long long)contextBus, kMhiChannels, kMhiEventRings, (unsigned long long)contexts.eventBus[0],
       (unsigned long long)contexts.eventBus[1], (unsigned long long)contexts.commandBus, kMhiCommandElements,
       (unsigned long long)mhiHostBase, (unsigned long long)mhiHostLimit,
       gArgs.ctxearly ? "given to the device now and again at READY" : "given to the device at READY, as the MHI host does");
  // The image reaches the chip through the write-combined mapping only: everything written so far is pushed out before the doorbell
  // (the dsb above; barWr ends every register write with another).
  note("level 4: the image: %u bytes at bus %#llx (%s), aligned to %llu KiB; the vector table at %#llx", plan.layout.sblBytes,
       (unsigned long long)plan.sblBus, gArgs.iova ? "the 32-bit window, translated by the SMMU" : "physical, the stream bypasses",
       (unsigned long long)(arenaAlign(kMhiSblBytes) >> 10), (unsigned long long)plan.tableBus);
  dumpMhi("before the doorbell", boot);
  rasArm();
  deferStart();   // from the doorbell on, the console must not hold this thread (wifi-4a: 2 s, and the firmware died meanwhile)
  uint32_t phase = mhiBegin(boot, 0, plan.sblBus, plan.layout.sblBytes, plan.tableBus,
                            plan.tableEntries * uint32_t(sizeof(BhieEntry)), uint32_t(nowMs()) | 1u);
  if (phase == kMhiSblLoading)
    note("level 4: boot begun in phase %s (EE %s); BHI status %08x before, %08x after this host cleared it (%s)",
         mhiPhaseName(phase), mhiEeName(boot.ee), boot.statusBefore, boot.statusCleared,
         boot.clearTook ? "the clear took" : "the clear did not take: that value is the register's own, not an error");
  else
    note("level 4: boot begun in phase %s (EE %s)", mhiPhaseName(phase), mhiEeName(boot.ee));
  const uint64_t started = nowMs();
  uint64_t since = started;
  uint32_t last = phase, steps = 0;
  MhiSnap seen = mhiSnap(boot);
  unsigned snapLines = 1;
  noteSnap("after the doorbell", 0, seen);
  while (phase != kMhiDone && phase != kMhiFailed) {
    if (phase == kMhiNeedContexts) {
      note("level 4: at READY: MHICFG %08x before contexts", barRd(nullptr, kMhiCfg));
      dsb();
      mhiContextsProgram(contexts, gMhiIo, boot.reglen, mhiHostBase, mhiHostLimit);
      phase = mhiContextsDone(boot);
    } else {
      phase = mhiStep(boot);
      if (phase != kMhiNeedContexts && phase != kMhiDone && phase != kMhiFailed) mhiEventAck(contexts, gMhiIo, boot.reglen);
    }
    ++steps;
    const uint64_t now = nowMs();
    const MhiSnap snap = mhiSnap(boot);
    if (snap != seen) {
      if (snapLines < kSnapLines) noteSnap("changed", now - started, snap);
      else if (snapLines == kSnapLines) note("level 4: further register changes are not logged (%u lines)", kSnapLines);
      ++snapLines;
      seen = snap;
    }
    if (phase != last) {
      note("level 4: %s after %llu ms (EE %s, state %#x)", mhiPhaseName(phase), (unsigned long long)(now - started),
           mhiEeName(boot.ee), boot.state);
      deferPhase();
      last = phase;
      since = now;
      if (!levelLate()) continue;
    }
    if (now - since > gArgs.fwTimeoutMs || levelLate()) {
      if (__atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE))
        note("level 4: a stop was asked for (%s) in phase %s", gStopWhy, mhiPhaseName(phase));
      else if (levelLate())
        note("level 4: the level's hard deadline (%u ms) passed in phase %s", gArgs.deadlineMs, mhiPhaseName(phase));
      phase = mhiTimedOut(boot);
      break;
    }
    IOSleep(5);
  }
  note("level 4: %s after %llu ms, %u steps, %u context writes, %u event acknowledgements; EE %s, state %#x, BHI status %08x, "
       "error code %08x (%s)",
       phase == kMhiDone ? "mission mode" : "stopped", (unsigned long long)(nowMs() - started), steps, contexts.writes,
       contexts.acks, mhiEeName(mhiEeRead(boot)), boot.state, boot.lastStatus, boot.errcode, mhiFailName(boot.error));
  if (phase != kMhiDone) {
    note("level 4: failed in phase %s: BHI error code %08x, debug %08x %08x %08x; BHI status %08x before the clear, %08x after "
         "(%s); %u register change line(s)",
         mhiPhaseName(boot.failedPhase), boot.errcode, boot.errdbg[0], boot.errdbg[1], boot.errdbg[2], boot.statusBefore,
         boot.statusCleared, boot.clearTook ? "it took" : "not taken or not reached", snapLines);
    rasReport();   // first: the counters as close to the refusal as the log allows
    noteSnap("at the end", nowMs() - started, mhiSnap(boot));
    dumpMhi("at the end", boot);
    for (unsigned r = 0; r < kMhiEventRings; ++r) {
      const uint8_t *ctx = mhiEventCtx(contexts, r);
      const uint32_t intmod = *reinterpret_cast<const volatile uint32_t *>(ctx);
      const uint32_t ertype = *reinterpret_cast<const volatile uint32_t *>(ctx + 4);
      const uint32_t msivec = *reinterpret_cast<const volatile uint32_t *>(ctx + 8);
      const uint64_t rbase = mhidetail::get64(ctx + 12), rlen = mhidetail::get64(ctx + 20);
      const uint64_t rp = mhidetail::get64(ctx + 28), wp = mhidetail::get64(ctx + 36);
      note("level 4: ER[%u] ctx: intmod %08x ertype %08x msivec %u base %#llx len %#llx rp %#llx wp %#llx", r, intmod, ertype,
           msivec, (unsigned long long)rbase, (unsigned long long)rlen, (unsigned long long)rp, (unsigned long long)wp);
    }
    if (contexts.va) {
      const uint8_t *cmd = mhiCommandCtx(contexts);
      note("level 4: CR[0] ctx: base %#llx len %#llx rp %#llx wp %#llx",
           (unsigned long long)mhidetail::get64(cmd + 12), (unsigned long long)mhidetail::get64(cmd + 20),
           (unsigned long long)mhidetail::get64(cmd + 28), (unsigned long long)mhidetail::get64(cmd + 36));
    }
    if (contexts.eventVa[0]) {
      for (unsigned e = 0; e < 4; ++e) {
        const volatile uint32_t *w = reinterpret_cast<const volatile uint32_t *>(contexts.eventVa[0] + e * kMhiElement);
        note("level 4: ER[0][%u]: %08x %08x %08x %08x", e, w[0], w[1], w[2], w[3]);
      }
    }
    if (gDmaMap && gDmaBuffer && contexts.bus >= gArena.bus && (contexts.bus - gArena.bus) + kMhiContextBytes <= gArena.bytes) {
      const uint8_t *cBase = static_cast<const uint8_t *>(gDmaBuffer->getBytesNoCopy()) + (contexts.bus - gArena.bus);
      unsigned diffs = 0, firstDiff = ~0u;
      uint32_t wcVal = 0, caVal = 0;
      for (uint32_t off = 0; off < kMhiContextBytes; off += 4) {
        const uint32_t wv = *reinterpret_cast<const volatile uint32_t *>(contexts.va + off);
        const uint32_t cv = *reinterpret_cast<const volatile uint32_t *>(cBase + off);
        if (wv == cv) continue;
        if (!diffs++) {
          firstDiff = off;
          wcVal = wv;
          caVal = cv;
        }
      }
      unsigned ringNzWc = 0, ringNzCa = 0, firstRingOff = ~0u;
      uint32_t firstRingVal = 0;
      for (uint32_t off = kMhiRingsOffset; off < kMhiContextBytes; off += 4) {
        const uint32_t wv = *reinterpret_cast<const volatile uint32_t *>(contexts.va + off);
        const uint32_t cv = *reinterpret_cast<const volatile uint32_t *>(cBase + off);
        if (wv) {
          if (!ringNzWc++) { firstRingOff = off; firstRingVal = wv; }
        }
        if (cv) ++ringNzCa;
      }
      note("level 4: contexts WC vs CACHED: %u diff word(s) (first +%#x wc=%08x ca=%08x); rings non-zero wc=%u ca=%u (first wc +%#x=%08x)",
           diffs, firstDiff, wcVal, caVal, ringNzWc, ringNzCa, firstRingOff, firstRingVal);
    } else if (contexts.va) {
      unsigned ringNz = 0, firstRingOff = ~0u;
      uint32_t firstRingVal = 0;
      for (uint32_t off = kMhiRingsOffset; off < kMhiContextBytes; off += 4) {
        const uint32_t v = *reinterpret_cast<const volatile uint32_t *>(contexts.va + off);
        if (v && !ringNz++) { firstRingOff = off; firstRingVal = v; }
      }
      note("level 4: contexts (cached): rings non-zero=%u (first +%#x=%08x)", ringNz, firstRingOff, firstRingVal);
    }
    {
      const uint32_t debugOff = barRd(nullptr, 0x30);
      if (debugOff >= 0x100 && debugOff + 32 <= gBarBytes && !(debugOff & 3))
        dumpRegs("at the end", "MHI DEBUG", debugOff, 32, ~0u);
      note("level 4: chip soc_scratch: +40=%08x +44=%08x +48=%08x", chipRead(0x01e04040), chipRead(0x01e04044),
           chipRead(0x01e04048));
      dumpSblFailureState();
    }
    if (gDmaMap && gDmaBuffer && gArena.va && gArena.used < gArena.bytes) {
      const uint32_t tailStart = (gArena.used + 3u) & ~3u;
      const uint8_t *caBase = static_cast<const uint8_t *>(gDmaBuffer->getBytesNoCopy());
      unsigned wcNz = 0, caNz = 0;
      uint32_t firstWcOff = 0, firstWcVal = 0, firstCaOff = 0, firstCaVal = 0;
      for (uint32_t off = tailStart; off + 4 <= gArena.bytes; off += 4) {
        const uint32_t wv = *reinterpret_cast<const volatile uint32_t *>(gArena.va + off);
        const uint32_t cv = caBase ? *reinterpret_cast<const volatile uint32_t *>(caBase + off) : 0;
        if (wv && !wcNz++) { firstWcOff = off; firstWcVal = wv; }
        if (cv && !caNz++) { firstCaOff = off; firstCaVal = cv; }
      }
      note("level 4: unused arena tail (+%#x..+%#x): non-zero wc=%u (first +%#x=%08x) ca=%u (first +%#x=%08x)",
           tailStart, gArena.bytes, wcNz, firstWcOff, firstWcVal, caNz, firstCaOff, firstCaVal);
    } else if (gArena.va && gArena.used < gArena.bytes) {
      const uint32_t tailStart = (gArena.used + 3u) & ~3u;
      unsigned nz = 0;
      uint32_t firstOff = 0, firstVal = 0;
      for (uint32_t off = tailStart; off + 4 <= gArena.bytes; off += 4) {
        const uint32_t v = *reinterpret_cast<const volatile uint32_t *>(gArena.va + off);
        if (v && !nz++) { firstOff = off; firstVal = v; }
      }
      note("level 4: unused arena tail (+%#x..+%#x): non-zero=%u (first +%#x=%08x)", tailStart, gArena.bytes, nz,
           firstOff, firstVal);
    }
    dmaReport(link);
    msiSinkReport("at the end");
    imageHash("after the failure", false);
    noteIdentity("at the end", boot);
    if (boot.error == kMhiErrRddm || boot.error == kMhiErrSysErr) crashReport("level 4, before mission mode");
    msiIrqDisarm("level 4 failure");
    safeOff(gHw, power, opt);
    return -1;
  }

  // Mission mode. What the MHI host does first (its mission-mode transition): the device kept awake through the wake doorbell, so
  // that it stays in M0 while the host starts the channels; this host keeps it asserted while its levels run.
  if (gArgs.wake) {
    const bool rung = mhiDevWake(gMhiIo, boot.reglen, true);
    note("level 4: device wake %s", rung ? "asserted (channel 127's doorbell = 1)" : "NOT asserted: the doorbell array is outside BAR0");
  }
  rasReport();
  msiSinkReport("at mission mode");
  logBhiErr("level 4 (AMSS entry)", boot.bhi);
  const MhiHealth health = mhiHealth(gMhiIo, boot.bhi);
  if (health.dead()) {
    crashReport("level 4, right after mission mode");
    msiIrqDisarm("level 4 post-mission crash");
    safeOff(gHw, power, opt);
    return -1;
  }
  if (gArgs.aspm && gWin[kWinDbi].va && gWin[kWinCfg].va) {
    const bool on = pcieAspmEnable(gHwL2, gAspm, true, link.expCap, link.endpointCap);
    note("level 4: PCIe ASPM (piano-wifi-aspm=1): %s (L1=%u L1SS=%u L1.2=%u CPM=%u%s%s)",
         on ? "enabled" : "skipped", unsigned(gAspm.l1Active), unsigned(gAspm.l1ssActive),
         unsigned(gAspm.l12Active), unsigned(gAspm.cpmActive),
         gAspm.skipReason ? ": " : "", gAspm.skipReason ? gAspm.skipReason : "");
  }
  return 0;
}

// =============================================== level 5: the IPC router's channels, QRTR, and the firmware's QMI service
// The transport (WifiChannels.h) over the contexts level 4 gave the chip, the copied router (WifiQrtr.c) on top of it, and the
// WLFW client (WifiWlfw.h) on top of that. Everything is polled from this thread: no MSI, no interrupt, no allocation after the
// window, and every wait is bounded by piano-wifi-qmitimeout.
QcomQrtr gRouter;
WlfwClient gClient;
unsigned gQrtrUnrouted;
// The firmware's service as it was announced: the instance word this family uses (WifiHw.h), or, when only another instance of
// service 69 is announced, that one (logged; the chip's own host looks the service up by its instance, which this driver has from
// the documents, not from a boot).
uint32_t gWlfwInstance = kWlfwInstanceWord;
bool wlfwFind(uint32_t *node, uint32_t *port)
{
  if (!qcom_qrtr_find_service(&gRouter, kWlfwService, kWlfwInstanceWord, node, port)) {
    gWlfwInstance = kWlfwInstanceWord;
    return true;
  }
  for (uint32_t i = 0; i < gRouter.remote_count; ++i)
    if (gRouter.remote[i].service == kWlfwService) {
      gWlfwInstance = gRouter.remote[i].instance;
      if (node) *node = gRouter.remote[i].node;
      if (port) *port = gRouter.remote[i].port;
      return true;
    }
  return false;
}

// The link's send: a packet that already sits in one of our outbound buffers is submitted as it is; a control packet the router
// built on its stack (hello, resume) is copied into a free buffer first.
int qrtrSend(void *, const uint8_t *packet, uint32_t length)
{
  for (unsigned i = 0; i < kIpcrOutBuffers; ++i)
    if (gIpcr.tx[i].va == packet) return ipcrSubmitTx(gIpcr, gMhiIo, i, length) ? 0 : -1;
  const int index = ipcrClaimTx(gIpcr);
  if (index < 0) return -1;
  if (!length || length > gIpcr.tx[index].bytes) {
    ipcrReleaseTx(gIpcr, index);
    return -1;
  }
  memcpy(gIpcr.tx[index].va, packet, length);
  return ipcrSubmitTx(gIpcr, gMhiIo, unsigned(index), length) ? 0 : -1;
}

// A data packet for our port: the client's next message.
void qrtrReceive(void *, QcomQrtr *, uint32_t, uint32_t, uint32_t, const uint8_t *data, uint32_t length)
{
  wlfwReceive(gClient, data, length);
}

// What the client needs: a buffer with room for the router's header in front of the message, the send, the firmware files of the
// stock partition, memory of the window, and one line per step.
uint8_t *wlfwClaim(void *, uint32_t *capacity)
{
  const int index = ipcrClaimTx(gIpcr);
  if (index < 0) return nullptr;
  *capacity = gIpcr.tx[index].bytes - QCOM_QRTR_HEADER;
  return gIpcr.tx[index].va + QCOM_QRTR_HEADER;
}
void wlfwRelease(void *, uint8_t *buffer)
{
  if (!buffer) return;
  for (unsigned i = 0; i < kIpcrOutBuffers; ++i)
    if (gIpcr.tx[i].va + QCOM_QRTR_HEADER == buffer) { ipcrReleaseTx(gIpcr, i); return; }
}
uint64_t gWlfwSentAt;   // when the request outstanding went out (its answer's line says how long it took)
int wlfwSendMessage(void *, uint8_t *buffer, uint32_t length)
{
  uint8_t *base = buffer - QCOM_QRTR_HEADER;
  uint32_t node = 0, port = 0;
  for (unsigned i = 0; i < kIpcrOutBuffers; ++i) {
    if (gIpcr.tx[i].va != base) continue;
    int rc = -1;
    if (wlfwFind(&node, &port)) {
      gWlfwSentAt = nowMs();
      rc = qcom_qrtr_send_buffer(&gRouter, base, gIpcr.tx[i].bytes, kQrtrClientPort, node, port, length);
    }
    if (rc && !gIpcr.tx[i].length) ipcrReleaseTx(gIpcr, i);
    return rc;
  }
  return -1;
}
uint32_t wlfwFileSize(void *, const char *name)
{
  uint32_t bytes = 0;
  return piano_wifi_firmware_stat(name, &bytes, nullptr) ? 0 : bytes;
}
int wlfwFileRead(void *, const char *name, uint64_t offset, void *to, uint32_t bytes)
{
  return piano_wifi_firmware_read(name, offset, to, bytes);
}
struct CalDbRegion {
  uint8_t *va = nullptr;
  uint64_t bus = 0;
  uint32_t bytes = 0;
  bool done = false;
};
CalDbRegion gCalDb;

uint64_t wlfwMemory(void *, uint32_t bytes, uint8_t **va)
{
  uint64_t bus = 0;
  // WCN7850 firmware host memory regions require power-of-two size alignment (matching Linux iommu-dma and UniXNU-sheng):
  // places 7360 KiB at 0x99000000 (8 MiB aligned) and 8256 KiB at 0x9a000000 (16 MiB aligned) inside the 96 MiB window.
  uint8_t *p = arenaAlloc(gArena, bytes, &bus);
  if (!p) return 0;
  if (va) *va = p;
  return bus;
}
uint64_t wlfwMemoryRegion(void *, uint32_t type, uint32_t bytes, uint8_t **va)
{
  if (type == kMemCaldb) {
    if (gCalDb.va) {
      if (bytes > gCalDb.bytes) return 0;
      if (va) *va = gCalDb.va;
      return gCalDb.bus;
    }
    uint64_t bus = 0;
    uint8_t *p = arenaCarveTail(gArena, bytes, &bus);
    if (!p) return 0;
    syncDmaForDevice(p, bytes);
    gCalDb.va = p;
    gCalDb.bus = bus;
    gCalDb.bytes = bytes;
    if (va) *va = p;
    return bus;
  }
  return wlfwMemory(nullptr, bytes, va);
}
uint32_t wlfwMemoryMark(void *) { return gArena.used; }
void wlfwMemoryRestore(void *, uint32_t mark)
{
  if (mark <= gArena.used) gArena.used = mark;
}
void wlfwStepNote(void *, int step, const char *what)
{
  piano_wifi_stage = step;
  note("step %d: %s", step, what);
  // What each download step sends (names and sizes only: nothing of a file is ever printed).
  auto file = [&](const char *name, const char *kind) {
    const uint32_t bytes = wlfwFileSize(nullptr, name);
    if (!bytes) return note("step %d: %s: %s is missing from the board firmware", step, kind, name);
    note("step %d: %s: %s, %u bytes, %u segment(s) of at most %u, file identifier %#x", step, kind, name, bytes,
         (bytes + kWlfwMaxDataBytes - 1) / kWlfwMaxDataBytes, kWlfwMaxDataBytes, gClient.boardId);
  };
  if (step == kWlfwStepRegdb) {
    note("step %d: board identifiers: the chip's capability %s%#x, the radio's capability %s%#x; the downloads carry %#x", step,
         gClient.haveCapBoard ? "" : "gave none: ", gClient.haveCapBoard ? gClient.capBoardId : kBoardIdDefault,
         gClient.havePhyBoard ? "" : "gave none: ", gClient.havePhyBoard ? gClient.phyBoardId : kBoardIdDefault, gClient.boardId);
    file(kRegdbName, "the regulatory database (kind 4)");
  } else if (step == kWlfwStepBoard) {
    const char *why = nullptr;
    const char *name = wlfwBoardFile(gClient.boardId, &why);
    note("step %d: board file %s for board %#x: %s", step, name, gClient.boardId, why);
    file(name, "the board file (kind 1, at most 256 KiB sent)");
  } else if (step == kWlfwStepM3 || step == kWlfwStepAuxUc) {
    const char *name = step == kWlfwStepM3 ? kM3Name : kAuxUcName;
    note("step %d: %s, %u bytes, by address", step, name, wlfwFileSize(nullptr, name));
  } else if (step == kWlfwStepQdss) {
    file(kQdssName, "the trace configuration");
  }
  deferPhase();
}

// Every answer and indication of the firmware's service, with its codes (WlfwIo::event).
const char *wlfwIndicationName(uint16_t message)
{
  switch (message) {
  case kWlfwRequestMemInd: return "the firmware asks for memory";
  case kWlfwFwMemReadyInd: return "the firmware's memory is ready";
  case kWlfwFwReadyInd: return "the firmware is ready";
  case kWlfwCalDoneInd: return "calibration is done";
  default: return "one this driver does not act on";
  }
}
void wlfwEventNote(void *, const WlfwEvent &e)
{
  if (e.kind == kWlfwEventIndication) {
    note("step %d: indication %#06x: %s", e.step, e.message, wlfwIndicationName(e.message));
    return;
  }
  if (e.kind == kWlfwEventUnexpected) {
    note("step %d: unexpected message %#06x transaction %u%s%s (counted, not acted on)", e.step, e.message, e.transaction,
         e.hasResult ? ", a response or a refusal" : "", e.message == kWlfwFwReadyInd ? ": a ready indication before its time" : "");
    return;
  }
  char what[120] = "";
  if (e.segment >= 0)
    snprintf(what, sizeof what, ", %s segment %d of %u, %u bytes%s", e.file ? e.file : "?", e.segment + 1, e.segments, e.bytes,
             e.last ? ", the last" : "");
  note("step %d: answer to %#06x (transaction %u%s) after %llu ms: %s result %u error %#x%s", e.step, e.message, e.transaction,
       what, (unsigned long long)(nowMs() - gWlfwSentAt), !e.hasResult ? "no result TLV," : "", e.result, e.error,
       !e.hasResult ? "" : e.result == kQmiResultSuccess ? " (accepted)" : " (refused)");
}

// One turn: the event rings walked, every received packet given to the router, the buffers given back to the chip, and the
// chip's health read (MHISTATUS and the execution environment: two register reads). Returns how many events were seen; `stop` is
// set when the chip reported an environment this driver cannot go on from (its crash dump environment, a system error), and
// gChipDead says that it died rather than refused.
bool gChipDead;
unsigned gM0Events, gM1Answers;

// Force RDDM via MHI SOC_RESET_REQ when a level times out with the firmware still in AMSS EE so firmware SFR/strings can be decoded.
void forceRddmAndReport(const char *when)
{
  if (gChipDead || !gBoot.bhi) return;
  const MhiHealth h = mhiHealth(gMhiIo, gBoot.bhi);
  if (h.gone) return;
  note("crash: forcing RDDM via MHI SOC_RESET_REQ (%s); the firmware was still in AMSS: the failure reason below is the "
       "host-requested dump, not a firmware fault", when);
  barWr(nullptr, kMhiSocResetReq, kMhiSocResetReqBit);
  crashReport(when);
}
unsigned pump(bool &stop)
{
  bool fatal = false;
  const unsigned seen = ipcrPoll(gIpcr, gContexts, gMhiIo, [&](uint32_t kind, uint32_t, uint32_t code, uint32_t length,
                                                               uint8_t *va) {
    switch (kind) {
    case kIpcrPacket:
      if (qcom_qrtr_receive(&gRouter, va, length)) ++gQrtrUnrouted;
      break;
    case kIpcrState:
      note("level 5: the chip reports state %#x", code);
      if (code == kStateM0) {
        // The MHI host's M0 in mission mode: every event ring, the command ring with a command waiting, every running channel
        // rung again, so that a device that came back from a low-power state sees where the host is.
        ++gM0Events;
        ipcrRingAll(gIpcr, gContexts, gMhiIo);
      } else if (code == kStateM1) {
        // The device idled although the wake doorbell is asserted: the MHI host's answer is M2, and a host that still needs the
        // device then toggles the wake doorbell, which brings it back to M0.
        ++gM1Answers;
        mhiSetState(gMhiIo, kStateM2);
        mhiDevWake(gMhiIo, gMhiRegLen, false);
        mhiDevWake(gMhiIo, gMhiRegLen, true);
      } else if (code == kStateSysErr) {
        fatal = true;
      }
      break;
    case kIpcrEe:
      note("level 5: the chip reports environment %s", mhiEeName(code));
      if (code == kEeRddm) fatal = true;
      break;
    default:
      break;
    }
  });
  // Every buffer a packet came back in goes onto channel 21's ring again (from the walk after 21's start on: before it the
  // transport posts nothing, since 21's preparation puts its ring back at the base).
  if (seen) ipcrPostRx(gIpcr, gMhiIo);
  // A flow-control answer the link refused when it was due goes out now (the firmware sends nothing more to our port without it).
  qcom_qrtr_poll(&gRouter);
  const MhiHealth h = mhiHealth(gMhiIo, gBoot.bhi);
  if (h.dead()) fatal = true;
  if (fatal) gChipDead = true;
  stop = fatal;
  return seen;
}

// A channel started: its ring into its context, one command on the primary ring, then its completion event.
bool startChannel(uint32_t channel)
{
  if (!ipcrStart(gIpcr, gMhiIo, channel)) {
    note("level 5: the start command for channel %u could not be queued (%s)", channel,
         gIpcr.error ? gIpcr.error : "a command is in flight");
    return false;
  }
  // Boot 10o's first pass: channel 20's start got no completion in 2 s (once in about 20 boots; the restart's pass then started
  // it in 4 ms) and the pass was lost. The command ring's and the event rings' doorbells are rung again at 250 and 1000 ms, as
  // the MHI host does at an M0 (a doorbell the device missed while it settled into mission mode is then seen); a start that
  // still gets nothing leaves the rings' state in the log.
  using namespace ipcrdetail;
  const uint64_t began = nowMs(), deadline = began + kMhiCommandTimeoutMs;
  unsigned rerings = 0;
  while (nowMs() < deadline && !levelLate()) {
    bool stop = false;
    pump(stop);
    if (stop) {
      note("level 5: the chip died while channel %u was being started", channel);
      return false;
    }
    if ((channel == kChanIpcrOut && gIpcr.started[0]) || (channel == kChanIpcrIn && gIpcr.started[1])) {
      if (rerings)
        note("level 5: channel %u started %llu ms after its command, %u ring(s) of the doorbells later", channel,
             (unsigned long long)(nowMs() - began), rerings);
      return true;
    }
    if (gIpcr.commandErrors) {
      note("level 5: the chip refused to start channel %u (completion code %#x)", channel, gIpcr.lastCode);
      return false;
    }
    const uint64_t at = nowMs() - began;
    if ((rerings == 0 && at >= 250) || (rerings == 1 && at >= 1000)) {
      ++rerings;
      const unsigned rung = ipcrRingAll(gIpcr, gContexts, gMhiIo);
      note("level 5: no completion yet for the start of channel %u after %llu ms: %u doorbell(s) rung again (MHI state %#x, "
           "the command ring: the chip read to %#llx, written to %#llx)",
           channel, (unsigned long long)at, rung, mhiStateRead(gBoot), (unsigned long long)get64(gIpcr.cmd.ctx + kChanRp),
           (unsigned long long)get64(gIpcr.cmd.ctx + kChanWp));
    }
    IOSleep(2);
  }
  {
    uint8_t *ev = mhiEventCtx(gContexts, 0);
    note("level 5: no completion for the start of channel %u within %u ms (MHI state %#x, EE %s; the command ring: the chip read "
         "to %#llx, written to %#llx, element %#llx waiting; the control event ring: read to %#llx, written to %#llx)",
         channel, kMhiCommandTimeoutMs, mhiStateRead(gBoot), mhiEeName(mhiEeRead(gBoot)),
         (unsigned long long)get64(gIpcr.cmd.ctx + kChanRp), (unsigned long long)get64(gIpcr.cmd.ctx + kChanWp),
         (unsigned long long)gIpcr.cmdPending, (unsigned long long)(ev ? get64(ev + 28) : 0),
         (unsigned long long)(ev ? get64(ev + 36) : 0));
  }
  return false;
}

// Where the two channels and the data event ring are, as this host and as the chip's contexts have them: the line that says
// whether the chip took what was posted (its read pointers moved), and what came back.
int ipcrElementOf(const ChanRing &r, uint64_t ptr)
{
  return ptr == r.bus + uint64_t(r.elements) * kMhiElement ? int(r.elements) : ipcrSlotOf(r, ptr);
}
void ipcrReport(const char *when)
{
  using namespace ipcrdetail;
  const ChanRing &o = gIpcr.out, &i = gIpcr.in;
  if (!o.ctx || !i.ctx) return;
  uint8_t *ev = mhiEventCtx(gContexts, kIpcrEventRing);
  const uint64_t evBase = get64(ev + 12), evRp = get64(ev + 28), acked = gContexts.acked[kIpcrEventRing];
  // Three lines: a held line has room for 300 bytes (kDeferBytes), and one line cut the 2026-11-12 boots' report in half.
  note("level 5: %s: channel 20 state %#x, the chip's read pointer at element %d, ours %u, written to %u (%u owed), %u "
       "completion(s) (last code %#x), %u doorbell(s)",
       when, ipcrChanState(o), ipcrElementOf(o, get64(o.ctx + kChanRp)), o.rp, o.wp, ipcrOutstanding(o), o.events, o.lastCode,
       o.doorbells);
  note("level 5: %s: channel 21 state %#x, the chip's read pointer at element %d, ours %u, written to %u (%u buffers posted), "
       "%u completion(s) (last code %#x, %u bytes), %u doorbell(s)",
       when, ipcrChanState(i), ipcrElementOf(i, get64(i.ctx + kChanRp)), i.rp, i.wp, ipcrRxPosted(gIpcr), i.events, i.lastCode,
       i.lastLength, i.doorbells);
  note("level 5: %s: data event ring: the chip at element %lld, this host at %lld; %u event(s) dropped, %u element(s) given "
       "back unread, %u error code(s), %u doorbell-mode event(s)",
       when, (long long)(evRp - evBase) / int(kMhiElement), (long long)(acked - evBase) / int(kMhiElement), gIpcr.dropped,
       gIpcr.skipped, gIpcr.transferErrors, gIpcr.dbModes);
}

static __attribute__((noinline)) void dumpL5FailureState()
{
  const MhiHealth h = mhiHealth(gMhiIo, gBoot.bhi);
  const uint32_t errCode = gBoot.bhi ? barRd(nullptr, gBoot.bhi + kBhiErrCode) : 0;
  const uint32_t dbg1 = gBoot.bhi ? barRd(nullptr, gBoot.bhi + kBhiErrDbg1) : 0;
  const uint32_t dbg2 = gBoot.bhi ? barRd(nullptr, gBoot.bhi + kBhiErrDbg2) : 0;
  const uint32_t dbg3 = gBoot.bhi ? barRd(nullptr, gBoot.bhi + kBhiErrDbg3) : 0;
  const uint8_t *ev0 = mhiEventCtx(gContexts, 0);
  const uint64_t ev0Base = ev0 ? ipcrdetail::get64(ev0 + 12) : 0;
  const uint64_t ev0Rp = ev0 ? ipcrdetail::get64(ev0 + 28) : 0;
  const uint64_t ev0Acked = gContexts.acked[0];
  const uint64_t rp20 = gIpcr.out.ctx ? ipcrdetail::get64(gIpcr.out.ctx + kChanRp) : 0;
  const uint64_t rp21 = gIpcr.in.ctx ? ipcrdetail::get64(gIpcr.in.ctx + kChanRp) : 0;
  note("level 5: fail state: MHISTATUS %08x EE %s BHI err %08x (%08x %08x %08x) soc_scratch %08x %08x %08x ev0 %lld/%lld rp20 %#llx rp21 %#llx",
       h.status, mhiEeName(h.ee), errCode, dbg1, dbg2, dbg3, chipRead(0x01e04040), chipRead(0x01e04044),
       chipRead(0x01e04048), ev0 ? (long long)((ev0Rp - ev0Base) / int(kMhiElement)) : -1ll,
       ev0 ? (long long)((ev0Acked - ev0Base) / int(kMhiElement)) : -1ll, (unsigned long long)rp20,
       (unsigned long long)rp21);
  for (uint32_t i = 0; i < gClient.regionCount && i < 2; ++i) {
    const WlfwMemRegion &reg = gClient.regions[i];
    if (!reg.va || !reg.size) continue;
    unsigned nz = 0;
    uint32_t firstOff = 0, firstVal = 0;
    const volatile uint32_t *w = reinterpret_cast<const volatile uint32_t *>(reg.va);
    const uint32_t words = reg.size / 4;
    for (uint32_t j = 0; j < words; ++j) {
      const uint32_t v = w[j];
      if (!v) continue;
      if (!nz++) { firstOff = j * 4; firstVal = v; }
    }
    note("level 5: region %u probe: non-zero words %u/%u (first +%#x=%08x)", i, nz, words, firstOff, firstVal);
  }
}

int level5(PowerState &power, const Options &opt, bool calPass = false)
{
  stage(500, "level 5: the IPC router's channels, QRTR, and the WLAN firmware's QMI service");
  const uint64_t entered = nowMs();
  if (!gIpcrPlanned && !(gIpcrPlanned = ipcrPlan(gIpcr, gArena, gContexts))) {
    stage(-500, "level 5: the DMA window has no room for the channels' rings and buffers");
    msiIrqDisarm("level 5 failure");
    safeOff(gHw, power, opt);
    return -1;
  }
  if (!ipcrOpen(gIpcr, gMhiIo, gMhiRegLen)) {
    stage(-500, "level 5: the chip's doorbell arrays are not where the register space says");
    msiIrqDisarm("level 5 failure");
    safeOff(gHw, power, opt);
    return -2;
  }
  note("level 5: channels %u and %u planned (%u elements each, %u KiB of buffers), channel doorbells at %#x, event doorbells "
       "at %#x",
       kChanIpcrOut, kChanIpcrIn, kIpcrElements, (kIpcrRxBuffers + kIpcrOutBuffers) * kIpcrBufferBytes / 1024, gIpcr.chdb,
       gIpcr.erdb);
  if (!startChannel(kChanIpcrOut) || !startChannel(kChanIpcrIn)) {
    if (gChipDead) crashReport("level 5, starting the IPC router's channels");
    stage(-501, "level 5: a channel did not start");
    msiIrqDisarm("level 5 failure");
    safeOff(gHw, power, opt);
    return -3;
  }
  // The inbound channel's buffers, right after its start (the walk that saw the start's completion has normally posted them
  // already; this call posts whatever is still free).
  ipcrPostRx(gIpcr, gMhiIo);
  note("level 5: both channels run (states %#x / %#x) %llu ms after level 5 began, %u receive buffers posted (channel 21's "
       "ring written to element %u, %u doorbell(s))",
       ipcrChanState(gIpcr.out), ipcrChanState(gIpcr.in), (unsigned long long)(nowMs() - entered), ipcrRxPosted(gIpcr),
       gIpcr.in.wp, gIpcr.in.doorbells);
  if (!ipcrRxPosted(gIpcr)) {
    ipcrReport("no receive buffer on channel 21");
    stage(-501, "level 5: channel 21 runs but has no receive buffer: the chip could not answer");
    msiIrqDisarm("level 5 failure");
    safeOff(gHw, power, opt);
    return -3;
  }
  // The router. The chip's router speaks first on this link (the Linux host only ever answers a hello), and the copied router
  // answers it; ours goes out only if the chip has said nothing within kHelloWaitMs.
  qcom_qrtr_init(&gRouter, kQrtrLocalNode, qrtrSend, nullptr);
  if (qcom_qrtr_add_client(&gRouter, kQrtrClientPort, qrtrReceive, nullptr)) {
    stage(-502, "level 5: the router's client port could not be added");
    msiIrqDisarm("level 5 failure");
    safeOff(gHw, power, opt);
    return -4;
  }
  constexpr uint32_t kHelloWaitMs = 500;
  bool died = false;
  const uint64_t helloFrom = nowMs();
  while (!gRouter.hello_received && nowMs() - helloFrom < kHelloWaitMs && !levelLate()) {
    bool stop = false;
    pump(stop);
    if (stop) {
      died = true;
      break;
    }
    IOSleep(2);
  }
  const bool chipFirst = gRouter.hello_received;
  if (!gRouter.hello_sent && !died) qcom_qrtr_start(&gRouter);
  note("level 5: router: %s", chipFirst ? "the chip said hello first and was answered"
                              : died   ? "the chip died before it said hello"
                                       : "no hello from the chip within 500 ms: ours went first");
  // Our hello (or our answer to the chip's) must complete on channel 20: its transfer completion names the element it took.
  uint32_t node = 0, port = 0;
  uint64_t deadline = nowMs() + gArgs.qmiTimeoutMs, helloDone = 0;
  auto helloSeen = [&]() {
    if (!helloDone && gIpcr.txDone) helloDone = nowMs();
  };
  helloSeen();
  while (!died && nowMs() < deadline && !levelLate()) {
    bool stop = false;
    pump(stop);
    helloSeen();
    if (stop) {
      died = true;
      break;
    }
    if (wlfwFind(&node, &port)) break;
    IOSleep(5);
  }
  if (helloDone)
    note("level 5: router: our %s completed on channel 20 %llu ms after the router began (code %#x, %u packet(s) out, %u "
         "completed)",
         chipFirst ? "answer to the chip's hello" : "hello", (unsigned long long)(helloDone - helloFrom), gIpcr.out.lastCode,
         gIpcr.sent, gIpcr.txDone);
  else
    note("level 5: router: our %s was %s (%u packet(s) out, none completed by the chip)",
         chipFirst ? "answer to the chip's hello" : "hello", gRouter.hello_sent ? "sent and never completed" : "not sent",
         gIpcr.sent);
  if (died || !gRouter.hello_received || !wlfwFind(&node, &port)) {
    note("level 5: hello %s, %u services announced, %u packets in (%u unrouted), %u received that were not router packets (the "
         "transport delivered %u)%s",
         gRouter.hello_received ? "answered" : "unanswered", gRouter.remote_count, gRouter.rx_packets, gRouter.rx_unrouted,
         gRouter.rx_bad, gIpcr.received, levelLate() ? "; the level's hard deadline passed" : "");
    ipcrReport("waiting for the firmware's service");
    for (uint32_t r = 0; r < gRouter.remote_count && r < 8; ++r)
      note("level 5: the chip announced service %u instance %#x on node %u port %#x", gRouter.remote[r].service,
           gRouter.remote[r].instance, gRouter.remote[r].node, gRouter.remote[r].port);
    if (gChipDead) crashReport("level 5, waiting for the firmware's QMI service");
    stage(-502, "level 5: the firmware's QMI service was not announced on the router");
    msiIrqDisarm("level 5 failure");
    safeOff(gHw, power, opt);
    return -5;
  }
  note("level 5: the router is up (our node %u port %#x, the chip's node %u; the firmware's service %u instance %#x on port %u%s)",
       kQrtrLocalNode, kQrtrClientPort, gRouter.remote_node, kWlfwService, gWlfwInstance, port,
       gWlfwInstance == kWlfwInstanceWord ? "" : ": not the instance word this family was expected to announce, used anyway");
  // The service's exchange.
  WlfwIo io;
  io.ctx = nullptr;
  io.claim = wlfwClaim;
  io.release = wlfwRelease;
  io.send = wlfwSendMessage;
  io.file_size = wlfwFileSize;
  io.file_read = wlfwFileRead;
  io.memory = wlfwMemory;
  io.memory_region = wlfwMemoryRegion;
  io.memory_mark = wlfwMemoryMark;
  io.memory_restore = wlfwMemoryRestore;
  io.step = wlfwStepNote;
  io.event = wlfwEventNote;
  const uint64_t started = nowMs();
  const uint64_t ddrStart = gArgs.iova ? uint64_t(kIovaWindowBase) : 0;
  const uint64_t ddrSize = gArgs.iova ? uint64_t(kIovaDdrRangeBytes) : 0;
  if (!gArgs.mlo) note("level 5: piano-wifi-mlo=0: omitting QMI HOST_CAP MLO TLVs 0x21..0x26");
  if (gArgs.qmiStock) note("level 5: piano-wifi-qmi-stock=1: using live stock Android QMI HOST_CAP/WLAN_CFG");
  if (!wlfwStart(gClient, io, gArgs.mode, gArgs.shadow, ddrStart, ddrSize, gMsiSinkBus, calPass, gCalDb.done,
                 (gArgs.fwlog & 1u) != 0, gArgs.mlo != 0, gArgs.qmiStock != 0)) {
    note("level 5: the first request was not sent: %s", wlfwErrorName(gClient.error));
    stage(-503, "level 5: the QMI exchange did not start");
    msiIrqDisarm("level 5 failure");
    safeOff(gHw, power, opt);
    return -6;
  }
  int last = gClient.step;
  unsigned heard = 0;   // responses and indications so far: each one is progress, and the next request gets its own deadline
  deadline = nowMs() + gArgs.qmiTimeoutMs;
  while (gClient.step != kWlfwStepDone && gClient.step != kWlfwStepStopped) {
    bool stop = false;
    pump(stop);
    if (stop) {
      wlfwTimedOut(gClient);
      note("level 5: the chip reported a system error or its crash dump environment during %s", wlfwStepName(last));
      break;
    }
    const unsigned now = gClient.responses + gClient.indications;
    if ((gClient.step != last || now != heard) && !levelLate()) {   // a step moved or an answer came: a deadline of its own
      last = gClient.step;
      heard = now;
      const uint32_t stepTimeout = gClient.step == kWlfwStepCalWait ? 25000u : gArgs.qmiTimeoutMs;
      deadline = nowMs() + stepTimeout;
      continue;
    }
    if (nowMs() > deadline || levelLate()) {
      if (levelLate()) note("level 5: the level's hard deadline (%u ms) passed during %s", gArgs.deadlineMs, wlfwStepName(last));
      wlfwTimedOut(gClient);
      break;
    }
    IOSleep(2);
  }
  // What the firmware said, and what was sent to it.
  if (gClient.error == kWlfwErrTimeout && gClient.timedOutWaiting) {
    char what[120] = "";
    if (gClient.outSegment >= 0)
      snprintf(what, sizeof what, ", %s segment %d of %u, %u bytes%s", gClient.outFile ? gClient.outFile : "?",
               gClient.outSegment + 1, gClient.outSegments, gClient.outBytes, gClient.outLast ? ", the last" : "");
    note("level 5: unanswered: request %#06x (transaction %u%s), sent %llu ms before the stop", gClient.pendingMessage,
         gClient.pending, what, (unsigned long long)(nowMs() - gWlfwSentAt));
  }
  note("level 5: the chip: chip %#x family %#x system-on-chip %#x, board %#x, %u radio(s)%s", gClient.chipId,
       gClient.chipFamily, gClient.socId, gClient.boardId, gClient.radios, gClient.singleChipMlo ? ", single-chip multi-link" : "");
  note("level 5: board identifiers: the chip's capability %s%#x, the radio's capability %s%#x (only noted); board file %s",
       gClient.haveCapBoard ? "" : "gave none, so ", gClient.haveCapBoard ? gClient.capBoardId : kBoardIdDefault,
       gClient.havePhyBoard ? "" : "gave none: ", gClient.havePhyBoard ? gClient.phyBoardId : kBoardIdDefault,
       wlfwBoardFile(gClient.boardId, nullptr));
  note("level 5: the firmware: version %#x built %s, capabilities %#llx, status %#llx, %u MAC(s), %u mV", gClient.fwVersion,
       gClient.buildTimestamp[0] ? gClient.buildTimestamp : "?", (unsigned long long)gClient.fwCaps,
       (unsigned long long)gClient.fwStatus, gClient.macs, gClient.voltageMv);
  note("level 5: memory: %u request(s), %u region(s) of %u KiB asked for, %u KiB given%s", gClient.memRequests,
       gClient.regionCount, gClient.regionBytes / 1024, gClient.regionGiven / 1024,
       gClient.memDelayed ? " (the last answer asked the firmware to come back with smaller pieces)" : "");
  for (uint32_t i = 0; i < gClient.regionCount && i < 8; ++i)
    note("level 5: region %u: %u KiB of %s at %#llx", i, gClient.regions[i].size / 1024,
         wlfwMemTypeName(gClient.regions[i].type), (unsigned long long)gClient.regions[i].address);
  note("level 5: dev_mem valid %u: [0] %#llx (%llu B), [1] %#llx (%llu B), [2] %#llx (%llu B), [3] %#llx (%llu B)",
       gClient.haveDevMem ? 1u : 0u, (unsigned long long)gClient.devMem[0].start,
       (unsigned long long)gClient.devMem[0].size, (unsigned long long)gClient.devMem[1].start,
       (unsigned long long)gClient.devMem[1].size, (unsigned long long)gClient.devMem[2].start,
       (unsigned long long)gClient.devMem[2].size, (unsigned long long)gClient.devMem[3].start,
       (unsigned long long)gClient.devMem[3].size);
  note("level 5: %u requests, %u responses, %u indications, %u download segments, %u shadow registers, %u unexpected messages",
       gClient.requests, gClient.responses, gClient.indications, gClient.segments, gClient.shadowCount, gClient.unexpected);
  note("level 5: the transport: %u packets out, %u in, %u completions, %u commands, %u events dropped, %u refused claims; "
       "the router: %u packets in, %u data, %u unrouted, %u refused sends",
       gIpcr.sent, gIpcr.received, gIpcr.txDone, gIpcr.commands, gIpcr.dropped, gIpcr.refused, gRouter.rx_packets,
       gRouter.rx_data, gRouter.rx_unrouted, gRouter.tx_refused);
  // The firmware's router asks for a RESUME_TX on its fifth packet to our port and sends nothing more from its tenth without one
  // (P21): every request answered, none owed, is the healthy reading.
  note("level 5: flow control: %u data packet(s) asked for an answer, %u RESUME_TX sent (from our port %#x to the sender, naming "
       "node %u port %#x), %s",
       gRouter.rx_confirms, gRouter.resumes_sent, kQrtrClientPort, kQrtrLocalNode, kQrtrClientPort,
       gRouter.resume_owed ? "one still owed (the link refused it)" : "none owed");
  const bool done = gClient.step == kWlfwStepDone;
  note("level 5: %s after %llu ms (step %d: %s%s%s)", done ? "the firmware is ready" : "stopped",
       (unsigned long long)(nowMs() - started), done ? gClient.step : gClient.failedStep,
       wlfwStepName(done ? gClient.step : gClient.failedStep), done ? "" : ", ", done ? "" : wlfwErrorName(gClient.error));
  note("level 5: MHI after mission mode: %u M0 event(s) answered by ringing every doorbell, %u M1 answered with M2", gM0Events,
       gM1Answers);
  ipcrReport(done ? "at the firmware's ready" : "where it stopped");
  if (!done) {
    if (gChipDead) {
      crashReport("level 5, during the QMI exchange");
    } else {   // the chip lives: whether its DMA left the window or a request was refused on the link is in these
      dumpL5FailureState();
      rasReport();
      if (gLinkState) dmaReport(*gLinkState);
      msiSinkReport("where level 5 stopped");
      forceRddmAndReport("level 5, during the QMI exchange");
    }
    msiIrqDisarm("level 5 failure");
    safeOff(gHw, power, opt);
    return -7;
  }
  note("level 5: host_cap: nm_modem=%#x ddr=%#llx+%#llx build=%u mlo=%u feat=%#llx qdss=%u cal_done=%u cal_pass=%u stock_qmi=%u",
       kHostCapNmModem, (unsigned long long)ddrStart, (unsigned long long)ddrSize, kWlfwHostBuildSecondary,
       unsigned(gClient.mloCapable), (unsigned long long)(gClient.stockQmi ? kWlfwFeatureListStockLive : kWlfwFeatureList),
       kHasQdss ? 1u : 0u, gCalDb.done ? 1u : 0u, calPass ? 1u : 0u, unsigned(gClient.stockQmi));
  logBhiErr("level 5 (done)", gBoot.bhi);
  return 0;
}

// ============================================== level 6: the copy engine, the host transport and the firmware's messages
// The rings come out of the same window as levels 4 and 5 (the firmware's regions are already in it), the pipes are the ones
// level 5 described to the firmware, and everything is polled from this one thread: no MSI, no interrupt, no allocation after
// the window. Every wait is bounded by piano-wifi-wmitimeout (and piano-wifi-scanwait for the scan).
// The ladder's passes (level 8's restart, after boot 10k): the current one, and the restarts so far.
struct PassEnd {
  uint32_t pass = 0;
  int level = 0;              // the level the pass reached
  bool failed = false;        // that level failed
  bool opened = false;        // the port opened on this pass (Wi-Fi was back)
  bool fast = false;          // a restart's fast join: no scan, the last network directly (piano-wifi-fastrestart)
  bool fastJoinFailed = false;   // the fast join ended without the port opening (not a stopped link, not a dead chip)
  uint64_t level7At = 0;      // when level 7 began on this pass (the profile's wait is counted from here)
  uint64_t profileAt = 0;     // when the join profile was handed to this pass's first join (boot 10o: a restart's "Wi-Fi is
                              // back after 103 s" was the wait for a profile placed after the boot)
};
PassEnd gPass;
bool gFastNext;               // the next pass is a fast one (restartWait decides)
ScanEntry gLastNet;           // the network of the last open port (a copy of the join's choice; its name is never logged)
bool gLastNetValid;
Ce gCe;
HttRx *gHttPtr;                     // the receive rings and their buffers (P23), heap-allocated at level >= 6
#define gHtt (*gHttPtr)
bool gHttPlanned;
Dp *gDpPtr;                         // level 8: the data path's rings (WifiDp.h), heap-allocated at level >= 6
#define gDp (*gDpPtr)
bool gDpPlanned;
Link gLink;
uint8_t *gFwlogFullBuf;
FwlogFullMeta *gFwlogFullMeta;
volatile bool gLinkRunning;         // the ladder's thread is inside level 6 or 7: the power hook asks it to stop instead of racing
volatile uint32_t gRadioUsable;     // 1 from a pass's level 6 hand-off to level 7 until chip-down or level 7's end (DRIVER_AVAILABLE)
volatile uint32_t gStopRequested;   // set by the power hook, read by the ladder each turn
const char *volatile gStopWhy = "a stop";   // what asked (stopRadio's caller: "suspend", "shutdown")
bool profileOwnMac(uint8_t *mac);   // level 7's join profile (below): the station's address, when it names one

void linkNote(void *, int step, const char *what)
{
  piano_wifi_stage = step;
  note("step %d: %s", step, what);
  deferPhase();
}

uint64_t gScanPublishGen;
uint64_t gBgScanPublishedAt;

// The scan's result in the registry: one entry per network, and a line for the log. The addresses are published whole (the
// macOS side needs them to join later) and masked in the log unless piano-wifi-bssid=1.
void publishScan(IOService *owner, const ScanList &list, bool full)
{
  OSArray *array = OSArray::withCapacity(list.count ? list.count : 1);
  if (!array) return;
  for (uint32_t i = 0; i < list.count; ++i) {
    const ScanEntry &entry = list.entries[i];
    OSDictionary *one = OSDictionary::withCapacity(16);
    if (!one) break;
    char bssid[24] = {};
    scanFormatBssid(entry, true, bssid, sizeof bssid);
    OSString *ssid = OSString::withCString(entry.ssidLength ? entry.ssid : "");
    OSString *address = OSString::withCString(bssid);
    OSNumber *channel = OSNumber::withNumber(uint64_t(entry.channel), 32);
    OSNumber *freq = OSNumber::withNumber(uint64_t(entry.freq), 32);
    OSNumber *rssi = OSNumber::withNumber(uint64_t(uint32_t(entry.rssi)), 32);
    OSNumber *beacons = OSNumber::withNumber(uint64_t(entry.beacons), 32);
    OSNumber *probes = OSNumber::withNumber(uint64_t(entry.probes), 32);
    if (ssid) one->setObject("ssid", ssid);
    if (address) one->setObject("bssid", address);
    if (channel) one->setObject("channel", channel);
    if (freq) one->setObject("freq", freq);
    if (rssi) one->setObject("rssi", rssi);
    if (beacons) one->setObject("beacons", beacons);
    if (probes) one->setObject("probes", probes);
    one->setObject("hidden", entry.hidden ? kOSBooleanTrue : kOSBooleanFalse);
    // For the apple80211 scan results (PianoWifi80211.h): the name's own bytes, the
    // capability field, the beacon interval, the rates and the RSN element as the frame carried them.
    OSData *ssidRaw = OSData::withBytes(entry.ssidRaw, entry.ssidLength <= kSsidMax ? entry.ssidLength : kSsidMax);
    OSNumber *capability = OSNumber::withNumber(uint64_t(entry.capability), 32);
    OSNumber *interval = OSNumber::withNumber(uint64_t(entry.beaconInterval), 32);
    OSData *rates = entry.rateCount ? OSData::withBytes(entry.rates, entry.rateCount <= sizeof entry.rates ? entry.rateCount
                                                                                                         : sizeof entry.rates)
                                    : nullptr;
    OSData *rsn = entry.rsnElementLength ? OSData::withBytes(entry.rsnElement, entry.rsnElementLength) : nullptr;
    OSData *rsnxe = entry.rsnxeLength ? OSData::withBytes(entry.rsnxe, entry.rsnxeLength) : nullptr;
    OSData *htCap = entry.htCapSeen ? OSData::withBytes(entry.htCap, sizeof entry.htCap) : nullptr;
    OSData *vhtCap = entry.vhtCapSeen ? OSData::withBytes(entry.vhtCap, sizeof entry.vhtCap) : nullptr;
    uint8_t heBody[64] = {};
    const uint32_t heLen = entry.he.seen ? heIeSize(entry.he) : 0;
    if (heLen >= 22 && heLen <= 40) heWriteCap(heBody, entry.he);
    OSData *heCap = (heLen >= 22 && heLen <= 40) ? OSData::withBytes(heBody, heLen) : nullptr;
    if (ssidRaw) one->setObject("ssid-raw", ssidRaw);
    if (capability) one->setObject("capability", capability);
    if (interval) one->setObject("beacon-interval", interval);
    if (rates) one->setObject("rates", rates);
    if (rsn) one->setObject("rsn", rsn);
    if (rsnxe) one->setObject("rsnxe", rsnxe);
    if (htCap) one->setObject("ht-cap", htCap);
    if (vhtCap) one->setObject("vht-cap", vhtCap);
    if (heCap) one->setObject("he-cap", heCap);
    OSSafeReleaseNULL(ssidRaw);
    OSSafeReleaseNULL(capability);
    OSSafeReleaseNULL(interval);
    OSSafeReleaseNULL(rates);
    OSSafeReleaseNULL(rsn);
    OSSafeReleaseNULL(rsnxe);
    OSSafeReleaseNULL(htCap);
    OSSafeReleaseNULL(vhtCap);
    OSSafeReleaseNULL(heCap);
    OSSafeReleaseNULL(ssid);
    OSSafeReleaseNULL(address);
    OSSafeReleaseNULL(channel);
    OSSafeReleaseNULL(freq);
    OSSafeReleaseNULL(rssi);
    OSSafeReleaseNULL(beacons);
    OSSafeReleaseNULL(probes);
    array->setObject(one);
    one->release();
  }
  owner->setProperty("piano-wifi-scan", array);
  array->release();
  ++gScanPublishGen;
  owner->setProperty("piano-wifi-scan-gen", gScanPublishGen, 64);
  if (list.count) {
    const uint64_t pubNow = nowMs();
    gBgScanPublishedAt = pubNow ? pubNow : 1;
  } else {
    gBgScanPublishedAt = 0;
  }
  char line[200];
  snprintf(line, sizeof line, "%u network(s), %u frame(s) (%u beacon, %u probe), %u ignored, %u dropped", list.count,
           list.frames, list.beacons, list.probes, list.ignored, list.dropped);
  owner->setProperty("piano-wifi-scan-summary", line);
  // One line per network for the boot's first two lists (and every list with piano-wifi-bssid=1); after that the summary only:
  // a list of up to kScanEntriesMax networks every background scan would otherwise be that many console lines on this thread.
  static uint32_t detailed;
  if (!full && detailed >= 2) return;
  ++detailed;
  for (uint32_t i = 0; i < list.count; ++i) {
    const ScanEntry &entry = list.entries[i];
    char bssid[24] = {};
    scanFormatBssid(entry, full, bssid, sizeof bssid);
    // A network's name is the owner's environment as much as its address: the log carries its length only, unless the owner
    // asked for whole names and addresses (piano-wifi-bssid=1); the registry property keeps both for the tablet's own tool.
    char name[48] = {};
    if (full)
      snprintf(name, sizeof name, "\"%s\"", entry.ssidLength ? entry.ssid : "");
    else
      snprintf(name, sizeof name, "of %u byte(s)", unsigned(entry.ssidLength));
    char heard[40] = {};
    if (entry.offChannel) snprintf(heard, sizeof heard, ", heard at %u MHz", entry.heardFreq);
    note("level 6: network %u: a name %s%s, bssid %s channel %u (%u MHz%s) signal %d dBm, %u beacon(s) %u probe(s)", i, name,
         entry.hidden ? " (it does not say its name)" : "", bssid, entry.channel, entry.freq, heard, int(entry.rssi),
         entry.beacons, entry.probes);
  }
}

static __attribute__((noinline)) void dpTraceBlock(uint32_t block)
{
  const DpBlockRange g = dpBlockRange(gDp, block);
  if (g.r2)
    note("level 8: block %u: %s: registers %#x-%#x and %#x-%#x", block, dpBlockName(block), g.first, g.last, g.r2,
         g.r2 + 4);
  else
    note("level 8: block %u: %s: registers %#x-%#x", block, dpBlockName(block), g.first, g.last);
  if (gArgs.l8tracems) IOSleep(gArgs.l8tracems);
}

static __attribute__((noinline)) void prepareDpConfig()
{
  if (gClient.shadowCount) dpBindShadow(gDp, gClient.shadowRegisters, gClient.shadowCount);
  if (gClient.haveDevMem) dpConfigureCmem(gDp, gClient.devMem[0].start, gClient.devMem[0].size, gArgs.hwcc != 0);
}

static __attribute__((noinline)) void level6DpPhase1()
{
  if (!gDpPtr) {
    gDpPlanned = false;
    note("level 6: DP phase 1 NOT planned: host Dp state allocation was refused");
    return;
  }
  const uint32_t before = gArena.used;
  const RxLayout layout = rxLayoutForSelectionMode(HttRxSelMode(gArgs.l6rxsel));
  gDpPlanned = dpPlan(gDp, gArena, gHttPlanned ? &gHtt : nullptr, layout, gArgs.dpFull23 != 0);
  if (gDpPlanned) {
    gDp.stockMmio = (gArgs.l6pre & kPreStockDpMmio) != 0;
    gDp.stockSrngReset = (gArgs.l6pre & kPreStockSrngReset) != 0;
    gDp.syncCtx = nullptr;
    gDp.syncForDevice = dpSyncForDevice;
    gDp.syncForCpu = dpSyncForCpu;
    dpSetCoherentMode(gDp, gArgs.coherent != 0, gArgs.iova != 0,
                      __atomic_load_n(&gSmmuCttw, __ATOMIC_ACQUIRE) ? iova::kIdr0Cttw : 0u,
                      __atomic_load_n(&gIovaTable, __ATOMIC_ACQUIRE) != nullptr);
    const bool dpMsiOn = dpMsiShouldEnable(gArgs.dpMsi != 0, gArgs.irq != 0,
                                           __atomic_load_n(&gMsiIrqAttached, __ATOMIC_ACQUIRE) != 0u, gMsiSinkBus);
    dpConfigureMsi(gDp, dpMsiOn, gMsiSinkBus, gMsiDataBase);
    prepareDpConfig();
  }
  const uint32_t last = gArgs.l8blocks < uint32_t(kDpBlockReoSetup) ? gArgs.l8blocks : uint32_t(kDpBlockReoSetup);
  gSyncNotes = 1;
  note("level 6: DP phase 1 %s (%u bytes of the window; %u of %u used); full23 %u shadow %u cmem valid %u (%#x, %u B) "
       "hwcc %u spt %u; blocks 0-%u",
       gDpPlanned ? "planned" : "NOT planned: the window has no room for them", gArena.used - before, gArena.used,
       gArena.bytes, gArgs.dpFull23, gClient.shadowCount, gDp.cmemValid ? 1u : 0u, gDp.cmemBase, gDp.cmemSize,
       gDp.hwCcWanted ? 1u : 0u, gDp.sptFilled, last);
  if (gDpPlanned) {
    dpProgramRange(gDp, gChipIo, 0, last, dpTraceBlock);
    note("level 6: DP phase 1 done: %u/%u blocks, %u writes; REO1_GEN_ENABLE %#x idle misc %#x", gDp.blocksDone, kDpBlocks,
         gDp.writes, gDp.probeGen, gDp.probeIdleMisc);
  }
  gSyncNotes = 0;
}

static __attribute__((noinline)) void linkBeforeInit(void *)
{
  if (!gDpPlanned || (!gArgs.l6dp && !(gArgs.level >= 8 && (gArgs.l8 & kL8Rings)))) return;
  const uint32_t last = gArgs.l8blocks < uint32_t(kDpBlocks - 1) ? gArgs.l8blocks : uint32_t(kDpBlocks - 1);
  if (last >= kDpBlockCc) {
    if (gDp.msiEnabled && !__atomic_load_n(&gMsiIrqAttached, __ATOMIC_ACQUIRE)) dpConfigureMsi(gDp, false, 0, 0);
    gSyncNotes = 1;
    dpProgramRange(gDp, gChipIo, kDpBlockCc, last, dpTraceBlock);
    note("level 6: DP phase 2 before WMI_INIT: blocks %u/%u programmed %u hwcc %u (reo0=%#x reo1=%#x wbm0=%#x wbm1=%#x "
         "wbm2=%#x wbm3=%#x conv=%#x)",
         gDp.blocksDone, kDpBlocks, gDp.programmed ? 1u : 0u, gDp.hwCcConfigured ? 1u : 0u, gDp.reoCookieCfg0,
         gDp.reoCookieCfg, gDp.wbmCookieCfg0, gDp.wbmCookieCfg1, gDp.wbmCookieCfg2, gDp.wbmCookieCfg3,
         gDp.wbmCookieConvert);
    gSyncNotes = 0;
  }
  logBhiErr("level 6 (before WMI_INIT)", gBoot.bhi);
}

static __attribute__((noinline)) void logWmiInitHexSlice(const char *tag, const uint8_t *buf, uint32_t off, uint32_t end)
{
  for (uint32_t pos = off; pos < end; pos += 32) {
    char line[128] = {};
    size_t n = 0;
    for (uint32_t k = pos; k < pos + 32 && k + 4 <= end && n + 10 < sizeof line; k += 4) {
      const uint32_t w = uint32_t(buf[k]) | uint32_t(buf[k + 1]) << 8 | uint32_t(buf[k + 2]) << 16 |
                         uint32_t(buf[k + 3]) << 24;
      n += size_t(snprintf(line + n, sizeof line - n, " %08x", w));
    }
    note("level 6: WMI_INIT %s +%03x:%s", tag, pos, line);
  }
}

static __attribute__((noinline)) void logWmiInitWire(void *, const uint8_t *msg, uint32_t length)
{
  note("level 6: WMI_INIT wire length %u bytes (%u words)", length, length / 4);
  uint32_t bytes = 0;
  if (length >= kWmiCmdHeaderBytes) {
    const auto *cfg = wmiFind(msg + kWmiCmdHeaderBytes, length - kWmiCmdHeaderBytes, kWmiTagResourceConfig, &bytes);
    if (cfg && bytes >= 69 * 4)
      note("level 6: Kiwi PDEV ID service 99 %s, WMI_INIT resource W43 %#x W53 %u W54 %#x W56 %u W68 %#x "
           "(ext %#x) TX/RX masks %#x/%#x",
           wmiSupportName(gLink.caps.svcUsePdevId), wmiGet(cfg, 43), wmiGet(cfg, 53), wmiGet(cfg, 54), wmiGet(cfg, 56),
           wmiGet(cfg, 68), gLink.options.initExt, wmiGet(cfg, 7), wmiGet(cfg, 8));
    const auto *mode = wmiFind(msg + kWmiCmdHeaderBytes, length - kWmiCmdHeaderBytes, kWmiTagPdevSetHwModeCmd, &bytes);
    if (mode && bytes >= 12)
      note("level 6: WMI_INIT mode %u band entries %u", wmiGet(mode, 1), wmiGet(mode, 2));
    else note("level 6: WMI_INIT mode omitted");
  }
  const uint32_t headEnd = length < 64 ? length : 64;
  logWmiInitHexSlice("head", msg, 0, headEnd);
  if (length > 64) {
    const uint32_t tailStart = length > 128 ? length - 64 : 64;
    logWmiInitHexSlice("tail", msg, tailStart, length);
  }
}

// Level 8's rings out of the window and programmed block by block, each block's line printed at once (and a short wait) before
// its first access: a block that takes the system down is the last line in the console and in the kernel log.
void level8Program(const char *where)
{
  if (!gDpPtr) {
    gDpPlanned = false;
    note("level 8: the data path's rings NOT planned %s: host Dp state allocation was refused", where);
    return;
  }
  const uint32_t before = gArena.used;
  const RxLayout layout = rxLayoutForSelectionMode(HttRxSelMode(gArgs.l6rxsel));
  gDpPlanned = dpPlan(gDp, gArena, gHttPlanned ? &gHtt : nullptr, layout, gArgs.dpFull23 != 0);
  if (gDpPlanned) {
    gDp.stockMmio = (gArgs.l6pre & kPreStockDpMmio) != 0;
    gDp.stockSrngReset = (gArgs.l6pre & kPreStockSrngReset) != 0;
    gDp.syncCtx = nullptr;
    gDp.syncForDevice = dpSyncForDevice;
    gDp.syncForCpu = dpSyncForCpu;
    dpSetCoherentMode(gDp, gArgs.coherent != 0, gArgs.iova != 0,
                      __atomic_load_n(&gSmmuCttw, __ATOMIC_ACQUIRE) ? iova::kIdr0Cttw : 0u,
                      __atomic_load_n(&gIovaTable, __ATOMIC_ACQUIRE) != nullptr);
    const bool dpMsiOn = dpMsiShouldEnable(gArgs.dpMsi != 0, gArgs.irq != 0,
                                           __atomic_load_n(&gMsiIrqAttached, __ATOMIC_ACQUIRE) != 0u, gMsiSinkBus);
    dpConfigureMsi(gDp, dpMsiOn, gMsiSinkBus, gMsiDataBase);
    prepareDpConfig();
  }
  gSyncNotes = 1;
  note("level 8: the data path's rings %s %s (%u bytes of the window; %u of %u used); programming blocks 0-%u, each line "
       "printed at once and %u ms before the block's first access",
       gDpPlanned ? "planned" : "NOT planned: the window has no room for them", where, gArena.used - before, gArena.used,
       gArena.bytes, gArgs.l8blocks, gArgs.l8tracems);
  if (gDpPlanned) {
    dpProgramBlocks(gDp, gChipIo, gArgs.l8blocks, dpTraceBlock);
    note("level 8: %u of %u block(s) done, %u register writes%s; the reads of block 0: REO1_GEN_ENABLE %#x, the idle link "
         "ring's misc %#x",
         gDp.blocksDone, kDpBlocks, gDp.writes, gDp.programmed ? "" : " (piano-wifi-l8blocks stops before the end: level 8 "
         "does not run)", gDp.probeGen, gDp.probeIdleMisc);
  }
  gSyncNotes = 0;
}

// The teardown: the scan stopped and the virtual device deleted, waited for (bounded), then the rings disabled.
volatile uint32_t gLinkTornDown;   // 0 until one caller owns link teardown
void linkTeardown()
{
  uint32_t expected = 0;
  if (!__atomic_compare_exchange_n(&gLinkTornDown, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
  msiIrqDisarm("linkTeardown");
  if (!gLinkState || !gBarVa || !gWin[kWinDbi].va || !gWin[kWinGcc].va || !gWin[kWinCfg].va ||
      !pcieAccessible(gHwL2) || !(hwRead(nullptr, kWinDbi, kPortDebug1) & kPortDebug1LinkUp)) {
    note("level 6: teardown skipped BAR writes (PCIe0 root complex inaccessible or link down)");
    return;
  }
  const uint64_t deadline = nowMs() + 1000;
  bool idle = false;
  while (!idle && nowMs() < deadline) {
    idle = linkStopRequest(gLink, nowMs());
    if (!idle) IOSleep(5);
  }
  linkDisable(gLink);
  note("level 6: the teardown: the scan %s, the virtual device %s, the rings disabled%s",
       !gLink.scanStarted ? "was not running" : gLink.scanTimedOut ? "was stopped by this driver" : "ended by itself",
       gLink.deleted ? "deleted" : gLink.vdevSent ? "created (delete timed out)" : "was not created",
       idle ? "" : " (the chip had not taken everything: the rings were disabled anyway)");
}

// ---- the country ----
// The front end's view of it: the country of the domain the firmware last set (15:0, two characters) and a generation (31:16)
// that moves with every change of it. Only the radio's thread writes it; PianoWifi80211 reads it (piano_wifi_country).
IOLock *gProfileLock;
volatile uint32_t gCountryNow;
struct piano_wifi_reg_channels gRegChannels;
uint32_t gRegPublished;   // the accepted regulatory events (Link::regAccepted) the published domain covers
// A change of the front end's (SET 51): its serial (31:16) and country (15:0), posted by piano_wifi_set_country; the answer: the
// serial (31:16) and the result (15:0, 0 or an errno). The radio's thread takes a request (gCountryTaken) and runs it on the
// link (gCountryServing, 0 when none).
volatile uint32_t gCountryAsk, gCountryAnswer;
uint32_t gCountryTaken, gCountryServing;
constexpr uint32_t kCountryAskWaitMs = kCountryWaitMsDefault + 2000;   // the link's own wait, and the turns around it

void countryAnswer(uint32_t serial, int error)
{
  __atomic_store_n(&gCountryAnswer, (serial & 0xffffu) << 16 | (uint32_t(error) & 0xffffu), __ATOMIC_RELEASE);
}

// The domain the firmware set (Link::reg) logged and published: the registry property, the front end's word.
void publishRegDomain(IOService *owner, unsigned level)
{
  const RegDomain &reg = gLink.reg;
  gRegPublished = gLink.regAccepted;
  note("level %u: the regulatory domain: country \"%s\" (%#x), country number %u, domain %#x, radar region %u, status %u, "
       "radio %u of %u, bandwidths 2.4 GHz %u-%u MHz 5 GHz %u-%u MHz, %u rule(s) (%u of the 2.4 GHz band, %u of the 5 GHz band; "
       "%u read, %u not read)%s",
       level, reg.alpha2, reg.country, reg.countryId, reg.domainCode, reg.dfsRegion, reg.status, reg.pdevId, reg.numPhy,
       reg.minBw24, reg.maxBw24, reg.minBw5, reg.maxBw5, reg.rules24 + reg.rules5, reg.rules24, reg.rules5, reg.ruleCount,
       reg.rulesDropped, reg.extended ? " (the extended event)" : "");
  for (uint32_t i = 0; i < reg.ruleCount && i < 8; ++i)
    note("level %u: regulatory rule %u: %u-%u MHz, up to %u MHz wide, %d dBm, flags %#x%s%s%s", level, i, reg.rule[i].startKhz,
         reg.rule[i].endKhz, reg.rule[i].maxBwMhz, int(reg.rule[i].powerDbm), reg.rule[i].flags,
         (reg.rule[i].flags & kRegRuleFlagDisabled) ? " disabled" : "", (reg.rule[i].flags & kRegRuleFlagNoIr) ? " passive" : "",
         (reg.rule[i].flags & kRegRuleFlagRadar) ? " radar" : "");
  owner->setProperty("piano-wifi-regulatory-country", reg.alpha2);
  // Publish regulatory channels under gProfileLock before updating gCountryNow so readers observing the new country
  // generation already see the matching channel table.
  struct piano_wifi_reg_channels regSnap = {};
  regBuildChannels(reg, regSnap);
  if (gProfileLock) {
    IOLockLock(gProfileLock);
    regSnap.generation = gRegChannels.generation + 1;
    gRegChannels = regSnap;
    IOLockUnlock(gProfileLock);
  }
  const uint32_t chars = uint32_t(uint8_t(reg.alpha2[0])) << 8 | uint8_t(reg.alpha2[1]);
  const uint32_t was = __atomic_load_n(&gCountryNow, __ATOMIC_ACQUIRE);
  if ((was & 0xffffu) != chars) __atomic_store_n(&gCountryNow, ((((was >> 16) + 1) & 0xffffu) << 16) | chars, __ATOMIC_RELEASE);
}

// The station's address in en0 mode: /chosen/mac-address-wifi0, six bytes of a unicast address, which the loader writes
// per tablet; PianoNullEthernet's built-in address when the property is missing or not one. The build's own placeholder is that
// same built-in address (boards/muyu/board.toml), told apart so that a log says whether the tablet's own address arrived.
enum BoardMac { kBoardMacOwn, kBoardMacPlaceholder, kBoardMacBuiltIn };
constexpr uint8_t kEn0BuiltInMac[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x01};
BoardMac boardMac(uint8_t *mac)
{
  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  OSData *d = chosen ? OSDynamicCast(OSData, chosen->getProperty("mac-address-wifi0")) : nullptr;
  const bool usable = d && d->getLength() == 6 && wmiMacUsable(static_cast<const uint8_t *>(d->getBytesNoCopy()));
  if (usable) memcpy(mac, d->getBytesNoCopy(), 6);
  OSSafeReleaseNULL(chosen);
  if (!usable) memcpy(mac, kEn0BuiltInMac, 6);
  return !usable ? kBoardMacBuiltIn : memcmp(mac, kEn0BuiltInMac, 6) ? kBoardMacOwn : kBoardMacPlaceholder;
}

static __attribute__((noinline)) void logL6Caps()
{
  const WmiServiceReady &c = gLink.caps;
  note("level 6: EXT service 77 %s received %u, EXT2 service 220 %s parsed %u, bad messages %u",
       wmiSupportName(c.svcReadyExt), unsigned(gLink.macConfigSeen), wmiSupportName(c.svcReadyExt2),
       unsigned(c.ext2Parsed), gLink.badMessages);
  const uint32_t effPeerMeta = c.svcPeerMetaV1 ? kWmiPeerMetaV1a : (c.peerMetaVer & 3u);
  note("level 6: Kiwi WMI services NSS/chain 173 %s, aggregation flag 292 %s, HW mode offload 304 %s",
       wmiSupportName(c.svcNssChain), wmiSupportName(c.svcAggrFlag), wmiSupportName(c.svcHwModeOffload));
  note("level 6: abi %08x %08x %08x %08x %08x %08x svcAvail %u regCcExt %u peerMetaV1 %u ext2 %u peerMeta %u(eff %u) "
       "extB %u ext2B %u extErr %s rankedMode %u phyMap %#x bands %u",
       c.fwAbi[0], c.fwAbi[1], c.fwAbi[2], c.fwAbi[3], c.fwAbi[4], c.fwAbi[5], c.svcAvailSeen ? 1u : 0u,
       c.svcRegCcExt ? 1u : 0u, c.svcPeerMetaV1 ? 1u : 0u, c.ext2Parsed ? 1u : 0u, c.peerMetaVer, effPeerMeta,
       c.extBytes, c.ext2Bytes, c.extParseErr ? c.extParseErr : "ok", c.hwMode, c.phyMap, c.bandToMacCount);
  for (uint32_t i = 0; i < c.bandToMacCount; ++i)
    note("level 6: bandToMac[%u]: pdev=%u freq=%u..%u", i, c.bandToMac[i].pdevId, c.bandToMac[i].startFreq,
         c.bandToMac[i].endFreq);
  note("level 6: caps rfChains %u chainMask %#x dbsModes %#x defMode %u macs %u hwRows %u macRows %u",
       c.rfChains, c.chainMask, c.dbsHwModes, c.defaultHwMode, c.supportedMacs, c.hwModeRowCount, c.macPhyRowCount);
  for (uint32_t i = 0; i < c.hwModeRowCount; ++i)
    note("level 6: hwModeRow[%u]: id=%u phyMap=%#x cfg=%#x", i, c.hwModeRows[i].id, c.hwModeRows[i].phyMap,
         c.hwModeRows[i].config);
  for (uint32_t i = 0; i < c.macPhyRowCount; ++i)
    note("level 6: macPhyRow[%u]: mode=%u pdev=%u phy=%u bands=%#x mask2g=%#x/%#x mask5g=%#x/%#x f5=%u..%u words=%u", i,
         c.macPhyRows[i].hwMode, c.macPhyRows[i].pdevId, c.macPhyRows[i].phyId, c.macPhyRows[i].bands,
         c.macPhyRows[i].txChains2g, c.macPhyRows[i].rxChains2g, c.macPhyRows[i].txChains5g,
         c.macPhyRows[i].rxChains5g, c.macPhyRows[i].low5, c.macPhyRows[i].high5, c.macPhyRows[i].words);
}

static __attribute__((noinline)) void dumpRxdmaSnap(const char *when)
{
  note("level 6: rxdma snap %s: rx1=(hp=%08x tp=%08x st=%08x misc=%08x) rx3=(hp=%08x tp=%08x) rx0=(hp=%08x tp=%08x) "
       "dst0=(hp=%08x tp=%08x st=%08x)",
       when, chipRead(0x00943018u), chipRead(0x0094301cu), chipRead(0x00942174u), chipRead(0x00942178u),
       chipRead(0x00943050u), chipRead(0x00943054u), chipRead(0x00943028u), chipRead(0x0094302cu),
       chipRead(0x00943070u), chipRead(0x00943074u), chipRead(0x0094269cu));
  note("level 6: rxdma rx1 r0_extra (%s): 7c=%08x 80=%08x tp_addr=%08x/%08x 8c=%08x 90=%08x 94=%08x cint=%08x/%08x",
       when, chipRead(0x0094217cu), chipRead(0x00942180u), chipRead(0x00942184u), chipRead(0x00942188u),
       chipRead(0x0094218cu), chipRead(0x00942190u), chipRead(0x00942194u), chipRead(0x00942198u),
       chipRead(0x0094219cu));
  note("level 6: rxdma cmp (%s): rx0(st=%08x misc=%08x tp=%08x/%08x cint=%08x/%08x st=%08x) "
       "rx3(st=%08x misc=%08x tp=%08x/%08x cint=%08x/%08x st=%08x) rx4(r2=%08x/%08x st=%08x misc=%08x)",
       when, chipRead(0x00942264u), chipRead(0x00942268u), chipRead(0x00942274u), chipRead(0x00942278u),
       chipRead(0x00942288u), chipRead(0x0094228cu), chipRead(0x00942290u), chipRead(0x009424bcu),
       chipRead(0x009424c0u), chipRead(0x009424ccu), chipRead(0x009424d0u), chipRead(0x009424e0u),
       chipRead(0x009424e4u), chipRead(0x009424e8u), chipRead(0x00943038u), chipRead(0x0094303cu),
       chipRead(0x00942354u), chipRead(0x00942358u));
}

static __attribute__((noinline)) void dumpRxdmaStage(const char *when, int step)
{
  const RxdmaStageSnap s = dpReadRxdmaStageSnap(gChipIo);
  note("level 6: rxdma stage %s (step=%d): misc(rx0=%08x rx1=%08x rx3=%08x dst0=%08x rx2=%08x rx4=%08x m1_rx1=%08x) "
       "st(rx0=%08x rx1=%08x rx3=%08x dst0_hp=%08x) ctl(4054=%08x 4078=%08x 4090=%08x 5538=%08x)",
       when, step, s.rx0Misc, s.rx1Misc, s.rx3Misc, s.dst0Misc, s.rx2Misc, s.rx4Misc, s.m1Rx1Misc,
       s.rx0St, s.rx1St, s.rx3St, s.dst0Hp, s.ctl4054, s.ctl4078, s.ctl4090, s.ctl5538);
}

static __attribute__((noinline)) void dumpRxdmaCtl88(const char *when)
{
  RxdmaCtl88 c;
  dpReadRxdmaCtl88(gChipIo, c);
  auto emitRow = [&](uint32_t base, const uint32_t *w) {
    note("level 6: rxdma ctl88 (%s) @%08x: %08x %08x %08x %08x %08x %08x %08x %08x",
         when, base, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
  };
  emitRow(0x00944000u, c.ctl4000);
  for (unsigned r = 0; r < 3u; ++r) emitRow(0x00944040u + r * 0x20u, &c.ctl4040[r * 8u]);
  for (unsigned r = 0; r < 4u; ++r) emitRow(0x00945500u + r * 0x20u, &c.ctl5500[r * 8u]);
  for (unsigned r = 0; r < 3u; ++r) emitRow(0x00946700u + r * 0x20u, &c.ctl6700[r * 8u]);
}

void dumpUmacBlockTable(const char *tag, const UmacH2H3Block *blocks, unsigned count, const char *when)
{
  uint32_t buf[32] = {};
  for (unsigned i = 0; i < count; ++i) {
    const UmacH2H3Block &b = blocks[i];
    dpReadUmacH2H3Block(gChipIo, b, buf);
    for (unsigned off = 0; off < b.wordCount; off += 8u) {
      const uint32_t *w = &buf[off];
      note("level 6: %s (%s) %s @%08x: %08x %08x %08x %08x %08x %08x %08x %08x",
           tag, when, b.name, b.bar0 + off * 4u, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    }
  }
}

static __attribute__((noinline)) void dumpUmacH2H3(const char *when)
{
  dumpUmacBlockTable("umac h2h3", kUmacH2H3Blocks, kUmacH2H3BlockCount, when);
}

static __attribute__((noinline)) void dumpBoot78H4(const char *when)
{
  dumpUmacBlockTable("h4 diag", kBoot78H4Blocks, kBoot78H4BlockCount, when);
}

static __attribute__((noinline)) bool q6PeekRead(uint32_t offset, uint32_t memType, uint32_t length, uint8_t *out,
                                                 uint32_t *got, int *rcOut, uint32_t timeoutMs = 250)
{
  if (got) *got = 0;
  if (rcOut) *rcOut = -9;
  if (gChipDead || !wlfwFinished(gClient) || mhiHealth(gMhiIo, gBoot.bhi).dead()) return false;
  if (!wlfwStartAthdiagRead(gClient, offset, memType, length, out, length)) {
    if (rcOut) *rcOut = -8;
    return false;
  }
  const uint64_t deadline = nowMs() + timeoutMs;
  while (!gClient.athdiagDone && nowMs() < deadline && !levelLate()) {
    bool stop = false;
    pump(stop);
    if (stop) {
      wlfwCancelAthdiagRead(gClient);
      if (rcOut) *rcOut = -10;
      return false;
    }
    if (!gClient.athdiagDone) IOSleep(2);
  }
  if (!gClient.athdiagDone) {
    wlfwCancelAthdiagRead(gClient);
    if (rcOut) *rcOut = -11;
    return false;
  }
  if (got) *got = gClient.athdiagGot;
  if (rcOut) *rcOut = gClient.athdiagStatus;
  return gClient.athdiagStatus == 0 && gClient.athdiagGot == length;
}

static __attribute__((noinline)) void dumpQ6Peek(const char *when)
{
  if (!gArgs.q6peek || gChipDead) return;
  uint8_t r2Buf[128] = {}, tpBuf[64] = {};
  uint32_t r2Got = 0, tpGot = 0;
  int r2Rc = 0, tpRc = 0;
  auto readAndDump = [&](const char *tag, uint32_t mt, uint32_t off, uint32_t dispBase, uint8_t *buf, uint32_t len,
                         uint32_t *got, int *rc) {
    const uint64_t t0 = nowMs();
    const bool ok = q6PeekRead(off, mt, len, buf, got, rc);
    note("level 6: q6peek %s %s (mt=%#04x off=%08x len=%u): rc=%d got=%u elapsed=%llu ms", when, tag, mt, off, len,
         *rc, *got, (unsigned long long)(nowMs() - t0));
    if (!ok) return false;
    for (uint32_t p = 0; p < len; p += 32u) {
      uint32_t w[8] = {};
      for (unsigned k = 0; k < 8u && p + k * 4u + 4u <= len; ++k)
        w[k] = dpdetail::get32(buf + p + k * 4u);
      note("level 6: q6peek %s %s @%08x: %08x %08x %08x %08x %08x %08x %08x %08x", when, tag, dispBase + p,
           w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    }
    return true;
  };
  if (gArgs.q6peek & 1u) {
    const bool okR2 = readAndDump("r2", kWlfwAthdiagMemHwio, 0x00943000u, 0xe0943000u, r2Buf, sizeof r2Buf, &r2Got, &r2Rc);
    const bool okTp = readAndDump("tp", kWlfwAthdiagMemRawVa, 0x0147f300u, 0x0147f300u, tpBuf, sizeof tpBuf, &tpGot, &tpRc);
    if (okR2 && okTp) {
      auto wr = [&](const uint8_t *b, unsigned idx) { return dpdetail::get32(b + idx * 4u); };
      note("level 6: q6peek %s summary: r2(rx1=%08x/%08x rx0=%08x/%08x rx3=%08x/%08x dst0=%08x/%08x) "
           "tp(rx0=%08x rx1=%08x rx3=%08x dst0_hp=%08x)",
           when, wr(r2Buf, 6), wr(r2Buf, 7), wr(r2Buf, 10), wr(r2Buf, 11), wr(r2Buf, 20), wr(r2Buf, 21),
           wr(r2Buf, 28), wr(r2Buf, 29), wr(tpBuf, 3), wr(tpBuf, 6), wr(tpBuf, 7), wr(tpBuf, 8));
    }
  }
  if (gArgs.q6peek & 2u) {
    uint8_t h5Buf[128] = {};
    for (unsigned i = 0; i < kQ6PeekH5SpecCount; ++i) {
      const Q6PeekH5Spec &sp = kQ6PeekH5Specs[i];
      uint32_t got = 0;
      int rc = 0;
      for (uint32_t k = 0; k < sizeof h5Buf; ++k) h5Buf[k] = 0;
      readAndDump(sp.tag, sp.memType, sp.offset, sp.dispBase, h5Buf, sp.length, &got, &rc);
    }
  }
  if (gArgs.q6peek & 4u) {
    uint8_t r2DiagBuf[64] = {};
    uint32_t okMask = 0;
    uint32_t v903030 = 0, v903070 = 0, v906020 = 0, v906074 = 0, v906078 = 0, v909078 = 0;
    uint32_t glotimLo = 0, glotimHi = 0, vB9001c = 0, slpLo = 0, slpHi = 0;
    for (unsigned i = 0; i < kQ6PeekR2SpecCount; ++i) {
      const Q6PeekH5Spec &sp = kQ6PeekR2Specs[i];
      uint32_t got = 0;
      int rc = 0;
      for (uint32_t k = 0; k < sizeof r2DiagBuf; ++k) r2DiagBuf[k] = 0;
      if (!readAndDump(sp.tag, sp.memType, sp.offset, sp.dispBase, r2DiagBuf, sp.length, &got, &rc)) continue;
      okMask |= (1u << i);
      if (i == 0) v903030 = dpdetail::get32(r2DiagBuf + 0u);
      else if (i == 1) v903070 = dpdetail::get32(r2DiagBuf + 0u);
      else if (i == 2) v906020 = dpdetail::get32(r2DiagBuf + 0x20u);
      else if (i == 3) {
        v906074 = dpdetail::get32(r2DiagBuf + 0x34u);
        v906078 = dpdetail::get32(r2DiagBuf + 0x38u);
      } else if (i == 4) v909078 = dpdetail::get32(r2DiagBuf + 0x38u);
      else if (i == 5) {
        glotimLo = dpdetail::get32(r2DiagBuf + 0u);
        glotimHi = dpdetail::get32(r2DiagBuf + 4u);
      } else if (i == 6) vB9001c = dpdetail::get32(r2DiagBuf + 0u);
      else if (i == 7) {
        slpLo = dpdetail::get32(r2DiagBuf + 0u);
        slpHi = dpdetail::get32(r2DiagBuf + 4u);
      }
    }
    note("level 6: q6peek %s r2_summary: 903030=%08x 903070=%08x 906020=%08x 906074=%08x 906078=%08x 909078=%08x "
         "glotim=%08x:%08x b9001c=%08x slptmr=%08x:%08x (ok=%#x)",
         when, v903030, v903070, v906020, v906074, v906078, v909078, glotimLo, glotimHi, vB9001c, slpLo, slpHi,
         okMask);
    noteDrain();
  }
  if (gArgs.q6peek & 8u) {
    uint8_t r4DiagBuf[128] = {};
    uint32_t okMask = 0;
    uint32_t wbmSize = 0, wbmMisc = 0, wbmTp = 0, wbm3c = 0, wbm44 = 0;
    uint32_t cmdMisc = 0, cmdHp = 0, cmd2c = 0, errMisc = 0, dstMisc = 0, dstHp = 0, dst24 = 0, dst28 = 0;
    for (unsigned i = 0; i < kQ6PeekR4SpecCount; ++i) {
      const Q6PeekH5Spec &sp = kQ6PeekR4Specs[i];
      uint32_t got = 0;
      int rc = 0;
      for (uint32_t k = 0; k < sizeof r4DiagBuf; ++k) r4DiagBuf[k] = 0;
      if (!readAndDump(sp.tag, sp.memType, sp.offset, sp.dispBase, r4DiagBuf, sp.length, &got, &rc)) continue;
      okMask |= (1u << i);
      if (i == 0) {
        wbmSize = dpdetail::get32(r4DiagBuf + 0x0cu);
        wbmMisc = dpdetail::get32(r4DiagBuf + 0x10u);
        wbmTp = dpdetail::get32(r4DiagBuf + 0x1cu);
        wbm3c = dpdetail::get32(r4DiagBuf + 0x3cu);
        wbm44 = dpdetail::get32(r4DiagBuf + 0x44u);
      } else if (i == 1) {
        cmdMisc = dpdetail::get32(r4DiagBuf + 0x10u);
        cmdHp = dpdetail::get32(r4DiagBuf + 0x14u);
        cmd2c = dpdetail::get32(r4DiagBuf + 0x2cu);
      } else if (i == 2) {
        errMisc = dpdetail::get32(r4DiagBuf + 0x10u);
      } else if (i == 3) {
        dstMisc = dpdetail::get32(r4DiagBuf + 0x10u);
        dstHp = dpdetail::get32(r4DiagBuf + 0x14u);
        dst24 = dpdetail::get32(r4DiagBuf + 0x24u);
        dst28 = dpdetail::get32(r4DiagBuf + 0x28u);
      }
    }
    note("level 6: q6peek %s r4_summary: wbm(sz=%08x misc=%08x tp=%08x w3c=%08x w44=%08x) cmd(misc=%08x hp=%08x w2c=%08x) "
         "err(misc=%08x) dst0(misc=%08x hp=%08x w24=%08x w28=%08x) (ok=%#x)",
         when, wbmSize, wbmMisc, wbmTp, wbm3c, wbm44, cmdMisc, cmdHp, cmd2c, errMisc, dstMisc, dstHp, dst24, dst28,
         okMask);
    noteDrain();
  }
}

static __attribute__((noinline)) void dumpFwlog(const char *when)
{
  const uint32_t total = gLink.fwlogCount;
  uint32_t start = gLink.fwlogPrinted;
  if (total > kFwlogRingMax && start < total - kFwlogRingMax) start = total - kFwlogRingMax;
  note("fwlog %s: total %u (diag %u dbg %u) bytes %u range %u..%u", when, total, gLink.fwlogDiagCount,
       gLink.fwlogDebugCount, gLink.fwlogBytes, start, total);
  for (uint32_t i = start; i < total; ++i) {
    const FwlogEntry &e = gLink.fwlog[i % kFwlogRingMax];
    char hexBuf[kFwlogWords * 9 + 1] = {};
    unsigned pos = 0;
    for (uint32_t k = 0; k < e.wordCount && k < kFwlogWords && pos + 9 < sizeof hexBuf; ++k) {
      const int wrote = snprintf(hexBuf + pos, sizeof hexBuf - pos, k ? " %08x" : "%08x", e.words[k]);
      if (wrote > 0) pos += unsigned(wrote);
    }
    note("fwlog[%u] +%ums step=%u id=%#x bytes=%u tlv=%#x/%u:%s", i, e.atMs, e.step, e.eventId, e.bytes, e.tag,
         e.length, hexBuf);
  }
  gLink.fwlogPrinted = total;
  if ((gArgs.fwlog & 4u) != 0 && gFwlogFullBuf && gFwlogFullMeta) {
    noteDrain();
    note("fwlogfull %s: frames %u/%u bytes %u/%u dropped %u", when, gLink.fwlogFullPrinted, gLink.fwlogFullCount,
         gLink.fwlogFullUsed, kFwlogFullMaxBytes, gLink.fwlogFullDropped);
    for (uint32_t i = gLink.fwlogFullPrinted; i < gLink.fwlogFullCount; ++i) {
      const FwlogFullMeta &m = gFwlogFullMeta[i];
      for (uint32_t off = 0; off < m.length; off += 64u) {
        char lineBuf[16 * 9 + 1] = {};
        unsigned lpos = 0;
        const uint32_t chunkBytes = (m.length - off) < 64u ? (m.length - off) : 64u;
        for (uint32_t woff = 0; woff < chunkBytes && lpos + 9 < sizeof lineBuf; woff += 4u) {
          uint32_t word = 0;
          for (uint32_t b = 0; b < 4u && (woff + b) < chunkBytes; ++b)
            word |= uint32_t(gFwlogFullBuf[m.offset + off + woff + b]) << (b * 8u);
          const int wrote = snprintf(lineBuf + lpos, sizeof lineBuf - lpos, woff ? " %08x" : "%08x", word);
          if (wrote > 0) lpos += unsigned(wrote);
        }
        note("fwloghex[%u] +%u/%u:%s", m.seq, off, m.length, lineBuf);
      }
      noteDrain();
    }
    gLink.fwlogFullPrinted = gLink.fwlogFullCount;
  }
}

__attribute__((noinline)) void dumpL6FailureState()
{
  const MhiHealth h = mhiHealth(gMhiIo, gBoot.bhi);
  const uint32_t errCode = gBoot.bhi ? barRd(nullptr, gBoot.bhi + kBhiErrCode) : 0;
  const uint32_t dbg1 = gBoot.bhi ? barRd(nullptr, gBoot.bhi + kBhiErrDbg1) : 0;
  const uint32_t dbg2 = gBoot.bhi ? barRd(nullptr, gBoot.bhi + kBhiErrDbg2) : 0;
  const uint32_t dbg3 = gBoot.bhi ? barRd(nullptr, gBoot.bhi + kBhiErrDbg3) : 0;
  note("level 6: fail state: MHISTATUS %08x EE %s BHI err %08x (%08x %08x %08x) soc_scratch %08x %08x %08x",
       h.status, mhiEeName(h.ee), errCode, dbg1, dbg2, dbg3, chipRead(0x01e04040), chipRead(0x01e04044),
       chipRead(0x01e04048));
  for (unsigned i = 0; i < kCeHostPipeCount; ++i) {
    const CePipe &p = gCe.pipes[i];
    if (p.hasSrc) {
      note("level 6: pipe %u src ours=%u taken=%u theirs=%u (sh=%#x)", p.pipe, p.src.ours, p.src.taken,
           p.src.theirs ? *p.src.theirs : 0u, p.src.shadowReg);
      if (p.pipe == 3)
        note("level 6: pipe 3 hw src hp=%08x tp=%08x sh=%08x misc=%08x", chipRead(p.src.r2), chipRead(p.src.r2 + 4),
             p.src.shadowReg ? barRd(nullptr, p.src.shadowReg) : 0u, chipRead(p.src.r0 + kRingMisc));
    }
    if (p.hasDst) {
      note("level 6: pipe %u dst ours=%u theirs=%u status ours=%u theirs=%u (sh=%#x/%#x)", p.pipe, p.dst.ours,
           p.dst.theirs ? *p.dst.theirs : 0u, p.status.ours, p.status.theirs ? *p.status.theirs : 0u,
           p.dst.shadowReg, p.status.shadowReg);
      if (p.pipe == 2)
        note("level 6: pipe 2 hw dst hp=%08x tp=%08x sh=%08x misc=%08x st hp=%08x tp=%08x sh=%08x misc=%08x",
             chipRead(p.dst.r2), chipRead(p.dst.r2 + 4), p.dst.shadowReg ? barRd(nullptr, p.dst.shadowReg) : 0u,
             chipRead(p.dst.r0 + kRingMisc), chipRead(p.status.r2), chipRead(p.status.r2 + 4),
             p.status.shadowReg ? barRd(nullptr, p.status.shadowReg) : 0u, chipRead(p.status.r0 + kRingMisc));
    }
  }
  if (gDpPlanned) {
    note("level 6: DP state: gen=%08x misc=%08x reoCc=(%08x %08x) wbmConv=%08x idle=(misc=%08x hp=%08x tp=%08x)",
         chipRead(kDpReoGenEnable), chipRead(kDpReoMiscCtrl), chipRead(kDpReoSwCookieCfg0),
         chipRead(kDpReoSwCookieCfg1), chipRead(kDpWbmCookieConvert), chipRead(kDpIdleLinkR0 + kRingMisc),
         chipRead(kDpIdleLinkR2), chipRead(kDpIdleLinkR2 + 4));
  }
  note("level 6: rxdma rx1 hw: r2 hp=%08x tp=%08x r0 base=%08x/%08x id=%08x st=%08x misc=%08x tp_addr=%08x/%08x cint=%08x/%08x",
       chipRead(0x00943018u), chipRead(0x0094301cu), chipRead(0x00942168u), chipRead(0x0094216cu),
       chipRead(0x00942170u), chipRead(0x00942174u), chipRead(0x00942178u), chipRead(0x00942184u),
       chipRead(0x00942188u), chipRead(0x00942198u), chipRead(0x0094219cu));
  note("level 6: rxdma rx1 r0_extra: 7c=%08x 80=%08x 8c=%08x 90=%08x 94=%08x",
       chipRead(0x0094217cu), chipRead(0x00942180u), chipRead(0x0094218cu), chipRead(0x00942190u),
       chipRead(0x00942194u));
  note("level 6: rxdma dst0 hw: r2 hp=%08x tp=%08x r0 base=%08x/%08x id=%08x st=%08x misc=%08x hp_addr=%08x/%08x pint=%08x/%08x",
       chipRead(0x00943070u), chipRead(0x00943074u), chipRead(0x00942690u), chipRead(0x00942694u),
       chipRead(0x00942698u), chipRead(0x0094269cu), chipRead(0x009426a0u), chipRead(0x009426a4u),
       chipRead(0x009426a8u), chipRead(0x009426b4u), chipRead(0x009426b8u));
  note("level 6: rxdma ctl: 4000=%08x 401c=%08x 4058=%08x 5500=%08x 5534=%08x 5538=%08x 553c=%08x 5540=%08x",
       chipRead(0x00944000u), chipRead(0x0094401cu), chipRead(0x00944058u), chipRead(0x00945500u),
       chipRead(0x00945534u), chipRead(0x00945538u), chipRead(0x0094553cu), chipRead(0x00945540u));
  if (gArgs.rxdmaDiag & 1u) {
    dumpRxdmaStage("fail-state", gLink.step);
    dumpRxdmaCtl88("fail-state");
  }
  if (gArgs.rxdmaDiag & 2u) dumpUmacH2H3("fail-state");
  if (gArgs.rxdmaDiag & 4u) dumpBoot78H4("fail-state");
  if (gArgs.q6peek) dumpQ6Peek("fail-state");
  if (gArgs.fwlog & 2u) dumpFwlog("fail-state");
  note("level 6: rxdma src r2: r00=(%08x %08x) r08=(%08x %08x) r10=(%08x %08x) rx1=(%08x %08x) m1_rx1=(%08x %08x) "
       "rx0=(%08x %08x) rx3=(%08x %08x)",
       chipRead(0x00943000u), chipRead(0x00943004u), chipRead(0x00943008u), chipRead(0x0094300cu),
       chipRead(0x00943010u), chipRead(0x00943014u), chipRead(0x00943018u), chipRead(0x0094301cu),
       chipRead(0x00943020u), chipRead(0x00943024u), chipRead(0x00943028u), chipRead(0x0094302cu),
       chipRead(0x00943050u), chipRead(0x00943054u));
  note("level 6: rxdma r0: r2000 base=%08x/%08x st=%08x misc=%08x; m1_rx1 base=%08x/%08x st=%08x misc=%08x",
       chipRead(0x00942000u), chipRead(0x00942004u), chipRead(0x0094200cu), chipRead(0x00942010u),
       chipRead(0x009421e0u), chipRead(0x009421e4u), chipRead(0x009421ecu), chipRead(0x009421f0u));
  note("level 6: rxdma rx1 pf: cint_st=%08x empty=%08x pf_tmr=%08x pf_st=%08x tmr_thr=%08x b4=%08x b8=%08x d8=%08x",
       chipRead(0x009421a0u), chipRead(0x009421a4u), chipRead(0x009421a8u), chipRead(0x009421acu),
       chipRead(0x009421b0u), chipRead(0x009421b4u), chipRead(0x009421b8u), chipRead(0x009421d8u));
  note("level 6: rxdma rx0 hw: r2 hp=%08x tp=%08x r0 base=%08x/%08x id=%08x st=%08x misc=%08x tp_addr=%08x/%08x cint=%08x/%08x",
       chipRead(0x00943028u), chipRead(0x0094302cu), chipRead(0x00942258u), chipRead(0x0094225cu),
       chipRead(0x00942260u), chipRead(0x00942264u), chipRead(0x00942268u), chipRead(0x00942274u),
       chipRead(0x00942278u), chipRead(0x00942288u), chipRead(0x0094228cu));
  note("level 6: rxdma rx0 pf: cint_st=%08x empty=%08x pf_tmr=%08x pf_st=%08x tmr_thr=%08x",
       chipRead(0x00942290u), chipRead(0x00942294u), chipRead(0x00942298u), chipRead(0x0094229cu),
       chipRead(0x009422a0u));
  note("level 6: rxdma rx3 hw: r2 hp=%08x tp=%08x r0 base=%08x/%08x id=%08x st=%08x misc=%08x tp_addr=%08x/%08x cint=%08x/%08x",
       chipRead(0x00943050u), chipRead(0x00943054u), chipRead(0x009424b0u), chipRead(0x009424b4u),
       chipRead(0x009424b8u), chipRead(0x009424bcu), chipRead(0x009424c0u), chipRead(0x009424ccu),
       chipRead(0x009424d0u), chipRead(0x009424e0u), chipRead(0x009424e4u));
  note("level 6: rxdma rx3 pf: cint_st=%08x empty=%08x pf_tmr=%08x pf_st=%08x tmr_thr=%08x",
       chipRead(0x009424e8u), chipRead(0x009424ecu), chipRead(0x009424f0u), chipRead(0x009424f4u),
       chipRead(0x009424f8u));
  note("level 6: rxdma rx4 hw: r2 hp=%08x tp=%08x r0 base=%08x/%08x st=%08x misc=%08x",
       chipRead(0x00943038u), chipRead(0x0094303cu), chipRead(0x00942348u), chipRead(0x0094234cu),
       chipRead(0x00942354u), chipRead(0x00942358u));
  note("level 6: DP post-check: ix0=%08x ix2=%08x ix3=%08x remap=%08x/%08x pn=%08x tclA4=%08x tcl6C0=%08x",
       chipRead(kDpReoDestIx0), chipRead(kDpReoDestIx2), chipRead(kDpReoDestIx3),
       chipRead(kDpReoErrDstRemap0), chipRead(kDpReoErrDstRemap1), chipRead(kDpReoPnInDest),
       chipRead(kDpTclMiscCtrlA4), chipRead(kDpTclMiscCtrl6C0));
}

int level6(IOService *owner, PowerState &power, const Options &opt)
{
  stage(600, "level 6: the copy engine, the host transport and the firmware's messages");
  // P23: with the receive buffers asked for, pipe 4 (the data interface's messages out) gets a ring too, and the receive rings
  // and their buffers come out of the window and are filled before anything is announced. A window without room for them
  // only leaves them out.
  const bool wantRx = (gArgs.l6pre & kPreRxRings) != 0;
  if (!cePlan(gCe, gArena, wantRx ? kCePipeMaskWithHtt : kCePipeMaskLevel6, gArgs.dpFull23 != 0)) {
    stage(-600, "level 6: the DMA window has no room for the copy engine's rings and buffers");
    msiIrqDisarm("level 6 failure");
    safeOff(gHw, power, opt);
    return -1;
  }
  if (gClient.shadowCount) ceBindShadow(gCe, gClient.shadowRegisters, gClient.shadowCount);
  gHttPlanned = false;
  if (wantRx && gHttPtr) {
    const bool stockExtraHtt = (gArgs.l6pre & kPreStockExtraHtt) != 0;
    gHttPlanned = httPlan(gHtt, gArena, (gArgs.l6pre & kPreRbmSw1) || (gArgs.level >= 8 && (gArgs.l8 & kL8RbmSw1)),
                          stockExtraHtt);
    if (gHttPlanned) httFill(gHtt);
    note("level 6: the receive rings: %s (a refill ring of %u buffers of %u bytes for the firmware, %u radio buffer rings of "
         "%u, %u error rings of %u, %u status rings of %u buffers%s, SRNG thresholds %s; the buffers return to %s)",
         gHttPlanned ? "planned and filled for setup before VDEV/scan" : "not planned: the window has no room for them",
         kRxRefillEntries - 1, kRxBufferBytes, kRxRadios, kRxMacBufEntries, kRxRadios, kRxErrDstEntries, kRxRadios,
         kRxMonStatusEntries - 1, stockExtraHtt ? ", +stock refill1/tx_mon rings" : "",
         (gArgs.l6pre & kPreZeroSrngThresh) ? "zeroed" : "stock",
         gHtt.rbm == kRxBufRbmSw1 ? "software ring 1" : "the firmware's own manager");
  } else if (wantRx) {
    note("level 6: the receive rings: not planned: host HttRx state allocation was refused");
  }
  const bool dpMsiOn = dpMsiShouldEnable(gArgs.dpMsi != 0, gArgs.irq != 0,
                                         __atomic_load_n(&gMsiIrqAttached, __ATOMIC_ACQUIRE) != 0u, gMsiSinkBus);
  ceConfigureMsi(gCe, dpMsiOn, gMsiSinkBus, gMsiDataBase);
  ceProgram(gCe, gChipIo);
  unsigned posted = 0;
  for (unsigned i = 0; i < kCeHostPipeCount; ++i) posted += cePostRx(gCe, gChipIo, i);
  note("level 6: %u pipes: 0, 1, 2, 3%s and %u; ce4=%u, %u receive buffers posted, %u register writes (shadow %u)",
       wantRx ? 6u : 5u, wantRx ? ", 4," : "", kCeHostPipes[kCePipeDiagIn].pipe,
       gCe.pipes[kCePipeHttOut].src.entries, posted, gCe.writes, gClient.shadowCount);
  gDpPlanned = false;
  if (gArgs.l6dp || (gArgs.level >= 8 && gHttPlanned && (gArgs.l8 & kL8Rings))) level6DpPhase1();
  LinkOptions options;
  options.timeoutMs = gArgs.wmiTimeoutMs;
  options.scanWaitMs = gArgs.scanWaitMs;
  options.with5GHz = gArgs.band != 0;
  options.batchScan = (gArgs.level == 6 || gArgs.level == 7) && !options.with5GHz && gArgs.batchScan == 1;
  if (options.batchScan) options.firstChannel = bootArg("piano-wifi-first", 0);
  options.singleChannel = options.batchScan && gArgs.l7Probe && bootArg("piano-wifi-single", 0) == 1;
  options.probeFirst = options.singleChannel && bootArg("piano-wifi-probe", 0) == 1;
  if (options.batchScan && !options.singleChannel) {
    const uint32_t compare = bootArg("piano-wifi-compare", 0);
    if (compare <= 4) options.compareChannels = compare;
  }
  options.shortScan = !options.batchScan && gArgs.level == 6 && gArgs.shortScan == 1;
  options.passive = true;
  options.pre = gArgs.l6pre;
  options.regWaitMs = gArgs.l6regwait;
  options.paceMs = gArgs.l6pace;
  options.holdMs = gArgs.l6hold;
  options.htt = gHttPlanned ? &gHtt : nullptr;
  options.msiBus = gMsiSinkBus;
  options.msiDataBase = gMsiDataBase;
  note("level 6: ring MSI targets: MHI ER[0/1] vectors 1/2 enabled; HTT 56-byte MSI=%s (ERR_DST/MON_STATUS/TX_MON_DST); "
       "dp_msi=%u ce_msi_rings=%u dp_msi_rings=%u addr=%#llx data_base=%#x msi_mode=%u",
       (gArgs.l6pre & kPreStockHtt56Msi) ? "on" : "off", dpMsiOn ? 1u : 0u, gCe.msiRings,
       gDpPtr ? gDp.msiRings : 0u, (unsigned long long)gMsiSinkBus, uint32_t(gMsiDataBase),
       __atomic_load_n(&gMsiActiveMode, __ATOMIC_ACQUIRE));
  options.captureFwlog = (gArgs.fwlog & 2u) != 0;
  if (gArgs.fwlog & 4u) {
    if (!gFwlogFullBuf) gFwlogFullBuf = static_cast<uint8_t *>(IOMallocZero(kFwlogFullMaxBytes));
    if (!gFwlogFullMeta)
      gFwlogFullMeta = static_cast<FwlogFullMeta *>(IOMallocZero(sizeof(FwlogFullMeta) * kFwlogFullMaxFrames));
    if (gFwlogFullBuf && gFwlogFullMeta) {
      options.fwlogFullBuf = gFwlogFullBuf;
      options.fwlogFullCap = kFwlogFullMaxBytes;
      options.fwlogFullMeta = gFwlogFullMeta;
      options.fwlogFullMaxFrames = kFwlogFullMaxFrames;
    }
  }
  options.requestTclV2 = gArgs.level >= 8;
  options.initW53 = gArgs.w53;
  options.initW54 = gArgs.w54;
  options.initExt = gArgs.wmiInitExt;
  options.rxSelection = HttRxSelMode(gArgs.l6rxsel);
  options.rxHashMode = WmiRxHashMode(gArgs.rxHash);
  options.rxHashAfterVdev = gArgs.rxHashPostVdev != 0;
  options.rxHashPdevId = gArgs.rxHashPdev;
  if (options.rxHashMode != WmiRxHashMode::Off) {
    uint64_t up = 0;
    clock_get_uptime(&up);
    uint32_t mix = uint32_t(up ^ (up >> 32)) ^ 0x9e3779b9u;
    auto fillSeed = [&](uint32_t *dst, unsigned words) {
      for (unsigned i = 0; i < words; ++i) {
        mix = mix * 1664525u + 1013904223u;
        const uint32_t v = random() ^ mix;
        dst[i] = v ? v : (0x6d5a1fa7u ^ (i + 1u));
      }
    };
    fillSeed(options.rxHashIpv4, kWmiLroIpv4SeedWords);
    fillSeed(options.rxHashIpv6, kWmiLroIpv6SeedWords);
    note("level 6: piano-wifi-rxhash=%u (%s), pdev %u, post-vdev %u", gArgs.rxHash,
         wmiRxHashModeName(options.rxHashMode), options.rxHashPdevId, unsigned(options.rxHashAfterVdev));
  }
  options.kiwiDbs = bootArg("piano-wifi-kiwi-dbs", 0) == 1;
  if (options.kiwiDbs)
    note("level 6: piano-wifi-kiwi-dbs=1, require 0x4010 confirming mode %u before HTT setup", kKiwiDbsMode);
  options.singleMacHtt = bootArg("piano-wifi-htt1mac", 0) == 1;
  if (options.htt && options.singleMacHtt)
    note("level 6: piano-wifi-htt1mac=1, HTT refill pdev 0 and RX pdev 1 only, %u SRNG setups", options.srngCount());
  // Level 7 joins on this level's virtual device: the ladder keeps it after the last scan and hands its transport over. A
  // join profile already set that names the station's address gives the device that address (en1 takes the same).
  options.handOff = gArgs.level >= 7 && !(gArgs.l6pre & kPreNoScan);
  options.noScan = gPass.fast && options.handOff;
  if (options.noScan)
    note("level 6: a fast restart: no scan (the last network is joined directly; piano-wifi-fastrestart=0 scans as the boot)");
  if (gArgs.level >= 7) options.ownMacSet = profileOwnMac(options.ownMac);
  // piano-wifi-en0=1: the station takes en0's address, as PianoWifiEthernet then takes over en0 from PianoNullEthernet: the
  // tablet's own /chosen/mac-address-wifi0 (the loader fills it per tablet), PianoNullEthernet's built-in one without it.
  if (!options.ownMacSet && gArgs.en0) {
    const BoardMac board = boardMac(options.ownMac);
    options.ownMacSet = true;
    options.ownMacFrom =
        board == kBoardMacOwn           ? "/chosen/mac-address-wifi0 (en0's)"
        : board == kBoardMacPlaceholder ? "/chosen/mac-address-wifi0 (en0's; the build's placeholder, no tablet's own)"
                                        : "en0's built-in address (no usable /chosen/mac-address-wifi0)";
  }
  // The radio's country before its channel list (none: the firmware's own domain stays)
  for (unsigned i = 0; i < 3; ++i) options.country[i] = gCountryWanted[i];
  if (!countryValid(options.country))
    note("level 6: the country: no piano-wifi-country: the firmware's own regulatory domain stays");
  note("level 6: before the virtual device (piano-wifi-l6pre=%#x): hardware mode %u, the radio's parameters %u, the channel "
       "list %u (the regulatory event waited for %u, up to %u ms), a usable device address %u, paced %u ms, no scan %u",
       gArgs.l6pre, (gArgs.l6pre & kPreHwMode) ? 1u : 0u, (gArgs.l6pre & kPrePdevParams) ? 1u : 0u,
       (gArgs.l6pre & kPreChanList) ? 1u : 0u, (gArgs.l6pre & kPreRegWait) ? 1u : 0u, gArgs.l6regwait,
       (gArgs.l6pre & kPreVdevMac) ? 1u : 0u, (gArgs.l6pre & kPrePace) ? gArgs.l6pace : 0u,
       (gArgs.l6pre & kPreNoScan) ? 1u : 0u);
  gLink.note = linkNote;
  gLink.noteCtx = nullptr;
  gLink.beforeInit = linkBeforeInit;
  gLink.beforeInitCtx = nullptr;
  gLink.onInitBuilt = logWmiInitWire;
  gLink.onInitBuiltCtx = nullptr;
  const uint64_t started = nowMs();
  linkBegin(gLink, gCe, gChipIo, options, started);
  __atomic_store_n(&gLinkTornDown, 0u, __ATOMIC_RELEASE);
  gLinkRunning = true;
  // Six message steps, the four of the radio's set-up (P22) and the scan — or the hold instead of it.
  // P23 adds the data interface's connection, two statistics waits, its version, the rings and a second scan.
  const uint64_t overall = started + uint64_t(gArgs.wmiTimeoutMs) * 12 + gArgs.l6regwait + options.countryWaitMs +
                           ((gArgs.l6pre & kPreNoScan) ? gArgs.l6hold : gArgs.scanWaitMs) +
                           ((gArgs.l6pre & kPreRxRings) ? gArgs.scanWaitMs + 4000u : 0u) +
                           ((gArgs.l6pre & kPreDiag) ? 2000u : 0u);
  int step = gLink.step;
  bool postWmiReoDone = false, preScanSnapDone = false;
  bool wmiReadyDiagDone = false, httSrngDiagDone = false, httRxSelDiagDone = false, firstNonIdleDiagDone = false;
  while (step != kLinkDone && step != kLinkStopped && step != kLinkHandOff) {
    if (__atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE)) {
      note("level 6: a suspend asked the radio to stop during %s", linkStepName(step));
      break;
    }
    const uint32_t priorSnaps = gLink.ringSnaps;
    const int prevStep = step;
    step = linkRun(gLink, nowMs());
    if (gArgs.rxdmaDiag & 1u) {
      if (!wmiReadyDiagDone && prevStep == kLinkReadyWait && step != kLinkReadyWait && step != kLinkStopped) {
        dumpRxdmaStage("post-wmi-ready", step);
        dumpRxdmaCtl88("post-wmi-ready");
        wmiReadyDiagDone = true;
      }
      if (!httSrngDiagDone && prevStep == kLinkRxRings && step != kLinkRxRings && step != kLinkStopped) {
        dumpRxdmaStage("post-htt-srng", step);
        httSrngDiagDone = true;
      }
      if (!httRxSelDiagDone && prevStep == kLinkRxSelection && step != kLinkRxSelection && step != kLinkStopped) {
        dumpRxdmaStage("post-htt-rxsel", step);
        dumpRxdmaCtl88("post-htt-rxsel");
        httRxSelDiagDone = true;
      }
    }
    const bool readyForScan = step == kLinkVdev || step == kLinkScanStart || step == kLinkScanning;
    if (!postWmiReoDone && gDpPlanned && gDp.programmed && gLink.srngSent >= gLink.options.srngCount() &&
        readyForScan && (gArgs.l6pre & kPreStockPostWmiReo)) {
      note("level 6: DP pre-postWmiReo: gen=%08x ix0=%08x ix2=%08x ix3=%08x pn=%08x misc=%08x tcl=(%08x %08x)",
           chipRead(kDpReoGenEnable), chipRead(kDpReoDestIx0), chipRead(kDpReoDestIx2), chipRead(kDpReoDestIx3),
           chipRead(kDpReoPnInDest), chipRead(kDpReoMiscCtrl), chipRead(kDpTclMiscCtrlA4),
           chipRead(kDpTclMiscCtrl6C0));
      dpProgramPostWmiReo(gDp, gChipIo);
      postWmiReoDone = true;
      note("level 6: DP postWmiReo applied: gen=%08x ix2=%08x ix3=%08x pn=%08x misc=%08x",
           chipRead(kDpReoGenEnable), chipRead(kDpReoDestIx2), chipRead(kDpReoDestIx3),
           chipRead(kDpReoPnInDest), chipRead(kDpReoMiscCtrl));
    }
    if (!preScanSnapDone && readyForScan) {
      dumpRxdmaSnap("before-scan");
      if (gArgs.rxdmaDiag & 1u) {
        dumpRxdmaStage("before-scan", step);
        dumpRxdmaCtl88("before-scan");
      }
      if (gArgs.rxdmaDiag & 2u) dumpUmacH2H3("before-scan");
      if (gArgs.rxdmaDiag & 4u) dumpBoot78H4("before-scan");
      if (gArgs.q6peek) dumpQ6Peek("before-scan");
      if (gArgs.fwlog & 2u) dumpFwlog("before-scan");
      preScanSnapDone = true;
    }
    // Level 8's rings programmed at level 6's start (bit 5): released buffers are given back from here on; frames are counted
    // and dropped (nothing is associated yet).
    if (gDpPlanned && gDp.programmed) dpPoll(gDp, gChipIo, [](uint32_t, const uint8_t *, uint32_t) {});
    const MhiHealth health = mhiHealth(gMhiIo, gBoot.bhi);
    if (health.dead()) {   // MHI still carries the firmware's health while the copy engine runs
      note("level 6: the chip reported a system error or its crash dump environment during %s", linkStepName(step));
      gChipDead = true;
      break;
    }
    // Boot 44: AMSS still reported mission mode with a file/line pair in BHI. Sample alongside the
    // existing ring snapshots, before STOP_SCAN and the host-requested dump can change the evidence.
    if (!health.gone && gBoot.bhi && gLink.ringSnaps > priorSnaps) {
      RingSnap &snap = gLink.ringSnap[priorSnaps];
      snap.bhiDbg2 = barRd(nullptr, gBoot.bhi + kBhiErrDbg2);
      snap.bhiDbg3 = barRd(nullptr, gBoot.bhi + kBhiErrDbg3);
      if ((gArgs.rxdmaDiag & 1u) && readyForScan && !firstNonIdleDiagDone && (chipRead(0x00942178u) & 0x80u) == 0u) {
        dumpRxdmaStage("first-non-idle", step);
        firstNonIdleDiagDone = true;
      }
    }
    if (nowMs() > overall || levelLate()) {
      note("level 6: the ladder as a whole ran out of time during %s", linkStepName(step));
      break;
    }
    if (step != kLinkDone && step != kLinkStopped) IOSleep(2);
  }
  if (gDpPlanned && gDp.programmed)
    note("level 8 during level 6: received %u entries, released %u (%u posted again, %u not ours), exceptions %u; the "
         "release ring %u/%u (hardware/ours)",
         gDp.st.rxEntries, gDp.st.relEntries, gDp.st.relRecycled, gDp.st.relOther, gDp.st.excEntries,
         gDp.rel3.theirs ? (*gDp.rel3.theirs % (gDp.rel3.entries * gDp.rel3.words)) / gDp.rel3.words : 0u, gDp.rel3.ours);
  // What the firmware said, and what the scan found.
  note("level 6: the transport: %u credits of %u bytes, %u endpoints, version %#x; our endpoint %d (pipes %u out, %u in), "
       "%u credit reports (%u credits), %u control messages",
       gLink.htc.credits, gLink.htc.creditSize, gLink.htc.endpoints, gLink.htc.version, gLink.endpoint,
       gLink.endpoint > 0 ? gLink.htc.ep[gLink.endpoint].ulPipe : 0u,
       gLink.endpoint > 0 ? gLink.htc.ep[gLink.endpoint].dlPipe : 0u, gLink.htc.creditReports, gLink.htc.creditsGiven,
       gLink.controlMessages);
  note("level 6: the chip: %u radio chain(s), board %#x, high-throughput %#x very-high-throughput %#x, system %#x, "
       "%u scan channel(s), %u radio(s), chain mask %#x, %u memory request(s)",
       gLink.caps.rfChains, gLink.caps.boardId, gLink.caps.htCaps, gLink.caps.vhtCaps, gLink.caps.sysCaps,
       gLink.caps.scanChannels, gLink.caps.supportedMacs, gLink.caps.chainMask, gLink.caps.memRequests);
  logL6Caps();
  if (gLink.ready.seen) {
    char mac[24] = {};
    ScanEntry asAddress;
    bool zero = true;
    for (unsigned i = 0; i < 6; ++i) {
      asAddress.bssid[i] = gLink.ready.mac[i];
      zero = zero && gLink.ready.mac[i] == 0;
    }
    scanFormatBssid(asAddress, gArgs.bssid != 0, mac, sizeof mac);
    note("level 6: the address behind the ready event: %s", gLink.ready.extraMacs
             ? (gLink.ready.extraMacSeen ? "usable (it is what the virtual device takes when the firmware's own is zeros)"
                                         : "announced but not usable (zeros or a group address)")
             : "none announced");
    note("level 6: the firmware is ready: status %#x, %u peer(s), %u extra address(es); the chip's own address %s%s",
         gLink.ready.status, gLink.ready.totalPeers, gLink.ready.extraMacs, zero ? "is all zeros" : mac,
         zero ? " (this chip's firmware reports none: the unit's own is in the persist partition, section 13.1)" : "");
  }
  // en1 must carry the virtual device's own address (the station's frames carry it; a level 8 frame from en1 with another
  // source address would be the firmware's to drop): the address the device was created with is what PianoWifiEthernet
  // takes. It is never logged whole unless piano-wifi-bssid=1, and never committed (section 11).
  if (wmiMacUsable(gLink.vdevMac)) {
    OSData *bytes = OSData::withBytes(gLink.vdevMac, sizeof gLink.vdevMac);
    if (bytes) {
      owner->setProperty("piano-wifi-mac", bytes);
      bytes->release();
    }
  }
  // The radio's set-up (P22, docs section 10.27): what went out before the virtual device, and what the firmware's own
  // regulatory event said. The device's address is never printed, only where it came from.
  if (gLink.options.kiwiDbs)
    note("level 6: Kiwi DBS sent %u, valid reply %u, status %u, configured %u, error %d",
         unsigned(gLink.hwModeSent), unsigned(gLink.hwModeAnswered), gLink.hwModeStatus, gLink.hwModeConfigured, gLink.error);
  const char *modeReply = "";
  if (gLink.hwModeSent) {
    if (!gLink.hwModeAnswered) modeReply = " (not answered)";
    else if (gLink.hwModeStatus) modeReply = " (refused)";
    else if (gLink.options.kiwiDbs && gLink.hwModeConfigured != kKiwiDbsMode) modeReply = " (mode mismatch)";
    else modeReply = " (accepted)";
  }
  note("level 6: the radio's set-up: hardware mode %s%s, %u of %u parameter(s), the channel list %s; the virtual device's "
       "address comes from %s; the last command went out at step %d",
       gLink.hwModeSent ? "sent" : "not sent", modeReply,
       gLink.paramsSent, kPdevParamCount,
       gLink.chanListSent ? (gLink.chanListFromEvent ? "sent from the firmware's regulatory event" : "sent from this driver's "
                                                                                                     "own list")
                          : "not sent",
       gLink.vdevMacFrom, gLink.lastCommandStep);
  if (gLink.chanListSent)
    note("level 6: the channel list: %u channel(s) (%u passive, %u radar), %u left out of the 2.4 GHz band and %u of the "
         "5 GHz band",
         gLink.chanList.count, gLink.chanList.passive, gLink.chanList.radar, gLink.chanList.left24, gLink.chanList.left5);
  if (gLink.reg.seen)
    publishRegDomain(owner, 6);
  else
    note("level 6: the regulatory domain: the firmware sent no regulatory event%s",
         (gArgs.l6pre & kPreChanList) ? " (the channel list is this driver's own)" : "");
  if (countryValid(gLink.countryAsked)) {
    const uint64_t took =
        gLink.countrySentAt && gLink.countryDoneAt > gLink.countrySentAt ? gLink.countryDoneAt - gLink.countrySentAt : 0;
    const bool kept = gLink.countryResult == kCountryRefused || gLink.countryResult == kCountryTimeout;
    note("level 6: the country: %s asked (piano-wifi-country): %s%s (%llu ms, status %u; %u regulatory event(s), %u refusing); "
         "the radio's domain is %s",
         gLink.countryAsked, linkCountryResultName(gLink.countryResult), kept ? ": the firmware keeps its domain" : "",
         (unsigned long long)took, gLink.countryStatus, gLink.regEvents, gLink.regRefused,
         gLink.reg.seen ? gLink.reg.alpha2 : "none");
  }
  if (gArgs.l6pre & (kPreStockPreScan | kPreStockFstFisa | kPreStockDualMacCfg | kPreStockPostHttParams |
                     kPreStockHtt56Msi | kPreStockDpMmio))
    note("level 6: stock init: preWmi=%u postWmi=%u httExtra=%u htt56Msi=%u htt25=%u macConfig=%u dpStockMmio=%u",
         gLink.stockPdevSent, gLink.stockPostHttSent, gLink.stockHttSent,
         unsigned((gArgs.l6pre & kPreStockHtt56Msi) != 0), unsigned(gLink.httVdev25Sent),
         unsigned(gLink.macConfigSent), unsigned((gArgs.l6pre & kPreStockDpMmio) != 0));
  if (gLink.unknownEvents) {
    char ids[120] = {};
    uint32_t at = 0;
    for (uint32_t i = 0; i < gLink.unknownEvents && i < 8 && at + 12 < sizeof ids; ++i)
      at += uint32_t(snprintf(ids + at, sizeof ids - at, "%s%#x", i ? ", " : "", gLink.unknownEvent[i]));
    note("level 6: %u event(s) this level knows nothing about: %s", gLink.unknownEvents, ids);
  }
  // P23: what each scan round saw (the first without the receive buffers, the second with them), the radio's own counters,
  // the data interface and the rings, and every event identifier with its count.
  if (gLink.httVersionSent)
    note("level 6: HTT version request %u bytes, TCL metadata v2 option %u", gLink.options.requestTclV2 ? 8u : 4u,
         unsigned(gLink.options.requestTclV2));
  if (gLink.options.rxHashMode != WmiRxHashMode::Off || gLink.rxHashSent)
    note("level 6: WMI RX hash mode %u (%s), pdev %u, sent %u", uint32_t(gLink.options.rxHashMode),
         wmiRxHashModeName(gLink.options.rxHashMode), gLink.options.rxHashPdevId, unsigned(gLink.rxHashSent));
  if (gLink.options.rxSelection != HttRxSelMode::Off || gLink.rxSelSent || gLink.monRxSelSent)
    note("level 6: HTT RX selection mode %u (%s), sent %u of %u (mon %u of %u), DP RX layout %u (pkt offset %u)",
         uint32_t(gLink.options.rxSelection), httRxSelModeName(gLink.options.rxSelection), gLink.rxSelSent,
         gLink.options.httRadios(), gLink.monRxSelSent, gLink.options.monRxSelTarget(), uint32_t(gDp.rxLayout),
         rxPacketOffset(gDp.rxLayout));
  if (gHttPlanned && (gHtt.ppduFormats || gHtt.ppduShort))
    note("level 6: HTT PPDU formats %u short %u valid %u last valid link bits/offset %d/%d",
         gHtt.ppduFormats, gHtt.ppduShort, gHtt.ppduValid, gHtt.ppduValid ? int(gHtt.ppduLinkBits) : -1,
         gHtt.ppduValid ? int(gHtt.ppduLinkOffset) : -1);
  if (gArgs.l6pre & kPreRxRings)
    note("level 6: the data interface: %s, version %s%u.%u, %u message(s) out, %u in (types %#x %#x %#x %#x), %u peer map(s); "
         "rings announced %u of %u; refill: %u buffer(s) given, the firmware's tail at %u; status buffers given back %u; error "
         "entries %u; radio buffer rings filled to %u and %u",
         gLink.httRefused ? "refused" : gLink.httEndpoint > 0 ? "connected" : "not connected",
         gHtt.versionSeen ? "" : "not answered, ", gHtt.versionMajor, gHtt.versionMinor, gLink.httMessages, gHtt.t2hMessages,
         gHtt.t2hTypes[0], gHtt.t2hTypes[1], gHtt.t2hTypes[2], gHtt.t2hTypes[3], gHtt.peerMaps, gHtt.announced,
         gLink.options.srngCount(),
         gHtt.refillPosted, gHtt.refillTaken, gHtt.statusRecycled, gHtt.errorsSeen, gHtt.macBufFilled[0],
         gHtt.macBufFilled[1]);
  for (uint32_t r = 0; r < 2; ++r) {
    const ScanRound &round = gLink.rounds[r];
    if (!round.ran) continue;
    note("level 6: scan round %u (%s): %s, %u scan event(s), %u channel visit(s), %u management frame(s), %u network(s) new "
         "in this round",
         r + 1, (r || gHtt.announced) ? "with the receive buffers" : "before the receive buffers",
         round.completed ? wmiScanReasonName(round.reason) : round.started ? "it did not report an end" : "it did not start",
         round.scanEvents, round.channels, round.mgmtFrames, round.networks);
    // The channel visits: frequency, noise floor, and the busy and receiving shares of the visit's cycles (a radio that hears
    // the air has busy and receiving cycles even when it keeps no frame).
    for (uint32_t i = 0; i < round.visits; i += 6) {
      char line[260] = {};
      uint32_t at = 0;
      for (uint32_t k = i; k < round.visits && k < i + 6 && at + 40 < sizeof line; ++k) {
        const ChanVisit &v = round.visit[k];
        const uint32_t busy = v.cycles ? uint32_t(uint64_t(v.busy) * 100 / v.cycles) : 0;
        const uint32_t rx = v.cycles ? uint32_t(uint64_t(v.rxFrames) * 100 / v.cycles) : 0;
        at += uint32_t(snprintf(line + at, sizeof line - at, "%s%u: nf %d busy %u%% rx %u%%", k > i ? "; " : "", v.freq,
                                int(v.noiseFloor), busy, rx));
      }
      note("level 6: round %u visits: %s", r + 1, line);
    }
    if (round.stats.seen)
      note("level 6: round %u radio: nf %d, cycles %u (busy %u, receiving %u, transmitting %u), PHY errors %u; received: "
           "statuses %u, MPDUs to the host %u and to the firmware %u (MSDUs %u and %u), MPDU errors %u, PHY errors %u (%u "
           "dropped)",
           r + 1, int(round.stats.noiseFloor), round.stats.cycles, round.stats.busyCycles, round.stats.rxCycles,
           round.stats.txCycles, round.stats.phyErrCount, round.stats.statusRcvd, round.stats.httMpdus, round.stats.locMpdus,
           round.stats.httMsdus, round.stats.locMsdus, round.stats.mpduErrs, round.stats.phyErrs, round.stats.phyErrDrop);
    else if (gArgs.l6pre & kPreDiag)
      note("level 6: round %u radio: the statistics were not answered", r + 1);
  }
  for (uint32_t i = 0; i < gLink.eventKinds; i += 8) {
    char line[200] = {};
    uint32_t at = 0;
    for (uint32_t k = i; k < gLink.eventKinds && k < i + 8 && at + 20 < sizeof line; ++k)
      at += uint32_t(snprintf(line + at, sizeof line - at, "%s%#x x%u", k > i ? ", " : "", gLink.eventCount[k].id,
                              gLink.eventCount[k].count));
    note("level 6: events by identifier: %s%s", line, gLink.eventKindsDropped && i + 8 >= gLink.eventKinds ? " (and more)" : "");
  }
  note("level 6: the scan: %u channel(s) asked for, started %u, %u scan event(s), %u channel visit(s), %s%s",
       options.batchScan ? gLink.batchRequested : gLink.request.channelCount,
       gLink.scanStarted ? 1u : 0u, gLink.scanEventsSeen, gLink.scanChannels,
       gLink.scanCompleted ? wmiScanReasonName(gLink.scanReason) : "it did not report an end",
       gLink.scanTimedOut ? " (after this driver stopped waiting for it)" : "");
  note("level 6: timeline: scan sent at %llu ms, stop sent at %llu ms (0 = never), last WMI event at %llu ms, last credit "
       "report at %llu ms, WMI credits left %d, visits %u (starts %u)",
       (unsigned long long)gLink.scanSentAt, (unsigned long long)gLink.stopSentAt,
       (unsigned long long)gLink.lastWmiEventAt, (unsigned long long)gLink.lastCreditAt,
       gLink.endpoint > 0 ? int(gLink.htc.ep[gLink.endpoint].credits) : -1, gLink.rounds[0].visits + gLink.rounds[1].visits,
       gLink.rounds[0].visitStarts + gLink.rounds[1].visitStarts);
  for (uint32_t i = 0; i < gLink.scanLogCount; ++i)
    note("level 6: scan event %u: +%u ms type %#x reason %u freq %u", i, gLink.scanLog[i].atMs, gLink.scanLog[i].type,
         gLink.scanLog[i].reason, gLink.scanLog[i].freq);
  if (options.compareChannels)
    note("level 6: compare mode %u dwell %u ms RX by frequency 2412=%u 2437=%u 2462=%u other=%u", options.compareChannels,
         gLink.request.dwellPassiveMs, gLink.compareRx[0], gLink.compareRx[1], gLink.compareRx[2], gLink.compareRx[3]);
  if (gLink.scan.ignored)
    note("level 6: last ignored management frame: FC %#x bytes %u freq %u", gLink.ignoredFc, gLink.ignoredBytes, gLink.ignoredFreq);
  for (uint32_t i = 0; i < gLink.batchCount; ++i) {
    const ScanBatch &b = gLink.batches[i];
    note("level 6: scan batch %u/%u id %#x freq %u/%u/%u MHz sent %lld ms visits %u completed %u duration %u ms BSS total %u %s",
         i + 1, gLink.batchCount, b.id, b.freq[0], b.freq[1], b.freq[2],
         b.sentAt ? (long long)(b.sentAt - gLink.scanSentAt) : -1LL, b.visits, b.completed ? 1u : 0u, b.elapsedMs, b.networks,
         b.active ? "active" : "passive");
    if (b.sentAt && b.count == 1)
      note("level 6: channel RX %u MHz: mgmt %u malformed %u ignored %u bad %u beacons %u probes %u other-freq %u",
           b.freq[0], b.mgmt, b.malformed, b.ignored, b.bad, b.beacons, b.probes, b.otherFreq);
  }
  if (options.shortScan)
    for (uint32_t i = 0; i < gLink.request.channelCount; ++i)
      note("level 6: short scan request %u: %u MHz", i, gLink.request.channels[i]);
  for (uint32_t i = gLink.diagCount > kScanDiagMax ? gLink.diagCount - kScanDiagMax : 0; i < gLink.diagCount; ++i) {
    const ScanDiag &d = gLink.diag[i % kScanDiagMax];
    note("level 6: scan diag %u: +%u ms visits %u bytes %u TLV %#x len %u header %08x %08x",
         i, d.atMs, d.visits, d.bytes, d.tag, d.length, d.first, d.second);
  }
  for (uint32_t i = 0; i < gLink.ringSnaps; ++i) {
    const RingSnap &s = gLink.ringSnap[i];
    note("level 6: ring snap %u: +%u ms refill tail %u, mac heads %u/%u, err heads %u/%u, status tails %u/%u, events %u, scan "
         "events %u, WMI credits %d, BHI dbg2/3 %08x/%08x", i, s.atMs, s.refillTail, s.mac0, s.mac1, s.errHead, s.errHead1,
         s.stat0, s.stat1, s.events, s.scanEvents, s.wmiCredits, s.bhiDbg2, s.bhiDbg3);
  }
  if (!gPass.fast) publishScan(owner, gLink.scan, gArgs.bssid != 0);   // a fast pass keeps the last scan's list
  note("WMI MAC config: advertised=%u submitted=%u scan=%#x default-fw=%#x",
       gLink.macConfigSeen, gLink.macConfigSent, gLink.concurrentScanConfig, gLink.firmwareModeConfig);
  note("level 6: %u commands, %u events (%u extended capability), %u management frames (%u refused by the firmware's own "
       "checks, %u unreadable), %u unexpected messages, %u messages dropped, %u credit waits; the copy engine: %u out "
       "(%u bytes), %u in (%u bytes), %u completions, %u refused claims, %u dropped",
       gLink.commands, gLink.events, gLink.extEvents, gLink.mgmtFrames, gLink.scan.badFrames, gLink.scan.ignored,
       gLink.unexpected, gLink.badMessages, gLink.creditWaits, gCe.sent, gCe.bytesOut, gCe.received, gCe.bytesIn,
       gCe.completions, gCe.refused, gCe.dropped);
  const bool handOff = gLink.step == kLinkHandOff;
  const bool done = gLink.step == kLinkDone || handOff;
  note("level 6: %s after %llu ms (step %d: %s%s%s)", done ? "the scan is done" : "stopped",
       (unsigned long long)(nowMs() - started), done ? gLink.step : gLink.failedStep,
       linkStepName(done ? gLink.step : gLink.failedStep), done ? "" : ", ", done ? "" : linkErrorName(gLink.error));
  if (done && !gChipDead) {
    dumpRxdmaSnap("after-scan");
    if (gArgs.rxdmaDiag & 1u) {
      dumpRxdmaStage("after-scan", gLink.step);
      dumpRxdmaCtl88("after-scan");
    }
    if (gArgs.q6peek) dumpQ6Peek("after-scan");
    if (gArgs.fwlog & 2u) dumpFwlog("after-scan");
  }
  // Level 7 keeps the device and the rings: its own teardown comes after the join (level7()).
  if (!handOff) {
    linkTeardown();
    gLinkRunning = false;
  }
  char state[200];
  snprintf(state, sizeof state, "step %d %s%s%s; %u network(s), endpoint %d, %u credits", done ? gLink.step : gLink.failedStep,
           linkStepName(done ? gLink.step : gLink.failedStep), done ? "" : ": ", done ? "" : linkErrorName(gLink.error),
           gLink.scan.count, gLink.endpoint, gLink.htc.credits);
  owner->setProperty("piano-wifi-level6", state);
  if (!done) {
    if (gChipDead) {
      if ((gArgs.rxdmaDiag & 1u) && !mhiHealth(gMhiIo, gBoot.bhi).gone) {
        dumpRxdmaStage("l6-chipdead", gLink.step);
        dumpRxdmaCtl88("l6-chipdead");
      }
      crashReport("level 6");
    } else {
      dumpL6FailureState();
      forceRddmAndReport("level 6");
    }
    msiIrqDisarm("level 6 failure");
    safeOff(gHw, power, opt);
    return -2;
  }
  return 0;
}

// The power contract (package/include/Sm8750PowerContract.h): on a suspend the radio stops. The ladder's own thread owns the
// hardware, so the hook asks it to stop and waits for it (bounded); then the scan and the virtual device are gone, the rings
// are disabled, and WLAN_EN goes low with PERST# asserted. Nothing is brought back on the wake.
PowerState gPowerStorage;       // the rails and pins as level 2 left them: what safeOff needs, from any thread
volatile uint32_t gSleeps, gWakes;   // system sleeps and wakes seen with the radio kept on (level 8)
PowerState *gPowerState;
Options gPowerOptions;
volatile uint32_t gRadioStopped;
volatile uint32_t gLadderActive;
bool gStopLeftToLadder;   // stopRadio found the ladder's thread still at work and left the power-down to it (review F4)
IOLock *gParkLock;
WifiParkGate gParkGate;

struct XnuParkOps {
  void lock() { IOLockLock(gParkLock); }
  void unlock() { IOLockUnlock(gParkLock); }
  void wakeAll() { IOLockWakeup(gParkLock, &gParkGate, false); }
  void sleepForever() { IOLockSleep(gParkLock, &gParkGate, THREAD_UNINT); }
  void sleepMs(uint64_t ms) {
    if (!ms) return;
    const uint32_t clamped = ms > UINT32_MAX ? UINT32_MAX : uint32_t(ms);
    uint64_t deadline = 0;
    clock_interval_to_deadline(clamped, kMillisecondScale, &deadline);
    IOLockSleepDeadline(gParkLock, &gParkGate, deadline, THREAD_UNINT);
  }
};

void parkSignal()
{
  if (!gParkLock) return;
  XnuParkOps ops;
  gParkGate.signal(ops);
}

void parkWait(uint32_t seenEpoch, bool hasDeadline, uint64_t waitMs)
{
  if (!gParkLock) return;
  XnuParkOps ops;
  gParkGate.wait(ops, seenEpoch, hasDeadline, waitMs);
}

// Event-driven acknowledgement gate (piano-wifi-park-event=1 default; =0 restores IOSleep(10)) for
// stopRadio(), parkRadio(), and piano_wifi_user_control(PIANO_WIFI_USER_OFF).
// Shares gParkLock with gParkGate while keeping a separate generation counter so
// ack wakes never collide with restartWait() lifecycle waits.
WifiParkGate gParkAckGate;

struct XnuParkAckOps {
  void lock() { IOLockLock(gParkLock); }
  void unlock() { IOLockUnlock(gParkLock); }
  void wakeAll() { IOLockWakeup(gParkLock, &gParkAckGate, false); }
  void sleepForever() { IOLockSleep(gParkLock, &gParkAckGate, THREAD_UNINT); }
  void sleepMs(uint64_t ms) {
    if (!ms) return;
    const uint32_t clamped = ms > UINT32_MAX ? UINT32_MAX : uint32_t(ms);
    uint64_t deadline = 0;
    clock_interval_to_deadline(clamped, kMillisecondScale, &deadline);
    IOLockSleepDeadline(gParkLock, &gParkAckGate, deadline, THREAD_UNINT);
  }
};

void parkAckSignal()
{
  if (!gArgs.parkEvent || !gParkLock) return;
  XnuParkAckOps ops;
  gParkAckGate.signal(ops);
}

void parkAckWait(uint32_t seenEpoch, uint64_t waitMs)
{
  if (!gArgs.parkEvent || !gParkLock) return;
  XnuParkAckOps ops;
  gParkAckGate.wait(ops, seenEpoch, true, waitMs);
}

void profileClear();

void unregisterIrqStatsSysctl();

void stopRadio(const char *why)
{
  if (gArgs.level < 2) return;
  uint32_t expected = 0;
  if (!__atomic_compare_exchange_n(&gRadioStopped, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
  profileClear();   // the join profile does not outlive the radio
  gStopWhy = why;
  __atomic_store_n(&gStopRequested, 1u, __ATOMIC_RELEASE);
  parkSignal();
  parkAckSignal();
  const uint64_t deadline = nowMs() + 2500;   // level 7's fast teardown (each answer 300 ms) fits in it
  for (;;) {
    const uint32_t ackEp = (gArgs.parkEvent && gParkLock) ? gParkAckGate.epoch() : 0;
    const bool done = !__atomic_load_n(&gLadderActive, __ATOMIC_ACQUIRE);
    const ParkAckPlan plan = planParkAckWait(done, nowMs(), deadline);
    if (plan.mode != ParkAckMode::WaitTimed) break;
    if (gArgs.parkEvent && gParkLock) parkAckWait(ackEp, plan.waitMs);
    else IOSleep(10);
  }
  const bool ladderActive = __atomic_load_n(&gLadderActive, __ATOMIC_ACQUIRE) != 0;
  note("%s: stopping the radio (the ladder's thread %s)", why, ladderActive ? "did not finish in 2.5 s" : "is done");
  if (ladderActive) {
    // review F4: the ladder's thread still owns the hardware (a teardown that does not end): powering it down from here would
    // put WLAN_EN low and PERST# under its register writes. It powers the radio down itself once it is out (chipDown).
    note("%s: the radio is left to the ladder's thread, which powers it down when its teardown ends", why);
    __atomic_store_n(&gStopLeftToLadder, true, __ATOMIC_SEQ_CST);
    return;
  }
  msiIrqDisarm("stopRadio");
  if (gLink.ce) linkTeardown();
  if (gPowerState && gWin[kWinTlmm].va) {
    if (gArgs.l2Sleep) {
      unsigned left = 0;
      const PcieSleepState pcieDown = pcieSuspendNow(*gPowerState, gPowerOptions, [&left] { left = wcnPutOwners(); }).down;
      note("%s: (l2-sleep=1) WLAN_EN is low and PERST# asserted; PCIe0 down %u (gdsc %08x/%08x clkref %08x); "
           "the rails are given back (owners left %#x) and the Wi-Fi path stays off until the next boot",
           why, pcieDown.ok(), pcieDown.gdscAfter, pcieDown.phyGdscAfter, pcieDown.clkrefAfter, left);
    } else {
      aspmRestoreNow("stopRadio");
      safeOff(gHw, *gPowerState, gPowerOptions);
      nocVote(false);   // PERST# is asserted: nothing crosses the PCIe NoC any more
      const PcieSleepState pcieDown = pcieDownNow();
      // The chip is given up for good, so the rails are given back: Bluetooth keeps them up if it is running, and with
      // piano-wifi-release=1 the last owner withdraws the enables this driver added.
      const unsigned left = wcnPutOwners();
      note("%s: WLAN_EN is low and PERST# asserted; PCIe0 down %u (gdsc %08x/%08x clkref %08x); the rails are given back "
           "(owners left %#x) and the Wi-Fi path stays off until the next boot",
           why, pcieDown.ok(), pcieDown.gdscAfter, pcieDown.phyGdscAfter, pcieDown.clkrefAfter, left);
    }
  }
  unregisterIrqStatsSysctl();
}

// A system sleep with piano-wifi-sleepoff=2: the ladder's thread is asked to stop (every level's waits end, level 7 tears its
// join down with 300 ms per answer), powers the radio down and parks; this waits for that (3.5 s at most, inside the power
// hook's 4 s); should it not come, the radio is left to the ladder (which parks it when it runs again: nothing is written under
// its register writes). The join profile is kept: the wake's restart joins again from it.
volatile uint32_t gParked;
// The number of the last system sleep the ladder parked the radio for: it only ever grows, so the hook below cannot miss it the
// way it could miss gParked's short 1 (review of 2026-11-14, F1: a park and a wake in the same turn of the ladder's loop).
volatile uint32_t gParkedFor;
void parkRadio()
{
  const uint32_t sleep = __atomic_load_n(&gSleeps, __ATOMIC_SEQ_CST);
  gStopWhy = "suspend";
  __atomic_store_n(&gStopRequested, 1u, __ATOMIC_SEQ_CST);
  parkSignal();
  const uint64_t started = nowMs(), deadline = started + 3500;
  ParkAckStop stop = ParkAckStop::None;
  for (;;) {
    const uint32_t ackEp = (gArgs.parkEvent && gParkLock) ? gParkAckGate.epoch() : 0;
    const bool parkedOk = __atomic_load_n(&gParkedFor, __ATOMIC_SEQ_CST) >= sleep;
    const bool wokeEarly = __atomic_load_n(&gWakes, __ATOMIC_SEQ_CST) >= sleep;
    const bool radioStopped = __atomic_load_n(&gRadioStopped, __ATOMIC_ACQUIRE) != 0;
    const bool ladderActive = __atomic_load_n(&gLadderActive, __ATOMIC_ACQUIRE) != 0;
    const ParkAckOutcome outcome = planParkAckRace(parkedOk, wokeEarly, radioStopped, ladderActive, nowMs(), deadline);
    if (outcome.mode != ParkAckMode::WaitTimed) {
      stop = outcome.stop;
      break;
    }
    if (gArgs.parkEvent && gParkLock) parkAckWait(ackEp, outcome.waitMs);
    else IOSleep(10);
  }
  if (__atomic_load_n(&gParkedFor, __ATOMIC_SEQ_CST) >= sleep) {
    IOLog("PianoWifi: power: the radio is parked for system sleep %u (%llu ms after the sleep's stop)\n", sleep,
          (unsigned long long)(nowMs() - started));
    return;
  }
  // the wake of this sleep has come already (its pass may be running): nothing of the hardware is touched from here
  if (__atomic_load_n(&gWakes, __ATOMIC_SEQ_CST) >= sleep) {
    IOLog("PianoWifi: power: system sleep %u has woken before the ladder parked: nothing done here\n", sleep);
    return;
  }
  if (stop == ParkAckStop::RadioStopped || stop == ParkAckStop::LadderInactive) {
    IOLog("PianoWifi: power: radio stopped or ladder inactive before parking for sleep %u: nothing done here\n", sleep);
    return;
  }
  // review of today's merges, #3 (F4's rule for stopRadio, here too): the ladder's thread still owns the hardware, and powering
  // it down from this thread would put WLAN_EN low and PERST# under its register writes. It parks the radio itself when it
  // runs again (after this sleep, if the sleep freezes it first: the radio then stays powered through that sleep).
  IOLog("PianoWifi: power: the ladder's thread did not park the radio within 3.5 s: it is left to it (nothing done from "
        "here)\n");
}

// ------------------------------------------------------------------------------- level 7's join profile (docs §13.2)
// machdep.piano_wifi_join: written once by root (the LaunchDaemon com.unixnu.piano-wifi-join, from the root-only file
// /private/var/db/piano-wifi/profile) with a struct piano_wifi_profile; read by anyone as a status line of lengths only. No byte
// of the name, the addresses or the passphrase is ever logged or returned; the profile is wiped when the radio stops.
piano_wifi_profile gProfile;
uint32_t gProfileGeneration;   // under gProfileLock
bool gProfileSet;
piano_wifi_profile_stamp gProfileStamp;   // the file's at the last read (profileFileCheck)
bool gProfileStampValid, gProfileFromFile, gProfileFromMenu, gProfileReadOnce;
WifiJoinRequest gJoinRequest;  // under gProfileLock
FastRejoinCache gFastRejoinCache;  // under gProfileLock
uint32_t gRestarts;            // written by the ladder, sampled atomically for the join receipt

WifiJoinRequest joinRequest()
{
  if (!gProfileLock) return {};
  IOLockLock(gProfileLock);
  const auto request = gJoinRequest;
  IOLockUnlock(gProfileLock);
  return request;
}

void fastRejoinClear()
{
  if (!gProfileLock) {
    fastRejoinCacheClear(gFastRejoinCache);
    return;
  }
  IOLockLock(gProfileLock);
  fastRejoinCacheClear(gFastRejoinCache);
  IOLockUnlock(gProfileLock);
}

void fastRejoinSave(const uint8_t *ssid, uint8_t ssidLen, const uint8_t *bssid, uint32_t channelMhz, uint8_t security)
{
  if (!gProfileLock) return;
  IOLockLock(gProfileLock);
  fastRejoinCacheSave(gFastRejoinCache, ssid, ssidLen, bssid, channelMhz, security);
  IOLockUnlock(gProfileLock);
}

FastRejoinCache fastRejoinSnapshot()
{
  FastRejoinCache copy;
  if (!gProfileLock) return copy;
  IOLockLock(gProfileLock);
  copy = gFastRejoinCache;
  IOLockUnlock(gProfileLock);
  return copy;
}

void profileClear()
{
  if (!gProfileLock) return;
  IOLockLock(gProfileLock);
  piano_wifi_profile_wipe(&gProfile);
  fastRejoinCacheClear(gFastRejoinCache);
  gProfileSet = false;
  gProfileFromMenu = false;
  if (gJoinRequest.nativeOwner) gJoinRequest.cancel();
  IOLockUnlock(gProfileLock);
  parkSignal();
}

int sysctlJoin(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  char line[200];
  IOLockLock(gProfileLock);
  if (gProfileSet)
    snprintf(line, sizeof line, "set (generation %u): a network name of %u byte(s), %s%s, the access point %s, the station's "
             "address %s, source %s", gProfileGeneration, unsigned(gProfile.ssid_len), piano_wifi_security_name(gProfile.security),
             gProfile.psk_len ? " with a passphrase" : "", (gProfile.flags & PianoWifiProfileBssid) ? "given" : "not given",
             (gProfile.flags & PianoWifiProfileMac) ? "given" : "not given",
             gProfileFromMenu ? "apple-set20" : gProfileFromFile ? "file" : "sysctl");
  else
    snprintf(line, sizeof line, "not set");
  IOLockUnlock(gProfileLock);
  int err = SYSCTL_OUT(req, line, strlen(line) + 1);
  if (err || !req->newptr) return err;
  if (req->newlen != sizeof(piano_wifi_profile)) return EINVAL;
  piano_wifi_profile incoming;
  err = SYSCTL_IN(req, &incoming, sizeof incoming);
  if (err) {
    piano_wifi_profile_wipe(&incoming);
    return err;
  }
  const char *problem = piano_wifi_profile_problem(&incoming, sizeof incoming);
  if (problem) {
    piano_wifi_profile_wipe(&incoming);
    note("join profile refused: %s (nothing of it kept)", problem);
    return EINVAL;
  }
  IOLockLock(gProfileLock);
  if (gJoinRequest.nativeOwner) {
    IOLockUnlock(gProfileLock);
    piano_wifi_profile_wipe(&incoming);
    return EBUSY;
  }
  gProfile = incoming;
  if (!fastRejoinCacheMatchesProfile(gFastRejoinCache, incoming.ssid, incoming.ssid_len, incoming.security,
                                     incoming.bssid, (incoming.flags & PianoWifiProfileBssid) != 0))
    fastRejoinCacheClear(gFastRejoinCache);
  gProfileSet = true;
  gProfileFromFile = false;
  gProfileFromMenu = false;   // the sysctl's profile is replaced by a file only when the file changes
  const uint32_t generation = ++gProfileGeneration;
  IOLockUnlock(gProfileLock);
  // (review of ee9980a, #2) a file already read would otherwise not be looked at again until its stamp changes, and this
  // profile would stand against the supplicant's key from the file: the next look reads the file whatever its stamp
  IOLockLock(gProfileLock);
  gProfileStampValid = false;
  IOLockUnlock(gProfileLock);
  if (gArgs.l7file)
    note("join profile set through the sysctl: when the root-only file exists, it is read at the next look and, if it "
         "differs, replaces this one (the file is the profile's source: the supplicant derives the key from it)");
  note("join profile set (generation %u): a network name of %u byte(s), %s%s, the access point %s, the station's address %s "
       "(none of it is logged)",
       generation, unsigned(incoming.ssid_len), piano_wifi_security_name(incoming.security),
       incoming.psk_len ? " with a passphrase" : "", (incoming.flags & PianoWifiProfileBssid) ? "given" : "not given",
       (incoming.flags & PianoWifiProfileMac) ? "given" : "not given");
  piano_wifi_profile_wipe(&incoming);
  return 0;
}

// Filled in at run time rather than by SYSCTL_OID's static initializer: its parent and handler are signed pointers on arm64e
// (the same pattern as Sm8750Policy's).
struct sysctl_oid gOidJoin;
struct sysctl_oid gOidCurrentJoin, gOidDatapath;
int sysctlDatapath(struct sysctl_oid *, void *, int, struct sysctl_req *);
int sysctlCurrentJoin(struct sysctl_oid *, void *, int, struct sysctl_req *);

extern volatile uint32_t gPsWanted;   // (level 8's, below)
extern volatile uint32_t gPsIdleMsWanted;
extern volatile uint32_t gPsTxExitWanted;
extern volatile uint32_t gIdlePollMsWanted;
volatile uint32_t gPhyWanted, gPhyRejoinAsked;   // boot 10r: machdep.piano_wifi_phy (read at each join)
volatile uint32_t gRxbaWanted, gRxbaRejoinAsked; // boot 10s: machdep.piano_wifi_rxba (read at each request)
// machdep.piano_wifi_ps (boot 10q): the station's power save at run time, 0 off or 1 on; read by anyone, written by root. The
// ladder's thread tells the firmware at its next turn while the port is open (psTurn), and logs the change.
int sysctlPs(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gPsWanted, __ATOMIC_ACQUIRE));
  int err = SYSCTL_OUT(req, &value, sizeof value);
  if (err || !req->newptr) return err;
  int incoming = 0;
  if (req->newlen != sizeof incoming) return EINVAL;
  err = SYSCTL_IN(req, &incoming, sizeof incoming);
  if (err) return err;
  if (incoming != 0 && incoming != 1) return EINVAL;
  __atomic_store_n(&gPsWanted, uint32_t(incoming), __ATOMIC_RELEASE);
  IOLog("PianoWifi: machdep.piano_wifi_ps=%d: power save %s at the ladder's next turn while the port is open\n", incoming,
        incoming ? "on" : "off");
  return 0;
}
int sysctlPsIdleMs(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gPsIdleMsWanted, __ATOMIC_ACQUIRE));
  int err = SYSCTL_OUT(req, &value, sizeof value);
  if (err || !req->newptr) return err;
  int incoming = 0;
  if (req->newlen != sizeof incoming) return EINVAL;
  err = SYSCTL_IN(req, &incoming, sizeof incoming);
  if (err) return err;
  if (incoming < 1 || incoming > int(kStaPsIdleMaxMs)) return EINVAL;
  __atomic_store_n(&gPsIdleMsWanted, uint32_t(incoming), __ATOMIC_RELEASE);
  IOLog("PianoWifi: machdep.piano_wifi_ps_idle_ms=%d\n", incoming);
  return 0;
}
int sysctlPsTxExit(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gPsTxExitWanted, __ATOMIC_ACQUIRE));
  int err = SYSCTL_OUT(req, &value, sizeof value);
  if (err || !req->newptr) return err;
  int incoming = 0;
  if (req->newlen != sizeof incoming) return EINVAL;
  err = SYSCTL_IN(req, &incoming, sizeof incoming);
  if (err) return err;
  if (incoming != 0 && incoming != 1) return EINVAL;
  __atomic_store_n(&gPsTxExitWanted, uint32_t(incoming), __ATOMIC_RELEASE);
  IOLog("PianoWifi: machdep.piano_wifi_ps_txexit=%d\n", incoming);
  return 0;
}
int sysctlIdlePollMs(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gIdlePollMsWanted, __ATOMIC_ACQUIRE));
  int err = SYSCTL_OUT(req, &value, sizeof value);
  if (err || !req->newptr) return err;
  int incoming = 0;
  if (req->newlen != sizeof incoming) return EINVAL;
  err = SYSCTL_IN(req, &incoming, sizeof incoming);
  if (err) return err;
  if (incoming < int(kTxIdlePollMinMs) || incoming > int(kTxIdlePollMaxMs)) return EINVAL;
  __atomic_store_n(&gIdlePollMsWanted, uint32_t(incoming), __ATOMIC_RELEASE);
  IOLog("PianoWifi: machdep.piano_wifi_idle_poll_ms=%d\n", incoming);
  return 0;
}
struct sysctl_oid gOidPs, gOidPsIdleMs, gOidPsTxExit, gOidIdlePollMs;
struct sysctl_oid gOidIrqStats, gOidIrqDiag;
volatile uint32_t gIrqStatsRegistered;

uint32_t effectiveIrqWatchdogMs(bool irqActive, uint32_t msiMode, bool dpMsiEnabled, bool bgScanInFlight)
{
  const bool dpMsiActive = dpMsiWatchdogActive(irqActive, dpMsiEnabled);
  const bool mbiActive = (msiMode == kWifiMsiModeMbi);
  const uint32_t rawMaxIdleMs = __atomic_load_n(&gIdlePollMsWanted, __ATOMIC_ACQUIRE);
  const uint32_t irqIdleMs = msiIrqIdleWatchdogMs(dpMsiActive, bgScanInFlight, kTxIdlePollBgScanCapMs,
                                                  rawMaxIdleMs, kTxIdlePollMaxMs, mbiActive, gArgs.msiWatchdogMs);
  if (bgScanInFlight || !dpMsiActive || !mbiActive) return bgScanEffectiveIdlePollMs(bgScanInFlight, irqIdleMs);
  return irqIdleMs;
}

int sysctlIrqStats(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  const uint32_t enabled = gArgs.irq ? 1u : 0u;
  const uint32_t attached = __atomic_load_n(&gMsiIrqAttached, __ATOMIC_ACQUIRE);
  const uint32_t spi = __atomic_load_n(&gMsiActiveSpi, __ATOMIC_ACQUIRE);
  const uint32_t intid = __atomic_load_n(&gMsiActiveIntid, __ATOMIC_ACQUIRE);
  const uint32_t msiMode = __atomic_load_n(&gMsiActiveMode, __ATOMIC_ACQUIRE);
  const uint64_t irqs = __atomic_load_n(&gMsiIrqCount, __ATOMIC_ACQUIRE);
  const uint64_t empty = __atomic_load_n(&gMsiIrqEmpty, __ATOMIC_ACQUIRE);
  const uint32_t stormFallback = __atomic_load_n(&gMsiIrqStormFallback, __ATOMIC_ACQUIRE);
  const uint32_t vectors = __atomic_load_n(&gMsiIrqVectors, __ATOMIC_ACQUIRE);
  const uint32_t stock56Msi = (gArgs.l6pre & kPreStockHtt56Msi) ? 1u : 0u;
  const uint32_t dpMsi = ((gDpPtr && gDp.msiEnabled) || gCe.msiEnabled) ? 1u : 0u;
  const uint32_t msiRings = (gDpPtr ? gDp.msiRings : 0u) + gCe.msiRings;
  uint32_t wdtMs = __atomic_load_n(&gEffectiveIrqWatchdogMs, __ATOMIC_ACQUIRE);
  if (!wdtMs || !attached || stormFallback)
    wdtMs = effectiveIrqWatchdogMs(attached != 0u, msiMode, gDpPtr && gDp.msiEnabled, false);
  uint32_t htt56MsiRings = 0;
  if (gHttPtr && stock56Msi && gMsiSinkBus) {
    for (unsigned i = 0; i < kHttMaxRings; ++i) {
      const HttRing &r = gHtt.ring[i];
      if (r.announced && (r.htt == kHttRingRxdmaNonMonitorDest || r.htt == kHttRingTxMonDst ||
                          r.htt == kHttRingRxdmaMonitorStatus))
        ++htt56MsiRings;
    }
  }
  char line[288];
  snprintf(line, sizeof line,
           "enabled=%u attached=%u spi=%u intid=%u irqs=%llu empty=%llu storm_fallback=%u vectors=0x%08x "
           "htt56_msi=%u dp_msi=%u msi_rings=%u htt_srng_sent=%u htt56_msi_rings=%u msi_mode=%u wdt_ms=%u",
           enabled, attached, spi, intid, (unsigned long long)irqs, (unsigned long long)empty,
           stormFallback, vectors, stock56Msi, dpMsi, msiRings, gLink.srngSent, htt56MsiRings, msiMode, wdtMs);
  return SYSCTL_OUT(req, line, strlen(line) + 1);
}

int sysctlIrqDiag(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  WifiMsiDiagSnapshot s;
  s.msiMode = __atomic_load_n(&gMsiActiveMode, __ATOMIC_ACQUIRE);
  s.requestedMode = gArgs.msiMode;
  s.spi = __atomic_load_n(&gMsiActiveSpi, __ATOMIC_ACQUIRE);
  s.intid = __atomic_load_n(&gMsiActiveIntid, __ATOMIC_ACQUIRE);
  s.attached = __atomic_load_n(&gMsiIrqAttached, __ATOMIC_ACQUIRE);
  s.irqs = __atomic_load_n(&gMsiIrqCount, __ATOMIC_ACQUIRE);
  s.vectors = __atomic_load_n(&gMsiIrqVectors, __ATOMIC_ACQUIRE);
  s.mbiAttachedMask = __atomic_load_n(&gMbiSpiAttachedMask, __ATOMIC_ACQUIRE);
  if (gMsiDiagLock) IOLockLock(gMsiDiagLock);
  s.msiSinkBus = gMsiSinkBus;
  s.msiCap = gMsi.cap;
  s.msiCtl = gMsi.ctl;
  s.msiAddrHi = gMsi.addressHi;
  s.msiAddrLo = gMsi.addressLo;
  s.msiData = gMsi.data;
  s.epCommand = gMsi.command;
  if (gMsiSinkVa) {
    s.sinkValid = true;
    for (unsigned i = 0; i < 4; ++i)
      s.sinkWords[i] = *reinterpret_cast<volatile uint32_t *>(gMsiSinkVa + i * 4u);
  }
  const bool live = __atomic_load_n(&gMsiDiagLive, __ATOMIC_ACQUIRE) != 0u;
  const uintptr_t dbi = __atomic_load_n(&gMsiDbiVa, __ATOMIC_ACQUIRE);
  if (live && dbi) {
    s.dbiValid = true;
    s.dbiAddrLo = rd32(dbi + kDwMsiAddrLo);
    s.dbiAddrHi = rd32(dbi + kDwMsiAddrHi);
    s.dbiEnable0 = rd32(dbi + kDwMsiEnable0);
    s.dbiMask0 = rd32(dbi + kDwMsiMask0);
    s.dbiStatus0 = rd32(dbi + kDwMsiStatus0);
  }
  const uintptr_t epCfg = __atomic_load_n(&gMsiEpCfgVa, __ATOMIC_ACQUIRE);
  if (live && epCfg) {
    s.epValid = true;
    s.epCommand = rd32(epCfg + 0x04u);
    if (gMsi.cap >= 0x40u && gMsi.cap <= 0xf0u && !(gMsi.cap & 3u)) {
      const uint32_t head = rd32(epCfg + gMsi.cap);
      s.msiCtl = head >> 16;
      const bool is64 = (s.msiCtl & kMsiCtl64) != 0u;
      s.msiAddrLo = rd32(epCfg + gMsi.cap + 4u);
      s.msiAddrHi = is64 ? rd32(epCfg + gMsi.cap + 8u) : 0u;
      s.msiData = rd32(epCfg + gMsi.cap + (is64 ? 0xcu : 8u)) & 0xffffu;
    }
  }
  if (ensureGicdTyper(&s.gicdTyper)) s.gicdValid = true;
  if (gMsiDiagLock) IOLockUnlock(gMsiDiagLock);
  char line[512];
  const size_t len = formatMsiIrqDiag(line, sizeof line, s);
  return SYSCTL_OUT(req, line, len + 1);
}

// A raw Apple80211 power request does not identify user intent. Root can arm
// physical OFF explicitly; this is one-way for the rest of this boot.
int sysctlPowerExplicit(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  int value = gBootPower.isArmed() ? 1 : 0;
  int err = SYSCTL_OUT(req, &value, sizeof value);
  if (err || !req->newptr) return err;
  int incoming = 0;
  if (req->newlen != sizeof incoming) return EINVAL;
  err = SYSCTL_IN(req, &incoming, sizeof incoming);
  if (err) return err;
  if (incoming != 1) return EINVAL;
  gBootPower.arm();
  note("PianoWifiBootPowerGuardV1 explicit root arm: physical OFF enabled for this boot");
  return 0;
}
struct sysctl_oid gOidPowerExplicit;

// A root diagnostic asks the worker for one involuntary-loss simulation. It
// never changes user intent (unlike SET22), and never accesses WMI here.
volatile uint32_t gLinkDropRequested;
int sysctlLinkDrop(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gLinkDropRequested, __ATOMIC_ACQUIRE));
  int err = SYSCTL_OUT(req, &value, sizeof value);
  if (err || !req->newptr) return err;
  int incoming = 0;
  if (req->newlen != sizeof incoming) return EINVAL;
  err = SYSCTL_IN(req, &incoming, sizeof incoming);
  if (err) return err;
  if (incoming < 0 || incoming > int(kPhyHe)) return EINVAL;   // 2 (T-18): the loss handled as one not ours (a beacon miss)
  if (gArgs.level < 8 || !gArgs.rejoin) return ENOTSUP;
  if (incoming) {
    struct piano_wifi_assoc_snapshot snapshot = {};
    if (piano_wifi_assoc_snapshot(&snapshot) || !snapshot.authorized) return ENOTCONN;
    uint32_t empty = 0;
    if (!__atomic_compare_exchange_n(&gLinkDropRequested, &empty, uint32_t(incoming), false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return EBUSY;
  } else __atomic_store_n(&gLinkDropRequested, 0u, __ATOMIC_RELEASE);
  note("PianoWifiUsable2 link-loss probe %s%s", incoming ? "requested" : "cancelled",
       incoming == 2 ? " (PianoWifiLossSimV1: handled as an end not ours, the beacon-miss path)" : "");
  return 0;
}
struct sysctl_oid gOidLinkDrop;

// machdep.piano_wifi_phy (boot 10r): the most wanted PHY of a join (0 legacy, 1 HT, 2 VHT); a change makes the associated
// station leave and join again with it (level 7).
int sysctlPhy(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gPhyWanted, __ATOMIC_ACQUIRE));
  int err = SYSCTL_OUT(req, &value, sizeof value);
  if (err || !req->newptr) return err;
  int incoming = 0;
  if (req->newlen != sizeof incoming) return EINVAL;
  err = SYSCTL_IN(req, &incoming, sizeof incoming);
  if (err) return err;
  if (incoming < 0 || incoming > int(kPhyHe)) return EINVAL;
  const uint32_t before = __atomic_exchange_n(&gPhyWanted, uint32_t(incoming), __ATOMIC_ACQ_REL);
  if (before != uint32_t(incoming)) __atomic_store_n(&gPhyRejoinAsked, 1u, __ATOMIC_RELEASE);
  IOLog("PianoWifi: machdep.piano_wifi_phy=%d (%s)%s\n", incoming, phyKindName(uint32_t(incoming)),
        before != uint32_t(incoming) ? ": the station joins again with it" : ": as it was");
  return 0;
}
struct sysctl_oid gOidPhy;

// machdep.piano_wifi_rxba (boot 10s): what the access point's block-ack requests get (WifiBa.h BaMode: 0 nothing, 1 accepted,
// 2 declined, 3 accepted with A-MSDUs); a change makes the associated station leave and join again, so that the access point asks
// again under it.
int sysctlRxba(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gRxbaWanted, __ATOMIC_ACQUIRE));
  int err = SYSCTL_OUT(req, &value, sizeof value);
  if (err || !req->newptr) return err;
  int incoming = 0;
  if (req->newlen != sizeof incoming) return EINVAL;
  err = SYSCTL_IN(req, &incoming, sizeof incoming);
  if (err) return err;
  if (incoming < 0 || incoming > int(kBaModeAcceptAmsdu)) return EINVAL;
  const uint32_t before = __atomic_exchange_n(&gRxbaWanted, uint32_t(incoming), __ATOMIC_ACQ_REL);
  if (before != uint32_t(incoming)) __atomic_store_n(&gRxbaRejoinAsked, 1u, __ATOMIC_RELEASE);
  IOLog("PianoWifi: machdep.piano_wifi_rxba=%d (block-ack requests %s)%s\n", incoming, baModeName(uint32_t(incoming)),
        before != uint32_t(incoming) ? ": the station joins again with it" : ": as it was");
  return 0;
}
struct sysctl_oid gOidRxba;

// machdep.piano_wifi_apple80211 (boot 10r, read only): the kernel argument piano-wifi-apple80211 as the kexts read it (an
// argument of the ADT's tail is not in kern.bootargs: boot 10q), for the airportd kick's gate.
int sysctlApple80211(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  int value = int(gArgs.apple80211);
  return SYSCTL_OUT(req, &value, sizeof value);
}
struct sysctl_oid gOidApple80211;

int sysctlNativeBoot(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  int value = gArgs.nativeBoot ? 1 : 0;
  return SYSCTL_OUT(req, &value, sizeof value);
}
struct sysctl_oid gOidNativeBoot;

}  // namespace

// The Apple80211 front end lives in PianoWifiEthernet.cpp.  SET 20 is parsed there
// under its own lock and calls this narrow C boundary after releasing that lock; the
// profile is copied into the level-7 store and the caller wipes its temporary bytes.
extern "C" int piano_wifi_net_menu_join_profile(const struct piano_wifi_profile *incoming)
{
  if (!incoming || !gProfileLock) return ENODEV;
  const char *problem = piano_wifi_profile_problem(incoming, sizeof *incoming);
  if (problem) {
    note("menu join profile refused: %s (nothing of it kept)", problem);
    return EINVAL;
  }
  // Release an idle worker only while holding the profile lock: its
  // profileBeforeJoin/profileToSta must observe this generation, never the
  // retained old profile in the gap between enabling joins and publishing it.
  IOLockLock(gProfileLock);
  if (!gUserControl.join()) { IOLockUnlock(gProfileLock); return EPWROFF; }
  gProfile = *incoming;
  if (!fastRejoinCacheMatchesProfile(gFastRejoinCache, incoming->ssid, incoming->ssid_len, incoming->security,
                                     incoming->bssid, (incoming->flags & PianoWifiProfileBssid) != 0))
    fastRejoinCacheClear(gFastRejoinCache);
  gProfileSet = true;
  gProfileFromFile = false;
  gProfileFromMenu = true;
  const uint32_t generation = ++gProfileGeneration;
  gJoinRequest.accept(generation, nowMs(), __atomic_load_n(&gRestarts, __ATOMIC_ACQUIRE));
  IOLockUnlock(gProfileLock);
  parkSignal();
  note("PianoWifiBootJoinReceiptV1: SET20 accepted; PianoWifiSET20Generation=%u", generation);
  note("PianoWifiMenuJoinProfile: menu join profile set (generation %u): a network name of %u byte(s), %s%s, the access point %s (none of it is logged)",
       generation, unsigned(incoming->ssid_len), piano_wifi_security_name(incoming->security),
       incoming->psk_len ? " with a passphrase" : "", (incoming->flags & PianoWifiProfileBssid) ? "given" : "not given");
  return 0;
}

extern "C" int piano_wifi_user_control(uint32_t operation)
{
  if (gArgs.level < 8 || !gArgs.restart || !gProfileLock) return ENOTSUP;
  if (operation > PIANO_WIFI_USER_LEAVE) return EINVAL;
  IOLockLock(gProfileLock);
  uint32_t w;
  if (operation == PIANO_WIFI_USER_LEAVE) {
    w = gUserControl.disconnect();
    fastRejoinCacheClear(gFastRejoinCache);
    gJoinRequest.cancel();
  } else {
    const bool alreadyNative = gJoinRequest.nativeOwner;
    if (!gBootPower.setPower(gUserControl, operation == PIANO_WIFI_USER_ON)) {
      IOLockUnlock(gProfileLock);
      note("PianoWifiBootPowerGuardV1 unarmed OFF refused: owner stays ON, no physical stop");
      return EBUSY;
    }
    w = gUserControl.read();
    if (operation == PIANO_WIFI_USER_OFF) fastRejoinCacheClear(gFastRejoinCache);
    if (!alreadyNative || operation == PIANO_WIFI_USER_OFF) gJoinRequest.cancel();
  }
  IOLockUnlock(gProfileLock);
  parkSignal();
  note("PianoWifiPowerLifecycleV1 request %s serial %u: power %u, join %u, cycle %u",
       operation == PIANO_WIFI_USER_LEAVE ? "leave" : operation == PIANO_WIFI_USER_ON ? "on" : "off",
       WifiUserControl::serial(w), WifiUserControl::power(w) ? 1u : 0u, (w & WifiUserControl::kJoin) ? 1u : 0u,
       (w & WifiUserControl::kCycle) ? 1u : 0u);
  if (operation == PIANO_WIFI_USER_OFF) {
    const uint64_t deadline = nowMs() + 4000;
    for (;;) {
      const uint32_t ackEp = (gArgs.parkEvent && gParkLock) ? gParkAckGate.epoch() : 0;
      const bool confirmed = gUserControl.radioOffConfirmed(w);
      const bool radioStopped = __atomic_load_n(&gRadioStopped, __ATOMIC_ACQUIRE) != 0;
      const bool ladderActive = __atomic_load_n(&gLadderActive, __ATOMIC_ACQUIRE) != 0;
      const ParkAckOutcome outcome = planParkAckRace(confirmed, false, radioStopped, ladderActive, nowMs(), deadline);
      if (outcome.mode == ParkAckMode::Done) {
        if (outcome.stop == ParkAckStop::RadioStopped || outcome.stop == ParkAckStop::LadderInactive) {
          note("PianoWifiPowerLifecycleV1 OFF aborted serial %u: radio stopped or ladder inactive",
               WifiUserControl::serial(w));
          return ENXIO;
        }
        break;
      }
      if (outcome.mode == ParkAckMode::TimedOut) {
        note("PianoWifiPowerLifecycleV1 OFF unconfirmed serial %u: returning ETIMEDOUT", WifiUserControl::serial(w));
        return ETIMEDOUT;
      }
      if (gArgs.parkEvent && gParkLock) parkAckWait(ackEp, outcome.waitMs);
      else IOSleep(10);
    }
  }
  return 0;
}

SYSCTL_DECL(_machdep);

namespace {
void registerPhySysctls()
{
  __atomic_store_n(&gPhyWanted, gArgs.phy, __ATOMIC_RELEASE);
  gOidPhy.oid_parent = &sysctl__machdep_children;
  gOidPhy.oid_number = OID_AUTO;
  gOidPhy.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidPhy.oid_name = "piano_wifi_phy";
  gOidPhy.oid_handler = sysctlPhy;
  gOidPhy.oid_fmt = "I";
  gOidPhy.oid_descr = "PianoWifi's most wanted PHY: 0 legacy, 1 HT, 2 VHT (root writes; the station joins again)";
  gOidPhy.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gOidPhy);
  __atomic_store_n(&gRxbaWanted, gArgs.rxba, __ATOMIC_RELEASE);
  gOidRxba.oid_parent = &sysctl__machdep_children;
  gOidRxba.oid_number = OID_AUTO;
  gOidRxba.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidRxba.oid_name = "piano_wifi_rxba";
  gOidRxba.oid_handler = sysctlRxba;
  gOidRxba.oid_fmt = "I";
  gOidRxba.oid_descr = "PianoWifi's block-ack requests: 0 not answered, 1 accepted, 2 declined, 3 accepted with A-MSDUs (root writes)";
  gOidRxba.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gOidRxba);
  gOidApple80211.oid_parent = &sysctl__machdep_children;
  gOidApple80211.oid_number = OID_AUTO;
  gOidApple80211.oid_kind = int(CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidApple80211.oid_name = "piano_wifi_apple80211";
  gOidApple80211.oid_handler = sysctlApple80211;
  gOidApple80211.oid_fmt = "I";
  gOidApple80211.oid_descr = "the kernel argument piano-wifi-apple80211 as PianoWifi read it";
  gOidApple80211.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gOidApple80211);
  gOidNativeBoot.oid_parent = &sysctl__machdep_children;
  gOidNativeBoot.oid_number = OID_AUTO;
  gOidNativeBoot.oid_kind = int(CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidNativeBoot.oid_name = "piano_wifi_native_boot";
  gOidNativeBoot.oid_handler = sysctlNativeBoot;
  gOidNativeBoot.oid_fmt = "I";
  gOidNativeBoot.oid_descr = "airportd owns boot association and the native saved profile";
  gOidNativeBoot.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gOidNativeBoot);
  note("PianoWifiNativeBootV1 airportd_owner=%u profile_file=%u",
       gArgs.nativeBoot ? 1u : 0u, gArgs.l7file ? 1u : 0u);
}

void registerPsSysctl()
{
  gOidPowerExplicit.oid_parent = &sysctl__machdep_children;
  gOidPowerExplicit.oid_number = OID_AUTO;
  gOidPowerExplicit.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidPowerExplicit.oid_name = "piano_wifi_power_explicit";
  gOidPowerExplicit.oid_handler = sysctlPowerExplicit;
  gOidPowerExplicit.oid_fmt = "I";
  gOidPowerExplicit.oid_descr = "write 1 as root to allow physical Wi-Fi OFF explicitly (one-way per boot)";
  gOidPowerExplicit.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gOidPowerExplicit);
  gOidLinkDrop.oid_parent = &sysctl__machdep_children;
  gOidLinkDrop.oid_number = OID_AUTO;
  gOidLinkDrop.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidLinkDrop.oid_name = "piano_wifi_link_drop";
  gOidLinkDrop.oid_handler = sysctlLinkDrop;
  gOidLinkDrop.oid_fmt = "I";
  gOidLinkDrop.oid_descr = "root one-shot simulated link loss: 1 request, 0 cancel; worker consumes when authorized";
  gOidLinkDrop.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gOidLinkDrop);
  note("PianoWifiBootPowerGuardV1 piano-wifi-boot-on=%u: unarmed OFF %s; only explicit root arm enables physical OFF",
       gBootPower.enabled ? 1u : 0u, gBootPower.enabled ? "refused" : "unrestricted");
  __atomic_store_n(&gPsWanted, gArgs.ps, __ATOMIC_RELEASE);
  __atomic_store_n(&gPsIdleMsWanted, gArgs.psIdleMs, __ATOMIC_RELEASE);
  __atomic_store_n(&gPsTxExitWanted, gArgs.psTxExit, __ATOMIC_RELEASE);
  gOidDatapath.oid_parent = &sysctl__machdep_children;
  gOidDatapath.oid_number = OID_AUTO;
  gOidDatapath.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidDatapath.oid_name = "piano_wifi_datapath";
  gOidDatapath.oid_handler = sysctlDatapath;
  gOidDatapath.oid_fmt = "A";
  gOidDatapath.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gOidDatapath);
  gOidPs.oid_parent = &sysctl__machdep_children;
  gOidPs.oid_number = OID_AUTO;
  gOidPs.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidPs.oid_arg1 = nullptr;
  gOidPs.oid_arg2 = 0;
  gOidPs.oid_name = "piano_wifi_ps";
  gOidPs.oid_handler = sysctlPs;
  gOidPs.oid_fmt = "I";
  gOidPs.oid_descr = "PianoWifi's station power save: 0 off, 1 on (root writes; the change is logged)";
  gOidPs.oid_version = SYSCTL_OID_VERSION;
  gOidPs.oid_refcnt = 0;
  sysctl_register_oid(&gOidPs);
  gOidPsIdleMs.oid_parent = &sysctl__machdep_children;
  gOidPsIdleMs.oid_number = OID_AUTO;
  gOidPsIdleMs.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidPsIdleMs.oid_arg1 = nullptr;
  gOidPsIdleMs.oid_arg2 = 0;
  gOidPsIdleMs.oid_name = "piano_wifi_ps_idle_ms";
  gOidPsIdleMs.oid_handler = sysctlPsIdleMs;
  gOidPsIdleMs.oid_fmt = "I";
  gOidPsIdleMs.oid_descr = "PianoWifi's STA PS inactivity timeout in ms (1..10000; root writes)";
  gOidPsIdleMs.oid_version = SYSCTL_OID_VERSION;
  gOidPsIdleMs.oid_refcnt = 0;
  sysctl_register_oid(&gOidPsIdleMs);
  gOidPsTxExit.oid_parent = &sysctl__machdep_children;
  gOidPsTxExit.oid_number = OID_AUTO;
  gOidPsTxExit.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidPsTxExit.oid_arg1 = nullptr;
  gOidPsTxExit.oid_arg2 = 0;
  gOidPsTxExit.oid_name = "piano_wifi_ps_txexit";
  gOidPsTxExit.oid_handler = sysctlPsTxExit;
  gOidPsTxExit.oid_fmt = "I";
  gOidPsTxExit.oid_descr = "PianoWifi's STA PS host TX exit-PS: 0 firmware-managed, 1 explicit WMI exit on TX (root writes)";
  gOidPsTxExit.oid_version = SYSCTL_OID_VERSION;
  gOidPsTxExit.oid_refcnt = 0;
  sysctl_register_oid(&gOidPsTxExit);
  gOidIdlePollMs.oid_parent = &sysctl__machdep_children;
  gOidIdlePollMs.oid_number = OID_AUTO;
  gOidIdlePollMs.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidIdlePollMs.oid_arg1 = nullptr;
  gOidIdlePollMs.oid_arg2 = 0;
  gOidIdlePollMs.oid_name = "piano_wifi_idle_poll_ms";
  gOidIdlePollMs.oid_handler = sysctlIdlePollMs;
  gOidIdlePollMs.oid_fmt = "I";
  gOidIdlePollMs.oid_descr = "PianoWifi idle poll backoff ceiling in ms (2..100, default 16; 2=legacy fixed; root writes)";
  gOidIdlePollMs.oid_version = SYSCTL_OID_VERSION;
  gOidIdlePollMs.oid_refcnt = 0;
  sysctl_register_oid(&gOidIdlePollMs);
}

void registerIrqStatsSysctl()
{
  if (__atomic_load_n(&gIrqStatsRegistered, __ATOMIC_ACQUIRE)) return;
  if (!gMsiDiagLock) gMsiDiagLock = IOLockAlloc();
  gOidIrqStats.oid_parent = &sysctl__machdep_children;
  gOidIrqStats.oid_number = OID_AUTO;
  gOidIrqStats.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidIrqStats.oid_arg1 = nullptr;
  gOidIrqStats.oid_arg2 = 0;
  gOidIrqStats.oid_name = "piano_wifi_irq_stats";
  gOidIrqStats.oid_handler = sysctlIrqStats;
  gOidIrqStats.oid_fmt = "A";
  gOidIrqStats.oid_descr = "PianoWifi MSI IRQ stats (attached/spi/intid/irqs/empty/storm_fallback/vectors/msi_mode)";
  gOidIrqStats.oid_version = SYSCTL_OID_VERSION;
  gOidIrqStats.oid_refcnt = 0;
  sysctl_register_oid(&gOidIrqStats);
  gOidIrqDiag.oid_parent = &sysctl__machdep_children;
  gOidIrqDiag.oid_number = OID_AUTO;
  gOidIrqDiag.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidIrqDiag.oid_arg1 = nullptr;
  gOidIrqDiag.oid_arg2 = 0;
  gOidIrqDiag.oid_name = "piano_wifi_irq_diag";
  gOidIrqDiag.oid_handler = sysctlIrqDiag;
  gOidIrqDiag.oid_fmt = "A";
  gOidIrqDiag.oid_descr = "PianoWifi live MSI/DBI/sink/endpoint/GICD_TYPER diagnostics (read-only)";
  gOidIrqDiag.oid_version = SYSCTL_OID_VERSION;
  gOidIrqDiag.oid_refcnt = 0;
  sysctl_register_oid(&gOidIrqDiag);
  __atomic_store_n(&gIrqStatsRegistered, 1u, __ATOMIC_RELEASE);
}

void unregisterIrqStatsSysctl()
{
  if (__atomic_exchange_n(&gIrqStatsRegistered, 0u, __ATOMIC_ACQ_REL)) {
    sysctl_unregister_oid(&gOidIrqDiag);
    sysctl_unregister_oid(&gOidIrqStats);
  }
}

void registerJoinSysctl()
{
  gProfileLock = IOLockAlloc();
  if (!gProfileLock) return;
  if (gArgs.nativeBoot) gJoinRequest.cancel();
  gOidJoin.oid_parent = &sysctl__machdep_children;
  gOidJoin.oid_number = OID_AUTO;
  // a string to read (the status line); a write needs root, as every sysctl without CTLFLAG_ANYBODY does
  gOidJoin.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidJoin.oid_arg1 = nullptr;
  gOidJoin.oid_arg2 = 0;
  gOidJoin.oid_name = "piano_wifi_join";
  gOidJoin.oid_handler = sysctlJoin;
  gOidJoin.oid_fmt = "A";
  gOidJoin.oid_descr = "PianoWifi's join profile: written once by root (piano-wifi-join), read as lengths only";
  gOidJoin.oid_version = SYSCTL_OID_VERSION;
  gOidJoin.oid_refcnt = 0;
  sysctl_register_oid(&gOidJoin);
  if (!gArgs.currentJoinReceipt) return;
  gOidCurrentJoin.oid_parent = &sysctl__machdep_children;
  gOidCurrentJoin.oid_number = OID_AUTO;
  gOidCurrentJoin.oid_kind = int(CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidCurrentJoin.oid_name = PIANO_WIFI_CURRENT_JOIN_OID;
  gOidCurrentJoin.oid_handler = sysctlCurrentJoin;
  gOidCurrentJoin.oid_fmt = "Q";
  gOidCurrentJoin.oid_descr = "Current pending or authorized Apple SET20 generation, or zero";
  gOidCurrentJoin.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gOidCurrentJoin);
}

// ============================================================================================ level 7: the join (WifiSta.h)
// On level 6's virtual device and transport: the profile's network chosen from the scan list and joined in this chip's own
// order. Polled from the ladder's thread like level 6; the log carries step names, status codes,
// counts and lengths, never the network's name, an address or a key.
Sta gSta;
StaDma gStaFrames[kAssocFrameBuffers];
StaDma gStaReoq, gStaReoq2;      // the second for the rejoin: the queues of two peers in a row never share memory
// Boot 10s (WifiBa.h): the reorder queues' pool, every join's 17 queues and every block-ack agreement's queue fresh memory while
// the chip stays powered (piano-wifi-reopool=1); gStaReoq and gStaReoq2 are its fallback.
StaDma gReoPoolMem;
ReoPool gReoPool;
bool gL7EndedOnRequest;
bool gStaPlanned;
uint32_t gRestartRun, gRestartsWake, gRestartsCrash, gRestartsFail;   // gRestartRun: in a row, without a port open
uint64_t gRestartBegan;
const char *gRestartWhy = "";
bool gLinkPublished, gDropDone, gCrashTestDone;

bool profileOwnMac(uint8_t *mac)
{
  if (!gProfileLock || !mac) return false;
  IOLockLock(gProfileLock);
  const bool given = gProfileSet && (gProfile.flags & PianoWifiProfileMac);
  if (given)
    for (unsigned i = 0; i < 6; ++i) mac[i] = gProfile.mac[i];
  IOLockUnlock(gProfileLock);
  return given;
}

// The profile into the join once it is set (the sysctl may be written at any time while the join waits for it). Only the
// name, the security and the preferred access point cross; the passphrase stays in the profile (the four-way handshake is
// user space's, piece 3).
uint32_t gStaProfileGeneration;   // the profile generation the join machine holds (profileToSta)
bool profileToSta(Sta &s, uint32_t &generationSeen, uint64_t now)
{
  if (!gProfileLock) return false;
  bool handed = false;
  IOLockLock(gProfileLock);
  if (gProfileSet && gProfileGeneration != generationSeen && gJoinRequest.canStart(now)) {
    handed = staSetProfile(s, gProfile.ssid, gProfile.ssid_len, gProfile.security,
                           (gProfile.flags & PianoWifiProfileBssid) ? gProfile.bssid : nullptr);
    generationSeen = gProfileGeneration;
    if (handed) {
      gStaProfileGeneration = gProfileGeneration;
      gJoinRequest.consume(now);
    }
  }
  IOLockUnlock(gProfileLock);
  return handed;
}

void recordAppleJoin(uint32_t generation, uint32_t result, uint64_t now)
{
  if (!generation || !gProfileLock) return;
  IOLockLock(gProfileLock);
  const bool done = gJoinRequest.finish(generation, result, now, gRestarts);
  const uint32_t terminal = gJoinRequest.result(now);
  IOLockUnlock(gProfileLock);
  if (done) note("PianoWifiAppleJoinV1 terminal generation %u result %u", generation, terminal);
}

// The root-only profile file against the profile in use (review of 2026-11-14, F2): the supplicant reads the same file at each
// association, so the kext reads it again whenever its stamp (inode, size, modification and change time) differs from its last
// read — at each join, at a restart's first, and while the join waits — and a profile that came from the file goes with it
// when the file is gone. Only lengths are logged. Returns true when the profile in use changed.
__attribute__((noinline)) bool profileFileCheck(const char *when)
{
  static const char *lastProblem;
  if (!gArgs.l7file || !gProfileLock) return false;
  if (joinRequest().nativeOwner) return false;
  piano_wifi_profile_stamp stamp = {};
  const int rc = piano_wifi_profile_file_stamp(&stamp);
  if (rc == ENOENT) {
    bool dropped = false;
    IOLockLock(gProfileLock);
    if (gProfileSet && gProfileFromFile) {
      piano_wifi_profile_wipe(&gProfile);
      fastRejoinCacheClear(gFastRejoinCache);
      gProfileSet = gProfileFromFile = false;
      ++gProfileGeneration;
      dropped = true;
    }
    IOLockUnlock(gProfileLock);
    IOLockLock(gProfileLock);
    gProfileStampValid = false;
    IOLockUnlock(gProfileLock);
    if (dropped) note("level 7: the join profile's file is gone (%s): the profile it gave is dropped; the join waits for one", when);
    return dropped;
  }
  IOLockLock(gProfileLock);
  const bool unchanged = rc == 0 && gProfileStampValid && piano_wifi_profile_stamp_same(&stamp, &gProfileStamp);
  IOLockUnlock(gProfileLock);
  if (unchanged) return false;
  piano_wifi_profile fromFile;
  const char *problem = nullptr;
  piano_wifi_profile_stamp read = {};
  const int r = piano_wifi_profile_read_file(&fromFile, &read, &problem);
  // a version whose text was refused or not read whole is not read again until it changes; a refusal for its owner or mode
  // (or its directory's) is tried again at each check
  if (r == 0 || r == EINVAL || r == EIO) {
    IOLockLock(gProfileLock);
    gProfileStamp = read;
    gProfileStampValid = true;
    IOLockUnlock(gProfileLock);
  }
  if (r) {
    piano_wifi_profile_wipe(&fromFile);
    if (problem && problem != lastProblem) {
      lastProblem = problem;
      note("level 7: the profile file is there but not taken (%s): %s; %s", when, problem,
           gProfileSet ? "the profile in use stays" : "the sysctl is still waited for");
    }
    return false;
  }
  lastProblem = nullptr;
  bool changed = false, overSysctl = false;
  uint32_t generation = 0;
  IOLockLock(gProfileLock);
  if (gJoinRequest.nativeOwner) {
    IOLockUnlock(gProfileLock);
    piano_wifi_profile_wipe(&fromFile);
    return false;
  }
  overSysctl = gProfileSet && !gProfileFromFile;
  if (gProfileSet) {
    const uint8_t *a = reinterpret_cast<const uint8_t *>(&gProfile), *b = reinterpret_cast<const uint8_t *>(&fromFile);
    for (size_t i = 0; i < sizeof gProfile && !changed; ++i) changed = a[i] != b[i];
  } else {
    changed = true;
  }
  if (changed) {
    gProfile = fromFile;
    if (!fastRejoinCacheMatchesProfile(gFastRejoinCache, fromFile.ssid, fromFile.ssid_len, fromFile.security,
                                       fromFile.bssid, (fromFile.flags & PianoWifiProfileBssid) != 0))
      fastRejoinCacheClear(gFastRejoinCache);
    gProfileSet = true;
    generation = ++gProfileGeneration;
  }
  gProfileFromFile = true;
  IOLockUnlock(gProfileLock);
  // The file is the profile's source whenever it exists (review of today's merges, #5): the supplicant derives its key from
  // the file alone, so a sysctl profile that differs from it could not finish a WPA2 handshake anyway; the sysctl is the way in
  // without a file. A sysctl profile the file replaces is said so.
  if (changed && overSysctl)
    note("join profile: the sysctl's profile is replaced by the root-only file's (%s): the file, when there is one, is the "
         "profile's source (the supplicant derives the key from it)",
         when);
  if (changed)
    note("join profile %s its root-only file (%s, generation %u): a network name of %u byte(s), %s%s, the access point %s, the "
         "station's address %s (none of it is logged)",
         gProfileReadOnce ? "changed: read again from" : "read from", when, generation, unsigned(fromFile.ssid_len),
         piano_wifi_security_name(fromFile.security), fromFile.psk_len ? " with a passphrase" : "",
         (fromFile.flags & PianoWifiProfileBssid) ? "given" : "not given", (fromFile.flags & PianoWifiProfileMac) ? "given" : "not given");
  else if (gProfileReadOnce)
    note("join profile: its root-only file was replaced or touched (%s), the same profile as before (generation %u kept)", when,
         gProfileGeneration);
  gProfileReadOnce = true;
  piano_wifi_profile_wipe(&fromFile);
  return changed;
}

// Before a join: the file looked at, and a join machine that still holds an older profile than the one in use made to take it.
__attribute__((noinline)) void profileBeforeJoin(const char *when)
{
  profileFileCheck(when);
  if (!gProfileLock) return;
  IOLockLock(gProfileLock);
  const uint32_t generation = gProfileGeneration;
  const bool native = gJoinRequest.nativeOwner;
  IOLockUnlock(gProfileLock);
  if (gSta.profileSet && (native || gStaProfileGeneration != generation)) {
    gSta.profileSet = false;   // staBegin then waits for the profile, which profileToSta hands over at once
    for (unsigned i = 0; i < kSsidMax; ++i) gSta.ssid[i] = 0;
    gSta.ssidLength = 0;
  }
}

bool level8Event(uint32_t id, const uint8_t *payload, uint32_t length);
bool awdlWmiEvent(uint32_t id, const uint8_t *payload, uint32_t length, uint64_t nowMs);
bool awdlMgmtTxComplete(const MgmtTxComplete &c, uint64_t nowMs);
bool awdlInUse();

bool awdlOnlyHook(void *, uint32_t id, const uint8_t *payload, uint32_t length, uint64_t now)
{
  if (!awdlInUse()) return false;
  if (awdlWmiEvent(id, payload, length, now)) return true;
  if (level8Event(id, payload, length)) return true;
  return false;
}

// Level 7's background scan (review of today's merges, #1): a fast restart publishes no scan list, and the published one is the
// menu's and every registry reader's; once the fast join's port has been open 10 s, one passive scan of every channel runs
// beside the association (the firmware leaves the channel between its beacons), its frames fill the link's list as level 6's
// do, and the list is published at its end.
enum : uint32_t { kBgScanNone = 0, kBgScanArmed, kBgScanSent, kBgScanOver };
uint32_t gBgScan, gBgScanIdNow, gBgScanSeed, gBgScanCount;
bool gBgScanDone, gBgScanRefused;
uint64_t gBgScanAt, gBgScanNext;
ScanAirHistory gBgScanAir;
// 2026-11-23 (20261123-wifi-rejoin/ANALYSIS.md, PianoWifiScanExpireV1): an idle background scan (no station) ends its round
// with scanExpire; the access point of an association that ended by itself is its suspect, and until gBgScanQuickUntil the
// idle scans come every kBgScanQuickS s, so that a network back on the air is in the list (and airportd's next scan) soon.
constexpr uint32_t kBgScanQuickS = 30, kBgScanQuickMs = 600000, kScanExpireRounds = 2;
bool gBgScanIdle, gBgSuspectSet;
uint8_t gBgSuspect[6];
uint64_t gBgScanQuickUntil;
void wakeBgScan();
bool bgScanEvent(uint32_t id, const uint8_t *payload, uint32_t length)
{
  if (id != uint32_t(kWmiEvtScan)) return false;
  WmiScanEvent ev;
  // both background ids are taken (a late event of a scan an earlier pass left behind ends nothing of this one: review #5)
  if (!wmiParseScanEvent(ev, payload, length)) return false;
  const BgScanEventOutcome outcome = wmiClassifyBgScanEvent(ev, gBgScan == kBgScanSent, gBgScanIdNow);
  if (!outcome.matched) return false;
  if (outcome.refused) __atomic_store_n(&gBgScanRefused, true, __ATOMIC_RELEASE);
  if (outcome.done) {
    __atomic_store_n(&gBgScanDone, true, __ATOMIC_RELEASE);
    if (outcome.shouldWake) wakeBgScan();
  }
  return true;
}

// Active directed-probe scans for hidden SSIDs (WifiNameScan.h): PianoWifi80211 submits names under gProfileLock;
// the level 7 radio thread drives 5 GHz then 2.4 GHz active probes in nameScanTurn().
LiveAsks gLive;
NameScan gNameScan;
uint32_t gNameServing;
uint64_t gNameScanAt;
uint32_t gNameProbesBefore;

bool nameScanEventHook(uint32_t id, const uint8_t *payload, uint32_t length)
{
  if (id != uint32_t(kWmiEvtScan)) return false;
  WmiScanEvent ev;
  if (!wmiParseScanEvent(ev, payload, length) || !nameScanEvent(gNameScan, ev)) return false;
  if (gNameScan.done) wakeBgScan();
  return true;
}

template <class End>
uint32_t liveEnd(End end)
{
  if (!gProfileLock) return 0;
  IOLockLock(gProfileLock);
  const uint32_t ended = end(gLive);
  IOLockUnlock(gProfileLock);
  return ended;
}

// Boot 10r counted the access point's block-ack action frames (category 3); boot 10s answers them (WifiBa.h, piano-wifi-rxba):
// an ADDBA request is kept for its TID here, and the ladder's turn (baTurn) sets up the TID's queue for the window and sends our
// response; a DELBA of the access point's sets the TID back to a window of one. The completions of our responses are taken here.
uint32_t gAddbaRequests, gBaOther;   // since the boot (the counters' line)
struct BaTidState {
  bool pending = false, delba = false, active = false, descTaken = false, queueSent = false;
  BaRequest req;
  BaAnswer ans;
  uint16_t delbaReason = 0;
  uint8_t *qva = nullptr;
  uint64_t qbus = 0;
  uint32_t descId = 0, window = 0;
  uint64_t sentAt = 0;
};
struct BaState {
  uint64_t join = 0;                    // the join (its machine's start time) these agreements belong to
  BaTidState tid[kBaTids];
  uint32_t requests = 0, accepted = 0, declined = 0, ended = 0, acked = 0, notAcked = 0, failed = 0, responses = 0;
  uint32_t noted = 0, next = 0;
  uint32_t total = 0, totalAccepted = 0, totalDeclined = 0, totalEnded = 0;   // since the boot
};
BaState gBa;

bool baTxComplete(const MgmtTxComplete &c)
{
  if (!baIsDescId(c.descId)) return false;
  const bool ok = c.status == kWmiMgmtTxStatusOk;
  ok ? ++gBa.acked : ++gBa.notAcked;
  for (uint32_t t = 0; t < kBaTids; ++t)
    if (gBa.tid[t].descId == c.descId) {
      if (gBa.acked + gBa.notAcked <= 12 || !ok)
        note("level 8: our ADDBA response %u (TID %u): %s (completion status %u)", c.descId & kBaDescSeqMask, t,
             ok ? "acknowledged" : "not acknowledged", c.status);
      gBa.tid[t].descId = 0;
    }
  return true;
}

bool baEvent(uint32_t id, const uint8_t *payload, uint32_t length)
{
  if (id == uint32_t(kWmiEvtMgmtTxCompletion)) {
    MgmtTxComplete c;
    return assocParseMgmtTxComplete(c, payload, length) && baTxComplete(c);
  }
  if (id != uint32_t(kWmiEvtMgmtRx)) return false;
  WmiMgmtRx rx;
  if (!wmiParseMgmtRx(rx, payload, length) || (rx.status & kWmiRxStatusBad)) return false;
  if (rx.bytes < kDot11HeaderBytes + 2 || (rx.frame[0] & 0xfc) != kDot11Action) return false;
  const uint32_t bodyAt = kDot11HeaderBytes + ((rx.frame[1] & kDot11FcProtected) ? kCcmpHdrBytes : 0);
  if (rx.bytes < bodyAt + 2 || rx.frame[bodyAt] != kBaCategory) return false;
  const uint8_t action = rx.frame[bodyAt + 1];
  action == kBaAddbaRequest ? ++gAddbaRequests : ++gBaOther;
  if (!gSta.choice.found || !gSta.vdevUp || gSta.disconnect) return true;
  BaRequest r;
  BaDelbaInfo d;
  const uint8_t what = baParse(rx.frame, rx.bytes, gSta.env.ownMac, gSta.bssid, r, d, staPmfActive(gSta),
                               &gSta.rxMgmtPn, &gSta.rxMgmtPnSet);
  if (what == kBaAddbaRequest) {
    ++gBa.requests;
    const uint32_t mode = __atomic_load_n(&gRxbaWanted, __ATOMIC_ACQUIRE);
    const BaAnswer a = baDecide(r, mode, gSta.phy.kind == kPhyHe);
    if (gBa.noted < 8) {
      ++gBa.noted;
      note("level 8: the access point asks for a block-ack agreement (request %u of this association): TID %u, window %u, "
           "A-MSDU %u, %s, timeout %u TU, starting sequence %u: %s%s%s%s",
           gBa.requests, r.tid, r.window, r.amsdu ? 1u : 0u, r.immediate ? "immediate" : "delayed", r.timeout, r.ssn,
           !a.answer ? "not answered" : a.accept ? "accepted" : "declined", a.why[0] ? " (" : "", a.why, a.why[0] ? ")" : "");
    }
    if (!a.answer || r.tid >= kBaTids) {
      if (a.answer && r.tid >= kBaTids) ++gBa.failed;
      return true;
    }
    BaTidState &t = gBa.tid[r.tid];
    t.pending = true;   // the latest request of the TID wins (a retry of the same one, or a new one; over a DELBA's reset too)
    t.delba = false;
    t.req = r;
    t.ans = a;
    t.descTaken = false;
    t.queueSent = false;
    return true;
  }
  if (what == kBaDelba && d.tid < kBaTids) {
    note("level 8: a DELBA of the access point's: TID %u, %s, reason %u", d.tid, d.initiator ? "its own agreement (it sends)"
                                                                                            : "the one where it receives", d.reason);
    if (d.initiator && (gBa.tid[d.tid].active || gBa.tid[d.tid].pending)) {
      gBa.tid[d.tid].pending = false;
      gBa.tid[d.tid].delba = true;
      gBa.tid[d.tid].delbaReason = d.reason;
      gBa.tid[d.tid].descTaken = false;
    }
  }
  return true;
}

bool staHook(void *, uint32_t id, const uint8_t *payload, uint32_t length, uint64_t now)
{
  if (id == kWmiEvtMgmtTxBundle) {
    const bool ok = assocMgmtTxBundle(payload, length, [&](const MgmtTxComplete &c) {
      if (awdlMgmtTxComplete(c, now)) return;
      if (!baTxComplete(c)) staTxComplete(gSta, c);
    });
    if (gArgs.l7Probe) note("level 7: TX bundle bytes %u parsed %u", length, ok ? 1u : 0u);
    if (ok) ++gSta.events;
    return ok;
  }
  if (awdlWmiEvent(id, payload, length, now)) return true;
  if (level8Event(id, payload, length)) return true;
  if (baEvent(id, payload, length)) return true;
  if (bgScanEvent(id, payload, length)) return true;
  if (nameScanEventHook(id, payload, length)) return true;
  return staOnEvent(gSta, id, payload, length, now);
}

// Sample the pre-hook WMI count at the exact boundaries of the current candidate's sync wait.
uint32_t gSyncMgmtStart;
bool gSyncCounting;

__attribute__((noinline)) void stationSyncReport()
{
  if (!gSyncCounting) return;
  gSyncCounting = false;
  gLink.startTrace.endSync(gSta.step == kStaAuth);
  const StaSyncRx &s = gSta.syncRx;
  const uint32_t *r = s.result;
  note("level 7 sync RX: WMI %u STA %u target addresses %u first STA/target ms %d/%d match %u",
       gLink.mgmtEvents - gSyncMgmtStart, s.events, s.targets, s.events ? int(s.firstEventMs) : -1,
       s.targets ? int(s.firstTargetMs) : -1, r[kSyncMatched]);
  note("level 7 sync RX: malformed %u bad status %u outside window %u other %u AP %u recipient %u channel %u name %u security %u",
       r[kSyncMalformed], r[kSyncBadStatus], r[kSyncOutsideWindow], r[kSyncOtherMgmt], r[kSyncWrongAp],
       r[kSyncWrongRecipient], r[kSyncWrongChannel], r[kSyncWrongName], r[kSyncSecurity]);
}

void staNote(void *, int step, const char *what)
{
  if (gArgs.l7Probe) {
    const bool syncing = step == kStaJoinSync || staQwzPeerSetup(gSta);
    if (syncing && !gSyncCounting) {
      gSyncMgmtStart = gLink.mgmtEvents;
      gLink.startTrace.begin(gSta.vdevStartedAt);
      gSyncCounting = true;
    } else if (!syncing && gSyncCounting) stationSyncReport();
    if (!syncing && step != kStaAuth) gLink.startTrace.beforeAuth = false;
  }
  piano_wifi_stage = step;
  note("step %d: %s", step, what);
  deferPhase();
}

static __attribute__((noinline)) void stationStartReport()
{
  const auto &r = gSta.startResp;
  note("level 7 start: malformed %u wrong type %u outside window %u", gSta.startMalformed, gSta.startWrongType,
       gSta.startOutsideWindow);
  if (!r.seen) return;
  note("level 7 start: words %u requestor %#x type %u status %u chain %#x mode %#x", r.words, r.requestorId,
       r.respType, r.status, r.chainMask, r.streamMode);
  if (r.words >= kWmiVdevStartRespWords)
    note("level 7 start: MAC ID raw %u streams TX/RX %u/%u max TX power raw %#x", r.macIdRaw, r.txStreams,
         r.rxStreams, r.maxTxPowerRaw);
  const auto &trace = gLink.startTrace;
  if (!gSta.vdevStarted || !gSta.options.waitForJoinFrame) return;
  const auto &d = trace.diag;
  note("level 7 pre-auth diag: total %u after-sync %u first/last ms %d/%d arrays %u bytes %u..%u prefix %u over1500 %u malformed %u other %u",
       d.count, d.afterSync, d.count ? int(d.firstMs) : -1, d.count ? int(d.lastMs) : -1, d.arrays, d.minBytes,
       d.maxBytes, d.prefix, d.aboveForwardLimit, d.malformed, d.otherTag);
  note("level 7 post-start: %u WMI events through sync, first %u retained", trace.total,
       trace.total < trace.capacity ? trace.total : trace.capacity);
  for (unsigned i = 0; i < trace.total && i < trace.capacity; ++i) {
    const auto &e = trace.events[i];
    note("level 7 post-start: #%u +%u ms event %#x payload %u first tag %#x", i + 1, e.atMs, e.id, e.bytes, e.firstTlv);
  }
}

static __attribute__((noinline)) void stationDpReport(const char *where)
{
  const Dp *dp = gLink.stationDp;
  if (gChipDead || !dp || !dp->programmed || !dp->rx) return;
  const DpStats &s = dp->st;
  note("level 7 REO %s: consumed 1/2/3/4 %u/%u/%u/%u", where, s.rxByRing[0], s.rxByRing[1], s.rxByRing[2], s.rxByRing[3]);
  note("level 7 RX %s: posted RBM %u, unique returns RBM 4/6/8/other %u/%u/%u/%u, already held %u before repost %u",
       where, dp->rx->rbm, s.rxRbm4, s.rxRbm6, s.rxRbm8, s.rxRbmOther, s.rxHeldDuplicates, s.rxBeforeRepost);
  note("level 7 CC %s: SPT slots %u, REO converted value match/zero/mismatch %u/%u/%u, WBM receive converted %u (bad %u), "
       "transmit converted %u",
       where, dp->sptFilled, s.ccReoMatch, s.ccReoZero, s.ccReoMismatch, s.relCcConverted, s.relCcBadVa, s.txCcConverted);
  note("level 7 DP %s: polls %u entries %u discarded %u REO/EXC/REL %u/%u/%u posted %u held %u extra pending %u/%u/%u",
       where, gLink.stationPolls, gLink.stationEntries, gLink.stationDiscarded, s.rxEntries, s.excEntries, s.relEntries,
       dp->rx->refillPosted, dp->rx->returnCount, dpdetail::pending(dp->reoExtra[0]), dpdetail::pending(dp->reoExtra[1]),
       dpdetail::pending(dp->reoExtra[2]));
}

void staReport(void *, uint32_t what, uint32_t a, uint32_t b)
{
  switch (what) {
  case kStaRepChosen: {
    const StaChoice &c = gSta.choice;
    note("level 7: the network: entry %u of the scan list (%u access point(s) carry the profile's name, %u tried in turn, %u "
         "on a radar channel and %u on a channel outside the regulatory domain left out, %u nameless entries in the list): %u "
         "MHz, channel %u (%s GHz%s%s), signal %d dBm",
         a, b, gSta.candCount, c.excludedRadar, c.excludedDomain, gSta.hiddenSeen, c.freq, c.channel, c.band5 ? "5" : "2.4",
         c.passive ? ", passive" : "", c.radar ? ", radar" : "", int(c.rssi));
    if (c.net.offChannel)
      note("level 7: its frames were heard while the radio was on %u MHz: the channel the network names (%u) is the one joined",
           c.net.heardFreq, c.channel);
    const ScanSecurity &sec = c.net.security;
    note("level 7: its elements: beacon interval %u TU, DTIM %u, %u rate(s)%s, capability %#x; %s (group %u, pairwise %#x, key "
         "management %#x, capabilities %#x%s%s)",
         c.net.beaconInterval, c.net.dtimPeriod, c.net.rateCount, c.net.ht ? ", HT" : "", c.net.capability,
         sec.rsn ? "RSN" : (c.net.capability & kDot11CapPrivacy) ? "privacy without RSN" : "open", sec.groupCipher,
         sec.pairwise, sec.akm, sec.rsnCaps, sec.wpa1 ? ", WPA1 too" : "", sec.truncated ? ", cut short" : "");
    return;
  }
  case kStaRepPeerMap:
    if (a == 0xffffffffu)
      note("level 7: the data interface did not name the peer within %u ms (the join goes on)", gArgs.l7step);
    else
      note("level 7: the data interface named the peer: peer %u, hardware peer %u", a, b);
    return;
  case kStaRepStartResp:
    if (gArgs.l7Probe) logBhiErr("level 7 VDEV response", gBoot.bhi);
    if (gArgs.l7Probe) stationDpReport("VDEV response");
    note("level 7: the device's start response: status %u (%s) after %u ms", a, a ? "refused" : "started", b);
    return;
  case kStaRepJoinSync:
    note("level 7: target sync %s at VDEV +%u ms, %u beacon/probe events",
         a == kDot11SubtypeBeacon ? "beacon" : a == kDot11SubtypeProbeResponse ? "probe response" : "timeout", b,
         gSta.syncFrames);
    return;
  case kStaRepAuthAnswer:
    note("level 7: the authentication answer: status %u (%s) after %u ms", a, dot11StatusName(uint16_t(a)), b);
    return;
  case kStaRepAssocAnswer:
    note("level 7: the association answer: status %u (%s), AID %u, after %u ms", a, dot11StatusName(uint16_t(a)), b,
         gSta.assocMs);
    return;
  case kStaRepTxStatus:
    note("level 7: frame %u: %s (completion status %u)", a, b == kWmiMgmtTxStatusOk ? "acknowledged" : "not acknowledged", b);
    return;
  case kStaRepPeerAssocConf:
    note(a ? "level 7: the peer's association confirmed after %u ms"
           : "level 7: the peer's association not confirmed within %u ms (the join goes on)", b);
    return;
  case kStaRepKickoutKept:
    note("level 7: PianoWifiKickoutKeptV1 the firmware's kickout (reason %u, %u in this association): reported, the association "
         "kept (ath12k reports it as low ack; a dead link ends by the beacon miss)", a, b);
    return;
  case kStaRepDisconnect:
    note("level 7: the association ended: %s, reason %u (%s), %u ms after the station came up", staDisconnectName(a), b,
         (a == kStaDiscKickout || a == kStaDiscBeaconMiss) ? "the firmware's code" : dot11ReasonName(uint16_t(b)),
         gSta.disconnectMs);
    return;
  case kStaRepPmfRefused:
    note("level 7: a deauthentication or disassociation refused (%s), %s %u; more of this kind are not logged",
         staPmfRefusalName(a), a == kStaRefusedUnread ? "receive status" : "reason", b);
    return;
  case kStaRepSaQuery:
    if (a == kStaSaQueryAsked) note("level 7: SA Query: does the access point still know us (reason %u)?", b);
    else if (a == kStaSaQueryAnswered) note("level 7: SA Query: AP answered request %u, association kept", b);
    else if (a == kStaSaQueryUnanswered)
      note("level 7: SA Query: no answer to %u request(s), %u acknowledged on the air", b & 0xffu, b >> 8);
    else note("level 7: SA Query: AP asked, our answer %u sent", b);
    return;
  case kStaRepGroupMissed:
    note("level 7: an AP group frame failed to decrypt; key index %u", a);
    return;
  case kStaRepGroupLost:
    note("level 7: %u AP group frames in %u ms failed to decrypt: group key changed without us", a, b);
    return;
  case kStaRepTry:
    note("level 7: %s: try %u of %u", staStepName(int(a)), b, gArgs.l7tries);
    return;
  case kStaRepScanDone:
    note("level 7: our scan %u is done: the list has %u network(s)", a, b);
    return;
  case kStaRepCandidate: {
    const StaChoice &c = gSta.choice;
    note("level 7: candidate %u of %u: %s, %u MHz channel %u%s, signal %d dBm, list entry %u", a, gSta.candCount,
         staClassName(b), c.freq, c.channel, c.passive ? " (passive)" : "", int(c.rssi), c.index);
    return;
  }
  case kStaRepCandidateEnd:
    note("level 7: candidate %u ended: %s (%s)%s", a, staErrorName(-int(b)),
         a <= kStaCandidatesMax ? staClassName(gSta.cand[a - 1].cls) : "?",
         (gArgs.l7 & kStaFlagNextAp) && a < gSta.candCount ? "; the next one follows its teardown" : "");
    return;
  case kStaRepFrameCheck:
    note("level 7: frame %u check %s (%#x): to the network %s, from us %s, the network %s, the type %s, no flags %s, the "
         "sequence %s; the command's device %s, frequency field 0 %s, no transmit parameters %s, the inline copy %s, the window "
         "address and length %s, our address usable %s",
         a, b == kStaFrameCheckAll ? "whole" : "NOT whole", b, (b & kStaChkAddr1) ? "yes" : "NO", (b & kStaChkAddr2) ? "yes" : "NO",
         (b & kStaChkAddr3) ? "yes" : "NO", (b & kStaChkType) ? "yes" : "NO", (b & kStaChkFlags) ? "yes" : "NO",
         (b & kStaChkSeq) ? "yes" : "NO", (b & kStaChkVdev) ? "yes" : "NO", (b & kStaChkFreq) ? "yes" : "NO",
         (b & kStaChkTxParams) ? "yes" : "NO", (b & kStaChkInline) ? "yes" : "NO", (b & kStaChkBus) ? "yes" : "NO",
         (b & kStaChkOwnUsable) ? "yes" : "NO");
    return;
  case kStaRepScanPlan:
    note("level 7: our scan %u: %s on %u channel(s)", a,
         (b & 0xff) == 1 ? "active, a probe naming the profile's network, 5 GHz (not radar)"
         : (b & 0xff) == 2 ? "active, a probe naming the profile's network, 2.4 GHz"
                           : "passive",
         b >> 8);
    return;
  case kStaRepTeardown:
    note("level 7: the teardown: %s%s",
         a == kStaTdDeauth ? "our deauthentication sent" : a == kStaTdDown ? "the station down" : a == kStaTdPeerDelete ? "the peer deleted" : "the device stopped",
         (a == kStaTdPeerDelete || a == kStaTdStop) ? (b ? " (answered)" : " (not answered in time)") : "");
    return;
  default:
    return;
  }
}

// ============================================================== level 8: the data path (WifiDp.h) and the network boundary
// On level 7's association: the rings level 6 programmed carry the station's frames; EAPOL frames go to the 802.1X port (a
// kernel control socket, PianoWifiNet.h) and every other frame to en0 (PianoWifiEthernet, through piano_wifi_net_*). The keys
// and the authorization come back through the port. Everything that touches the chip runs on the ladder's thread
// (level8Turn); the boundary's other threads (en0's output, the port's client) only fill queues under short locks.
// (the data path) and §13.7 (the boundary). The log carries counts, lengths, states and the
// handshake's message numbers, never an address, a frame's bytes or a key.
IOLock *gNetLock;       // the client of en0 and the association's snapshot (gNetLink)
IOLock *gNetCallLock;    // held while a callback of en0's client runs: a detach waits on it
IOLock *gTxLock;         // the frame queue
IOLock *gPortLock;       // the 802.1X port: its client's unit, its requests, the keys
piano_wifi_net_client gNetClient;
piano_wifi_queue_handler gQueueHandler;
piano_wifi_rx_csum_handler gRxCsumHandler;
uint32_t gScanReqSeq, gScanReqDoneSeq, gScanReqTaken, gScanReqActiveSeq;
uint32_t gScanReqDirected, gScanReqType;
bool gTxWaiting;              // under gTxLock
bool gAwdlWorkPending;        // under gTxLock
IOService *gLevel7Owner;      // ladder thread only
uint32_t gTxBudget, gNoBuffer, gRingFull, gTxStalls, gTxResumes;
bool gNetAttached, gNetToldUp, gNetToldAny;
NetQueue gTxQueue;       // frames of en0 and EAPOL frames of the port, for the ladder's thread to send
uint32_t gNetSendDown, gNetSendFull, gNetSendSize, gNetSendOk;   // piano_wifi_net_send's answers (atomics)

uint32_t netQueueAction(piano_wifi_queue_action action)
{
  if (!gNetCallLock) return 0;
  IOLockLock(gNetCallLock);
  const uint32_t result = gNetAttached && gQueueHandler ? gQueueHandler(gNetClient.ctx, action) : 0;
  IOLockUnlock(gNetCallLock);
  return result;
}

int sysctlDatapath(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (!gTxLock || !gNetCallLock) return ENODEV;
  const uint32_t familyDrops = netQueueAction(PIANO_WIFI_TX_DROP_COUNT);
  const uint32_t submitted = netQueueAction(PIANO_WIFI_RX_SUBMITTED_COUNT);
  const uint32_t rxDrops = netQueueAction(PIANO_WIFI_RX_DROP_COUNT);
  IOLockLock(gTxLock);
  const uint32_t depth = netQueueCount(gTxQueue), high = gTxQueue.highWater, stalls = gTxStalls, resumes = gTxResumes;
  const uint32_t budget = gTxBudget, buffers = gNoBuffer, ring = gRingFull;
  const uint32_t queued = gTxQueue.queued, sent = gTxQueue.sent, dropped = gTxQueue.dropped;
  const uint32_t data = __atomic_load_n(&gNetSendOk, __ATOMIC_RELAXED), pending = gTxQueue.dataCount;
  IOLockUnlock(gTxLock);
  char line[512];
  snprintf(line, sizeof line, "depth=%u high_water=%u budget=%u no_buffer=%u ring_full=%u enobufs=%u "
           "stalls=%u resumes=%u family_drops=%u queued=%u posted=%u tx_drops=%u rx_submitted=%u rx_drops=%u "
           "queued_data=%u pending_data=%u send_down=%u send_size=%u",
           depth, high, budget, buffers, ring, __atomic_load_n(&gNetSendFull, __ATOMIC_RELAXED), stalls, resumes,
           familyDrops, queued, sent, dropped, submitted, rxDrops, data, pending,
           __atomic_load_n(&gNetSendDown, __ATOMIC_RELAXED), __atomic_load_n(&gNetSendSize, __ATOMIC_RELAXED));
  return SYSCTL_OUT(req, line, strlen(line) + 1);
}

// Lock-free wake called from the DesignWare iMSI primary ISR (zero locks, zero allocations).
void msiIrqWakeWaiter()
{
  thread_wakeup_prim(reinterpret_cast<event_t>(&gTxQueue), FALSE, THREAD_AWAKENED);
}

// Called under gTxLock, after a successful enqueue.
void wakeTx()
{
  if (netQueueWake(gTxQueue, gTxWaiting)) IOLockWakeup(gTxLock, &gTxQueue, true);
}

// Called when a background scan completes, is dequeued, or fails to start.
// Wakes waitForTx immediately if sleeping (e.g., if called from an async RX path).
// Taking gTxLock also serializes with waitForTx's check of gBgScanDone before sleeping.
void wakeBgScan()
{
  if (!gTxLock) return;
  IOLockLock(gTxLock);
  if (gTxWaiting) IOLockWakeup(gTxLock, &gTxQueue, true);
  IOLockUnlock(gTxLock);
}

// The two large lists live in allocations of their own, made once at the start and kept for the kext's life: the scan list's
// entries (WifiWmi.h ScanList) and the transmit queue's slots (WifiNet.h NetQueue). In the static data they were most of this
// kext's, and a native kext's static data has to fit into the gaps the kernel collection's own __DATA leaves, which every
// native kext shares. A refused allocation is tried again at half the size; the sizes taken are logged.
template <class T>
T *allocateHalving(uint32_t want, uint32_t minimum, uint32_t &got)
{
  for (got = want; got >= minimum; got /= 2) {
    T *items = static_cast<T *>(IOMallocZeroData(sizeof(T) * size_t(got)));
    if (!items) continue;
    for (uint32_t i = 0; i < got; ++i) ::new (static_cast<void *>(items + i)) T();
    return items;
  }
  got = 0;
  return nullptr;
}

void allocateLists()
{
  if (!gHttPtr) {
    gHttPtr = static_cast<HttRx *>(IOMallocZero(sizeof(HttRx)));
    if (gHttPtr) ::new (static_cast<void *>(gHttPtr)) HttRx();
  }
  if (!gDpPtr) {
    gDpPtr = static_cast<Dp *>(IOMallocZero(sizeof(Dp)));
    if (gDpPtr) ::new (static_cast<void *>(gDpPtr)) Dp();
  }
  if (!gLink.scan.entries) gLink.scan.entries = allocateHalving<ScanEntry>(kScanEntriesMax, 1, gLink.scan.capacity);
  // A ring needs at least two slots (one frame and its empty sentinel).
  if (!gTxQueue.slot) gTxQueue.slot = allocateHalving<NetFrame>(kNetQueueSlots, 2, gTxQueue.slots);
  note("start: the scan list keeps up to %u network(s) (of %u), the transmit queue %u frame(s) (of %u), htt/dp state %u/%u%s",
       gLink.scan.capacity, kScanEntriesMax, gTxQueue.slots, kNetQueueSlots, gHttPtr ? 1u : 0u, gDpPtr ? 1u : 0u,
       (gLink.scan.capacity < kScanEntriesMax || gTxQueue.slots < kNetQueueSlots || !gHttPtr || !gDpPtr)
           ? ": an allocation was refused"
           : "");
}
// The association as the other threads may read it (under gNetLock): what EAPOL_TX's frame needs and what a request must name.
struct NetLink {
  uint32_t state = PIANO_WIFI_8021X_STATE_IDLE, generation = 0;
  uint8_t own[6] = {}, bssid[6] = {};
  bool txEapol = false, txData = false;   // EAPOL frames may go out (associated); every frame may (authorized)
};
NetLink gNetLink;
// The port (under gPortLock).
kern_ctl_ref gCtlRef;
bool gCtlRegistered;
uint32_t gCtlUnit;                // the connected client's unit, 0 none
uint32_t gCtlConnects, gCtlRefused, gCtlBadMessages;
bool gPortLinkWanted;             // a LINK message is due (a connect, LINK_QUERY)
bool gPortAuthorizeWanted, gPortLeaveWanted;
uint32_t gPortAuthorizeSeq, gPortLeaveSeq;
uint16_t gPortLeaveReason;
SaePortAuthQueue gSaePortAuth;
bool gPortAuthDonePending;
uint32_t gPortAuthDoneSeq;
uint16_t gPortAuthDoneReason;
bool gPortAuthDoneH2e;
bool gPortAuthDonePmkidSet;
uint8_t gPortAuthDonePmkid[16];
NetKeys gKeys;
struct PortResult {
  uint32_t seq, request, detail, generation;
  int status;
};
constexpr unsigned kPortResults = 8;
PortResult gPortResult[kPortResults];
unsigned gPortResultHead, gPortResultTail;
// The ladder's own (no lock: only its thread).
struct Level8 {
  bool on = false, selectionSent = false, saeAuth = false, live = false, txUp = false, linkUpTold = false;
  uint32_t selectionTries = 0, selections = 0;
  uint64_t associatedAt = 0, authorizedAt = 0, disconnectGraceUntil = 0, firstRxAt = 0, firstEapolAt = 0, lastStatus = 0,
           nextPointers = 0, lastTrafficMs = 0;
  bool disconnectGraceLogged = false;
  uint32_t eapolLogged = 0, eapolToPort = 0, eapolDropped = 0, eapolNotFromAp = 0, eapolMsg[7] = {};
  uint32_t toEn0 = 0, en0Dropped = 0, keyCommands = 0, keyComplete = 0, keyTimeouts = 0;
  uint32_t portSeq = 0, portOut = 0, portOutFailed = 0;
  uint32_t lastState = PIANO_WIFI_8021X_STATE_IDLE;
  uint16_t lastReason = 0;
  KeyComplete key;
  bool keyAnswered = false;
  BeaconSignal beacon;
};
Level8 gL8;
uint8_t gL8Out[kStaOutBytes + 64];   // a command of level 8's own (a key is 25 words and its bytes)

bool stationLinkLive()
{
  return gSta.assocAnswered && gSta.assocStatus == kDot11StatusSuccess && !gSta.disconnect &&
         (gSta.step == kStaPeerAssoc || gSta.step == kStaVdevUp || gSta.step == kStaAuthorize ||
          gSta.step == kStaAssociated);
}

int sysctlCurrentJoin(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  uint64_t generation = 0;
  IOLockLock(gProfileLock);
  const uint32_t user = gUserControl.read();
  if (WifiUserControl::canReportJoinReceipt(user, __atomic_load_n(&gRadioUsable, __ATOMIC_ACQUIRE) != 0,
                                            __atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE) != 0)) {
    // Sample the same worker state as the Apple80211 snapshot. The pending
    // request may be waiting for old-station teardown, so it need not yet be allowed().
    const bool active = !staFinished(gSta) && !gSta.disconnect && staAppleAssociateResult(gSta) <= 1;
    const bool authorized = gUserControl.allowed(user) && stationLinkLive() && gSta.vdevUp && gSta.authorized;
    generation = gJoinRequest.currentReceipt(nowMs(), __atomic_load_n(&gRestarts, __ATOMIC_ACQUIRE),
                                             gStaProfileGeneration, active, authorized);
  }
  IOLockUnlock(gProfileLock);
  return SYSCTL_OUT(req, &generation, sizeof generation);
}
// The apple80211 personality consumes the station's state through this fixed
// snapshot instead of reaching into the supplicant's mutable objects.  It is
// intentionally a read-only, best-effort view: the front end polls it and
// emits kev transitions when the association generation changes.
extern "C" int piano_wifi_assoc_radio_usable(void)
{
  return __atomic_load_n(&gRadioUsable, __ATOMIC_SEQ_CST) && WifiUserControl::power(gUserControl.read()) &&
         !gUserControl.radioStop() ? 1 : 0;
}

extern "C" int piano_wifi_assoc_snapshot(struct piano_wifi_assoc_snapshot *out)
{
  if (!out) return EINVAL;
  bzero(out, sizeof *out);
  out->version = PIANO_WIFI_ASSOC_SNAPSHOT_VERSION;
  uint32_t user;
  WifiJoinRequest request;
  uint32_t stationGeneration = 0;
  if (gProfileLock) IOLockLock(gProfileLock);
  user = gUserControl.read();
  request = gJoinRequest;
  stationGeneration = gStaProfileGeneration;
  // Keep GET19 and the power event at ON until the worker confirms physical OFF.
  out->power = (gArgs.level >= 2 && WifiUserControl::reportedPower(user)) ? 1 : 0;
  const bool nativeStation = request.consumed && request.generation == stationGeneration;
  const uint32_t nativeResult = request.result(nowMs());
  out->join_generation = request.generation;
  out->user_stop = !gUserControl.allowed(user) || (request.nativeOwner && !nativeStation && nativeResult != 9);
  out->op_mode = 1;
  out->state = 0;
  out->noise_dbm = -95;
  const bool canceled = !WifiUserControl::power(user) || !(user & WifiUserControl::kJoin);
  out->associate_result = canceled ? 2u : request.nativeOwner ? nativeResult : staAppleAssociateResult(gSta);
  if (out->user_stop || (request.nativeOwner && (!nativeStation || nativeResult > 1))) {
    if (gProfileLock) IOLockUnlock(gProfileLock);
    return 0;
  }
  // ASSOCIATE_RESULT is a public progress/result code: 0 while the station or
  // its WPA2 port is still running, 1 only after authorization, 9 for a
  // timeout/no-answer, and 2 for every other completed failure.
  const bool live = gUserControl.allowed(user) && stationLinkLive();
  out->associated = live && gSta.vdevUp;
  out->authorized = out->associated && gSta.authorized && (!request.nativeOwner || nativeResult == 1);
  if (out->associate_result == 1 && !out->authorized) out->associate_result = 2;
  out->state = out->associated ? (out->authorized ? 4 : 3) : 0;
  if (!out->associated) {
    if (gProfileLock) IOLockUnlock(gProfileLock);
    return 0;
  }
  out->ssid_length = gSta.choice.net.ssidLength <= PIANO_WIFI_ASSOC_SSID_MAX ? gSta.choice.net.ssidLength : PIANO_WIFI_ASSOC_SSID_MAX;
  for (uint32_t i = 0; i < out->ssid_length; ++i) out->ssid[i] = gSta.choice.net.ssidRaw[i];
  for (unsigned i = 0; i < 6; ++i) out->bssid[i] = gSta.bssid[i];
  out->channel = uint16_t(gSta.choice.channel ? gSta.choice.channel : gSta.choice.net.channel);
  out->frequency_mhz = gSta.choice.freq ? gSta.choice.freq : gSta.choice.net.freq;
  const int32_t beacons = gL8.beacon.read();
  out->rssi_dbm = beacons ? beacons : gSta.choice.rssi ? gSta.choice.rssi : gSta.choice.net.rssi;
  const PhyMetrics metrics = phyMetrics(gSta.phy, gSta.choice.net);
  out->rate_mbps = metrics.rateMbps;
  out->phy_kind = uint8_t(gSta.phy.kind);
  out->bandwidth_mhz = metrics.bandwidthMhz;
  out->ht40_above = gSta.phy.ht40Above ? 1 : 0;
  out->nss = metrics.nss;
  out->mcs = metrics.mcs;
  out->guard_interval_ns = metrics.guardIntervalNs;
  out->auth_type = !gSta.rsn ? 1 : gSta.akm == kRsnAkmSae ? 4 : gSta.akm == kRsnAkmPskSha256 ? 3 : 2;
  out->cipher = gSta.rsn ? (gSta.pairwise ? uint8_t(gSta.pairwise) : 4) : 0;
  out->capability = gSta.choice.net.capability;
  out->rsn_length = gSta.choice.net.rsnElementLength <= sizeof out->rsn ? gSta.choice.net.rsnElementLength : 0;
  for (uint32_t i = 0; i < out->rsn_length; ++i) out->rsn[i] = gSta.choice.net.rsnElement[i];
  if (gProfileLock) IOLockUnlock(gProfileLock);
  return 0;
}
// The country of the domain the firmware set, and the generation of that country (it moves with every change of it).
extern "C" int piano_wifi_country(char *alpha2, uint32_t *generation)
{
  const uint32_t now = __atomic_load_n(&gCountryNow, __ATOMIC_ACQUIRE);
  if (!alpha2 || !(now & 0xffffu)) return ENOENT;   // no regulatory event yet
  alpha2[0] = char(now >> 8);
  alpha2[1] = char(now);
  alpha2[2] = 0;
  if (generation) *generation = now >> 16;
  return 0;
}

extern "C" int piano_wifi_reg_channels(struct piano_wifi_reg_channels *out)
{
  if (!out) return EINVAL;
  bzero(out, sizeof *out);
  out->version = PIANO_WIFI_REG_CHANNELS_VERSION;
  if (!gProfileLock) return ENOENT;
  IOLockLock(gProfileLock);
  const struct piano_wifi_reg_channels copy = gRegChannels;
  IOLockUnlock(gProfileLock);
  if (!copy.count) return ENOENT;
  *out = copy;
  return 0;
}

// A SET 51 of the front end's, in its own thread. The radio's thread asks the firmware for the country and answers once
// its regulatory event confirmed the domain and that domain's channel list went out (0), or the firmware refused (EINVAL), or
// did not answer in time (ETIMEDOUT); ENXIO when the radio is not up, EBUSY while another change runs. A request the radio's
// thread has not taken by the end of the wait is withdrawn; one it has taken still ends by the link's own deadline, and a
// domain the firmware sets after that is published like any other (the front end follows piano_wifi_country's generation).
extern "C" int piano_wifi_set_country(const char *alpha2)
{
  if (!countryValid(alpha2) || alpha2[2]) return EINVAL;
  if (!piano_wifi_assoc_radio_usable()) return ENXIO;
  uint32_t old = __atomic_load_n(&gCountryAsk, __ATOMIC_ACQUIRE), next = 0;
  do {
    uint32_t serial = ((old >> 16) + 1) & 0xffffu;
    if (!serial) serial = 1;
    next = serial << 16 | uint32_t(uint8_t(alpha2[0])) << 8 | uint8_t(alpha2[1]);
  } while (!__atomic_compare_exchange_n(&gCountryAsk, &old, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
  const uint32_t serial = next >> 16;
  for (uint32_t waited = 0; waited < kCountryAskWaitMs; waited += 20) {
    IOSleep(20);
    const uint32_t answer = __atomic_load_n(&gCountryAnswer, __ATOMIC_ACQUIRE);
    if ((answer >> 16) == serial) return int(answer & 0xffffu);
    if ((__atomic_load_n(&gCountryAsk, __ATOMIC_ACQUIRE) >> 16) != serial) return ECANCELED;   // a newer request replaced it
  }
  uint32_t mine = next;
  (void)__atomic_compare_exchange_n(&gCountryAsk, &mine, serial << 16, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  return ETIMEDOUT;
}

// Boot 10q: the station's power save (wanted: the boot argument, then the sysctl; applied: what the firmware was told for the
// association of `generation`), the firmware's device counters (the last answer) and the rates over a status interval.
volatile uint32_t gPsWanted;
volatile uint32_t gPsIdleMsWanted = kStaPsIdleDefaultMs;
volatile uint32_t gPsTxExitWanted;
volatile uint32_t gIdlePollMsWanted = kTxIdlePollDefaultMs;
TxIdleBackoff gTxIdleBackoff;
StaPsState gPs;
struct VdevCounters {
  bool seen = false;
  uint32_t recordBytes = 0, answers = 0, asked = 0;
  uint32_t beaconSnr = 0, dataSnr = 0, txFrames = 0, rxFrames = 0, retries = 0, failures = 0, rxErrors = 0, rxDiscards = 0,
           notAcked = 0, rtsFail = 0, rtsOk = 0, txRate = 0;
  int32_t beaconRssi = 0;
};
VdevCounters gVdevCounters;

extern "C" int piano_wifi_lqm_snapshot(struct piano_wifi_lqm_snapshot *out)
{
  if (!out) return EINVAL;
  bzero(out, sizeof *out);
  out->version = PIANO_WIFI_LQM_SNAPSHOT_VERSION;
  if (!gProfileLock) return 0;
  IOLockLock(gProfileLock);
  const uint32_t user = gUserControl.read();
  const WifiJoinRequest request = gJoinRequest;
  const uint32_t stationGeneration = gStaProfileGeneration;
  const bool nativeStation = request.consumed && request.generation == stationGeneration;
  const uint32_t nativeResult = request.result(nowMs());
  const bool live = gUserControl.allowed(user) && stationLinkLive() &&
                    (!request.nativeOwner || (nativeStation && nativeResult == 1));
  if (!live || !gSta.vdevUp || !gSta.authorized) {
    IOLockUnlock(gProfileLock);
    return 0;
  }
  const int32_t beacons = gL8.beacon.read();
  const int32_t rssi = beacons ? beacons : gSta.choice.rssi ? gSta.choice.rssi : gSta.choice.net.rssi;
  const VdevCounters &v = gVdevCounters;
  // Pull real noise floor & CCA busy % from the latest channel visit or pdev stats record matching our channel.
  int32_t noise = kNoiseFloorDbm;
  bool noiseValid = false;
  uint8_t cca = 0;
  bool ccaValid = false;
  const uint32_t freq = gSta.choice.freq ? gSta.choice.freq : gSta.choice.net.freq;
  for (int ri = 1; ri >= 0 && !ccaValid; --ri) {
    const ScanRound &sr = gLink.rounds[ri];
    const uint32_t visits = sr.visits <= kChanVisitsMax ? sr.visits : kChanVisitsMax;
    for (uint32_t vi = visits; vi-- > 0;) {
      const ChanVisit &cv = sr.visit[vi];
      if (freq && cv.freq != freq) continue;
      if (!noiseValid && cv.noiseFloor <= -40 && cv.noiseFloor >= -120) {
        noise = cv.noiseFloor;
        noiseValid = true;
      }
      const uint32_t cycles = cv.cycles;
      const uint32_t busy = cv.busy;
      if (cycles > 0) {
        const uint64_t pct = (uint64_t(busy) * 100u) / cycles;
        cca = uint8_t(pct > 100u ? 100u : pct);
        ccaValid = true;
      }
      break;
    }
    if (!ccaValid && sr.stats.seen) {
      if (!noiseValid && sr.stats.noiseFloor <= -40 && sr.stats.noiseFloor >= -120) {
        noise = sr.stats.noiseFloor;
        noiseValid = true;
      }
      const uint32_t cycles = sr.stats.cycles;
      const uint32_t busy = sr.stats.busyCycles;
      if (cycles > 0) {
        const uint64_t pct = (uint64_t(busy) * 100u) / cycles;
        cca = uint8_t(pct > 100u ? 100u : pct);
        ccaValid = true;
      }
    }
  }
  const int32_t rawDataSnr = int32_t(v.dataSnr);
  const int32_t rawBeaconSnr = int32_t(v.beaconSnr);
  int32_t snr = 0;
  bool snrValid = false;
  if (v.seen && rawDataSnr > 0 && rawDataSnr <= 95) {
    snr = rawDataSnr;
    snrValid = true;
  } else if (v.seen && rawBeaconSnr > 0 && rawBeaconSnr <= 95) {
    snr = rawBeaconSnr;
    snrValid = true;
  } else if (rssi > -128 && rssi < -1) {
    snr = rssi > noise ? rssi - noise : 0;
    snrValid = true;
  }
  const PhyMetrics metrics = phyMetrics(gSta.phy, gSta.choice.net);
  out->valid = 1;
  out->rssi_dbm = rssi;
  out->snr_valid = snrValid ? 1 : 0;
  out->snr_db = int16_t(snr);
  out->noise_valid = noiseValid ? 1 : 0;
  out->noise_dbm = int16_t(noise);
  out->cca_valid = ccaValid ? 1 : 0;
  out->cca_percent = cca;
  out->tx_rate_mbps = (v.seen && v.txRate > 0 && v.txRate < 10000000u) ? (v.txRate / 1000u ? v.txRate / 1000u : metrics.rateMbps) : metrics.rateMbps;
  out->rx_rate_mbps = metrics.rateMbps;
  out->tx_frames = v.txFrames;
  out->rx_frames = v.rxFrames;
  out->tx_retries = v.retries;
  out->tx_failures = v.failures;
  out->rx_errors = v.rxErrors;
  IOLockUnlock(gProfileLock);
  return 0;
}
struct RateWindow {
  uint64_t at = 0;
  uint32_t rxBytes = 0, txBytes = 0, rxFrames = 0, txFrames = 0, txAcked = 0, txNotAcked = 0;
};
RateWindow gRates;

void portEnqueue(const uint8_t *message, uint32_t length)
{
  IOLockLock(gPortLock);
  const uint32_t unit = gCtlUnit;
  IOLockUnlock(gPortLock);
  if (!unit || !gCtlRegistered) return;
  // outside the lock: the socket's own lock is taken inside, and a disconnect may be waiting for ours
  if (ctl_enqueuedata(gCtlRef, unit, const_cast<uint8_t *>(message), length, CTL_DATA_EOR) == 0) ++gL8.portOut;
  else ++gL8.portOutFailed;
}

void portResult(uint32_t seq, uint32_t request, int status, uint32_t detail, uint32_t generation)
{
  // called with gPortLock held or not: it takes its own turn on it
  IOLockLock(gPortLock);
  if ((gPortResultHead + 1) % kPortResults != gPortResultTail) {
    gPortResult[gPortResultHead] = PortResult{seq, request, detail, generation, status};
    gPortResultHead = (gPortResultHead + 1) % kPortResults;
  }
  IOLockUnlock(gPortLock);
}

// ---- the port's callbacks (the client's threads) ----
errno_t portConnect(kern_ctl_ref, struct sockaddr_ctl *sac, void **unitinfo)
{
  IOLockLock(gPortLock);
  if (gCtlUnit) {
    ++gCtlRefused;
    IOLockUnlock(gPortLock);
    return EBUSY;
  }
  gCtlUnit = sac ? sac->sc_unit : 0;
  ++gCtlConnects;
  gPortLinkWanted = true;
  IOLockUnlock(gPortLock);
  if (unitinfo) *unitinfo = nullptr;
  return 0;
}

void saePortResetLocked()
{
  netSaeAuthReset(gSaePortAuth);
  gPortAuthDonePending = false;
  gPortAuthDoneSeq = 0;
  gPortAuthDoneReason = 0;
  gPortAuthDoneH2e = false;
  gPortAuthDonePmkidSet = false;
  netdetail::wipe(gPortAuthDonePmkid, sizeof gPortAuthDonePmkid);
}

errno_t portDisconnect(kern_ctl_ref, u_int32_t unit, void *)
{
  IOLockLock(gPortLock);
  if (gCtlUnit == unit) {
    gCtlUnit = 0;
    // Wipe unsent keys and SAE auth payloads and orphan in-flight client seq while preserving live association key state.
    netKeysClientDisconnect(gKeys);
    gPortAuthorizeWanted = gPortLeaveWanted = false;
    saePortResetLocked();
    gPortResultHead = gPortResultTail = 0;
  }
  IOLockUnlock(gPortLock);
  return 0;
}

errno_t portSend(kern_ctl_ref, u_int32_t unit, void *, mbuf_t m, int)
{
  static uint8_t buffer[PIANO_WIFI_8021X_MSG_MAX];   // one client at a time, and its sends come one at a time (gPortLock)
  size_t total = 0;
  for (mbuf_t at = m; at; at = mbuf_next(at)) total += mbuf_len(at);
  IOLockLock(gPortLock);
  if (unit != gCtlUnit || total > sizeof buffer || mbuf_copydata(m, 0, total, buffer) != 0) {
    ++gCtlBadMessages;
    IOLockUnlock(gPortLock);
    mbuf_freem(m);
    return EINVAL;
  }
  mbuf_freem(m);
  NetRequest r = netParseRequest(buffer, uint32_t(total));
  IOLockLock(gNetLock);
  const NetLink link = gNetLink;
  IOLockUnlock(gNetLock);
  const bool allowed = gUserControl.allowed(gUserControl.read());
  const bool assocLive =
      allowed && (link.state == PIANO_WIFI_8021X_STATE_ASSOCIATED || link.state == PIANO_WIFI_8021X_STATE_AUTHORIZED);
  const bool authLive = allowed && link.state == PIANO_WIFI_8021X_STATE_AUTHENTICATING;
  const bool stale = r.kind != kNetReqLinkQuery && r.generation != link.generation;
  int status = 0;
  bool answerNow = true;
  switch (r.kind) {
  case kNetReqEapol: {
    if (!assocLive) status = ENOTCONN;
    else if (stale) status = ESTALE;
    else {
      static uint8_t frame[14 + PIANO_WIFI_8021X_EAPOL_MAX];   // under gPortLock, as the message buffer
      const uint32_t length = netEapolFrame(frame, sizeof frame, link.own, link.bssid, r.pdu, r.pduLength);
      IOLockLock(gTxLock);
      const bool queued = length && netQueuePut(gTxQueue, frame, length, true);
      if (queued) wakeTx();
      IOLockUnlock(gTxLock);
      status = queued ? 0 : ENOBUFS;
    }
    break;
  }
  case kNetReqKey:
    if (!assocLive) status = ENOTCONN;
    else if (stale) status = ESTALE;
    else if (!netKeysOffer(gKeys, r.key, r.seq)) status = EBUSY;
    else answerNow = false;   // the firmware's completion answers it
    break;
  case kNetReqAuthorize:
    if (!assocLive) status = ENOTCONN;
    else if (stale) status = ESTALE;
    else if (gPortAuthorizeWanted) status = EBUSY;
    else {
      gPortAuthorizeWanted = true;
      gPortAuthorizeSeq = r.seq;
      answerNow = false;
    }
    break;
  case kNetReqLeave:
    if (!assocLive && !authLive) status = ENOTCONN;
    else if (stale) status = ESTALE;
    else {
      gPortLeaveWanted = true;
      gPortLeaveSeq = r.seq;
      gPortLeaveReason = r.reason;
      answerNow = false;
    }
    break;
  case kNetReqAuthTx:
    if (!authLive) status = ENOTCONN;
    else if (stale) status = ESTALE;
    else if (!netSaeAuthPush(gSaePortAuth, r.seq, r.authBody, r.authBodyLength)) status = EBUSY;
    else answerNow = false;
    break;
  case kNetReqAuthDone:
    if (!authLive) status = ENOTCONN;
    else if (stale) status = ESTALE;
    else if (gPortAuthDonePending) status = EBUSY;
    else {
      gPortAuthDonePending = true;
      gPortAuthDoneSeq = r.seq;
      gPortAuthDoneReason = r.reason;
      gPortAuthDoneH2e = (r.flags & PIANO_WIFI_AUTH_DONE_H2E) != 0;
      gPortAuthDonePmkidSet = r.pmkidSet;
      if (r.pmkidSet) netdetail::copy(gPortAuthDonePmkid, r.pmkid, sizeof gPortAuthDonePmkid);
      else netdetail::wipe(gPortAuthDonePmkid, sizeof gPortAuthDonePmkid);
      answerNow = false;
    }
    break;
  case kNetReqLinkQuery:
    gPortLinkWanted = true;
    answerNow = false;
    break;
  default:
    ++gCtlBadMessages;
    status = r.error ? r.error : EINVAL;
    break;
  }
  netWipeRequest(r);
  for (volatile uint8_t *at = buffer; at < buffer + sizeof buffer; ++at) *at = 0;   // a key's bytes do not stay in it
  IOLockUnlock(gPortLock);
  // EAPOL_TX and AUTH_TX are answered only when refused
  if (answerNow && !(r.kind == kNetReqEapol && status == 0)) portResult(r.seq, r.type, status, 0, link.generation);
  return 0;
}

void portRegister()
{
  gPortLock = IOLockAlloc();
  if (!gPortLock) return;
  kern_ctl_reg reg;
  bzero(&reg, sizeof reg);
  strlcpy(reg.ctl_name, PIANO_WIFI_8021X_CONTROL, sizeof reg.ctl_name);
  reg.ctl_flags = CTL_FLAG_PRIVILEGED;
  reg.ctl_recvsize = 64 * 1024;   // a burst of EAPOL frames and LINK messages waits there for the client
  reg.ctl_sendsize = 8 * 1024;
  reg.ctl_connect = portConnect;
  reg.ctl_disconnect = portDisconnect;
  reg.ctl_send = portSend;
  const errno_t rc = ctl_register(&reg, &gCtlRef);
  gCtlRegistered = rc == 0;
  note("level 8: the 802.1X port (the kernel control %s, root only, one client): %s", PIANO_WIFI_8021X_CONTROL,
       gCtlRegistered ? "registered" : "NOT registered");
  if (!gCtlRegistered) note("level 8: ctl_register refused it (%d): the WPA2 handshake has no way in", rc);
}

// ---- en0's side (PianoWifiEthernet's threads) ----
void netLinkSnapshot(uint32_t state, bool txEapol, bool txData)
{
  IOLockLock(gNetLock);
  gNetLink.state = state;
  gNetLink.txEapol = txEapol;
  gNetLink.txData = txData;
  IOLockUnlock(gNetLock);
}

// en0's link, told on the ladder's thread (and once by the attach itself).
void netTellLink(bool up)
{
  if (!gNetCallLock) return;
  IOLockLock(gNetCallLock);
  IOLockLock(gNetLock);
  const bool attached = gNetAttached;
  const piano_wifi_net_client client = gNetClient;
  uint8_t mac[6];
  for (unsigned i = 0; i < 6; ++i) mac[i] = gNetLink.own[i];
  IOLockUnlock(gNetLock);
  if (attached && client.link) client.link(client.ctx, up ? 1 : 0, mac);
  gNetToldUp = up;
  gNetToldAny = true;
  IOLockUnlock(gNetCallLock);
}

}  // namespace

extern "C" int piano_wifi_net_attach(const struct piano_wifi_net_client *client)
{
  return piano_wifi_net_attach_queue(client, nullptr);
}

extern "C" int piano_wifi_net_attach_queue(const struct piano_wifi_net_client *client, piano_wifi_queue_handler handler)
{
  if (!client || client->version != PIANO_WIFI_NET_VERSION || !client->input || !client->link) return EINVAL;
  if (!gTxLock || !gNetLock || !gNetCallLock) return ENODEV;
  IOLockLock(gNetCallLock);
  IOLockLock(gNetLock);
  if (gNetAttached) {
    IOLockUnlock(gNetLock);
    IOLockUnlock(gNetCallLock);
    return EBUSY;
  }
  gQueueHandler = handler;
  gNetClient = *client;
  gNetAttached = true;
  const bool up = gNetLink.txData;
  uint8_t mac[6];
  for (unsigned i = 0; i < 6; ++i) mac[i] = gNetLink.own[i];
  IOLockUnlock(gNetLock);
  client->link(client->ctx, up ? 1 : 0, mac);
  IOLockUnlock(gNetCallLock);
  return 0;
}

extern "C" void piano_wifi_net_detach(void *ctx)
{
  if (!gNetLock || !gNetCallLock) return;
  IOLockLock(gNetCallLock);   // no callback runs once this is held
  IOLockLock(gNetLock);
  if (gNetAttached && gNetClient.ctx == ctx) {
    gQueueHandler = nullptr;
    gRxCsumHandler = nullptr;
    gNetAttached = false;
    gNetClient = piano_wifi_net_client{};
  }
  IOLockUnlock(gNetLock);
  IOLockUnlock(gNetCallLock);
}

template <class Copy>
static int offerFrame(void *ctx, uint32_t length, bool retry, Copy copy, uint32_t csumFlags = 0)
{
  if (length < 14 || length > PIANO_WIFI_NET_FRAME_MAX) {
    __atomic_add_fetch(&gNetSendSize, 1u, __ATOMIC_RELAXED);
    return EMSGSIZE;
  }
  if (!gNetLock || !gTxLock) return ENETDOWN;
  IOLockLock(gTxLock);
  IOLockLock(gNetLock);
  const bool open = gNetLink.txData && gUserControl.allowed(gUserControl.read()) &&
                    (!ctx || (gNetAttached && gNetClient.ctx == ctx));
  IOLockUnlock(gNetLock);
  const NetOffer result = netOffer(gTxQueue, open, false, retry, length, copy, csumFlags);
  if (result == NetOffer::queued) {
    // Sample accepted data and the outstanding data depth under one lock.
    __atomic_add_fetch(&gNetSendOk, 1u, __ATOMIC_RELAXED);
    wakeTx();
  }
  if (result == NetOffer::retry) ++gTxStalls;
  IOLockUnlock(gTxLock);
  switch (result) {
  case NetOffer::queued: return 0;
  case NetOffer::down: __atomic_add_fetch(&gNetSendDown, 1u, __ATOMIC_RELAXED); return ENETDOWN;
  case NetOffer::full: __atomic_add_fetch(&gNetSendFull, 1u, __ATOMIC_RELAXED); return ENOBUFS;
  case NetOffer::retry: return EAGAIN;
  case NetOffer::badFrame: __atomic_add_fetch(&gNetSendSize, 1u, __ATOMIC_RELAXED); return EMSGSIZE;
  }
  return EINVAL;
}

extern "C" void piano_wifi_net_set_rx_csum(void *ctx, piano_wifi_rx_csum_handler handler)
{
  if (!gNetLock || !gNetCallLock) return;
  IOLockLock(gNetCallLock);
  IOLockLock(gNetLock);
  if (gNetAttached && gNetClient.ctx == ctx) gRxCsumHandler = handler;
  IOLockUnlock(gNetLock);
  IOLockUnlock(gNetCallLock);
}

extern "C" uint32_t piano_wifi_net_offload_flags(void)
{
  uint32_t flags = 0;
  if (gArgs.csum) flags |= PIANO_WIFI_OFFLOAD_CSUM;
  if (gArgs.tso && gArgs.csum) flags |= PIANO_WIFI_OFFLOAD_TSO;
  return flags;
}

extern "C" int piano_wifi_net_send(const uint8_t *frame, uint32_t length)
{
  if (!frame) return EMSGSIZE;
  return offerFrame(nullptr, length, false, [&](NetFrame &f) {
    netdetail::copy(f.bytes, frame, length);
    return true;
  });
}

extern "C" int piano_wifi_net_send_mbuf(void *ctx, mbuf_t packet, uint32_t length, int can_retry)
{
  return piano_wifi_net_send_mbuf_csum(ctx, packet, length, can_retry, 0);
}

extern "C" int piano_wifi_net_send_mbuf_csum(void *ctx, mbuf_t packet, uint32_t length, int can_retry, uint32_t csum_flags)
{
  if (!ctx || !packet) return EINVAL;
  const uint32_t flags = gArgs.csum ? (csum_flags & PIANO_WIFI_CSUM_ALL) : 0u;
  return offerFrame(ctx, length, can_retry != 0, [&](NetFrame &f) {
    return mbuf_copydata(packet, 0, length, f.bytes) == 0;
  }, flags);
}

extern "C" int piano_wifi_request_scan(uint32_t directed, uint32_t scan_type, uint32_t *out_seq)
{
  if (!__atomic_load_n(&gRadioUsable, __ATOMIC_ACQUIRE) || gUserControl.radioStop()) return ENXIO;
  if (gArgs.level < 6) return ENOTSUP;
  __atomic_store_n(&gScanReqDirected, directed, __ATOMIC_RELEASE);
  __atomic_store_n(&gScanReqType, scan_type, __ATOMIC_RELEASE);
  uint32_t seq = __atomic_add_fetch(&gScanReqSeq, 1u, __ATOMIC_ACQ_REL);
  if (!seq) seq = __atomic_add_fetch(&gScanReqSeq, 1u, __ATOMIC_ACQ_REL);
  if (out_seq) *out_seq = seq;
  wakeBgScan();
  return 0;
}

extern "C" uint32_t piano_wifi_scan_done_seq(void)
{
  return __atomic_load_n(&gScanReqDoneSeq, __ATOMIC_ACQUIRE);
}

extern "C" int piano_wifi_request_name_scan(const uint8_t (*names)[32], const uint8_t *lengths, uint32_t count,
                                            uint32_t *out_seq)
{
  if (!out_seq || count > kScanNamesMax || (count && (!names || !lengths))) return EINVAL;
  for (uint32_t k = 0; k < count; ++k)
    if (!lengths[k] || lengths[k] > kSsidMax) return EINVAL;
  if (!gProfileLock || !__atomic_load_n(&gRadioUsable, __ATOMIC_ACQUIRE) || gUserControl.radioStop()) return ENXIO;
  if (gArgs.level < 6) return ENOTSUP;
  IOLockLock(gProfileLock);
  *out_seq = liveAskAdd(gLive, names, lengths, count);
  IOLockUnlock(gProfileLock);
  wakeBgScan();
  return 0;
}

extern "C" uint32_t piano_wifi_name_scan_done_seq(int *out_result)
{
  if (!gProfileLock) return 0;
  IOLockLock(gProfileLock);
  const uint32_t serial = gLive.answered;
  if (out_result) *out_result = gLive.result;
  IOLockUnlock(gProfileLock);
  return serial;
}

namespace {

void netRegister()
{
  gNetLock = IOLockAlloc();
  gNetCallLock = IOLockAlloc();
  gTxLock = IOLockAlloc();
}

// ============================================================== AWDL radio bridge (PianoWifiRadio.h)
// Default on (Z66 live-verified); piano-wifi-awdl=0 keeps en0 on the unchanged station-only path with no AWDL allocations.
// en0 follows the unchanged station path. All WMI/HTT/TCL hardware operations stay on PianoWifi's ladder thread.
// Lock order: gAwdlCallLock (callback serialization) -> {gAwdlTxLock, gTxLock} (disjoint leaf locks).
constexpr uint32_t kAwdlInboxDataCap = 16;

struct AwdlInbox {
  bool configPending = false;
  piano_wifi_awdl_config config{};
  bool tmplPending = false;
  uint8_t tmpl[PIANO_WIFI_AWDL_MAX_TEMPLATE] = {};
  uint32_t tmplLen = 0;
  uint32_t tmplIntervalMs = kAwdlDefaultSyncIntervalMs;
  bool mifPending = false;
  uint8_t mif[PIANO_WIFI_AWDL_MAX_TEMPLATE] = {};
  uint32_t mifLen = 0;
  uint32_t mifIntervalMs = kAwdlDefaultSyncIntervalMs;
  AwdlPeerCmd peerQ[kAwdlPeerCmdQueueCap];
  uint32_t peerHead = 0, peerCount = 0;
  AwdlActionItem actionQ[kAwdlActionQueueCap];
  uint32_t actionHead = 0, actionCount = 0;
  AwdlDataItem dataQ[kAwdlInboxDataCap];
  uint32_t dataHead = 0, dataCount = 0;
  uint32_t inboxDataDrop = 0;
  bool radioReadySnap = false;
  uint8_t staMacSnap[6] = {};
};

IOLock *gAirLinkCreateLock;
piano_wifi_airlink_create_fn gAirLinkCreateFn;
void *gAirLinkCreateCtx;

IOLock *gAwdlCallLock;
IOLock *gAwdlTxLock;
bool gAwdlAttached;
piano_wifi_awdl_ops gAwdlOps;
void *gAwdlCtx;
WifiAwdlBridge *gAwdlBridge;
AwdlInbox *gAwdlInbox;
bool gAwdlDmaFailed;   // this radio pass could not give AWDL its DMA
uint64_t gAwdlLastPropMs;
uint32_t gAwdlLastPropState = 0xffffffffu;

void awdlWakeLadder()
{
  if (!gTxLock) return;
  IOLockLock(gTxLock);
  gAwdlWorkPending = true;
  if (gTxWaiting) IOLockWakeup(gTxLock, &gTxQueue, true);
  IOLockUnlock(gTxLock);
}

void awdlRegister()
{
  if (!gArgs.awdl) return;
  if (!gAirLinkCreateLock) gAirLinkCreateLock = IOLockAlloc();
  if (!gAwdlCallLock) gAwdlCallLock = IOLockAlloc();
  if (!gAwdlTxLock) gAwdlTxLock = IOLockAlloc();
  if (!gAwdlBridge) {
    void *mem = IOMallocZeroData(sizeof(WifiAwdlBridge));
    if (mem) gAwdlBridge = ::new (mem) WifiAwdlBridge();
  }
  if (!gAwdlInbox) {
    void *mem = IOMallocZeroData(sizeof(AwdlInbox));
    if (mem) gAwdlInbox = ::new (mem) AwdlInbox();
  }
}

int awdlIoSendWmi(void *, const uint8_t *buf, uint32_t len)
{
  // Never starve STA (en0) control WMI when only 1 HTC credit remains and STA has a command queued.
  if (gSta.outLength && gLink.endpoint > 0 && gLink.endpoint < int(kHtcEndpoints) &&
      gLink.htc.ep[gLink.endpoint].credits <= 1) {
    return 0;
  }
  return linkSendWmi(gLink, buf, len);
}

void awdlIoChannelChanged(void *, uint32_t freqMhz, uint8_t ch, uint8_t bwMhz)
{
  if (!gAwdlCallLock) return;
  IOLockLock(gAwdlCallLock);
  if (gAwdlAttached && gAwdlOps.channel_changed) gAwdlOps.channel_changed(gAwdlCtx, freqMhz, ch, bwMhz);
  IOLockUnlock(gAwdlCallLock);
}

void awdlIoPeerState(void *, const uint8_t mac[6], bool active)
{
  if (!gAwdlCallLock) return;
  IOLockLock(gAwdlCallLock);
  if (gAwdlAttached && gAwdlOps.peer_state) gAwdlOps.peer_state(gAwdlCtx, mac, active ? 1 : 0);
  IOLockUnlock(gAwdlCallLock);
}

void awdlIoRxAction(void *, const piano_wifi_awdl_rx_action *meta, const uint8_t *frame, uint32_t len)
{
  if (!gAwdlCallLock) return;
  IOLockLock(gAwdlCallLock);
  if (gAwdlAttached && gAwdlOps.rx_action) gAwdlOps.rx_action(gAwdlCtx, meta, frame, len);
  IOLockUnlock(gAwdlCallLock);
}

void awdlIoRxData(void *, const piano_wifi_awdl_rx_data *meta, const uint8_t *payload, uint32_t len)
{
  if (!gAwdlCallLock) return;
  IOLockLock(gAwdlCallLock);
  if (gAwdlAttached && gAwdlOps.rx_data) gAwdlOps.rx_data(gAwdlCtx, meta, payload, len);
  IOLockUnlock(gAwdlCallLock);
}

bool awdlIoSetRxFilter(void *, uint32_t radio, bool awdlRx)
{
  if (!gL8.on || !gL8.selectionSent || radio >= kRxRadios) return false;
  uint8_t m[kHttRxSelectionKiwiWords * 4];
  HttRxSelMode mode = HttRxSelMode(gArgs.l6rxsel);
  if (mode == HttRxSelMode::Off) mode = HttRxSelMode::Port72;
  // 待对照 muyu 实时 FDT/厂商模块核实: confirm WCN7850 Kiwi112 accepts dynamic HTT 0x0c updates with kHttRxSelDataAwdl.
  const uint32_t n = httBuildRxSelectionForMode(m, sizeof m, radio, mode, awdlRx);
  return n && linkSendHtt(gLink, m, n) == 1;
}

AwdlBridgeIo awdlBridgeIo()
{
  AwdlBridgeIo io;
  io.sendWmi = awdlIoSendWmi;
  io.onChannelChanged = awdlIoChannelChanged;
  io.onPeerState = awdlIoPeerState;
  io.onRxAction = awdlIoRxAction;
  io.onRxData = awdlIoRxData;
  io.setRxFilter = awdlIoSetRxFilter;
  return io;
}

__attribute__((noinline)) bool awdlWmiEvent(uint32_t id, const uint8_t *payload, uint32_t length, uint64_t now)
{
  if (!gAwdlBridge) return false;
  const AwdlBridgeIo io = awdlBridgeIo();
  return gAwdlBridge->onWmiEvent(id, payload, length, nowUs(), &io, now);
}

__attribute__((noinline)) bool awdlMgmtTxComplete(const MgmtTxComplete &c, uint64_t now)
{
  if (!gAwdlBridge) return false;
  return gAwdlBridge->onMgmtTxComplete(c, now);
}

__attribute__((noinline)) void awdlDrainInbox()
{
  if (!gAwdlBridge || !gAwdlInbox || !gAwdlTxLock) return;
  IOLockLock(gAwdlTxLock);
  if (gAwdlInbox->configPending) {
    gAwdlBridge->setDesiredConfig(gAwdlInbox->config);
    gAwdlInbox->configPending = false;
  }
  if (gAwdlInbox->tmplPending) {
    gAwdlBridge->setSyncTemplate(gAwdlInbox->tmpl, gAwdlInbox->tmplLen, gAwdlInbox->tmplIntervalMs);
    gAwdlInbox->tmplPending = false;
  }
  if (gAwdlInbox->mifPending) {
    gAwdlBridge->setMifTemplate(gAwdlInbox->mif, gAwdlInbox->mifLen, gAwdlInbox->mifIntervalMs);
    gAwdlInbox->mifPending = false;
  }
  while (gAwdlInbox->peerCount > 0) {
    const AwdlPeerCmd &c = gAwdlInbox->peerQ[gAwdlInbox->peerHead];
    if (!gAwdlBridge->enqueuePeerCmd(c.add, c.mac, c.flags)) break;
    gAwdlInbox->peerHead = (gAwdlInbox->peerHead + 1) % kAwdlPeerCmdQueueCap;
    --gAwdlInbox->peerCount;
  }
  while (gAwdlInbox->actionCount > 0) {
    const AwdlActionItem &a = gAwdlInbox->actionQ[gAwdlInbox->actionHead];
    if (!gAwdlBridge->enqueueAction(a.frame, a.length, a.freqMhz)) break;
    gAwdlInbox->actionHead = (gAwdlInbox->actionHead + 1) % kAwdlActionQueueCap;
    --gAwdlInbox->actionCount;
  }
  while (gAwdlInbox->dataCount > 0 && gAwdlBridge->dataCount < kAwdlDataQueueCap) {
    const AwdlDataItem &d = gAwdlInbox->dataQ[gAwdlInbox->dataHead];
    if (!gAwdlBridge->enqueueData(d.dstMac, d.etherType, d.payload, d.length)) break;
    gAwdlInbox->dataHead = (gAwdlInbox->dataHead + 1) % kAwdlInboxDataCap;
    --gAwdlInbox->dataCount;
  }
  if (gAwdlInbox->inboxDataDrop) {
    gAwdlBridge->stats.tx_data_drop += gAwdlInbox->inboxDataDrop;
    gAwdlInbox->inboxDataDrop = 0;
  }
  IOLockUnlock(gAwdlTxLock);
}

bool awdlInUse()
{
  return gAwdlBridge && (gAwdlBridge->state != AwdlState::Off || gAwdlBridge->desiredEnabled);
}

__attribute__((noinline)) void awdlPublishProperty(IOService *owner, uint64_t now, bool force)
{
  if (!owner || !gAwdlBridge) return;
  const uint32_t st = uint32_t(gAwdlBridge->state);
  if (gAwdlLastPropState == 0xffffffffu && !awdlInUse()) return;
  const bool stateChanged = (st != gAwdlLastPropState);
  if (!force && !stateChanged && now < gAwdlLastPropMs + 2000u) return;
  gAwdlLastPropState = st;
  gAwdlLastPropMs = now;
  const piano_wifi_awdl_stats &s = gAwdlBridge->stats;
  char line[416];
  snprintf(line, sizeof line,
           "state=%u.%u up=%u type=%u freq=%u st=%u peers=%u tsf=%u rx_act=%u tx_act=%u/%u(to=%u,st=%u) rx_data=%u(snap=%u,amsdu=%u) tx_data=%u/%u(ok=%u,er=%u,rt=%u,fw=%u,r=%#x) td=%u rxf=%#x dp=rxd:%u/reo:%u/err:%u/rxe:%u ed=%u/%u/%u(c=%u/%u,p=%u,e=%u,d=%u,l=%u,i13=%#x,fc=%#x) lr=%u/%u",
           st, unsigned(gAwdlBridge->subStep), s.vdev_up, s.vdev_type, s.freq_mhz, s.last_start_status, s.peers_active,
           s.hw_tsf_seen, s.rx_action, s.tx_action_ok, s.tx_action_err, s.tx_action_timeout, s.last_tx_act_status,
           s.rx_data, s.rx_rfc1042_stripped, gAwdlBridge->rxAmsduSubframes, s.tx_data_ok, s.tx_data_drop,
           s.tx_data_tqm_ok, s.tx_data_tqm_err, gAwdlBridge->txDataRetries, s.tx_data_fw_rel, s.last_tx_data_reason,
           s.teardowns, unsigned(gAwdlBridge->rxFilterMask),
           gDpPtr ? gDp.st.relBySource[kDpRelSrcRxdma] : 0u, gDpPtr ? gDp.st.relBySource[kDpRelSrcReo] : 0u,
           gHttPlanned ? gHtt.errorsSeen : 0u, gDpPtr ? gDp.st.rxErrors : 0u,
           gDpPtr ? gDp.st.errDstDelivered : 0u, gDpPtr ? gDp.st.errDstLinks : 0u,
           gDpPtr ? gDp.st.errDstBufRecycled : 0u, gDpPtr ? gDp.st.errDstCoalesced : 0u,
           gDpPtr ? gDp.st.errDstCoalesceDrop : 0u, gDpPtr ? gDp.st.lastErrDstPush : 0u,
           gDpPtr ? gDp.st.lastErrDstCode : 0u, gDpPtr ? gDp.st.lastErrDstDecap : 0u,
           gDpPtr ? gDp.st.lastErrDstLen : 0u, gDpPtr ? gDp.st.lastErrDstInfo13 : 0u,
           gDpPtr ? gDp.st.lastErrDstFc : 0u, gDpPtr ? gDp.st.excLinksReturned : 0u,
           gDpPtr ? gDp.st.excSw2WbmFull : 0u);
  owner->setProperty("piano-awdl", line);
  if (stateChanged) note("level 8: AWDL %s", line);
}

__attribute__((noinline)) void awdlTurn(IOService *owner, uint64_t now)
{
  if (!gAwdlBridge || !gAwdlInbox || !gAwdlTxLock) return;
  awdlDrainInbox();
  if (gAwdlBridge->desiredEnabled && !gAwdlBridge->dmaReady && !gAwdlDmaFailed && !gAwdlBridge->initDma(gArena)) {
    gAwdlDmaFailed = true;
    note("level 8: AWDL DMA allocation failed (arena %u/%u)", gArena.used, gArena.bytes);
  }
  const AwdlBridgeIo io = awdlBridgeIo();
  gAwdlBridge->step(io, now, nowUs(), gHttPlanned ? &gHtt : nullptr);
  awdlPublishProperty(owner, now, false);
}

__attribute__((noinline)) void awdlRadioUp(IOService *owner, uint32_t chains)
{
  if (!gAwdlBridge || !gAwdlInbox || !gAwdlCallLock || !gAwdlTxLock) return;
  gAwdlDmaFailed = false;
  gAwdlBridge->setRadioReady(true, chains, kWmiPdevIdSoc);
  IOLockLock(gAwdlCallLock);
  IOLockLock(gAwdlTxLock);
  gAwdlInbox->radioReadySnap = true;
  for (unsigned i = 0; i < 6; ++i) gAwdlInbox->staMacSnap[i] = gLink.vdevMac[i];
  const uint8_t mac[6] = {gLink.vdevMac[0], gLink.vdevMac[1], gLink.vdevMac[2],
                          gLink.vdevMac[3], gLink.vdevMac[4], gLink.vdevMac[5]};
  IOLockUnlock(gAwdlTxLock);
  if (gAwdlAttached && gAwdlOps.radio_state) gAwdlOps.radio_state(gAwdlCtx, 1, mac);
  IOLockUnlock(gAwdlCallLock);
  awdlPublishProperty(owner, nowMs(), true);
}

__attribute__((noinline)) void awdlShutdownBounded(IOService *owner, uint32_t maxMs,
                                                    uint32_t stepTimeoutMs = kAwdlStepTimeoutMs,
                                                    bool urgentSleepQuiesce = false)
{
  if (!gAwdlBridge || !gAwdlInbox || !gAwdlCallLock || !gAwdlTxLock) return;
  if (gAwdlBridge->state != AwdlState::Off) {
    gLink.hook = awdlOnlyHook;
    const uint32_t boundMs = urgentSleepQuiesce && maxMs > kAwdlSleepQuiesceBudgetMs ? kAwdlSleepQuiesceBudgetMs : maxMs;
    const uint64_t deadline = nowMs() + boundMs;
    if (urgentSleepQuiesce) gAwdlBridge->beginSleepQuiesce(nowMs());
    else gAwdlBridge->beginShutdown(nowMs(), stepTimeoutMs);
    while (gAwdlBridge->state != AwdlState::Off && nowMs() < deadline) {
      if (gLink.step == kLinkStopped || mhiHealth(gMhiIo, gBoot.bhi).dead()) break;
      const uint64_t now = nowMs();
      linkRun(gLink, now);
      if (gDpPlanned && gDpPtr && gDp.programmed) {
        dpAwdlRx(gDp, true);
        dpPollAwdl(gDp, gChipIo, [](DpRxKind, const DpRxMeta &, const uint8_t *, uint32_t) {}, false);
      }
      awdlTurn(owner, now);
      if (gAwdlBridge->state == AwdlState::Off) break;
      IOSleep(urgentSleepQuiesce ? 1 : 2);
    }
    if (urgentSleepQuiesce && gAwdlBridge->state != AwdlState::Off) {
      awdlTurn(owner, nowMs());
    }
  }
  gAwdlBridge->setRadioReady(false, 0, 0);
  IOLockLock(gAwdlCallLock);
  IOLockLock(gAwdlTxLock);
  gAwdlInbox->radioReadySnap = false;
  IOLockUnlock(gAwdlTxLock);
  static const uint8_t kZeroMac[6] = {};
  if (gAwdlAttached && gAwdlOps.radio_state) gAwdlOps.radio_state(gAwdlCtx, 0, kZeroMac);
  IOLockUnlock(gAwdlCallLock);
  awdlPublishProperty(owner, nowMs(), true);
}

bool awdlNeedsFastWake()
{
  if (!gAwdlBridge) return false;
  if (gAwdlBridge->needsFastWake()) return true;
  if (gAwdlInbox && gAwdlTxLock) {
    IOLockLock(gAwdlTxLock);
    const bool dataCanDrain = gAwdlInbox->dataCount > 0 && gAwdlBridge->dataCount < kAwdlDataQueueCap;
    const bool pending = gAwdlInbox->configPending || gAwdlInbox->tmplPending || gAwdlInbox->mifPending ||
                         gAwdlInbox->peerCount > 0 || gAwdlInbox->actionCount > 0 || dataCanDrain;
    IOLockUnlock(gAwdlTxLock);
    if (pending) return true;
  }
  return false;
}

}  // namespace

extern "C" int piano_wifi_airlink_register_create(piano_wifi_airlink_create_fn fn, void *ctx)
{
  if (!gArgs.awdl || !gAirLinkCreateLock) return ENODEV;
  if (!fn) return EINVAL;
  IOLockLock(gAirLinkCreateLock);
  if (gAirLinkCreateFn) {
    IOLockUnlock(gAirLinkCreateLock);
    return EBUSY;
  }
  gAirLinkCreateFn = fn;
  gAirLinkCreateCtx = ctx;
  IOLockUnlock(gAirLinkCreateLock);
  return 0;
}

extern "C" void piano_wifi_airlink_unregister_create(void *ctx)
{
  if (!gAirLinkCreateLock) return;
  IOLockLock(gAirLinkCreateLock);
  if (gAirLinkCreateCtx == ctx) {
    gAirLinkCreateFn = nullptr;
    gAirLinkCreateCtx = nullptr;
  }
  IOLockUnlock(gAirLinkCreateLock);
}

extern "C" int piano_wifi_airlink_available(void)
{
  if (!gArgs.awdl || !gAirLinkCreateLock) return 0;
  IOLockLock(gAirLinkCreateLock);
  const int avail = gAirLinkCreateFn != nullptr ? 1 : 0;
  IOLockUnlock(gAirLinkCreateLock);
  return avail;
}

extern "C" int piano_wifi_airlink_request_create(const char *parent, const uint8_t mac[6], uint32_t role)
{
  if (!gArgs.awdl || !gAirLinkCreateLock) return ENODEV;
  if (!parent || !mac) return EINVAL;
  IOLockLock(gAirLinkCreateLock);
  const int rc = gAirLinkCreateFn ? gAirLinkCreateFn(gAirLinkCreateCtx, parent, mac, role) : ENODEV;
  IOLockUnlock(gAirLinkCreateLock);
  return rc;
}

extern "C" int piano_wifi_awdl_attach(const struct piano_wifi_awdl_ops *ops, void *ctx)
{
  if (!gArgs.awdl || !gAwdlCallLock || !gAwdlTxLock || !gAwdlInbox) return ENODEV;
  if (!ops || ops->version != PIANO_WIFI_AWDL_VERSION) return EINVAL;
  IOLockLock(gAwdlCallLock);
  if (gAwdlAttached) {
    IOLockUnlock(gAwdlCallLock);
    return EBUSY;
  }
  gAwdlOps = *ops;
  gAwdlCtx = ctx;
  gAwdlAttached = true;
  IOLockLock(gAwdlTxLock);
  const bool ready = gAwdlInbox->radioReadySnap;
  uint8_t mac[6];
  for (unsigned i = 0; i < 6; ++i) mac[i] = gAwdlInbox->staMacSnap[i];
  IOLockUnlock(gAwdlTxLock);
  if (gAwdlOps.radio_state) gAwdlOps.radio_state(gAwdlCtx, ready ? 1 : 0, mac);
  IOLockUnlock(gAwdlCallLock);
  return 0;
}

extern "C" void piano_wifi_awdl_detach(void *ctx)
{
  if (!gAwdlCallLock) return;
  IOLockLock(gAwdlCallLock);
  const bool owned = gAwdlAttached && gAwdlCtx == ctx;
  if (owned) {
    gAwdlAttached = false;
    gAwdlCtx = nullptr;
    bzero(&gAwdlOps, sizeof gAwdlOps);
  }
  IOLockUnlock(gAwdlCallLock);
  if (!owned) return;
  if (gAwdlTxLock && gAwdlInbox) {
    IOLockLock(gAwdlTxLock);
    bzero(&gAwdlInbox->config, sizeof gAwdlInbox->config);
    gAwdlInbox->config.enabled = 0;
    gAwdlInbox->configPending = true;
    IOLockUnlock(gAwdlTxLock);
    awdlWakeLadder();
  }
}

extern "C" int piano_wifi_awdl_configure(const struct piano_wifi_awdl_config *cfg)
{
  if (!gArgs.awdl || !gAwdlTxLock || !gAwdlInbox || !cfg) return gArgs.awdl ? EINVAL : ENODEV;
  IOLockLock(gAwdlTxLock);
  gAwdlInbox->config = *cfg;
  gAwdlInbox->configPending = true;
  IOLockUnlock(gAwdlTxLock);
  awdlWakeLadder();
  return 0;
}

extern "C" int piano_wifi_awdl_set_sync_template(const uint8_t *frame, uint32_t length, uint32_t interval_ms)
{
  if (!gArgs.awdl || !gAwdlTxLock || !gAwdlInbox) return ENODEV;
  if (length && (!frame || length > PIANO_WIFI_AWDL_MAX_TEMPLATE)) return EINVAL;
  IOLockLock(gAwdlTxLock);
  if (length) __builtin_memcpy(gAwdlInbox->tmpl, frame, length);
  gAwdlInbox->tmplLen = length;
  gAwdlInbox->tmplIntervalMs = interval_ms;
  gAwdlInbox->tmplPending = true;
  IOLockUnlock(gAwdlTxLock);
  awdlWakeLadder();
  return 0;
}

extern "C" int piano_wifi_awdl_set_mif_template(const uint8_t *frame, uint32_t length, uint32_t interval_ms)
{
  if (!gArgs.awdl || !gAwdlTxLock || !gAwdlInbox) return ENODEV;
  if (length && (!frame || length > PIANO_WIFI_AWDL_MAX_TEMPLATE)) return EINVAL;
  IOLockLock(gAwdlTxLock);
  if (length) __builtin_memcpy(gAwdlInbox->mif, frame, length);
  gAwdlInbox->mifLen = length;
  gAwdlInbox->mifIntervalMs = interval_ms;
  gAwdlInbox->mifPending = true;
  IOLockUnlock(gAwdlTxLock);
  awdlWakeLadder();
  return 0;
}

extern "C" int piano_wifi_awdl_add_peer(const uint8_t mac[6], uint32_t flags)
{
  if (!gArgs.awdl || !gAwdlTxLock || !gAwdlInbox || !mac) return gArgs.awdl ? EINVAL : ENODEV;
  IOLockLock(gAwdlTxLock);
  if (gAwdlInbox->peerCount >= kAwdlPeerCmdQueueCap) {
    IOLockUnlock(gAwdlTxLock);
    return ENOBUFS;
  }
  AwdlPeerCmd &c = gAwdlInbox->peerQ[(gAwdlInbox->peerHead + gAwdlInbox->peerCount) % kAwdlPeerCmdQueueCap];
  c.add = true;
  for (unsigned i = 0; i < 6; ++i) c.mac[i] = mac[i];
  c.flags = flags;
  ++gAwdlInbox->peerCount;
  IOLockUnlock(gAwdlTxLock);
  awdlWakeLadder();
  return 0;
}

extern "C" int piano_wifi_awdl_send_action(const uint8_t *frame, uint32_t length, uint32_t freq_mhz)
{
  if (!gArgs.awdl || !gAwdlTxLock || !gAwdlInbox || !frame || length < 24 || length > PIANO_WIFI_AWDL_MAX_ACTION)
    return gArgs.awdl ? EINVAL : ENODEV;
  IOLockLock(gAwdlTxLock);
  if (gAwdlInbox->actionCount >= kAwdlActionQueueCap) {
    IOLockUnlock(gAwdlTxLock);
    return ENOBUFS;
  }
  AwdlActionItem &a = gAwdlInbox->actionQ[(gAwdlInbox->actionHead + gAwdlInbox->actionCount) % kAwdlActionQueueCap];
  a.freqMhz = freq_mhz;
  a.length = uint16_t(length);
  __builtin_memcpy(a.frame, frame, length);
  ++gAwdlInbox->actionCount;
  IOLockUnlock(gAwdlTxLock);
  awdlWakeLadder();
  return 0;
}

extern "C" int piano_wifi_awdl_send_data(const uint8_t dst_mac[6], uint16_t ether_type, const uint8_t *payload, uint32_t length)
{
  if (!gArgs.awdl || !gAwdlTxLock || !gAwdlInbox || !dst_mac || length > PIANO_WIFI_AWDL_MAX_PAYLOAD || (length && !payload))
    return gArgs.awdl ? EINVAL : ENODEV;
  const bool bgIcmpv6 = AwdlCoexPolicy::isBackgroundIcmpv6NdpMldPayload(ether_type, payload, length);
  IOLockLock(gAwdlTxLock);
  // ICMPv6 NDP/MLD wake protection: never wake an idle/off AWDL bridge for background RS/RA/NS/NA/MLD traffic.
  if (bgIcmpv6 && !gAwdlInbox->config.enabled && !gAwdlInbox->configPending) {
    IOLockUnlock(gAwdlTxLock);
    if (gAwdlBridge) __atomic_fetch_add(&gAwdlBridge->icmpv6NdpMldIgnored, 1u, __ATOMIC_RELAXED);
    return 0;
  }
  if (gAwdlInbox->dataCount >= kAwdlInboxDataCap) {
    ++gAwdlInbox->inboxDataDrop;
    IOLockUnlock(gAwdlTxLock);
    return ENOBUFS;
  }
  AwdlDataItem &d = gAwdlInbox->dataQ[(gAwdlInbox->dataHead + gAwdlInbox->dataCount) % kAwdlInboxDataCap];
  for (unsigned i = 0; i < 6; ++i) d.dstMac[i] = dst_mac[i];
  d.etherType = ether_type;
  d.length = uint16_t(length);
  if (length) __builtin_memcpy(d.payload, payload, length);
  ++gAwdlInbox->dataCount;
  IOLockUnlock(gAwdlTxLock);
  awdlWakeLadder();
  return 0;
}

extern "C" void piano_wifi_awdl_get_country(char cc[4])
{
  if (!cc) return;
  char alpha2[3] = {};
  if (piano_wifi_country(alpha2, nullptr) == 0 && alpha2[0] && alpha2[1]) {
    cc[0] = alpha2[0];
    cc[1] = alpha2[1];
    cc[2] = '\0';
    cc[3] = '\0';
    return;
  }
  cc[0] = 'X';
  cc[1] = '0';
  cc[2] = '\0';
  cc[3] = '\0';
}

extern "C" int piano_wifi_awdl_get_sta_state(struct piano_wifi_sta_state *out)
{
  if (!out) return EINVAL;
  bzero(out, sizeof *out);
  struct piano_wifi_assoc_snapshot snap{};
  if (piano_wifi_assoc_snapshot(&snap) != 0 || !snap.associated) return 0;
  out->associated = 1u;
  out->channel = uint8_t(snap.channel <= 255u ? snap.channel : 0u);
  out->bw_mhz = uint8_t(snap.bandwidth_mhz <= 255u ? snap.bandwidth_mhz : 20u);
  out->ht40_above = snap.ht40_above ? 1u : 0u;
  __builtin_memcpy(out->bssid, snap.bssid, sizeof out->bssid);
  return 0;
}

namespace {

// ---- the ladder's side ----
// The LINK message of the moment.
void portSendProfile(uint32_t generation)
{
  if (!gProfileLock) return;
  piano_wifi_8021x_profile p;
  bzero(&p, sizeof p);
  IOLockLock(gProfileLock);
  if (!gProfileSet) {
    IOLockUnlock(gProfileLock);
    return;
  }
  p.version = PIANO_WIFI_8021X_PROFILE_VERSION;
  p.generation = generation;
  p.security = gProfile.security;
  p.ssid_len = gProfile.ssid_len;
  p.psk_len = gProfile.psk_len;
  for (unsigned i = 0; i < sizeof p.ssid; ++i) p.ssid[i] = gProfile.ssid[i];
  for (unsigned i = 0; i < sizeof p.psk; ++i) p.psk[i] = gProfile.psk[i];
  IOLockUnlock(gProfileLock);
  uint8_t m[kNetHdrBytes + sizeof p];
  const uint32_t n = netBuildProfile(m, sizeof m, ++gL8.portSeq, p);
  if (n) portEnqueue(m, n);
  for (volatile uint8_t *at = reinterpret_cast<volatile uint8_t *>(&p);
       at < reinterpret_cast<volatile uint8_t *>(&p) + sizeof p; ++at)
    *at = 0;
  for (volatile uint8_t *at = m; at < m + sizeof m; ++at) *at = 0;
}

void portSendLink(uint32_t state)
{
  piano_wifi_8021x_link l;
  bzero(&l, sizeof l);
  l.version = PIANO_WIFI_8021X_VERSION;
  l.state = state;
  IOLockLock(gNetLock);
  l.generation = gNetLink.generation;
  for (unsigned i = 0; i < 6; ++i) {
    l.own[i] = gNetLink.own[i];
    l.bssid[i] = gNetLink.bssid[i];
  }
  IOLockUnlock(gNetLock);
  l.aid = gSta.aid;
  l.freq = uint16_t(gSta.choice.freq);
  l.security = !gSta.rsn ? PIANO_WIFI_LINK_SEC_OPEN
             : gSta.sae  ? (gSta.saeH2e ? PIANO_WIFI_LINK_SEC_SAE_H2E : PIANO_WIFI_LINK_SEC_SAE)
                         : PIANO_WIFI_LINK_SEC_WPA2;
  l.pairwise = gSta.rsn ? gSta.pairwise : 0;
  l.group = gSta.rsn ? gSta.groupCipher : 0;
  l.akm = gSta.rsn ? gSta.akm : 0;
  l.reason = gL8.lastReason;
  if (gSta.rsn) {
    const ScanEntry &net = gSta.choice.net;
    l.ap_rsn_len = net.rsnElementLength <= sizeof l.ap_rsn ? net.rsnElementLength : 0;
    for (uint32_t i = 0; i < l.ap_rsn_len; ++i) l.ap_rsn[i] = net.rsnElement[i];
    l.own_rsn_len =
        uint8_t(netRsnElement(l.own_rsn, sizeof l.own_rsn, gSta.groupCipher, gSta.pairwise, gSta.akm, gSta.pmf,
                              gSta.pmfRequired, gSta.groupMgmtCipher ? gSta.groupMgmtCipher : kRsnCipherBip,
                              (gSta.sae && gSta.saePmkidSet) ? gSta.saePmkid : nullptr));
  }
  if (state == PIANO_WIFI_8021X_STATE_AUTHENTICATING || state == PIANO_WIFI_8021X_STATE_ASSOCIATED)
    portSendProfile(l.generation);
  uint8_t m[kNetHdrBytes + sizeof l];
  const uint32_t n = netBuildLink(m, sizeof m, ++gL8.portSeq, l);
  if (n) portEnqueue(m, n);
}

void saeAuthRx(void *, const uint8_t *body, uint32_t bodyLength)
{
  if (!gL8.on || !gL8.saeAuth || !body || bodyLength < kDot11AuthBodyBytes || bodyLength > PIANO_WIFI_8021X_AUTH_MAX) return;
  IOLockLock(gPortLock);
  const bool client = gCtlUnit != 0;
  IOLockUnlock(gPortLock);
  if (!client) return;
  static uint8_t m[kNetHdrBytes + sizeof(piano_wifi_8021x_auth) + PIANO_WIFI_8021X_AUTH_MAX];
  IOLockLock(gNetLock);
  const uint32_t generation = gNetLink.generation;
  IOLockUnlock(gNetLock);
  const uint32_t n = netBuildAuthRx(m, sizeof m, ++gL8.portSeq, generation, gSta.bssid, body, bodyLength);
  if (n) portEnqueue(m, n);
}

// Why receive buffers came back on the release ring (after boot 10f-c: 1891 after the keys, no frame delivered): by source,
// the receive DMA's and the reorder unit's error codes, group or unicast; and, once, the first releases one by one.
bool gRelRecordsLogged;
void level8Releases(const char *why, bool records)
{
  const DpStats &st = gDp.st;
  char rx[120] = {}, reo[120] = {};
  uint32_t at = 0;
  for (uint32_t c = 0; c < 32 && at + 12 < sizeof rx; ++c)
    if (st.relRxdmaError[c]) at += uint32_t(snprintf(rx + at, sizeof rx - at, "%s%u:%u", at ? " " : "", c, st.relRxdmaError[c]));
  at = 0;
  for (uint32_t c = 0; c < 32 && at + 12 < sizeof reo; ++c)
    if (st.relReoError[c]) at += uint32_t(snprintf(reo + at, sizeof reo - at, "%s%u:%u", at ? " " : "", c, st.relReoError[c]));
  note("level 8 %s: released by TQM %u, RXDMA %u (errors %s), REO %u (errors %s), firmware %u, other %u; group %u unicast %u",
       why, st.relBySource[0], st.relBySource[1], rx[0] ? rx : "none", st.relBySource[2], reo[0] ? reo : "none",
       st.relBySource[3], st.relBySource[4] + st.relBySource[5] + st.relBySource[6] + st.relBySource[7], st.relGroup,
       st.relUnicast);
  if (!records || gRelRecordsLogged || !st.relRecorded) return;
  gRelRecordsLogged = true;
  for (uint32_t i = 0; i < st.relRecorded; ++i) {
    const DpRelRecord &r = st.rel[i];
    note("level 8: release %u: source %u, RXDMA push %u error %u, REO push %u error %u; desc %s errors %#x, %u bytes, type "
         "%#06x, %s",
         i + 1, r.source, r.rxdmaPush, r.rxdmaError, r.reoPush, r.reoError, r.descRead ? "read," : "not read,",
         r.info13 & (kRxDescErrors | kRxDescMcbc | kRxDescNullData), r.length, r.etherType,
         r.groupAddressed ? "group" : "unicast");
  }
}

// Boot 10q: the rates over the interval since the last status (this host's own counts of the data path) and the firmware's device
// counters of its last answer, with the power save's state. Not inlined into level8Status.
__attribute__((noinline)) void level8Rates(uint64_t now, const char *why)
{
  const DpStats &st = gDp.st;
  // (a counter below its last value: the data path began again, a new association or a restart's pass: the window too)
  const bool reset = st.rxBytes < gRates.rxBytes || st.txBytes < gRates.txBytes || st.rxFrames < gRates.rxFrames;
  const uint64_t ms = !reset && gRates.at && now > gRates.at ? now - gRates.at : 0;
  auto kbps = [ms](uint32_t bytes) -> uint32_t { return ms ? uint32_t(uint64_t(bytes) * 8 / ms) : 0; };
  if (ms)
    note("level 8 %s: over the last %llu ms: in %u kbit/s (%u frames), out %u kbit/s (%u frames, %u acked, %u not); power "
         "save %s (%u change(s))",
         why, (unsigned long long)ms, kbps(st.rxBytes - gRates.rxBytes), st.rxFrames - gRates.rxFrames,
         kbps(st.txBytes - gRates.txBytes), st.txFrames - gRates.txFrames, st.txAcked - gRates.txAcked,
         st.txNotAcked - gRates.txNotAcked, gPs.applied ? "on" : "off", gPs.changes);
  gRates.at = now;
  gRates.rxBytes = st.rxBytes;
  gRates.txBytes = st.txBytes;
  gRates.rxFrames = st.rxFrames;
  gRates.txFrames = st.txFrames;
  gRates.txAcked = st.txAcked;
  gRates.txNotAcked = st.txNotAcked;
  const VdevCounters &v = gVdevCounters;
  if (v.seen) {
    // (boot 10q: the SNR words are signed, "4294967257" was -39; the firmware answers each request with two events)
    note("level 8 %s: the firmware's device counters (%u event(s) for %u request(s), records of %u bytes): beacons %d dB, data "
         "%d dB, out %u (retries %u, failures %u, not acked %u), in %u (errors %u, discarded %u)",
         why, v.answers, v.asked, v.recordBytes, int32_t(v.beaconSnr), int32_t(v.dataSnr), v.txFrames, v.retries, v.failures,
         v.notAcked, v.rxFrames, v.rxErrors, v.rxDiscards);
    note("level 8 %s: the firmware's device counters: RTS %u failed of %u, the last transmit rate %u, the last beacon %d; "
         "block-ack requests from the access point %u (other block-ack frames %u); the PHY %s",
         why, v.rtsFail, v.rtsFail + v.rtsOk, v.txRate, int(v.beaconRssi), gAddbaRequests, gBaOther, phyKindName(gSta.phy.kind));
    note("level 8 %s: block-ack agreements (piano-wifi-rxba=%u): this association %u request(s), %u accepted, %u declined, %u "
         "ended by the access point, %u response(s) acknowledged, %u not, %u failed; since the boot %u accepted of %u; the "
         "queue pool %u take(s), %u wrap(s)",
         why, __atomic_load_n(&gRxbaWanted, __ATOMIC_ACQUIRE), gBa.requests, gBa.accepted, gBa.declined, gBa.ended, gBa.acked,
         gBa.notAcked, gBa.failed, gBa.totalAccepted, gBa.total, gReoPool.takes, gReoPool.wraps);
  } else if (gArgs.l8stats)
    note("level 8 %s: the firmware's device counters: no answer yet (%u asked for)", why, v.asked);
}

// The firmware's device counters asked for (WMI_REQUEST_STATS, the device's kind) on the transport level 8 shares.
__attribute__((noinline)) void level8AskCounters()
{
  WmiWriter w;
  wmiBegin(w, gL8Out, sizeof gL8Out, kWmiCmdRequestStats);
  uint8_t *cmd = wmiStruct(w, kWmiTagRequestStatsCmd, 5);
  if (cmd) {
    wmiPut(cmd, 0, kWmiStatsVdev);
    wmiPut(cmd, 1, gLink.options.vdevId);
    wmiPut(cmd, 4, kWmiPdevIdSoc);
  }
  const uint32_t n = wmiEnd(w);
  if (n && linkSendWmi(gLink, gL8Out, n) == 1) ++gVdevCounters.asked;
}

// Their answer: the fixed structure's counts, then the byte array's records (the radio's first, then the devices'); ours by its
// identifier. The record's size is measured (the bytes after the radio's records over their count) and printed, so that a
// layout other than the 41 words this host reads shows in the log.
bool level8Counters(uint32_t id, const uint8_t *payload, uint32_t length)
{
  if (id != uint32_t(kWmiEvtUpdateStats)) return false;
  uint32_t size = 0, dataSize = 0;
  const uint8_t *fixed = wmiFind(payload, length, kWmiTagStatsEvent, &size);
  const uint8_t *data = wmiFind(payload, length, kWmiTagArrayByte, &dataSize);
  if (!fixed || size < 9 * 4 || !data) return false;
  const uint32_t pdevs = wmiGet(fixed, 1), vdevs = wmiGet(fixed, 2);
  if (!vdevs) return false;   // a radio-only answer is level 6's
  const uint32_t skip = pdevs * kWmiPdevStatsWords * 4;
  if (dataSize < skip) return true;
  VdevCounters &v = gVdevCounters;
  ++v.answers;
  v.recordBytes = (dataSize - skip) / vdevs;
  if (v.recordBytes < kWmiVdevStatsWords * 4) return true;
  for (uint32_t i = 0; i < vdevs; ++i) {
    const uint8_t *r = data + skip + i * v.recordBytes;
    if (wmiGet(r, 0) != gLink.options.vdevId) continue;
    v.seen = true;
    v.beaconSnr = wmiGet(r, 1);
    const int32_t snr = int32_t(v.beaconSnr);
    if (gL8.live && snr) {
      // Honor WMI_SERVICE_DB2DBM (bit 178) and Kiwi signed-dBm beaconSnr values; otherwise add noise floor.
      const int32_t dbm = (gLink.caps.db2dbm || snr < 0) ? snr : snr + kNoiseFloorDbm;
      if (gL8.beacon.update(dbm, gL8.linkUpTold && gSta.authorized) && gArgs.bgScanS && gBgScan == kBgScanOver)
        gBgScan = kBgScanArmed;
    }
    v.dataSnr = wmiGet(r, 2);
    v.txFrames = wmiGet(r, 3) + wmiGet(r, 4) + wmiGet(r, 5) + wmiGet(r, 6);
    v.rxFrames = wmiGet(r, 7);
    v.retries = wmiGet(r, 8) + wmiGet(r, 9) + wmiGet(r, 10) + wmiGet(r, 11);
    v.failures = wmiGet(r, 12) + wmiGet(r, 13) + wmiGet(r, 14) + wmiGet(r, 15);
    v.rtsFail = wmiGet(r, 16);
    v.rtsOk = wmiGet(r, 17);
    v.rxErrors = wmiGet(r, 18);
    v.rxDiscards = wmiGet(r, 19);
    v.notAcked = wmiGet(r, 20);
    v.txRate = wmiGet(r, 21);
    v.beaconRssi = int32_t(wmiGet(r, 31));
  }
  return true;
}

// The station's power save (WifiPs.h): once the port is open, configure inactivity time, beacon/DTIM RX wake policy,
// TX wake threshold, and mode via WMI (daily default on via piano-wifi-ps=1; =0 opts out; toggled at runtime via
// machdep.piano_wifi_ps; paused via StaPsConfig::paused when AWDL is active). When
// machdep.piano_wifi_ps_txexit=1, TX bursts explicitly exit PS via WMI and re-enter after ps_idle_ms of quiet.
// 2.4 GHz Wi-Fi -> BT coexistence hook (invokes Sm8750Bluetooth::callPlatformFunction("Sm8750BtSetWifiCoex")
// which calls qbt_bt_set_wifi_coex(1/0) in QbtTty.c:585, avoiding any cross-kext KC link dependency).
IOService *gBtCoexSvc;
const OSSymbol *gBtCoexSym;
uint64_t gBtCoexLookupMs;
bool gBtCoexSent;
bool gBtCoexSentActive;
bool gBgScanHas24Ghz;

void btCoexSync(bool active, uint64_t now)
{
  if (gBtCoexSent && gBtCoexSentActive == active) return;
  if (!gBtCoexSvc) {
    if (gBtCoexLookupMs && now >= gBtCoexLookupMs && (now - gBtCoexLookupMs) < 1000u) return;
    gBtCoexLookupMs = now ? now : 1u;
    OSDictionary *match = IOService::serviceMatching("Sm8750Bluetooth");
    if (match) {
      gBtCoexSvc = IOService::copyMatchingService(match);
      match->release();
    }
    if (!gBtCoexSvc) return;
  }
  if (!gBtCoexSym) {
    gBtCoexSym = OSSymbol::withCStringNoCopy("Sm8750BtSetWifiCoex");
    if (!gBtCoexSym) return;
  }
  const IOReturn rc = gBtCoexSvc->callPlatformFunction(
      gBtCoexSym, false, reinterpret_cast<void *>(uintptr_t(active ? 1u : 0u)), nullptr, nullptr, nullptr);
  if (rc == kIOReturnSuccess) {
    gBtCoexSent = true;
    gBtCoexSentActive = active;
  }
}

void btCoexRelease(uint64_t now)
{
  if (gBtCoexSent && gBtCoexSentActive) btCoexSync(false, now);
  gBtCoexSent = false;
  gBtCoexSentActive = false;
  gBtCoexLookupMs = 0;
  OSSafeReleaseNULL(gBtCoexSvc);
  OSSafeReleaseNULL(gBtCoexSym);
}

__attribute__((noinline)) void psTurn(uint64_t now)
{
  StaPsConfig cfg;
  cfg.wanted = __atomic_load_n(&gPsWanted, __ATOMIC_ACQUIRE) != 0;
  cfg.idleMs = staPsSanitizeIdleMs(__atomic_load_n(&gPsIdleMsWanted, __ATOMIC_ACQUIRE));
  cfg.txExitPs = __atomic_load_n(&gPsTxExitWanted, __ATOMIC_ACQUIRE) != 0;
  cfg.paused = false;  // AWDL-active pause hook (WifiPs.h StaPsConfig::paused) when AWDL runtime is active.
  const uint32_t gen = __atomic_load_n(&gNetLink.generation, __ATOMIC_ACQUIRE);
  const StaPsAction action = gPs.nextAction(gen, cfg, now);
  if (action == StaPsAction::None) return;
  WmiWriter w;
  const uint32_t n = staPsBuildAction(action, w, gL8Out, sizeof gL8Out, gLink.options.vdevId, cfg.idleMs);
  const int rc = n ? linkSendWmi(gLink, gL8Out, n) : -1;
  if (rc == 0) return;   // transport busy: retry next turn
  if (rc < 0) {
    gPs.completeAction(action, cfg, rc);
    note("level 8: power save action %u failed (stays %s)", unsigned(action), gPs.applied ? "on" : "off");
    return;
  }
  const bool wasTxAwake = gPs.txAwake;
  const bool modeChanged = gPs.completeAction(action, cfg, rc);
  if (!modeChanged) return;
  const char *reason = staPsTransitionReason(action, cfg, wasTxAwake);
  note("level 8: power save %s (mode %u, idle %u ms, txexit %u), assoc gen %u, change %u (exits %u, reentries %u, %s)",
       gPs.applied ? "on" : "off", gPs.applied, gPs.appliedIdleMs, cfg.txExitPs ? 1u : 0u, gPs.generation, gPs.changes,
       gPs.txExits, gPs.txReentries, reason);
}

// The counters, in lines short enough for the console (boot 10e: the console and the kernel log cut a line at about 250
// bytes, and the release, exception and refill counts of the old two-line form never came out).
void level8Status(uint64_t now, const char *why)
{
  const DpStats &st = gDp.st;
  uint32_t queued = 0, full = 0, sent = 0, dropped = 0;
  IOLockLock(gTxLock);
  queued = netQueueCount(gTxQueue);
  full = gTxQueue.full;
  sent = gTxQueue.sent;
  dropped = gTxQueue.dropped;
  IOLockUnlock(gTxLock);
  IOLockLock(gPortLock);
  const uint32_t unit = gCtlUnit, connects = gCtlConnects, bad = gCtlBadMessages;
  IOLockUnlock(gPortLock);
  note("level 8 %s (%llu ms after the association): received %u entries, %u frames (%u bytes), %u EAPOL (to the port %u, "
       "no client %u), to en0 %u (%u dropped, link down)",
       why, (unsigned long long)(gL8.associatedAt ? now - gL8.associatedAt : 0), st.rxEntries, st.rxFrames, st.rxBytes,
       st.rxEapol, gL8.eapolToPort, gL8.eapolDropped, gL8.toEn0, gL8.en0Dropped);
  note("level 8 %s: not delivered: not done %u, errors %u (last %#x), null data %u, multi-buffer %u (cont %u, amsdu-drop %u), "
       "not Ethernet %u, bad cookie %u, link descriptors %u; amsdu delivered %u",
       why, st.rxNotDone, st.rxErrors, st.lastErrors, st.rxNullData, st.rxMulti, st.rxMultiBuf, st.rxAmsduDrop,
       st.rxNotEthernet, st.rxBadCookie, st.rxLinkDesc, st.rxAmsdu);
  note("level 8 %s: cookie conversion: REO converted value match/zero/mismatch %u/%u/%u, WBM receive converted %u (bad %u), "
       "transmit converted %u",
       why, st.ccReoMatch, st.ccReoZero, st.ccReoMismatch, st.relCcConverted, st.relCcBadVa, st.txCcConverted);
  note("level 8 %s: posted again %u (%u no room); released %u (%u delivered: no queue; %u posted again, %u not ours); "
       "exceptions %u (push %u, error %u); refill tail %u",
       why, st.rxRecycled, st.rxRecycleFull, st.relEntries, st.relDelivered, st.relRecycled, st.relOther, st.excEntries,
       st.lastPushReason, st.lastErrorCode, gHtt.refillTaken);
  note("level 8 %s: PianoWifiRxRecycleV1 exceptions %u: link descriptors %u (foreign %u), buffers posted again %u, not ours %u",
       why, st.excEntries, st.excLinks, st.excLinkForeign, st.excBufRecycled, st.excBufOther);
  note("level 8 %s: sent %u frames (%u bytes, %u EAPOL); completions %u (acked %u, not %u, last reason %u, firmware %u, "
       "other %u, bad cookie %u)",
       why, st.txFrames, st.txBytes, st.txEapol, st.txCompletions, st.txAcked, st.txNotAcked, st.lastTxReason, st.txFwReleased,
       st.txOtherRelease, st.txBadCookie);
  note("level 8 %s: held back: not ready %u, no buffer %u, ring full %u; queue %u waiting, %u sent, %u dropped, %u full",
       why, st.txNotReady, st.txNoBuffer, st.txRingFull, queued, sent, dropped, full);
  note("level 8 %s: en0's sends: %u queued, refused %u (link down), %u (queue full), %u (size)", why,
       __atomic_load_n(&gNetSendOk, __ATOMIC_RELAXED), __atomic_load_n(&gNetSendDown, __ATOMIC_RELAXED),
       __atomic_load_n(&gNetSendFull, __ATOMIC_RELAXED), __atomic_load_n(&gNetSendSize, __ATOMIC_RELAXED));
  level8Releases(why, false);
  note("level 8 %s: the port: %s (%u connect(s), %u bad), %u message(s) out (%u failed); keys: %u sent, %u installed, %u "
       "refused, %u unanswered",
       why, unit ? "a client" : "no client", connects, bad, gL8.portOut, gL8.portOutFailed, gL8.keyCommands, gKeys.installed,
       gKeys.refused, gL8.keyTimeouts);
  level8Rates(now, why);
}

// Where every ring's two sides stand (after boot 10e, whose firmware died 236 ms after the association with nothing in our
// rings): the hardware's pointer (in host memory) against ours, in entries, for the data path's rings and the data interface's.
void level8Pointers(uint64_t now, const char *why)
{
  auto at = [](const CeRing &r) -> uint32_t {
    const uint32_t size = r.entries * r.words;
    return (r.theirs && size) ? (*r.theirs % size) / r.words : 0xffffu;
  };
  auto hat = [](const HttRing &r, bool head) -> uint32_t {
    const volatile uint32_t *p = head ? r.head : r.tail;
    return (p && r.entryWords && r.entries) ? (*p / r.entryWords) % r.entries : 0xffffu;
  };
  note("level 8 rings %s (+%llu ms): REO2SW1 %u/%u, REO2SW0 %u/%u, WBM2SW3 %u/%u, WBM2SW0 %u/%u, TCL %u/%u (hardware/ours)",
       why, (unsigned long long)(gL8.associatedAt ? now - gL8.associatedAt : 0), at(gDp.reo), gDp.reo.ours, at(gDp.reoExc),
       gDp.reoExc.ours, at(gDp.rel3), gDp.rel3.ours, at(gDp.txComp), gDp.txComp.ours, at(gDp.tcl), gDp.tcl.ours);
  note("level 8 rings %s: refill head %u tail %u; radio rings head %u, %u; errors head %u tail %u; status tails %u, %u",
       why, hat(gHtt.ring[kHttRefill], true), hat(gHtt.ring[kHttRefill], false), hat(gHtt.ring[kHttMacBuf0], true),
       hat(gHtt.ring[kHttMacBuf1], true), hat(gHtt.ring[kHttErrDst], true), hat(gHtt.ring[kHttErrDst], false),
       hat(gHtt.ring[kHttStatus0], false), hat(gHtt.ring[kHttStatus1], false));
}

// Before the join: the receive ring selection for the announced radio buffer rings (the TLVs where WifiHw.h has them, data frames to
// the host). Sent on the data interface's endpoint; a turn without a transport buffer tries again.
void level8Begin(uint64_t now)
{
  renew(gL8);
  if (!gDpPlanned && gHttPlanned && (gArgs.l8 & kL8Rings)) level8Program("at level 7's start");
  gL8.on = gDpPlanned && gDp.programmed;
  gL8.lastStatus = now;
  if (!gL8.on) {
    note("level 8: not run: the data path's rings were %s",
         gDpPlanned ? "planned but not all programmed" : !(gArgs.l8 & kL8Rings) ? "switched off (piano-wifi-l8 bit 2)"
                                                                               : "not planned");
    return;
  }
  note("level 8: piano-wifi-l8=%#x (buffers to software ring 1 %u, the receive ring selection %u, the transmit side %u, "
       "EAPOL also to en0 %u); the rings: transmit %u, its completions %u, received %u, exceptions %u, released %u, idle "
       "link %u (%u link descriptors), %u transmit buffers; %u register writes; cookie conversion %s (%#x, %#x)",
       gArgs.l8, (gArgs.l8 & kL8RbmSw1) ? 1u : 0u, (gArgs.l8 & kL8RxSelection) ? 1u : 0u, (gArgs.l8 & kL8Tx) ? 1u : 0u,
       (gArgs.l8 & kL8EapolToEn0) ? 1u : 0u, kDpTclEntries, kDpTxCompEntries, kDpReoEntries, kDpReoExcEntries, kDpRelEntries,
       kDpIdleEntries, gDp.linkDescs, kDpTxBuffers, gDp.writes, dpCookieConversionOn(gDp) ? "ON (something set it up)" : "off",
       gDp.reoCookieCfg, gDp.wbmCookieConvert);
  gL8.selections = gLink.rxSelSent;
  gL8.selectionSent = !(gArgs.l8 & kL8RxSelection) || gL8.selections >= gLink.options.httRadios();
}

void level8Selection()
{
  if (gL8.selectionSent || gL8.selectionTries > 200) return;
  ++gL8.selectionTries;
  while (gL8.selections < gLink.options.httRadios()) {
    uint8_t m[kHttRxSelectionWords * 4];
    const uint32_t n = httBuildRxSelection(m, sizeof m, gL8.selections, gDp.rxLayout);
    const int rc = n ? linkSendHtt(gLink, m, n) : -1;
    if (rc != 1) {
      if (rc < 0) {
        note("level 8: the receive ring selection for radio ring %u was refused by the transport: data frames may not reach "
             "the host", gL8.selections);
        gL8.selectionSent = true;
      }
      return;
    }
    ++gL8.selections;
  }
  gL8.selectionSent = true;
  note("level 8: the receive ring selection sent for %u radio buffer ring(s) (data frames to the host, the descriptor's "
       "TLVs at %u, %u and %u, the frame at %u)", gL8.selections, kRxDescMsduEndTag, kRxDescMpduStartTag,
       kRxDescPktHdr, kRxDescBytes);
}

// One received frame: EAPOL to the port, everything else to en0 (while its link is up).
void level8Deliver(uint32_t kind, const uint8_t *frame, uint32_t length, uint32_t csumValid, uint64_t now)
{
  stackMark();
  gL8.lastTrafficMs = now;
  if (!gL8.firstRxAt) {
    gL8.firstRxAt = now;
    note("level 8: the first frame of the data path: %u bytes, %s, %llu ms after the association", length,
         kind == kDpRxEapol ? "EAPOL" : "Ethernet", (unsigned long long)(gL8.associatedAt ? now - gL8.associatedAt : 0));
  }
  if (kind == kDpRxEapol) {
    bool fromAp = true;
    for (unsigned i = 0; i < 6; ++i) fromAp = fromAp && frame[6 + i] == gSta.bssid[i];
    if (!fromAp) ++gL8.eapolNotFromAp;
    const uint8_t *pdu = frame + 14;
    const uint32_t pduLength = length - 14;
    const EapolKind k = netEapolKind(pdu, pduLength);
    if (k.message < 7) ++gL8.eapolMsg[k.message];
    if (!gL8.firstEapolAt) gL8.firstEapolAt = now;
    IOLockLock(gPortLock);
    const bool client = gCtlUnit != 0;
    IOLockUnlock(gPortLock);
    if (gL8.eapolLogged < 24 || k.message == 5) {
      ++gL8.eapolLogged;
      note("level 8: EAPOL frame %u %s: %u bytes (PDU %u), %s (descriptor %u, key information %#x, key data %u bytes), "
           "%llu ms after the association; %s",
           gDp.st.rxEapol, fromAp ? "from the access point" : "NOT from the access point", length, pduLength,
           netEapolMessageName(k.message), k.descriptor, k.keyInfo, k.keyDataLength,
           (unsigned long long)(gL8.associatedAt ? now - gL8.associatedAt : 0),
           client ? "handed to the 802.1X port" : "no 802.1X client is connected: counted only");
      deferPhase();
    }
    if (client && pduLength <= PIANO_WIFI_8021X_EAPOL_MAX) {
      static uint8_t m[kNetHdrBytes + sizeof(piano_wifi_8021x_eapol) + PIANO_WIFI_8021X_EAPOL_MAX];
      IOLockLock(gNetLock);
      const uint32_t generation = gNetLink.generation;
      IOLockUnlock(gNetLock);
      const uint32_t n = netBuildEapolRx(m, sizeof m, ++gL8.portSeq, generation, frame + 6, pdu, pduLength);
      if (n) {
        portEnqueue(m, n);
        ++gL8.eapolToPort;
      }
    } else {
      ++gL8.eapolDropped;
    }
    if (!(gArgs.l8 & kL8EapolToEn0)) return;
  }
  if (!gNetToldUp && kind != kDpRxEapol) {
    ++gL8.en0Dropped;
    return;
  }
  IOLockLock(gNetCallLock);
  IOLockLock(gNetLock);
  const bool attached = gNetAttached;
  const piano_wifi_net_client client = gNetClient;
  const piano_wifi_rx_csum_handler rxCsum = gRxCsumHandler;
  IOLockUnlock(gNetLock);
  if (attached && rxCsum) {
    rxCsum(client.ctx, frame, length, gArgs.csum ? csumValid : 0u);
    ++gL8.toEn0;
  } else if (attached && client.input) {
    client.input(client.ctx, frame, length);
    ++gL8.toEn0;
  } else {
    ++gL8.en0Dropped;
  }
  IOLockUnlock(gNetCallLock);
}

// The association's state, as the join machine has it, into the data path, en0 and the port.
void level8Follow(uint64_t now)
{
  const auto request = joinRequest();
  const uint32_t result = request.result(now);
  const bool matchesRequest = !request.nativeOwner ||
                              (request.generation == gStaProfileGeneration && request.consumed && result <= 1);
  // Live from the association's answer on: the access point sends message 1 of the handshake right after it, before the
  // peer's association and the station's up have gone out, and the port must have the association's generation by then. The
  // transmit side waits for the station's up (a frame before it is the firmware's to drop): EAPOL_TX frames wait in the queue.
  const bool allowed = gUserControl.allowed(gUserControl.read());
  const bool saeAuth =
      matchesRequest && allowed && gSta.sae && gSta.vdevStarted && !gSta.disconnect && (gSta.step == kStaAuth || gSta.step == kStaAssoc);
  const bool live = matchesRequest && allowed && stationLinkLive();
  const bool up = live && gSta.vdevUp;
  if (saeAuth && !gL8.saeAuth && !gL8.live) {
    gL8.saeAuth = true;
    IOLockLock(gNetLock);
    ++gNetLink.generation;
    for (unsigned i = 0; i < 6; ++i) {
      gNetLink.own[i] = gLink.vdevMac[i];
      gNetLink.bssid[i] = gDp.bssid[i] = gSta.bssid[i];
    }
    const uint32_t generation = gNetLink.generation;
    IOLockUnlock(gNetLock);
    IOLockLock(gPortLock);
    netKeysReset(gKeys);
    gPortAuthorizeWanted = gPortLeaveWanted = false;
    saePortResetLocked();
    IOLockUnlock(gPortLock);
    netLinkSnapshot(PIANO_WIFI_8021X_STATE_AUTHENTICATING, false, false);
    note("level 8: WPA3-SAE authentication started in user space (generation %u, %s)", generation,
         gSta.saeH2e ? "H2E" : "hunting-and-pecking");
    gL8.lastState = PIANO_WIFI_8021X_STATE_AUTHENTICATING;
    portSendLink(PIANO_WIFI_8021X_STATE_AUTHENTICATING);
  }
  if (live && !gL8.live) {
    const bool fromSae = gL8.saeAuth;
    gL8.saeAuth = false;
    gL8.beacon.reset();
    gL8.live = true;
    gL8.associatedAt = now;
    IOLockLock(gNetLock);
    if (!fromSae) ++gNetLink.generation;
    for (unsigned i = 0; i < 6; ++i) {
      gNetLink.own[i] = gLink.vdevMac[i];
      gNetLink.bssid[i] = gDp.bssid[i] = gSta.bssid[i];
    }
    const uint32_t generation = gNetLink.generation;
    IOLockUnlock(gNetLock);
    IOLockLock(gPortLock);
    netKeysReset(gKeys);
    gPortAuthorizeWanted = gPortLeaveWanted = false;
    saePortResetLocked();
    IOLockUnlock(gPortLock);
    netLinkSnapshot(PIANO_WIFI_8021X_STATE_ASSOCIATED, true, false);
    note("level 8: the association is live for the data path (generation %u, AID %u): %s", generation, gSta.aid,
         gSta.rsn ? "the port is closed until the 802.1X client authorizes it (the four-way handshake)"
                  : "an open network: the port opens once the station is up");
    gL8.lastState = PIANO_WIFI_8021X_STATE_ASSOCIATED;
    portSendLink(PIANO_WIFI_8021X_STATE_ASSOCIATED);
    level8Pointers(now, "at the association");
    gL8.nextPointers = now + 50;
    deferPhase();
  }
  if (gL8.saeAuth && !saeAuth && !live) {
    gL8.saeAuth = false;
    gL8.lastReason = uint16_t(gSta.disconnectReason);
    netLinkSnapshot(PIANO_WIFI_8021X_STATE_IDLE, false, false);
    IOLockLock(gPortLock);
    gPortLeaveWanted = false;
    saePortResetLocked();
    IOLockUnlock(gPortLock);
    gL8.lastState = PIANO_WIFI_8021X_STATE_IDLE;
    portSendLink(PIANO_WIFI_8021X_STATE_IDLE);
  }
  if (up && !gL8.txUp) {
    gL8.txUp = true;
    const HttPeerMap *peer = httPeerMapOf(gHtt, gLink.options.vdevId, gSta.bssid);
    if (gArgs.l8 & kL8Tx) dpTxSetupPeer(gDp, gChipIo, gLink.options.vdevId, kDpPdevSingle, peer);
    note("level 8: the station is up %llu ms after the association: the transmit side %s (bank %#x, search index %s)",
         (unsigned long long)(now - gL8.associatedAt), gDp.txReady ? "ready" : "off (piano-wifi-l8 bit 4)", kDpBankStation,
         peer && peer->hasSearch ? "from the peer map" : "0: the peer map carried none");
    deferPhase();
  }
  const bool ready = up && gSta.authorized && (!request.nativeOwner || result == 1);
  if (ready && !gL8.linkUpTold) {
    if (gBgScan == kBgScanNone && (gPass.fast || gArgs.bgScanS)) gBgScan = kBgScanArmed;
    gL8.linkUpTold = true;
    gL8.authorizedAt = now;
    gL8.disconnectGraceUntil = 0;
    gL8.disconnectGraceLogged = false;
    netLinkSnapshot(PIANO_WIFI_8021X_STATE_AUTHORIZED, true, gDp.txReady);
    netTellLink(true);
    gL8.lastState = PIANO_WIFI_8021X_STATE_AUTHORIZED;
    portSendLink(PIANO_WIFI_8021X_STATE_AUTHORIZED);
    note("level 8: the port is open: en0's link is up%s", gNetAttached ? "" : " (en0 is not attached yet: it is told when it is)");
    deferPhase();
  }
  if (ready && gDp.txReady && gL8.disconnectGraceUntil) {
    // Keep the original deadline across another short loss. level8Transmit
    // services a parked family packet once, at the normal low-water mark.
    IOLockLock(gTxLock);
    gTxQueue.dataPaused = false;
    IOLockUnlock(gTxLock);
    if (now >= gL8.disconnectGraceUntil) gL8.disconnectGraceUntil = 0;
  }
  if (gL8.live && !live) {
    // A just-authorized port can receive the AP's teardown indication in the
    // same scheduler turn as the final key completion.  Keep the public link
    // stable for a short, bounded grace window so airportd/configd do not
    // cancel DHCP on that transient edge; data TX is stopped immediately.
    if (gUserControl.allowed(gUserControl.read()) && gL8.linkUpTold && !gL8.disconnectGraceUntil &&
        piano_wifi_post_join_disconnect_grace(now, gL8.authorizedAt)) {
      gL8.disconnectGraceUntil = now + PIANO_WIFI_POST_JOIN_DISCONNECT_GRACE_MS;
      if (!gL8.disconnectGraceLogged) {
        gL8.disconnectGraceLogged = true;
        note("level 8: post-join disconnect grace %u ms (the port was authorized %llu ms ago); data TX stopped, link teardown deferred",
             PIANO_WIFI_POST_JOIN_DISCONNECT_GRACE_MS,
             (unsigned long long)(now - gL8.authorizedAt));
      }
    }
    if (gUserControl.allowed(gUserControl.read()) && gL8.disconnectGraceUntil && now < gL8.disconnectGraceUntil) {
      if (gL8.txUp) {
        IOLockLock(gTxLock);
        netQueuePauseData(gTxQueue);
        IOLockUnlock(gTxLock);
        dpTxStop(gDp);
        gL8.txUp = false;
      }
      return;
    }
    gL8.saeAuth = false;
    gL8.live = false;
    gL8.txUp = false;
    gL8.linkUpTold = false;
    gL8.authorizedAt = 0;
    gL8.lastReason = uint16_t(gSta.disconnectReason);
    dpTxStop(gDp);
    netLinkSnapshot(PIANO_WIFI_8021X_STATE_IDLE, false, false);
    if (gNetToldUp) netTellLink(false);
    IOLockLock(gTxLock);
    netQueueClear(gTxQueue);
    IOLockUnlock(gTxLock);
    IOLockLock(gPortLock);
    netKeysReset(gKeys);
    gPortAuthorizeWanted = gPortLeaveWanted = false;
    saePortResetLocked();
    IOLockUnlock(gPortLock);
    gL8.lastState = PIANO_WIFI_8021X_STATE_IDLE;
    portSendLink(PIANO_WIFI_8021X_STATE_IDLE);
    level8Status(now, "at the association's end");
  }
}

// The port's requests: a key (one at a time, the pairwise one first), the authorization, the leave; and its answers out.
void level8Requests(uint64_t now)
{
  // the answers queued by the client's thread or by this one
  for (;;) {
    IOLockLock(gPortLock);
    if (gPortResultTail == gPortResultHead) {
      IOLockUnlock(gPortLock);
      break;
    }
    const PortResult r = gPortResult[gPortResultTail];
    gPortResultTail = (gPortResultTail + 1) % kPortResults;
    IOLockUnlock(gPortLock);
    uint8_t m[kNetHdrBytes + sizeof(piano_wifi_8021x_result)];
    const uint32_t n = netBuildResult(m, sizeof m, r.seq, r.request, r.status, r.detail, r.generation);
    if (n) portEnqueue(m, n);
  }
  IOLockLock(gPortLock);
  const bool linkWanted = gPortLinkWanted;
  gPortLinkWanted = false;
  IOLockUnlock(gPortLock);
  if (linkWanted) portSendLink(gL8.lastState);
  IOLockLock(gNetLock);
  const uint32_t generation = gNetLink.generation;
  IOLockUnlock(gNetLock);
  if (gL8.saeAuth && gUserControl.allowed(gUserControl.read())) {
    static uint8_t authBody[PIANO_WIFI_8021X_AUTH_MAX];
    uint8_t authDonePmkid[16] = {};
    IOLockLock(gPortLock);
    const bool leave = gPortLeaveWanted;
    const uint32_t leaveSeq = gPortLeaveSeq;
    const uint16_t leaveReason = gPortLeaveReason;
    uint32_t authTxSeq = 0, authTxLen = 0;
    const bool authTx = !leave && !gSta.outLength &&
                        netSaeAuthPop(gSaePortAuth, authTxSeq, authBody, sizeof authBody, authTxLen);
    const bool authDone = !leave && !authTx && gSaePortAuth.count == 0 && !gSta.outLength && gPortAuthDonePending;
    const uint32_t authDoneSeq = gPortAuthDoneSeq;
    const uint16_t authDoneReason = gPortAuthDoneReason;
    const bool authDoneH2e = gPortAuthDoneH2e;
    const bool authDonePmkidSet = authDone && gPortAuthDonePmkidSet;
    if (authDonePmkidSet) netdetail::copy(authDonePmkid, gPortAuthDonePmkid, sizeof authDonePmkid);
    if (leave) gPortLeaveWanted = false;
    if (authDone) {
      gPortAuthDonePending = false;
      gPortAuthDonePmkidSet = false;
      netdetail::wipe(gPortAuthDonePmkid, sizeof gPortAuthDonePmkid);
    }
    IOLockUnlock(gPortLock);
    if (leave) {
      note("level 8: the 802.1X client stopped SAE authentication (reason %u)", leaveReason);
      staStop(gSta, now);
      portResult(leaveSeq, PIANO_WIFI_8021X_LEAVE, 0, 0, generation);
      return;
    }
    if (authTx) {
      const bool ok = staQueueSaeAuthTx(gSta, authBody, authTxLen, now);
      netdetail::wipe(authBody, authTxLen);
      if (!ok) portResult(authTxSeq, PIANO_WIFI_8021X_AUTH_TX, EIO, 0, generation);
      return;
    }
    if (authDone) {
      const bool ok = staSaeComplete(gSta, authDoneReason == 0, authDoneH2e, authDoneReason, now,
                                     authDonePmkidSet ? authDonePmkid : nullptr);
      netdetail::wipe(authDonePmkid, sizeof authDonePmkid);
      portResult(authDoneSeq, PIANO_WIFI_8021X_AUTH_DONE, ok ? 0 : EIO, 0, generation);
      return;
    }
  }
  if (!gUserControl.allowed(gUserControl.read()) || !gL8.txUp || gSta.outLength) return;   // keys and the authorization once the station is up; the join's own command first
  // a key's completion, or its time running out
  bool keyInFlight = false;
  uint64_t keyInFlightAt = 0;
  IOLockLock(gPortLock);
  keyInFlight = gKeys.inFlight;
  keyInFlightAt = gKeys.inFlightAt;
  IOLockUnlock(gPortLock);
  if (keyInFlight && (gL8.keyAnswered || now > keyInFlightAt + 2000)) {
    const bool answered = gL8.keyAnswered;
    const bool ok = answered && gL8.key.status == 0;
    gL8.keyAnswered = false;
    IOLockLock(gPortLock);
    const uint8_t kind = gKeys.inFlightKind;
    const uint32_t seq = netKeysDone(gKeys, ok, !answered);
    const bool uncertain = gKeys.completionUncertain;
    IOLockUnlock(gPortLock);
    if (!answered) ++gL8.keyTimeouts;
    if (ok) staKeyInstalled(gSta, kind == PIANO_WIFI_KEY_GTK);
    note("level 8: the %s key: %s",
         kind == PIANO_WIFI_KEY_GTK ? "group" : "pairwise",
         ok ? "installed"
            : answered ? "refused by the firmware"
                       : "not answered within 2 s (firmware key state uncertain; restarting radio after teardown)");
    if (seq)
      portResult(seq, PIANO_WIFI_8021X_KEY, ok ? 0 : answered ? EIO : ETIMEDOUT, answered ? gL8.key.status : 0, generation);
    if (uncertain) {
      staStop(gSta, now);
      return;
    }
  }
  // host-software IGTK (Linux ath12k/mac.c: keyidx 4/5 are never sent to WCN7850/WCN7860 firmware)
  {
    piano_wifi_8021x_key igtk = {};
    uint32_t igtkSeq = 0;
    bool igtkReject = false, igtkTake = false;
    IOLockLock(gPortLock);
    if (gKeys.igtkWaiting) {
      if (!staPmfActive(gSta)) igtkReject = netKeysRejectIgtk(gKeys, igtkSeq);
      else if (gKeys.pairwiseDone) igtkTake = netKeysTakeIgtk(gKeys, igtk, igtkSeq);
    }
    IOLockUnlock(gPortLock);
    if (igtkReject) {
      note("level 8: the IGTK was refused (association has no PMF)");
      if (igtkSeq) portResult(igtkSeq, PIANO_WIFI_8021X_KEY, EINVAL, 0, generation);
    } else if (igtkTake) {
      const uint8_t igtkIndex = igtk.index;
      const bool armed = igtk.cipher == kRsnCipherBip && igtk.key_len == 16 &&
                         staPmfArm(gSta, igtkIndex, igtk.key, igtk.rsc & 0xffffffffffffull);
      netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&igtk), sizeof igtk);
      IOLockLock(gPortLock);
      netKeysIgtkDone(gKeys, armed);
      IOLockUnlock(gPortLock);
      note("level 8: the IGTK (index %u, BIP-CMAC-128): %s (host software)", igtkIndex, armed ? "installed" : "refused");
      if (igtkSeq) portResult(igtkSeq, PIANO_WIFI_8021X_KEY, armed ? 0 : EINVAL, 0, generation);
    }
  }
  // the next firmware key
  IOLockLock(gPortLock);
  uint32_t seq = 0;
  const piano_wifi_8021x_key *next = netKeysNext(gKeys, &seq);
  if (next) {
    KeyInstall k;
    k.vdevId = gLink.options.vdevId;
    k.index = next->index;
    k.group = next->group != 0;
    k.cipher = next->cipher == kRsnCipherTkip                                              ? kWmiCipherTkip
             : (next->cipher == kRsnCipherGcmp || next->cipher == kRsnCipherGcmp256)       ? kWmiCipherGcm
                                                                                           : kWmiCipherCcmp;
    for (unsigned i = 0; i < 6; ++i) k.peer[i] = gSta.bssid[i];
    // A TKIP group key comes as the GTK KDE carries it: the key, the authenticator's transmit Michael key, its receive one.
    // The firmware takes the station's view (its transmit Michael key, then its receive one), so the two halves change
    // places, as a station's supplicant does before it hands a TKIP group key to its driver (boot 10f-c: group frames all
    // released after an unswapped TKIP group key).
    static uint8_t keyBytes[32];
    for (unsigned i = 0; i < sizeof keyBytes; ++i) keyBytes[i] = i < next->key_len ? next->key[i] : 0;
    if (k.cipher == kWmiCipherTkip && next->key_len == 32)
      for (unsigned i = 0; i < 8; ++i) {
        keyBytes[16 + i] = next->key[24 + i];
        keyBytes[24 + i] = next->key[16 + i];
      }
    k.key = keyBytes;
    k.keyBytes = next->key_len;
    k.rsc = next->rsc & 0xffffffffffffull;
    WmiWriter w;
    const uint32_t n = assocBuildInstallKey(w, gL8Out, sizeof gL8Out, k);
    const int rc = n ? linkSendWmi(gLink, gL8Out, n) : -1;
    for (volatile uint8_t *at = gL8Out; at < gL8Out + sizeof gL8Out; ++at) *at = 0;   // the key's bytes do not stay in our buffers
    for (volatile uint8_t *at = keyBytes; at < keyBytes + sizeof keyBytes; ++at) *at = 0;
    if (rc == 1) {
      const uint8_t kind = next->group;
      netKeysSent(gKeys, kind, now, k.index, k.vdevId, k.peer);
      IOLockUnlock(gPortLock);
      ++gL8.keyCommands;
      gL8.keyAnswered = false;
      const char *cipherName = next->cipher == kRsnCipherTkip          ? "TKIP"
                             : next->cipher == kRsnCipherGcmp          ? "GCMP-128"
                             : next->cipher == kRsnCipherGcmp256       ? "GCMP-256"
                                                                       : "CCMP-128";
      note("level 8: the %s key sent to the firmware (index %u, %u bytes, %s)",
           kind == PIANO_WIFI_KEY_GTK ? "group" : "pairwise", k.index, k.keyBytes, cipherName);
      return;
    }
    IOLockUnlock(gPortLock);
    if (rc < 0) note("level 8: the key's command could not be built or sent");
    return;
  }
  const bool authorize = gPortAuthorizeWanted && !gKeys.inFlight;
  const bool keysReady = netKeysCanAuthorize(gKeys, gSta.rsn, staPmfActive(gSta));
  const uint32_t authorizeSeq = gPortAuthorizeSeq;
  const bool leave = gPortLeaveWanted;
  const uint32_t leaveSeq = gPortLeaveSeq;
  const uint16_t leaveReason = gPortLeaveReason;
  IOLockUnlock(gPortLock);
  if (authorize) {
    if (!keysReady) {
      IOLockLock(gPortLock);
      gPortAuthorizeWanted = false;
      IOLockUnlock(gPortLock);
      note("level 8: the 802.1X client asked to authorize, but key installation failed or is incomplete: refused");
      portResult(authorizeSeq, PIANO_WIFI_8021X_AUTHORIZE, EIO, 0, generation);
    } else if (gSta.authorized) {
      IOLockLock(gPortLock);
      gPortAuthorizeWanted = false;
      IOLockUnlock(gPortLock);
      portResult(authorizeSeq, PIANO_WIFI_8021X_AUTHORIZE, 0, 0, generation);
    } else {
      WmiWriter w;
      const uint8_t *peer = gSta.bssid;
      const uint32_t n = assocBuildPeerSetParam(w, gL8Out, sizeof gL8Out, gLink.options.vdevId, peer, kWmiPeerParamAuthorize, 1);
      const int rc = n ? linkSendWmi(gLink, gL8Out, n) : -1;
      if (rc != 0) {
        IOLockLock(gPortLock);
        gPortAuthorizeWanted = false;
        IOLockUnlock(gPortLock);
        if (rc == 1) gSta.authorized = true;
        note("level 8: the 802.1X client authorized the port: %s", rc == 1 ? "the peer is authorized" : "the command failed");
        portResult(authorizeSeq, PIANO_WIFI_8021X_AUTHORIZE, rc == 1 ? 0 : EIO, 0, generation);
      }
    }
    return;
  }
  if (leave) {
    IOLockLock(gPortLock);
    gPortLeaveWanted = false;
    IOLockUnlock(gPortLock);
    if (netShouldRefuseLeave(gSta.rsn, gSta.authorized, leaveReason)) {
      note("level 8: the 802.1X client asked to leave (reason %u) on %s association: refused",
           leaveReason, !gSta.rsn ? "an open" : "an authorized");
      portResult(leaveSeq, PIANO_WIFI_8021X_LEAVE, EPERM, 0, generation);
    } else {
      note("level 8: the 802.1X client gave up (reason %u): the association is taken down", leaveReason);
      staStop(gSta, now);
      portResult(leaveSeq, PIANO_WIFI_8021X_LEAVE, 0, 0, generation);
    }
  }
}

// The frames waiting to go out: EAPOL ones once associated, the rest once the port is open.
// Copies payloads and stages TCL descriptors outside gTxLock, then rings one coalesced doorbell per batch.
bool level8Transmit(uint64_t now)
{
  static bool txSentBatch[kDpTxBuffers];
  IOLockLock(gTxLock);
  const NetBatchSpan span = netQueueSnapshot(gTxQueue, kDpTxBuffers);
  IOLockUnlock(gTxLock);
  if (!span.count) {
    IOLockLock(gTxLock);
    const bool resume = netQueueResume(gTxQueue);
    if (resume) ++gTxResumes;
    IOLockUnlock(gTxLock);
    if (resume) netQueueAction(PIANO_WIFI_TX_RESUME);
    return false;
  }
  if (gDp.txReady && gDp.freeTx == kDpTxBuffers) dpReapTx(gDp, gChipIo);
  uint32_t popped = 0, noBufferDrops = 0, ringFullDrops = 0;
  bool blocked = false, sentAny = false;
  for (uint32_t i = 0; i < span.count; ++i) {
    const NetFrame *f = netQueueSlotAt(gTxQueue, span, i);
    if (!f) break;
    if (f->eapol && !gDp.txReady && gL8.live && (gArgs.l8 & kL8Tx)) {
      blocked = true;
      break;
    }
    if (!gDp.txReady || (!f->eapol && !gSta.authorized)) {
      txSentBatch[popped++] = false;
      continue;
    }
    const uint32_t noBuffer = gDp.st.txNoBuffer, ringFull = gDp.st.txRingFull;
    if (dpStageTx(gDp, f->bytes, f->length, gArgs.csum ? f->csumFlags : 0u)) {
      txSentBatch[popped++] = true;
      sentAny = true;
    } else {
      noBufferDrops += gDp.st.txNoBuffer - noBuffer;
      ringFullDrops += gDp.st.txRingFull - ringFull;
      blocked = true;
      break;
    }
  }
  if (sentAny) {
    dpFlushTx(gDp, gChipIo);
    gL8.lastTrafficMs = now;
    if (gSta.authorized) gPs.noteTx(now);
  }
  IOLockLock(gTxLock);
  for (uint32_t i = 0; i < popped; ++i) netQueuePop(gTxQueue, txSentBatch[i]);
  gNoBuffer += noBufferDrops;
  gRingFull += ringFullDrops;
  if (!blocked && span.count == kDpTxBuffers && netQueueCount(gTxQueue)) ++gTxBudget;
  const bool resume = netQueueResume(gTxQueue);
  if (resume) ++gTxResumes;
  IOLockUnlock(gTxLock);
  if (resume) netQueueAction(PIANO_WIFI_TX_RESUME);
  return blocked;
}

void srngMsiDisarmOnStorm()
{
  if (gChipDead || !gBarVa) return;
  if (gCe.msiEnabled) ceDisableMsi(gCe, gChipIo);
  if (gDpPtr && gDp.msiEnabled) dpDisableMsi(gDp, gChipIo);
}

void waitForTx(bool blocked, bool controlBusy, uint64_t now)
{
  msiIrqCheckStormFallback();
  IOLockLock(gTxLock);
  if (gAwdlWorkPending) {
    gAwdlWorkPending = false;
    IOLockUnlock(gTxLock);
    return;
  }
  if (netShouldWait(gTxQueue, blocked)) {
    bool awdlReady = false;
    if (gAwdlBridge && gAwdlBridge->hasReadyTx()) {
      const int32_t cr = (gLink.endpoint > 0 && gLink.endpoint < int(kHtcEndpoints))
                             ? gLink.htc.ep[gLink.endpoint].credits
                             : 0;
      const int32_t minCr = gSta.outLength ? 2 : 1;
      awdlReady = cr >= minCr;
    }
    const bool bgScanInFlight = gBgScan == kBgScanSent;
    const bool bgScanDone = bgScanInFlight && __atomic_load_n(&gBgScanDone, __ATOMIC_ACQUIRE);
    const bool irqActive = __atomic_load_n(&gMsiIrqAttached, __ATOMIC_ACQUIRE) != 0u;
    const uint32_t msiMode = __atomic_load_n(&gMsiActiveMode, __ATOMIC_ACQUIRE);
    const bool dpMsiEnabled = gDpPtr && gDp.msiEnabled;
    const bool dpMsiActive = dpMsiWatchdogActive(irqActive, dpMsiEnabled);
    if (dpTrafficPending(gDp) || bgScanDone || awdlReady || (irqActive && msiIrqConsumeWake(&gIrqWake))) {
      __atomic_store_n(&gMbiUnconsumedRun, 0u, __ATOMIC_RELEASE);
      gTxIdleBackoff.reset();
      IOLockUnlock(gTxLock);
      return;
    }
    const bool active = gL8.live && gL8.lastTrafficMs && now >= gL8.lastTrafficMs && now <= gL8.lastTrafficMs + 50;
    const bool allowBackoff = !blocked && !controlBusy && gL8.live && gSta.authorized &&
                              gSta.step == kStaAssociated && !gSta.disconnect;
    const uint32_t maxIdleMs = effectiveIrqWatchdogMs(irqActive, msiMode, dpMsiEnabled, bgScanInFlight);
    __atomic_store_n(&gEffectiveIrqWatchdogMs, maxIdleMs, __ATOMIC_RELEASE);
    const uint32_t backoffSleepUs = gTxIdleBackoff.nextSleepUs(active, gArgs.pollUs, allowBackoff, maxIdleMs);
    const bool mbiDpIrqActive = dpMsiActive && msiMode == kWifiMsiModeMbi;
    const uint32_t maxWatchdogMs =
        (!bgScanInFlight && mbiDpIrqActive) ? kMsiMbiWatchdogMaxMs : kTxIdlePollMaxMs;
    const uint32_t rawSleepUs =
        msiIrqEffectiveSleepUs(irqActive, active, allowBackoff, maxIdleMs, backoffSleepUs, maxWatchdogMs, mbiDpIrqActive);
    const uint64_t bgScanTimeoutAt = gBgScanAt + gArgs.scanWaitMs + 3000u;
    const uint32_t sleepUs = boundBgScanSleepUs(rawSleepUs, bgScanInFlight, bgScanDone, now, bgScanTimeoutAt);
    if (sleepUs == 0u) {
      gTxIdleBackoff.reset();
      IOLockUnlock(gTxLock);
      return;
    }
    uint64_t deadline;
    clock_interval_to_deadline(sleepUs, kMicrosecondScale, &deadline);
    gTxWaiting = !blocked;
    wait_result_t waitRes;
    if (irqActive) {
      // Register on &gTxQueue before re-checking gIrqWake so an ISR arriving right before sleep cannot be lost.
      assert_wait_deadline(reinterpret_cast<event_t>(&gTxQueue), THREAD_UNINT, deadline);
      if (msiIrqConsumeWake(&gIrqWake)) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        __atomic_store_n(&gMbiUnconsumedRun, 0u, __ATOMIC_RELEASE);
        gTxWaiting = false;
        gTxIdleBackoff.reset();
        IOLockUnlock(gTxLock);
        return;
      }
      IOLockUnlock(gTxLock);
      waitRes = thread_block(THREAD_CONTINUE_NULL);
      msiIrqClearWake(&gIrqWake);
      __atomic_store_n(&gMbiUnconsumedRun, 0u, __ATOMIC_RELEASE);
      IOLockLock(gTxLock);
    } else {
      waitRes = IOLockSleepDeadline(gTxLock, &gTxQueue, deadline, THREAD_UNINT);
    }
    gTxWaiting = false;
    gTxIdleBackoff.onWaitDone(waitRes == THREAD_TIMED_OUT, active, allowBackoff, maxIdleMs);
  } else {
    gTxIdleBackoff.reset();
  }
  IOLockUnlock(gTxLock);
}

// One turn of level 8 on the ladder's thread.
bool level8Turn(uint64_t now)
{
  if (!gL8.on) return false;
  stackMark();
  level8Selection();
  level8Follow(now);   // the association's answer of this turn first: message 1 may be in the same turn's frames
  const uint32_t groupRead = gDp.st.groupRead, groupMissed = gDp.st.groupMissed;
  uint32_t rxDelivered = 0;
  const bool awdlRx = gAwdlBridge && gAwdlBridge->rxActive();
  const bool strictEn0 = gArgs.awdl && (awdlRx || (gAwdlBridge && gAwdlBridge->rxFilterDirty()));
  if (gArgs.awdl) dpAwdlRx(gDp, strictEn0);
  if (strictEn0) {
    const AwdlBridgeIo aio = awdlBridgeIo();
    dpPollAwdl(
        gDp, gChipIo,
        [&](DpRxKind kind, const DpRxMeta &meta, const uint8_t *frame, uint32_t length) {
          if (gAwdlBridge->onRxData(aio, meta, frame, length)) return;
          if (dpAllowEn0Frame(kind, meta, gL8.live, gSta.rsn, gSta.bssid, gLink.vdevMac, true)) {
            ++rxDelivered;
            level8Deliver(kind, frame, length, meta.csumValid, now);
          }
        },
        awdlRx);
  } else {
    dpPollEx(gDp, gChipIo, [&](uint32_t kind, const uint8_t *frame, uint32_t length, uint32_t csumValid) {
      ++rxDelivered;
      level8Deliver(kind, frame, length, csumValid, now);
    });
  }
  if (rxDelivered) netQueueAction(PIANO_WIFI_RX_FLUSH);
  staGroupFrames(gSta, gDp.st.groupRead - groupRead, gDp.st.groupMissed - groupMissed, gDp.st.groupMissedKey, now);
  level8Follow(now);
  level8Requests(now);
  if (gArgs.awdl) awdlTurn(gLevel7Owner, now);
  const bool blocked = level8Transmit(now);
  if (gL8.live && gL8.nextPointers && now >= gL8.nextPointers) {
    level8Pointers(now, "after the association");
    gL8.nextPointers = now - gL8.associatedAt < 1000 ? now + 50 : now - gL8.associatedAt < 10000 ? now + 1000 : 0;
  }
  if (gL8.live && !gRelRecordsLogged && gDp.st.relRecorded >= kDpRelRecords) level8Releases("after 16 releases", true);
  if (gL8.live && gSta.authorized) psTurn(now);
  btCoexSync((gBgScan == kBgScanSent && gBgScanHas24Ghz) || (gL8.live && wmiFreqIs24Ghz(gSta.choice.freq)), now);
  if (gArgs.l8status && gL8.live && now >= gL8.lastStatus + gArgs.l8status) {
    gL8.lastStatus = now;
    level8Status(now, "while associated");
    if (gArgs.l8stats) level8AskCounters();   // printed with the next status
  }
  return blocked;
}

void level8End(IOService *owner, uint64_t now)
{
  if (!gL8.on) return;
  gBgScanHas24Ghz = false;
  btCoexRelease(now);
  reportStack("level 8 ends");
  if (gL8.saeAuth || gL8.live) {
    gL8.saeAuth = false;
    gL8.live = false;
    gL8.txUp = false;
    dpTxStop(gDp);
    netLinkSnapshot(PIANO_WIFI_8021X_STATE_IDLE, false, false);
    if (gNetToldUp) netTellLink(false);
    gL8.lastState = PIANO_WIFI_8021X_STATE_IDLE;
    portSendLink(PIANO_WIFI_8021X_STATE_IDLE);
  }
  IOLockLock(gTxLock);
  netQueueClear(gTxQueue);
  IOLockUnlock(gTxLock);
  IOLockLock(gPortLock);
  netKeysReset(gKeys);
  gPortAuthorizeWanted = gPortLeaveWanted = false;
  saePortResetLocked();
  IOLockUnlock(gPortLock);
  level8Pointers(now, "at its end");
  level8Status(now, "at its end");
  level8Releases("at its end", true);
  note("level 8: EAPOL by message: four-way 1 %u, 2 %u, 3 %u, 4 %u; group 1 %u, 2 %u; other %u; not from the access point %u; "
       "the first frame %llu ms and the first EAPOL frame %llu ms after the association",
       gL8.eapolMsg[1], gL8.eapolMsg[2], gL8.eapolMsg[3], gL8.eapolMsg[4], gL8.eapolMsg[5], gL8.eapolMsg[6], gL8.eapolMsg[0],
       gL8.eapolNotFromAp,
       (unsigned long long)(gL8.firstRxAt && gL8.associatedAt ? gL8.firstRxAt - gL8.associatedAt : 0),
       (unsigned long long)(gL8.firstEapolAt && gL8.associatedAt ? gL8.firstEapolAt - gL8.associatedAt : 0));
  char state[200];
  snprintf(state, sizeof state, "rx %u eapol %u (m1 %u m3 %u) tx %u acked %u keys %u authorized %u", gDp.st.rxFrames,
           gDp.st.rxEapol, gL8.eapolMsg[1], gL8.eapolMsg[3], gDp.st.txFrames, gDp.st.txAcked, gKeys.installed,
           gSta.authorized ? 1u : 0u);
  if (owner) owner->setProperty("piano-wifi-level8", state);
}

// The firmware's answer to a key (the only event level 8 reads itself).
bool level8Event(uint32_t id, const uint8_t *payload, uint32_t length)
{
  if (gL8.on && level8Counters(id, payload, length)) return true;
  if (!gL8.on || id != uint32_t(kWmiEvtVdevInstallKeyComplete)) return false;
  KeyComplete k;
  if (!assocParseKeyComplete(k, payload, length)) return false;
  ++gL8.keyComplete;
  bool match = false;
  if (gPortLock) {
    IOLockLock(gPortLock);
    match = !gL8.keyAnswered && netKeysMatches(gKeys, k.vdevId, k.index, k.flags, k.peer, k.hasStatus);
    IOLockUnlock(gPortLock);
  }
  if (match) {
    gL8.key = k;
    gL8.keyAnswered = true;
  } else {
    static uint32_t unmatchedKeyEvents = 0;
    if (++unmatchedKeyEvents <= 8)
      note("level 8: ignored unmatched key completion (vdev %u, index %u, flags %#x, hasStatus %u, status %u)",
           k.vdevId, k.index, k.flags, k.hasStatus ? 1u : 0u, k.status);
  }
  return true;
}

// The join machine's two entries, not inlined into level7: their own temporaries (a choice, a frame's parts) stay out of
// level7's frame (the ladder's 16 KiB stack).
__attribute__((noinline)) void staBeginOnce(const StaOptions &o, const StaEnv &env, uint64_t now) { staBegin(gSta, o, env, now); }
__attribute__((noinline)) void staRunOnce(uint64_t now)
{
  gSta.scanning = gBgScan == kBgScanSent || nameScanActive(gNameScan);
  staRun(gSta, now);
}

// The wait for the 802.1X client (piano-wifi-clientwait, level 8): true while a WPA2 profile is ready for the join but no
// client is connected to the port and the wait has time left; the join's profile deadline moves along meanwhile. waitFrom is
// the join's own (0 until a wait begins). Not inlined into level7 (the ladder's 16 KiB stack).
__attribute__((noinline)) bool clientWaitHold(uint64_t now, uint64_t &waitFrom, uint32_t generationSeen)
{
  // no port (ctl_register refused it): no client can come, so nothing is waited for
  if (gArgs.level < 8 || !gArgs.clientWaitMs || gSta.profileSet || gSta.step != kStaProfileWait || !gProfileLock || !gPortLock ||
      !gCtlRegistered)
    return false;
  IOLockLock(gProfileLock);
  const bool wpa2 = gProfileSet && gProfileGeneration != generationSeen &&
                    (gProfile.security == PianoWifiSecWpa2Psk || gProfile.security == PianoWifiSecWpa3Sae);
  IOLockUnlock(gProfileLock);
  if (!wpa2) return false;
  IOLockLock(gPortLock);
  const bool client = gCtlUnit != 0;
  const uint32_t connects = gCtlConnects;
  IOLockUnlock(gPortLock);
  if (client) {
    if (waitFrom)
      note("level 7: the 802.1X client connected after %llu ms of the wait (connect %u): the join goes ahead",
           (unsigned long long)(now - waitFrom), connects);
    waitFrom = 0;
    return false;
  }
  if (!waitFrom) {
    waitFrom = now ? now : 1;
    note("level 7: waiting for the 802.1X client (a WPA2 profile, no client on the port, %u connect(s) so far): up to %u s "
         "before the join goes ahead (piano-wifi-clientwait)",
         connects, gArgs.clientWaitMs / 1000);
  }
  if (now >= waitFrom + gArgs.clientWaitMs) {
    note("level 7: no 802.1X client after %u s of waiting: the join goes ahead without one (its handshake will be missed; the "
         "rejoin tries again)",
         gArgs.clientWaitMs / 1000);
    waitFrom = 0;
    return false;
  }
  if (gSta.deadline < now + 1000) gSta.deadline = now + 1000;   // the profile is there: the wait is not the profile's
  return true;
}

// The port opened on this pass: once, the line that says Wi-Fi is back after a restart (and the registry's line); and the
// crash test (piano-wifi-crashtest, once a boot, on a pass a restart began): the chip asked for its crash dump environment
// through MHI's SoC reset request, as the MHI host forces a dump, so that the restart after a crash shows on one boot.
__attribute__((noinline)) void restartTurn(IOService *owner, uint64_t now, uint64_t openedAt, bool stopping)
{
  PassEnd &e = gPass;
  if (!e.opened) {
    e.opened = true;
    gLastNet = gSta.choice.net;   // the next fast restart joins it directly
    gLastNetValid = true;
    fastRejoinSave(gSta.choice.net.ssidRaw, gSta.choice.net.ssidLength, gSta.choice.net.bssid,
                   gSta.choice.net.freq, gSta.security);
    if (e.pass > 1) {
      // (10p said "came only 1890 ms after it began" of a profile that was there at once: levels 2 to 6 took that long; the
      // wait is counted from level 7's start)
      const uint64_t profileWait = e.level7At && e.profileAt > e.level7At + 1000 ? e.profileAt - e.level7At : 0;
      char waited[96] = "";
      if (profileWait)
        snprintf(waited, sizeof waited, "; level 7 waited %llu ms for the join profile", (unsigned long long)profileWait);
      note("restart %u (%s): Wi-Fi is back: the port opened %llu ms after the restart began (pass %u%s)", gRestarts, gRestartWhy,
           (unsigned long long)(now - gRestartBegan), e.pass, waited);
      char line[200];
      snprintf(line, sizeof line, "restart %u (%s): the port opened %llu ms after it began", gRestarts, gRestartWhy,
               (unsigned long long)(now - gRestartBegan));
      owner->setProperty("piano-wifi-restart-last", line);
    }
  }
  if (gArgs.crashTest && !gCrashTestDone && e.pass > 1 && !stopping && gSta.step == kStaAssociated &&
      now >= openedAt + uint64_t(gArgs.crashTest) * 1000) {
    gCrashTestDone = true;
    note("level 7: the crash test (piano-wifi-crashtest=%u): the chip is asked for its crash dump environment now (MHI's SoC "
         "reset request); the restart follows",
         gArgs.crashTest);
    barWr(nullptr, kMhiSocResetReq, kMhiSocResetReqBit);
  }
}

__attribute__((noinline)) void nameScanTurn(IOService *owner, uint64_t now, bool stopping, bool idle = false)
{
  if (!gProfileLock || gUserControl.radioStop()) return;
  const bool mayScan = !stopping && (idle || stationMayScan(gSta, gL8.linkUpTold, gL8.authorizedAt, now));
  static uint8_t names[kScanNamesMax][kSsidMax];
  static uint8_t lengths[kScanNamesMax];
  uint32_t count = 0, serial = 0;
  IOLockLock(gProfileLock);
  const uint32_t asked = gLive.serial;
  const LiveStep step =
      liveAskTake(gLive, mayScan, gBgScan == kBgScanSent, nameScanActive(gNameScan), names, lengths, count, serial);
  IOLockUnlock(gProfileLock);
  switch (step) {
  case kLiveBusy:
    note("level 7: name scan asks up to %u ended busy (-> %d)", asked, kLiveBusyError);
    break;
  case kLiveArmBg:
    gBgScan = kBgScanArmed;
    break;
  case kLiveNames:
    nameScanBegin(gNameScan, names, lengths, count);
    gNameServing = serial;
    gNameScanAt = now;
    gNameProbesBefore = gLink.scan.probes;
    note("level 7: name scan ask %u: %u hidden SSID(s), probing 5 GHz then 2.4 GHz", serial, gNameScan.nameCount);
    break;
  default:
    break;
  }
  for (uint32_t k = 0; k < kScanNamesMax; ++k) bipdetail::wipeBytes(names[k], kSsidMax);
  static WmiScanRequest request;
  switch (nameScanRun(gNameScan, &gLink.chanList, gLink.options.vdevId, gArgs.scanWaitMs, now, request)) {
  case kNameScanSend: {
    const uint32_t kind = gNameScan.kind;
    WmiWriter w;
    const uint32_t n = wmiBuildStartScan(w, gL8Out, sizeof gL8Out, request);
    const int rc = n ? linkSendWmi(gLink, gL8Out, n) : -1;
    if (rc == 0) return;
    if (rc == 1) {
      nameScanSent(gNameScan, request, now);
      if (kind == 2) btCoexSync(true, now);
    } else {
      nameScanNotSent(gNameScan);
    }
    note("level 7: name scan ask %u %s: active probes for %u SSID(s), %u ch: %s", gNameServing,
         kind == 1 ? "5 GHz" : "2.4 GHz", request.ssidCount, request.channelCount, rc == 1 ? "sent" : "refused");
    return;
  }
  case kNameScanOver: {
    const uint32_t ran = gNameScan.ran, refused = gNameScan.refused, late = gNameScan.late, serving = gNameServing;
    if (ran) publishScan(owner, gLink.scan, gArgs.bssid != 0);
    const uint32_t ended = liveEnd([&](LiveAsks &a) { return liveAskScanEnded(a, serving, ran != 0); });
    note("level 7: name scan ask %u done after %llu ms: %u ran, %u refused, %u late; %u probe(s), %u net(s), up to %u",
         serving, (unsigned long long)(now - gNameScanAt), ran, refused, late, gLink.scan.probes - gNameProbesBefore,
         gLink.scan.count, ended);
    gNameServing = 0;
    btCoexSync((gBgScan == kBgScanSent && gBgScanHas24Ghz) || (gL8.live && wmiFreqIs24Ghz(gSta.choice.freq)), now);
    return;
  }
  default:
    return;
  }
}

__attribute__((noinline)) void bgScanTurn(IOService *owner, uint64_t now, bool stopping, bool idle = false)
{
  if (gUserControl.radioStop() || (!idle && !gUserControl.allowed(gUserControl.read()))) return;
  // (review of ee9980a, #3) with the menu binding on (piano-wifi-apple80211), a scan again every piano-wifi-bgscan s while
  // associated, so that the menu's snapshot follows the networks around; without it only the fast pass's one
  const uint64_t policyNow = now ? now : 1;
  const ScanLinkState linkState =
      idle ? ScanLinkState::None
           : scanLinkStateOf(gSta.vdevUp && !gSta.disconnect, gSta.authorized,
                             gSta.vdevStartSent && !staFinished(gSta));
  const uint64_t linkMs = scanLinkElapsedMs(linkState, gL8.authorizedAt, policyNow);
  bool joinedPresent = false;
  if (gSta.vdevUp && !gSta.disconnect && gSta.authorized && gLink.scan.entries) {
    for (uint32_t i = 0; i < gLink.scan.count; ++i) {
      bool match = true;
      for (unsigned k = 0; k < 6; ++k) match = match && (gLink.scan.entries[i].bssid[k] == gSta.bssid[k]);
      if (match) {
        joinedPresent = true;
        break;
      }
    }
  }
  const bool heldFresh = scanHeldFresh(gBgScanPublishedAt, policyNow, gLink.scan.count, joinedPresent);
  const bool policyMayScan = scanShouldGoOnAir(gBgScanAir, linkState, linkMs, heldFresh, nullptr, 0, policyNow);
  const uint32_t reqSeq = __atomic_load_n(&gScanReqSeq, __ATOMIC_ACQUIRE);
  const bool onDemand = reqSeq != 0 && reqSeq != gScanReqTaken;
  if (onDemand && gBgScan != kBgScanSent && !stopping) {
    gScanReqTaken = reqSeq;
    if (!idle && !policyMayScan) {
      // Suppress off-channel scan during 15 s link-settle or 20 s cooldown with fresh held results.
      __atomic_store_n(&gScanReqDoneSeq, reqSeq, __ATOMIC_RELEASE);
      note("level 7: on-demand scan %u suppressed by WifiScanPolicy (held fresh, linkMs %llu)", reqSeq,
           (unsigned long long)linkMs);
    } else {
      gBgScan = kBgScanArmed;
      gScanReqActiveSeq = reqSeq;
    }
  } else if (gBgScan == kBgScanOver && gArgs.bgScanS && gBgScanNext && now >= gBgScanNext && !stopping) {
    gBgScan = kBgScanArmed;
  }
  if (gBgScan == kBgScanArmed && gScanReqActiveSeq != 0 && !idle && !policyMayScan && !stopping) {
    const uint32_t suppressed = gScanReqActiveSeq;
    gScanReqActiveSeq = 0;
    gBgScan = kBgScanOver;
    __atomic_store_n(&gScanReqDoneSeq, suppressed, __ATOMIC_RELEASE);
    note("level 7: armed on-demand scan %u suppressed by WifiScanPolicy (held fresh, linkMs %llu)", suppressed,
         (unsigned long long)linkMs);
  }
  const bool pendingOnDemand = onDemand || gScanReqActiveSeq != 0;
  const bool mayScan = !stopping && (idle || (policyMayScan && (pendingOnDemand || stationMayScan(gSta, gL8.linkUpTold, gL8.authorizedAt, now))));
  if (gBgScan == kBgScanArmed && !nameScanActive(gNameScan) && mayScan) {
    static WmiScanRequest request;   // a few hundred bytes: not on the ladder's stack
    request = gLink.request;         // level 6's channels (the regulatory list's), its dwell times
    gBgScanIdNow = kBgScanId + (gBgScanCount & 1u);   // the two ids in turn: a late event of the last one ends nothing
    request.scanId = gBgScanIdNow;
    request.vdevId = gLink.options.vdevId;
    request.passive = true;
    request.ssidLength = 0;
    request.extraIe = nullptr;
    request.extraIeLength = 0;
    if (!request.channelCount) wmiScanChannels(request, true);
    wmiEnsureFastScanDwell(request);
    WmiWriter w;
    const uint32_t n = wmiBuildStartScan(w, gL8Out, sizeof gL8Out, request);
    const int rc = n ? linkSendWmi(gLink, gL8Out, n) : -1;
    if (rc == 0) return;   // the transport is busy: the next turn
    __atomic_store_n(&gBgScanRefused, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gBgScanDone, false, __ATOMIC_RELEASE);
    gBgScanAt = now;
    gBgScanSeed = gLink.scan.count;
    ++gBgScanCount;
    gBgScan = rc == 1 ? kBgScanSent : kBgScanOver;
    if (rc == 1) {
      gBgScanHas24Ghz = wmiScanHas24Ghz(request);
      scanAirMark(gBgScanAir, nullptr, 0, policyNow);
      btCoexSync(gBgScanHas24Ghz || (gL8.live && wmiFreqIs24Ghz(gSta.choice.freq)), now);
    } else {
      gBgScanHas24Ghz = false;
      if (gScanReqActiveSeq) {
        __atomic_store_n(&gScanReqDoneSeq, gScanReqActiveSeq, __ATOMIC_RELEASE);
        gScanReqActiveSeq = 0;
      }
    }
    // an idle scan is a round of the list (scanExpire); soon after an association ended by itself the idle ones come quicker
    // T-18 (office): a full scan while associated is a round too (wpa_supplicant counts every full scan), so that a long
    // association keeps the list's signals current and forgets what went away; the network the station is on stays
    gBgScanIdle = rc == 1;
    gLink.scan.keepSet = gSta.vdevUp && !gSta.disconnect;
    for (unsigned k = 0; k < 6; ++k) gLink.scan.keepBssid[k] = gLink.scan.keepSet ? gSta.bssid[k] : 0;
    if (gBgScanIdle) scanRoundBegin(gLink.scan);
    const uint32_t every = idle && now < gBgScanQuickUntil && gArgs.bgScanS > kBgScanQuickS ? kBgScanQuickS : gArgs.bgScanS;
    gBgScanNext = every ? now + uint64_t(every) * 1000 : 0;
    note("level 7: background scan: %u channel(s), %s",
         request.channelCount, rc == 1 ? "asked for" : "NOT sent (the command could not be built or was refused)");
    return;
  }
  if (gBgScan == kBgScanSent && (gBgScanDone || now > gBgScanAt + gArgs.scanWaitMs + 3000 || stopping)) {
    gBgScan = kBgScanOver;
    gBgScanHas24Ghz = false;
    btCoexSync(gL8.live && wmiFreqIs24Ghz(gSta.choice.freq), now);
    // 2026-11-23 (PianoWifiScanExpireV1): an idle scan that ran to its end forgets the networks it and the one before did not
    // hear, and the suspect already when it did not hear it; an idle scan that did not end is no round at all
    uint32_t expired = 0;
    if (gBgScanIdle) {
      gBgScanIdle = false;
      if (gBgScanDone && !gBgScanRefused) {
        const bool onNetwork = gSta.vdevUp && !gSta.disconnect;
        const bool looked = gLink.scan.roundFrames != 0;
        expired = scanExpire(gLink.scan, kScanExpireRounds, gBgSuspectSet ? gBgSuspect : nullptr, onNetwork ? gSta.bssid : nullptr);
        if (expired || gBgSuspectSet)
          note("level 7: PianoWifiScanExpireV1 round %u: %u frame(s), %u network(s) forgotten (not heard in %u rounds%s), %u kept",
               gLink.scan.round, gLink.scan.roundFrames, expired, kScanExpireRounds,
               gBgSuspectSet ? (looked ? "; the lost access point looked for" : "; the lost access point kept: nothing heard") : "",
               gLink.scan.count);
        if (looked) gBgSuspectSet = false;
      } else {
        scanRoundAbort(gLink.scan);
      }
    }
    // (review of ee9980a, #1 and #6) a list is published only from a scan that ran to its end and found more than it began
    // with; a refusal, a timeout or a stop keeps the list published before (a fast pass's one seeded entry must never replace
    // the boot's whole list)
    // (a list that began with more than the fast pass's one seeded entry is published refreshed even when it did not grow: its
    // entries' signals and ages are the scan's; and one that forgot a network is published, so that airportd stops seeing it)
    const bool publish = gBgScanDone && !gBgScanRefused && (gLink.scan.count > gBgScanSeed || gBgScanSeed > 1 || expired);
    note("level 7: the background scan %s after %llu ms: %u network(s) in the list (%u before it), %s",
         gBgScanRefused ? "was refused at its start" : gBgScanDone ? "ended" : stopping ? "was cut short by the stop" : "ran out of time",
         (unsigned long long)(now - gBgScanAt), gLink.scan.count, gBgScanSeed,
         publish ? "published" : "not published: the list published before stays");
    if (publish) {
      publishScan(owner, gLink.scan, gArgs.bssid != 0);
      // PR #21 (UniXNU/Ath12kWifi 24e29df): learn regulatory alpha2 passively from beacon 11D Country IE
      // instead of running per-scan 11D offload (which added a 4.88 s stall per scan).
      static char sLearnedCc[3];
      if (!gCountryWanted[0] && !gArgs.country[0] && !sLearnedCc[0] &&
          wmiLearnCountryFromScan(gLink.scan, sLearnedCc)) {
        note("level 7: passive 11D country learned from strongest scan Country IE -> %s (11D offload disabled)",
             sLearnedCc);
      }
    }
    if (gScanReqActiveSeq) {
      __atomic_store_n(&gScanReqDoneSeq, gScanReqActiveSeq, __ATOMIC_RELEASE);
      gScanReqActiveSeq = 0;
    }
  }
}

// Boot 10r: the join's HT/VHT choice logged once its device is started, and a change of machdep.piano_wifi_phy turned into a
// leave (our deauthentication) that the rejoin follows with the new wish.
uint64_t gPhyNotedJoin;   // the join (its machine's start time) whose choice was logged
__attribute__((noinline)) void phyTurn(uint64_t now, bool stopping)
{
  if (gSta.vdevStartSent && gPhyNotedJoin != gSta.began) {
    gPhyNotedJoin = gSta.began;
    const PhyChoice &c = gSta.phy;
    note("level 7: the PHY: %s (wanted %s%s%s), mode %u, %s (centre %u MHz), %u stream(s), %u HT rate(s), peer flags %#x, rate "
         "caps %#x",
         phyKindName(c.kind), phyKindName(gSta.options.phy), c.why[0] ? ": " : "", c.why, c.phyMode,
         c.bw160 ? "160 MHz" : c.bw80 ? "80 MHz" : c.bw40 ? (c.ht40Above ? "40 MHz above" : "40 MHz below") : "20 MHz",
         c.bw160 && c.centerFreq2 ? c.centerFreq2 : (c.centerFreq ? c.centerFreq : gSta.choice.freq),
         c.nss, c.htRateCount, c.peerFlags, c.rateCaps);
    if (c.kind != kPhyLegacy)
      note("level 7: the PHY's peer: HT caps %#x, VHT caps %#x, A-MPDU up to %u bytes, spacing %u us, VHT maps rx %#x tx %#x",
           c.htCaps, c.vhtCaps, c.maxMpdu, c.mpduDensity, c.vhtRxMcs, c.vhtTxMcs);
    if (c.kind == kPhyHe)
      note("level 7: the PHY's HE: ops %#x, mu_mode %#x, bw_nss_ovr %#x, mcs_cnt %u (rx0 %#x tx0 %#x)",
           c.heOpParams, c.heMuMode, c.heBwRxNssOverride, c.peerHeMcsCount, c.peerHe.rx[0], c.peerHe.tx[0]);
    const PhyMetrics m = phyMetrics(c, gSta.choice.net);
    note("level 7: the PHY link: %u Mbit/s, MCS %u, %u MHz, %u stream(s), GI %u ns",
         m.rateMbps, m.mcs, m.bandwidthMhz, m.nss, m.guardIntervalNs);
  }
  if (__atomic_load_n(&gRxbaRejoinAsked, __ATOMIC_ACQUIRE) && !stopping && gSta.step == kStaAssociated) {
    __atomic_store_n(&gRxbaRejoinAsked, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gPhyRejoinAsked, 0u, __ATOMIC_RELEASE);   // one rejoin serves both
    note("level 7: machdep.piano_wifi_rxba=%u (block-ack requests %s): the station leaves its association (our "
         "deauthentication) and joins again with it",
         __atomic_load_n(&gRxbaWanted, __ATOMIC_ACQUIRE), baModeName(__atomic_load_n(&gRxbaWanted, __ATOMIC_ACQUIRE)));
    staStop(gSta, now);
    return;
  }
  if (__atomic_load_n(&gPhyRejoinAsked, __ATOMIC_ACQUIRE) && !stopping && gSta.step == kStaAssociated) {
    __atomic_store_n(&gPhyRejoinAsked, 0u, __ATOMIC_RELEASE);
    note("level 7: machdep.piano_wifi_phy=%u (%s): the station leaves its association (our deauthentication) and joins again "
         "with it",
         __atomic_load_n(&gPhyWanted, __ATOMIC_ACQUIRE), phyKindName(__atomic_load_n(&gPhyWanted, __ATOMIC_ACQUIRE)));
    staStop(gSta, now);
  }
}

// Boot 10s: one block-ack step per turn while associated and the join's own outbox is empty (WifiBa.h). A request accepted: a
// fresh queue descriptor of the pool with the window and the request's starting sequence, the firmware's reorder-queue command
// with the window, then our ADDBA response (in the fourth frame buffer, one 128-byte slot per TID). Declined: the response alone.
// A DELBA of the access point's: a fresh descriptor with the window of one and the command. A command the transport cannot take
// now is tried at the next turn.
__attribute__((noinline)) void baTurn(uint64_t now, bool stopping)
{
  if (gBa.join != gSta.began) {
    const uint32_t total = gBa.total, acc = gBa.totalAccepted, dec = gBa.totalDeclined, end = gBa.totalEnded;
    renew(gBa);
    gBa.join = gSta.began;
    gBa.total = total;
    gBa.totalAccepted = acc;
    gBa.totalDeclined = dec;
    gBa.totalEnded = end;
    return;
  }
  if (stopping || gSta.step != kStaAssociated || !gSta.vdevUp || gSta.disconnect || gSta.outLength) return;
  const StaDma &slots = gStaFrames[kAssocFrameBuffers - 1];
  for (uint32_t k = 0; k < kBaTids; ++k) {
    const uint32_t tid = (gBa.next + k) % kBaTids;
    BaTidState &t = gBa.tid[tid];
    if (!t.pending && !t.delba) continue;
    gBa.next = (tid + 1) % kBaTids;
    const bool accept = t.pending && t.ans.accept;
    if ((accept || t.delba) && !t.queueSent) {
      if (!t.descTaken) {
        bool wrapped = false;
        if (!reoPoolTake(gReoPool, kReoQueueQosBytes, &t.qva, &t.qbus, &wrapped)) {
          note("level 8: block ack, TID %u: no queue memory (the pool is not set up): %s", tid,
               t.delba ? "the window stays" : "the request is not answered");
          ++gBa.failed;
          t.pending = t.delba = false;
          return;
        }
        if (wrapped) note("level 8: the reorder queues' pool started again from its beginning (wrap %u)", gReoPool.wraps);
        t.descTaken = true;
        reoQueueInit(t.qva, tid, t.delba ? 1u : t.ans.window, t.delba ? 0u : t.req.ssn);
      }
      const uint32_t window = t.delba ? 1u : t.ans.window;
      WmiWriter w;
      const uint32_t n = assocBuildReorderQueueSetup(w, gL8Out, sizeof gL8Out, gSta.options.vdevId, gSta.bssid, tid, t.qbus,
                                                     window);
      const int rc = n ? linkSendWmi(gLink, gL8Out, n) : -1;
      if (rc == 0) return;
      if (rc < 0) {
        note("level 8: block ack, TID %u: the reorder-queue command could not be sent", tid);
        ++gBa.failed;
        t.pending = t.delba = false;
        return;
      }
      t.queueSent = true;
      if (t.delba) {
        t.delba = false;
        t.active = false;
        t.window = 1;
        ++gBa.ended;
        ++gBa.totalEnded;
        note("level 8: block ack, TID %u: the access point ended its agreement (reason %u): the queue is back to a window of one",
             tid, t.delbaReason);
        t.queueSent = false;
        t.descTaken = false;
      }
      return;   // the response at the next turn
    }
    if (!t.pending) continue;
    // Under PMF, hold ADDBA Response until PTK is installed so the frame is CCMP-protected.
    if (staPmfActive(gSta) && !gSta.pmfTxProtected) continue;
    // the response (a response of this TID still in flight for less than 500 ms keeps the slot: the firmware reads it by DMA)
    if (t.descId && now < t.sentAt + 500) return;
    if (!slots.va || slots.bytes < kBaTids * kBaFrameSlot) {
      t.pending = false;
      ++gBa.failed;
      return;
    }
    uint8_t *f = slots.va + tid * kBaFrameSlot;
    const bool protect = staPmfActive(gSta) && gSta.pmfTxProtected;
    uint64_t nextPn = gSta.txMgmtPn;
    const uint32_t length = baBuildResponse(f, kBaFrameSlot, gSta.env.ownMac, gSta.bssid, ++gSta.seq, t.req, t.ans,
                                            protect, protect ? &nextPn : nullptr);
    MgmtTx tx;
    tx.vdevId = gSta.options.vdevId;
    tx.descId = baMakeDescId(++gBa.responses);
    tx.freq = 0;
    tx.bus = slots.bus + tid * kBaFrameSlot;
    tx.frame = f;
    tx.bytes = length;
    WmiWriter w;
    const uint32_t n = length ? assocBuildMgmtTx(w, gL8Out, sizeof gL8Out, tx) : 0;
    const int rc = n ? linkSendWmi(gLink, gL8Out, n) : -1;
    if (rc == 0) {
      --gBa.responses;
      --gSta.seq;
      return;
    }
    t.pending = false;
    t.queueSent = false;
    t.descTaken = false;
    if (rc < 0) {
      note("level 8: block ack, TID %u: our response could not be sent", tid);
      ++gBa.failed;
      return;
    }
    if (protect) gSta.txMgmtPn = nextPn;
    t.descId = tx.descId;
    t.sentAt = now;
    ++gBa.total;
    if (t.ans.accept) {
      t.active = true;
      t.window = t.ans.window;
      ++gBa.accepted;
      ++gBa.totalAccepted;
      if (gBa.accepted <= 8)
        note("level 8: block-ack agreement on TID %u: window %u (asked %u), A-MSDU %u (asked %u), timeout %u TU, starting "
             "sequence %u; its queue fresh memory of the pool (take %u), the firmware told, our response %u sent",
             tid, t.ans.window, t.req.window, t.ans.amsdu ? 1u : 0u, t.req.amsdu ? 1u : 0u, t.req.timeout, t.req.ssn,
             gReoPool.takes, tx.descId & kBaDescSeqMask);
    } else {
      ++gBa.declined;
      ++gBa.totalDeclined;
      if (gBa.declined <= 4)
        note("level 8: block-ack request on TID %u declined (status %u, %s): our response %u sent", tid, t.ans.status, t.ans.why,
             tx.descId & kBaDescSeqMask);
    }
    return;
  }
}

// Opt-in MHI M3 keepalive state and callbacks (piano-wifi-m3-sleep=1, default 0).
// Every BAR access checks pcieAccessible(gHwL2) && kPortDebug1LinkUp so unclocked or L2-suspended
// PCIe0 registers are never touched; any error/timeout falls back automatically to cold restart.
MhiM3State gM3;
bool gM3SavedIrqAttached;
uint32_t gM3SavedSpiIntid;
uint32_t gM3SavedMbiMask;

bool m3PcieReady(void *)
{
  return gLinkState && gBarVa && gWin[kWinDbi].va && gWin[kWinGcc].va && gWin[kWinCfg].va &&
         pcieAccessible(gHwL2) && (hwRead(nullptr, kWinDbi, kPortDebug1) & kPortDebug1LinkUp);
}

uint64_t m3NowMs(void *) { return nowMs(); }
void m3DelayMs(void *, uint32_t ms) { IOSleep(ms); }

void m3SetIrqEnabled(void *, bool enabled)
{
  if (!enabled) {
    gM3SavedIrqAttached = __atomic_load_n(&gMsiIrqAttached, __ATOMIC_ACQUIRE) != 0;
    gM3SavedSpiIntid = gMsiIrqSpiRegistered ? __atomic_load_n(&gMsiIrqSpiRegIntid, __ATOMIC_ACQUIRE) : 0u;
    gM3SavedMbiMask = __atomic_load_n(&gMbiSpiAttachedMask, __ATOMIC_ACQUIRE);
    if (gM3SavedSpiIntid) (void)armcpu_spi_set_enabled(gM3SavedSpiIntid, false);
    if (gM3SavedMbiMask) mbiDisableAllVectors();
    __atomic_store_n(&gMsiIrqAttached, 0u, __ATOMIC_RELEASE);
    return;
  }
  if (gM3SavedSpiIntid) (void)armcpu_spi_set_enabled(gM3SavedSpiIntid, true);
  if (gM3SavedMbiMask) {
    uint32_t restored = 0;
    for (uint32_t vec = 0; vec < kMsiMbiVecCount; ++vec) {
      const uint32_t bit = 1u << vec;
      if (!(gM3SavedMbiMask & bit)) continue;
      if (armcpu_spi_set_enabled(mbiIntidForVector(vec), true) == kIOReturnSuccess) restored |= bit;
    }
    __atomic_store_n(&gMbiSpiAttachedMask, restored, __ATOMIC_RELEASE);
  }
  if (gM3SavedIrqAttached) __atomic_store_n(&gMsiIrqAttached, 1u, __ATOMIC_RELEASE);
  gM3SavedIrqAttached = false;
  gM3SavedSpiIntid = 0u;
  gM3SavedMbiMask = 0u;
}

// WCN7850 WMI WoW handshake for MHI M3 keepalive (SM8635 kprobe_cold_init.txt:128-135, WifiHw.h:647):
//   - Enter M3: WMI_WOW_ENABLE_CMDID (0x13004, tag 0x077, 3 words: enable=1) -> HTC_MSG_SUSPEND_COMPLETE (6)
//   - Leave M3: WMI_WOW_HOSTWAKEUP_FROM_SLEEP_CMDID (0x13005, tag 0x078, 1 word: 0) -> WMI_WOW_WAKEUP_HOST_EVENTID (0x13001)
constexpr uint32_t kWmiCmdWowEnable = 0x13004u;
constexpr uint32_t kWmiCmdWowHostWakeupFromSleep = 0x13005u;
constexpr uint32_t kWmiEvtWowWakeupHost = 0x13001u;
constexpr uint32_t kWmiTagWowEnableCmd = 0x077u;
constexpr uint32_t kWmiTagWowHostWakeupFromSleepCmd = 0x078u;
constexpr uint32_t kM3WowTimeoutMs = 2000u;

int m3WowEnable(void *)
{
  if (!m3PcieReady(nullptr) || gLink.endpoint <= 0) return -1;
  uint8_t buf[32] = {};
  WmiWriter w;
  wmiBegin(w, buf, sizeof buf, kWmiCmdWowEnable);
  uint8_t *cmd = wmiStruct(w, kWmiTagWowEnableCmd, 3u);
  wmiPut(cmd, 0u, 1u); // enable WoW
  wmiPut(cmd, 1u, 0u); // pause_iface_config
  wmiPut(cmd, 2u, 0u); // flags
  const uint32_t len = wmiEnd(w);
  if (!len) return -1;

  gLink.htc.lastControl = 0u;
  const uint64_t deadline = nowMs() + kM3WowTimeoutMs;
  bool sent = false;
  while (nowMs() < deadline) {
    if (!m3PcieReady(nullptr) || mhiHealth(gMhiIo, gBoot.bhi).dead()) return -1;
    if (!sent) {
      const int rc = linkSendWmi(gLink, buf, len);
      if (rc < 0) return -1;
      if (rc == 1) sent = true;
    }
    linkPump(gLink, nowMs());
    if (sent) {
      if (gLink.htc.lastControl == kHtcMsgSuspendComplete) return 0;
      if (gLink.htc.lastControl == kHtcMsgNackSuspend) return -1;
    }
    IOSleep(1);
  }
  return -1;
}

struct M3WowWakeCtx {
  bool (*prevHook)(void *, uint32_t, const uint8_t *, uint32_t, uint64_t) = nullptr;
  void *prevCtx = nullptr;
  bool woke = false;
};

bool m3WowWakeHook(void *ctx, uint32_t id, const uint8_t *payload, uint32_t length, uint64_t now)
{
  auto *w = static_cast<M3WowWakeCtx *>(ctx);
  if (id == kWmiEvtWowWakeupHost) {
    w->woke = true;
    return true;
  }
  return w->prevHook ? w->prevHook(w->prevCtx, id, payload, length, now) : false;
}

int m3WowWakeup(void *)
{
  if (!m3PcieReady(nullptr) || gLink.endpoint <= 0) return -1;
  uint8_t buf[24] = {};
  WmiWriter w;
  wmiBegin(w, buf, sizeof buf, kWmiCmdWowHostWakeupFromSleep);
  uint8_t *cmd = wmiStruct(w, kWmiTagWowHostWakeupFromSleepCmd, 1u);
  wmiPut(cmd, 0u, 0u);
  const uint32_t len = wmiEnd(w);
  if (!len) return -1;

  M3WowWakeCtx wakeCtx{gLink.hook, gLink.hookCtx, false};
  gLink.hook = m3WowWakeHook;
  gLink.hookCtx = &wakeCtx;
  gLink.htc.lastControl = 0u;

  const uint64_t deadline = nowMs() + kM3WowTimeoutMs;
  bool sent = false;
  int result = -1;
  while (nowMs() < deadline) {
    if (!m3PcieReady(nullptr) || mhiHealth(gMhiIo, gBoot.bhi).dead()) break;
    if (!sent) {
      const int rc = linkSendWmi(gLink, buf, len);
      if (rc < 0) break;
      if (rc == 1) sent = true;
    }
    linkPump(gLink, nowMs());
    if (sent && (wakeCtx.woke || gLink.htc.lastControl == kHtcMsgWakeFromSuspend)) {
      result = 0;
      break;
    }
    IOSleep(1);
  }
  gLink.hook = wakeCtx.prevHook;
  gLink.hookCtx = wakeCtx.prevCtx;
  return result;
}

// Attempts an in-place MHI M3 suspend/wake cycle inside level 7 (owning thread for all WMI/MHI/DMA).
// Returns true if firmware was kept alive and cleanly resumed in M0; false if the caller must fall
// back to normal teardown + cold restart (with l2-sleep=1 PME_Turn_Off when enabled).
bool m3ParkCycle(uint32_t &sleepsSeen, uint32_t &wakesSeen)
{
  const uint32_t sleepNow = __atomic_load_n(&gSleeps, __ATOMIC_SEQ_CST);
  const MhiM3Ops ops = {nullptr, m3PcieReady, m3NowMs, m3DelayMs, m3SetIrqEnabled, m3WowEnable, m3WowWakeup};
  const uint64_t enterAt = nowMs();
  if (!mhiM3Enter(gM3, gMhiIo, gBoot.bhi, ops, 500u)) {
    note("power: MHI M3 enter failed (%s); falling back to cold restart (l2-sleep=%u)",
         mhiM3ErrorName(gM3.error), gArgs.l2Sleep);
    return false;
  }
  // mhiM3ShouldBypassL2(true, gM3) is now true: keep rails, WLAN_EN, PERST# and PCIe0 powered.
  note("power: MHI M3 keepalive engaged for system sleep %u in %llu ms (l2-sleep bypassed; enters=%u fallbacks=%u)",
       sleepNow, (unsigned long long)(nowMs() - enterAt), gM3.enters, gM3.fallbacks);
  __atomic_store_n(&gParked, 1u, __ATOMIC_SEQ_CST);
  if (__atomic_load_n(&gParkedFor, __ATOMIC_SEQ_CST) < sleepNow) {
    __atomic_store_n(&gParkedFor, sleepNow, __ATOMIC_SEQ_CST);
    parkAckSignal();
  }
  for (;;) {
    const uint32_t epoch = gParkGate.epoch();
    if (__atomic_load_n(&gRadioStopped, __ATOMIC_ACQUIRE) || gUserControl.radioStop()) {
      __atomic_store_n(&gParked, 0u, __ATOMIC_SEQ_CST);
      note("power: shutdown/radio-stop arrived during MHI M3 park; falling back to full teardown");
      return false;
    }
    if (__atomic_load_n(&gWakes, __ATOMIC_SEQ_CST) >= __atomic_load_n(&gSleeps, __ATOMIC_SEQ_CST)) break;
    parkWait(epoch, false, 0);
  }
  const uint64_t wakeAt = nowMs();
  const bool resumed = mhiM3Leave(gM3, gMhiIo, gBoot.bhi, gMhiRegLen, ops, 500u);
  __atomic_store_n(&gParked, 0u, __ATOMIC_SEQ_CST);
  if (!resumed) {
    note("power: MHI M3 resume failed (%s) after %llu ms; falling back to cold restart (l2-sleep=%u)",
         mhiM3ErrorName(gM3.error), (unsigned long long)(nowMs() - wakeAt), gArgs.l2Sleep);
    return false;
  }
  __atomic_store_n(&gStopRequested, 0u, __ATOMIC_SEQ_CST);
  if (__atomic_load_n(&gWakes, __ATOMIC_SEQ_CST) < __atomic_load_n(&gSleeps, __ATOMIC_SEQ_CST)) {
    // Back-to-back system sleep arrived before gStopRequested cleared: let outer loop handle it cleanly.
    __atomic_store_n(&gStopRequested, 1u, __ATOMIC_SEQ_CST);
  }
  sleepsSeen = __atomic_load_n(&gSleeps, __ATOMIC_SEQ_CST);
  wakesSeen = __atomic_load_n(&gWakes, __ATOMIC_SEQ_CST);
  note("power: MHI M3 fast resume to M0 succeeded in %llu ms (no firmware reload; leaves=%u fallbacks=%u)",
       (unsigned long long)(nowMs() - wakeAt), gM3.leaves, gM3.fallbacks);
  return true;
}

// The radio powered down between two passes (level 8's restart): WLAN_EN low and PERST# asserted, the PCIe NoC's vote and the
// rails' owner bit given back while this driver holds them, and the link's state renewed (stopRadio's teardown looks at it:
// nothing may reach the endpoint's registers any more).
void chipDown(PowerState &power, const Options &opt)
{
  __atomic_store_n(&gRadioUsable, 0u, __ATOMIC_SEQ_CST);
  aspmRestoreNow("chipDown");
  msiIrqDisarm("chipDown");
  const bool held = gChipHeld;
  PcieSleepState pcieDown;
  if (gArgs.l2Sleep && gWin[kWinTlmm].va) {
    pcieDown = pcieSuspendNow(power, opt, [held] { if (held) wcnPut(); }).down;
    gChipHeld = false;
  } else {
    if (gWin[kWinTlmm].va) safeOff(gHw, power, opt);
    pcieDown = held ? chipRelease() : (gArgs.l2Sleep ? pcieDownNowL2() : pcieDownNow());
  }
  linkReset(gLink);
  gLinkRunning = false;
  IOLog("PianoWifi: pcie0 sleep: down %u gdsc %08x/%08x clkref %08x\n",
        pcieDown.ok(), pcieDown.gdscAfter, pcieDown.phyGdscAfter, pcieDown.clkrefAfter);
  note("restart: the radio is powered down (WLAN_EN low, PERST# asserted%s; PCIe0 down %u gdsc %08x/%08x clkref %08x)",
       held ? "; the PCIe NoC's vote and the rails' owner bit given back" : "",
       pcieDown.ok(), pcieDown.gdscAfter, pcieDown.phyGdscAfter, pcieDown.clkrefAfter);
}

// Every level's state as at the boot, before a restart's pass (the chip is powered down: nothing of the window is in use any
// more, so its allocations start again from its beginning). The DMA window, its translation, the SMMU's stream, the windows'
// mappings, BAR0's, the join profile, the 802.1X port and en0's attachment are kept.
__attribute__((noinline)) void ladderReset()
{
  aspmRestoreNow("ladderReset");
  msiIrqDisarm("ladderReset");
  gArena.used = 0;
  gArena.allocations = 0;
  gArena.failures = 0;
  piano_wifi_firmware_close();
  renew(gImage);
  renew(gContexts);
  renew(gIpcr);
  gIpcrPlanned = false;
  renew(gBoot);
  gLinkState = nullptr;
  renew(gRddm);
  gRddmArmed = false;
  gCrashReported = false;
  if (gMsiDiagLock) IOLockLock(gMsiDiagLock);
  renew(gMsi);
  gMsiSinkVa = nullptr;
  gMsiSinkBus = 0;
  gMsiSinkPageBus = 0;
  gMsiDataBase = kMsiSinkData;
  if (gMsiDiagLock) IOLockUnlock(gMsiDiagLock);
  gChipDead = false;
  gM0Events = gM1Answers = 0;
  gM3.status = kM3Awake;
  gM3.error = kM3ErrNone;
  renew(gRouter);
  renew(gClient);
  gQrtrUnrouted = 0;
  gWlfwInstance = kWlfwInstanceWord;
  renew(gCe);
  if (gHttPtr) renew(gHtt);
  gHttPlanned = false;
  if (gDpPtr) renew(gDp);
  gDpPlanned = false;
  linkReset(gLink);
  gLinkRunning = false;
  if (gProfileLock) IOLockLock(gProfileLock);
  renew(gSta);
  if (gProfileLock) IOLockUnlock(gProfileLock);
  for (StaDma &f : gStaFrames) renew(f);
  renew(gStaReoq);
  renew(gStaReoq2);
  renew(gReoPoolMem);
  renew(gReoPool);
  {
    const uint32_t total = gBa.total, acc = gBa.totalAccepted, dec = gBa.totalDeclined, end = gBa.totalEnded;
    renew(gBa);
    gBa.total = total;
    gBa.totalAccepted = acc;
    gBa.totalDeclined = dec;
    gBa.totalEnded = end;
  }
  gStaPlanned = false;
  gL7EndedOnRequest = false;
  renew(gL8);
  if (gPortLock) {
    IOLockLock(gPortLock);
    netKeysRadioReset(gKeys);
    IOLockUnlock(gPortLock);
  }
  if (gAwdlBridge) gAwdlBridge->resetRadioPass();
  renew(gRates);
  renew(gVdevCounters);
  gSyncAfterLevel5 = 0;   // levels 4 and 5 hold their lines again (piano-wifi-defer=3), as at the boot
}

// The rejoin's back-off: the transport and the data path kept running (their turns) until it ends, a stop is asked for, the
// link stops or the chip dies. Not inlined into level7, whose frame stays small (the ladder's 16 KiB stack).
void countryTurn(IOService *owner, uint64_t now, bool joining);

__attribute__((noinline)) const char *rejoinWait(IOService *owner, uint32_t waitMs, bool &stoppedOnRequest,
                                                 uint64_t &stopRequestedAt)
{
  const uint64_t until = nowMs() + waitMs;
  while (nowMs() < until) {
    const uint64_t now = nowMs();
    if (__atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE)) {
      stoppedOnRequest = true;
      if (!stopRequestedAt) stopRequestedAt = now;
      if (gArgs.awdl && gArgs.level >= 8 && gAwdlBridge && gAwdlBridge->state != AwdlState::Off) {
        gAwdlBridge->beginShutdown(now, 200u);
      }
      return nullptr;
    }
    if (!gUserControl.allowed(gUserControl.read())) return nullptr;
    linkRun(gLink, now);
    if (gLink.step == kLinkStopped) return linkErrorName(gLink.error);
    countryTurn(owner, now, false);
    if (gArgs.level >= 8) level8Turn(now);
    if (mhiHealth(gMhiIo, gBoot.bhi).dead()) {
      gChipDead = true;
      return "the chip died";
    }
    if (gL8.on && awdlNeedsFastWake()) waitForTx(false, false, now);
    else IOSleep(20);
  }
  return nullptr;
}

__attribute__((noinline)) void userStopScans()
{
  const uint32_t ids[3] = {gBgScan == kBgScanSent ? gBgScanIdNow : 0u,
                           nameScanActive(gNameScan) && gNameScan.sent && !gNameScan.done ? gNameScan.scanId : 0u,
                           gSta.scanAsked && !gSta.scanDone ? gSta.scanId : 0u};
  for (uint32_t id : ids) {
    if (!id) continue;
    WmiScanRequest request;
    request.scanId = id;
    WmiWriter w;
    uint8_t command[64];
    const uint32_t n = wmiBuildStopScan(w, command, sizeof command, request);
    int rc = 0;
    const uint64_t until = nowMs() + 300;
    do {
      rc = n ? linkSendWmi(gLink, command, n) : -1;
      if (rc) break;
      linkRun(gLink, nowMs());
      IOSleep(2);
    } while (nowMs() < until);
    note("PianoWifiPowerLifecycleV1 stop scan: %s", rc == 1 ? "sent" : "transport refused or timed out");
  }
  // an idle round cut short counts for nothing (PianoWifiScanExpireV1)
  if (gBgScanIdle && gBgScan == kBgScanSent) scanRoundAbort(gLink.scan);
  gBgScanIdle = false;
  if (gBgScan != kBgScanNone) gBgScan = kBgScanArmed;
  gBgScanNext = 0;
  if (nameScanActive(gNameScan)) {
    nameScanEnd(gNameScan);
    gNameServing = 0;
  }
  liveEnd([](LiveAsks &a) { return liveAskEnd(a, 0, kLiveBusyError, true); });
}

// Each turn of level 7 after the link's (its hand-off turn sends a country asked and a new domain's channel list): a
// domain whose list went out is published (the front end's word moves), and a station on a channel that domain does not allow
// leaves it (our deauthentication; the rejoin chooses among the channels it allows); then a SET 51 of the front end's is taken
// and, once the link has its result, answered. `joining`: the join loop, where a station may be up.
__attribute__((noinline)) void countryTurn(IOService *owner, uint64_t now, bool joining)
{
  if (gLink.reg.seen && gLink.regApplied == gLink.regAccepted && gLink.regAccepted != gRegPublished) {
    publishRegDomain(owner, 7);
    note("level 7: the channel list of that domain went out: %u channel(s) (%u passive, %u radar); the scans visit them",
         gLink.chanList.count, gLink.chanList.passive, gLink.chanList.radar);
    RegChannel on;
    const bool channelAllowed = regChannel(gLink.reg, gSta.choice.freq, on) && on.allowed;
    if (staShouldLeaveForCountry(gSta, joining, channelAllowed)) {
      note("level 7: the station's channel (%u MHz) is outside the domain of %s: it leaves (our deauthentication), the rejoin "
           "chooses among the domain's channels", gSta.choice.freq, gLink.reg.alpha2);
      staStop(gSta, now);
    } else if (joining && gSta.vdevUp && !gSta.disconnect && gSta.choice.freq && !channelAllowed &&
               gSta.step == kStaAssociated && gSta.authorized) {
      note("level 7: keeping active association on %u MHz across regulatory update to %s (new domain applies on next join/scan)",
           gSta.choice.freq, gLink.reg.alpha2);
    }
  }
  const uint32_t ask = __atomic_load_n(&gCountryAsk, __ATOMIC_ACQUIRE), serial = ask >> 16;
  if (serial && serial != gCountryTaken && !gCountryServing) {
    gCountryTaken = serial;
    const char want[3] = {char(ask >> 8), char(ask), 0};
    if (!countryValid(want)) return;   // withdrawn: its requester gave up before it was taken
    if (!linkSetCountry(gLink, want, now)) {
      countryAnswer(serial, EBUSY);
      return;
    }
    gCountryServing = serial;
    note("level 7: the country: %s asked (SET 51); the firmware's domain is %s", want,
         gLink.reg.seen ? gLink.reg.alpha2 : "unknown");
  }
  if (!gCountryServing || gLink.countryState != kCountryIdle || gLink.countryResult == kCountryNone) return;
  const int result = gLink.countryResult;
  if (result == kCountrySet || result == kCountryAlready)
    for (unsigned i = 0; i < 3; ++i) gCountryWanted[i] = gLink.countryAsked[i];   // a restart's pass asks for it again
  const int error = result == kCountrySet || result == kCountryAlready ? 0 : result == kCountryRefused ? EINVAL : ETIMEDOUT;
  const uint64_t took =
      gLink.countrySentAt && gLink.countryDoneAt > gLink.countrySentAt ? gLink.countryDoneAt - gLink.countrySentAt : 0;
  note("level 7: the country %s: %s%s (%llu ms, status %u); the radio's domain is %s -> %d", gLink.countryAsked,
       linkCountryResultName(result), error ? ": the firmware keeps its domain" : "", (unsigned long long)took,
       gLink.countryStatus, gLink.reg.seen ? gLink.reg.alpha2 : "unknown", error);
  countryAnswer(gCountryServing, error);
  gCountryServing = 0;
}

int level7(IOService *owner)
{
  using namespace stadetail;
  stage(700, "level 7: the join on level 6's virtual device");
  // Window memory: the frames (the firmware reads each by DMA until its completion) and the 17 reorder queues.
  if (!gStaPlanned) {
    bool ok = true;
    for (unsigned i = 0; i < kAssocFrameBuffers && ok; ++i) {
      gStaFrames[i].va = arenaAlloc(gArena, kAssocFrameBytes, &gStaFrames[i].bus);
      gStaFrames[i].bytes = kAssocFrameBytes;
      ok = gStaFrames[i].va != nullptr;
    }
    if (ok) {
      gStaReoq.va = arenaAlloc(gArena, kStaReoqBytes, &gStaReoq.bus);
      gStaReoq.bytes = kStaReoqBytes;
      ok = gStaReoq.va != nullptr;
    }
    if (ok && gArgs.reoPool && !gReoPoolMem.va) {
      gReoPoolMem.va = arenaAllocAligned(gArena, kReoPoolBytes, kWifiIommuGranule, &gReoPoolMem.bus);
      gReoPoolMem.bytes = gReoPoolMem.va ? kReoPoolBytes : 0;
      if (gReoPoolMem.va) reoPoolInit(gReoPool, gReoPoolMem.va, gReoPoolMem.bus, gReoPoolMem.bytes);
      note("level 7: the reorder queues' pool: %s (%u KiB; each join's queues and each block-ack agreement's queue fresh "
           "memory until the chip is powered down)",
           gReoPoolMem.va ? "planned" : "NOT planned (no room in the window): the queues alternate between two blocks",
           kReoPoolBytes >> 10);
    }
    gStaPlanned = ok;
  }
  if (!gStaPlanned) {
    stage(-700, "level 7: the DMA window has no room for the frames and the reorder queues");
    return -1;
  }
  linkAttachStationDp(gLink, gArgs.level, gDpPlanned ? &gDp : nullptr);
  if (gArgs.level == 7 && gArgs.l7Probe) {
    if (gLink.stationDp) stationDpReport("handoff");
    else note("level 7 DP inactive: no programmed data path with an announced refill ring");
  }
  StaOptions o;
  o.flags = gArgs.l7;
  o.vdevId = gLink.options.vdevId;
  o.vdevNss = gLink.vdevNss;
  o.profileWaitMs = gArgs.l7wait;
  o.stepMs = gArgs.l7step;
  o.frameWaitMs = gArgs.l7frame;
  if (gArgs.l7Probe && bootArg("piano-wifi-authdelay", 0) == 1) o.authDelayMs = 500;
  o.qwzOrder = gArgs.l7Probe && bootArg("piano-wifi-qwz", 0) == 1;
  if (o.qwzOrder) note("level 7: qwz order, VDEV first, peer delay %u ms after START_RESP", o.authDelayMs);
  o.frameTries = gArgs.l7tries;
  o.holdMs = gArgs.l7hold;
  o.rescans = gArgs.l7scans;
  o.scanWaitMs = gArgs.scanWaitMs;
  StaEnv env;
  env.ownMac = gLink.vdevMac;
  env.scan = &gLink.scan;
  env.reg = &gLink.reg;
  env.heRadio = &gLink.caps.heRadio;
  env.heRadio2g = &gLink.caps.heRadio2g;
  env.fwVhtCaps = gLink.caps.heRadio.vht5 ? gLink.caps.heRadio.vht5 : gLink.caps.vhtCaps;
  env.svc11ax = gLink.caps.he;
  env.svcAggrFlag = gLink.caps.svcAggrFlag == WmiSupport::Present;
  env.chanList = &gLink.chanList;
  env.htt = (gHttPlanned && gLink.httEndpoint > 0) ? &gHtt : nullptr;
  for (unsigned i = 0; i < kAssocFrameBuffers; ++i) env.frame[i] = gStaFrames[i];
  env.reoq = gStaReoq;
  o.maxCandidates = gArgs.l7cands;
  note("level 7: piano-wifi-l7=%#x (parameters %u, peer data %u, peer map %u, 5 GHz first %u, radar %u, deauth %u, %s frames, "
       "dry run %u, transmit power %u, directed probes %u, next access point %u, nss chain params %u, custom aggr %u)",
       o.flags, (o.flags & kStaFlagParams) ? 1u : 0u, (o.flags & kStaFlagPeerData) ? 1u : 0u, (o.flags & kStaFlagPeerMap) ? 1u : 0u,
       (o.flags & kStaFlagPrefer5) ? 1u : 0u, (o.flags & kStaFlagRadarOk) ? 1u : 0u, (o.flags & kStaFlagDeauth) ? 1u : 0u,
       (o.flags & kStaFlagNativeWifi) ? "native Wi-Fi" : "802.3", (o.flags & kStaFlagNoJoin) ? 1u : 0u,
       (o.flags & kStaFlagTxPower) ? 1u : 0u, (o.flags & kStaFlagDirected) ? 1u : 0u, (o.flags & kStaFlagNextAp) ? 1u : 0u,
       (o.flags & kStaFlagNssChainParams) ? 1u : 0u, (o.flags & kStaFlagCustomAggrSize) ? 1u : 0u);
  note("level 7: the profile waited for up to %u ms (the sysctl%s), %u try(s) of %u ms per frame, up to %u access point(s), "
       "watched %u ms%s, %u scan(s) of our own",
       o.profileWaitMs, gArgs.l7file ? " or its root-only file, read every 2 s" : " only", o.frameTries, o.frameWaitMs,
       o.maxCandidates, o.holdMs, o.holdMs ? "" : " (until a suspend)", o.rescans);
  note("level 7: the device %u (its address from %s), 2G/5G NSS %u/%u, %u network(s) in the list, the data interface %s; %u frame "
       "buffer(s) and %u bytes of reorder queues in the window",
       o.vdevId, gLink.vdevMacFrom, o.vdevNss.twoG, o.vdevNss.fiveG, gLink.scan.count,
       env.htt ? "connected (the peer map is waited for)" : "not connected",
       kAssocFrameBuffers, kStaReoqBytes);
  gSta.note = staNote;
  gSta.report = staReport;
  gSta.onSaeRx = saeAuthRx;
  gSta.ctx = nullptr;
  if (gCountryServing) {   // a SET 51 the last pass's link ended under: that link is gone
    countryAnswer(gCountryServing, ECANCELED);
    gCountryServing = 0;
  }
  const uint64_t started = nowMs();
  gLevel7Owner = owner;
  if (gArgs.level >= 8) {
    level8Begin(started);
    if (gArgs.awdl) awdlRadioUp(owner, gLink.vdevNss.fiveG);
  }
  // The rejoin (level 8, piano-wifi-rejoin): one join per pass of this loop; after an association ends, the next pass waits
  // its back-off and joins again from the profile. The reorder queues alternate between two blocks of the window, so a new
  // peer's queues never reuse the memory of the one just deleted.
  // (review F5: after 60 s the back-off grows to 2 and then 5 minutes rather than give up, so that a network switched off for
  // the night costs a join every 5 minutes and is joined again when it is back; table lives in WifiRetryPolicy.h)
  // (a restart's pass begins after the wake that began it: that wake is not one this pass slept through)
  uint32_t joins = 0, rejoinStep = 0, lastNativeGeneration = 0, wakesSeen = gWakes, sleepsSeen = gSleeps;
  bool stoppedOnRequest = false, preTxAsserted = false;
  uint64_t firstOpenAt = 0, stopRequestedAt = 0;
  const char *why = nullptr;
  uint32_t sendWaits = 0;
  // a fast pass scans beside its association (bgScanTurn); with the menu binding on, every pass does, and again periodically
  gBgScan = gPass.fast || gArgs.bgScanS ? kBgScanArmed : kBgScanNone;
  gBgScanNext = 0;
  gBgScanAir = {};
  gBgScanIdle = gBgSuspectSet = false;
  gBgScanQuickUntil = 0;
  if (!gPass.level7At) gPass.level7At = nowMs();
  if (gPass.fast && gLastNetValid && gLink.scan.capacity) {
    // the fast restart: the last network as the only entry of the list (level 6 did not scan)
    gLink.scan.entries[0] = gLastNet;
    gLink.scan.entries[0].heardRound = gLink.scan.round;
    gLink.scan.count = 1;
    note("level 7: the fast restart: the last network (%u MHz, channel %u) is joined directly, without a scan", gLastNet.freq,
         unsigned(gLastNet.channel));
  }
  for (;;) {
  // In native mode only a fresh SET20 can start a station attempt.
  gLink.hook = staHook;
  for (;;) {
    const uint32_t user = gUserControl.read();
    if (gUserControl.radioStop() || __atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE)) {
      const bool sysSleep = __atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE) != 0 &&
                            !__atomic_load_n(&gRadioStopped, __ATOMIC_ACQUIRE) &&
                            !gUserControl.radioStop() &&
                            !(gStopWhy[0] == 's' && gStopWhy[1] == 'h');
      if (sysSleep && gArgs.m3Sleep && gArgs.level >= 8 && gArgs.sleepOff == 2 &&
          gChipHeld && gBoot.bhi && !gChipDead) {
        if (m3ParkCycle(sleepsSeen, wakesSeen)) continue;
      }
      stoppedOnRequest = true;
      break;
    }
    const uint64_t now = nowMs();
    const WifiJoinRequest request = joinRequest();
    if (gUserControl.allowed(user) && request.canStart(now)) {
      if (request.nativeOwner && request.generation && request.generation != lastNativeGeneration) {
        rejoinStep = 0;
        lastNativeGeneration = request.generation;
      }
      if (gBgScan == kBgScanSent || nameScanActive(gNameScan)) userStopScans();
      break;
    }
    gUserControl.stopped(user);  // no station exists between joins
    if (request.nativeOwner && !request.terminal && request.result(now) == 9)
      recordAppleJoin(request.generation, 9, now);
    linkRun(gLink, now);
    countryTurn(owner, now, false);
    if (gArgs.level >= 8) level8Turn(now);
    nameScanTurn(owner, now, false, true);
    if (request.nativeOwner &&
        (gArgs.bgScanS || gScanReqActiveSeq != 0 || gBgScan == kBgScanSent ||
         __atomic_load_n(&gScanReqSeq, __ATOMIC_ACQUIRE) != gScanReqTaken)) {
      if (gBgScan == kBgScanNone) gBgScan = kBgScanArmed;
      bgScanTurn(owner, now, false, true);
    }
    if (gLink.step == kLinkStopped || mhiHealth(gMhiIo, gBoot.bhi).dead()) { why = "the idle firmware stopped"; break; }
    IOSleep(20);
  }
  if (stoppedOnRequest || why) break;
  ++joins;
  bool poolQueues = false;
  if (gReoPool.va) {
    // boot 10s: the queues of this join fresh memory (boot 10r's joins 4-7 reused an earlier QoS peer's and never got their
    // first frames)
    StaDma q;
    bool wrapped = false;
    if (reoPoolTake(gReoPool, kStaReoqBytes, &q.va, &q.bus, &wrapped)) {
      q.bytes = kStaReoqBytes;
      env.reoq = q;
      poolQueues = true;
      if (wrapped) note("level 7: the reorder queues' pool started again from its beginning (wrap %u)", gReoPool.wraps);
    }
  }
  if (!poolQueues && joins > 1) {
    if (!gStaReoq2.va) {
      gStaReoq2.va = arenaAlloc(gArena, kStaReoqBytes, &gStaReoq2.bus);
      gStaReoq2.bytes = kStaReoqBytes;
    }
    env.reoq = (joins % 2 == 0 && gStaReoq2.va) ? gStaReoq2 : gStaReoq;
  }
  if (joins > 1 || poolQueues)
    note("level 7: join %u's reorder queues: %s", joins,
         poolQueues ? "fresh memory of the pool" : (joins % 2 == 0 ? "the second block" : "the first block"));
  profileBeforeJoin(joins == 1 ? "at the join's start" : "before the rejoin");
  o.phy = __atomic_load_n(&gPhyWanted, __ATOMIC_ACQUIRE);
  o.kickoutEnds = gArgs.kickoutEnds != 0;
  o.scanFirst = gRejoinScanCause != 0 || gRejoinNeedRescan;
  if (o.scanFirst) {
    const FastRejoinCache cached = fastRejoinSnapshot();
    if (cached.valid) {
      scanRoundBegin(gLink.scan);
      o.fastRejoin = cached;
      o.fastRejoinMinRound = gLink.scan.round;
      note("level 7: fast rejoin cache armed (channel %u MHz, ssid %u B, sec %u, probe %u ms)",
           cached.channelMhz, unsigned(cached.ssidLength), unsigned(cached.security), kFastRejoinProbeMs);
    }
    note("level 7: PianoWifiRejoinScanV1 join %u: %s: %s", joins,
         gRejoinScanCause ? staDisconnectName(gRejoinScanCause) : "prior join failed before association",
         cached.valid ? "directed single-channel probe first, full-band fallback on miss" : "one scan of our own before the choice");
  }
  staBeginOnce(o, env, nowMs());
  uint32_t probeFrames = gLink.mgmtFrames;
  bool txWaiting = false;
  uint64_t authQueuedAt = 0;
  unsigned authSamples = 0;
  unsigned beforeSamples = 0;
  constexpr unsigned sampleMs[] = {20, 100, 300};
  constexpr unsigned beforeMs[] = {2, 5, 10, 20, 100, 300};
  if (gArgs.l7Probe) {
    gSta.profileSet = false;
    const bool matched = staProbeTarget(gSta, gArgs.l7Target);
    note("level 7: association probe: %s (no keys, no fallback)", matched ? "AP matched" : "no matching AP in scan");
  }
  gLink.hook = staHook;
  uint32_t generation = 0;
  uint64_t nextFileTry = 0;
  bool stopping = false, profileNoted = false, dropThisJoin = false, clientWaitOver = false;
  uint64_t stopAt = 0, clientWaitFrom = 0;
  uint32_t userStop = 0;
  bool userStopped = false;
  why = nullptr;
  while (!staFinished(gSta)) {
    const uint64_t now = nowMs();
    // a system sleep and its wake with the radio kept on (level 8): noted once each, the association looked at by the turn
    if (gSleeps != sleepsSeen || gWakes != wakesSeen) {
      if (gWakes != wakesSeen)
        note("level 7: woke from system sleep %u during %s (the association %s)", gWakes, staStepName(gSta.step),
             gSta.disconnect ? "ended" : gSta.vdevUp ? "is still up as far as the firmware has said" : "was not up");
      sleepsSeen = gSleeps;
      wakesSeen = gWakes;
    }
    // piano-wifi-droptest=S: once, S s after the port first opened, the station leaves (its own deauthentication) and the
    // rejoin must bring it back without anybody
    if (gArgs.level >= 8 && gSta.authorized && !firstOpenAt) firstOpenAt = now;
    if (firstOpenAt) {
      restartTurn(owner, now, firstOpenAt, stopping);
      nameScanTurn(owner, now, stopping);
      bgScanTurn(owner, now, stopping);
    }
    const uint32_t user = gUserControl.read();
    const WifiJoinRequest request = joinRequest();
    if (!stopping && (gUserControl.pending(user) || gUserControl.radioStop())) {
      userStop = user;
      userStopped = true;
      userStopScans();
      staStop(gSta, now, 300u);
      stopping = true;
      stopAt = now;
      note("PianoWifiPowerLifecycleV1 teardown serial %u: deauth, vdev down, peer delete, vdev stop",
           WifiUserControl::serial(user));
    }
    if (!stopping && request.nativeOwner) {
      const bool replaced = generation && generation != request.generation;
      const bool expired = request.result(now) == 9;
      if (replaced || expired || (!generation && !request.canStart(now))) {
        if (expired) recordAppleJoin(request.generation, 9, now);
        staStop(gSta, now, 300u);
        stopping = true;
        stopAt = now;
      }
    }
    phyTurn(now, stopping);
    baTurn(now, stopping);
    const bool timedDrop = gArgs.dropTest && !gDropDone && firstOpenAt &&
                           now >= firstOpenAt + uint64_t(gArgs.dropTest) * 1000;
    if (!stopping && gSta.step == kStaAssociated && gSta.authorized &&
        (timedDrop || __atomic_load_n(&gLinkDropRequested, __ATOMIC_ACQUIRE))) {
      const uint32_t requestedKind = __atomic_exchange_n(&gLinkDropRequested, 0u, __ATOMIC_ACQ_REL);
      const bool requestedDrop = requestedKind != 0;
      if (timedDrop) gDropDone = true;   // once a boot (a restart's pass does not drop again)
      // T-18 (PianoWifiLossSimV1): kind 2 is the office's loss on the tablet's own bench: the teardown is ours (the access
      // point stays on the air) but everything after it takes the path of a beacon miss (an end not ours: the rejoin scans
      // first, the lost access point is the suspect, the idle scans come every 30 s, airportd sees an involuntary link down)
      const bool simulateNotOurs = requestedKind == 2 && !timedDrop;
      dropThisJoin = !simulateNotOurs;
      if (simulateNotOurs) {
        gSta.disconnect = kStaDiscBeaconMiss;
        gSta.disconnectReason = 0;
        gSta.disconnectMs = gSta.associatedAt ? uint32_t(now - gSta.associatedAt) : 0;
        note("level 7: PianoWifiLossSimV1 the association ends as a beacon miss would (the teardown ours, the rejoin not)");
        stadetail::say(gSta, kStaRepDisconnect, gSta.disconnect, 0);
        stadetail::beginTeardown(gSta, now);   // the firmware's roam event (beacon miss) takes exactly this step (WifiSta.h)
      }
      if (requestedDrop) note("PianoWifiUsable2 link-loss probe consumed: authorized station teardown, user intent unchanged");
      note("level 7: the drop test (piano-wifi-droptest=%u): the station leaves its association now (our deauthentication); "
           "the rejoin follows",
           gArgs.dropTest);
      if (!simulateNotOurs) staStop(gSta, now);   // the teardown sends our deauthentication: the access point drops us as it would on its own
    }
    if (!stopping && (__atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE) || levelLate())) {
      const bool requested = __atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE) != 0;
      if (requested) {
        stoppedOnRequest = true;
        if (!stopRequestedAt) stopRequestedAt = now;
      }
      note("level 7: %s during %s: the join is taken down",
           requested ? (gStopWhy[0] == 's' && gStopWhy[1] == 'h' ? "a shutdown or restart asked the radio to stop"
                                                                 : "a suspend asked the radio to stop")
                     : "the level's hard deadline passed",
           staStepName(gSta.step));
      // a suspend's power hook waits 2.5 s for this thread: each answer of the teardown is then waited for 300 ms at most
      staStop(gSta, now, requested ? 300u : 0u);
      stopping = true;
      stopAt = now;
    }
    if (gArgs.awdl && gArgs.level >= 8 && gAwdlBridge && gAwdlBridge->state != AwdlState::Off) {
      const bool requested = __atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE) != 0 || gUserControl.radioStop();
      if (requested || levelLate()) gAwdlBridge->beginShutdown(now, requested ? 200u : kAwdlStepTimeoutMs);
    }
    if (stopping && now > stopAt + (__atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE) ? 1500u : 8000u)) {
      why = "the teardown did not finish in time";
      break;
    }
    linkRun(gLink, now);
    if (gArgs.l7Probe && !stopping && !gSta.profileSet && gSta.step == kStaProfileWait && gLink.mgmtFrames != probeFrames) {
      probeFrames = gLink.mgmtFrames;
      if (staProbeTarget(gSta, gArgs.l7Target)) note("level 7: association probe: AP matched after handoff");
    }
    if (gLink.step == kLinkStopped) {
      why = linkErrorName(gLink.error);
      break;
    }
    countryTurn(owner, now, !stopping);
    if (generation == request.generation && !stopping)
      recordAppleJoin(generation, staAppleAssociateResult(gSta), nowMs());
    const bool txBlocked = gArgs.level >= 8 && level8Turn(now);
    // The root-only profile file, read by the kext itself while the join waits (a RAM probe's Data may have no helper): when
    // there is one, it is the profile's source (§13.2); the sysctl is the way in without one.
    if (!gSta.profileSet && gArgs.l7file && gSta.step == kStaProfileWait && now >= nextFileTry && gProfileLock) {
      nextFileTry = now + 2000;
      profileFileCheck("while the join waits");
    }
    // a WPA2 profile waits for the 802.1X client (piano-wifi-clientwait), once per join: its end, either way, lets it pass
    bool holdForClient = false;
    if (!clientWaitOver) {
      const bool waiting = clientWaitFrom != 0;
      holdForClient = clientWaitHold(now, clientWaitFrom, generation);
      if (waiting && !clientWaitFrom) clientWaitOver = true;
    }
    if (!gArgs.l7Probe && !stopping && !holdForClient && !gSta.profileSet && profileToSta(gSta, generation, now) && !profileNoted) {
      profileNoted = true;
      if (!gPass.profileAt) gPass.profileAt = now;
      note("level 7: the join profile was handed over after %llu ms: a network name of %u byte(s), %s, the access point %s "
           "(none of it is logged)",
           (unsigned long long)(now - started), unsigned(gSta.ssidLength), piano_wifi_security_name(gSta.security),
           gSta.bssidGiven ? "given" : "not given");
    }
    const bool scheduled = beforeSamples < sizeof beforeMs / sizeof beforeMs[0] &&
                           now - gSta.vdevStartedAt >= beforeMs[beforeSamples];
    if (gArgs.l7Probe && !stopping && !authQueuedAt && staPreAuthCheckDue(gSta, now, scheduled)) {
      if (scheduled) ++beforeSamples;
      const MhiHealth h = mhiHealth(gMhiIo, gBoot.bhi);
      if (h.gone || h.dead()) {
        gChipDead = true;
        why = h.gone ? "the chip stopped responding before authentication" : "the chip died before authentication";
        break;
      }
      if (gBoot.bhi) {
        const uint32_t d2 = barRd(nullptr, gBoot.bhi + kBhiErrDbg2);
        const uint32_t d3 = barRd(nullptr, gBoot.bhi + kBhiErrDbg3);
        const bool asserted = d2 == 0x014fbff9u && d3 == 0x4d8u;
        if (scheduled || (!txWaiting && gSta.step == kStaAuth) || asserted)
          note("level 7: VDEV +%u ms before TX BHI %08x/%08x events %u last %#x diag %u mgmt %u DP %u",
               unsigned(now - gSta.vdevStartedAt), d2, d3, gLink.events, gLink.lastEvent, gLink.startTrace.diag.count,
               gLink.mgmtEvents - gSyncMgmtStart, gLink.stationEntries);
        if (asserted) {
          preTxAsserted = true;
          stationDpReport("pre-TX assertion");
          note("level 7: pre-TX firmware assertion signature, skipping authentication");
          staStop(gSta, now, 300);
          stopping = true;
          stopAt = now;
        }
      }
    }
    if (authQueuedAt && authSamples < 3 && now - authQueuedAt >= sampleMs[authSamples]) {
      ++authSamples;
      note("level 7: auth +%u ms credits %d CE sent/done %u/%u TX completions %u last event %#x",
           unsigned(now - authQueuedAt), gLink.endpoint > 0 ? int(gLink.htc.ep[gLink.endpoint].credits) : -1,
           gCe.sent, gCe.completions, gSta.txCompletions, gLink.lastEvent);
      logBhiErr("level 7 auth sample", gBoot.bhi);
    }
    staRunOnce(now);
    if (gSta.outLength) {
      if (gArgs.l7Probe && !txWaiting) {
        const uint32_t cmd = wmiGet(gSta.out, 0) & kWmiCmdIdMask;
        if (cmd == kWmiCmdPeerCreate) logBhiErr("level 7 before peer", gBoot.bhi);
        if (cmd == kWmiCmdPeerReorderQueueSetup && gSta.tidsSent == 1) logBhiErr("level 7 before REO", gBoot.bhi);
        if (cmd == kWmiCmdVdevStart) {
          stationDpReport("before VDEV");
          logBhiErr("level 7 before VDEV", gBoot.bhi);
          note("level 7: kiwi VDEV bytes %u fixed %#x channel %#x freq %u info %#x queues %u",
               gSta.outLength, wmiGet(gSta.out, 1), wmiGet(gSta.out, 34), wmiGet(gSta.out, 35),
               wmiGet(gSta.out, 38), gSta.tidsSent);
        }
      }
      const bool firstAuth = gArgs.l7Probe && gSta.step == kStaAuth && !authQueuedAt;
      if (firstAuth && !txWaiting) {
        logBhiErr("level 7 before auth", gBoot.bhi);
        note("level 7: kiwi TX bytes %u fixed %#x frame %u inline %u DMA high %#x",
             gSta.outLength, wmiGet(gSta.out, 1), wmiGet(gSta.out, 7), wmiGet(gSta.out, 8), wmiGet(gSta.out, 6));
      }
      const int rc = linkSendWmi(gLink, gSta.out, gSta.outLength);
      if (firstAuth && rc == 1) {
        authQueuedAt = now;
        gLink.startTrace.beforeAuth = false;
      }
      if (gArgs.l7Probe && (gSta.step == kStaAuth || gSta.step == kStaAssoc || gSta.step == kStaTeardown) &&
          (rc || !txWaiting)) {
        note("level 7: WMI send step %d cmd %#x try %u rc %d credits %d CE sent/done %u/%u TX completions %u last event %#x",
             gSta.step, wmiGet(gSta.out, 0) & kWmiCmdIdMask, gSta.tries, rc,
             gLink.endpoint > 0 ? int(gLink.htc.ep[gLink.endpoint].credits) : -1,
             gCe.sent, gCe.completions, gSta.txCompletions, gLink.lastEvent);
        logBhiErr("level 7 TX", gBoot.bhi);
      }
      txWaiting = rc == 0;
      if (rc == 1) {
        staSent(gSta, now);
        if (gSta.options.qwzOrder && gSta.lastCommandStep == kStaPeerCreate)
          note("level 7: qwz PEER_CREATE sent at VDEV +%u ms, target sync %u",
               unsigned(now - gSta.vdevStartedAt), gSta.syncMatched);
      } else if (rc == 0) ++sendWaits;
      else {
        why = "the copy engine refused a command";
        break;
      }
    }
    if (mhiHealth(gMhiIo, gBoot.bhi).dead()) {
      note("level 7: the chip reported a system error or its crash dump environment during %s (the last command went out at "
           "step %u)",
           staStepName(gSta.step), gSta.lastCommandStep);
      gChipDead = true;
      why = "the chip died";
      break;
    }
    // Adaptive TX/RX poll: piano-wifi-poll-us during active traffic, 2 ms .. machdep.piano_wifi_idle_poll_ms when idle.
    if (gL8.on && (gSta.step != kStaProfileWait || awdlNeedsFastWake())) {
      bool portBusy = false;
      if (gPortLock) {
        IOLockLock(gPortLock);
        portBusy = gKeys.inFlight || gKeys.pairwiseWaiting || gKeys.groupWaiting || gKeys.igtkWaiting ||
                   gPortAuthorizeWanted || gPortLeaveWanted || gSaePortAuth.count > 0 || gPortAuthDonePending;
        IOLockUnlock(gPortLock);
      }
      // An in-flight background scan does not lock backoff at 2 ms: bgScanEvent wakes waitForTx immediately on
      // completion/refusal, and waitForTx caps idle sleep to kTxIdlePollBgScanCapMs and the scan timeout deadline.
      const bool controlBusy = portBusy || gSta.outLength != 0 || !gL8.selectionSent;
      waitForTx(txBlocked, controlBusy, now);
    } else IOSleep(gSta.step == kStaProfileWait ? 20 : 2);
  }
  const uint64_t finishedAt = nowMs();
  recordAppleJoin(generation, 2, finishedAt);
  // an end that was not ours (the firmware's beacon miss, the access point's deauthentication or disassociation, a kickout with
  // piano-wifi-kickout-ends=1) makes the next join scan first; any other end clears it
  // 2026-11-23 (20261123-wifi-rejoin/ANALYSIS.md): a join that failed before an association keeps the cause, so that every
  // rejoin after such an end scans first until one associates (the access point may be gone, or back on another channel)
  const bool notOurs = !userStopped && !dropThisJoin;
  const bool failedBeforeAssoc = notOurs && !gSta.disconnect && !gSta.associatedAt;
  gRejoinScanCause = notOurs && gSta.disconnect ? gSta.disconnect : failedBeforeAssoc ? gRejoinScanCause : 0;
  gRejoinNeedRescan = retryShouldRescanBeforeJoin(notOurs, gSta.disconnect, gSta.error, gSta.associatedAt, gRejoinNeedRescan);
  // PianoWifiScanExpireV1: the access point of an association that ended by itself, or of a join it never answered, is looked
  // for by the next idle scan (soon: the idle scans come quicker for a while) and forgotten when that scan does not hear it
  if (notOurs && gSta.choice.found && (gSta.disconnect || (failedBeforeAssoc && !gSta.authAnswered))) {
    for (unsigned i = 0; i < 6; ++i) gBgSuspect[i] = gSta.bssid[i];
    gBgSuspectSet = true;
    const uint64_t at = nowMs();
    gBgScanQuickUntil = at + kBgScanQuickMs;
    gBgScanNext = at;   // a background scan still running ends first; the idle one follows at once
    if (gBgScan == kBgScanOver || gBgScan == kBgScanNone) gBgScan = kBgScanArmed;
    note("level 7: PianoWifiScanExpireV1 join %u ended by %s: the next idle scan looks for its access point (idle scans every "
         "%u s for %u min)", joins, gSta.disconnect ? staDisconnectName(gSta.disconnect) : "no answer from the access point",
         gArgs.bgScanS > kBgScanQuickS ? kBgScanQuickS : gArgs.bgScanS, kBgScanQuickMs / 60000);
  }
  if (gSta.fastRejoinAttempted)
    note("level 7: fast rejoin probe %s (fallback=%u)",
         gSta.fastRejoinHit ? "HIT (skipped full-band scan)" : "MISS",
         gSta.fastRejoinFallback ? 1u : 0u);
  if (userStopped || gSta.fastRejoinFallback || gSta.error == kStaErrAuthRefused || gSta.error == kStaErrSecurity)
    fastRejoinClear();
  if (gArgs.level >= 8) level8Follow(nowMs());
  bool keyUncertain = false;
  if (gPortLock) {
    IOLockLock(gPortLock);
    if (gKeys.inFlight) netKeysReset(gKeys);
    keyUncertain = gKeys.completionUncertain;
    IOLockUnlock(gPortLock);
  }
  if (userStopped) {
    if (gUserControl.radioStop()) stoppedOnRequest = true;
    // A power cycle is acknowledged only after physical power down. A
    // station leave completes here, before any new profile is allowed to run.
    if (!(userStop & WifiUserControl::kCycle)) gUserControl.stopped(userStop);
    note("PianoWifiPowerLifecycleV1 station stopped serial %u: down %u, peer %u, stop %u",
         WifiUserControl::serial(userStop), gSta.downSent ? 1u : 0u, gSta.peerDeleted ? 1u : 0u,
         gSta.vdevStopped ? 1u : 0u);
    if (!stoppedOnRequest && !keyUncertain) {
      if (!joinRequest().canStart(nowMs())) note("PianoWifiAppleJoinV1 station idle: waiting for another SET20");
      continue;
    }
  }
  if (keyUncertain && !why && !stoppedOnRequest) {
    note("level 7: a firmware key install stayed unanswered across teardown: restarting the radio to clear firmware state");
    why = "an unanswered firmware key install requires a radio restart";
    break;
  }
  stationSyncReport();   // includes an early exit before a station state transition
  gLink.startTrace.beforeAuth = false;
  if (gArgs.l7Probe) stationStartReport();
  // Keep AWDL WMI event delivery active across rejoinWait() and awdlShutdownBounded() without touching finished gSta.
  gLink.hook = (gArgs.awdl && gArgs.level >= 8) ? awdlOnlyHook : nullptr;
  if (!why && !stoppedOnRequest && joinRequest().nativeOwner) {
    bool rearmed = false;
    const RetryDecision decision = retryEvaluate(
        notOurs, true, gArgs.level >= 8 && gArgs.rejoin, gSta.authorized,
        rejoinStep, gSta.error, gSta.disconnect, gSta.associatedAt, gRejoinNeedRescan);
    if (decision.shouldRetry && gProfileLock) {
      IOLockLock(gProfileLock);
      const uint64_t at = nowMs();
      if (gProfileSet && gProfileFromMenu && gUserControl.allowed(gUserControl.read()) && !gJoinRequest.canStart(at)) {
        gJoinRequest.rearm(at, __atomic_load_n(&gRestarts, __ATOMIC_ACQUIRE), decision.waitMs);
        rearmed = true;
      }
      IOLockUnlock(gProfileLock);
    }
    if (!rearmed) {
      note("PianoWifiAppleJoinV1 station idle: waiting for another SET20 (retry=%s step=%u rescan=%u)",
           retryClassName(decision.cls), unsigned(rejoinStep), decision.shouldRescan ? 1u : 0u);
      continue;
    }
  }
  // ---- the rejoin's decision: only an association that ended or a join that failed with a transient error, never a stop,
  // a dead chip, a dead link, or a permanent/credential error
  const bool joinEndedByItself = !why && !stoppedOnRequest && retryIsTransient(gSta.error, gSta.disconnect);
  if (gArgs.level >= 8 && gPass.fast && !firstOpenAt && joinEndedByItself) {
    // a fast join that did not open the port: the pass ends, and the restart that follows scans (the network may have moved)
    note("level 7: the fast restart's join did not open the port (%s): the pass ends; the next restart scans as the boot does",
         gSta.disconnect ? staDisconnectName(gSta.disconnect) : staErrorName(gSta.error));
    why = "the fast join did not open the port";
    gPass.fastJoinFailed = true;
  } else if (gArgs.level >= 8 && gArgs.rejoin && joinEndedByItself) {
    const bool wasUp = gSta.vdevUp;
    if (gSta.authorized) rejoinStep = 0;   // a port that opened: the next one starts the back-off afresh
    const uint32_t waitMs = retryBackoffMs(rejoinStep);
    if (rejoinStep < (kRetryBackoffSteps - 1u)) ++rejoinStep;
    note("level 7: join %u ended (%s%s): joining again in %u s, from the profile", joins,
         wasUp ? "the association ended: " : "the join failed: ",
         dropThisJoin ? "the drop test's own leave" : gSta.disconnect ? staDisconnectName(gSta.disconnect)
                                                    : wasUp ? "the station left (a stop or the 802.1X client's LEAVE)"
                                                            : staErrorName(gSta.error),
         waitMs / 1000);
    why = rejoinWait(owner, waitMs, stoppedOnRequest, stopRequestedAt);
    if (!why && !stoppedOnRequest) continue;
  }
  break;
  }   // the rejoin's loop
  if (why) note("level 7: the loop ended early: %s (step %d: %s)", why, gSta.step, staStepName(gSta.step));
  const bool done = gSta.step == kStaDone;
  if (gArgs.l7Probe)
    note("level 7: probe results at exit: %u BSSs, %u management events, %u ignored, %u WMI events, last event %#x",
         gLink.scan.count, gLink.mgmtFrames, gLink.scan.ignored, gLink.events, gLink.lastEvent);
  const int at = done ? gSta.step : gSta.failedStep;
  const char *secName = !gSta.rsn ? (gSta.profileSet ? "open" : "no profile")
                      : gSta.akm == kRsnAkmSae
                          ? (gSta.saeH2e ? "WPA3-SAE (CCMP, PMF, H2E)" : "WPA3-SAE (CCMP, PMF)")
                      : gSta.akm == kRsnAkmPskSha256
                          ? (gSta.pmf ? "WPA2-PSK-SHA256 (CCMP, PMF)" : "WPA2-PSK-SHA256 (CCMP)")
                          : (gSta.pmf ? "WPA2-PSK (CCMP, PMF)" : "WPA2-PSK (CCMP, PSK)");
  note("level 7: %s after %llu ms (step %d: %s%s%s); %s; %u join(s)", done ? "done" : stoppedOnRequest ? "stopped on request" : "stopped",
       (unsigned long long)(nowMs() - started), at, staStepName(at), done ? "" : ", ", done ? "" : staErrorName(gSta.error),
       secName, joins);
  note("level 7: %u command(s) (%u transport wait(s)), %u event(s), %u management frame(s) of the join and %u of others, %u "
       "frame(s) built, %u queued, %u completed, %u acknowledged",
       gSta.commands, sendWaits, gSta.events, gSta.mgmtOurs, gSta.mgmtOthers, gSta.descId, gSta.txQueued,
       gSta.txCompletions, gSta.txAcked);
  note("level 7: the join: the peer %s%s, %u reorder queue(s), the device %s, authentication %s (status %u), association %s "
       "(status %u, AID %u), the station %s%s; the end: %s%s",
       gSta.peerCreated ? "created" : "not created", gSta.peerMapped ? " and mapped" : "", gSta.tidsSent,
       gSta.vdevStarted ? "started" : "not started", gSta.authAnswered ? "answered" : "not answered", gSta.authStatus,
       gSta.assocAnswered ? "answered" : "not answered", gSta.assocStatus, gSta.aid, gSta.vdevUp ? "up" : "not up",
       gSta.authorized ? " and authorised" : gSta.rsn && gSta.vdevUp ? " (the keys are piece 3's: not authorised)" : "",
       staDisconnectName(gSta.disconnect), gSta.disconnect ? "" : (gSta.vdevUp ? " (the watch ran out)" : ""));
  if (gHttPlanned)
    note("level 7: the data interface: %u peer map(s), %u unmap(s), %u message(s) in; refill: the firmware's tail at %u; radio "
         "buffer rings filled to %u and %u; status buffers given back %u, error entries %u",
         gHtt.peerMaps, gHtt.peerUnmaps, gHtt.t2hMessages, gHtt.refillTaken, gHtt.macBufFilled[0], gHtt.macBufFilled[1],
         gHtt.statusRecycled, gHtt.errorsSeen);
  if (gArgs.l7Probe) stationDpReport("exit");
  if (gArgs.level >= 8) {
    if (gArgs.awdl) {
      const bool radioStopRequested =
          stoppedOnRequest || __atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE) != 0 || gUserControl.radioStop();
      const bool sleepQuiesce = radioStopRequested && gStopWhy && strcmp(gStopWhy, "suspend") == 0;
      if (radioStopRequested && !stopRequestedAt) stopRequestedAt = nowMs();
      // Keep STA + AWDL + linkTeardown inside stopRadio()'s power-hook window;
      // synchronous system sleep quiesces AWDL within <45 ms (15 ms/step).
      uint32_t awdlCapMs = kAwdlStepTimeoutMs;
      if (sleepQuiesce) {
        awdlCapMs = kAwdlSleepQuiesceBudgetMs;
      } else if (radioStopRequested) {
        const uint64_t now = nowMs();
        const uint64_t elapsed = (stopRequestedAt && now >= stopRequestedAt) ? (now - stopRequestedAt) : 0ull;
        const uint64_t rem = elapsed < 1500ull ? (1500ull - elapsed) : 0ull;
        awdlCapMs = rem < 400ull ? uint32_t(rem) : 400u;
      }
      awdlShutdownBounded(owner, awdlCapMs,
                          sleepQuiesce ? kAwdlSleepQuiesceStepMs : (radioStopRequested ? 200u : kAwdlStepTimeoutMs),
                          sleepQuiesce);
    }
    level8End(owner, nowMs());
  }
  gLink.hook = nullptr;
  gLevel7Owner = nullptr;
  char state[200];
  snprintf(state, sizeof state, "step %d %s%s%s; aid %u, status %u/%u, %s", at, staStepName(at), done ? "" : ": ",
           done ? "" : staErrorName(gSta.error), gSta.aid, gSta.authStatus, gSta.assocStatus, staDisconnectName(gSta.disconnect));
  owner->setProperty("piano-wifi-level7", state);
  // The profile's copy and PMF/SAE key material in the join are wiped: the name and secrets do not linger.
  staPmfReset(gSta);
  staSaeReset(gSta);
  for (unsigned i = 0; i < kSsidMax; ++i) gSta.ssid[i] = 0;
  for (unsigned i = 0; i < kSsidMax; ++i) gSta.choice.net.ssidRaw[i] = 0;
  for (unsigned i = 0; i < sizeof gSta.choice.net.ssid; ++i) gSta.choice.net.ssid[i] = 0;
  fastRejoinCacheClear(gSta.options.fastRejoin);
  gSta.ssidLength = 0;
  if (preTxAsserted && gArgs.rddm) dumpL6FailureState();
  linkTeardown();
  gLinkRunning = false;
  if (preTxAsserted && gArgs.rddm) forceRddmAndReport("level 7 pre-TX assertion");
  __atomic_store_n(&gRadioUsable, 0u, __ATOMIC_SEQ_CST);
  // A stop that a suspend or a shutdown asked for is the level's normal end, not its failure (boot 10i's "FAILED at stage
  // 718" was the restart that ended the run).
  gL7EndedOnRequest = stoppedOnRequest && !gChipDead;
  return done || gL7EndedOnRequest ? 0 : -1;
}
}  // namespace

// ------------------------------------------------------------------------------------------------------------ the service
// ---- the shutdown's watch (piano-wifi-haltwatch) ----
// macOS's "Halt/Restart Timed Out" (IOPlatformExpert's panic 30 s after a halt or restart began) ends every reboot of the 27.3
// line, with this driver or without it (a run of 2026-11-13 had no PianoWifi at all), and names nothing. From this driver's own
// shutdown notice a helper thread names, at +8 s and +20 s, the services whose shutdown is not acknowledged yet (the power
// manager's halt worker leaves its "PMShutdown" property on a service while its handler runs) and the power-plane services
// with a power change in progress (the power manager's own record, IOPowerManagement, carries MachineState then): what holds
// the halt. Reads only.
static const char *findText(const char *text, const char *word)   // the kernel has no strstr
{
  for (; text && *text; ++text) {
    const char *a = text, *b = word;
    while (*a && *b && *a == *b) ++a, ++b;
    if (!*b) return text;
  }
  return nullptr;
}

static void haltWatchReport(unsigned atS)
{
  char pending[320] = "", changing[320] = "";
  unsigned nPending = 0, nChanging = 0, nPower = 0;
  size_t pAt = 0, cAt = 0;
  if (IORegistryIterator *it = IORegistryIterator::iterateOver(gIOServicePlane, kIORegistryIterateRecursively)) {
    while (IORegistryEntry *entry = it->getNextObject()) {
      if (!entry->propertyExists("PMShutdown")) continue;
      ++nPending;
      if (pAt + 48 < sizeof pending)
        pAt += size_t(snprintf(pending + pAt, sizeof pending - pAt, "%s%s (%#llx)", pAt ? ", " : "", entry->getName(),
                               (unsigned long long)entry->getRegistryEntryID()));
    }
    it->release();
  }
  erhai_log::logf("PianoWifi: ",
                  "halt watch +%u s: the halt has not ended; %u service(s) with the shutdown not acknowledged%s%s", atS,
                  nPending, nPending ? ": " : "", pending);
  if (IORegistryIterator *it = IORegistryIterator::iterateOver(gIOPowerPlane, kIORegistryIterateRecursively)) {
    while (IORegistryEntry *entry = it->getNextObject()) {
      OSObject *pm = entry->copyProperty("IOPowerManagement");
      if (!pm) continue;
      ++nPower;
      OSSerialize *text = OSSerialize::withCapacity(512);
      if (text && pm->serialize(text)) {
        const char *t = text->text();
        const char *m = t ? findText(t, "MachineState") : nullptr;
        if (m) {
          ++nChanging;
          // the number after the key: <key>MachineState</key><integer size="32">0x..</integer>
          const char *v = findText(m, "<integer");
          v = v ? strchr(v, '>') : nullptr;
          char value[16] = "?";
          if (v) {
            unsigned i = 0;
            for (++v; *v && *v != '<' && i + 1 < sizeof value; ++v) value[i++] = *v;
            value[i] = 0;
          }
          if (cAt + 56 < sizeof changing)
            cAt += size_t(snprintf(changing + cAt, sizeof changing - cAt, "%s%s (%#llx, state %s)", cAt ? ", " : "",
                                   entry->getName(), (unsigned long long)entry->getRegistryEntryID(), value));
        }
      }
      OSSafeReleaseNULL(text);
      pm->release();
    }
    it->release();
  }
  erhai_log::logf("PianoWifi: ",
                  "halt watch +%u s: %u of %u power-plane service(s) with a power change in progress%s%s", atS, nChanging,
                  nPower, nChanging ? ": " : "", changing);
}

static volatile uint32_t sHaltWatching;   // a watch is running (a later shutdown notice arms another once it has ended)
static void haltWatch(void *, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-wifi-haltwatch");
  IOSleep(8000);
  haltWatchReport(8);
  IOSleep(12000);
  haltWatchReport(20);
  __atomic_store_n(&sHaltWatching, 0u, __ATOMIC_RELEASE);
}

constexpr int kPassEnd = 0, kPassUnmap = 1;   // how a pass of the ladder ended (PianoWifi::runPass)

class PianoWifi : public IOService {
  OSDeclareDefaultStructors(PianoWifi)
  bool hardwareWorkerStarted = false;
  void run();
  bool runSurvey();
  bool runCalPass(PowerState &power, const Options &opt);
  int runPass(uint32_t pass, PowerState &power, const Options &opt);
  bool restartWait(uint32_t pass, PowerState &power, const Options &opt);
  static void thread(void *self, wait_result_t);

  static void stopThread(void *self, wait_result_t);
  static void parkThread(void *self, wait_result_t);

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
  void systemWillShutdown(IOOptionBits specifier) override;
};

OSDefineMetaClassAndStructors(PianoWifi, IOService)

IOService *PianoWifi::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool PianoWifi::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  if (!gParkLock) {
    gParkLock = IOLockAlloc();
    if (!gParkLock) {
      note("start: IOLockAlloc(gParkLock) failed");
      return false;
    }
  }
  if (gArgs.level >= 6) allocateLists();
  note("start: piano-wifi=%u spmi=%u smmu=%u cmddb=%u hwcg=%u delay=%u repeat=%u samples=%u (WCN7850 %04x:%04x on PCIe0 %#llx)",
       gArgs.level, gArgs.spmi, gArgs.smmu, gArgs.cmddb, gArgs.hwcg, gArgs.delay, gArgs.repeat, gArgs.samples, kEndpointVendor,
       kEndpointDevice, (unsigned long long)kParf);
  if (gArgs.level >= 2)
    note("levels: 1 survey, 2 power, 3 link%s%s%s (gen %u, physeq %u, rcg %u, blind %u, release %u, stop %u, dma %u MiB, "
         "phase timeout %u ms, qmi timeout %u ms, iova %u, mode %u, shadow %u, wmi timeout %u ms, scan wait %u ms, band %u, "
         "bssid %u)",
         gArgs.level >= 4 ? ", 4 MHI firmware" : "", gArgs.level >= 5 ? ", 5 QMI" : "",
         gArgs.level >= 8   ? ", 6 the copy engine, the transport and a scan, 7 the join, 8 the data path"
         : gArgs.level >= 7 ? ", 6 the copy engine, the transport and a scan, 7 the join"
         : gArgs.level >= 6 ? ", 6 the copy engine, the transport and a scan"
                            : "",
         gArgs.gen, gArgs.physeq, gArgs.rcg,
         gArgs.blind, gArgs.release, gArgs.stop, gArgs.dmaMib, gArgs.fwTimeoutMs, gArgs.qmiTimeoutMs, gArgs.iova, gArgs.mode,
         gArgs.shadow, gArgs.wmiTimeoutMs, gArgs.scanWaitMs, gArgs.band, gArgs.bssid);
  if (gArgs.level >= 3)
    note("options: noc %u (the PCIe NoC's bus clock manager voted before level 3's clocks)", gArgs.noc);
  if (gArgs.level >= 4)
    note("options: socreset %u (the chip's power-on reset before BHI), msi %u (MSI into a sink page), irq %u (msi_mode %u, wdt %u ms), "
         "ctxearly %u (MHI contexts before the doorbell), ras %u (TLP counters)",
         gArgs.socreset, gArgs.msi, gArgs.irq, gArgs.msiMode, gArgs.msiWatchdogMs, gArgs.ctxearly, gArgs.ras);
  if (gArgs.level >= 4)
    note("options: rddm %u (crash dump), defer %u (lines held from the doorbell, printed by a helper thread), wake %u (device "
         "wake), deadline %u ms (each level's hard deadline)",
         gArgs.rddm, gArgs.defer, gArgs.wake, gArgs.deadlineMs);
  if (gArgs.q6dump) note("options: q6dump %#x", gArgs.q6dump);
  if (gArgs.rxdmaDiag) note("options: rxdmadiag %#x", gArgs.rxdmaDiag);
  if (gArgs.q6peek) note("options: q6peek %#x", gArgs.q6peek);
  if (gArgs.fwlog) note("options: fwlog %#x", gArgs.fwlog);
  if (gArgs.dpFull23) note("options: dp-full23 %u", gArgs.dpFull23);
  if (gArgs.level > 8) note("piano-wifi=%u: levels above 8 are not implemented; running up to level 8", gArgs.level);
  note("level 1: loads only, nothing written%s", (gArgs.spmi || gArgs.level >= 2) ? "; SPMI observer read commands for the PMIC part"
                                                                               : "");
  setProperty("piano-wifi", gArgs.level, 32);
  setProperty("piano-wifi-awdl", gArgs.awdl, 32);
  {
    uint8_t mac[6] = {};
    boardMac(mac);
    if (OSData *macData = OSData::withBytes(mac, sizeof mac)) {
      setProperty("local-mac-address", macData);
      macData->release();
    }
  }
  // Level 7's join profile has a way in from level 6 on (the scan's list is what a join picks from); nothing reads it below.
  if (gArgs.level >= 6) registerJoinSysctl();
  // en0's way in (PianoWifiNet.h) and PianoAirLink's opt-in AWDL bridge exist before PianoWifi registers.
  awdlRegister();
  if (gArgs.level >= 6) netRegister();
  if (gArgs.level >= 8) portRegister();
  if (gArgs.level >= 4) registerIrqStatsSysctl();
  if (gArgs.level >= 8) registerPsSysctl();
  if (gArgs.level >= 6) registerPhySysctls();
  // From level 2 on something is powered, so the driver joins the power tree: its kOff stops the radio (the power contract,
  // package/include/Sm8750PowerContract.h). Below level 2 nothing of the chip is on and there is nothing to do.
  if (gArgs.level >= 2) {
    const IOReturn rc = sm8750power::join(this);
    if (rc != kIOReturnSuccess) note("the power tree refused this driver (%#x): a suspend will not stop the radio", rc);
  }
  // Registered so that a lookup by class finds it: PianoWifiEthernet copies the scan list and the virtual device's address from
  // this driver's properties (boot 10a: unregistered, it found nothing and kept its own default address).
  registerService();
  // Firmware lives on stock modem_a FAT (::/image/kiwi/), read directly via NativeUfs; start the ladder worker immediately.
  thread_t worker = nullptr;
  retain();
  __atomic_store_n(&gLadderActive, 1u, __ATOMIC_RELEASE);
  __atomic_store_n(&hardwareWorkerStarted, true, __ATOMIC_RELEASE);
  if (kernel_thread_start(&PianoWifi::thread, this, &worker) != KERN_SUCCESS) {
    __atomic_store_n(&gLadderActive, 0u, __ATOMIC_RELEASE);
    parkAckSignal();
    __atomic_store_n(&hardwareWorkerStarted, false, __ATOMIC_RELEASE);
    unregisterIrqStatsSysctl();
    release();
    note("start: kernel_thread_start failed");
    return false;
  }
  thread_deallocate(worker);
  return true;
}

void PianoWifi::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-wifi");
  gLadderThread = current_thread();
  gStackStart = ml_stack_remaining();
  gStackLeast = gStackStart;
  auto *service = static_cast<PianoWifi *>(self);
  service->run();
  // Only the ladder maps this window. Retire it after every exit, including
  // failed calibration and a stop deferred to the worker by stopRadio().
  msiIrqDisarm("ladder exit");
  unregisterIrqStatsSysctl();
  deferFlush();
  __atomic_store_n(&gObsvVa, uintptr_t(0), __ATOMIC_SEQ_CST);
  while (__atomic_load_n(&gObsvUsers, __ATOMIC_SEQ_CST)) IOSleep(1);
  IOMemoryMap *map = __atomic_exchange_n(&gObsvMap, nullptr, __ATOMIC_ACQ_REL);
  if (map) map->release();
  __atomic_store_n(&gLadderActive, 0u, __ATOMIC_RELEASE);
  parkAckSignal();
  gLadderThread = nullptr;
  service->release();
}

// The power contract: kOff stops the radio (below level 8, and with piano-wifi-sleepoff=1, nothing comes back on the wake,
// §10.14; level 8's default parks it and the wake's restart brings it back, below). Stopping it waits for the ladder's own
// thread (at most 2 s) and then for the chip to take the two commands (at most 1 s), which is longer than the one second a
// synchronous answer may take — so the answer is a deadline in microseconds and an acknowledgement when it is done
//, and the waiting happens on a thread of its own.
IOReturn PianoWifi::setPowerState(unsigned long state, IOService *)
{
  if (!__atomic_load_n(&hardwareWorkerStarted, __ATOMIC_ACQUIRE)) return sm8750power::kAckNow;
  // piano-wifi-sleepoff=0 (boot 10k's way; its firmware died during a 60 s sleep): the radio stays on. Nothing is
  // stopped; the ladder's thread is frozen with every other while the system is suspended, and at the wake it finds the
  // association as the firmware kept it, or ended (then the rejoin takes it up again).
  if (gArgs.level >= 8 && !gArgs.sleepOff && !__atomic_load_n(&gRadioStopped, __ATOMIC_ACQUIRE)) {
    if (state == sm8750power::kOff) {
      __atomic_add_fetch(&gSleeps, 1u, __ATOMIC_ACQ_REL);
      IOLog("PianoWifi: power: a system sleep (%u): the radio stays on (piano-wifi-sleepoff=0)\n", gSleeps);
    } else if (state == sm8750power::kOn && gSleeps) {
      __atomic_add_fetch(&gWakes, 1u, __ATOMIC_ACQ_REL);
      IOLog("PianoWifi: power: the wake (%u): the ladder looks at the association\n", gWakes);
    }
    return sm8750power::kAckNow;
  }
  // Level 8's default (piano-wifi-sleepoff=2, after boot 10k): at a system sleep the ladder's thread stops the join, powers the
  // radio down and parks it (a thread of this driver's waits for that, the acknowledgement late); at the wake the ladder runs
  // again from level 2 (the restart).
  if (gArgs.level >= 8 && gArgs.sleepOff == 2 && !__atomic_load_n(&gRadioStopped, __ATOMIC_ACQUIRE)) {
    if (state == sm8750power::kOff) {
      const uint32_t n = __atomic_add_fetch(&gSleeps, 1u, __ATOMIC_SEQ_CST);
      IOLog("PianoWifi: power: a system sleep (%u): the radio is stopped and powered down; the wake brings it up again "
            "(piano-wifi-sleepoff=2)\n",
            n);
      parkSignal();
      thread_t t = nullptr;
      if (kernel_thread_start(&PianoWifi::parkThread, this, &t) != KERN_SUCCESS) {
        parkRadio();
        return sm8750power::kAckNow;
      }
      thread_deallocate(t);
      return 4000000;
    }
    if (state == sm8750power::kOn && gSleeps != gWakes) {
      __atomic_store_n(&gWakes, __atomic_load_n(&gSleeps, __ATOMIC_SEQ_CST), __ATOMIC_SEQ_CST);
      parkSignal();
      parkAckSignal();
      IOLog("PianoWifi: power: the wake (%u): the ladder brings the radio up again (the restart)\n", gWakes);
    }
    return sm8750power::kAckNow;
  }
  if (state != sm8750power::kOff || gArgs.level < 2 || __atomic_load_n(&gRadioStopped, __ATOMIC_ACQUIRE)) return sm8750power::kAckNow;
  thread_t t = nullptr;
  if (kernel_thread_start(&PianoWifi::stopThread, this, &t) != KERN_SUCCESS) {
    stopRadio("suspend");   // no thread to be had: do it here, late acknowledgement and all
    return sm8750power::kAckNow;
  }
  thread_deallocate(t);
  return 4000000;
}

void PianoWifi::stopThread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-wifi-stop");
  PianoWifi *driver = static_cast<PianoWifi *>(self);
  stopRadio("suspend");
  driver->acknowledgeSetPowerState();
}

void PianoWifi::parkThread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-wifi-park");
  PianoWifi *driver = static_cast<PianoWifi *>(self);
  parkRadio();
  driver->acknowledgeSetPowerState();
}

void PianoWifi::systemWillShutdown(IOOptionBits specifier)
{
  if (!__atomic_load_n(&hardwareWorkerStarted, __ATOMIC_ACQUIRE)) {
    IOService::systemWillShutdown(specifier);
    return;
  }
  uint32_t idle = 0;
  if (gArgs.haltWatch && (specifier == kIOMessageSystemWillPowerOff || specifier == kIOMessageSystemWillRestart) &&
      __atomic_compare_exchange_n(&sHaltWatching, &idle, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    thread_t t = nullptr;
    if (kernel_thread_start(&haltWatch, nullptr, &t) != KERN_SUCCESS) __atomic_store_n(&sHaltWatching, 0u, __ATOMIC_RELEASE);
    else {
      thread_deallocate(t);
      IOLog("PianoWifi: halt watch: armed (+8 s and +20 s from this driver's shutdown notice; piano-wifi-haltwatch=1 asked for it "
            "here)\n");
    }
  }
  if (specifier == kIOMessageSystemWillPowerOff || specifier == kIOMessageSystemWillRestart) stopRadio("shutdown");
  IOService::systemWillShutdown(specifier);
}

// Level 1, the survey (reads only). Not inlined into run(): its lines and records stay out of the frame the passes run under.
__attribute__((noinline)) bool PianoWifi::runSurvey()
{
  if (gArgs.delay) {
    note("waiting %u s", gArgs.delay);
    IOSleep(gArgs.delay * 1000);
  }
  stage(1, "GCC, TCSR and TLMM (read only)");
  // The surveys live in static storage, not on the ladder's 16 KiB stack (boots 10c-10d-ctl overflowed it).
  static Survey gSurveyFirst, gSurveyAgain;
  Survey &s = gSurveyFirst;
  renew(s);
  surveyClocks(s, load, gArgs.hwcg != 0);
  surveyPins(s, load);
  reportClocks(s.clocks);
  reportPins(s);
  stage(2, "PCIe0 controller: PARF, DBI, iATU (read only, only when powered and clocked)");
  surveyController(s, load);
  reportController(s.controller);
  stage(3, "PCIe0 PHY: PCS status (read only, only when powered and clocked)");
  surveyPhy(s, load);
  reportPhy(s.phy);
  if (gArgs.smmu) {
    stage(4, "SMMU streams 0x1400/0x1401 (read only)");
    reportSmmu();
  }
  // The PMU requests use the board resources from the AOP command database.
  if (gArgs.cmddb || gArgs.level >= 2) {
    stage(5, "AOP command database: the supplies' RPMh resources (read only)");
    reportCmdDb();
  }
  if (gArgs.spmi || gArgs.level >= 2) {
    stage(6, "the supplies' PMIC regulators and the BT_EN / sleep clock pins over SPMI (observer reads)");
    // Under the PMU lock: PianoBluetooth reads the same peripherals through the same observer channel.
    const bool held = !piano_wcn_pmu_lock(&gWcn.rails, 1);
    if (held) {
      reportPmic();
      piano_wcn_pmu_lock(&gWcn.rails, 0);
    }
  }
  char line[200];
  summary(s, line, sizeof line);
  setProperty("piano-wifi-survey", line);
  const PinDecode en = decodePin(s.pins[kPinWlanEn].cfg, s.pins[kPinWlanEn].io);
  note("summary: %s", line);
  note("verdict: WLAN_EN %s, PCIe0 %s, PHY %s, link %s: %s", en.out ? "driven high" : "low", onOff(gdscOn(s.clocks.gdsc)),
       onOff(gdscOn(s.clocks.phyGdsc)), linkUp(s.controller) ? "up" : "not up",
       linkUp(s.controller) ? "the boot stages left the link trained (level 2 may skip the power-up; check the endpoint first)"
                            : "level 2 must do the whole power-up (rails, WLAN_EN, domains, clocks, PHY, PERST#, LTSSM)");
  for (uint32_t i = 1; gArgs.repeat && i <= gArgs.samples; ++i) {
    IOSleep(gArgs.repeat * 1000);
    Survey &again = gSurveyAgain;
    renew(again);
    survey(again, load, gArgs.hwcg != 0);
    summary(again, line, sizeof line);
    note("sample %u (+%u s): %s", i, i * gArgs.repeat, line);
  }
  stage(7, "the survey is done");
  note("level 1: %llu MMIO loads, %u SPMI observer commands, 0 other stores; %u pages mapped, %u map failures",
       (unsigned long long)gLoads, gSpmiStores, gPageCount, gMapFailures);
  if (gArgs.level < 2) {
    unmapAll();
    return false;
  }
  return true;
}

void PianoWifi::run()
{
  if (__atomic_load_n(&gRadioStopped, __ATOMIC_ACQUIRE) || __atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE)) return;
  if (!runSurvey()) return;
  if (__atomic_load_n(&gRadioStopped, __ATOMIC_ACQUIRE) || __atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE)) return;
  // ---- level 2 and up: the first writes of this driver -----------------------------------------------------------------
  const Options opt = options();
  PowerState &power = gPowerStorage;   // a file-scope state, so that the power hook's safeOff has it on its own thread
  for (unsigned i = 0; i < kRailCount; ++i) {
    power.rails[i].ppid = gRailPpid[i];
    power.rails[i].address = gRailAddress[i];
  }
  gPowerOptions = opt;
  gPowerState = &power;
  if (!mapWindows() || !mapRsc()) {
    stage(-8, "level 2: the windows or apps DRV-2 could not be mapped; nothing was written");
    unmapWindows();
    unmapAll();
    return;
  }
  // The lines level 4 starts holding at the boot loader's doorbell (note(), deferStart) come out on every way out of the ladder.
  struct LadderExit {
    ~LadderExit()
    {
      levelEnd();
      deferFlush();
    }
  } ladderExit;
  // One pass of levels 2 to 7 at the boot; at level 8 another after each restart (the firmware died, a level failed, the wake
  // from a system sleep): the chip is powered down between two passes and every level's state is as at the boot.
  if (gArgs.cal && gArgs.level >= 5 && !__atomic_load_n(&gStopRequested, __ATOMIC_SEQ_CST) && !gUserControl.radioStop()) {
    if (!runCalPass(power, opt)) note("cal: proceeding to mission pass with cal_done=%u", gCalDb.done ? 1u : 0u);
  }
  const bool restarts = gArgs.level >= 8 && gArgs.restart;
  for (uint32_t pass = 1;; ++pass) {
    const int end = runPass(pass, power, opt);
    if (!restarts) {
      // a stop that found the ladder still at work left the power-down to it (review F4)
      if (__atomic_load_n(&gRadioStopped, __ATOMIC_ACQUIRE) && __atomic_load_n(&gStopLeftToLadder, __ATOMIC_SEQ_CST) && gChipHeld) chipDown(power, opt);
      if (end == kPassUnmap) unmapWindows();
      break;
    }
    if (!restartWait(pass, power, opt)) break;
  }
  reportStack("the ladder's end");
  unmapAll();
}

// Pass 1 of cold-boot calibration: run L2..L5 with mode=CALIBRATION, carve persistent CALDB from the top of gArena, wait for
// 0x003e calibration-done indication, transition to mode=OFF, then power down and reset the software ladder before Mission pass.
bool PianoWifi::runCalPass(PowerState &power, const Options &opt)
{
  const uint64_t calStart = nowMs();
  note("cal: starting cold-boot calibration pass (pass 1 of 2: mode=%u cal=%u)", kFirmwareModeCal, gArgs.cal);
  for (unsigned i = 0; i < kRailCount; ++i) gWcn.rails.ppid[i] = gRailPpid[i];
  gWcn.rails.retained_vote_fields = &gAppliedPmuFields;
  bool ranPowerUp = false;
  gWcn.rails.blind = int(gArgs.blind);
  int rc = piano_wcn_pmu_lock(&gWcn.rails, 1);
  if (!rc) {
    rc = piano_wcn_rails_get(&gWcn.rails, PIANO_WCN_WLAN);
    if (rc) {
      power.step = gWcn.rails.step ? gWcn.rails.step : -kStepRailsRead;
      power.error = rc == PianoWcnBusy ? kErrRailVote : rc;
    } else {
      ranPowerUp = true;
      ensurePmk8550SleepClk("cal");
      rc = powerUp(power, gHw, opt);
      if (rc) wcnPut();
    }
    piano_wcn_pmu_lock(&gWcn.rails, 0);
  } else {
    power.step = -kStepRailsRead;
    power.error = kErrRailVote;
    note("cal: level 2 PMU lock stayed held by %#x", piano_wcn_load(&piano_wcn_pmu_owner));
  }
  if (ranPowerUp) reportPower(power);
  if (rc) {
    note("cal: level 2 FAILED at step %d (%s)", power.step, errorName(power.error));
    return false;
  }
  gChipHeld = true;

  auto finishCal = [&](bool ok) -> bool {
    deferFlush();
    if (!ok && gCalDb.va && gCalDb.bytes && !gCalDb.done) {
      bzero(gCalDb.va, gCalDb.bytes);
      syncDmaForDevice(gCalDb.va, gCalDb.bytes);
    }
    chipDown(power, opt);
    ladderReset();
    IOSleep(100);
    return ok;
  };

  nocVote(true);
  static LinkState gCalLinkState;
  LinkState &link = gCalLinkState;
  renew(link);
  rc = linkUp(link, power, gHw, opt);
  reportLink(link);
  if (rc) {
    note("cal: level 3 FAILED at step %d (%s)", link.step, errorName(link.error));
    return finishCal(false);
  }
  if (!gSmmuReady && gArgs.smmu) {
    if (!smmuStream(kStreamEndpoint)) {
      note("cal: SMMU stream setup failed");
      return finishCal(false);
    }
    gSmmuReady = true;
    if (gArgs.smmu >= 2) (void)smmuStream(kStreamRoot);
  }
  if (!dmaWindow()) {
    note("cal: DMA window allocation failed");
    return finishCal(false);
  }
  if (gArgs.iova && !gIovaReady) {
    if (!iovaWindow()) {
      note("cal: SMMU IOVA window setup failed");
      return finishCal(false);
    }
    gIovaReady = true;
  }

  levelBegin(4, gArgs.deadlineMs);
  rc = level4(link, power, opt);
  levelEnd();
  if (rc) {
    note("cal: level 4 FAILED (rc=%d)", rc);
    return finishCal(false);
  }

  levelBegin(5, gArgs.deadlineMs);
  rc = level5(power, opt, /*calPass=*/true);
  levelEnd();
  piano_wifi_firmware_close();
  if (rc != 0 && gClient.failedStep != kWlfwStepModeOff) {
    note("cal: level 5 FAILED (rc=%d step=%d)", rc, gClient.failedStep);
    return finishCal(false);
  }

  uint32_t nonZero = 0;
  if (gCalDb.va && gCalDb.bytes) {
    syncDmaForCpu(gCalDb.va, gCalDb.bytes);
    const auto *words = reinterpret_cast<const uint32_t *>(gCalDb.va);
    const uint32_t count = gCalDb.bytes / sizeof(uint32_t);
    for (uint32_t i = 0; i < count; ++i)
      if (words[i]) ++nonZero;
    syncDmaForDevice(gCalDb.va, gCalDb.bytes);
    gCalDb.done = (rc == 0 || nonZero > 0);
  }
  note("cal: cold-boot calibration %s in %llu ms (rc=%d step=%d caldb %u KiB at %#llx, %u/%u non-zero words); resetting chip for mission pass",
       rc == 0 ? "complete" : "ended at mode=OFF after 0x003e", (unsigned long long)(nowMs() - calStart), rc,
       gClient.failedStep, gCalDb.bytes / 1024, (unsigned long long)gCalDb.bus, nonZero, gCalDb.bytes / 4);
  return finishCal(gCalDb.done);
}

// One pass of the ladder from level 2: the boot's, or a restart's. gPass says how it ended. kPassUnmap: a failure after which
// the ladder without restarts gives its windows up as well.
int PianoWifi::runPass(uint32_t pass, PowerState &power, const Options &opt)
{
  PassEnd &e = gPass;
  e.pass = pass;
  e.level = 0;
  e.failed = e.opened = false;
  e.fast = pass > 1 && gFastNext;
  e.fastJoinFailed = false;
  e.level7At = 0;
  e.profileAt = 0;
  bool wakeReleased = false;
  // A ladder that ended well lets the device idle again (the wake doorbell back to 0, as the MHI host's last release does),
  // since nothing answers it after this thread is gone.
  auto releaseWake = [&]() {
    if (!gArgs.wake || wakeReleased || gChipDead) return;
    wakeReleased = true;
    note("level %u: device wake %s", gArgs.level,
         mhiDevWake(gMhiIo, gMhiRegLen, false) ? "released (the chip may idle)" : "not released");
  };
  // A stop asked for (a system sleep at level 8) between two levels: the chip is given up before the next one begins.
  auto stopAsked = [&]() {
    if (!__atomic_load_n(&gStopRequested, __ATOMIC_SEQ_CST) && !gUserControl.radioStop()) return false;
    note("level %d: done, but a stop was asked for (%s): the next level does not begin", e.level, gStopWhy);
    msiIrqDisarm("stopAsked");
    safeOff(gHw, power, opt);
    chipPut();
    e.failed = true;
    return true;
  };
  if (stopAsked()) return 0;
  reportStack("level 2 begins");
  note("level 2: the seven PMU/RF rails, PERST# low, WLAN_EN; the PHY's two LDOs are read only (one is the UFS PHY's PLL)");
  // Serialize the PMU rail request and WLAN_EN against the other radio.
  for (unsigned i = 0; i < kRailCount; ++i) gWcn.rails.ppid[i] = gRailPpid[i];
  gWcn.rails.retained_vote_fields = &gAppliedPmuFields;
  bool ranPowerUp = false;
  gWcn.rails.blind = int(gArgs.blind);
  int rc = piano_wcn_pmu_lock(&gWcn.rails, 1);
  if (!rc) {
    rc = piano_wcn_rails_get(&gWcn.rails, PIANO_WCN_WLAN);
    for (unsigned i = 0; i < kRailCount; ++i) {
      const auto &r = gWcn.rails.rail[i];
      note("PMIC %s ppid=%03x pre=%u:%u/%02x/%02x post=%u:%u/%02x/%02x VSET/EN/MODE sent_mv=%u sent_en=%u rc=%d",
           kRails[i].cmdDb, r.ppid, r.read, r.millivolts, r.enable, r.mode,
           r.read_after, r.millivolts_after, r.enable_after, r.mode_after, r.voted, r.sent_enable, r.rc);
    }
    if (rc) {
      power.step = gWcn.rails.step ? gWcn.rails.step : -kStepRailsRead;
      power.error = rc == PianoWcnBusy ? kErrRailVote : rc;
    } else {
      ranPowerUp = true;
      ensurePmk8550SleepClk("level 2");
      rc = powerUp(power, gHw, opt);
      if (rc) wcnPut();
    }
    piano_wcn_pmu_lock(&gWcn.rails, 0);
  } else {
    power.step = -kStepRailsRead;
    power.error = kErrRailVote;
    note("level 2: the PMU lock stayed held by %#x (PianoBluetooth): nothing written", piano_wcn_load(&piano_wcn_pmu_owner));
  }
  if (ranPowerUp) reportPower(power);
  else note("PMU failed before pin sequencing: rc=%d step=%d", rc, power.step);
  reportSpmiLock("level 2");
  writeSummary("level 2");
  e.level = 2;
  if (rc) {
    stage(power.step, "level 2 stopped here");
    note("level 2: FAILED at step %d (%s): WLAN_EN is low and PERST# asserted; nothing above this level ran", power.step,
         errorName(power.error));
    e.failed = true;
    return kPassUnmap;
  }
  gChipHeld = true;
  note("level 2: done (rails voted, WLAN_EN high, PERST# low, SW_CTRL in %u)", power.swCtrlIo & 1u);
  if (gArgs.level < 3) return kPassEnd;
  if (stopAsked()) return kPassEnd;

  // ---- level 3 ---------------------------------------------------------------------------------------------------------
  // The DMA path's bandwidth before the controller's clocks, as pcie-qcom does (WifiHw.h: the PCIe NoC's bus clock manager).
  reportStack("level 3 begins");
  nocVote(true);
  static LinkState gLadderLinkState;   // static, as the surveys: the ladder's stack stays small
  LinkState &link = gLadderLinkState;
  renew(link);
  rc = linkUp(link, power, gHw, opt);
  reportLink(link);
  writeSummary("level 3");
  char state[200];
  snprintf(state, sizeof state, "level %u step %d%s%s link %s gen %u bar %llu KiB at %#llx", gArgs.level, link.step,
           link.error ? " error " : "", link.error ? errorName(link.error) : "",
           (link.debug1 & kPortDebug1LinkUp) ? "up" : "down", (link.linkStatus >> 16) & 0xfu,
           (unsigned long long)(link.barBytes / 1024), (unsigned long long)link.barAddress);
  setProperty("piano-wifi-link", state);
  e.level = 3;
  if (rc) {
    stage(link.step, "level 3 stopped here");
    note("level 3: FAILED at step %d (%s): WLAN_EN is low and PERST# asserted", link.step, errorName(link.error));
    chipPut();
    e.failed = true;
    return kPassUnmap;
  }
  note("level 3: done (L0 at Gen%u x%u, the endpoint answers 17cb:1107, BAR0 %llu KiB at %#llx)", (link.linkStatus >> 16) & 0xfu,
       (link.linkStatus >> 20) & 0x3fu, (unsigned long long)(link.barBytes / 1024), (unsigned long long)link.barAddress);
  // The endpoint's SMMU stream is set up once: the controller's reset in a restart's level 3 leaves the SMMU as it was (and its
  // translation, iovaWindow below, in place).
  if (gSmmuReady) {
    note("level 3: the SMMU's stream for the endpoint is kept");
  } else if (gArgs.smmu) {
    stage(kStepBar + 1, "the SMMU: the endpoint's stream through a bypass context bank");
    if (!smmuStream(kStreamEndpoint)) {
      stage(-(kStepBar + 1), "level 3: the endpoint's SMMU stream was not set up; no DMA is started");
      safeOff(gHw, power, opt);
      chipPut();
      e.failed = true;
      return kPassUnmap;
    }
    gSmmuReady = true;
    if (gArgs.smmu >= 2) (void)smmuStream(kStreamRoot);
  } else {
    note("level 3: piano-wifi-smmu=0: the SMMU is untouched (level 4 then needs stream 0x1401 to bypass already)");
  }
  if (gArgs.level < 4) return kPassEnd;
  if (stopAsked()) return kPassEnd;

  // ---- level 4 ---------------------------------------------------------------------------------------------------------
  reportStack("level 4 begins");
  stage(400, "level 4: the DMA window, BAR0's MHI registers, the firmware over BHI/BHIe");
  e.level = 4;
  if (!dmaWindow()) {
    stage(-400, "level 4: no DMA window; nothing was given to the endpoint");
    safeOff(gHw, power, opt);
    chipPut();
    e.failed = true;
    return kPassUnmap;
  }
  if (gArgs.iova && !gIovaReady) {
    if (!iovaWindow()) {
      stage(-400, "level 4: the window's 32-bit addresses were not set up; nothing was given to the endpoint");
      safeOff(gHw, power, opt);
      chipPut();
      e.failed = true;
      return kPassUnmap;
    }
    gIovaReady = true;
  }
  levelBegin(4, gArgs.deadlineMs);
  rc = level4(link, power, opt);
  levelEnd();
  writeSummary("level 4");
  stage(rc ? -401 : 401, rc ? "level 4 stopped before mission mode" : "level 4: the firmware runs (mission mode)");
  note("level 4: %s%s", rc ? "the chip did not reach mission mode" : "the chip is in mission mode",
       rc ? "" : gArgs.level < 5 ? "; the ladder ends here (QMI is level 5, WMI and the station levels 6 and up)" : "");
  if (rc) {
    chipPut();   // level 4's failures end in safeOff: WLAN_EN low
    e.failed = true;
    return kPassEnd;
  }
  if (gArgs.level < 5) {
    releaseWake();
    return kPassEnd;
  }
  if (stopAsked()) return kPassEnd;

  // ---- level 5 ---------------------------------------------------------------------------------------------------------
  reportStack("level 5 begins");
  levelBegin(5, gArgs.deadlineMs);
  rc = level5(power, opt);
  levelEnd();
  piano_wifi_firmware_close();
  if (rc) chipPut();   // level 5's failures end in safeOff too
  writeSummary("level 5");
  e.level = 5;
  stage(rc ? -504 : 504, rc ? "level 5 stopped before the firmware was ready" : "level 5: the firmware is ready");
  note("level 5: %s; %s", rc ? "the firmware did not become ready" : "the firmware is ready",
       rc ? "the ladder ends here"
          : gArgs.level < 6 ? "the copy engine, the transport and the scan are level 6"
                            : "level 6 follows: the copy engine, the transport and a passive scan");
  if (rc) {
    e.failed = true;
    return kPassEnd;
  }
  if (gArgs.level < 6) {
    releaseWake();
    return kPassEnd;
  }
  if (!gArgs.mode) {
    note("level 6: not run: the firmware's radio was not started (piano-wifi-mode=0); piano-wifi=6 needs it");
    releaseWake();
    return kPassEnd;
  }
  if (stopAsked()) return kPassEnd;

  // ---- level 6 ---------------------------------------------------------------------------------------------------------
  if (gArgs.defer == 3) {
    gSyncAfterLevel5 = 1;
    deferFlush();
    note("log: piano-wifi-defer=3: from here every line is printed at once (the held ones first)");
  }
  // level 6's own overall bound (six message steps and the scan) is inside its hard deadline
  {
    const uint32_t own = gArgs.wmiTimeoutMs * 12 + gArgs.l6regwait +
                         ((gArgs.l6pre & kPreNoScan) ? gArgs.l6hold : gArgs.scanWaitMs) +
                         ((gArgs.l6pre & kPreRxRings) ? gArgs.scanWaitMs + 4000u : 0u) +
                         ((gArgs.l6pre & kPreDiag) ? 2000u : 0u) + 5000;
    levelBegin(6, own > gArgs.deadlineMs ? own : gArgs.deadlineMs);
    reportStack("level 6 begins");
  }
  rc = level6(this, power, opt);
  levelEnd();
  if (rc) chipPut();   // level 6's failures end in safeOff as well
  writeSummary("level 6");
  e.level = 6;
  stage(rc ? -613 : 613, rc ? "level 6 stopped before the scan was done" : "level 6: the scan is done");
  note("level 6: %s; %s", rc ? "the scan did not finish" : "the scan is done",
       rc ? "the ladder ends here"
          : gArgs.level >= 7 && gLink.step == kLinkHandOff
              ? "level 7 joins on its virtual device"
              : "association, keys and the data path are levels 7 and 8");
  if (rc) {
    e.failed = true;
    return kPassEnd;
  }
  // The gate PianoWifiEthernet waits for: en1 appears (link down, with the scan list and the virtual device's address) only
  // when level 6 came up — before level 7's join, so that en1 is there when the link comes up. Once: a restart's interface is
  // the same one.
  if (!gLinkPublished) {
    gLinkPublished = true;
    publishResource("PianoWifiLink");
    note("level 6: the resource PianoWifiLink is published: PianoWifiEthernet's interface may come up (link down, the scan "
         "list in the property piano-wifi-scan; tooling/native/piano-wifi prints it)");
  }
  if (gLink.step == kLinkHandOff) {
    // ---- level 7 -------------------------------------------------------------------------------------------------------
    if (gArgs.level >= 7) __atomic_store_n(&gRadioUsable, 1u, __ATOMIC_SEQ_CST);   // scans and joins are served from here
    reportStack("level 7 begins");
    e.level = 7;
    // Its own hard deadline: the profile's wait, its scans, the join's steps and the watch, with room for the teardown. A
    // watch without end (piano-wifi-l7hold=0) has none.
    const uint64_t own = uint64_t(gArgs.l7wait) + uint64_t(gArgs.l7scans) * gArgs.scanWaitMs +
                         uint64_t(gArgs.l7step) * 30 + uint64_t(gArgs.l7frame) * gArgs.l7tries * 3 + gArgs.l7hold +
                         gArgs.clientWaitMs + 15000;
    if (gArgs.l7hold) levelBegin(7, own > 0xffffffffull ? 0xffffffffu : uint32_t(own));
    else levelEnd();
    rc = level7(this);
    levelEnd();
    writeSummary("level 7");
    stage(rc ? -718 : 718, rc                  ? "level 7 stopped before its end"
                           : gL7EndedOnRequest ? "level 7: stopped on request (a suspend or a shutdown), its normal end"
                                               : "level 7: the join ran to its end");
    if (rc) e.failed = true;
    if (gChipDead) {
      crashReport("level 7");
      msiIrqDisarm("level 7 crash");
      safeOff(gHw, power, opt);
      chipPut();
    }
  }
  if (!gChipDead) releaseWake();
  return kPassEnd;
}

// Between two passes (level 8, piano-wifi-restart): why the pass ended, the chip powered down, the wait (a back-off; a system
// sleep's park until its wake; or, after a normal end with the chip left on, nothing until a sleep), and every level's state
// reset. False: the ladder ends (a shutdown, or the radio stopped until the next boot).
bool PianoWifi::restartWait(uint32_t pass, PowerState &power, const Options &opt)
{
  static const uint32_t kRestartBackoffMs[] = {1000, 5000, 15000, 30000, 60000, 120000};
  enum Next { kNextSleep, kNextFailure, kNextIdle };
  const PassEnd &e = gPass;
  const uint64_t ended = nowMs();
  if (e.opened) gRestartRun = 0;   // Wi-Fi came back on this pass: the next failure starts the back-off afresh
  if (gRestarts && !e.opened)
    note("restart %u (%s) did not bring Wi-Fi back: pass %u ended at level %d%s", gRestarts, gRestartWhy, pass, e.level,
         gChipDead ? " (the firmware died)" : e.failed ? " (it failed)" : "");
  Next next = kNextIdle;
  const char *why = "its normal end";
  if (__atomic_load_n(&gStopRequested, __ATOMIC_SEQ_CST)) {
    next = kNextSleep;
    why = "a system sleep";
  } else if (gChipDead) {
    next = kNextFailure;
    why = "the firmware died";
  } else if (e.failed && e.level == 7 && gSta.error == kStaErrNoProfile) {
    why = "no join profile came";   // nothing to restart for: the chip stays as it is
  } else if (e.failed && e.fastJoinFailed) {
    next = kNextFailure;
    why = "the fast join did not open the port";
  } else if (e.failed) {
    next = kNextFailure;
    why = e.level == 7 ? "level 7 failed (the link to the firmware stopped)" : "a level failed";
  }
  bool capped = false;
  uint32_t waitMs = 0;
  if (next == kNextFailure) {
    if (gRestartRun >= gArgs.restartCap) {
      capped = true;
      note("restart: %u restart(s) in a row did not bring Wi-Fi back: the radio stays down until the next wake from a system "
           "sleep (piano-wifi-restarts=%u)",
           gRestartRun, gArgs.restartCap);
    } else {
      waitMs = kRestartBackoffMs[gRestartRun < 6 ? gRestartRun : 5];
    }
    // after a failure the chip may still be on (level 7's link stopped): it is powered down now in any case
    chipDown(power, opt);
  }
  bool chipOn = gChipHeld;   // after a normal end the chip is on (the firmware idle); a sleep parks it below
  if (next == kNextFailure && !capped)
    note("restart: pass %u ended at level %d (%s): the radio is powered down and the ladder runs again from level 2 in %u ms "
         "(restart %u, %u in a row of at most %u)",
         pass, e.level, why, waitMs, gRestarts + 1, gRestartRun + 1, gArgs.restartCap);
  else if (next == kNextIdle)
    note("restart: pass %u ended at level %d (%s): the radio stays as it is until a system sleep", pass, e.level, why);
  // The wait. A system sleep parks the radio (powered down) and only its wake ends the wait; a back-off ends by itself.
  const bool untilWake = next != kNextFailure || capped;
  const uint64_t until = ended + waitMs;
  bool parked = false, woke = false, userParked = false, userRestart = false;
  for (;;) {
    // Sample before reading any lifecycle state so no concurrent signal can be lost before parkWait().
    const uint32_t parkEpoch = gParkGate.epoch();
    if (__atomic_load_n(&gRadioStopped, __ATOMIC_ACQUIRE)) {   // a shutdown: stopRadio powered the radio down, unless the ladder still had it (then here)
      if (__atomic_load_n(&gStopLeftToLadder, __ATOMIC_SEQ_CST) && gChipHeld) chipDown(power, opt);
      return false;
    }
    const uint32_t idleUser = gUserControl.read();
    if (gUserControl.pending(idleUser) && !(idleUser & WifiUserControl::kCycle))
      gUserControl.stopped(idleUser);  // level7/its station have ended
    if (gUserControl.radioStop() && (!userParked || (idleUser & WifiUserControl::kCycle))) {
      if (chipOn) { chipDown(power, opt); chipOn = false; }
      const uint32_t user = gUserControl.read();
      const bool off = gWin[kWinTlmm].va && wifiOffPins(gHw);
      if (off && (!userParked || (user & WifiUserControl::kCycle))) {
        note("PianoWifiPowerLifecycleV1 radio off: WLAN_EN low, PERST asserted, scans stopped serial %u",
             WifiUserControl::serial(user));
        setProperty("piano-wifi-user-radio", "off: WLAN_EN low, scans stopped");
      } else if (!off && !userParked) {
        note("PianoWifiPowerLifecycleV1 radio off readback failed serial %u", WifiUserControl::serial(user));
      }
      if (off) {
        gUserControl.radioOff(user);
        parkAckSignal();
      }
      userParked = true;
    }
    if (userParked && WifiUserControl::power(gUserControl.read()) && !gUserControl.radioStop() &&
        !__atomic_load_n(&gStopRequested, __ATOMIC_SEQ_CST)) {
      userRestart = true;
      break;
    }
    const uint32_t stopReq = __atomic_load_n(&gStopRequested, __ATOMIC_SEQ_CST);
    if (userParked && !WifiUserControl::power(gUserControl.read()) && !stopReq) {
      const bool cyclePending = (gUserControl.read() & WifiUserControl::kCycle) != 0;
      const ParkWaitPlan plan = planParkWait(false, true, cyclePending, false, true, nowMs(), until);
      parkWait(parkEpoch, plan.mode != ParkWaitMode::IdleForever, plan.waitMs);
      continue;
    }
    if (stopReq) {
      const uint32_t sleepNow = __atomic_load_n(&gSleeps, __ATOMIC_SEQ_CST);
      if (!parked) {
        if (chipOn) {
          chipDown(power, opt);
          chipOn = false;
        } else {
          const PcieSleepState pcieDown = gArgs.l2Sleep ? pcieDownNowL2() : pcieDownNow();
          IOLog("PianoWifi: pcie0 sleep: down %u gdsc %08x/%08x clkref %08x\n",
                pcieDown.ok(), pcieDown.gdscAfter, pcieDown.phyGdscAfter, pcieDown.clkrefAfter);
        }
        parked = true;
        note("restart: the radio is parked for system sleep %u: WLAN_EN low and PERST# asserted, the rails given back; the "
             "wake brings it up again",
             sleepNow);
        __atomic_store_n(&gParked, 1u, __ATOMIC_SEQ_CST);
      }
      // still parked: a later sleep's number too (review R12: a second kOff without a wake waits for its own number)
      if (__atomic_load_n(&gParkedFor, __ATOMIC_SEQ_CST) < sleepNow) {
        __atomic_store_n(&gParkedFor, sleepNow, __ATOMIC_SEQ_CST);
        parkAckSignal();
      }
      if (__atomic_load_n(&gWakes, __ATOMIC_SEQ_CST) >= __atomic_load_n(&gSleeps, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&gParked, 0u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&gStopRequested, 0u, __ATOMIC_SEQ_CST);
        // a new sleep between that wake and the clear above: its stop is asked for again, and the radio parked again
        if (__atomic_load_n(&gWakes, __ATOMIC_SEQ_CST) < __atomic_load_n(&gSleeps, __ATOMIC_SEQ_CST)) {
          __atomic_store_n(&gStopRequested, 1u, __ATOMIC_SEQ_CST);
          parked = false;
          continue;
        }
        // Loop back to the top so any pending radioOff confirmation completes before sleeping indefinitely.
        if (!WifiUserControl::power(gUserControl.read())) continue;
        woke = true;
        break;
      }
    } else {
      const auto request = joinRequest();
      if (request.nativeOwner && request.canStart(nowMs()) && gUserControl.allowed(gUserControl.read())) {
        userRestart = true;
        break;
      }
      if (!untilWake && nowMs() >= until) break;
    }
    const bool sysSleepParked = stopReq != 0 && parked;
    const bool cyclePending = userParked && (gUserControl.read() & WifiUserControl::kCycle) != 0;
    const ParkWaitPlan plan = planParkWait(__atomic_load_n(&gRadioStopped, __ATOMIC_ACQUIRE) != 0,
                                           userParked && !WifiUserControl::power(gUserControl.read()),
                                           cyclePending, sysSleepParked, untilWake, nowMs(), until);
    if (plan.mode == ParkWaitMode::Stop) {
      if (__atomic_load_n(&gStopLeftToLadder, __ATOMIC_SEQ_CST) && gChipHeld) chipDown(power, opt);
      return false;
    }
    if (plan.mode == ParkWaitMode::ContinueNow) continue;
    parkWait(parkEpoch, plan.mode != ParkWaitMode::IdleForever, plan.waitMs);
  }
  if (__atomic_load_n(&gRadioStopped, __ATOMIC_ACQUIRE)) {   // a shutdown that came with the wake: no pass begins (review F6)
    if (__atomic_load_n(&gStopLeftToLadder, __ATOMIC_SEQ_CST) && gChipHeld) chipDown(power, opt);
    return false;
  }
  // The restart.
  __atomic_add_fetch(&gRestarts, 1u, __ATOMIC_RELEASE);
  if (woke || userRestart) {
    ++gRestartsWake;
    gRestartRun = 0;   // a wake is a fresh start: the cap counts again from here
    gRestartWhy = userRestart ? "Wi-Fi user power on" : "the wake from a system sleep";
    if (woke && gProfileLock) {
      IOLockLock(gProfileLock);
      const uint64_t at = nowMs();
      if (gProfileSet && gProfileFromMenu && gUserControl.allowed(gUserControl.read()) && !gJoinRequest.canStart(at))
        gJoinRequest.rearm(at, __atomic_load_n(&gRestarts, __ATOMIC_ACQUIRE));
      IOLockUnlock(gProfileLock);
    }
    if (userRestart) {
      setProperty("piano-wifi-user-radio", "on: firmware restarting");
      note("PianoWifiPowerLifecycleV1 radio on: clean firmware restart");
    }
  } else {
    ++gRestartRun;
    if (gChipDead) ++gRestartsCrash;
    else ++gRestartsFail;
    gRestartWhy = why;
  }
  // A fast pass after a wake or the firmware's death, when a port has opened before and the pass that just ended was not a fast
  // one that failed to open it; a failed level, or that, restarts with the scans.
  gFastNext = !joinRequest().nativeOwner && gArgs.fastRestart && gLastNetValid &&
              (woke || userRestart || gChipDead) && !(e.fast && !e.opened);
  gRestartBegan = nowMs();
  char line[200];
  snprintf(line, sizeof line, "%u restart(s): %u at a wake, %u after the firmware died, %u after a failed level; the last: %s",
           gRestarts, gRestartsWake, gRestartsCrash, gRestartsFail, gRestartWhy);
  setProperty("piano-wifi-restarts", line);
  if (chipOn) chipDown(power, opt);
  ladderReset();
  note("restart %u begins (%s), %llu ms after pass %u ended: every level's state as at the boot, the window's %u MiB free "
       "again; levels 2 to 8 follow, %s",
       gRestarts, gRestartWhy, (unsigned long long)(gRestartBegan - ended), pass, gArena.bytes >> 20,
       gFastNext ? "fast (no scan: the last network directly)" : "with the scans");
  deferPhase();
  return true;
}
