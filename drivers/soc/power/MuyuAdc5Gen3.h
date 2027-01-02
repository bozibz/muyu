// SPDX-License-Identifier: BSD-2-Clause-Patent
// PMK8550 SPMI ADC5_GEN3 SDAM0 board thermistor reader for Xiaomi Pad 7 Pro (muyu, SM8635).
// Clean-room adapted from UniXNU-sheng ShengAdc5Gen3.h (BSD-2-Clause-Patent).
//
// Strictly gated in MuyuPower.cpp behind opt-in boot-arg `muyu-adc5-ntc=1` (default 0 pending
// live calibration on muyu PMXR2230 / PM7550BA channels). Fail-closed on arbiter version,
// APID ownership (EE 0 required), SDAM PERPH_TYPE (0x2e), sentinel (0x8000), and range (-30..110 C).
// Pure freestanding C++20 header: integer-only math, zero heap allocations.
#pragma once

#include <stdint.h>
#if defined(KERNEL)
#include <Sm8750Spmi.h>
#else
#include "../../common/include/Sm8750Spmi.h"
#endif

#if defined(__APPLE__) && defined(KERNEL)
#define MUYU_ADC5_RO_CONST __attribute__((section("__DATA_CONST,__const")))
#else
#define MUYU_ADC5_RO_CONST
#endif

namespace muyupower::adc5 {

// SPMI PMIC Arbiter v7 register layout (verified in muyu-live-fdt.dtb).
constexpr uint64_t kSpmiCoreBase = 0x0c400000ULL;
constexpr uint64_t kSpmiCnfgBase = 0x0c42d000ULL;
constexpr uint64_t kSpmiObsvBase = 0x0c440000ULL;
constexpr uint64_t kSpmiChnlBase = 0x0c500000ULL;
constexpr uint32_t kSpmiCoreBytes = 0x3000u;
constexpr uint32_t kSpmiCnfgBytes = 0x4000u;
constexpr uint32_t kSpmiObsvStride = 0x20u;
constexpr uint32_t kSpmiChnlStride = 0x1000u;
constexpr uint32_t kSpmiVersionV7Min = 0x70000000u;
constexpr uint32_t kSpmiVersionV8Min = 0x80000000u;
constexpr uint32_t kSpmiFeaturesOff = 0x04u;
constexpr uint32_t kSpmiFeaturesApidsMask = 0x7ffu;
constexpr uint32_t kSpmiApidMapOff = 0x2000u;
constexpr uint32_t kSpmiMaxApids = 1024u;

// Arbiter channel command/status/data offsets.
constexpr uint32_t kArbCmd = 0x00u;
constexpr uint32_t kArbConfig = 0x04u;
constexpr uint32_t kArbStatus = 0x08u;
constexpr uint32_t kArbWdata0 = 0x10u;
constexpr uint32_t kArbRdata0 = 0x18u;
constexpr uint32_t kArbOpExtReadl = 0x01u;
constexpr uint32_t kArbOpExtWritel = 0x00u;
constexpr uint32_t kArbDone = 1u << 0;
constexpr uint32_t kArbFailure = 1u << 1;
constexpr uint32_t kArbDenied = 1u << 2;
constexpr uint32_t kArbDropped = 1u << 3;
constexpr uint32_t kArbPollMax = 250u;   // bounded IRQ-off poll matching Sm8750Spmi.h kPollUs
constexpr uint32_t kArbDrainMax = 250u;  // bounded post-timeout drain before releasing bus lock

// PMK8550 ADC5_GEN3 SDAM0 peripheral (SID 0, 0x9000).
constexpr uint16_t kAdcSdam0Ppid = 0x090u;
constexpr uint8_t kRegPerphType = 0x04u;
constexpr uint8_t kPerphTypeSdam = 0x2eu;
constexpr uint8_t kRegHs = 0x45u;
constexpr uint8_t kHsReady = 0x01u;
constexpr uint8_t kRegStatus1 = 0x46u;
constexpr uint8_t kStatus1ConvFault = 0x80u;
constexpr uint8_t kRegEocSts = 0x4au;
constexpr uint8_t kEocChan0 = 0x01u;
constexpr uint8_t kRegEocClr = 0x4bu;
constexpr uint8_t kRegConvErrClr = 0x4eu;
constexpr uint8_t kConvErrClrReq = 0x01u;

constexpr uint8_t kRegSid = 0x4fu;
constexpr uint8_t kSidMask = 0x0fu;
constexpr uint8_t kRegPerphCh = 0x50u;
constexpr uint8_t kChanConvReq = 0x80u;
constexpr uint8_t kRegTimerSel = 0x51u;
constexpr uint8_t kTimeImmediate = 0x01u;
constexpr uint8_t kRegDigParam = 0x52u;
constexpr uint8_t kDigCalMask = 0x30u;
constexpr uint8_t kDigCalRatiometric = 0x10u;
constexpr uint8_t kDigDecMask = 0x0cu;
constexpr uint8_t kDigDec85 = 0x00u;
constexpr uint8_t kRegFastAvg = 0x53u;
constexpr uint8_t kFastAvgEn = 0x80u;
constexpr uint8_t kFastAvgMask = 0x07u;
constexpr uint8_t kRegChSelCtl = 0x54u;
constexpr uint8_t kRegDelayCtl = 0x55u;
constexpr uint8_t kDelayMask = 0x0fu;
constexpr uint8_t kDelay200Us = 0x02u;

constexpr uint8_t kRegCh0Data0 = 0x5cu;
constexpr uint8_t kRegCh0Data1 = 0x5du;
constexpr uint8_t kRegConvReq = 0xe5u;
constexpr uint8_t kConvReqReq = 0x01u;

// Scaling constants (SCALE_HW_CALIB_THERM_100K_PU_PM7).
constexpr uint16_t kUsrDataCheck = 0x8000u;
constexpr uint16_t kRatioMaxAdc7 = 16384u;
constexpr int64_t kPullUp100k = 100000LL;

// Bounded poll limits.
constexpr uint32_t kHsRetries = 150u;
constexpr uint32_t kHsDelayUs = 100u;
constexpr uint32_t kEocRetries = 60u;
constexpr uint32_t kEocDelayUs = 200u;

// Valid board NTC temperature range (-30 C .. 110 C).
constexpr int32_t kTempMinMc = -30000;
constexpr int32_t kTempMaxMc = 110000;

// Board thermistor channels verified against live android-live-fdt.dtb vadc@9000
// (all qcom,ratiometric, hw-settle-time=0xc8 / 200 us, pre-scaling=<1 1>, adc-tm-type=<1>;
// keep muyu-adc5-ntc=0 default pending live macOS/XNU readback calibration).
constexpr uint8_t kQuietSid = 1u;
constexpr uint8_t kQuietCh = 0x47u;  // pmxr2230_quiet_therm (reg=<0x147>)
constexpr uint8_t kCpuSid = 1u;
constexpr uint8_t kCpuCh = 0x45u;    // pmxr2230_ap_therm (reg=<0x145>)
constexpr uint8_t kWifiSid = 7u;
constexpr uint8_t kWifiCh = 0x4cu;   // pm7550ba_wifi_therm (reg=<0x74c>)
constexpr uint8_t kChg0Sid = 7u;
constexpr uint8_t kChg0Ch = 0x49u;   // pm7550ba_charger_therm (reg=<0x749>)
constexpr uint8_t kUsbSid = 7u;
constexpr uint8_t kUsbCh = 0x47u;    // pm7550ba_conn_therm (reg=<0x747>)

constexpr uint32_t kBitQuiet = 1u << 0;
constexpr uint32_t kBitCpu = 1u << 1;
constexpr uint32_t kBitWifi = 1u << 2;
constexpr uint32_t kBitChg0 = 1u << 3;
constexpr uint32_t kBitUsb = 1u << 4;
constexpr uint32_t kMaskVirtual = kBitQuiet | kBitCpu | kBitWifi | kBitChg0;

struct MapPt {
    int32_t rOhm;
    int32_t tempMc;
};

// 100k pull-up NTCG104EF104 LUT (qcom-vadc-common adcmap7_100k, 168 points).
static const MapPt kAdcmap7_100k[168] MUYU_ADC5_RO_CONST = {
    { 4250657, -40960 }, { 3962085, -39936 }, { 3694875, -38912 }, { 3447322, -37888 },
    { 3217867, -36864 }, { 3005082, -35840 }, { 2807660, -34816 }, { 2624405, -33792 },
    { 2454218, -32768 }, { 2296094, -31744 }, { 2149108, -30720 }, { 2012414, -29696 },
    { 1885232, -28672 }, { 1766846, -27648 }, { 1656598, -26624 }, { 1553884, -25600 },
    { 1458147, -24576 }, { 1368873, -23552 }, { 1285590, -22528 }, { 1207863, -21504 },
    { 1135290, -20480 }, { 1067501, -19456 }, { 1004155, -18432 }, {  944935, -17408 },
    {  889550, -16384 }, {  837731, -15360 }, {  789229, -14336 }, {  743813, -13312 },
    {  701271, -12288 }, {  661405, -11264 }, {  624032, -10240 }, {  588982,  -9216 },
    {  556100,  -8192 }, {  525239,  -7168 }, {  496264,  -6144 }, {  469050,  -5120 },
    {  443480,  -4096 }, {  419448,  -3072 }, {  396851,  -2048 }, {  375597,  -1024 },
    {  355598,      0 }, {  336775,   1024 }, {  319052,   2048 }, {  302359,   3072 },
    {  286630,   4096 }, {  271806,   5120 }, {  257829,   6144 }, {  244646,   7168 },
    {  232209,   8192 }, {  220471,   9216 }, {  209390,  10240 }, {  198926,  11264 },
    {  189040,  12288 }, {  179698,  13312 }, {  170868,  14336 }, {  162519,  15360 },
    {  154622,  16384 }, {  147150,  17408 }, {  140079,  18432 }, {  133385,  19456 },
    {  127046,  20480 }, {  121042,  21504 }, {  115352,  22528 }, {  109960,  23552 },
    {  104848,  24576 }, {  100000,  25600 }, {   95402,  26624 }, {   91038,  27648 },
    {   86897,  28672 }, {   82965,  29696 }, {   79232,  30720 }, {   75686,  31744 },
    {   72316,  32768 }, {   69114,  33792 }, {   66070,  34816 }, {   63176,  35840 },
    {   60423,  36864 }, {   57804,  37888 }, {   55312,  38912 }, {   52940,  39936 },
    {   50681,  40960 }, {   48531,  41984 }, {   46482,  43008 }, {   44530,  44032 },
    {   42670,  45056 }, {   40897,  46080 }, {   39207,  47104 }, {   37595,  48128 },
    {   36057,  49152 }, {   34590,  50176 }, {   33190,  51200 }, {   31853,  52224 },
    {   30577,  53248 }, {   29358,  54272 }, {   28194,  55296 }, {   27082,  56320 },
    {   26020,  57344 }, {   25004,  58368 }, {   24033,  59392 }, {   23104,  60416 },
    {   22216,  61440 }, {   21367,  62464 }, {   20554,  63488 }, {   19776,  64512 },
    {   19031,  65536 }, {   18318,  66560 }, {   17636,  67584 }, {   16982,  68608 },
    {   16355,  69632 }, {   15755,  70656 }, {   15180,  71680 }, {   14628,  72704 },
    {   14099,  73728 }, {   13592,  74752 }, {   13106,  75776 }, {   12640,  76800 },
    {   12192,  77824 }, {   11762,  78848 }, {   11350,  79872 }, {   10954,  80896 },
    {   10574,  81920 }, {   10209,  82944 }, {    9858,  83968 }, {    9521,  84992 },
    {    9197,  86016 }, {    8886,  87040 }, {    8587,  88064 }, {    8299,  89088 },
    {    8023,  90112 }, {    7757,  91136 }, {    7501,  92160 }, {    7254,  93184 },
    {    7017,  94208 }, {    6789,  95232 }, {    6570,  96256 }, {    6358,  97280 },
    {    6155,  98304 }, {    5959,  99328 }, {    5770, 100352 }, {    5588, 101376 },
    {    5412, 102400 }, {    5243, 103424 }, {    5080, 104448 }, {    4923, 105472 },
    {    4771, 106496 }, {    4625, 107520 }, {    4484, 108544 }, {    4348, 109568 },
    {    4217, 110592 }, {    4090, 111616 }, {    3968, 112640 }, {    3850, 113664 },
    {    3736, 114688 }, {    3626, 115712 }, {    3519, 116736 }, {    3417, 117760 },
    {    3317, 118784 }, {    3221, 119808 }, {    3129, 120832 }, {    3039, 121856 },
    {    2952, 122880 }, {    2868, 123904 }, {    2787, 124928 }, {    2709, 125952 },
    {    2633, 126976 }, {    2560, 128000 }, {    2489, 129024 }, {    2420, 130048 },
};

struct FoundApid {
    uint32_t version = 0u;
    uint32_t apids = 0u;
    int apid = -1;
    int owner = -1;
};

struct BoardTherms {
    int32_t quietMc = 0;
    int32_t cpuMc = 0;
    int32_t wifiMc = 0;
    int32_t charger0Mc = 0;
    int32_t usbMc = 0;
    uint32_t validMask = 0u;
    uint32_t faults = 0u;

    bool boardValid() const { return (validMask & kMaskVirtual) == kMaskVirtual; }
    bool usbValid() const { return (validMask & kBitUsb) != 0u; }
};

struct ChannelConfig {
    uint8_t quietSid = kQuietSid, quietCh = kQuietCh;
    uint8_t cpuSid = kCpuSid, cpuCh = kCpuCh;
    uint8_t wifiSid = kWifiSid, wifiCh = kWifiCh;
    uint8_t chg0Sid = kChg0Sid, chg0Ch = kChg0Ch;
    uint8_t usbSid = kUsbSid, usbCh = kUsbCh;
};

// Build SPMI v7 extended register command word.
static inline uint32_t makeCmd(uint32_t opcode, uint8_t reg, uint32_t byteCountMinus1)
{
    return (opcode << 27) | (static_cast<uint32_t>(reg) << 4) | (byteCountMinus1 & 0x7u);
}

// Locate PMK8550 ADC5_GEN3 SDAM0 (PPID 0x090) owned by targetEe.
// Returns 0 on success; 1=bad version, 2=bad APID count, 3=not found, 4=wrong EE owner.
template <typename CoreRead32, typename CnfgRead32>
static inline int findSdam0(CoreRead32 &&coreRd, CnfgRead32 &&cnfgRd, uint32_t targetEe, FoundApid &f)
{
    f = FoundApid{};
    f.version = coreRd(0u);
    f.apids = coreRd(kSpmiFeaturesOff) & kSpmiFeaturesApidsMask;
    if (f.version < kSpmiVersionV7Min || f.version >= kSpmiVersionV8Min) return 1;
    if (!f.apids || f.apids > kSpmiMaxApids) return 2;
    for (uint32_t i = 0u; i < f.apids; ++i) {
        const uint32_t map = coreRd(kSpmiApidMapOff + 4u * i);
        if (!map || ((map >> 8) & 0xfffu) != kAdcSdam0Ppid) continue;
        const int owner = static_cast<int>(cnfgRd(4u * i) & 7u);
        if (f.apid < 0 || owner == static_cast<int>(targetEe)) {
            f.apid = static_cast<int>(i);
            f.owner = owner;
        }
    }
    if (f.apid < 0) return 3;
    if (f.owner != static_cast<int>(targetEe)) return 4;
    return 0;
}

// Scale raw 14-bit ratiometric ADC7 code via adcmap7_100k.
static inline int codeToTempMc(uint16_t adcCode, int32_t &tempMcOut)
{
    if (adcCode == kUsrDataCheck || adcCode >= kRatioMaxAdc7) return -22;
    const int64_t denom = static_cast<int64_t>(kRatioMaxAdc7) - static_cast<int64_t>(adcCode);
    const int64_t resistance = (static_cast<int64_t>(adcCode) * kPullUp100k) / denom;
    constexpr unsigned count = sizeof(kAdcmap7_100k) / sizeof(kAdcmap7_100k[0]);
    unsigned i = 0u;
    while (i < count && static_cast<int64_t>(kAdcmap7_100k[i].rOhm) > resistance) ++i;
    if (i == 0u) {
        tempMcOut = kAdcmap7_100k[0].tempMc;
    } else if (i >= count) {
        tempMcOut = kAdcmap7_100k[count - 1u].tempMc;
    } else {
        const int64_t x0 = kAdcmap7_100k[i - 1u].rOhm;
        const int64_t y0 = kAdcmap7_100k[i - 1u].tempMc;
        const int64_t x1 = kAdcmap7_100k[i].rOhm;
        const int64_t y1 = kAdcmap7_100k[i].tempMc;
        tempMcOut = (x1 == x0) ? static_cast<int32_t>(y0)
                               : static_cast<int32_t>(y0 + ((resistance - x0) * (y1 - y0)) / (x1 - x0));
    }
    return 0;
}

// Freestanding ADC5_GEN3 SDAM0 device driver parametrized on SPMI bus callbacks.
template <typename ObsRead32, typename ObsWrite32, typename WrRead32, typename WrWrite32, typename DelayUs>
class Device {
  public:
    bool ready = false;
    uint8_t perphType = 0u;

    Device(ObsRead32 obsRd, ObsWrite32 obsWr, WrRead32 wrRd, WrWrite32 wrWr, DelayUs delayUs)
        : obsRd_(obsRd), obsWr_(obsWr), wrRd_(wrRd), wrWr_(wrWr), delayUs_(delayUs) {}

    int waitObs() const
    {
        for (uint32_t i = 0u; i < kArbPollMax; ++i) {
            const uint32_t st = obsRd_(kArbStatus);
            if (st & kArbDone) {
                if (st & kArbFailure) return -5;
                if (st & kArbDenied) return -13;
                if (st & kArbDropped) return -11;
                return 0;
            }
            delayUs_(1u);
        }
        for (uint32_t i = 0u; i < kArbDrainMax && !(obsRd_(kArbStatus) & kArbDone); ++i) delayUs_(1u);
        return -60;
    }

    int waitWr() const
    {
        for (uint32_t i = 0u; i < kArbPollMax; ++i) {
            const uint32_t st = wrRd_(kArbStatus);
            if (st & kArbDone) {
                if (st & kArbFailure) return -5;
                if (st & kArbDenied) return -13;
                if (st & kArbDropped) return -11;
                return 0;
            }
            delayUs_(1u);
        }
        for (uint32_t i = 0u; i < kArbDrainMax && !(wrRd_(kArbStatus) & kArbDone); ++i) delayUs_(1u);
        return -60;
    }

    int read8(uint8_t reg, uint8_t &val) const
    {
        // Serialize every SPMI arbiter transaction under the shared bus-wide spinlock (Sm8750Spmi.h).
        sm8750spmi::Hold hold;
        obsWr_(kArbCmd, makeCmd(kArbOpExtReadl, reg, 0u));
        const int rc = waitObs();
        if (rc) return rc;
        val = static_cast<uint8_t>(obsRd_(kArbRdata0));
        return 0;
    }

    int write8(uint8_t reg, uint8_t val) const
    {
        // Serialize every SPMI arbiter transaction under the shared bus-wide spinlock (Sm8750Spmi.h).
        sm8750spmi::Hold hold;
        wrWr_(kArbWdata0, val);
        wrWr_(kArbCmd, makeCmd(kArbOpExtWritel, reg, 0u));
        return waitWr();
    }

    // Read-only identity verification before any SDAM writes.
    int probe()
    {
        ready = false;
        uint8_t ptype = 0u, hs = 0u;
        int rc = read8(kRegPerphType, ptype);
        if (rc) return rc;
        perphType = ptype;
        if (ptype != kPerphTypeSdam) return -19;
        rc = read8(kRegHs, hs);
        if (rc) return rc;
        ready = true;
        return 0;
    }

    int waitHandshake() const
    {
        uint8_t hs = 0u, req = 1u;
        for (uint32_t n = 0u; n < kHsRetries; ++n) {
            int rc = read8(kRegHs, hs);
            if (rc) return rc;
            if (hs == kHsReady) {
                rc = read8(kRegConvReq, req);
                if (rc) return rc;
                if (req == 0u) return 0;
            }
            delayUs_(kHsDelayUs);
        }
        return -60;
    }

    int clearStatus(uint8_t clrReg, uint8_t clrVal) const
    {
        int rc = write8(clrReg, clrVal);
        if (rc) return rc;
        rc = write8(kRegPerphCh, 0u);
        if (rc) return rc;
        return write8(kRegConvReq, kConvReqReq);
    }

    int convertRatiometric100k(uint8_t sid, uint8_t chan, uint16_t &codeOut) const
    {
        if (!ready) return -22;
        int rc = waitHandshake();
        if (rc) return rc;

        uint8_t buf[7] = {};
        for (uint8_t i = 0u; i < 7u; ++i) {
            rc = read8(static_cast<uint8_t>(kRegSid + i), buf[i]);
            if (rc) return rc;
        }
        buf[0] = static_cast<uint8_t>(sid & kSidMask);
        buf[1] = kChanConvReq;
        buf[2] = kTimeImmediate;
        buf[3] = static_cast<uint8_t>((buf[3] & static_cast<uint8_t>(~(kDigCalMask | kDigDecMask))) |
                                      kDigCalRatiometric | kDigDec85);
        buf[4] = static_cast<uint8_t>((buf[4] & static_cast<uint8_t>(~kFastAvgMask)) | kFastAvgEn);
        buf[5] = chan;
        buf[6] = static_cast<uint8_t>((buf[6] & static_cast<uint8_t>(~kDelayMask)) | kDelay200Us);

        for (uint8_t i = 0u; i < 7u; ++i) {
            rc = write8(static_cast<uint8_t>(kRegSid + i), buf[i]);
            if (rc) return rc;
        }
        rc = write8(kRegConvReq, kConvReqReq);
        if (rc) return rc;

        uint8_t eoc = 0u, st1 = 0u;
        bool done = false;
        for (uint32_t n = 0u; n < kEocRetries; ++n) {
            rc = read8(kRegEocSts, eoc);
            if (rc) return rc;
            if (eoc & kEocChan0) {
                done = true;
                break;
            }
            rc = read8(kRegStatus1, st1);
            if (rc) return rc;
            if (st1 & kStatus1ConvFault) {
                (void)clearStatus(kRegConvErrClr, kConvErrClrReq);
                return -5;
            }
            delayUs_(kEocDelayUs);
        }
        if (!done) return -60;

        uint8_t d0 = 0u, d1 = 0u;
        rc = read8(kRegCh0Data0, d0);
        if (!rc) rc = read8(kRegCh0Data1, d1);
        const int clrRc = clearStatus(kRegEocClr, kEocChan0);
        if (rc) return rc;
        if (clrRc) return clrRc;

        const uint16_t code = static_cast<uint16_t>((static_cast<uint16_t>(d1) << 8) | d0);
        if (code == kUsrDataCheck || code >= kRatioMaxAdc7) return -22;
        codeOut = code;
        return 0;
    }

    int readThermMc(uint8_t sid, uint8_t chan, int32_t &tempMcOut) const
    {
        uint16_t code = 0u;
        int rc = convertRatiometric100k(sid, chan, code);
        if (rc) return rc;
        int32_t mc = 0;
        rc = codeToTempMc(code, mc);
        if (rc) return rc;
        if (mc < kTempMinMc || mc > kTempMaxMc) return -34;
        tempMcOut = mc;
        return 0;
    }

    void readBoardTherms(const ChannelConfig &cfg, BoardTherms &out) const
    {
        out = BoardTherms{};
        if (!ready) return;
        struct Item { uint8_t sid, ch; uint32_t bit; int32_t *dst; };
        const Item items[5] = {
            { cfg.quietSid, cfg.quietCh, kBitQuiet, &out.quietMc },
            { cfg.cpuSid,   cfg.cpuCh,   kBitCpu,   &out.cpuMc },
            { cfg.wifiSid,  cfg.wifiCh,  kBitWifi,  &out.wifiMc },
            { cfg.chg0Sid,  cfg.chg0Ch,  kBitChg0,  &out.charger0Mc },
            { cfg.usbSid,   cfg.usbCh,   kBitUsb,   &out.usbMc },
        };
        for (const Item &it : items) {
            int32_t mc = 0;
            if (readThermMc(it.sid, it.ch, mc) == 0) {
                *it.dst = mc;
                out.validMask |= it.bit;
            } else {
                ++out.faults;
            }
        }
    }

  private:
    ObsRead32 obsRd_;
    ObsWrite32 obsWr_;
    WrRead32 wrRd_;
    WrWrite32 wrWr_;
    DelayUs delayUs_;
};

}  // namespace muyupower::adc5
