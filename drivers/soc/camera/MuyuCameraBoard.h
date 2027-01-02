// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// MuyuCameraBoard.h - Verified SM8635 (muyu, cliffs) camera subsystem board constants.
//
// Bus, IRQ, clock, GPIO and supply routes are from the board's live FDT.
// Android probe logs identify the modules and expected chip IDs. The vendor
// module records specify the register addresses. Neither establishes a
// successful physical read on this OS, let alone a streaming mode.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace muyu_cam {

// ---------------------------------------------------------------------------
// Clock controller & GDSCs (cam_cc @ 0xade0000, size 0x20000)
// ---------------------------------------------------------------------------
inline constexpr uint64_t kCamCcPa             = 0x0ADE0000ULL;
inline constexpr uint32_t kCamCcSize           = 0x00020000U;
inline constexpr uint64_t kCamCcCrmcPa         = 0x0ADDA000ULL;
inline constexpr uint32_t kCamCcCrmcSize       = 0x00002000U;

// GDSC physical addresses (verbatim from live-fdt.dts)
inline constexpr uint64_t kGdscBpsPa           = 0x0ADF0004ULL;
inline constexpr uint64_t kGdscIpe0Pa          = 0x0ADF0080ULL;
inline constexpr uint64_t kGdscIfe0Pa          = 0x0ADF1004ULL;
inline constexpr uint64_t kGdscIfe1Pa          = 0x0ADF2004ULL;
inline constexpr uint64_t kGdscIfe2Pa          = 0x0ADF2054ULL;
inline constexpr uint64_t kGdscSfe0Pa          = 0x0ADF3058ULL;
inline constexpr uint64_t kGdscSfe1Pa          = 0x0ADF30A8ULL;
inline constexpr uint64_t kGdscTitanTopPa      = 0x0ADF32BCULL;

// GDSC offsets relative to cam_cc base
inline constexpr uint32_t kGdscBpsOff          = static_cast<uint32_t>(kGdscBpsPa - kCamCcPa);
inline constexpr uint32_t kGdscIpe0Off         = static_cast<uint32_t>(kGdscIpe0Pa - kCamCcPa);
inline constexpr uint32_t kGdscIfe0Off         = static_cast<uint32_t>(kGdscIfe0Pa - kCamCcPa);
inline constexpr uint32_t kGdscIfe1Off         = static_cast<uint32_t>(kGdscIfe1Pa - kCamCcPa);
inline constexpr uint32_t kGdscIfe2Off         = static_cast<uint32_t>(kGdscIfe2Pa - kCamCcPa);
inline constexpr uint32_t kGdscSfe0Off         = static_cast<uint32_t>(kGdscSfe0Pa - kCamCcPa);
inline constexpr uint32_t kGdscSfe1Off         = static_cast<uint32_t>(kGdscSfe1Pa - kCamCcPa);
inline constexpr uint32_t kGdscTitanTopOff     = static_cast<uint32_t>(kGdscTitanTopPa - kCamCcPa);

static_assert(kGdscTitanTopOff == 0x132BCU, "cam_cc_titan_top_gdsc offset mismatch");
static_assert(kGdscBpsOff      == 0x10004U, "bps_gdsc offset mismatch");
static_assert(kGdscIpe0Off     == 0x10080U, "ipe_0_gdsc offset mismatch");
static_assert(kGdscIfe0Off     == 0x11004U, "ife_0_gdsc offset mismatch");
static_assert(kGdscIfe1Off     == 0x12004U, "ife_1_gdsc offset mismatch");
static_assert(kGdscIfe2Off     == 0x12054U, "ife_2_gdsc offset mismatch");
static_assert(kGdscSfe0Off     == 0x13058U, "sfe_0_gdsc offset mismatch");
static_assert(kGdscSfe1Off     == 0x130A8U, "sfe_1_gdsc offset mismatch");

// Optional GDSCs present in android-live-fdt.dtb with status = "disabled".
// Intentionally excluded from active kGdscTable.
inline constexpr uint64_t kGdscSbiPa           = 0x0ADF00E4ULL;
inline constexpr uint64_t kGdscSfe2Pa          = 0x0ADF30F8ULL;
inline constexpr uint32_t kGdscSbiOff          = static_cast<uint32_t>(kGdscSbiPa - kCamCcPa);
inline constexpr uint32_t kGdscSfe2Off         = static_cast<uint32_t>(kGdscSfe2Pa - kCamCcPa);
static_assert(kGdscSbiOff      == 0x100E4U, "cam_cc_sbi_gdsc offset mismatch");
static_assert(kGdscSfe2Off     == 0x130F8U, "cam_cc_sfe_2_gdsc offset mismatch");

// Standard Qualcomm GDSCR register layout
inline constexpr uint32_t kGdscCfgOff          = 0x04U;
inline constexpr uint32_t kGdscrSwCollapseBit  = (1U << 0);
inline constexpr uint32_t kGdscrHwControlBit   = (1U << 1);
inline constexpr uint32_t kGdscrPowerOnBit     = (1U << 31);
inline constexpr uint32_t kGdscCfgPwrDownAck   = (1U << 15);
inline constexpr uint32_t kGdscCfgPwrUpAck     = (1U << 16);

// Bitmask indices for tracking active camera GDSCs
enum GdscBit : uint32_t {
    kGdscBitTitanTop = (1U << 0),
    kGdscBitBps      = (1U << 1),
    kGdscBitIpe0     = (1U << 2),
    kGdscBitIfe0     = (1U << 3),
    kGdscBitIfe1     = (1U << 4),
    kGdscBitIfe2     = (1U << 5),
    kGdscBitSfe0     = (1U << 6),
    kGdscBitSfe1     = (1U << 7),
};

struct GdscDesc {
    uint32_t    bit;
    uint32_t    offset;
    const char *name;
};

// Dependency-ordered GDSC list: Titan Top first (parent), sub-GDSCs after.
// Power-down/rollback iterates in exact reverse order.
inline constexpr GdscDesc kGdscTable[] = {
    { kGdscBitTitanTop, kGdscTitanTopOff, "cam_cc_titan_top_gdsc" },
    { kGdscBitBps,      kGdscBpsOff,      "bps_gdsc"              },
    { kGdscBitIpe0,     kGdscIpe0Off,     "ipe_0_gdsc"            },
    { kGdscBitIfe0,     kGdscIfe0Off,     "ife_0_gdsc"            },
    { kGdscBitIfe1,     kGdscIfe1Off,     "ife_1_gdsc"            },
    { kGdscBitIfe2,     kGdscIfe2Off,     "ife_2_gdsc"            },
    { kGdscBitSfe0,     kGdscSfe0Off,     "sfe_0_gdsc"            },
    { kGdscBitSfe1,     kGdscSfe1Off,     "sfe_1_gdsc"            },
};
inline constexpr size_t kGdscCount = sizeof(kGdscTable) / sizeof(kGdscTable[0]);

// Camera RPMh power rails & BCM names (withdrawn on sleep)
inline constexpr const char *kRpmhMmcxName = "mmcx.lvl";
inline constexpr const char *kRpmhMxcName  = "mxc.lvl";
inline constexpr const char *kRpmhMm0Name  = "MM0";
inline constexpr const char *kRpmhMm1Name  = "MM1";

enum VoteBit : uint32_t {
    kVoteBitMmcx = (1U << 0),
    kVoteBitMxc  = (1U << 1),
    kVoteBitMm0  = (1U << 2),
    kVoteBitMm1  = (1U << 3),
    kVoteBitAll  = kVoteBitMmcx | kVoteBitMxc | kVoteBitMm0 | kVoteBitMm1,
};

// Default minimum corner voltage levels (vlvl) for SM8635 camera subsystem
inline constexpr uint32_t kDefaultMmcxFloorVlvl = 0x140U; // NOM_L1 boot display floor
inline constexpr uint32_t kDefaultMmcxNeedVlvl  = 0x040U; // LOW_SVS
inline constexpr uint32_t kDefaultMxcNeedVlvl   = 0x040U; // LOW_SVS

// ---------------------------------------------------------------------------
// CPAS, CAMNOC, Camera RPMh / CESTA
// ---------------------------------------------------------------------------
inline constexpr uint64_t kCamCpasPa           = 0x0AC13000ULL;
inline constexpr uint64_t kCamNocPa            = 0x0AC19000ULL;
inline constexpr uint64_t kCamRpmhPa           = 0x0BBF0000ULL;
inline constexpr uint64_t kCamCestaPa          = 0x0ADD7000ULL;
inline constexpr uint64_t kCmdDbPa             = 0x81C60000ULL;
inline constexpr uint32_t kCmdDbSize           = 0x00020000U;
inline constexpr uint32_t kCamCpasSpi          = 0x1CBU; // 459

// ---------------------------------------------------------------------------
// Control buses (Rear CCI0 vs Front GENI SE8 I2C)
// ---------------------------------------------------------------------------
inline constexpr uint64_t kCamCci0Pa           = 0x0AC15000ULL;
inline constexpr uint32_t kCamCci0Size         = 0x00001000U;
inline constexpr uint32_t kCamCci0Spi          = 0x1AAU; // 426
inline constexpr uint32_t kRearCciMaster       = 1U;
inline constexpr uint32_t kRearCciSourceHz     = 37500000U;
inline constexpr uint32_t kRearCciSourceClk    = 0x20U;
inline constexpr uint32_t kRearCciBranchClk    = 0x1FU;
inline constexpr uint32_t kRearCciM1SdaGpio    = 72U;
inline constexpr uint32_t kRearCciM1SclGpio    = 73U;

inline constexpr uint64_t kQupv3Se8I2cPa       = 0x00880000ULL;
inline constexpr uint32_t kQupv3Se8I2cSpi      = 0x175U; // 373
inline constexpr uint32_t kFrontI2cSdaGpio     = 0U;
inline constexpr uint32_t kFrontI2cSclGpio     = 1U;
inline constexpr uint8_t  kFrontSensorI2cAddr7 = 0x20U;
inline constexpr uint8_t  kFrontEepromI2cAddr7 = 0x51U;

// ---------------------------------------------------------------------------
// CSIPHY blocks, supplies, CAMCC clocks & AON handoff (qcom,csiphy-v2.2.1)
// ---------------------------------------------------------------------------
struct SensorSupplySpec {
    const char *supplyName;    // regulator-names entry
    const char *regulatorName; // resolved PMIC regulator node name
    const char *cmdDbName;     // qcom,resource-name verified from live FDT
    uint32_t    minUv;         // rgltr-min-voltage (uV)
    uint32_t    maxUv;         // rgltr-max-voltage (uV)
    uint32_t    loadUa;        // rgltr-load-current (uA)
};

inline constexpr uint64_t kCsiphy1Pa           = 0x0ACE6000ULL;
inline constexpr uint32_t kCsiphy1Size         = 0x00002000U;
inline constexpr uint32_t kCsiphy1Spi          = 0x1DEU; // 478

inline constexpr uint64_t kCsiphy4Pa           = 0x0ACEC000ULL;
inline constexpr uint32_t kCsiphy4Size         = 0x00002000U;
inline constexpr uint32_t kCsiphy4Spi          = 0x07AU; // 122

// Live-verified CSIPHY1 / CSIPHY4 analog supplies (in addition to cam_cc_titan_top_gdsc).
inline constexpr SensorSupplySpec kCsiphySupplySpecs[] = {
    { "csi-vdd-1p2", "pmxr2230_l4", "ldob4", 1200000U, 1200000U, 17920U }, // 1.2V / 17.92mA
    { "csi-vdd-0p9", "pmxr2230_l2", "ldob2",  880000U,  912000U, 98480U }, // 0.88-0.912V / 98.48mA
};
inline constexpr size_t kCsiphySupplySpecCount = sizeof(kCsiphySupplySpecs) / sizeof(kCsiphySupplySpecs[0]);

// Live-verified CSIPHY CAMCC clock IDs (clocks = <&camcc ...> in live FDT).
inline constexpr uint32_t kCamccClkCphyRxSrc        = 0x31U; // cphy_rx_clk_src (266.67 / 400 / 480 MHz)
inline constexpr uint32_t kCamccClkCsiphy1          = 0x43U; // csiphy1_clk
inline constexpr uint32_t kCamccClkCsi1PhyTimer     = 0x38U; // csi1phytimer (400 MHz)
inline constexpr uint32_t kCamccClkCsi1PhyTimerSrc  = 0x37U; // csi1phytimer_clk_src
inline constexpr uint32_t kCamccClkCsiphy4          = 0x46U; // csiphy4_clk
inline constexpr uint32_t kCamccClkCsi4PhyTimer     = 0x3EU; // csi4phytimer (400 MHz)
inline constexpr uint32_t kCamccClkCsi4PhyTimerSrc  = 0x3DU; // csi4phytimer_clk_src

inline constexpr uint32_t kCsiphyCphyRxRatesHz[3]   = { 266666667U, 400000000U, 480000000U };
inline constexpr uint32_t kCsiphyTimerRateHz        = 400000000U;

struct CsiphyClockSpec {
    uint8_t  csiphyId;
    uint32_t cphyRxSrcClkId;
    uint32_t csiphyClkId;
    uint32_t phyTimerClkId;
    uint32_t phyTimerSrcClkId;
    uint32_t phyTimerRateHz;
};

inline constexpr CsiphyClockSpec kCsiphy1Clocks = {
    1U,
    kCamccClkCphyRxSrc,
    kCamccClkCsiphy1,
    kCamccClkCsi1PhyTimer,
    kCamccClkCsi1PhyTimerSrc,
    kCsiphyTimerRateHz,
};

inline constexpr CsiphyClockSpec kCsiphy4Clocks = {
    4U,
    kCamccClkCphyRxSrc,
    kCamccClkCsiphy4,
    kCamccClkCsi4PhyTimer,
    kCamccClkCsi4PhyTimerSrc,
    kCsiphyTimerRateHz,
};

inline constexpr const CsiphyClockSpec *csiphyClocks(uint8_t csiphyId)
{
    if (csiphyId == 1U) return &kCsiphy1Clocks;
    if (csiphyId == 4U) return &kCsiphy4Clocks;
    return nullptr;
}

// Front camera (qcom,cam-sensor1, OV32D40, aon-camera-id = <0>) shares CSIPHY4 with AON FW.
// Live dmesg confirms __csiphy_cpas_configure_for_main_or_aon: MainCamera must claim CSIPHY4
// over AON FW on power-up and release CSIPHY4 back to AON FW on power-down.
enum class CsiphyAonOwner : uint8_t {
    kAonFw      = 0,
    kMainCamera = 1,
};

struct CsiphyAonHandoffSpec {
    uint8_t     csiphyId;
    int16_t     aonCameraId;        // DT aon-camera-id (-1 = none)
    bool        sharedWithAon;      // requires main/AON CPAS handoff
    bool        claimOnPowerUp;     // MainCamera claims CSIPHY4 from AON FW on power-up
    bool        releaseOnPowerDown; // MainCamera releases CSIPHY4 back to AON FW on power-down
    const char *handoffMechanism;   // live kernel handoff path
};

inline constexpr int16_t kFrontAonCameraId = 0;
inline constexpr CsiphyAonHandoffSpec kCsiphy4AonHandoff = {
    4U,
    kFrontAonCameraId,
    true,
    true,
    true,
    "__csiphy_cpas_configure_for_main_or_aon",
};

inline constexpr const CsiphyAonHandoffSpec *csiphyAonHandoff(uint8_t csiphyId)
{
    return (csiphyId == kCsiphy4AonHandoff.csiphyId) ? &kCsiphy4AonHandoff : nullptr;
}

// ---------------------------------------------------------------------------
// CSID / VFE / LITE blocks (verbatim from live-fdt.dts)
// ---------------------------------------------------------------------------
inline constexpr uint64_t kCsidTopPa           = 0x0ACB6000ULL;

inline constexpr uint64_t kCsid0Pa             = 0x0ACB8000ULL;
inline constexpr uint64_t kCsid1Pa             = 0x0ACBA000ULL;
inline constexpr uint64_t kCsid2Pa             = 0x0ACBC000ULL;
inline constexpr uint32_t kCsidSize            = 0x00000D00U;
inline constexpr uint32_t kCsid0Spi            = 0x259U; // 601
inline constexpr uint32_t kCsid1Spi            = 0x25BU; // 603
inline constexpr uint32_t kCsid2Spi            = 0x1AFU; // 431

inline constexpr uint64_t kVfe0Pa              = 0x0AC62000ULL;
inline constexpr uint64_t kVfe1Pa              = 0x0AC71000ULL;
inline constexpr uint64_t kVfe2Pa              = 0x0AC80000ULL;
inline constexpr uint32_t kVfeSize             = 0x0000F000U;
inline constexpr uint32_t kVfe0Spi             = 0x25AU; // 602
inline constexpr uint32_t kVfe1Spi             = 0x25CU; // 604
inline constexpr uint32_t kVfe2Spi             = 0x2B0U; // 688

// Note: live-fdt.dts reports the same base 0xaccb000 for csid_lite0/vfe_lite0
// and 0xacd0000 for csid_lite1/vfe_lite1; preserved verbatim.
inline constexpr uint64_t kCsidLite0Pa         = 0x0ACCB000ULL;
inline constexpr uint32_t kCsidLite0Size       = 0x00000A00U;
inline constexpr uint32_t kCsidLite0Spi        = 0x25DU; // 605
inline constexpr uint64_t kVfeLite0Pa          = 0x0ACCB000ULL;
inline constexpr uint32_t kVfeLite0Size        = 0x00002800U;
inline constexpr uint32_t kVfeLite0Spi         = 0x25EU; // 606

inline constexpr uint64_t kCsidLite1Pa         = 0x0ACD0000ULL;
inline constexpr uint32_t kCsidLite1Size       = 0x00000A00U;
inline constexpr uint32_t kCsidLite1Spi        = 0x178U; // 376
inline constexpr uint64_t kVfeLite1Pa          = 0x0ACD0000ULL;
inline constexpr uint32_t kVfeLite1Size        = 0x00002800U;
inline constexpr uint32_t kVfeLite1Spi         = 0x179U; // 377

// ---------------------------------------------------------------------------
// SMMU Stream IDs (apps_smmu)
// ---------------------------------------------------------------------------
inline constexpr uint32_t kSmmuIfeSid          = 0x0800U; // "ife","sfe"
inline constexpr uint32_t kSmmuIfeMask         = 0x0020U;
inline constexpr uint32_t kSmmuIfeSidAlt       = (kSmmuIfeSid | kSmmuIfeMask); // 0x0820

inline constexpr uint32_t kSmmuIcpSid0         = 0x1800U;
inline constexpr uint32_t kSmmuIcpSid1         = 0x1820U;
inline constexpr uint32_t kSmmuIcpSid2         = 0x1840U;
inline constexpr uint32_t kSmmuCdmSid          = 0x1860U;
inline constexpr uint32_t kSmmuIcpSid3         = 0x1880U;
inline constexpr uint32_t kSmmuJpegSid         = 0x18A0U;
inline constexpr uint32_t kSmmuIcpSid4         = 0x18C0U;
inline constexpr uint32_t kSmmuCreSid          = 0x18E0U;

// ---------------------------------------------------------------------------
// Camera sensor slots, verified module identities & board routing
// ---------------------------------------------------------------------------
inline constexpr uint32_t kCamRear             = 0U; // qcom,cam-sensor0
inline constexpr uint32_t kCamFront            = 1U; // qcom,cam-sensor1 (aon-camera-id=0)
inline constexpr uint32_t kCamCount            = 2U;

// Verified module identities & probe results from Android live dmesg (Z64):
//   - Rear:  o81_qtech_s5kjn1sq03_wide_i  slot:0  slave_addr(8b):0x20 (7b:0x10)  sensor_id:0x38e1
//   - Front: o81_aac_ov32d40_front_i      slot:1  slave_addr(7b):0x20 (6-0020)     sensor_id:0x5632
// The matching OS4.0.4.0.XOYCNXM sensorDriverData records declare the
// following word-addressed ID registers. Keep stream admission separate.
inline constexpr const char *kRearSensorName   = "S5KJN1SQ03"; // Samsung (Qtech wide)
inline constexpr const char *kRearModuleName   = "o81_qtech_s5kjn1sq03_wide_i";
inline constexpr uint8_t     kRearSensorI2cAddr7 = 0x10U;      // 8-bit 0x20 from live dmesg
inline constexpr uint16_t    kRearExpectedChipId = 0x38E1U;    // verified live from Android dmesg
inline constexpr uint16_t    kRearChipIdReg = 0x0000U;
inline constexpr const char *kRearActuatorName = "GT9764";     // qcom,actuator0 (phandle 0x5da)
inline constexpr const char *kRearEepromName   = "GT24O128E";  // qcom,eeprom0 (phandle 0x5dc)
inline constexpr uint32_t    kRearFlashPhandle = 0x5DBU;       // qcom,camera-flash0

inline constexpr const char *kFrontSensorName  = "OV32D40";    // OmniVision (AAC front, AON, 0x20, fixed-focus)
inline constexpr const char *kFrontModuleName  = "o81_aac_ov32d40_front_i";
inline constexpr uint16_t    kFrontExpectedChipId = 0x5632U;   // verified live from Android dmesg
inline constexpr uint16_t    kFrontChipIdReg = 0x300AU;
inline constexpr const char *kFrontEepromName  = "P24C64E";    // qcom,eeprom1 (phandle 0x5df, addr 0x51)

// Exact voltage/current specs and cmd-db VRM resource names from muyu-stock-dtb.dtb.
// Note: cam_clk (phandle 0x1c4, cam_cc_titan_top_gdsc) is 0 uV / 0 uA and managed via GDSCs.
inline constexpr SensorSupplySpec kRearSupplySpecs[] = {
    { "cam_vana",      "pm8010n_l3",   "ldon3", 2800000U, 2800000U,   90000U }, // 2.8V / 90mA
    { "cam_vio",       "pm8010n_l4",   "ldon4", 1800000U, 1800000U,    3000U }, // 1.8V / 3mA
    { "cam_vdig",      "pm8010n_l1",   "ldon1", 1050000U, 1050000U,  290000U }, // 1.05V / 290mA
    { "cam_vaf",       "pm8010n_l7",   "ldon7", 2800000U, 2800000U,  120000U }, // 2.8V / 120mA
    { "cam_v_custom1", "pmxr2230_s2",  "smpb2", 1256000U, 1256000U,  454000U }, // 1.256V / 454mA
    { "cam_bob",       "pmxr2230_bob", "bobb1", 3296000U, 3296000U,  103000U }, // 3.296V / 103mA
};
inline constexpr size_t kRearSupplySpecCount = sizeof(kRearSupplySpecs) / sizeof(kRearSupplySpecs[0]);

inline constexpr SensorSupplySpec kFrontSupplySpecs[] = {
    { "cam_vana",      "pm8010n_l6",   "ldon6", 2800000U, 2800000U,   42000U }, // 2.8V / 42mA
    { "cam_vio",       "pm8010n_l5",   "ldon5", 1800000U, 1800000U,    2000U }, // 1.8V / 2mA
    { "cam_vdig",      "pm8010n_l2",   "ldon2", 1200000U, 1200000U,   67000U }, // 1.2V / 67mA
    { "cam_v_custom1", "pmxr2230_s2",  "smpb2", 1256000U, 1256000U,  454000U }, // 1.256V / 454mA
    { "cam_v_custom2", "pmxr2230_s1",  "smpb1", 1856000U, 1856000U, 6340000U }, // 1.856V / 6.34A
    { "cam_bob",       "pmxr2230_bob", "bobb1", 3296000U, 3296000U,  103000U }, // 3.296V / 103mA
};
inline constexpr size_t kFrontSupplySpecCount = sizeof(kFrontSupplySpecs) / sizeof(kFrontSupplySpecs[0]);

enum class ControlBusKind : uint8_t {
    kCci     = 0,
    kGeniI2c = 1,
};

struct BoardSensorRoute {
    uint32_t       camIdx;
    const char    *dtNodeName;
    int16_t        yawDeg;
    int16_t        rollDeg;
    int16_t        aonCameraId; // -1 if none
    ControlBusKind busKind;
    uint64_t       busPa;
    uint32_t       busSpi;
    uint8_t        cciMaster;   // valid if busKind == kCci
    uint8_t        i2cAddr7;    // 0 if determined by probe table
    uint8_t        eepromAddr7; // 0 if none
    uint16_t       sdaGpio;
    uint16_t       sclGpio;
    uint8_t        csiphyId;
    uint64_t       csiphyPa;
    uint32_t       csiphySize;
    uint32_t       csiphySpi;
    uint16_t       mclkGpio;
    uint32_t       mclkHz;
    uint32_t       mclkCamccClkId;
    uint16_t       resetGpio;
    const char    *supplies;
};

inline constexpr BoardSensorRoute kRearSensorRoute = {
    kCamRear,
    "qcom,cam-sensor0",
    180,
    90,
    -1,
    ControlBusKind::kCci,
    kCamCci0Pa,
    kCamCci0Spi,
    static_cast<uint8_t>(kRearCciMaster),
    kRearSensorI2cAddr7, // 7-bit 0x10 (8-bit 0x20 verified live from Android dmesg)
    0x00U,
    static_cast<uint16_t>(kRearCciM1SdaGpio),
    static_cast<uint16_t>(kRearCciM1SclGpio),
    1U,
    kCsiphy1Pa,
    kCsiphy1Size,
    kCsiphy1Spi,
    64U,
    19200000U,
    0x69U,
    14U,
    "pm8010n_l3,pm8010n_l4,pm8010n_l1,pm8010n_l7,pmxr2230_s2,pmxr2230_bob",
};

inline constexpr BoardSensorRoute kFrontSensorRoute = {
    kCamFront,
    "qcom,cam-sensor1",
    0,
    270,
    0,
    ControlBusKind::kGeniI2c,
    kQupv3Se8I2cPa,
    kQupv3Se8I2cSpi,
    0U,
    kFrontSensorI2cAddr7,
    kFrontEepromI2cAddr7,
    static_cast<uint16_t>(kFrontI2cSdaGpio),
    static_cast<uint16_t>(kFrontI2cSclGpio),
    4U,
    kCsiphy4Pa,
    kCsiphy4Size,
    kCsiphy4Spi,
    68U,
    19200000U,
    0x71U,
    3U,
    "pm8010n_l6,pm8010n_l5,pm8010n_l2,pmxr2230_s2,pmxr2230_s1,pmxr2230_bob",
};

inline constexpr const BoardSensorRoute *boardRoute(uint32_t camIdx)
{
    if (camIdx == kCamRear)  return &kRearSensorRoute;
    if (camIdx == kCamFront) return &kFrontSensorRoute;
    return nullptr;
}

// Opt-in boot-arg gate (strictly default 0).
inline constexpr const char *kBootArgCamera = "muyu-camera";
inline constexpr uint32_t    kBootArgCameraDefault = 0U;

} // namespace muyu_cam
