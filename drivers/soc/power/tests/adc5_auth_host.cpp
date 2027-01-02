// SPDX-License-Identifier: BSD-2-Clause-Patent
// ASan/UBSan host unit tests for MuyuAdc5Gen3.h and MuyuChargeAuth.h.
#include <cstdio>
#include <cstring>
#include "../MuyuAdc5Gen3.h"
#include "../MuyuChargeAuth.h"

namespace {

int failures = 0;

#define CHECK(expr)                                                                 \
    do {                                                                            \
        if (!(expr)) {                                                              \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);             \
            ++failures;                                                             \
        }                                                                           \
    } while (0)

bool hexEquals(const uint8_t *buf, size_t len, const char *hex)
{
    for (size_t i = 0; i < len; ++i) {
        uint8_t hi = muyupower::mippsauth::hexNibble(hex[2 * i]);
        uint8_t lo = muyupower::mippsauth::hexNibble(hex[2 * i + 1]);
        if (buf[i] != static_cast<uint8_t>((hi << 4) | lo)) return false;
    }
    return true;
}

void testFindSdam0()
{
    using namespace muyupower::adc5;
    uint32_t core[4096]{};
    uint32_t cnfg[256]{};
    core[0] = 0x70010000u;
    core[kSpmiFeaturesOff / 4] = 8u;
    core[(kSpmiApidMapOff + 4u * 3u) / 4u] = (kAdcSdam0Ppid << 8) | 1u;
    cnfg[3] = 0u;  // EE 0 owns APID 3

    FoundApid f;
    CHECK(findSdam0([&](uint32_t off) { return core[off / 4]; },
                    [&](uint32_t off) { return cnfg[off / 4]; }, 0u, f) == 0);
    CHECK(f.apid == 3 && f.owner == 0);

    // Wrong owner fails closed (rc=4).
    cnfg[3] = 2u;
    CHECK(findSdam0([&](uint32_t off) { return core[off / 4]; },
                    [&](uint32_t off) { return cnfg[off / 4]; }, 0u, f) == 4);

    // Missing PPID fails closed (rc=3).
    core[(kSpmiApidMapOff + 4u * 3u) / 4u] = 0x09100u;
    CHECK(findSdam0([&](uint32_t off) { return core[off / 4]; },
                    [&](uint32_t off) { return cnfg[off / 4]; }, 0u, f) == 3);

    // Bad APID count fails closed (rc=2).
    core[kSpmiFeaturesOff / 4] = 0u;
    CHECK(findSdam0([&](uint32_t off) { return core[off / 4]; },
                    [&](uint32_t off) { return cnfg[off / 4]; }, 0u, f) == 2);

    // Unsupported arbiter version fails closed (rc=1).
    core[0] = 0x50000000u;
    CHECK(findSdam0([&](uint32_t off) { return core[off / 4]; },
                    [&](uint32_t off) { return cnfg[off / 4]; }, 0u, f) == 1);
}

void testAdc5ScalingAndDevice()
{
    using namespace muyupower::adc5;
    // Live android-live-fdt.dtb vadc@9000 NTC channel IDs (SID, ch).
    static_assert(kQuietSid == 1u && kQuietCh == 0x47u);  // pmxr2230_quiet_therm
    static_assert(kCpuSid == 1u && kCpuCh == 0x45u);      // pmxr2230_ap_therm
    static_assert(kWifiSid == 7u && kWifiCh == 0x4cu);    // pm7550ba_wifi_therm
    static_assert(kChg0Sid == 7u && kChg0Ch == 0x49u);    // pm7550ba_charger_therm
    static_assert(kUsbSid == 7u && kUsbCh == 0x47u);      // pm7550ba_conn_therm

    int32_t mc = 0;
    // Code 8192 = half of 16384 -> R = 100k -> 25600 mc (25.6 C).
    CHECK(codeToTempMc(8192u, mc) == 0 && mc == 25600);
    // Sentinel & out-of-range codes rejected.
    CHECK(codeToTempMc(kUsrDataCheck, mc) == -22);
    CHECK(codeToTempMc(kRatioMaxAdc7, mc) == -22);
    CHECK(codeToTempMc(20000u, mc) == -22);

    // Simulated SDAM0 register file.
    struct SimSdam {
        uint8_t regs[256]{};
        uint32_t obsData = 0u;
        uint32_t wrData = 0u;
        bool convFault = false;
        bool timeoutEoc = false;
        uint16_t nextCode = 8192u;
        uint32_t statusVal = kArbDone;
    } sim;
    sim.regs[kRegPerphType] = kPerphTypeSdam;
    sim.regs[kRegHs] = kHsReady;
    sim.regs[kRegConvReq] = 0u;

    auto obsRd = [&](uint32_t off) -> uint32_t {
        if (off == kArbStatus) return sim.statusVal;
        if (off == kArbRdata0) return sim.obsData;
        return 0u;
    };
    auto obsWr = [&](uint32_t off, uint32_t val) {
        if (off == kArbCmd) {
            const uint8_t reg = static_cast<uint8_t>((val >> 4) & 0xffu);
            if (reg == kRegEocSts && !sim.timeoutEoc && !sim.convFault) {
                sim.obsData = kEocChan0;
            } else if (reg == kRegStatus1 && sim.convFault) {
                sim.obsData = kStatus1ConvFault;
            } else {
                sim.obsData = sim.regs[reg];
            }
        }
    };
    auto wrRd = [&](uint32_t off) -> uint32_t {
        return off == kArbStatus ? sim.statusVal : 0u;
    };
    auto wrWr = [&](uint32_t off, uint32_t val) {
        if (off == kArbWdata0) sim.wrData = val;
        if (off == kArbCmd) {
            const uint8_t reg = static_cast<uint8_t>((val >> 4) & 0xffu);
            sim.regs[reg] = static_cast<uint8_t>(sim.wrData);
            if (reg == kRegConvReq && (sim.wrData & kConvReqReq)) {
                sim.regs[kRegConvReq] = 0u;
                sim.regs[kRegCh0Data0] = static_cast<uint8_t>(sim.nextCode & 0xffu);
                sim.regs[kRegCh0Data1] = static_cast<uint8_t>(sim.nextCode >> 8);
            }
        }
    };
    auto delayUs = [](uint32_t) {};

    // Verify Device::read8/write8 serialize every SPMI transaction under Sm8750SpmiLock.
    Sm8750SpmiWords spmiWords{};
    Sm8750SpmiLockOps spmiOps{
        nullptr,
        [](void *) -> uintptr_t { return 1u; },
        [](void *, uintptr_t) {},
        [](void *) -> uint64_t { return 1ull; },
        [](void *) {},
        nullptr,
    };
    Sm8750SpmiLock spmiLock{&spmiWords, 0x504f5745u, 0u, &spmiOps, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    sm8750_spmi_host_lock = &spmiLock;

    Device dev(obsRd, obsWr, wrRd, wrWr, delayUs);
    CHECK(dev.probe() == 0 && dev.ready && dev.perphType == kPerphTypeSdam);
    CHECK(spmiLock.takes == 2u && spmiWords.owner == 0u && spmiLock.unbalanced == 0u);

    BoardTherms bt;
    dev.readBoardTherms(ChannelConfig{}, bt);
    CHECK(bt.boardValid() && bt.usbValid() && bt.faults == 0u);
    CHECK(bt.quietMc == 25600 && bt.usbMc == 25600);
    CHECK(spmiLock.takes > 20u && spmiWords.owner == 0u && spmiLock.unbalanced == 0u);
    sm8750_spmi_host_lock = nullptr;

    // Conversion fault clears error and reports -5.
    sim.convFault = true;
    int32_t tmp = 0;
    CHECK(dev.readThermMc(kQuietSid, kQuietCh, tmp) == -5);
    sim.convFault = false;

    // EOC timeout returns -60.
    sim.timeoutEoc = true;
    CHECK(dev.readThermMc(kQuietSid, kQuietCh, tmp) == -60);
    sim.timeoutEoc = false;

    // Wrong code returning < -30 C is rejected (-34).
    sim.nextCode = 16000u;
    CHECK(dev.readThermMc(kQuietSid, kQuietCh, tmp) == -34);

    // Wrong PERPH_TYPE fails closed (-19).
    sim.regs[kRegPerphType] = 0x10u;
    CHECK(dev.probe() == -19 && !dev.ready);
}

void testSha256AndHmacVectors()
{
    using namespace muyupower::mippsauth;
    uint8_t d[32];

    // FIPS 180-4 vector: SHA-256("")
    sha256(nullptr, 0u, d);
    CHECK(hexEquals(d, 32, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));

    // FIPS 180-4 vector: SHA-256("abc")
    const uint8_t abc[] = {'a', 'b', 'c'};
    sha256(abc, sizeof abc, d);
    CHECK(hexEquals(d, 32, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));

    // RFC 4231 test case 1: key = 0x0b * 20, data = "Hi There"
    uint8_t key[20];
    std::memset(key, 0x0bu, sizeof key);
    const char *msg = "Hi There";
    hmacSha256(key, sizeof key, reinterpret_cast<const uint8_t *>(msg), std::strlen(msg), d);
    CHECK(hexEquals(d, 32, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"));

    // VDM word endian round-trip.
    uint8_t bytes[16];
    for (uint8_t i = 0; i < 16; ++i) bytes[i] = static_cast<uint8_t>(i + 1u);
    uint32_t words[4];
    uint8_t back[16];
    vdmBytesToWords(bytes, words);
    CHECK(words[0] == 0x01020304u && words[3] == 0x0d0e0f10u);
    vdmWordsToBytes(words, back);
    CHECK(ctEqual(bytes, back, 16u));

    // Real MiPPS gauge verification (key 0 & key 1).
    uint8_t ch32[32];
    for (uint8_t i = 0; i < 32; ++i) ch32[i] = static_cast<uint8_t>(0xa0u + i);
    uint8_t gKey[32], gDig[32];
    unhex(gKey, kGaugeKeys[1], 32u);
    hmacSha256(gKey, 32u, ch32, 32u, gDig);
    CHECK(verifyGaugeDigest(ch32, gDig));
    gDig[0] ^= 1u;
    CHECK(!verifyGaugeDigest(ch32, gDig));

    // Real MiPPS adapter verification + reverse digest output.
    uint8_t ch16[16];
    for (uint8_t i = 0; i < 16; ++i) ch16[i] = static_cast<uint8_t>(0x30u + i);
    uint8_t full[32], rev[16];
    computeAdapterDigest(3u, ch16, 0x12345678u, full);
    CHECK(verifyAdapterDigest(3u, ch16, 0x12345678u, full, rev));
    CHECK(ctEqual(rev, full + 16, 16u));
    // Wrong adapter ID or wrong seed must fail verification.
    CHECK(!verifyAdapterDigest(3u, ch16, 0x12345679u, full, rev));
    CHECK(!verifyAdapterDigest(4u, ch16, 0x12345678u, full, rev));

    // sessionSeedVdmWords decodes real kSessionSeeds[0].
    uint32_t seedWords[4];
    sessionSeedVdmWords(0u, seedWords);
    CHECK(seedWords[0] == 0xd6e97705u && seedWords[3] == 0x8c7467b8u);
}

}  // namespace

int main()
{
    testFindSdam0();
    testAdc5ScalingAndDevice();
    testSha256AndHmacVectors();
    if (failures) {
        std::printf("adc5_auth_host: %d FAILURE(S)\n", failures);
        return 1;
    }
    std::printf("adc5_auth_host: ALL PASSED\n");
    return 0;
}
