// SPDX-License-Identifier: BSD-2-Clause-Patent
// The full software path from SPI data and the independent MPF1 mailbox to
// the same tracker that backs MuyuPenService. Synthetic frames only.
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <vector>
#include "PenWire.h"
#include "TouchHelpers.h"
#include "TouchNative.h"
#include "../../../../../userland/stylus/PenForce.h"

using namespace muyutouch::stylus;
using namespace muyutouch::stylus::o81;
using Frame = std::array<uint8_t, 5433>;
using Force = std::array<uint8_t, 24>;
constexpr Firmware firmware{0x598f, 0x11, 1};
constexpr uint64_t ms = 1000000;

static Frame panel(unsigned n, bool hover, bool visible = true, int dx = 0, int dy = 0)
{
    Frame data{};
    uint8_t *h = data.data() + 257;
    h[24] = 4;
    h[25] = 2;
    h[56] = 29;
    storeWord(h+2, n, 2);
    storeWord(h+8, 0x509, 4);
    storeWord(h+16, ~0x509u, 4);
    storeWord(h+28, n/4, 2);
    storeWord(h+44, 5176, 2);
    storeWord(h+46, 5176, 2);
    storeWord(h+52, 240, 2);
    auto *p = h+64;
    p[7] = 12; p[8] = 40; p[9] = 60; p[10] = 8;
    p[11] = 1 + n%4;
    storeWord(p+2, n, 2);
    storeWord(p+12, 1200, 2);
    p[15] = 0xff;
    p[16] = hover;
    p[18] = 2;
    storeWord(p+20, 285, 2);
    storeWord(p+26, 174, 2);
    storeWord(h+5168, 285, 2);
    storeWord(h+5170, 174, 2);
    if (visible) {
        for (int d = -1; d <= 1; ++d) {
            const unsigned v = d ? 400 : 1800;
            storeWord(h+100+2*((12+d)*12+5),v,2);
            storeWord(h+1060+2*(4*60+24+d),v,2);
            storeWord(h+2020+2*((12+d+dx)*12+5),v,2);
            storeWord(h+2980+2*(4*60+24+d+dy),v,2);
        }
    }
    unsigned sum = 0;
    for (size_t i = 20; i < 5176; i += 2) sum += unsigned(h[i]) | unsigned(h[i+1])<<8;
    storeWord(h+4, 0u-sum, 2);
    storeWord(h+12, ~(0u-sum), 2);
    return data;
}

static Force pressure(uint64_t session, unsigned type, uint64_t at, unsigned value) {
    Force b{'M','P','F',1,uint8_t(type),5};
    storeWord(b.data()+6,value,2);
    storeWord(b.data()+8,session,8);
    storeWord(b.data()+16,at,8);
    return b;
}

struct Stroke {
    Mailbox box{};
    Motion m{};
    PenTracker tracker{};
    std::vector<PenEvent> events{};
    uint64_t now = 1;
    void enter(unsigned type) {
        assert(box.open(box.revision,type,now));
        assert(m.start(box.session,type));
    }
    void emit(PenEvent e) { events.push_back(e); }
    void move(PenSample s) {
        tracker.frame(s,now/ms,500,[this](PenEvent e){ emit(e); });
    }
    void leave() { tracker.leave([this](PenEvent e){ emit(e); }); }
    void close() { leave(); tracker.forgetClicks(); box.revoke(); m.stop(); }
    void post(uint64_t t, unsigned v) {
        const auto data = pressure(box.session,box.type,t,v);
        assert(box.submit(data.data(), data.size(), t));
    }
    void tick(uint64_t t) {
        now = t;
        m.tick(box.session,box.take(),now,[this](PenSample s){ move(s); },[this]{ leave(); });
    }
    Result frame(uint64_t t, const Frame &f, const uint8_t *peek = nullptr, unsigned rotation = 0) {
        tick(t);
        return m.frame(box.session, firmware, f.data(), f.size(), peek, now, now, rotation,
                       [this](PenSample s){ move(s); },[this]{ leave(); });
    }
};

static void pressureContract() {
    Mailbox box{};
    assert(!box.open(0,1,1) && !box.open(1,0,1) && !box.open(1,3,1));
    assert(box.open(1,1,100) && !box.open(1,1,101));
    const auto ok = pressure(1,1,150,8191);
    for (size_t n = 0; n <= ok.size()+1; ++n) {
        if (n!=ok.size()) assert(!box.submit(ok.data(), n, 199));
    }
    for (unsigned i : {0,1,2,3,4,5,8,15,23}) {
        auto bad=ok;
        bad[i] ^= 1;
        assert(!box.submit(bad.data(),bad.size(),199));
    }
    assert(!box.submit(nullptr,24,188));
    assert(!box.submit(ok.data(),24,149));
    assert(!box.submit(ok.data(),24,150+kForceAgeNs));
    assert(!box.submit(pressure(1,1,99,8).data(),24,150));
    assert(!box.submit(pressure(1,1,150,8192).data(),24,150));
    assert(box.submit(ok.data(),24,151));
    assert(!box.submit(ok.data(),24,152));
    box.revoke();
    assert(!box.take().sampleNs && !box.open(1,1,200));
    assert(box.open(2,2,200));
    assert(!box.submit(pressure(1,2,201,1000).data(),24,201));
    assert(!box.submit(pressure(2,1,201,1000).data(),24,201));
    assert(box.submit(pressure(2,2,201,16383).data(),24,201));
    assert(!box.submit(pressure(2,2,202,16384).data(),24,202));
    assert(box.take().value==16383 && box.take().value==0);
    box.revision=UINT64_MAX;
    box.revoke();
    assert(!box.open(UINT64_MAX,1,220));
}

static void switchOrder() {
    for (auto code : {NVT_ERR_BUS,NVT_ERR_TIMEOUT,NVT_ERR_FW,NVT_ERR_CHIP,0}) {
        ScanPlan budget{};
        assert(budget.begin(7,1) && !budget.begin(7,2));
        budget.result(code,5);
        assert(!budget.begin(7,254));
        if (code==NVT_ERR_BUS || code==NVT_ERR_TIMEOUT) {
            assert(budget.waitMs(250,50)==5 && budget.waitMs(250,2)==2);
            assert(budget.begin(7,255) && budget.attempts==2);
            budget.result(code,300);
        }
        assert(!budget.begin(7,99999999) && !budget.retryAt);
        assert(budget.begin(8,100000000) && budget.attempts==1);
        budget.result(NVT_ERR_TIMEOUT,100000001);
        assert(budget.begin(9,100000002) && budget.attempts==1 && !budget.retryAt);
    }
    Scanner scan{};
    std::vector<int> log;
    bool offError=false, onError=false, switchError=false;
    auto enable = [&](bool on){log.push_back(on?4:0);return (on?onError:offError)?-5:0;};
    auto select = [&](unsigned t){log.push_back(10+int(t));return switchError?-110:0;};
    assert(scan.configure(9,enable,select)==NVT_ERR_PARAM && log.empty());
    assert(!scan.configure(1,enable,select) && scan.applied==1);
    assert(!scan.configure(1,enable,select));
    assert((log==std::vector<int>{4,11}));
    log.clear();
    assert(!scan.configure(2,enable,select) && (log==std::vector<int>{0,4,12}));
    log.clear();
    offError=true;
    assert(scan.configure(1,enable,select)==-5 && scan.uncertain && !scan.applied);
    offError=false;
    switchError=true;
    assert(scan.configure(1,enable,select)==-110 && !scan.uncertain && !scan.applied);
    assert((log==std::vector<int>{0,0,4,11,0}));
    log.clear();
    onError=true;
    offError=true;
    assert(scan.configure(2,enable,select)==-5 && scan.uncertain);
    onError=offError=switchError=false;
    assert(!scan.configure(1,enable,select) && (log==std::vector<int>{4,0,0,4,11}));
    scan.reset(false);
    log.clear();
    assert(!scan.configure(1,enable,select) && (log==std::vector<int>{0,4,11}));
}

static void fullPath(unsigned type, unsigned rotation) {
    Stroke s;
    s.enter(type);
    const int full = type==1?8191:16383;
    s.post(20*ms,full);
    auto first = panel(65535,true);
    assert(s.frame(21*ms,first,first.data()+257,rotation)==Result::pen && s.events.empty());
    assert(s.frame(22*ms,first)==Result::changed && s.events.empty());
    auto second = panel(65536,false);
    assert(s.frame(25*ms,second,nullptr,rotation)==Result::pen && s.tracker.isDown());
    assert(s.events.size()==2 && s.events[0].kind==PenEvent::Enter && s.events[1].kind==PenEvent::Down);
    const auto point = s.events.back().sample.point;
    assert(s.events.back().sample.axes.pressure==16383 && s.m.withRing==2);
    assert(point.x==((rotation==2 || rotation==3)?31999-13080:13080));
    assert(point.y==((rotation==0 || rotation==2)?21359-6700:6700));
    // A renewal was enqueued within the 50 ms lease. Running the worker
    // just after the old deadline must not split this stroke.
    s.post(69*ms,700);
    s.tick(70*ms);
    assert(s.tracker.isDown() && s.events.size()==2);
    assert(s.m.pair.waitMs(70*ms,100)==49);
    assert(s.m.pair.waitMs(118*ms+100,100)==1 && s.m.pair.waitMs(71*ms,2)==2);
    s.frame(71*ms,panel(1,false),nullptr,rotation);
    assert(s.events.back().kind==PenEvent::Drag);
    assert(s.events.back().sample.axes.pressure==(type==1?1400:700));
    // A burst of two writes must keep the zero-pressure edge.
    s.post(72*ms,0); s.post(73*ms,400);
    s.tick(74*ms);
    assert(s.events.back().kind==PenEvent::Up && s.events.back().sample.axes.pressure==0);
    s.frame(75*ms,panel(2,false));
    assert(s.events.back().kind==PenEvent::Down);
    s.frame(78*ms,panel(3,true));
    assert(s.events.back().kind==PenEvent::Up);
    assert(!s.tracker.isDown() && s.tracker.isNear());
    s.frame(82*ms,panel(4,false));
    assert(!s.tracker.isDown());
    s.post(83*ms,800);
    s.frame(85*ms,panel(5,false));
    assert(s.tracker.isDown());
    s.tick(133*ms);
    assert(!s.tracker.isNear() && s.events.back().kind==PenEvent::Leave);
    assert(s.events[s.events.size()-2].kind==PenEvent::Up);
    s.close();
}

static void expiryAndInvalidation() {
    Stroke s;
    s.enter(1);
    s.frame(95*ms,panel(110,false));
    s.frame(189*ms,panel(121,false));
    assert(!s.tracker.isNear()); // two distant noise spikes
    auto f=panel(122,false);
    f.back()^=1;
    assert(s.frame(191*ms,f)==Result::badChecksum);
    assert(!s.tracker.isNear());
    assert(s.frame(193*ms,panel(123,true),f.data()+257)==Result::changed);
    assert(!s.tracker.isNear());
    for (unsigned n=0;n<10;++n) {
        auto scan=panel(124+n,true);
        s.frame((195+4*n)*ms,scan,scan.data()+257);
    }
    assert(s.tracker.isNear() && !s.tracker.isDown());
    assert(s.events.back().kind==PenEvent::Move && s.events.size()==10);
    s.frame(235*ms,panel(134,true,false));
    assert(!s.tracker.isNear() && s.events.back().kind==PenEvent::Leave);
    s.post(236*ms,507);
    const auto token=s.box.session;
    s.close();
    s.enter(1);
    assert(s.box.session!=token);
    s.frame(237*ms,panel(0,false));s.frame(241*ms,panel(1,false));
    assert(!s.tracker.isDown());
    s.tick(341*ms);
    assert(!s.tracker.isNear());
    unsigned emitted=0;
    assert(s.m.frame(token,firmware,f.data(),f.size(),nullptr,342*ms,342*ms,0,
                     [&](PenSample){ ++emitted; },[&]{ ++emitted; })==Result::changed && !emitted);
    s.close();
}

static void isolatedTap() {
    for (unsigned type : {1u,2u}) {
        for (int mode=0; mode<6; ++mode) {
            Stroke s;
            s.enter(type);
            if (mode!=1) s.post(1*ms,mode==2 ? 0 : 732);
            auto one=panel(1,mode==3);
            if (mode==4) {
                auto *h=one.data()+257;
                std::memset(h+2020, 0, 1920);
                uint32_t sum=0;
                for (unsigned j=20;j<5176;j+=2) sum+=u16(h+j);
                storeWord(h+4,0u-sum,2);
                storeWord(h+12,~(0u-sum),2);
            }
            const uint64_t t=mode==5 ? 21*ms : 5*ms;
            assert(s.frame(t,one)==Result::pen);
            if (mode==0) {
                assert(s.tracker.isDown() && s.events.size()==2);
                s.post(t+ms,0);
                s.tick(t+ms);
                assert(!s.tracker.isDown() && s.events.back().kind==PenEvent::Up);
            } else assert(s.events.empty());
            s.close();
            assert(s.events.size()==(mode==0 ? 4u : 0u));
        }
    }
}

static void delayedWorker() {
    for (unsigned type : {1u, 2u}) for (unsigned rotation=0; rotation<4; ++rotation) {
        for (unsigned lag=1; lag<=16; ++lag) {
            for (uint64_t boundary : {kForceAgeNs-1, kForceAgeNs, kForceAgeNs+1}) {
                Stroke s;
                s.enter(type);
                s.post(2*ms,421);
                s.frame(3*ms,panel(1,false),nullptr,rotation);
                assert(s.tracker.isDown());
                const auto old=s.events.back().press;
                const auto arrived=2*ms+boundary;
                s.post(arrived,263);
                // Expiry is relative to notification arrival. A late pump
                // must not either join separate strokes or swallow a tap.
                s.frame(arrived+lag*ms,panel(2,false),nullptr,rotation);
                assert(s.tracker.isDown());
                if (boundary<kForceAgeNs) {
                    assert(s.events.size()==3 && s.events.back().kind==PenEvent::Drag);
                    assert(s.events.back().press==old);
                } else {
                    assert(s.events.size()==6);
                    assert(s.events[2].kind==PenEvent::Up && s.events[2].press==old);
                    assert(!s.events[2].sample.axes.pressure && !s.events[2].clicks);
                    assert(s.events[3].kind==PenEvent::Leave && s.events[4].kind==PenEvent::Enter);
                    assert(s.events[5].kind==PenEvent::Down && s.events[5].press!=old && s.events[5].clicks==1);
                }
                s.close();
            }
            Stroke s;
            s.enter(type);
            s.post(2*ms,421);
            s.frame(3*ms,panel(1,false),nullptr,rotation);
            s.post(49*ms,0);
            s.post(50*ms,490);
            s.frame((52+lag)*ms,panel(2,false),nullptr,rotation);
            assert(s.tracker.isDown() && s.events.size()==4);
            assert(s.events[2].kind==PenEvent::Up && !s.events[2].sample.axes.pressure);
            assert(s.events[3].kind==PenEvent::Down && s.events[3].press!=s.events[2].press);
            s.close();
        }
        Stroke stale;
        stale.enter(type);
        stale.post(2*ms,410);
        stale.frame(3*ms,panel(1,false));
        stale.post(53*ms,413);
        stale.tick(103*ms); // queued value has itself reached 50 ms
        assert(!stale.tracker.isNear() && stale.events.size()==4);
        stale.frame(104*ms,panel(2,false));
        stale.frame(108*ms,panel(3,false));
        assert(stale.tracker.isNear() && !stale.tracker.isDown());
        stale.close();
        // A zero-pressure notification can trigger UP without another
        // panel scan. It must not restart the panel proximity timeout.
        Stroke lift;
        lift.enter(type);
        lift.post(2*ms,500);
        lift.frame(3*ms,panel(1,false),nullptr,rotation);
        lift.post(43*ms,421); lift.tick(44*ms);
        lift.post(91*ms,0); lift.tick(91*ms);
        assert(lift.tracker.isNear() && !lift.tracker.isDown());
        assert(lift.m.pair.waitMs(91*ms,100)==12 && lift.m.pair.waitMs(91*ms,6)==6);
        assert(lift.m.pair.waitMs(102*ms+1,100)==1 && lift.m.pair.waitMs(102*ms,0)==0);
        lift.tick(103*ms);
        assert(!lift.tracker.isNear() && lift.events.size()==4);
        assert(lift.events[2].kind==PenEvent::Up && lift.events[3].kind==PenEvent::Leave);
        lift.close();
    }
}

static void overlapAndLift() {
    using namespace muyutouch;
    constexpr auto allow=MUYU_PEN_PALM_ALLOW, suppressed=MUYU_PEN_PALM_SUPPRESS;
    static nvt_touch_core core{};
    nvt_touch_reset(&core);
    nvt_contact contacts[NVT_SLOTS]{};
    std::array<int16_t,NVT_NODES> matrix{};
    const auto process=[&] {
        return nvt_touch_process_dt(&core,matrix.data(),NVT_FRAME_TYPE_DIFF,8333,contacts,NVT_SLOTS);
    };
    assert(nvt_touch_process_dt(&core,matrix.data(),NVT_FRAME_TYPE_BASELINE,8333,contacts,NVT_SLOTS)==-1);
    MuyuPenPalmGate g{};
    // An old routed touch is cancelled exactly once. A valid, quiet
    // matrix during suppression must re-arm the first post-tail tap.
    assert(cancelFingersOnPen(g,true,false,100));
    assert(!cancelFingersOnPen(g,false,true,101));
    assert(g.cancel_count==1 && g.wait_for_lift);
    muyu_pen_palm_gate_pen(&g,0,103);
    assert(process()==0 && fingerGate(g,core,0,false,104)==suppressed && !g.wait_for_lift);
    assert(fingerGate(g,core,1,false,351)==allow);
    // A new contact before the tail ends must be retained even when
    // not yet visible to HID. Noise and residual signal do not prove lift.
    muyu_pen_palm_gate_reset(&g);
    assert(!cancelFingersOnPen(g,false,false,410));
    muyu_pen_palm_gate_pen(&g,0,420);
    nvt_touch_set_fast_peak(&core,-1);
    matrix[19*60+25]=900; matrix[19*60+26]=600;
    matrix[20*60+25]=800; matrix[20*60+26]=550;
    assert(process()==0 && fingerGate(g,core,0,false,659)==suppressed && g.wait_for_lift);
    assert(process()==1 && fingerGate(g,core,1,false,660)==suppressed);
    nvt_touch_clear_slots(&core);
    matrix.fill(900);
    assert(process()==0 && core.noise_spike_frames && fingerGate(g,core,0,false,672)==suppressed);
    matrix.fill(0);
    matrix[100]=NVT_NOISE_THRESHOLD;
    assert(process()==0 && fingerGate(g,core,0,false,680)==suppressed);
    assert(fingerGate(g,core,1,false,685)==suppressed);
    matrix.fill(0);
    assert(process()==0 && fingerGate(g,core,0,false,690)==allow);
    assert(!g.wait_for_lift && fingerGate(g,core,1,false,700)==allow);

    // Both edges are staged but the logical router is already idle.
    // Nothing ever reached the wire, so no cancellation may be fabricated.
    NativeRouter router{};
    NativeOut out{};
    ReportPacer pacer{};
    NativeContact touch{1,false,5000,6000};
    nativeUpdate(router,&touch,1,kPanelW,kPanelH,out);
    assert(out.count==1);
    pacer.enqueueReport(out.report[0],1,700);
    nativeUpdate(router,nullptr,0,kPanelW,kPanelH,out);
    assert(out.count==1 && nativeIdle(router));
    pacer.enqueueReport(out.report[0],1,800);
    assert(cancelFingersOnPen(g,!nativeIdle(router),pacer.hasPending(),710));
    pacer.clearPending();
    uint8_t cancel[kScreenReportBytes]{}, lift[kScreenReportBytes]{};
    assert(!pacer.buildCancelFromWire(cancel,lift));
    assert(!cancelFingersOnPen(g,false,true,720));
    assert(!g.wait_for_lift);
}

static void orientationAndTilt() {
    const auto basic = MUYU_PEN_MODEL_M80P;
    const auto pro = MUYU_PEN_MODEL_P81C;
    for (int sign : {-1, 1}) {
        for (auto model : {basic,pro}) {
            const int knotsA[] = {0,450,740,960,1140};
            const int knotsB[] = {0,240,420,560,660};
            const int *knots = model == pro ? knotsB : knotsA;
            for (int i = 0; i < 5; ++i)
                assert(angleDegrees(sign*knots[i],model)==sign*i*15);
            int previous=0;
            for (int i=0; i<=32768; ++i) {
                const int raw=angleDegrees(sign*i,model);
                const int out=clamp<int>(raw,-60,60);
                assert(raw*sign>=0 && raw*sign<=70 && out*sign>=previous);
                previous=out*sign;
            }
        }
        assert(angleDegrees(sign*449,basic)==sign*14);
        assert(angleDegrees(sign*1260,basic)==sign*69);
        assert(angleDegrees(sign*749,pro)==sign*69 && angleDegrees(sign*750,pro)==sign*68);
    }
    assert(angleDegrees(INT32_MIN,basic)==-69 && angleDegrees(INT32_MAX,pro)==68);
    Estimate e{{5000,1000,10,2,true},{8000,1000,14,3,true},
               {5740,1000,11,2,true},{7040,1000,12,3,true}};
    RingHistory previous{};
    auto v=pose(e,basic,false,&previous);
    assert(v.valid && v.tiltValid && v.tiltX==30 && v.tiltY==-45);
    assert(v.x==4971 && v.y==8051);
    e.ringX.position=4000;
    assert(pose(e,basic,false,&previous).tiltX==30); // isolated >50 px jump
    e.ringX.position=5740;
    assert(pose(e,basic,false,&previous).tiltX==30); // no delayed replay of the spike
    v=pose(e,basic,true,&previous);
    assert(v.valid && !v.tiltValid && !v.tiltX && !v.tiltY && !previous.valid);
    e.ringX.position=5420;
    e.ringY.position=7340;
    v=pose(e,pro,false);
    assert(v.tiltX==30 && v.tiltY==-60 && v.x==4975 && v.y==8060);
    e.y.node=0;
    assert(!pose(e,pro,false).tiltValid);
    e.y.node=59;
    assert(!pose(e,pro,false).tiltValid);
    e.y.node=10;
    e.ringX.valid=false;
    assert(!pose(e,basic,false).tiltValid && pose(e,basic,false).valid);
    for (unsigned rot=0;rot<4;++rot) {
        Stroke s;
        s.enter(1);
        s.post(1*ms,1000);
        s.frame(2*ms,panel(1,false,true,1,-1),nullptr,rot);
        s.frame(6*ms,panel(2,false,true,1,-1),nullptr,rot);
        const auto &sample=s.events.back().sample;
        assert(s.tracker.isDown() && sample.axes.pressure==2000);
        assert((sample.axes.tiltX>0)==(rot==2 || rot==3));
        assert((sample.axes.tiltY<0)==(rot==0 || rot==2));
        assert(sample.axes.tiltX!=0 && sample.axes.tiltY!=0);
        s.close();
    }
}

static void fingerContinuity() {
    // A complete 1..4 burst must be bit-exact with an ordinary finger
    // frame and retain the existing finger tracker's down/up behavior.
    Motion m{};
    assert(m.start(42,1));
    std::array<int16_t, NVT_NODES> source{}, assembled{};
    static nvt_touch_core core{};
    nvt_touch_reset(&core);
    HandWatch gaps{};
    assert(gaps.waitMs(1,10000)==10000);
    assert(!gaps.check(11,true,true) && !gaps.check(110,true,false));
    assert(gaps.waitMs(11,10000)==100 && gaps.waitMs(11,4)==4 && gaps.waitMs(110,10000)==1);
    assert(gaps.waitMs(10,10000)==1 && gaps.waitMs(111,10000)==1 && gaps.waitMs(11,0)==0);
    assert(gaps.check(111,true,false) && !gaps.check(112,true,false));
    assert(gaps.waitMs(112,10000)==10000);
    nvt_contact contacts[NVT_SLOTS]{};
    assert(nvt_touch_process_dt(&core, source.data(),2,16667,contacts,NVT_SLOTS)==-1);
    unsigned count=0;
    bool seen=false, up=false;
    auto quarter=[&](unsigned slice, bool corrupt, unsigned mode=4) {
        const uint64_t ns=(++count)*4*ms;
        auto wire=panel(count,false,false);
        auto *h=wire.data()+257;
        h[24]=uint8_t(mode);
        h[64+11]=uint8_t(slice);
        storeWord(h+28,slice==4 ? count-3 : count,2);
        for (unsigned j=0;j<600;++j)
            storeWord(h+3960+2*j,uint16_t(source[(slice-1)*600+j]),2);
        uint32_t sum=0;
        for (unsigned j=20;j<5176;j+=2) sum+=u16(h+j);
        storeWord(h+4,0u-sum,2);
        storeWord(h+12,~(0u-sum),2);
        if (corrupt) wire.back()^=1;
        const auto status=m.frame(42,firmware,wire.data(),wire.size(),count%2?h:nullptr,ns,ns,0,
            [](PenSample){assert(false);},[]{assert(false);},assembled.data(),assembled.size());
        assert(status==(corrupt?Result::badChecksum:Result::pen));
        return m.handReady;
    };
    for (unsigned period=0;period<32;++period) {
        source.fill(0);
        if (period>=2 && period<25) {
            source[19*60+25]=900;
            source[20*60+25]=800; // adjacent samples straddle a quarter boundary
            source[19*60+26]=600;
            source[20*60+26]=550;
        }
        for (unsigned i=1;i<=4;++i) {
            const bool ready=quarter(i,false);
            assert(ready==(i==4));
            if (ready) gaps.clear();
            else assert(!gaps.check(count*4,seen,true));
        }
        assert(assembled==source);
        const int n = nvt_touch_process_dt(&core, assembled.data(),4,16667,contacts,NVT_SLOTS);
        assert(n<=1);
        if (n==1) seen=true;
        if (seen && !n && period>=25) up=true;
    }
    assert(seen && up);
    // First create an actual finger track, then lose two whole groups.
    source[19*60+25]=900; source[20*60+25]=800;
    source[19*60+26]=600; source[20*60+26]=550;
    for (unsigned i=0;i<3;++i) nvt_touch_process_dt(&core,source.data(),4,16667,contacts,NVT_SLOTS);
    assert(nvt_touch_process_dt(&core,source.data(),4,16667,contacts,NVT_SLOTS)==1);
    for (unsigned i=1;i<=8;++i) {
        assert(!quarter((i-1)%4+1,true));
        const bool release=gaps.check(count*4,true,true);
        assert(release==(i==8));
        if (release) nvt_touch_clear_slots(&core);
    }
    source.fill(0);
    assert(nvt_touch_process_dt(&core,source.data(),4,16667,contacts,NVT_SLOTS)==0);
    assert(!gaps.check(count*4,false,true));
    for (unsigned n=1;n<=4;++n) assert(!quarter(n,n==2));
    for (unsigned n=1;n<=4;++n) assert(!quarter(n,false,n==3?3:4));
    for (unsigned i:{1u,2u,4u,2u,3u,4u}) assert(!quarter(i,false));
    assert(!quarter(1,false) && !quarter(2,false));
    m.stop();
    assert(m.start(43,1));
    const auto last=panel(1,true,false);
    assert(m.frame(42,firmware,last.data(),last.size(),nullptr,800*ms,800*ms,0,
                   [](PenSample){assert(false);},[]{assert(false);},assembled.data(),assembled.size())==Result::changed);
    assert(!m.handReady);
}

// Exercise the two transports together at saved Android event timings.
// Only relative timestamps and two booleans cross this pipe. All sensor
// values, including pressure, are synthetic. This is a continuity check,
// never an estimate of physical accuracy or of the actual BLE packet rate.
struct Timing { uint64_t us; bool near, contact; };
struct Delivery { Mailbox *box; uint64_t now; };
static bool acceptForce(void *context, const uint8_t *data, size_t n) {
    auto &d=*static_cast<Delivery *>(context);
    return d.box->submit(data,n,d.now);
}

static void timedReplay(const std::vector<Timing> &stream, unsigned type, unsigned cadence) {
    Stroke s;
    s.enter(type);
    const auto token=s.box.session;
    MuyuPenForce bridge{};
    const uint8_t ref[]{5,1};
    assert(muyu_pen_force_begin(&bridge,true,true,token,type,1));
    const auto generation=bridge.generation;
    assert(muyu_pen_force_reference(&bridge,generation,0,ref,2,true));
    assert(muyu_pen_force_confirm(&bridge,generation,token,true));
    Delivery d{&s.box,0};
    bool previous=false;
    unsigned unexpected=0, skipped=0, pressed=0, down=0, up=0, enter=0, left=0;
    for (unsigned i=0; i<stream.size(); ++i) {
        const auto &e=stream[i];
        d.now=e.us*1000;
        if (!(i%cadence) || previous!=e.contact) {
            const unsigned amp=e.contact ? 1+(i*731)%(type==1?8191:16383) : 0;
            uint8_t body[14]={uint8_t(amp),uint8_t(amp>>8)};
            assert(muyu_pen_force_send(&bridge,generation,type,token,d.now,body,sizeof body,
                                       acceptForce,&d)==MUYU_FORCE_SENT);
        }
        previous=e.contact;
        auto f=panel(i+65100,!e.contact,e.near,1,-1);
        assert(s.frame(d.now,f,(i%2)?nullptr:f.data()+257)==Result::pen);
        if (!e.contact && s.tracker.isDown()) ++unexpected;
        if (e.contact && !s.tracker.isDown()) ++skipped;
        pressed+=s.tracker.isDown();
    }
    s.close();
    for (const auto &event : s.events) {
        down+=event.kind==PenEvent::Down;
        up+=event.kind==PenEvent::Up;
        enter+=event.kind==PenEvent::Enter;
        left+=event.kind==PenEvent::Leave;
    }
    assert(!unexpected && down==up && enter==left);
    std::printf("Synthetic O81 sensors, saved timing: model=%u cadence=%u frames=%zu enter=%u leave=%u "
                "down=%u up=%u pressed=%u skipped=%u false_press=%u\n",
                type,cadence,stream.size(),enter,left,down,up,pressed,skipped,unexpected);
}

int main(int argc,char **argv) {
    if (argc==2 && !std::strcmp(argv[1],"--tilt")) {
        orientationAndTilt();
        std::puts("Tilt: M80p/P81c knots, sign, saturation, spike, hover, edges and rotations PASS");
        return 0;
    }
    if (argc==2 && !std::strcmp(argv[1],"--force")) {
        delayedWorker();
        overlapAndLift();
        pressureContract();
        switchOrder();
        expiryAndInvalidation();
        isolatedTap();
        std::puts("Force: handshake, session, expiry, lift and isolated tap PASS");
        return 0;
    }
    if (argc==2 && !std::strcmp(argv[1],"--timing")) {
        std::vector<Timing> events;
        Timing t{};
        while (std::cin >> std::ws && !std::cin.eof()) {
            if (!(std::cin>>t.us>>t.near>>t.contact) || !t.us || t.us>UINT64_MAX/1000 ||
                (!t.near && t.contact) || (!events.empty() && events.back().us>=t.us) ||
                events.size()>=200000) return 2;
            events.push_back(t);
        }
        if (events.empty()) return 2;
        for (unsigned type : {1u,2u}) for (unsigned cadence : {1u,2u,4u})
            timedReplay(events,type,cadence);
        return 0;
    }
    if (argc!=1) return 2;
    delayedWorker();
    overlapAndLift();
    pressureContract();
    switchOrder();
    expiryAndInvalidation();
    isolatedTap();
    orientationAndTilt();
    fingerContinuity();
    for (unsigned t:{1u,2u}) for (unsigned r=0;r<4;++r) fullPath(t,r);
    std::puts("O81 pen wire: model handshake, mailbox, 16-bit wrap, confirmed entry, zero force, lease, reopens and tracking PASS");
}
