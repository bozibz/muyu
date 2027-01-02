// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline ASan/UBSan host tests for BatteryBattmgr.c (QTI + OPLUS probe detection,
// QTI undecided fallback refusing all writes, standard QTI write allowlist, OPLUS property
// rejection on QTI, notifications, timeouts, and stray messages).
#include "protocol/BatteryBattmgr.h"
#include "protocol/BatteryText.h"
#include <cstdio>
#include <cstring>

static int failures = 0;
#define CHECK(c)                                                        \
    do {                                                                \
        if (!(c)) {                                                     \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);    \
            ++failures;                                                 \
        }                                                               \
    } while (0)

namespace {

struct SimFw {
    int layout = PbmLayoutQti;
    int32_t battery[64] = {};
    int32_t usb[128] = {};
    int32_t xm[256] = {};
    uint64_t batteryFail = 0;
    int32_t setResult = 0;
    unsigned sets = 0;
    uint32_t setOp[16] = {};
    uint32_t setProp[16] = {};
    uint32_t setVal[16] = {};
};

void initQtiFw(SimFw &f)
{
    std::memset(&f, 0, sizeof f);
    f.layout = PbmLayoutQti;
    f.battery[0] = 2;       // status: discharging
    f.battery[1] = 1;       // health: good
    f.battery[2] = 1;       // present
    f.battery[3] = 1;       // charge type
    f.battery[4] = 8750;    // 87.5%
    f.battery[7] = 4120000; // 4120 mV
    f.battery[9] = 850000;  // 850 mA discharge
    f.battery[10] = 5000000;
    f.battery[11] = 12300000;
    f.battery[12] = 2000000; // QTI prop 12 = constant charge current (not temperature)
    f.battery[13] = 2920;    // QTI prop 13 = 29.2 C (outside 0..15)
    f.battery[15] = 7740000; // charge counter
    f.battery[16] = 42;      // cycles
    f.battery[17] = 8850000; // design
    f.battery[18] = 8700000; // full
    f.battery[20] = -1;      // ttf
    f.battery[21] = 21600;   // tte
    f.usb[0] = 0;
    f.usb[5] = 1500000;
}

void initOplusFw(SimFw &f)
{
    std::memset(&f, 0, sizeof f);
    f.layout = PbmLayoutOplus;
    f.battery[0] = 2;
    f.battery[1] = 1;
    f.battery[2] = 1;
    f.battery[3] = 1;
    f.battery[4] = 8500;
    f.battery[7] = 4100000;
    f.battery[9] = 600000;
    f.battery[10] = 3000000;
    f.battery[11] = 6000000;
    f.battery[12] = 2950;    // OPLUS prop 12 = temp
    f.battery[13] = 2;       // OPLUS prop 13 = technology Li-ion
    f.battery[14] = 7500000;
    f.battery[15] = 37;
    f.battery[16] = 8850000;
    f.battery[17] = 8600000;
    f.battery[19] = -1;
    f.battery[20] = 18000;
    f.battery[24] = 1;
}

uint32_t fwAnswer(SimFw &f, const uint8_t *req, uint8_t *out)
{
    CHECK(pbat_le32(req) == PBM_OWNER && pbat_le32(req + 4) == PBM_TYPE_REQUEST && pbat_le32(req + 12) == 0);
    const uint32_t op = pbat_le32(req + 8);
    const uint32_t prop = pbat_le32(req + 16);
    const uint32_t val = pbat_le32(req + 20);
    pbat_put32(out, PBM_OWNER);
    pbat_put32(out + 4, PBM_TYPE_REQUEST);
    pbat_put32(out + 8, op);
    pbat_put32(out + 12, prop);
    uint32_t ans = 0;
    uint32_t res = 0;
    if (op == PBM_OP_BATTERY_GET) {
        CHECK(prop < 64u);
        ans = uint32_t(f.battery[prop]);
        res = uint32_t((f.batteryFail >> prop) & 1u);
    } else if (op == PBM_OP_USB_GET) {
        CHECK(prop < 128u);
        ans = uint32_t(f.usb[prop]);
    } else if (op == PBM_OP_XM_GET) {
        CHECK(prop < 256u);
        ans = uint32_t(f.xm[prop]);
    } else {
        CHECK(op == PBM_OP_BATTERY_SET || op == PBM_OP_USB_SET || op == PBM_OP_XM_SET);
        CHECK(f.sets < 16u);
        f.setOp[f.sets] = op;
        f.setProp[f.sets] = prop;
        f.setVal[f.sets] = val;
        ++f.sets;
        res = uint32_t(f.setResult);
        if (!res) {
            if (op == PBM_OP_USB_SET) f.usb[prop & 127u] = int32_t(val);
            else if (op == PBM_OP_XM_SET) f.xm[prop & 255u] = int32_t(val);
            else f.battery[prop & 63u] = int32_t(val);
        }
        ans = val;
    }
    pbat_put32(out + 16, ans);
    pbat_put32(out + 20, res);
    return 24;
}

unsigned runCycle(PbmState &b, SimFw &f)
{
    uint8_t req[PBM_REQUEST_BYTES], rsp[24], spare[PBM_REQUEST_BYTES];
    unsigned n = 0;
    for (;;) {
        const uint32_t len = pagani_bm_next(&b, req);
        if (!len) break;
        CHECK(len == 24u);
        CHECK(pagani_bm_next(&b, spare) == 0u);
        CHECK(pagani_bm_busy(&b) == 1);
        fwAnswer(f, req, rsp);
        const int r = pagani_bm_receive(&b, rsp, 24u);
        ++n;
        if (r == PbmCycleDone) break;
    }
    return n;
}

void testQtiProbesAndWrites()
{
    PbmState b;
    SimFw f;
    initQtiFw(f);
    pagani_bm_init(&b);

    // Before layout is known, ALL writes must be refused (-2).
    CHECK(pagani_bm_set(&b, PBM_OP_BATTERY_SET, PbmPropChargeControlLimit, 3000000u, 1u) == -2);
    CHECK(pagani_bm_set(&b, PBM_OP_USB_SET, PbmPropUsbInputLimit, 0u, 2u) == -2);

    pagani_bm_refresh(&b, 1);
    runCycle(b, f);
    CHECK(b.layout == PbmLayoutQti && b.layout_assumed == 0);
    // Cycle 1 triggered slow refresh_wanted=2 to read layout-dependent fields.
    runCycle(b, f);
    CHECK(pagani_bm_has(&b, PbmTemperature) && b.value[PbmTemperature] == 2920);
    CHECK(pagani_bm_has(&b, PbmChargeCounter) && b.value[PbmChargeCounter] == 7740000);
    CHECK(pagani_bm_has(&b, PbmDesign) && b.value[PbmDesign] == 8850000);
    CHECK(pagani_bm_has(&b, PbmFull) && b.value[PbmFull] == 8700000);
    CHECK(pagani_bm_has(&b, PbmCycles) && b.value[PbmCycles] == 42);
    CHECK(pagani_bm_has(&b, PbmChargeLimitMax) && b.value[PbmChargeLimitMax] == 12300000);
    CHECK(!pagani_bm_has(&b, PbmChargeEnable)); // OPLUS-only field skipped in QTI

    // On QTI, only standard QTI properties are permitted.
    CHECK(pagani_bm_set(&b, PBM_OP_BATTERY_SET, PbmPropOplusChargeEnable, 0u, 10u) == -2);
    CHECK(pagani_bm_set(&b, PBM_OP_BATTERY_SET, PbmPropOplusSetFull, 1u, 11u) == -2);
    CHECK(pagani_bm_set(&b, PBM_OP_USB_SET, PbmPropOplusRerunAicl, 0u, 12u) == -2);

    CHECK(pagani_bm_set(&b, PBM_OP_BATTERY_SET, PbmPropChargeControlLimit, 4000000u, 1u) == 0);
    CHECK(pagani_bm_set(&b, PBM_OP_USB_SET, PbmPropUsbInputLimit, 0u, 2u) == 0);
    uint8_t req[PBM_REQUEST_BYTES], rsp[24];
    CHECK(pagani_bm_next(&b, req) == 24u);
    fwAnswer(f, req, rsp);
    CHECK(pagani_bm_receive(&b, rsp, 24u) == PbmSetDone);
    CHECK(b.last_set.tag == 1u && b.last_set_result == 0 && b.sets_ok == 1u);
    CHECK(f.battery[10] == 4000000);

    CHECK(pagani_bm_next(&b, req) == 24u);
    fwAnswer(f, req, rsp);
    CHECK(pagani_bm_receive(&b, rsp, 24u) == PbmSetDone);
    CHECK(b.last_set.tag == 2u && b.last_set_result == 0 && b.sets_ok == 2u);
    CHECK(f.usb[5] == 0);
}

void testOplusProbeDetection()
{
    PbmState b;
    SimFw f;
    initOplusFw(f);
    pagani_bm_init(&b);
    pagani_bm_refresh(&b, 1);
    runCycle(b, f);
    CHECK(b.layout == PbmLayoutOplus && b.layout_assumed == 0);
    runCycle(b, f);
    CHECK(pagani_bm_has(&b, PbmTemperature) && b.value[PbmTemperature] == 2950);
    CHECK(pagani_bm_has(&b, PbmDesign) && b.value[PbmDesign] == 8850000);

    // Verify the OPLUS probe signature is retained and the zero probe selects QTI.
    CHECK(pagani_bm_layout_from_probes(1, 0, 1, 5) == PbmLayoutOplus);
    CHECK(pagani_bm_layout_from_probes(1, 0, 1, 0) == PbmLayoutQti);
}

void testUndecidedFallbackIsQtiAndRefusesWrites()
{
    PbmState b;
    SimFw f;
    initQtiFw(f);
    // Ambiguous probe values exercise the QTI fallback.
    f.battery[12] = 2000000;
    f.battery[13] = 5;
    pagani_bm_init(&b);

    for (int i = 0; i < 3; ++i) {
        pagani_bm_refresh(&b, 1);
        runCycle(b, f);
    }
    CHECK(b.layout == PbmLayoutQti);
    CHECK(b.layout_assumed == 1);
    // Must strictly refuse ALL writes while layout_assumed == 1.
    CHECK(pagani_bm_set(&b, PBM_OP_BATTERY_SET, PbmPropChargeControlLimit, 0u, 1u) == -2);
    CHECK(pagani_bm_set(&b, PBM_OP_USB_SET, PbmPropUsbInputLimit, 0u, 2u) == -2);
}

void testNotifyTimeoutAndStray()
{
    PbmState b;
    SimFw f;
    initQtiFw(f);
    pagani_bm_init(&b);

    uint8_t en[PBM_NOTIFY_REQUEST_BYTES];
    CHECK(pagani_bm_enable_request(en) == PBM_NOTIFY_REQUEST_BYTES);
    CHECK(pbat_le32(en) == PBM_OWNER && pbat_le32(en + 4) == PBM_TYPE_NOTIFY && pbat_le32(en + 8) == PBM_OP_SET_NOTIFY);

    uint8_t subAck[16] = {};
    pbat_put32(subAck, PBM_OWNER);
    pbat_put32(subAck + 4, PBM_TYPE_NOTIFY);
    pbat_put32(subAck + 8, PBM_OP_SET_NOTIFY);
    CHECK(pagani_bm_receive(&b, subAck, 16u) == PbmEnabled);
    CHECK(b.enabled == 1);

    uint8_t stray[24] = {};
    pbat_put32(stray, 0x800bu);
    CHECK(pagani_bm_receive(&b, stray, 24u) == PbmIgnored);
    CHECK(b.ignored == 1u);

    uint8_t notify[16] = {};
    pbat_put32(notify, PBM_OWNER);
    pbat_put32(notify + 4, PBM_TYPE_NOTIFY);
    pbat_put32(notify + 8, PBM_OP_NOTIFY);
    pbat_put32(notify + 12, 0x50u);
    CHECK(pagani_bm_receive(&b, notify, 16u) == PbmNotified);
    CHECK(b.notifications == 1u && b.cursor != 0xffu);

    // Timeout on first GET advances cursor and records timeout
    uint8_t req[PBM_REQUEST_BYTES];
    CHECK(pagani_bm_next(&b, req) == 24u);
    pagani_bm_timeout(&b);
    CHECK(b.timeouts == 1u && !pagani_bm_busy(&b));

    // Defensive NULL and out-of-bounds guards
    CHECK(pagani_bm_enable_request(nullptr) == 0u);
    CHECK(pagani_bm_property(nullptr, PbmStatus) == 0xffu);
    CHECK(pagani_bm_property(&b, -1) == 0xffu);
    CHECK(pagani_bm_property(&b, PbmFields) == 0xffu);
    CHECK(pagani_bm_set(nullptr, PBM_OP_USB_SET, PbmPropUsbInputLimit, 0u, 1u) == -2);
    CHECK(pagani_bm_set_vdm(nullptr, PbmPropXmVdmSeed, nullptr, 1u) == -2);
    CHECK(pagani_bm_next(nullptr, nullptr) == 0u);
    CHECK(pagani_bm_busy(nullptr) == 0);
    CHECK(pagani_bm_has(nullptr, 0) == 0);
    CHECK(pagani_bm_has(&b, -1) == 0);
    CHECK(pagani_bm_has(&b, PbmFields) == 0);
    CHECK(pagani_bm_receive(nullptr, nullptr, 0u) == PbmIgnored);
    pagani_bm_init(nullptr);
    pagani_bm_refresh(nullptr, 0);
    pagani_bm_timeout(nullptr);
}

void testXmVdmBlobCodec()
{
    PbmState b;
    SimFw f;
    initQtiFw(f);
    f.xm[PbmPropXmAdapterSvid] = 0x2717;
    f.xm[PbmPropXmPdo2] = 0x0002d12c;
    pagani_bm_init(&b);
    pagani_bm_refresh(&b, 1);
    runCycle(b, f);
    CHECK(b.layout == PbmLayoutQti && !b.layout_assumed);
    runCycle(b, f);
    CHECK(pagani_bm_has(&b, PbmXmAdapterSvid) && b.value[PbmXmAdapterSvid] == 0x2717);
    CHECK(pagani_bm_has(&b, PbmXmPdo2) && b.value[PbmXmPdo2] == 0x0002d12c);

    // OPLUS layout refuses PBM_OP_XM_SET
    PbmState op = b;
    op.layout = PbmLayoutOplus;
    const uint32_t words[4] = {0x11223344u, 0x55667788u, 0x99aabbccu, 0xddeeff01u};
    CHECK(pagani_bm_set_vdm(&op, PbmPropXmVdmSeed, words, 9u) == -2);

    // 32B VDM blob request layout: prop at +12, 16B payload at +16..+31
    CHECK(pagani_bm_set_vdm(&b, PbmPropXmVdmSeed, words, 9u) == 0);
    uint8_t req[PBM_VDM_REQUEST_BYTES] = {};
    CHECK(pagani_bm_next(&b, req) == PBM_VDM_REQUEST_BYTES);
    CHECK(pbat_le32(req) == PBM_OWNER && pbat_le32(req + 4) == PBM_TYPE_REQUEST && pbat_le32(req + 8) == PBM_OP_XM_SET);
    CHECK(pbat_le32(req + 12) == PbmPropXmVdmSeed);
    CHECK(pbat_le32(req + 16) == words[0] && pbat_le32(req + 20) == words[1]);
    CHECK(pbat_le32(req + 24) == words[2] && pbat_le32(req + 28) == words[3]);

    // 32-byte XM_SET reply completes with result == 0 (no status error at +20)
    uint8_t rsp[32] = {};
    pbat_put32(rsp, PBM_OWNER);
    pbat_put32(rsp + 4, PBM_TYPE_REQUEST);
    pbat_put32(rsp + 8, PBM_OP_XM_SET);
    pbat_put32(rsp + 12, PbmPropXmVdmSeed);
    pbat_put32(rsp + 16, 0xdeadbeefu);
    pbat_put32(rsp + 20, 0xffffffffu);
    CHECK(pagani_bm_receive(&b, rsp, 32u) == PbmSetDone);
    CHECK(b.last_set_result == 0 && b.sets_ok == 1u);
}

}  // namespace

int main()
{
    testQtiProbesAndWrites();
    testOplusProbeDetection();
    testUndecidedFallbackIsQtiAndRefusesWrites();
    testNotifyTimeoutAndStray();
    testXmVdmBlobCodec();
    if (failures) {
        std::printf("battmgr_host: %d FAILURE(S)\n", failures);
        return 1;
    }
    std::printf("battmgr_host: all passed\n");
    return 0;
}
