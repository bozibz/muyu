// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for Apple nub power budgets (OTG boost vs self-powered PD dock vs sink-host),
// multi-peripheral enumeration (USB hubs, HID, isoch Audio DAC, USB3 MSC/NVMe), SPI 133 vs 1 kHz poll
// tradeoffs, SMMU 0x40 64-bit DMA/TRB/DCBAA bounds, and 427-slot PianoXhciHost A2 vtable invariants.
// Standalone:
//   clang++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -I.. test_xhci_peripherals_power_host.cpp -o /tmp/test_pwr && /tmp/test_pwr
#include "XhciPeripheralPower.h"
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

#ifdef TEST_PATCHED_XHCI
#include "Reg64.h"
#endif

static int failures = 0;
#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                \
      ++failures;                                                                \
    }                                                                            \
  } while (0)

namespace {

void testNubPowerProfiles()
{
  using namespace pianousbhost;

  // 1. OTG 5V boost (1500 mA SS): 900 avail + 600 extra = 1500 mA, 0 sleep, removable, U1/U2 init disabled.
  {
    UsbPowerInputs in;
    in.vbusDirection = 1;
    in.superSpeedActive = true;
    in.sc8541LimitMa = 1500;
    const NubPowerProfile p = selectNubPowerProfile(in);
    CHECK(p.source == UsbPowerSource::otgReverseBoost);
    CHECK(p.currentAvailableMa == 900u && p.currentExtraMa == 600u && p.maxCurrentPerPortMa == 1500u);
    CHECK(p.totalPoolMa() == 1500u);
    CHECK(p.sleepCurrentAvailableMa == 0u && p.sleepMaxPortCurrentMa == 0u);
    CHECK(!p.builtIn && p.disableU1Init && p.disableU2Init);
    CHECK(p.admitsDrawMa(1500u) && !p.admitsDrawMa(1501u));
  }

  // 2. OTG 5V boost at 1250 mA (runtime default in PianoUsbHost.cpp): SS (900+350) vs HS UTMI (500+750).
  {
    UsbPowerInputs in1250;
    in1250.vbusDirection = 1;
    in1250.superSpeedActive = true;
    in1250.sc8541LimitMa = 1250;
    const NubPowerProfile pSs = selectNubPowerProfile(in1250);
    CHECK(pSs.source == UsbPowerSource::otgReverseBoost);
    CHECK(pSs.currentAvailableMa == 900u && pSs.currentExtraMa == 350u && pSs.maxCurrentPerPortMa == 1250u);
    CHECK(pSs.totalPoolMa() == 1250u && pSs.sleepCurrentAvailableMa == 0u && pSs.sleepMaxPortCurrentMa == 0u);
    CHECK(!pSs.builtIn && pSs.disableU1Init && pSs.disableU2Init);

    in1250.superSpeedActive = false;
    const NubPowerProfile pHs = selectNubPowerProfile(in1250);
    CHECK(pHs.currentAvailableMa == 500u && pHs.currentExtraMa == 750u && pHs.maxCurrentPerPortMa == 1250u);
    CHECK(pHs.totalPoolMa() == 1250u);
  }

  // 3. OTG 5V boost clamped to 500 mA conservative USB2 tier & 900 mA mid tier.
  {
    UsbPowerInputs in500;
    in500.vbusDirection = 1;
    in500.superSpeedActive = false;
    in500.sc8541LimitMa = 500;
    const NubPowerProfile p500 = selectNubPowerProfile(in500);
    CHECK(p500.currentAvailableMa == 500u && p500.currentExtraMa == 0u && p500.maxCurrentPerPortMa == 500u);

    UsbPowerInputs in900;
    in900.vbusDirection = 1;
    in900.superSpeedActive = false;
    in900.sc8541LimitMa = 900;
    const NubPowerProfile p900 = selectNubPowerProfile(in900);
    CHECK(p900.currentAvailableMa == 500u && p900.currentExtraMa == 400u && p900.maxCurrentPerPortMa == 900u);
  }

  // 4. Self-powered Type-C dock with PD pass-through (1.5 A and 3.0 A Rp tiers).
  {
    UsbPowerInputs inDock;
    inDock.vbusDirection = 0;
    inDock.sinkHost = true;
    inDock.superSpeedActive = true;
    inDock.externalPowerPresent = true;
    inDock.pdPartnerSourceMa = 3000;
    const NubPowerProfile p = selectNubPowerProfile(inDock);
    CHECK(p.source == UsbPowerSource::selfPoweredDock);
    CHECK(p.currentAvailableMa == 1500u && p.currentExtraMa == 1500u && p.totalPoolMa() == 3000u);
    CHECK(p.maxCurrentPerPortMa == 3000u && p.sleepCurrentAvailableMa == 0u && p.sleepMaxPortCurrentMa == 0u);
    CHECK(!p.builtIn && p.disableU1Init && p.disableU2Init);

    inDock.pdPartnerSourceMa = 1500;
    inDock.superSpeedActive = false;
    const NubPowerProfile pHs = selectNubPowerProfile(inDock);
    CHECK(pHs.source == UsbPowerSource::selfPoweredDock);
    CHECK(pHs.currentAvailableMa == 900u && pHs.currentExtraMa == 1200u && pHs.totalPoolMa() == 2100u);
  }

  // 5. Bus-powered sink-host fallback & diagnostic fallback.
  {
    UsbPowerInputs inSink;
    inSink.vbusDirection = 0;
    inSink.sinkHost = true;
    inSink.superSpeedActive = true;
    inSink.externalPowerPresent = false;
    inSink.pdPartnerSourceMa = 0;
    const NubPowerProfile p = selectNubPowerProfile(inSink);
    CHECK(p.source == UsbPowerSource::busPoweredSinkHost && p.totalPoolMa() == 1500u);

    UsbPowerInputs inDiag;
    inDiag.diagnostic = true;
    inDiag.superSpeedActive = false;
    const NubPowerProfile pd = selectNubPowerProfile(inDiag);
    CHECK(pd.source == UsbPowerSource::diagnostic && pd.totalPoolMa() == 500u);
    CHECK(!pd.builtIn && pd.disableU1Init && pd.disableU2Init);
  }
}

void testPeripheralEnumerationStateMachine()
{
  using namespace pianousbhost;

  // A. OTG 1500 mA SS with SPI 133: HID (100 mA) + USB Audio DAC (500 mA) + USB3 NVMe (900 mA) = 1500 mA fit cleanly.
  {
    UsbPowerInputs in;
    in.vbusDirection = 1;
    in.superSpeedActive = true;
    in.sc8541LimitMa = 1500;
    const NubPowerProfile pwr = selectNubPowerProfile(in);
    uint32_t used = 0;

    auto admit = [&](PeripheralRequest req, bool ssUp, bool spi) {
      const PeripheralAdmission a = evaluatePeripheralAdmission(pwr, used, ssUp, spi, req);
      if (a.admitted) used += (req.selfPowered ? 100u : uint32_t(req.bMaxPowerMa));
      return a;
    };

    const auto aHid = admit({PeripheralKind::hidKeyboardMouse, 100, false, false, false}, true, true);
    const auto aDac = admit({PeripheralKind::usb2AudioDac, 500, false, true, false}, true, true);
    const auto aNvme = admit({PeripheralKind::usb3NvmeEnclosure, 900, true, false, false}, true, true);
    CHECK(aHid.admitted && aDac.admitted && aDac.irqSafeForIsoch && aNvme.admitted);
    CHECK(aNvme.remainingPoolMa == 0u && used == 1500u);

    // 4th bus-powered accessory exceeds 1500 mA OTG ceiling cleanly with needsPoweredDock flag.
    const auto aExtra = admit({PeripheralKind::usb3MassStorage, 500, true, false, false}, true, true);
    CHECK(!aExtra.admitted && aExtra.needsPoweredDock);
  }

  // B. Self-powered PD 3.0 A dock: multi-port hub + 2x USB3 SSD + Audio DAC + HID all enumerate concurrently.
  {
    UsbPowerInputs in;
    in.vbusDirection = 0;
    in.sinkHost = true;
    in.superSpeedActive = true;
    in.externalPowerPresent = true;
    in.pdPartnerSourceMa = 3000;
    const NubPowerProfile pwr = selectNubPowerProfile(in);
    uint32_t used = 0;

    PeripheralRequest reqs[] = {
        {PeripheralKind::usbHubSelfPowered, 0, true, false, true},   // 100 mA controller draw
        {PeripheralKind::usb3NvmeEnclosure, 900, true, false, false},
        {PeripheralKind::usb3MassStorage, 900, true, false, false},
        {PeripheralKind::usb2AudioDac, 500, false, true, false},
        {PeripheralKind::hidKeyboardMouse, 200, false, false, false},
    };
    for (const auto &r : reqs) {
      const PeripheralAdmission a = evaluatePeripheralAdmission(pwr, used, true, true, r);
      CHECK(a.admitted && !a.needsPoweredDock && a.irqSafeForIsoch);
      used += (r.selfPowered ? 100u : uint32_t(r.bMaxPowerMa));
    }
    CHECK(used == 2600u);
  }

  // C. UTMI fallback when SS failed: USB3 NVMe refused cleanly with needsSuperSpeed, USB2 DAC/HID stay admitted!
  {
    UsbPowerInputs in;
    in.vbusDirection = 1;
    in.superSpeedActive = false;
    in.sc8541LimitMa = 900;
    const NubPowerProfile pwr = selectNubPowerProfile(in);
    const auto aNvme = evaluatePeripheralAdmission(pwr, 0u, false, true, {PeripheralKind::usb3NvmeEnclosure, 900, true, false, false});
    const auto aDac = evaluatePeripheralAdmission(pwr, 0u, false, true, {PeripheralKind::usb2AudioDac, 500, false, true, false});
    CHECK(!aNvme.admitted && aNvme.needsSuperSpeed);
    CHECK(aDac.admitted && aDac.irqSafeForIsoch);
  }
}

void testIrqDeliveryAndSmmuDmaBounds()
{
  using namespace pianousbhost;

  // 1. SPI 133 vs 1 kHz poll fallback.
  {
    const IrqDeliveryAnalysis spi = analyzeIrqDelivery(true, false, false);
    CHECK(spi.spi133Attached && !spi.polled1Khz && spi.isochAudioSafe && spi.bulkThroughputOptimal);
    CHECK(spi.worstCaseLatencyUs < 100u && spi.maxCompletionsPerSec >= 10000u);

    const IrqDeliveryAnalysis polled = analyzeIrqDelivery(false, false, true);
    CHECK(!polled.spi133Attached && polled.polled1Khz && !polled.isochAudioSafe && !polled.bulkThroughputOptimal);
    CHECK(polled.worstCaseLatencyUs == 1000u && polled.maxCompletionsPerSec == 1000u);

    const IrqDeliveryAnalysis tripped = analyzeIrqDelivery(true, true, false);
    CHECK(!tripped.spi133Attached && tripped.polled1Khz && tripped.stormTripped && !tripped.isochAudioSafe);
  }

  // 2. SMMU 0x40 identity range [2 GiB, 64 GiB) + xHCI ring alignments + >4GiB hi-lo flag.
  {
    const XhciDmaRingAudit below4g = auditXhciDmaPointers(0x80001000ull, 0x80002000ull, 0x80003000ull | 0x8ull, 0x80004001ull);
    CHECK(below4g.allValid() && !below4g.above4G);

    const XhciDmaRingAudit above4g =
        auditXhciDmaPointers(0x00000008c0001000ull, 0x00000008c0002000ull, 0x00000008c0003018ull, 0x00000008c0004001ull);
    CHECK(above4g.allValid() && above4g.above4G);

    CHECK(!auditXhciDmaPointers(0x40001000ull, 0x80002000ull, 0x80003000ull, 0u).dcbaapOk);
    CHECK(!auditXhciDmaPointers(0x0000001000000000ull, 0x80002000ull, 0x80003000ull, 0u).dcbaapOk);
    CHECK(!auditXhciDmaPointers(0x80001020ull, 0x80002000ull, 0x80003000ull, 0u).dcbaapOk);
    CHECK(!auditXhciDmaPointers(0x80001000ull, 0x80002010ull, 0x80003000ull, 0u).erstbaOk);
    CHECK(!auditXhciDmaPointers(0x80001000ull, 0x80002000ull, 0x80003000ull, 0x40004001ull).crcrOk);
    CHECK(!auditXhciDmaPointers(0x80001000ull, 0x80002000ull, 0x80003000ull, 0x0000001000000001ull).crcrOk);
    CHECK(!auditXhciDmaPointers(0x80001000ull, 0x80002000ull, 0x40003000ull, 0u).erdpOk);
    CHECK(!auditXhciDmaPointers(0x80001000ull, 0x80002000ull, 0ull, 0u).erdpOk);
    CHECK(inSmmuIdentityWindow(dma_bounds::kSmmuIdentityLimit - 4096u, 4096u));
    CHECK(!inSmmuIdentityWindow(dma_bounds::kSmmuIdentityLimit - 4096u, 8192u));
  }

  // 3. 427-slot PianoXhciHost A2 vtable & <220B IOLog invariants.
  {
    CHECK(XhciA2AbiContract::checkVtableInvariants(427u, 3u, 3976u, 0u, 292u, 419u, 421u));
    CHECK(!XhciA2AbiContract::checkVtableInvariants(428u, 3u, 3976u, 0u, 292u, 419u, 421u));
    CHECK(!XhciA2AbiContract::checkVtableInvariants(427u, 4u, 3976u, 0u, 292u, 419u, 421u));
    CHECK(!XhciA2AbiContract::checkVtableInvariants(427u, 3u, 3984u, 1u, 292u, 419u, 421u));
    CHECK(!XhciA2AbiContract::checkVtableInvariants(427u, 3u, 3976u, 0u, 293u, 419u, 421u));
    CHECK(XhciA2AbiContract::ioLogWithinLimit(219));
    CHECK(!XhciA2AbiContract::ioLogWithinLimit(220));
  }
}

#ifdef TEST_PATCHED_XHCI
void testPatchedReg64HighAddrOrder()
{
  struct Access {
    char kind;
    uint64_t offset;
    uint32_t value;
    bool operator==(const Access &o) const { return kind == o.kind && offset == o.offset && value == o.value; }
  };
  struct Regs {
    std::map<uint64_t, uint32_t> words;
    std::vector<Access> trace;
    uint32_t load(uint64_t offset)
    {
      const uint32_t v = words[offset];
      trace.push_back({'r', offset, v});
      return v;
    }
    void store(uint64_t offset, uint32_t value)
    {
      words[offset] = value;
      trace.push_back({'w', offset, value});
    }
    void barrier() { trace.push_back({'b', 0, 0}); }
  };
  Regs r;
  constexpr uint64_t dcbaa = 0x00000008c0001000ull;
  CHECK(pianousbhost::inSmmuIdentityWindow(dcbaa, 4096u));
  CHECK(pianousbhost::requiresHiLo64Write(dcbaa));
  pianoxhci::write64(r, 0x30, dcbaa);
  const std::vector<Access> want = {{'w', 0x34, 0x00000008u}, {'b', 0, 0}, {'w', 0x30, 0xc0001000u}, {'b', 0, 0}};
  CHECK(r.trace == want);
  CHECK(pianoxhci::read64(r, 0x30) == dcbaa);
}
#endif

}   // namespace

int main()
{
  testNubPowerProfiles();
  testPeripheralEnumerationStateMachine();
  testIrqDeliveryAndSmmuDmaBounds();
#ifdef TEST_PATCHED_XHCI
  testPatchedReg64HighAddrOrder();
#endif
  std::printf("%s: test_xhci_peripherals_power_host\n", failures ? "FAILED" : "ok");
  return failures ? 1 : 0;
}
