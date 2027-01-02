// SPDX-License-Identifier: BSD-2-Clause-Patent
// End-to-end offline ASan/UBSan test of PmicGlinkUcsi multiplexing PAN (0x800c),
// UCSI (0x800b), and BATTMGR (0x800a) over simulated QcomGlink SMEM FIFOs.
#include "PmicGlinkUcsi.h"
#include "PmicChannel.h"
#include "PowerStartup.h"
extern "C" {
#include "QcomGlink.h"
}
#include <cstdio>
#include <cstring>
#include <deque>
#include <vector>

using namespace muyuadsp;
using namespace pianoucsi;
using namespace muyupower;

static int failures = 0;
#define CHECK(c)                                                        \
    do {                                                                \
        if (!(c)) {                                                     \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);    \
            ++failures;                                                 \
        }                                                               \
    } while (0)

namespace {

struct TestTxGuard {
    static inline bool held = false, servicing = false;
    static inline unsigned entries = 0, sends = 0, kicks = 0;
    TestTxGuard() {
        CHECK(servicing && !held);
        held = true;
        ++entries;
    }
    ~TestTxGuard() {
        CHECK(servicing && held);
        held = false;
    }
};

struct GlinkBus {
    static constexpr uint32_t kFifoBytes = 16384u;
    uint32_t appsHead = 0, appsTail = 0;
    uint32_t adspHead = 0, adspTail = 0;
    std::vector<uint8_t> appsTxBuf = std::vector<uint8_t>(kFifoBytes, 0);
    std::vector<uint8_t> adspTxBuf = std::vector<uint8_t>(kFifoBytes, 0);
};

struct SimAdsp {
    QcomGlink glink = {};
    QcomGlinkChannel *ch = nullptr;
    uint8_t storage[1024 * 8] = {};
    uint64_t nowMs = 1000ULL;
    std::deque<std::vector<uint8_t>> out;

    // UCSI state
    uint16_t ucsiVersion = kV2_0;
    bool ucsiConnected = true;
    bool ucsiProvider = false;
    uint8_t ucsiMode = kModePd;
    uint8_t ucsiPartnerType = kPartnerDfp;
    uint32_t ucsiRdo = 2u << 28;
    uint8_t ucsiMail[528] = {};
    uint64_t lastCtl = 0;

    // BATTMGR state
    int32_t battery[64] = {};
    int32_t usb[128] = {};
    int32_t xm[256] = {};
    unsigned batteryGets = 0;
    unsigned batterySets = 0;
    unsigned ucsiCmds = 0;
    unsigned ucsiSetUors = 0;
    unsigned panAcks = 0;
    bool xmDrSwapSetsSvid = false;
};

void initSimAdsp(SimAdsp &s)
{
    s.battery[0] = 1;       // charging
    s.battery[1] = 1;       // good
    s.battery[2] = 1;       // present
    s.battery[3] = 2;       // fast
    s.battery[4] = 8200;    // 82.0%
    s.battery[7] = 4310000; // 4310 mV
    s.battery[9] = -3200000;// -3200 mA (QTI charging)
    s.battery[10] = 0;       // thermal index 0 (unthrottled)
    s.battery[11] = 15;      // clmax = 15 (muyu thermal mitigation range 0..15)
    s.battery[12] = 3000000;
    s.battery[13] = 3050;   // 30.5 C
    s.battery[15] = 7200000;
    s.battery[16] = 20;
    s.battery[17] = 8850000;
    s.battery[18] = 8750000;
    s.battery[20] = 900;
    s.battery[21] = -1;
    s.usb[0] = 1;
    s.usb[1] = 9000000;
    s.usb[3] = 2100000;
    s.usb[4] = 3000000;
    s.usb[5] = 3000000;
    s.usb[6] = 6;
    s.usb[7] = 6;
    s.ucsiMail[0] = uint8_t(s.ucsiVersion);
    s.ucsiMail[1] = uint8_t(s.ucsiVersion >> 8);
}

void writeUcsiMailbox(SimAdsp &s, uint32_t cci, const uint8_t *msgIn = nullptr, uint32_t msgBytes = 0)
{
    std::memset(s.ucsiMail, 0, sizeof s.ucsiMail);
    s.ucsiMail[0] = uint8_t(s.ucsiVersion);
    s.ucsiMail[1] = uint8_t(s.ucsiVersion >> 8);
    put32(&s.ucsiMail[4], cci);
    put32(&s.ucsiMail[8], uint32_t(s.lastCtl));
    put32(&s.ucsiMail[12], uint32_t(s.lastCtl >> 32));
    if (msgIn && msgBytes) std::memcpy(&s.ucsiMail[16], msgIn, msgBytes);
}

void onAdspRx(void *ctx, QcomGlinkChannel *, const uint8_t *data, uint32_t length)
{
    auto *s = static_cast<SimAdsp *>(ctx);
    if (length < 12u) return;
    const uint32_t owner = get32(data);
    const uint32_t op = get32(data + 8);

    if (owner == kOwnerPort) {
        const uint32_t cmd = length >= 16u ? get32(data + 12) : 0u;
        if (cmd == kPanCmdAck) ++s->panAcks;
        std::vector<uint8_t> rsp(16, 0);
        put32(&rsp[0], kOwnerPort);
        put32(&rsp[4], 1u);
        put32(&rsp[8], kPanOpWrite);
        put32(&rsp[12], 0u);
        s->out.push_back(std::move(rsp));
        return;
    }

    if (owner == kOwnerUcsi) {
        if (op == kOpRead) {
            const uint32_t mbSize = bufferFor(s->ucsiVersion);
            std::vector<uint8_t> rsp(12u + mbSize + 4u, 0);
            put32(&rsp[0], kOwnerUcsi);
            put32(&rsp[4], 1u);
            put32(&rsp[8], kOpRead);
            std::memcpy(&rsp[12], s->ucsiMail, mbSize);
            s->out.push_back(std::move(rsp));
        } else if (op == kOpWrite) {
            ++s->ucsiCmds;
            const uint64_t ctrl = uint64_t(get32(data + 20)) | (uint64_t(get32(data + 24)) << 32);
            s->lastCtl = ctrl;
            const uint8_t cmd = commandOf(ctrl);
            uint8_t msg[16] = {};
            uint32_t cci = kCciCommandComplete;
            if (cmd == kPpmReset) {
                cci = kCciResetComplete;
            } else if (cmd == kAckCcCi) {
                cci = kCciAckComplete;
            } else if (cmd == kGetCapability) {
                put32(&msg[0], kAttrUsbPd | kAttrTypecCurrent);
                msg[4] = 1u;
                msg[5] = 0x10u;
                cci |= (16u << 8);
            } else if (cmd == kGetConnectorCapability) {
                msg[0] = 0x7fu;
                msg[1] = 0x3fu;
                cci |= (2u << 8);
            } else if (cmd == kGetConnectorStatus) {
                uint32_t w0 = uint32_t(s->ucsiMode) << 16;
                if (s->ucsiConnected) w0 |= (1u << 19) | (1u << 21) | (uint32_t(s->ucsiPartnerType) << 29);
                if (s->ucsiProvider) w0 |= (1u << 20);
                put32(&msg[0], w0);
                put32(&msg[4], s->ucsiRdo);
                cci |= (16u << 8);
            } else if (cmd == kSetUor) {
                ++s->ucsiSetUors;
                s->ucsiPartnerType = kPartnerUfp;
                if (s->xmDrSwapSetsSvid) s->xm[PbmPropXmAdapterSvid] = 0x2717;
            }
            writeUcsiMailbox(*s, cci, msg, 16u);
            std::vector<uint8_t> rsp(16, 0);
            put32(&rsp[0], kOwnerUcsi);
            put32(&rsp[4], 1u);
            put32(&rsp[8], kOpWrite);
            put32(&rsp[12], 0u);
            s->out.push_back(std::move(rsp));

            std::vector<uint8_t> ntf(24, 0);
            put32(&ntf[0], kOwnerUcsi);
            put32(&ntf[4], 1u);
            put32(&ntf[8], kOpNotify);
            put32(&ntf[12], cci);
            s->out.push_back(std::move(ntf));
        }
        return;
    }

    if (owner == kOwnerMca) {
        if (op == PBM_OP_SET_NOTIFY) {
            std::vector<uint8_t> rsp(16, 0);
            put32(&rsp[0], kOwnerMca);
            put32(&rsp[4], PBM_TYPE_NOTIFY);
            put32(&rsp[8], PBM_OP_SET_NOTIFY);
            s->out.push_back(std::move(rsp));
            return;
        }
        const uint32_t prop = get32(data + 16);
        const uint32_t val = get32(data + 20);
        uint32_t ans = 0;
        if (op == PBM_OP_BATTERY_GET) {
            ++s->batteryGets;
            ans = uint32_t(s->battery[prop & 63u]);
        } else if (op == PBM_OP_USB_GET) {
            ++s->batteryGets;
            ans = uint32_t(s->usb[prop & 127u]);
        } else if (op == PBM_OP_XM_GET) {
            ++s->batteryGets;
            ans = uint32_t(s->xm[prop & 255u]);
        } else if (op == PBM_OP_BATTERY_SET || op == PBM_OP_USB_SET || op == PBM_OP_XM_SET) {
            ++s->batterySets;
            if (op == PBM_OP_XM_SET && length == PBM_VDM_REQUEST_BYTES) {
                const uint32_t vdmProp = get32(data + 12);
                s->xm[vdmProp & 255u] = 1;
                std::vector<uint8_t> rsp(32, 0);
                put32(&rsp[0], kOwnerMca);
                put32(&rsp[4], PBM_TYPE_REQUEST);
                put32(&rsp[8], PBM_OP_XM_SET);
                put32(&rsp[12], vdmProp);
                s->out.push_back(std::move(rsp));
                return;
            }
            if (op == PBM_OP_USB_SET) s->usb[prop & 127u] = int32_t(val);
            else if (op == PBM_OP_XM_SET) s->xm[prop & 255u] = int32_t(val);
            else s->battery[prop & 63u] = int32_t(val);
            ans = val;
        }
        std::vector<uint8_t> rsp(24, 0);
        put32(&rsp[0], kOwnerMca);
        put32(&rsp[4], PBM_TYPE_REQUEST);
        put32(&rsp[8], op);
        put32(&rsp[12], prop);
        put32(&rsp[16], ans);
        put32(&rsp[20], 0u);
        s->out.push_back(std::move(rsp));
    }
}

void testStartup()
{
    PowerStartup powerFirst;
    CHECK(!powerFirst.registered());
    CHECK(!powerFirst.serviceReady());
    CHECK(powerFirst.registered());
    CHECK(powerFirst.hostReady());
    CHECK(!powerFirst.hostReady() && !powerFirst.serviceReady());
    PowerStartup hostFirst;
    CHECK(!hostFirst.hostReady());
    CHECK(!hostFirst.registered());
    CHECK(hostFirst.serviceReady());
    CHECK(!hostFirst.hostReady() && !hostFirst.serviceReady());
    CHECK(!PowerStartup::needsWorker(true, 0, false));
    CHECK(PowerStartup::needsWorker(true, 0, true));
    CHECK(PowerStartup::needsWorker(true, 1, false));
    CHECK(PowerStartup::needsWorker(true, 2, false));
    for (uint32_t level = 0; level <= 4; ++level) CHECK(!PowerStartup::hostCoordinated(level, 0));
    CHECK(PowerStartup::hostCoordinated(5, 0));
    CHECK(PowerStartup::hostCoordinated(6, 1));
    CHECK(!PowerStartup::hostCoordinated(5, 2));
    CHECK(!PowerStartup::hostCoordinated(6, 2));
    CHECK(PowerStartup::startOnServiceReady(false, false, false));
    CHECK(PowerStartup::startOnServiceReady(false, true, true));
    CHECK(!PowerStartup::startOnServiceReady(false, true, false));
    CHECK(!PowerStartup::startOnServiceReady(true, false, false));
    CHECK(PowerStartup::startOnServiceReady(true, true, true));
}

void testMultiplexedPowerAndUcsi(unsigned mode)
{
    GlinkBus bus;
    SimAdsp sim;
    initSimAdsp(sim);
    PmicGlinkUcsi pmic;

    BattmgrConfig pcfg;
    pcfg.enabled = mode != 0;
    pcfg.activeMode = mode == 2;
    pcfg.chargeLimitPct = 80u;
    pmic.setPowerConfig(pcfg);

    QcomGlink apps = {};
    uint8_t appsStorage[1024 * 8] = {};
    struct Ctx {
        PmicGlinkUcsi *pmic;
        SimAdsp *sim;
        uint32_t batteryEvents = 0;
    } ctx{&pmic, &sim, 0};

    qcom_glink_init(&apps, {&bus.appsTail, &bus.appsHead, bus.appsTxBuf.data(), GlinkBus::kFifoBytes},
                    {&bus.adspTail, &bus.adspHead, bus.adspTxBuf.data(), GlinkBus::kFifoBytes},
                    [](void *) {
                        if (TestTxGuard::servicing) {
                            CHECK(TestTxGuard::held);
                            ++TestTxGuard::kicks;
                        }
                    }, nullptr);
    apps.dynamic_intents = 1u;
    qcom_glink_init(&sim.glink, {&bus.adspTail, &bus.adspHead, bus.adspTxBuf.data(), GlinkBus::kFifoBytes},
                    {&bus.appsTail, &bus.appsHead, bus.appsTxBuf.data(), GlinkBus::kFifoBytes},
                    [](void *) {}, nullptr);
    sim.glink.dynamic_intents = 1u;

    PmicChannel<TestTxGuard> port;
    TestTxGuard::entries = TestTxGuard::sends = TestTxGuard::kicks = 0;
    const MuyuPmicClient appsClient = {{
        [](void *c, int up) {
            auto *a = static_cast<Ctx *>(c);
            a->pmic->onChannelState(up != 0, a->sim->nowMs);
        },
        [](void *c, const uint8_t *d, uint32_t l) {
            auto *a = static_cast<Ctx *>(c);
            if (a->pmic->receive(d, l, a->sim->nowMs) & kEvBattery) ++a->batteryEvents;
        }}, &ctx,
        [](void *c, uint64_t now, Sm8750AdspTrySend send, void *link) {
            auto &a = *static_cast<Ctx *>(c);
            CHECK(!TestTxGuard::held);
            if (a.pmic->tick(now) & kEvBattery) ++a.batteryEvents;
            TxRequest req;
            if (send && a.pmic->takeRequest(req, now)) {
                ++TestTxGuard::sends;
                a.pmic->requestSent(send(link, req.data, req.length) == QcomGlinkOk, now);
                CHECK(!TestTxGuard::held);
            }
        },
        [](void *c, uint64_t now) { return static_cast<Ctx *>(c)->pmic->deadline(now); },
        [](void *) {},
        [](void *c) -> int {
            auto &a = *static_cast<Ctx *>(c);
            return a.pmic->battmgr.beginStop(a.sim->nowMs);
        },
        [](void *c) -> int { return static_cast<Ctx *>(c)->pmic->battmgr.hasPendingStopWork(); },
        [](void *) {}
    };
    CHECK(!port.bind(nullptr));
    CHECK(port.bind(&appsClient));
    CHECK(!port.bind(&appsClient));
    const QcomGlinkClient adspClient = {[](void *, QcomGlinkChannel *, int) {}, onAdspRx};

    QcomGlinkChannel *appsCh = port.open(apps, 1024u, 8u, appsStorage);
    CHECK(!port.open(apps, 1024u, 8u, appsStorage));
    sim.ch = qcom_glink_channel(&sim.glink, "PMIC_RTR_ADSP_APPS", 1024u, 8u, sim.storage, &adspClient, &sim, 0);
    CHECK(appsCh != nullptr && sim.ch != nullptr);

    auto step = [&](int rounds, uint64_t dt = 10ULL) {
        for (int i = 0; i < rounds; ++i) {
            qcom_glink_poll(&apps);
            qcom_glink_poll(&sim.glink);
            TestTxGuard::servicing = true;
            port.service(sim.nowMs);
            TestTxGuard::servicing = false;
            CHECK(!TestTxGuard::held && TestTxGuard::entries == TestTxGuard::sends);
            CHECK(port.deadline(sim.nowMs) == pmic.deadline(sim.nowMs));
            while (!sim.out.empty() && sim.ch->up) {
                const auto &m = sim.out.front();
                if (qcom_glink_send(&sim.glink, sim.ch, m.data(), uint32_t(m.size())) == QcomGlinkOk) {
                    sim.out.pop_front();
                } else {
                    break;
                }
            }
            sim.nowMs += dt;
        }
    };

    step(200, 10ULL);
    CHECK(TestTxGuard::kicks > 0u && TestTxGuard::kicks <= TestTxGuard::sends);
    const PmicGlinkSnapshot gs = pmic.snapshot();
    CHECK(gs.channelUp && gs.panEnabled && gs.ucsiReady);
    CHECK(gs.ucsiConnected && !gs.ucsiProvider && gs.ucsiPowerMode == kModePd);
    const uint32_t statusSeq = gs.ucsiStatusSeq;
    const unsigned ucsiCommandsBeforeMonitor = sim.ucsiCmds;
    pmic.setUsbRoleMonitor(true, sim.nowMs);
    step(180, 10ULL);
    const PmicGlinkSnapshot monitored = pmic.snapshot();
    CHECK(monitored.ucsiStatusSeq > statusSeq);
    CHECK(monitored.ucsiStatusAtMs != 0 && monitored.ucsiStatusBytes == 16);
    CHECK(sim.ucsiCmds > ucsiCommandsBeforeMonitor);
    const unsigned ucsiCommandsAfterMonitor = sim.ucsiCmds;
    pmic.setUsbRoleMonitor(false, sim.nowMs);
    step(180, 10ULL);
    CHECK(sim.ucsiCmds == ucsiCommandsAfterMonitor);
    if (mode == 0) {
        CHECK(!sim.batteryGets && !sim.batterySets && !ctx.batteryEvents);
        return;
    }
    CHECK(ctx.batteryEvents >= 1u);

    const MuyuBatterySnapshot &bs = pmic.battmgr.latest;
    CHECK(bs.valid && bs.layout == PbmLayoutQti && !bs.layoutAssumed);
    CHECK(bs.power.percent == 82 && bs.power.voltageMv == 4310 && bs.power.online);
    CHECK(bs.power.adapterKind == AdapterKind::UsbPd);
    if (mode == 1) {
        CHECK(sim.batteryGets && !sim.batterySets && !sim.ucsiSetUors);
        return;
    }
    // 82% >= 80% limit -> active charge hold writes thermal index 15 to battery[10],
    // and Lever 2 lifts inherited usb[5]=3000000 to kInputLimitUnrestricted (0xffffffff).
    CHECK(bs.policy.thermalIndexMode && bs.policy.holdActive && sim.battery[10] == 15 && sim.batterySets >= 2u);
    CHECK(static_cast<uint32_t>(sim.usb[5]) == kInputLimitUnrestricted);
    CHECK(bs.policy.appliedChargeLimitUa == 15u && bs.policy.appliedInputLimitUa == kInputLimitUnrestricted);
    CHECK(bs.lastSetResult == 0);
    // Automatic immediate readback after SET reflects rawChargeLimitUa == 15
    step(20, 10ULL);
    CHECK(pmic.battmgr.latest.rawChargeLimitUa == 15u);

    // Graceful stop must restore baseline index 0
    CHECK(port.beginStop());
    step(30, 10ULL);
    CHECK(!port.pending());
    port.endStop();
    CHECK(sim.battery[10] == 0);
    CHECK(pmic.battmgr.latest.lastSetValue == 0u && pmic.battmgr.latest.lastSetResult == 0);

    // Channel drop marks channel down
    pmic.onChannelState(false, sim.nowMs);
    CHECK(!pmic.battmgr.latest.channelUp);
}

void testXiaomiVdmHandshakeEndToEnd()
{
    GlinkBus bus;
    SimAdsp sim;
    initSimAdsp(sim);
    sim.xmDrSwapSetsSvid = true;
    sim.xm[PbmPropXmPdo2] = 0x0002d12c;
    PmicGlinkUcsi pmic;

    BattmgrConfig pcfg;
    pcfg.enabled = true;
    pcfg.activeMode = true;
    pcfg.xmFastChargeUnlock = true;
    pmic.setPowerConfig(pcfg);

    QcomGlink apps = {};
    uint8_t appsStorage[1024 * 8] = {};
    struct Ctx {
        PmicGlinkUcsi *pmic;
        SimAdsp *sim;
    } ctx{&pmic, &sim};

    qcom_glink_init(&apps, {&bus.appsTail, &bus.appsHead, bus.appsTxBuf.data(), GlinkBus::kFifoBytes},
                    {&bus.adspTail, &bus.adspHead, bus.adspTxBuf.data(), GlinkBus::kFifoBytes},
                    [](void *) {}, nullptr);
    apps.dynamic_intents = 1u;
    qcom_glink_init(&sim.glink, {&bus.adspTail, &bus.adspHead, bus.adspTxBuf.data(), GlinkBus::kFifoBytes},
                    {&bus.appsTail, &bus.appsHead, bus.appsTxBuf.data(), GlinkBus::kFifoBytes},
                    [](void *) {}, nullptr);
    sim.glink.dynamic_intents = 1u;

    const QcomGlinkClient appsClient = {
        [](void *c, QcomGlinkChannel *, int up) {
            auto *a = static_cast<Ctx *>(c);
            a->pmic->onChannelState(up != 0, a->sim->nowMs);
        },
        [](void *c, QcomGlinkChannel *, const uint8_t *d, uint32_t l) {
            auto *a = static_cast<Ctx *>(c);
            a->pmic->receive(d, l, a->sim->nowMs);
        }};
    const QcomGlinkClient adspClient = {[](void *, QcomGlinkChannel *, int) {}, onAdspRx};

    QcomGlinkChannel *appsCh = qcom_glink_channel(&apps, "PMIC_RTR_ADSP_APPS", 1024u, 8u, appsStorage, &appsClient, &ctx, 1);
    sim.ch = qcom_glink_channel(&sim.glink, "PMIC_RTR_ADSP_APPS", 1024u, 8u, sim.storage, &adspClient, &sim, 0);
    CHECK(appsCh != nullptr && sim.ch != nullptr);

    auto stepOnce = [&]() {
        qcom_glink_poll(&apps);
        qcom_glink_poll(&sim.glink);
        pmic.tick(sim.nowMs);
        TxRequest req;
        if (pmic.takeRequest(req, sim.nowMs)) {
            const int rc = qcom_glink_send(&apps, appsCh, req.data, req.length);
            pmic.requestSent(rc == QcomGlinkOk, sim.nowMs);
        }
        while (!sim.out.empty() && sim.ch->up) {
            const auto &m = sim.out.front();
            if (qcom_glink_send(&sim.glink, sim.ch, m.data(), uint32_t(m.size())) == QcomGlinkOk) {
                sim.out.pop_front();
            } else {
                break;
            }
        }
        sim.nowMs += 10ULL;
    };

    for (int i = 0; i < 600; ++i) {
        stepOnce();
    }

    CHECK(sim.ucsiSetUors == 1u);
    CHECK(sim.xm[PbmPropXmAuthentic] == 1 && sim.xm[PbmPropXmSlaveAuthentic] == 1);
    CHECK(sim.xm[PbmPropXmVdmSeed] == 1 && sim.xm[PbmPropXmVdmRandom] == 1);
    CHECK(sim.xm[PbmPropXmVdmRemoveComp] == 1 && sim.xm[PbmPropXmVdmVerify] == 1);
    CHECK(sim.xm[PbmPropXmVerifyProcess] == 0);
    CHECK(sim.xm[PbmPropXmPdVerified] == 1);
    CHECK(pmic.battmgr.policy.vdmStage == XmVdmStage::Done);

    for (int i = 0; i < 60 && (pagani_bm_busy(&pmic.battmgr.bm) || pmic.battmgr.bm.cursor < PbmFields); ++i) {
        stepOnce();
    }
    CHECK(!pagani_bm_busy(&pmic.battmgr.bm) && pmic.battmgr.bm.cursor >= PbmFields);

    // Verify deadline() does not busy-spin during VDM retry backoff.
    const uint64_t t = sim.nowMs;
    pmic.battmgr.policy.vdmStage = XmVdmStage::Cmd2;
    pmic.battmgr.policy.xmNextStepMs = t - 1000ULL;
    pmic.battmgr.policy.onWriteFinished(kLeverXmVdm, 0u, -5, t);
    pmic.battmgr.nextRefreshMs = t + 10000ULL;
    CHECK(pmic.battmgr.deadline(t) == t + kRetryBackoffMs);

    // Verify deadline() does not busy-spin if PD drops during VDM.
    pmic.battmgr.policy.xmRetryAtMs = 0ULL;
    pmic.battmgr.policy.xmNextStepMs = t;
    pmic.battmgr.latest.power.adapterKind = AdapterKind::TypeC;
    CHECK(pmic.battmgr.deadline(t) == t + 10000ULL);
}

void testReconnectResetsSetSequenceAndPortHint()
{
    SimAdsp sim;
    initSimAdsp(sim);
    sim.usb[0] = 0;  // offline so only explicit cap SET runs

    MuyuBattmgrClient client;
    BattmgrConfig cfg;
    cfg.enabled = true;
    cfg.activeMode = true;
    client.configure(cfg);

    auto drive = [&](int rounds, uint64_t dt = 10ULL) {
        uint8_t req[PBM_VDM_REQUEST_BYTES] = {};
        for (int i = 0; i < rounds; ++i) {
            client.tick(sim.nowMs);
            uint32_t len = 0;
            if (client.takeRequest(req, sizeof req, len, sim.nowMs)) {
                client.requestSent(true, sim.nowMs);
                onAdspRx(&sim, nullptr, req, len);
                while (!sim.out.empty()) {
                    const auto &m = sim.out.front();
                    client.receive(m.data(), uint32_t(m.size()), sim.nowMs);
                    sim.out.pop_front();
                }
            }
            sim.nowMs += dt;
        }
    };

    client.onChannelState(true, sim.nowMs);
    PortHint hint;
    hint.known = true;
    hint.connected = true;
    hint.sink = true;
    hint.pd = true;
    client.setPortHint(hint, sim.nowMs);
    drive(80, 10ULL);
    CHECK(client.latest.valid && client.bm.layout == PbmLayoutQti && !client.bm.layout_assumed);

    // Complete 1 SET so lastSetDoneSeen_ advances to 1.
    client.setChargeCapMa(3000u, sim.nowMs);
    drive(10, 10ULL);
    CHECK(client.bm.last_set_done == 1u && client.policy.modifiedChargeLimit);

    // Drop and reconnect GLINK channel: portHint and SET sequence tracker must reset.
    client.onChannelState(false, sim.nowMs);
    CHECK(!client.portHint.known && client.bm.last_set_done == 0u);
    client.onChannelState(true, sim.nowMs);
    CHECK(!client.portHint.known);

    // Re-establish QTI layout (0 SETs so far).
    drive(80, 10ULL);
    CHECK(client.latest.valid && client.bm.layout == PbmLayoutQti && client.bm.last_set_done == 0u);

    // Enqueue 1 SET and force timeout at bm.last_set_done == 1: policy.inFlight must clear.
    client.setChargeCapMa(2500u, sim.nowMs);
    uint8_t req[PBM_VDM_REQUEST_BYTES] = {};
    uint32_t len = 0;
    CHECK(client.policy.inFlight && client.takeRequest(req, sizeof req, len, sim.nowMs));
    client.requestSent(true, sim.nowMs);
    sim.nowMs += kSetTimeoutMs + 10ULL;
    client.tick(sim.nowMs);
    CHECK(client.bm.last_set_done == 1u && !client.policy.inFlight && client.policy.writesRefused == 1u);
}

void testEventRefreshRunsSingleCycle()
{
    SimAdsp sim;
    initSimAdsp(sim);
    sim.usb[0] = 0;

    MuyuBattmgrClient client;
    BattmgrConfig cfg;
    cfg.enabled = true;
    cfg.activeMode = false;
    client.configure(cfg);

    auto drive = [&](int rounds, uint64_t dt = 10ULL) {
        uint8_t req[PBM_VDM_REQUEST_BYTES] = {};
        for (int i = 0; i < rounds; ++i) {
            client.tick(sim.nowMs);
            uint32_t len = 0;
            if (client.takeRequest(req, sizeof req, len, sim.nowMs)) {
                client.requestSent(true, sim.nowMs);
                onAdspRx(&sim, nullptr, req, len);
                while (!sim.out.empty()) {
                    const auto &m = sim.out.front();
                    client.receive(m.data(), uint32_t(m.size()), sim.nowMs);
                    sim.out.pop_front();
                }
            }
            sim.nowMs += dt;
        }
    };

    client.onChannelState(true, sim.nowMs);
    drive(80, 10ULL);
    CHECK(client.latest.valid && client.bm.layout == PbmLayoutQti && client.bm.cursor >= PbmFields);

    // Notify event must trigger exactly 1 refresh cycle within 500 ms (no back-to-back duplicate).
    const uint32_t beforeNotify = client.bm.cycles_done;
    uint8_t notify[16] = {};
    put32(notify, kOwnerMca);
    put32(notify + 4, PBM_TYPE_NOTIFY);
    put32(notify + 8, PBM_OP_NOTIFY);
    put32(notify + 12, 0x80u);
    client.receive(notify, sizeof notify, sim.nowMs);
    drive(50, 10ULL);
    CHECK(client.bm.cycles_done == beforeNotify + 1u);

    // Explicit forceRefresh() must also execute exactly 1 refresh cycle within 500 ms.
    const uint32_t beforeForce = client.bm.cycles_done;
    client.forceRefresh(sim.nowMs);
    drive(50, 10ULL);
    CHECK(client.bm.cycles_done == beforeForce + 1u);
}

void testUcsiConnectorChangeDuringFinalAck()
{
    // Erhai 068bb634: if a connector change arrives during the final command-only ACK of
    // GET_CONNECTOR_STATUS, PmicGlinkUcsi must invalidate/defer publishing the stale pre-change
    // status and wait for the follow-up Step::change GET_CONNECTOR_STATUS to commit.
    SimAdsp sim;
    initSimAdsp(sim);
    PmicGlinkUcsi pmic;
    pmic.onChannelState(true, sim.nowMs);

    auto pumpOnce = [&](uint32_t *evOut = nullptr) {
        uint32_t ev = pmic.tick(sim.nowMs);
        TxRequest req;
        if (pmic.takeRequest(req, sim.nowMs)) {
            pmic.requestSent(true, sim.nowMs);
            onAdspRx(&sim, nullptr, req.data, req.length);
        }
        while (!sim.out.empty()) {
            const auto &m = sim.out.front();
            ev |= pmic.receive(m.data(), uint32_t(m.size()), sim.nowMs);
            sim.out.pop_front();
        }
        sim.nowMs += 10ULL;
        if (evOut) *evOut = ev;
    };

    for (int i = 0; i < 120 && !pmic.snapshot().ucsiReady; ++i) pumpOnce();
    const PmicGlinkSnapshot initSnap = pmic.snapshot();
    CHECK(initSnap.ucsiReady && initSnap.ucsiConnected && initSnap.ucsiPowerMode == kModePd);
    const uint32_t seqBefore = initSnap.ucsiStatusSeq;

    // Request command-only GET_CONNECTOR_STATUS (Step::user).
    CHECK(pmic.ucsi.requestStatus());

    // Step until ACK_CC_CI (command-only) is sent to the PPM and its read response is queued.
    bool injected = false;
    uint32_t ackEvents = 0;
    for (int i = 0; i < 40 && !injected; ++i) {
        TxRequest req;
        pmic.tick(sim.nowMs);
        if (pmic.takeRequest(req, sim.nowMs)) {
            pmic.requestSent(true, sim.nowMs);
            const uint32_t owner = get32(req.data);
            const uint32_t op = get32(req.data + 8);
            if (owner == kOwnerUcsi && op == kOpWrite &&
                commandOf(uint64_t(get32(req.data + 20)) | (uint64_t(get32(req.data + 24)) << 32)) == kAckCcCi) {
                // Inject connector change on connector 1 into the ACK completion CCI and flip port disconnected.
                sim.ucsiConnected = false;
                sim.ucsiMode = kModeNone;
                onAdspRx(&sim, nullptr, req.data, req.length);
                writeUcsiMailbox(sim, kCciAckComplete | (1u << 1));
                injected = true;
            } else {
                onAdspRx(&sim, nullptr, req.data, req.length);
            }
        }
        while (!sim.out.empty()) {
            const auto &m = sim.out.front();
            ackEvents |= pmic.receive(m.data(), uint32_t(m.size()), sim.nowMs);
            sim.out.pop_front();
        }
        sim.nowMs += 10ULL;
    }
    CHECK(injected);

    // Drive the single read that observes kCciAckComplete | connector-1 change.
    ackEvents = 0;
    pumpOnce(&ackEvents);
    // Must NOT publish stale pre-change connected status; must transition immediately to Step::change.
    CHECK((ackEvents & kEvStatus) == 0u);
    CHECK(pmic.ucsi.currentStep() == Step::change);
    const PmicGlinkSnapshot deferredSnap = pmic.snapshot();
    CHECK(deferredSnap.ucsiStatusSeq == seqBefore);
    CHECK(!deferredSnap.ucsiConnected && deferredSnap.ucsiStatusBytes == 0u);

    // Now drive Step::change GET_CONNECTOR_STATUS to completion and verify fresh disconnected status commits.
    uint32_t freshEvents = 0;
    for (int i = 0; i < 40 && !(freshEvents & kEvStatus); ++i) {
        uint32_t ev = 0;
        pumpOnce(&ev);
        freshEvents |= ev;
    }
    CHECK((freshEvents & kEvStatus) != 0u);
    const PmicGlinkSnapshot freshSnap = pmic.snapshot();
    CHECK(freshSnap.ucsiStatusSeq == seqBefore + 1u);
    CHECK(!freshSnap.ucsiConnected && freshSnap.ucsiStatusBytes == 16u && freshSnap.ucsiPowerMode == kModeNone);
}

void testWakeClearsReserveSettleLatch()
{
    muyupower::MuyuBattmgrClient client;
    muyupower::BattmgrConfig cfg;
    cfg.enabled = true;
    cfg.currentSignMode = muyupower::CurrentSignMode::DischargePositive;
    client.configure(cfg);
    client.onChannelState(true, 1000ULL);

    auto setField = [&](int f, int32_t v) {
        client.bm.value[f] = v;
        client.bm.valid |= pagani_bm_bit(f);
    };
    setField(PbmStatus, 1);
    setField(PbmPresent, 1);
    setField(PbmCapacity, 200);       // 2%
    setField(PbmVoltage, 3400000);
    setField(PbmCurrent, 1500000);    // discharging 1500 mA
    setField(PbmTemperature, 3000);
    setField(PbmChargeCounter, 200000);
    setField(PbmDesign, 8850000);
    setField(PbmFull, 8700000);
    setField(PbmUsbOnline, 1);

    client.refreshSnapshot(110000ULL);
    CHECK(client.latest.valid && client.latest.reserve.external && !client.latest.reserve.critical);
    client.refreshSnapshot(140000ULL);
    CHECK(!client.latest.reserve.external && client.latest.reserve.critical);

    // s2idle wake() clears reserveState so a negotiating charger gets a fresh 30 s window.
    client.wake();
    client.refreshSnapshot(140100ULL);
    CHECK(client.latest.reserve.external && !client.latest.reserve.critical);
    client.refreshSnapshot(170099ULL);
    CHECK(client.latest.reserve.external && !client.latest.reserve.critical);
    client.refreshSnapshot(170100ULL);
    CHECK(!client.latest.reserve.external && client.latest.reserve.critical);

    // Offline <= 2% after wake() remains immediately critical.
    client.wake();
    setField(PbmUsbOnline, 0);
    client.refreshSnapshot(170200ULL);
    CHECK(!client.latest.reserve.external && client.latest.reserve.critical);
}

void testDisabledByDefault()
{
    PmicGlinkUcsi pmic;
    pmic.onChannelState(true, 100ULL);
    CHECK(!pmic.battmgr.config.enabled);
    uint8_t mca[16] = {};
    put32(mca, kOwnerMca);
    CHECK(pmic.receive(mca, 16u, 110ULL) == 0u);
    CHECK(pmic.snapshot().mcaMessages == 1u);
}

}  // namespace

int main()
{
    testStartup();
    for (unsigned mode : {0u, 1u, 2u}) testMultiplexedPowerAndUcsi(mode);
    testXiaomiVdmHandshakeEndToEnd();
    testReconnectResetsSetSequenceAndPortHint();
    testEventRefreshRunsSingleCycle();
    testUcsiConnectorChangeDuringFinalAck();
    testWakeClearsReserveSettleLatch();
    testDisabledByDefault();
    if (failures) {
        std::printf("glink_power_host: %d FAILURE(S)\n", failures);
        return 1;
    }
    std::printf("glink_power_host: all passed\n");
    return 0;
}
