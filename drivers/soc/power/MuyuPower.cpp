// SPDX-License-Identifier: BSD-2-Clause-Patent
// Single PMIC channel owner. Protocol state is serialized by gStateLock.
// The ADSP worker invokes callbacks without holding its transport lock.
#include "MuyuPowerClient.h"
#include <Sm8750AdspContract.h>
#include <Sm8750UsbcContract.h>
#include "MuyuAdspGlink.h"
#include "MuyuPowerSource.h"
#include "MuyuPowerHid.h"
#include "PmicGlinkUcsi.h"
#include "MuyuAdspBoot.h"
#include "MuyuAdc5Gen3.h"
#include "PowerStartup.h"
#include "PmicDieTemp.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <MuyuConfig.h>
#include <Sm8750Spmi.h>
#include "../../common/platform/SmcChargeLimit.h"
#include "../../common/privilege/CallerPrivilege.h"
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>

extern "C" void read_random(void *buffer, unsigned int numBytes);

namespace {
using namespace muyuadsp;
constexpr const char *kPanicAction = "IOPlatformPanicAction", *kHaltRestartAction = "IOPlatformHaltRestartAction",
                      *kWakeAction = "IOPlatformWakeAction";
struct Args {
  bool standalone;
  uint32_t hostLevel, usbLevel;
  uint32_t power, powerDelay, chargeLimit, chargeCapMa, powerCurrentSign;
  bool powerEmergency, powerSelftest, pmicDieProbe, standbyGauge;
  bool adc5Ntc, chargeThermal, smartChg, mippsAuth, bypassCharging;
};
Args gArgs;
IOLock *gStateLock = nullptr;
PmicGlinkUcsi gPmic;
IOService *gService = nullptr;
IOService *gHost = nullptr;
uint32_t gStop = 0;
uint32_t gPendingWakeReserveReset = 0;
uint8_t gSmcChlsFlags = 0u;
muyupower::PowerStartup gStartup;
struct PortListener { Sm8750PortClient client; void *context; };
PortListener gPortListeners[SM8750_PORT_CLIENTS] = {};
uint32_t gPortSequence = 0;
uint32_t gPortSeen = 0;
struct WakeListener { void (*wake)(void *); void *context; };
WakeListener gWakeListeners[4] = {};

bool stopping() { return __atomic_load_n(&gStop, __ATOMIC_ACQUIRE) != 0; }
IOService *host() { return __atomic_load_n(&gHost, __ATOMIC_ACQUIRE); }

void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void say(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  erhai_log::vlogf("MuyuPower: ", fmt, ap);
  va_end(ap);
}

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000ULL;
}

// Verified on muyu (SM8635 battmgr): live winZ6 with sign=cp gave impossible 919 mW SystemLoad at 79.2 C
// (99/100/100% CPU storm, +1050 mA @ 4416 mV, pin=5556 mW -> dp gives 10,193 mW), matching stock Android
// power_supply current_now (-540 mA charging, +106 mA discharging): rawCurrentUa is DischargePositive.
constexpr uint32_t kDefaultCurrentSign = 1u;

uint32_t bootArg(const char *name, uint32_t fallback)
{
  MuyuConfig::Options opts;
  opts.adtPath = "/chosen";
  return MuyuConfig::get(name, fallback, opts);
}

void readArgs()
{
  gArgs.hostLevel = bootArg("piano-usbhost", 6);
  // Match PianoUsbHost/PianoDwc3 sunk default (M5: piano-usb=2) so omitting
  // piano-usb from boot-args never deadlocks in hostCoordinated(6, 0).
  gArgs.usbLevel = bootArg("piano-usb", 2);
  gArgs.standalone = gArgs.hostLevel == 0;
  gArgs.power = bootArg("muyu-power", 2);
  if (gArgs.power > 2) gArgs.power = 2;
  gArgs.powerDelay = bootArg("muyu-power-delay", 10);
  if (gArgs.powerDelay > 600) gArgs.powerDelay = 600;
  gArgs.chargeLimit = bootArg("muyu-charge-limit", 0);
  if (!muyupower::MuyuChargePolicy::validLimitPct(gArgs.chargeLimit)) gArgs.chargeLimit = 0;
  gArgs.chargeCapMa = bootArg("muyu-charge-ma", 0);
  if (!muyupower::MuyuChargePolicy::validChargeCapMa(gArgs.chargeCapMa)) gArgs.chargeCapMa = 0;
  gArgs.powerCurrentSign = bootArg("muyu-power-current-sign", kDefaultCurrentSign);
  if (gArgs.powerCurrentSign > 2) gArgs.powerCurrentSign = kDefaultCurrentSign;
  gArgs.powerEmergency = bootArg("muyu-power-emergency", 0) != 0;
  gArgs.powerSelftest = bootArg("muyu-power-selftest", 0) != 0;
  gArgs.standbyGauge = bootArg("muyu-standby-gauge", 0) == 1;
  gArgs.pmicDieProbe = bootArg("muyu-power-pmic-die", 1) != 0;
  // Opt-in hardware/policy features (default 0 pending live calibration/verification).
  gArgs.adc5Ntc = bootArg("muyu-adc5-ntc", 0) != 0;
  gArgs.chargeThermal = bootArg("muyu-charge-thermal", 0) != 0;
  gArgs.smartChg = bootArg("muyu-smart-chg", 0) != 0;
  gArgs.mippsAuth = bootArg("muyu-mipps-auth", 0) != 0;
  gArgs.bypassCharging = bootArg("muyu-bypass-charging", 0) != 0;
}

void mippsRandom(uint8_t *out, uint32_t len)
{
  if (out && len) read_random(out, len);
}

inline uint32_t spmiRd32(uintptr_t addr)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(addr) : "memory");
  return v;
}
inline void spmiWr32(uintptr_t addr, uint32_t v)
{
  __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(addr) : "memory");
}

// Opt-in PMK8550 ADC5_GEN3 SDAM0 board thermistor sampling (muyu-adc5-ntc=1, default 0).
// Strictly inactive unless explicitly opted in; fail-closed on APID owner (EE 0) and PERPH_TYPE (0x2e).
struct Adc5Runtime {
  IOMemoryMap *coreMap = nullptr;
  IOMemoryMap *cnfgMap = nullptr;
  IOMemoryMap *obsvMap = nullptr;
  IOMemoryMap *chnlMap = nullptr;
  uintptr_t obsChVa = 0;
  uintptr_t wrChVa = 0;
  int apid = -1;
  bool probed = false;
  bool ready = false;
};
Adc5Runtime gAdc5;

void releaseAdc5()
{
  OSSafeReleaseNULL(gAdc5.chnlMap);
  OSSafeReleaseNULL(gAdc5.obsvMap);
  OSSafeReleaseNULL(gAdc5.cnfgMap);
  OSSafeReleaseNULL(gAdc5.coreMap);
  gAdc5.obsChVa = 0;
  gAdc5.wrChVa = 0;
  gAdc5.apid = -1;
  gAdc5.ready = false;
}

bool initAdc5Once()
{
  using namespace muyupower::adc5;
  if (!gArgs.adc5Ntc || gAdc5.probed) return gAdc5.ready;
  gAdc5.probed = true;
  auto mapWin = [](uint64_t pa, uint32_t bytes, IOMemoryMap **outMap) -> uintptr_t {
    IODeviceMemory *m = IODeviceMemory::withRange(pa, bytes);
    *outMap = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    return *outMap ? uintptr_t((*outMap)->getVirtualAddress()) : 0u;
  };
  const uintptr_t coreVa = mapWin(kSpmiCoreBase, kSpmiCoreBytes, &gAdc5.coreMap);
  const uintptr_t cnfgVa = mapWin(kSpmiCnfgBase, kSpmiCnfgBytes, &gAdc5.cnfgMap);
  if (!coreVa || !cnfgVa) {
    releaseAdc5();
    say("adc5-ntc: core/cnfg map failed");
    return false;
  }
  FoundApid found;
  const int findRc = findSdam0(
      [coreVa](uint32_t off) { return spmiRd32(coreVa + off); },
      [cnfgVa](uint32_t off) { return spmiRd32(cnfgVa + off); },
      0u, found);
  if (findRc != 0) {
    releaseAdc5();
    say("adc5-ntc: findSdam0 failed rc=%d ver=%#x apid=%d owner=%d",
        findRc, found.version, found.apid, found.owner);
    return false;
  }
  const uint32_t obsvBytes = (uint32_t(kSpmiObsvStride * found.apids + 0xfffu)) & ~0xfffu;
  const uint32_t chnlBytes = kSpmiChnlStride * found.apids;
  const uintptr_t obsvVa = mapWin(kSpmiObsvBase, obsvBytes, &gAdc5.obsvMap);
  const uintptr_t chnlVa = mapWin(kSpmiChnlBase, chnlBytes, &gAdc5.chnlMap);
  if (!obsvVa || !chnlVa) {
    releaseAdc5();
    say("adc5-ntc: obsv/chnl map failed");
    return false;
  }
  gAdc5.apid = found.apid;
  gAdc5.obsChVa = obsvVa + kSpmiObsvStride * uintptr_t(found.apid);
  gAdc5.wrChVa = chnlVa + kSpmiChnlStride * uintptr_t(found.apid);
  Device dev(
      [](uint32_t off) { return spmiRd32(gAdc5.obsChVa + off); },
      [](uint32_t off, uint32_t val) { spmiWr32(gAdc5.obsChVa + off, val); },
      [](uint32_t off) { return spmiRd32(gAdc5.wrChVa + off); },
      [](uint32_t off, uint32_t val) { spmiWr32(gAdc5.wrChVa + off, val); },
      [](uint32_t us) { IODelay(us); });
  const int probeRc = dev.probe();
  if (probeRc != 0) {
    say("adc5-ntc: SDAM0 probe failed rc=%d type=%#x", probeRc, dev.perphType);
    releaseAdc5();
    return false;
  }
  gAdc5.ready = true;
  say("adc5-ntc: SDAM0 ready (apid=%d type=%#x, opt-in calibration mode)", gAdc5.apid, dev.perphType);
  return true;
}

void sampleAdc5BoardTherms()
{
  using namespace muyupower::adc5;
  if (!gArgs.adc5Ntc || !initAdc5Once() || !gStateLock) return;
  Device dev(
      [](uint32_t off) { return spmiRd32(gAdc5.obsChVa + off); },
      [](uint32_t off, uint32_t val) { spmiWr32(gAdc5.obsChVa + off, val); },
      [](uint32_t off) { return spmiRd32(gAdc5.wrChVa + off); },
      [](uint32_t off, uint32_t val) { spmiWr32(gAdc5.wrChVa + off, val); },
      [](uint32_t us) { IODelay(us); });
  dev.ready = true;
  BoardTherms therms;
  dev.readBoardTherms(ChannelConfig{}, therms);
  IOLockLock(gStateLock);
  gPmic.battmgr.updateBoardTherms(therms);
  IOLockUnlock(gStateLock);
  if (gService) {
    gService->setProperty("Adc5NtcValidMask", uint64_t(therms.validMask), 32);
    gService->setProperty("Adc5NtcFaults", uint64_t(therms.faults), 32);
  }
}

// Strictly read-only one-shot probe of pmk8550@0/vadc@9000 (adc-sdam0=0x090, adc-sdam1=0x091)
// shadow buffers for die temp channels 0x103 (pmxr2230_die_temp) and 0x703 (pm7550ba_die_temp).
// Never writes any PMIC/SDAM register, never starts a conversion, never sets PmicTempValid.
void probePmicDieTempsReadOnly()
{
  using namespace muyupower::pmicdie;
  if (!gService) return;
  auto mapWin = [](uint64_t pa, uint32_t bytes, IOMemoryMap **outMap) -> uintptr_t {
    IODeviceMemory *m = IODeviceMemory::withRange(pa, bytes);
    *outMap = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    return *outMap ? uintptr_t((*outMap)->getVirtualAddress()) : 0u;
  };
  IOMemoryMap *coreMap = nullptr, *cnfgMap = nullptr, *obsvMap = nullptr;
  const uintptr_t coreVa = mapWin(kSpmiCoreBase, kSpmiCoreBytes, &coreMap);
  const uintptr_t cnfgVa = mapWin(kSpmiCnfgBase, kSpmiCnfgBytes, &cnfgMap);
  const uintptr_t obsvVa = mapWin(kSpmiObsvBase, kSpmiObsvBytes, &obsvMap);
  if (!coreVa || !cnfgVa || !obsvVa) {
    OSSafeReleaseNULL(obsvMap);
    OSSafeReleaseNULL(cnfgMap);
    OSSafeReleaseNULL(coreMap);
    gService->setProperty("PmicDieProbeStatus", "spmi-map-failed");
    say("pmic-die: SPMI map failed (read-only probe skipped)");
    return;
  }

  const uint32_t ver = spmiRd32(coreVa + 0u);
  const uint32_t cnt = spmiRd32(coreVa + 4u) & 0x7ffu;
  const bool v7 = ver >= 0x70000000u && ver < 0x80000000u && cnt > 0u && cnt <= kSpmiMaxApids;
  if (!v7) {
    OSSafeReleaseNULL(obsvMap);
    OSSafeReleaseNULL(cnfgMap);
    OSSafeReleaseNULL(coreMap);
    gService->setProperty("PmicDieProbeStatus", "not-spmi-v7");
    say("pmic-die: arbiter ver=%#x cnt=%u not v7 (read-only probe skipped)", ver, cnt);
    return;
  }

  auto findApid = [coreVa, cnfgVa, cnt](uint16_t ppid) -> int {
    int found = -1;
    uint32_t owner = 0u;
    for (uint32_t i = 0; i < cnt; ++i) {
      const uint32_t entry = spmiRd32(coreVa + kSpmiApidMapOff + 4u * i);
      if (!entry || ((entry >> 8) & 0xfffu) != ppid) continue;
      const uint32_t ee = spmiRd32(cnfgVa + 4u * i) & 7u;
      if (found < 0 || (ee == 0u && owner != 0u)) {
        found = int(i);
        owner = ee;
      }
    }
    return found;
  };

  auto readSdam = [obsvVa](int apid, uint8_t buf[kSdamDataBytes], uint8_t *typeOut, uint8_t *subOut) -> bool {
    if (apid < 0 || uint32_t(apid) >= kSpmiMaxApids) return false;
    const uintptr_t ch = obsvVa + kSpmiObsvStride * uintptr_t(apid);
    auto rd = [ch](uint32_t off) { return spmiRd32(ch + off); };
    auto wr = [ch](uint32_t off, uint32_t val) { spmiWr32(ch + off, val); };
    auto dly = [](unsigned us) { IODelay(us); };
    uint8_t hdr[2] = {};
    if (sm8750spmi::readOnce(rd, wr, dly, kRegType, hdr, 2u) != sm8750spmi::Result::ok) return false;
    *typeOut = hdr[0];
    *subOut = hdr[1];
    if (!validSdamHeader(hdr[0], hdr[1])) return false;
    for (uint32_t off = 0u; off < kSdamDataBytes; off += 8u) {
      if (sm8750spmi::readOnce(rd, wr, dly, uint8_t(kSdamDataStart + off), buf + off, 8u) != sm8750spmi::Result::ok)
        return false;
    }
    return true;
  };

  static constexpr uint16_t kSdams[2] = {kAdcSdam0Ppid, kAdcSdam1Ppid};
  static constexpr uint16_t kChannels[2] = {kChPmxr2230DieTemp, kChPm7550baDieTemp};
  bool rawPresent[2] = {false, false};
  uint16_t rawVal[2] = {0u, 0u};
  unsigned sdamsOk = 0u;

  for (unsigned si = 0u; si < 2u; ++si) {
    const int apid = findApid(kSdams[si]);
    uint8_t type = 0u, sub = 0u;
    uint8_t shadow[kSdamDataBytes] = {};
    const bool ok = readSdam(apid, shadow, &type, &sub);
    say("pmic-die: sdam%u ppid=%#05x apid=%d type=%#04x sub=%#04x ok=%u",
        si, kSdams[si], apid, type, sub, ok ? 1u : 0u);
    if (!ok) continue;
    ++sdamsOk;
    for (unsigned ci = 0u; ci < 2u; ++ci) {
      if (rawPresent[ci]) continue;
      uint16_t foundRaw = 0u;
      if (findSdamChannelRaw(shadow, sizeof shadow, kChannels[ci], &foundRaw)) {
        rawPresent[ci] = true;
        rawVal[ci] = foundRaw;
      }
    }
  }

  OSSafeReleaseNULL(obsvMap);
  OSSafeReleaseNULL(cnfgMap);
  OSSafeReleaseNULL(coreMap);

  gService->setProperty("PmicDieFormulaVerified", false);
  gService->setProperty("PmicDieProbeStatus", sdamsOk ? "ok-readonly" : "sdam-unavailable");
  for (unsigned ci = 0u; ci < 2u; ++ci) {
    const DieTempSample s = decodeDieTempRaw(kChannels[ci], rawVal[ci], rawPresent[ci]);
    const char *rawKey = ci == 0u ? "PmicDie0x103Raw" : "PmicDie0x703Raw";
    if (s.rawPresent) gService->setProperty(rawKey, uint64_t(s.raw), 32);
    if (s.convertedValid) {
      const int32_t mag = s.tentativeDeciC < 0 ? -s.tentativeDeciC : s.tentativeDeciC;
      say("pmic-die: ch=%#05x (%s) raw=%#06x (%u) tentative=%s%d.%dC verified=0 reason=%s",
          s.channel, channelName(s.channel), s.raw, s.raw,
          s.tentativeDeciC < 0 ? "-" : "", int(mag / 10), int(mag % 10), s.reason);
    } else {
      say("pmic-die: ch=%#05x (%s) raw=%#06x (%u) tentative=n/a verified=0 reason=%s",
          s.channel, channelName(s.channel), s.raw, s.raw, s.reason);
    }
  }
}

void publishPowerStatus(const muyuadsp::MuyuAdspStatus &adspSt, const muyupower::MuyuBatterySnapshot &bs)
{
  if (!gService || !gArgs.power) return;
  static bool lastValid = false;
  static bool lastOnline = false;
  static bool lastCharging = false;
  static int64_t lastPercent = -1;
  static muyupower::CurrentSignMode lastSignMode = muyupower::CurrentSignMode::Auto;
  static bool lastSignLocked = false;
  const char *signTag = muyupower::currentSignTag(bs.signMode, bs.signLocked);
  char line[256];
  if (!bs.valid) {
    snprintf(line, sizeof line,
             "power mode=%u adsp=%d ch=%u layout=%u(%s) cycles=%u resp=%u err=%u to=%u sign=%s",
             gArgs.power, adspSt.stage, bs.channelUp ? 1u : 0u, bs.layout,
             bs.layoutAssumed ? "assumed" : "verified", bs.cyclesDone, bs.responses, bs.errors, bs.timeouts,
             signTag);
  } else {
    snprintf(line, sizeof line,
             "power mode=%u soc=%lld%% v=%lldmV i=%dmA %s adap=%s(%umV/%umA) lim=%u hold=%u cap=%umA susp=%u sign=%s",
             gArgs.power, static_cast<long long>(bs.power.percent), static_cast<long long>(bs.power.voltageMv),
             bs.power.amperageMa, bs.power.charging ? "chg" : bs.power.online ? "ac" : "bat",
             bs.power.description ? bs.power.description : "-", bs.power.mv, bs.power.ma,
             bs.policy.chargeLimitPct, bs.policy.holdActive ? 1u : 0u, bs.policy.chargeCapMa,
             bs.policy.inputSuspended ? 1u : 0u, signTag);
  }
  gService->setProperty("muyu-power-status", line);
  if (auto *legacy = host()) legacy->setProperty("muyu-power-status", line);
  const bool changed =
      bs.valid != lastValid ||
      bs.signMode != lastSignMode ||
      bs.signLocked != lastSignLocked ||
      (bs.valid && (bs.power.online != lastOnline || bs.power.charging != lastCharging ||
                    bs.power.percent != lastPercent));
  if (changed) {
    lastValid = bs.valid;
    lastSignMode = bs.signMode;
    lastSignLocked = bs.signLocked;
    lastOnline = bs.valid && bs.power.online;
    lastCharging = bs.valid && bs.power.charging;
    lastPercent = bs.valid ? bs.power.percent : -1;
    say("%s", line);
  }
}

void clearBatteryHidProperties()
{
  if (!gService) return;
  gService->removeProperty(muyupower::kHidTempKey);
  gService->removeProperty(muyupower::kHidCurrentKey);
  gService->removeProperty(muyupower::kHidVoltageKey);
}

void publishBatteryHidProperties(const muyupower::MuyuBatterySnapshot &snap)
{
  if (!gService) return;
  if (!snap.valid) {
    clearBatteryHidProperties();
    return;
  }
  if (snap.power.temperatureValid) {
    gService->setProperty(muyupower::kHidTempKey,
                          muyupower::encodeSignedHidNumber64(snap.power.temperatureCenti),
                          muyupower::kHidSignedNumberBits);
  } else {
    gService->removeProperty(muyupower::kHidTempKey);
  }
  const int32_t netUa = muyupower::netChargeCurrentUa(snap.rawCurrentUa, snap.signChargePositive);
  gService->setProperty(muyupower::kHidCurrentKey,
                        muyupower::encodeSignedHidNumber64(netUa),
                        muyupower::kHidSignedNumberBits);
  gService->setProperty(muyupower::kHidVoltageKey, uint64_t(uint32_t(snap.rawVoltUv)), 32);
}

void publishBatteryOutsideLock()
{
  if (!gArgs.power) return;
  static uint32_t lastLoggedCycles = 0;
  static bool lastValid = false;
  static uint8_t lastLayout = 0;
  static int64_t lastPct = -1;
  static bool lastOnline = false;
  static bool lastCharging = false;
  static uint32_t lastSetDone = 0;
  static uint32_t lastClim = 0;
  static uint32_t lastIcl = 0;
  static bool lastHold = false;
  static bool lastSuspend = false;

  muyupower::MuyuBatterySnapshot snap;
  IOLockLock(gStateLock);
  snap = gPmic.battmgr.latest;
  const auto port = muyupower::gaugePort(gPmic.battmgr.portHint);
  IOLockUnlock(gStateLock);

  if (snap.lastSetDone != lastSetDone) {
    lastSetDone = snap.lastSetDone;
    say("battmgr: set #%u tag=%u val=%#x res=%d ok=%u ref=%u th=%u hold=%u susp=%u "
        "appliedClim=%u appliedIcl=%#x rawClim=%u rawIcl=%u",
        snap.lastSetDone, snap.lastSetTag, snap.lastSetValue, snap.lastSetResult,
        snap.policy.writesSucceeded, snap.policy.writesRefused,
        snap.policy.thermalIndexMode ? 1u : 0u, snap.policy.holdActive ? 1u : 0u,
        snap.policy.inputSuspended ? 1u : 0u, snap.policy.appliedChargeLimitUa,
        snap.policy.appliedInputLimitUa, snap.rawChargeLimitUa, snap.rawInputLimitUa);
  }

  const bool milestone =
      ((snap.cyclesDone == 1u || snap.cyclesDone == 2u) && snap.cyclesDone != lastLoggedCycles) ||
      snap.valid != lastValid || snap.layout != lastLayout ||
      (snap.valid && (snap.power.percent != lastPct || snap.power.online != lastOnline ||
                      snap.power.charging != lastCharging ||
                      snap.rawChargeLimitUa != lastClim ||
                      snap.rawInputLimitUa != lastIcl ||
                      snap.policy.holdActive != lastHold ||
                      snap.policy.inputSuspended != lastSuspend));
  if (milestone) {
    lastLoggedCycles = snap.cyclesDone;
    lastValid = snap.valid;
    lastLayout = snap.layout;
    lastPct = snap.valid ? snap.power.percent : -1;
    lastOnline = snap.valid && snap.power.online;
    lastCharging = snap.valid && snap.power.charging;
    lastClim = snap.valid ? snap.rawChargeLimitUa : 0u;
    lastIcl = snap.valid ? snap.rawInputLimitUa : 0u;
    lastHold = snap.valid && snap.policy.holdActive;
    lastSuspend = snap.valid && snap.policy.inputSuspended;
    say("battmgr: cyc=%u layout=%u(assumed=%u) mask=%#llx resp=%u err=%u to=%u st=%d cap=%d "
        "vbat=%d ibat=%d temp=%d cc=%d des=%d full=%d bcyc=%d clim=%u clmax=%d uon=%d vbus=%d "
        "ibus=%d imax=%d icl=%u uadap=%u sign=%u/%u pv=%u",
        snap.cyclesDone, snap.layout, snap.layoutAssumed ? 1u : 0u,
        static_cast<unsigned long long>(snap.validMask), snap.responses, snap.errors, snap.timeouts,
        snap.rawStatus, snap.rawCap, snap.rawVoltUv, snap.rawCurrentUa, snap.rawTemp,
        snap.rawChargeCounter, snap.rawDesign, snap.rawFull, snap.rawCycles,
        snap.rawChargeLimitUa, snap.rawChargeLimitMax, snap.rawUsbOnline, snap.rawUsbVoltUv,
        snap.rawUsbCurrUa, snap.rawUsbMaxUa, snap.rawInputLimitUa, snap.rawAdapterType,
        snap.signLocked ? 1u : 0u, snap.signChargePositive ? 1u : 0u, snap.valid ? 1u : 0u);
  }
  muyupower::publishPowerSource(gService, snap, {gArgs.powerEmergency, gArgs.standbyGauge, port});
  publishBatteryHidProperties(snap);
  if (snap.valid) {
    muyu_smc_update_gauge(snap.power.installed, snap.power.online,
                          static_cast<int32_t>(snap.power.voltageMv));
  }
}

void logPmicEvents(uint32_t events)
{
  IOLockLock(gStateLock);
  const PmicGlinkSnapshot snap = gPmic.snapshot();
  const unsigned connectors = gPmic.ucsi.cap.connectors;
  const auto failedStep = gPmic.ucsi.failedStep;
  const char *failure = gPmic.ucsi.failure;
  const auto lastError = gPmic.ucsi.lastError;
  IOLockUnlock(gStateLock);
  if (events & pianoucsi::kEvReady) {
    say("UCSI ready (v%x.%02x, %u connector(s), connected=%u provider=%u partner=%s orient=%u)",
        snap.ucsiVersion >> 8, snap.ucsiVersion & 0xffu, connectors, snap.ucsiConnected, snap.ucsiProvider,
        pianoucsi::partnerTypeName(snap.ucsiPartnerType), snap.effectiveOrientation);
  }
  if (events & pianoucsi::kEvStatus) {
    say("UCSI status: connected=%u provider=%u power=%s partner=%s ucsiOrient=%u panOrient=%u effective=%u",
        snap.ucsiConnected, snap.ucsiProvider, pianoucsi::powerModeName(snap.ucsiPowerMode),
        pianoucsi::partnerTypeName(snap.ucsiPartnerType), snap.ucsiOrientation, snap.panOrientation,
        snap.effectiveOrientation);
  }
  if (events & (pianoucsi::kEvFailed | pianoucsi::kEvError)) {
    say("UCSI notice: step=\"%s\" err=\"%s\" (lastErr %#x)", pianoucsi::stepName(failedStep),
        failure ? failure : "-", lastError);
  }
}

void pmicChannelState(void *, int up)
{
  const uint64_t now = nowMs();
  say("channel PMIC_RTR_ADSP_APPS %s", up ? "up" : "down");
  IOLockLock(gStateLock);
  gPmic.onChannelState(up != 0, now);
  IOLockUnlock(gStateLock);
  if (!up && gArgs.power > 0) {
    muyupower::invalidatePowerSource();
    clearBatteryHidProperties();
    muyu_smc_update_gauge(false, false, 0);
  }
}

bool consumeWakeResetLocked()
{
  if (__atomic_exchange_n(&gPendingWakeReserveReset, 0u, __ATOMIC_ACQ_REL) == 0u) return false;
  gPmic.battmgr.wake();
  return true;
}

void pmicChannelReceive(void *, const uint8_t *data, uint32_t length)
{
  const uint64_t now = nowMs();
  IOLockLock(gStateLock);
  const bool woke = consumeWakeResetLocked();
  const uint32_t events = gPmic.receive(data, length, now);
  Sm8750PortEvent portEvent = {};
  const bool deliverPort = gPmic.channelUp && data && length == SM8750_PORT_EVENT_MAX && data[12] < kPanMaxPorts && pianoucsi::get32(data) == muyuadsp::kOwnerPan &&
                     (pianoucsi::get32(data + 8) & 0xffu) == muyuadsp::kPanOpNotify;
  PortListener listeners[SM8750_PORT_CLIENTS] = {};
  WakeListener wakes[4] = {};
  if (deliverPort) {
    portEvent.sequence = ++gPortSequence;
    portEvent.length = length;
    for (uint32_t i = 0; i < length && i < SM8750_PORT_EVENT_MAX; ++i) portEvent.data[i] = data[i];
    __atomic_store_n(&gPortSeen, portEvent.sequence, __ATOMIC_RELEASE);
    memcpy(listeners, gPortListeners, sizeof listeners);
    memcpy(wakes, gWakeListeners, sizeof wakes);
  }
  if (!deliverPort && (events & (pianoucsi::kEvReady | pianoucsi::kEvStatus | pianoucsi::kEvFailed | pianoucsi::kEvError))) {
    memcpy(wakes, gWakeListeners, sizeof wakes);
  }
  IOLockUnlock(gStateLock);
  if (woke && gArgs.power > 0) muyupower::wakePowerSource();
  if (events & (pianoucsi::kEvReady | pianoucsi::kEvStatus | pianoucsi::kEvFailed | pianoucsi::kEvError)) {
    logPmicEvents(events);
  }
  if (deliverPort) {
    for (auto &listener : listeners) if (listener.client.event) listener.client.event(listener.context, &portEvent);
  }
  if (deliverPort || (events & (pianoucsi::kEvReady | pianoucsi::kEvStatus | pianoucsi::kEvFailed | pianoucsi::kEvError)))
    for (auto &listener : wakes) if (listener.wake) listener.wake(listener.context);
  if (events & kEvBattery) publishBatteryOutsideLock();
}

void servicePmic(void *, uint64_t time, Sm8750AdspTrySend send, void *link)
{
  IOLockLock(gStateLock);
  const bool woke = consumeWakeResetLocked();
  const uint32_t events = gPmic.tick(time);
  IOLockUnlock(gStateLock);
  if (woke && gArgs.power > 0) muyupower::wakePowerSource();
  if (events & (pianoucsi::kEvReady | pianoucsi::kEvStatus | pianoucsi::kEvFailed | pianoucsi::kEvError))
    logPmicEvents(events);
  if (events & kEvBattery) publishBatteryOutsideLock();
  if (!send) return;
  for (unsigned n = 0; n < 16u; ++n) {
    TxRequest req;
    const uint64_t now = nowMs();
    IOLockLock(gStateLock);
    const bool have = gPmic.takeRequest(req, now);
    IOLockUnlock(gStateLock);
    if (!have) break;
    const int rc = send(link, req.data, req.length);
    IOLockLock(gStateLock);
    gPmic.requestSent(rc == 0, now);
    IOLockUnlock(gStateLock);
    if (rc != 0) break;
  }
}

uint64_t deadline(void *, uint64_t now)
{
  IOLockLock(gStateLock);
  const uint64_t due = gPmic.deadline(now);
  IOLockUnlock(gStateLock);
  return due;
}

void fatal(void *)
{
  if (gStateLock) {
    IOLockLock(gStateLock);
    gPmic.battmgr.wake();
    IOLockUnlock(gStateLock);
  }
  if (gArgs.power) {
    muyupower::invalidatePowerSource();
    clearBatteryHidProperties();
    muyu_smc_update_gauge(false, false, 0);
  }
}

int beginStop(void *)
{
  if (gArgs.power < 2) return 0;
  IOLockLock(gStateLock);
  const bool flush = gPmic.battmgr.beginStop(nowMs());
  IOLockUnlock(gStateLock);
  if (flush) say("battmgr: beginStop flushing restore writes");
  return flush;
}

int pendingStop(void *)
{
  IOLockLock(gStateLock);
  const bool pending = gPmic.battmgr.hasPendingStopWork();
  IOLockUnlock(gStateLock);
  return pending;
}

void endStop(void *)
{
  IOLockLock(gStateLock);
  const bool pending = gPmic.battmgr.hasPendingStopWork();
  const uint32_t ok = gPmic.battmgr.policy.writesSucceeded;
  const uint32_t ref = gPmic.battmgr.policy.writesRefused;
  const uint32_t appClim = gPmic.battmgr.policy.appliedChargeLimitUa;
  const uint32_t appIcl = gPmic.battmgr.policy.appliedInputLimitUa;
  IOLockUnlock(gStateLock);
  say("battmgr: beginStop done (pending=%u ok=%u ref=%u appliedClim=%u appliedIcl=%#x)",
      pending ? 1u : 0u, ok, ref, appClim, appIcl);
}

const MuyuPmicClient kPmicClient = {
  {pmicChannelState, pmicChannelReceive}, nullptr, servicePmic, deadline, fatal, beginStop, pendingStop, endStop
};

void muyu_adsp_battery_snapshot(muyupower::MuyuBatterySnapshot *out)
{
  if (!out) return;
  if (!gStateLock) {
    *out = muyupower::MuyuBatterySnapshot();
    return;
  }
  IOLockLock(gStateLock);
  *out = gPmic.battmgr.latest;
  IOLockUnlock(gStateLock);
}

void muyu_adsp_set_charge_limit(uint32_t pct)
{
  if (!gStateLock) return;
  IOLockLock(gStateLock);
  gPmic.battmgr.setChargeLimit(pct, nowMs());
  IOLockUnlock(gStateLock);
  muyu_adsp_wake_pmic();
}

void muyu_adsp_set_charge_cap_ma(uint32_t ma)
{
  if (!gStateLock) return;
  IOLockLock(gStateLock);
  gPmic.battmgr.setChargeCapMa(ma, nowMs());
  IOLockUnlock(gStateLock);
  muyu_adsp_wake_pmic();
}

void muyu_adsp_set_input_suspend(bool suspend)
{
  if (!gStateLock) return;
  IOLockLock(gStateLock);
  gPmic.battmgr.setInputSuspend(suspend, nowMs());
  IOLockUnlock(gStateLock);
  muyu_adsp_wake_pmic();
}

void muyu_adsp_set_bypass_charging(bool bypass)
{
  if (!gStateLock) return;
  IOLockLock(gStateLock);
  gPmic.battmgr.setBypassCharging(bypass, nowMs());
  IOLockUnlock(gStateLock);
  muyu_adsp_wake_pmic();
}

void muyu_adsp_force_battery_refresh(void)
{
  if (!gStateLock) return;
  IOLockLock(gStateLock);
  gPmic.battmgr.forceRefresh(nowMs());
  IOLockUnlock(gStateLock);
  muyu_adsp_wake_pmic();
}

uint64_t smcReadChargeState(void)
{
  if (!gStateLock || stopping()) return muyu_smc::packSmcChargeState(0u, 0u, false);
  IOLockLock(gStateLock);
  const uint32_t limit = gPmic.battmgr.policy.cfg.chargeLimitPct;
  IOLockUnlock(gStateLock);
  const uint8_t flags = __atomic_load_n(&gSmcChlsFlags, __ATOMIC_ACQUIRE);
  return muyu_smc::packSmcChargeState(limit, flags, true);
}

bool smcSetChargeLimit(uint32_t policyPct, uint8_t flags)
{
  if (!gStateLock || stopping() || !gStartup.registered() || gArgs.power < 2) return false;
  if (!muyupower::MuyuChargePolicy::validLimitPct(policyPct)) return false;
  __atomic_store_n(&gSmcChlsFlags, flags, __ATOMIC_RELEASE);
  muyu_adsp_set_charge_limit(policyPct);
  return true;
}

uint32_t smcReadGaugeSnapshot(void)
{
  if (!gStateLock || stopping()) return 0u;
  IOLockLock(gStateLock);
  const bool valid = gPmic.battmgr.latest.valid;
  const bool installed = gPmic.battmgr.latest.power.installed;
  const bool online = gPmic.battmgr.latest.power.online;
  const int32_t voltageMv = static_cast<int32_t>(gPmic.battmgr.latest.power.voltageMv);
  IOLockUnlock(gStateLock);
  if (!valid) return 0u;
  return muyu_smc::packSmcGaugeSnapshot(true, online, installed ? voltageMv : 0);
}

// Host levels 5/6 signal their original safe start point after the USB delay.
// With USB disabled this is called solely by the MuyuPower thread.
void startTransport()
{
  if (stopping()) return;
  say("starting ADSP + PMIC GLINK (power=%u)", gArgs.power);
  muyu_adsp_start();
}

void powerThread(void *, wait_result_t)
{
  thread_set_thread_name(current_thread(), "muyu-power");
  const bool standalone = gArgs.standalone;
  const bool coordinated = muyupower::PowerStartup::hostCoordinated(gArgs.hostLevel, gArgs.usbLevel);
  if (standalone) {
    if (gArgs.power) {
      for (uint32_t s = 0; s < gArgs.powerDelay && !stopping(); ++s) IOSleep(1000);
    }
    startTransport();
  }
  if (!gArgs.power) return;
  uint32_t lastGen = 0;
  int32_t lastStage = 0;
  uint64_t selftestBaseMs = 0;
  uint64_t nextAdc5Ms = 0;
  uint32_t selftestStep = 0;
  bool pmicDieProbed = false;
  IOService *lastHost = nullptr;
  while (!stopping()) {
    IOSleep(1000u);
    if (stopping()) break;
    if (!pmicDieProbed && gArgs.pmicDieProbe) {
      pmicDieProbed = true;
      probePmicDieTempsReadOnly();
    }
    if (gArgs.adc5Ntc) {
      const uint64_t tAdc = nowMs();
      if (tAdc >= nextAdc5Ms) {
        sampleAdc5BoardTherms();
        nextAdc5Ms = tAdc + muyupower::kCtPollMs;
      }
    }
    muyuadsp::MuyuAdspStatus adspSt;
    muyu_adsp_snapshot(&adspSt);
    muyupower::MuyuBatterySnapshot bs;
    muyu_adsp_battery_snapshot(&bs);
    if (bs.generation != lastGen || adspSt.stage != lastStage || host() != lastHost) {
      lastHost = host();
      lastGen = bs.generation;
      lastStage = adspSt.stage;
      publishPowerStatus(adspSt, bs);
    }
    if (!coordinated && gArgs.power >= 2 && gArgs.powerSelftest && bs.valid && bs.cyclesDone >= 1u) {
      const uint64_t t = nowMs();
      if (!selftestBaseMs) selftestBaseMs = t;
      const uint64_t elapsed = t - selftestBaseMs;
      if (selftestStep == 0 && elapsed >= 5000ULL) {
        say("power-selftest: step 1 initial boot-arg check clim=%u icl=%u ok=%u ref=%u",
             bs.rawChargeLimitUa, bs.rawInputLimitUa, bs.policy.writesSucceeded, bs.policy.writesRefused);
        selftestStep = 1;
      } else if (selftestStep == 1 && elapsed >= 7000ULL) {
        say("power-selftest: step 2 set_charge_cap_ma(5000)");
        muyu_adsp_set_charge_cap_ma(5000u);
        selftestStep = 2;
      } else if (selftestStep == 2 && elapsed >= 14000ULL) {
        say("power-selftest: step 3 set_input_suspend(true)");
        muyu_adsp_set_input_suspend(true);
        selftestStep = 3;
      } else if (selftestStep == 3 && elapsed >= 21000ULL) {
        say("power-selftest: step 4 set_input_suspend(false)");
        muyu_adsp_set_input_suspend(false);
        selftestStep = 4;
      } else if (selftestStep == 4 && elapsed >= 28000ULL) {
        say("power-selftest: step 5 set_charge_cap_ma(0) clear");
        muyu_adsp_set_charge_cap_ma(0u);
        selftestStep = 5;
      } else if (selftestStep == 5 && elapsed >= 35000ULL) {
        say("power-selftest: step 6 set_charge_cap_ma(1500) before stop-restore");
        muyu_adsp_set_charge_cap_ma(1500u);
        selftestStep = 6;
      } else if (selftestStep == 6 && elapsed >= 42000ULL) {
        say("power-selftest: step 7 requesting stop (expect beginStop restore)");
        selftestStep = 7;
        break;
      }
    }
  }
  if (selftestStep == 7) muyu_adsp_request_stop();
  releaseAdc5();
}

}  // namespace

void muyu_power_bind_host(IOService *service)
{
  __atomic_store_n(&gHost, service, __ATOMIC_RELEASE);
  muyuadsp::muyu_adsp_bind_audio_owner(service);
}


int sm8750_port_events(const Sm8750PortClient *client, void *context)
{
  if (!client || !client->event) return -2;
  if (stopping()) return -5;
  if (!gStartup.registered()) return -3;
  IOLockLock(gStateLock);
  for (unsigned i = 0; i < SM8750_PORT_CLIENTS; ++i) {
    if (!gPortListeners[i].client.event) {
      gPortListeners[i] = {*client, context};
      IOLockUnlock(gStateLock);
      muyu_adsp_wake_pmic();
      return static_cast<int>(i);
    }
  }
  IOLockUnlock(gStateLock);
  return -1;
}
uint32_t sm8750_port_seen(void) { return __atomic_load_n(&gPortSeen, __ATOMIC_ACQUIRE); }
int sm8750_usbc_wake_attach(void (*wake)(void *), void *context)
{
  if (!wake) return 0;
  if (!gStateLock || !gStartup.registered()) return 0;
  IOLockLock(gStateLock);
  for (auto &listener : gWakeListeners) {
    if (!listener.wake) {
      listener = {wake, context};
      IOLockUnlock(gStateLock);
      muyu_adsp_wake_pmic();
      return 1;
    }
  }
  IOLockUnlock(gStateLock);
  return 0;
}

void muyu_power_host_ready() { if (gStartup.hostReady()) startTransport(); }

void muyu_power_port_snapshot(muyuadsp::PmicGlinkSnapshot *out)
{
  if (!gStartup.registered()) {
    *out = {};
    return;
  }
  IOLockLock(gStateLock);
  *out = gPmic.snapshot();
  IOLockUnlock(gStateLock);
}

bool muyu_power_request_dock_host(uint64_t epoch)
{
  if (!gStartup.registered()) return false;
  IOLockLock(gStateLock);
  const bool accepted = gPmic.requestDockHost(epoch, nowMs());
  IOLockUnlock(gStateLock);
  if (accepted) muyu_adsp_wake_pmic();
  return accepted;
}

void muyu_power_set_usb_role_monitor(bool enabled)
{
  if (!gStateLock || !gStartup.registered()) return;
  IOLockLock(gStateLock);
  gPmic.setUsbRoleMonitor(enabled, nowMs());
  IOLockUnlock(gStateLock);
  muyu_adsp_wake_pmic();
}

IOReturn muyu_power_properties(OSDictionary *dict)
{
  if (!dict) return kIOReturnBadArgument;
  if (callerPrivilege(current_task()) != CallerPrivilege::Root) return kIOReturnNotPrivileged;
  if (!gStartup.registered()) return kIOReturnNotReady;
  OSObject *limitObj = dict->getObject("muyu-charge-limit");
  OSObject *capObj = dict->getObject("muyu-charge-ma");
  OSObject *suspendObj = dict->getObject("muyu-input-suspend");
  OSObject *bypassObj = dict->getObject("muyu-bypass-charging");
  OSObject *refreshObj = dict->getObject("muyu-power-refresh");
  if (!limitObj && !capObj && !suspendObj && !bypassObj && !refreshObj) return kIOReturnBadArgument;
  if ((limitObj || capObj || suspendObj || bypassObj) && gArgs.power < 2) return kIOReturnNotPermitted;
  if (refreshObj && gArgs.power == 0) return kIOReturnNotPermitted;
  uint32_t newLimit = 0;
  bool setLimit = false;
  if (limitObj) {
    OSNumber *n = OSDynamicCast(OSNumber, limitObj);
    if (!n || n->unsigned64BitValue() > muyupower::kMaxChargeLimitPct ||
        !muyupower::MuyuChargePolicy::validLimitPct(n->unsigned32BitValue())) {
      return kIOReturnBadArgument;
    }
    newLimit = n->unsigned32BitValue();
    setLimit = true;
  }

  uint32_t newCap = 0;
  bool setCap = false;
  if (capObj) {
    OSNumber *n = OSDynamicCast(OSNumber, capObj);
    if (!n || n->unsigned64BitValue() > muyupower::kMaxChargeCapMa ||
        !muyupower::MuyuChargePolicy::validChargeCapMa(n->unsigned32BitValue())) {
      return kIOReturnBadArgument;
    }
    newCap = n->unsigned32BitValue();
    setCap = true;
  }

  bool newSuspend = false;
  bool setSuspend = false;
  if (suspendObj) {
    if (OSBoolean *b = OSDynamicCast(OSBoolean, suspendObj)) {
      newSuspend = b->getValue();
      setSuspend = true;
    } else if (OSNumber *n = OSDynamicCast(OSNumber, suspendObj)) {
      if (n->unsigned64BitValue() > 1) return kIOReturnBadArgument;
      newSuspend = n->unsigned32BitValue() != 0;
      setSuspend = true;
    } else {
      return kIOReturnBadArgument;
    }
  }

  bool newBypass = false;
  bool setBypass = false;
  if (bypassObj) {
    if (OSBoolean *b = OSDynamicCast(OSBoolean, bypassObj)) {
      newBypass = b->getValue();
      setBypass = true;
    } else if (OSNumber *n = OSDynamicCast(OSNumber, bypassObj)) {
      if (n->unsigned64BitValue() > 1) return kIOReturnBadArgument;
      newBypass = n->unsigned32BitValue() != 0;
      setBypass = true;
    } else {
      return kIOReturnBadArgument;
    }
  }

  bool doRefresh = false;
  if (refreshObj) {
    if (OSBoolean *b = OSDynamicCast(OSBoolean, refreshObj)) {
      doRefresh = b->getValue();
    } else if (OSNumber *n = OSDynamicCast(OSNumber, refreshObj)) {
      doRefresh = n->unsigned64BitValue() != 0;
    } else {
      return kIOReturnBadArgument;
    }
  }

  if (setLimit) {
    muyu_adsp_set_charge_limit(newLimit);
  }
  if (setCap) {
    muyu_adsp_set_charge_cap_ma(newCap);
  }
  if (setSuspend) {
    muyu_adsp_set_input_suspend(newSuspend);
  }
  if (setBypass) {
    muyu_adsp_set_bypass_charging(newBypass);
  }
  if (doRefresh) {
    muyu_adsp_force_battery_refresh();
  }
  return kIOReturnSuccess;
}

class MuyuPower : public IOService {
  OSDeclareDefaultStructors(MuyuPower)
 public:
  bool start(IOService *provider) override;
  IOReturn setProperties(OSObject *properties) override {
    return muyu_power_properties(OSDynamicCast(OSDictionary, properties));
  }
  IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *a, void *b, void *c, void *d) override {
    if (name && name->isEqualTo(kWakeAction)) {
      // Lock-free PostResume hook (erhai v1.0.1 1675322): clear battery reserve settle latch
      // before the first post-s2idle sample is processed so negotiating chargers get a fresh 30 s window.
      __atomic_store_n(&gPendingWakeReserveReset, 1u, __ATOMIC_RELEASE);
      return kIOReturnSuccess;
    }
    if (name && (name->isEqualTo(kPanicAction) || name->isEqualTo(kHaltRestartAction))) {
      __atomic_store_n(&gStop, 1u, __ATOMIC_RELEASE);
      if (name->isEqualTo(kHaltRestartAction)) muyuadsp::muyu_adsp_request_stop();
      return kIOReturnSuccess;
    }
    return IOService::callPlatformFunction(name, wait, a, b, c, d);
  }
};
OSDefineMetaClassAndStructors(MuyuPower, IOService)

bool MuyuPower::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  readArgs();
  gService = this;
  gStateLock = IOLockAlloc();
  if (!gStateLock) {
    gService = nullptr;
    return false;
  }
  if (gArgs.power > 0) {
    muyupower::BattmgrConfig pcfg;
    pcfg.enabled = true;
    pcfg.activeMode = gArgs.power >= 2;
    pcfg.xmFastChargeUnlock = gArgs.power >= 2;
    pcfg.useSmartChg = gArgs.smartChg;
    pcfg.realMippsAuth = gArgs.mippsAuth;
    pcfg.chargeThermal = gArgs.chargeThermal;
    pcfg.bypassCharging = gArgs.bypassCharging;
    pcfg.chargeLimitPct = gArgs.chargeLimit;
    pcfg.chargeCapMa = gArgs.chargeCapMa;
    pcfg.currentSignMode = gArgs.powerCurrentSign == 1   ? muyupower::CurrentSignMode::DischargePositive
                           : gArgs.powerCurrentSign == 2 ? muyupower::CurrentSignMode::ChargePositive
                                                       : muyupower::CurrentSignMode::Auto;
    IOLockLock(gStateLock);
    gPmic.setPowerConfig(pcfg);
    gPmic.battmgr.setAuthRandomFn(mippsRandom);
    IOLockUnlock(gStateLock);
  }
  if (muyu_adsp_register_pmic(&kPmicClient)) {
    IOLockFree(gStateLock);
    gStateLock = nullptr;
    gService = nullptr;
    return false;
  }
  if (gArgs.power > 0) {
    static constexpr MuyuSmcPowerHooks kSmcHooks = {
        smcReadChargeState,
        smcSetChargeLimit,
        smcReadGaugeSnapshot,
    };
    muyu_smc_register_power_hooks(&kSmcHooks);
  }
  setProperty("muyu-power", gArgs.power, 32);
  setProperty("muyu-adc5-ntc", gArgs.adc5Ntc ? 1u : 0u, 32);
  setProperty("muyu-charge-thermal", gArgs.chargeThermal ? 1u : 0u, 32);
  setProperty("muyu-smart-chg", gArgs.smartChg ? 1u : 0u, 32);
  setProperty("muyu-mipps-auth", gArgs.mippsAuth ? 1u : 0u, 32);
  setProperty(kPanicAction, 1000, 32);
  setProperty(kHaltRestartAction, 1000, 32);
  // Strictly > MuyuAdspGlink (80000): XNU kQueueWake reverses priority so larger runs first on resume.
  setProperty(kWakeAction, 90000u, 32);
  const bool readyPair = gStartup.serviceReady();
  if (muyupower::PowerStartup::startOnServiceReady(
          gArgs.standalone, muyupower::PowerStartup::hostCoordinated(gArgs.hostLevel, gArgs.usbLevel), readyPair))
    startTransport();
  registerService();
  if (gArgs.power > 0) {
    muyu_hid::publish<MuyuPowerHidService>(this, muyupower::kBatteryHidSensors);
  }
  if (muyupower::PowerStartup::needsWorker(gArgs.standalone, gArgs.power, muyuAudioStandalone())) {
    thread_t t = nullptr;
    if (kernel_thread_start(powerThread, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t);
    else say("failed to start power thread");
  }
  return true;
}
