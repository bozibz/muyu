// SPDX-License-Identifier: BSD-2-Clause-Patent
// Controller integration with synthetic EDIDs and fault-injected board hooks.
#define PIANO_DP_FAKE_HW 1
#include "DpFakeHw.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>

using namespace pianodp;
namespace {
constexpr AltModeEvent port{kDpSvid, 0, 0, kOriNormal, kMuxDp4Lane, kPinC, 1, 0, 0};

static void configure(DpController &c, FakeDpHardware &h) {
    c.configure(3, h.makeWcdIo(), h.makeAuxBus(), h.makePhyOps(), h.makeVoteOps(), h.makeScanoutOps());
    c.setHotplugCb(FakeDpHardware::hotplugCb, &h);
}
static void assertIdle(const DpController &c, const FakeDpHardware &h) {
    const auto &s = c.status();
    assert(!s.dpActive && !s.activeModeValid && !s.trained && !s.dpuActive && !s.hotplugReported);
    assert(!s.edidBytes && !s.edid.valid && !s.edid.modeCount && !s.activeMode.pixelClockKhz);
    assert(!s.sinkCount && !s.dpcdOk && !s.linkRateKhz && !s.linkLanes && !c.activeClockLimit());
    assert(!h.hotplugConnected && !h.dpuRunning && !h.phySuppliesOn && !h.wcdSupplyOn);
    assert(!h.mdssGdscOn && !h.usbGdscOn && !h.auxClkOn && !h.linkClkOn && !h.pixelClkOn);
    assert(!h.phyBiasOn && !h.phyPllLocked && !h.phyLanesOn && !h.dscFecWrites);
}

static void shortDescriptors() {
    // A single SVD is the only timing provided by each fixture. Native
    // bit variants must not alias high-numbered VICs onto legacy ones.
    constexpr uint8_t ids[] = {1,2,3,4,16,17,18,19,31,32,33,34,41,47,60,61,62,63,64,93,94,95,96,97};
    unsigned valid = 0;
    for (unsigned i=0; i<256; ++i) {
        const uint8_t svd = static_cast<uint8_t>(i);
        const bool native = i >= 129 && i <= 192;
        const unsigned vic = native ? i - 128 : i;
        bool known = false;
        for (uint8_t id : ids) known |= id == vic;
        FakeDpHardware h;
        h.setVideoBlock(&svd,1);
        EdidInfo e;
        assert(parseEdid(h.edid,256,e) && e.valid && e.modeCount == unsigned(known));
        if (!known) continue;
        ++valid;
        const auto &m=e.modes[0];
        assert(!m.isDetailed && m.preferred == native && e.audioLpcm48k);
        assert((modeMilliHz(m)+500)/1000==m.refreshHz);
        assert(modeFitsLink(m,4,540000));
        if (vic==4) assert(m.pixelClockKhz==74250 && m.hFrontPorch==110 && m.vFrontPorch==5);
        if (vic==16) assert(sameTiming(m,default1080p60()));
        if (vic==97) assert(m.pixelClockKhz==594000 && m.hActive==3840 && m.hFrontPorch==176);
    }
    assert(valid==43);
    FakeDpHardware h;
    EdidInfo e;
    const uint8_t same[] = {16, 144, 16, 4};
    h.setVideoBlock(same,sizeof same,true);
    assert(parseEdid(h.edid,256,e) && e.modeCount==2 && e.modes[0].isDetailed && e.modes[0].preferred);
    h.edid[126] = 0;
    h.checksum(h.edid);
    assert(parseEdid(h.edid,256,e) && e.modeCount==1 && !e.audioSupported);
    h.setVideoBlock(same,sizeof same);
    h.edid[128+2]++; // valid leading video block, then an overrun
    h.edid[128+9+sizeof same] = 0x41;
    h.checksum(h.edid+128);
    assert(parseEdid(h.edid,256,e) && !e.modeCount && !e.audioSupported);
    h.setVideoBlock(same,sizeof same);
    h.edid[128+8] = 0xe4; // Y420-only video data block, not an RGB SVD list
    h.edid[128+9] = 0x0e;
    h.checksum(h.edid+128);
    assert(parseEdid(h.edid,256,e) && !e.modeCount && e.audioLpcm48k);
    h.setVideoBlock(ids,sizeof ids);
    assert(parseEdid(h.edid,256,e) && e.modeCount==kMaxModes);
    DpTiming best;
    assert(pickBestMode(&e,4,540000,best) && best.hActive==3840 && best.refreshHz==60);
    assert(pickBestMode(&e,1,162000,best) && best.pixelClockKhz<=maxPclkForLink(162000,1));
    h.failEdidSegment=true;
    uint8_t buf[128];
    assert(!auxReadEdidBlock(h.makeAuxBus(),2,buf) && !h.edidAuxReads);
    assert(!auxReadEdidBlock(h.makeAuxBus(),4,buf));
    assert(sinkCount(0x40)==0 && sinkCount(0x80)==64 && sinkCount(0xff)==127);
}

static void budgets() {
    constexpr uint8_t svds[] = {97,95,16,4,1};
    unsigned n = 0;
    for (uint8_t vic : svds) for (unsigned limit : {1u,2u,4u}) for (unsigned pin : {3u,4u,5u})
        for (unsigned speed : {6u,10u,20u,30u}) for (unsigned orientation : {0u,1u}) {
            FakeDpHardware h;
            h.setValidDpcd14(static_cast<uint8_t>(speed),static_cast<uint8_t>(limit));
            h.setVideoBlock(&vic,1);
            DpController c;
            configure(c,h);
            auto alt=port;
            alt.orientation=static_cast<uint8_t>(orientation);
            alt.pinAssign=static_cast<uint8_t>(pin);
            alt.muxCtrl=pin==4u?kMuxUsb3Dp:kMuxDp4Lane;
            const unsigned lanes=limit==4 && pin==4 ? 2 : limit;
            const unsigned maxRate=speed==6?162000:speed==10?270000:540000;
            const unsigned pclk=vic==97?594000:vic==95?297000:vic==16?148500:vic==4?74250:25175;
            const bool fits=pclk*3150ULL<=maxRate*lanes*1000ULL;
            assert(c.handleAltModeEvent(alt)==fits);
            if (fits) {
                assert(c.status().activeMode.pixelClockKhz==pclk && c.status().linkLanes==lanes);
                assert(c.status().linkRateKhz<=maxRate && c.status().reverse==orientation && h.hotplugConnected);
                assert(c.canScanOut(c.status().activeMode) && c.activeClockLimit()>=pclk);
                auto changed=c.status().activeMode;
                changed.hSyncNeg^=1;
                assert(!c.canScanOut(changed) && !c.switchMode(changed));
                assert(h.dpuStarts==1 && !h.dpuStops && h.hotplugEvents==1);
            } else {
                assertIdle(c,h);
                assert(!h.dpuStarts && !h.auxWrites);
            }
            ++n;
        }
    assert(n==360);
}

static void failures() {
    for (unsigned i=0; i<20; ++i) {
        FakeDpHardware h;
        h.setValidDpcd14();
        h.setValidEdid1080p60();
        auto votes=h.makeVoteOps();
        auto scan=h.makeScanoutOps();
        auto phy=h.makePhyOps();
        auto reject=[](void *,bool on)->int { return on ? -1 : 0; };
        switch(i) {
            case 0: h.wcdFailSupply=true;break;
            case 1: h.wcdFailReset=true;break;
            case 2: h.wcdFailI2c=true;break;
            case 3: votes.setPhySupplies=reject;break;
            case 4: votes.setUsbPhyGdsc=reject;break;
            case 5: votes.setMdssGdsc=reject;break;
            case 6: votes.setAuxClk=reject;break;
            case 7: phy.writeAuxCfg=[](void *,uint16_t,uint8_t){return -1;};break;
            case 8: h.dpcd[1]=0xff;break;
            case 9: h.failEdidReads=true;break;
            case 10: h.phyFailPllLock=true;break;
            case 11: votes.setLinkClks=reject;break;
            case 12: h.phyFailSwing=true;break;
            case 13: h.denyDpcdAddress=kDpcdTrainPatSet;h.denyDpcdValue=0;break;
            case 14: h.denyDpcdAddress=kDpcdTrainLane0Set;break;
            case 15: h.forceAlwaysEqFail=true;break;
            case 16: h.pixelClkFailures=1;break;
            case 17: h.scanoutFailures=1;break;
            case 18: scan.start=nullptr;break;
            case 19: h.denyDpcdAddress=kDpcdMainLinkCoding;break;
        }
        DpController c;
        c.configure(3,h.makeWcdIo(),h.makeAuxBus(),phy,votes,scan);
        c.setHotplugCb(FakeDpHardware::hotplugCb,&h);
        assert(!c.handleAltModeEvent(port));
        assertIdle(c,h);
        assert(!h.hotplugEvents && !c.switchMode(default1080p60()));
        if (i==17) assert(h.dpuStarts==1 && h.dpuStops==1);
        if (i==18) assert(!h.wcdWrites && !h.auxReads);
    }
}

static void interruptsAndRecovery() {
    FakeDpHardware h;
    h.setValidDpcd14();
    h.dpcd[5]=1;
    const uint8_t both[]={4,16};
    h.setVideoBlock(both,2);
    DpController c;
    configure(c,h);
    auto invalid=port;
    invalid.portIdx=1;
    assert(!c.handleAltModeEvent(invalid));
    invalid=port; invalid.orientation=kOriNone;
    assert(!c.handleAltModeEvent(invalid));
    invalid=port; invalid.pinAssign=kPinD;
    assert(!c.handleAltModeEvent(invalid));
    assert(!h.ucsiSentCount && !h.wcdWrites && !h.auxReads);
    assert(c.handleAltModeEvent(port));
    auto irq=port;irq.hpdIrq=1;
    const auto oldReads=h.edidAuxReads;
    DpTiming hd{};
    assert(ctaTiming(4,hd));
    h.scanoutFailures=1;
    assert(!c.switchMode(hd));
    assert(c.canScanOut(default1080p60()) && h.lastPclkHalfKhz==74250 && h.dpuRunning);
    assert(h.hotplugEvents==1);
    assert(c.switchMode(hd) && c.canScanOut(hd));
    for (unsigned i=0;i<100;++i) assert(c.handleAltModeEvent(irq));
    assert(h.edidAuxReads==oldReads && h.ucsiSentCount==1 && h.hotplugEvents==1);
    assert(c.canScanOut(hd));
    h.downstreamChanged=true;
    h.setVideoBlock(both+1,1);
    assert(c.handleAltModeEvent(irq));
    assert(h.edidAuxReads>oldReads && !c.canPublish(hd) && c.canScanOut(default1080p60()));
    assert(h.hotplugEvents==3);
    h.failSinkCount=true;
    assert(!c.handleAltModeEvent(irq));
    assertIdle(c,h);
    h.failSinkCount=false;
    assert(c.handleAltModeEvent(port) && h.dpuRunning);
    h.failEdidReads=true;
    assert(!c.handleAltModeEvent(irq));
    assertIdle(c,h);
    h.failEdidReads=false;
    assert(c.handleAltModeEvent(port) && c.canScanOut(default1080p60()));
}

static void releaseRetry() {
    using R = FakeDpHardware::RejectRelease;
    for (R denied : {R::Pixel,R::Link,R::Phy,R::Aux,R::Mdss,R::Usb,R::Supplies,R::Switch}) {
        FakeDpHardware h;
        h.setValidDpcd14();
        h.setValidEdid1080p60();
        h.scanoutFailures = 1;
        h.rejectRelease = denied;
        DpController c;
        configure(c,h);
        assert(!c.handleAltModeEvent(port));
        assert(c.status().cleanupPending && !c.status().trained && !c.activeClockLimit());
        assert(!h.hotplugEvents && !h.dpuRunning);
        assert(h.wcdSupplyOn && (denied == R::Switch || h.phySuppliesOn));
        assert(h.pixelClkOn == (denied == R::Pixel));
        assert(h.linkClkOn == (denied <= R::Link));
        assert(h.phyBiasOn == (denied <= R::Phy));
        assert(h.auxClkOn == (denied <= R::Aux));
        assert(h.mdssGdscOn == (denied <= R::Mdss));
        assert(h.usbGdscOn == (denied <= R::Usb));
        char status[512]{};
        assert(formatStatus(status, sizeof status, c.status()) && strstr(status,"cleanup=1"));
        // A second HPD notification may retry only the failed release.
        const auto auxReads=h.auxReads, claims=h.ucsiSentCount;
        assert(!c.handleAltModeEvent(port) && c.status().cleanupPending);
        assert(h.auxReads==auxReads && h.ucsiSentCount==claims && h.dpuStarts==1);
        h.rejectRelease=R::None;
        assert(c.handleAltModeEvent(port) && !c.status().cleanupPending);
        assert(h.hotplugEvents==1 && h.dpuRunning && c.canScanOut(default1080p60()));
    }
}
} // namespace

int main() {
    shortDescriptors();
    budgets();
    failures();
    interruptsAndRecovery();
    releaseRetry();
    puts("DP mode selection: 256 SVD encodings, 360 link cases, 20 startup faults, 8 release faults, 100 healthy IRQs and recovery passed");
}
