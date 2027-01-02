// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Host unit tests for MuyuCameraBoard.h and MuyuCameraCore.h:
//   - Verbatim SM8635 board constants & GDSC offsets
//   - Opt-in gating (muyu-camera=0 default refuses power-up)
//   - CCI v2 encoding & timing tables + GENI SE8 I2C ControlBusOps + shared lock guard
//   - Explicit fail-closed sensor ID probe table (unknown/unverified chip IDs fail closed)
//   - CSIPHY / VFE DMA / SMMU SID helpers & state machine transition validation
//   - Sleep/power hardening: GDSC collapse, MMCX/MXC/MM0/MM1 vote withdrawal, power-up
//     & sleep error rollback, repeated cycles, and real Sm8750MmVotes coexistence.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <map>
#include <string>
#include <vector>

#include "CciMaster.h"
#include "MuyuCameraBoard.h"
#include "MuyuCameraCore.h"
#include "Sm8750MmVotes.h"

using namespace muyu_cam;

static void testBoardConstants()
{
    // Clock controller & GDSCs
    assert(kCamCcPa == 0x0ADE0000ULL && kCamCcSize == 0x20000U);
    assert(kCamCcCrmcPa == 0x0ADDA000ULL && kCamCcCrmcSize == 0x2000U);
    assert(kGdscTitanTopPa == 0x0ADF32BCULL && kGdscTitanTopOff == 0x132BCU);
    assert(kGdscBpsPa == 0x0ADF0004ULL && kGdscIpe0Pa == 0x0ADF0080ULL);
    assert(kGdscIfe0Pa == 0x0ADF1004ULL && kGdscIfe1Pa == 0x0ADF2004ULL && kGdscIfe2Pa == 0x0ADF2054ULL);
    assert(kGdscSfe0Pa == 0x0ADF3058ULL && kGdscSfe1Pa == 0x0ADF30A8ULL);
    assert(kGdscSbiPa == 0x0ADF00E4ULL && kGdscSbiOff == 0x100E4U);
    assert(kGdscSfe2Pa == 0x0ADF30F8ULL && kGdscSfe2Off == 0x130F8U);
    assert(kGdscCount == 8U); // Disabled optional GDSCs stay out of active table
    assert(kGdscTable[0].bit == kGdscBitTitanTop); // Parent always index 0

    // Verified module identities & supply specs (chip IDs still fail-closed)
    assert(strcmp(kRearSensorName, "S5KJN1SQ03") == 0);
    assert(strcmp(kRearActuatorName, "GT9764") == 0);
    assert(strcmp(kRearEepromName, "GT24O128E") == 0);
    assert(kRearFlashPhandle == 0x5DBU);
    assert(kRearSupplySpecCount == 6U);
    assert(strcmp(kRearSupplySpecs[0].cmdDbName, "ldon3") == 0);
    assert(strcmp(kRearSupplySpecs[1].cmdDbName, "ldon4") == 0);
    assert(strcmp(kRearSupplySpecs[2].cmdDbName, "ldon1") == 0);
    assert(strcmp(kRearSupplySpecs[3].cmdDbName, "ldon7") == 0);
    assert(strcmp(kRearSupplySpecs[4].cmdDbName, "smpb2") == 0);
    assert(strcmp(kRearSupplySpecs[5].cmdDbName, "bobb1") == 0);
    assert(kRearSupplySpecs[0].minUv == 2800000U && kRearSupplySpecs[0].loadUa == 90000U);
    assert(kRearSupplySpecs[2].minUv == 1050000U && kRearSupplySpecs[2].loadUa == 290000U);
    assert(kRearSupplySpecs[3].minUv == 2800000U && kRearSupplySpecs[3].loadUa == 120000U);
    assert(kRearSupplySpecs[4].minUv == 1256000U && kRearSupplySpecs[4].loadUa == 454000U);
    assert(kRearSupplySpecs[5].minUv == 3296000U && kRearSupplySpecs[5].loadUa == 103000U);

    assert(strcmp(kFrontSensorName, "OV32D40") == 0);
    assert(strcmp(kFrontEepromName, "P24C64E") == 0);
    assert(kFrontSupplySpecCount == 6U);
    assert(strcmp(kFrontSupplySpecs[0].cmdDbName, "ldon6") == 0);
    assert(strcmp(kFrontSupplySpecs[1].cmdDbName, "ldon5") == 0);
    assert(strcmp(kFrontSupplySpecs[2].cmdDbName, "ldon2") == 0);
    assert(strcmp(kFrontSupplySpecs[3].cmdDbName, "smpb2") == 0);
    assert(strcmp(kFrontSupplySpecs[4].cmdDbName, "smpb1") == 0);
    assert(strcmp(kFrontSupplySpecs[5].cmdDbName, "bobb1") == 0);
    assert(kCmdDbPa == 0x81C60000ULL && kCmdDbSize == 0x20000U);
    assert(kRearSensorI2cAddr7 == 0x10U && kRearExpectedChipId == 0x38E1U);
    assert(kFrontExpectedChipId == 0x5632U);
    assert(kFrontSupplySpecs[0].minUv == 2800000U && kFrontSupplySpecs[0].loadUa == 42000U);
    assert(kFrontSupplySpecs[2].minUv == 1200000U && kFrontSupplySpecs[2].loadUa == 67000U);
    assert(kFrontSupplySpecs[4].minUv == 1856000U && kFrontSupplySpecs[4].loadUa == 6340000U);
    assert(kFrontSupplySpecs[5].minUv == 3296000U && kFrontSupplySpecs[5].loadUa == 103000U);
    assert(kDefaultProbeTable == nullptr && kDefaultProbeTableCount == 0U);

    // Rear route (CCI0 m1, CSIPHY1, MCLK0 GPIO64, RST GPIO14)
    const auto *rear = boardRoute(kCamRear);
    assert(rear && rear->busKind == ControlBusKind::kCci);
    assert(rear->busPa == 0x0AC15000ULL && rear->busSpi == 0x1AAU && rear->cciMaster == 1U);
    assert(rear->sdaGpio == 72U && rear->sclGpio == 73U);
    assert(rear->csiphyId == 1U && rear->csiphyPa == 0x0ACE6000ULL && rear->csiphySpi == 0x1DEU);
    assert(rear->mclkGpio == 64U && rear->mclkHz == 19200000U && rear->mclkCamccClkId == 0x69U);
    assert(rear->resetGpio == 14U && rear->yawDeg == 180 && rear->rollDeg == 90);

    // Front route (GENI SE8 I2C @ 0x880000 addr 0x20, EEPROM 0x51, CSIPHY4, MCLK4 GPIO68, RST GPIO3)
    const auto *front = boardRoute(kCamFront);
    assert(front && front->busKind == ControlBusKind::kGeniI2c);
    assert(front->busPa == 0x00880000ULL && front->busSpi == 0x175U);
    assert(front->i2cAddr7 == 0x20U && front->eepromAddr7 == 0x51U);
    assert(front->sdaGpio == 0U && front->sclGpio == 1U);
    assert(front->csiphyId == 4U && front->csiphyPa == 0x0ACEC000ULL && front->csiphySpi == 0x7AU);
    assert(front->mclkGpio == 68U && front->mclkHz == 19200000U && front->mclkCamccClkId == 0x71U);
    assert(front->resetGpio == 3U && front->yawDeg == 0 && front->rollDeg == 270 && front->aonCameraId == 0);
    assert(boardRoute(2U) == nullptr);

    // Live-verified CSIPHY1/4 supplies, CAMCC clocks, and CSIPHY4 AON handoff metadata
    assert(kCsiphySupplySpecCount == 2U);
    assert(strcmp(kCsiphySupplySpecs[0].supplyName, "csi-vdd-1p2") == 0);
    assert(strcmp(kCsiphySupplySpecs[0].regulatorName, "pmxr2230_l4") == 0);
    assert(strcmp(kCsiphySupplySpecs[0].cmdDbName, "ldob4") == 0);
    assert(kCsiphySupplySpecs[0].minUv == 1200000U && kCsiphySupplySpecs[0].maxUv == 1200000U);
    assert(kCsiphySupplySpecs[0].loadUa == 17920U);
    assert(strcmp(kCsiphySupplySpecs[1].supplyName, "csi-vdd-0p9") == 0);
    assert(strcmp(kCsiphySupplySpecs[1].regulatorName, "pmxr2230_l2") == 0);
    assert(strcmp(kCsiphySupplySpecs[1].cmdDbName, "ldob2") == 0);
    assert(kCsiphySupplySpecs[1].minUv == 880000U && kCsiphySupplySpecs[1].maxUv == 912000U);
    assert(kCsiphySupplySpecs[1].loadUa == 98480U);

    const auto *phy1Clk = csiphyClocks(1U);
    const auto *phy4Clk = csiphyClocks(4U);
    assert(phy1Clk != nullptr && phy4Clk != nullptr && csiphyClocks(0U) == nullptr);
    assert(phy1Clk->cphyRxSrcClkId == 0x31U && phy1Clk->csiphyClkId == 0x43U);
    assert(phy1Clk->phyTimerClkId == 0x38U && phy1Clk->phyTimerSrcClkId == 0x37U);
    assert(phy1Clk->phyTimerRateHz == 400000000U);
    assert(phy4Clk->cphyRxSrcClkId == 0x31U && phy4Clk->csiphyClkId == 0x46U);
    assert(phy4Clk->phyTimerClkId == 0x3EU && phy4Clk->phyTimerSrcClkId == 0x3DU);
    assert(phy4Clk->phyTimerRateHz == 400000000U);

    assert(csiphyAonHandoff(1U) == nullptr);
    const auto *aon = csiphyAonHandoff(4U);
    assert(aon != nullptr && aon->csiphyId == 4U && aon->aonCameraId == 0);
    assert(aon->sharedWithAon && aon->claimOnPowerUp && aon->releaseOnPowerDown);
    assert(strcmp(aon->handoffMechanism, "__csiphy_cpas_configure_for_main_or_aon") == 0);

    // CSID / VFE / LITE / CPAS / SMMU
    assert(kCsidTopPa == 0x0ACB6000ULL);
    assert(kCsid0Pa == 0x0ACB8000ULL && kCsid1Pa == 0x0ACBA000ULL && kCsid2Pa == 0x0ACBC000ULL);
    assert(kVfe0Pa == 0x0AC62000ULL && kVfe1Pa == 0x0AC71000ULL && kVfe2Pa == 0x0AC80000ULL);
    assert(kCsidLite0Pa == 0x0ACCB000ULL && kVfeLite0Pa == 0x0ACCB000ULL);
    assert(kCsidLite1Pa == 0x0ACD0000ULL && kVfeLite1Pa == 0x0ACD0000ULL);
    assert(kCamCpasPa == 0x0AC13000ULL && kCamNocPa == 0x0AC19000ULL);
    assert(kCamRpmhPa == 0x0BBF0000ULL && kCamCestaPa == 0x0ADD7000ULL);
    assert(isCameraIfeSmmuSid(0x0800U) && isCameraIfeSmmuSid(0x0820U));
    assert(!isCameraIfeSmmuSid(0x18A0U) && !isCameraIfeSmmuSid(0x0840U));

    // Default opt-in gate is 0
    assert(kBootArgCameraDefault == 0U);
    assert(strcmp(kBootArgCamera, "muyu-camera") == 0);
}

static void testCciAndSensorProbeFailClosed()
{
    assert(cciTiming(true, CciMode::kFast)->thigh == 38U);
    assert(cciTiming(false, CciMode::kStandard)->tlow == 114U);

    uint32_t words[5]{};
    const uint8_t payload[2] = { 0x30U, 0x0AU };
    assert(cciEncodeWrite(0x20U, payload, 2U, words) == 3U);
    // CCI WRITE encodes count directly in bits [7:4] (2 << 4 | 9 = 0x29), NOT (count - 1).
    assert((words[1] & 0xFFU) == (kCci2OpWrite | (2U << 4)));
    assert(((words[1] >> 8) & 0xFFU) == 0x30U && ((words[1] >> 16) & 0xFFU) == 0x0AU);
    assert(cciEncodeWrite(0x20U, payload, 0U, words) == 0U);
    assert(cciEncodeWrite(0x80U, payload, 2U, words) == 0U);
    uint32_t rwords[2]{};
    assert(cciEncodeRead(0x20U, 2U, rwords) == 2U);
    assert(cciEncodeRead(0x20U, 13U, rwords) == 0U);

    struct MockBus {
        uint8_t chipIdResp[2] = { 0xABU, 0xCDU };
        unsigned reads = 0, flipAt = 0;
        ControlBusKind lastKind = ControlBusKind::kCci;
        uint64_t lastPa = 0ULL;
        int locks = 0;
        int unlocks = 0;
        bool failLock = false;
        bool failIo = false;
    } mb;

    ControlBusOps bus{};
    bus.ctx = &mb;
    bus.write = [](void *c, ControlBusKind kind, uint64_t pa, uint8_t, uint8_t, const uint8_t *, uint32_t) {
        auto *m = static_cast<MockBus *>(c);
        m->lastKind = kind;
        m->lastPa = pa;
        return m->failIo ? -1 : 0;
    };
    bus.read = [](void *c, ControlBusKind, uint64_t, uint8_t, uint8_t, uint8_t *out, uint32_t len) {
        auto *m = static_cast<MockBus *>(c);
        if (m->failIo) return -1;
        for (uint32_t i = 0U; i < len; ++i) out[i] = (i < 2U) ? m->chipIdResp[i] : 0U;
        if (++m->reads == m->flipAt) out[0] ^= 1u;
        return 0;
    };
    bus.lock = [](void *c, ControlBusKind, uint64_t) {
        auto *m = static_cast<MockBus *>(c);
        if (m->failLock) return -1;
        m->locks++;
        return 0;
    };
    bus.unlock = [](void *c, ControlBusKind, uint64_t) {
        static_cast<MockBus *>(c)->unlocks++;
    };

    // 1. Default empty table fails closed
    SensorProbeResult r = probeSensorFailClosed(bus, kFrontSensorRoute,
                                                kDefaultProbeTable, kDefaultProbeTableCount);
    assert(r.status == Status::kUnknownChipId && r.diagnostic[0] != '\0');

    // 2. Unknown chip ID fails closed and reports observed ID
    const SensorIdEntry tbl[] = {
        { "TEST-UNVERIFIED", kCamFront, 0x20U, 0x300AU, 2U, 2U, 0x1234U,
          muyu_cam_isp::BayerFmt::kBggr, 3264U, 1836U, 4080U, 4U, 850000000ULL, false },
        { "TEST-VERIFIED",   kCamFront, 0x20U, 0x300AU, 2U, 2U, 0x5678U,
          muyu_cam_isp::BayerFmt::kBggr, 3264U, 1836U, 4080U, 4U, 850000000ULL, true  },
    };

    r = probeSensorFailClosed(bus, kFrontSensorRoute, tbl, 2U);
    assert(r.status == Status::kUnknownChipId);
    assert(r.observedChipId == 0xABCDU);
    assert(mb.lastKind == ControlBusKind::kGeniI2c && mb.lastPa == kQupv3Se8I2cPa);
    assert(mb.locks == mb.unlocks && mb.locks == 2);

    // 3. Matching unverified entry still fails closed
    mb.chipIdResp[0] = 0x12U;
    mb.chipIdResp[1] = 0x34U;
    r = probeSensorFailClosed(bus, kFrontSensorRoute, tbl, 2U);
    assert(r.status == Status::kUnverifiedEntry && r.observedChipId == 0x1234U);

    // 4. Matching verified entry succeeds
    mb.chipIdResp[0] = 0x56U;
    mb.chipIdResp[1] = 0x78U;
    r = probeSensorFailClosed(bus, kFrontSensorRoute, tbl, 2U);
    assert(r.status == Status::kOk && r.observedChipId == 0x5678U);
    assert(strcmp(r.matchedModel, "TEST-VERIFIED") == 0);

    mb.flipAt = mb.reads + 2;
    r = probeSensorFailClosed(bus, kFrontSensorRoute, &tbl[1], 1);
    assert(r.status == Status::kBusError && !r.entry && !r.matchedModel);
    assert(mb.locks == mb.unlocks);
    mb.flipAt = 0;
    // Model the rear identity as a fixture only. No entry is installed.
    auto rear = tbl[1];
    rear.camIdx = kCamRear;
    rear.i2cAddr7 = kRearSensorI2cAddr7;
    rear.chipIdReg = kRearChipIdReg;
    rear.expectedChipId = kRearExpectedChipId;
    mb.chipIdResp[0] = 0x38u;
    mb.chipIdResp[1] = 0xe1u;
    const auto startReads = mb.reads;
    r = probeSensorFailClosed(bus, kRearSensorRoute, &rear, 1);
    assert(r.status == Status::kOk && mb.reads == startReads+2 && mb.lastPa == kCamCci0Pa);
    const int lockCount = mb.locks;
    uint8_t data[16]{};
    auto invalid = bus;
    invalid.lock = nullptr;
    assert(busReadReg(invalid, kRearSensorRoute, 0x10, 0, 2, data, 2) == int(Status::kBadArg));
    invalid = bus;
    invalid.unlock = nullptr;
    assert(busReadReg(invalid, kRearSensorRoute, 0x10, 0, 2, data, 2) == int(Status::kBadArg));
    assert(busReadReg(bus, kRearSensorRoute, 0x20, 0, 2, data, 2) == int(Status::kBadArg));
    assert(busReadReg(bus, kRearSensorRoute, 0x10, 256, 1, data, 2) == int(Status::kBadArg));
    assert(busReadReg(bus, kRearSensorRoute, 0x10, 0, 2, data, 13) == int(Status::kBadArg));
    rear.expectedChipId = 0xffffu;
    assert(probeSensorFailClosed(bus, kRearSensorRoute, &rear, 1).status != Status::kOk);
    assert(lockCount == mb.locks && mb.locks == mb.unlocks);

    // 5. Shared bus lock failure returns kBusError cleanly
    mb.failLock = true;
    r = probeSensorFailClosed(bus, kFrontSensorRoute, tbl, 2U);
    assert(r.status == Status::kBusError);

    // 6. CSIPHY / VFE DMA helpers
    assert(csiphySettleCnt(850000000ULL, 400000000ULL) > 0U);
    const uint8_t lanes[4] = { 0U, 1U, 2U, 3U };
    assert(csiphyLaneMask(4U, lanes) == 0x8FU);
    assert(validateVfeDmaBuffer(0x80000000ULL, 4080U, 1836U));
    assert(!validateVfeDmaBuffer(0x80000080ULL, 4080U, 1836U)); // not 256B aligned
    assert(!validateVfeDmaBuffer(0x10000000000ULL, 4080U, 1836U)); // > 40-bit PA
    assert(!validateVfeDmaBuffer(0x80000000ULL, 4081U, 1836U)); // stride not 16B aligned
}

struct MockPowerHw {
    std::map<uint32_t, uint32_t> regs;
    std::map<uint32_t, uint32_t> votes;
    std::vector<std::string> log;
    uint32_t failVoteOnBit = 0U;
    uint32_t failVoteOffBit = 0U;
    uint32_t failGdscOnOff = 0U;   // cam_cc offset that refuses to power on
    uint32_t failGdscOffOff = 0U;  // cam_cc offset that refuses to collapse
    uint32_t streamsStopped = 0U;
    uint32_t resetsLow = 0U;
    uint32_t mclksGated = 0U;

    void resetRegs() {
        regs.clear();
        votes.clear();
        log.clear();
        failVoteOnBit = 0U;
        failVoteOffBit = 0U;
        failGdscOnOff = 0U;
        failGdscOffOff = 0U;
        streamsStopped = 0U;
        resetsLow = 0U;
        mclksGated = 0U;
        for (size_t i = 0U; i < kGdscCount; ++i) {
            regs[kGdscTable[i].offset] = kGdscrSwCollapseBit;
            regs[kGdscTable[i].offset + kGdscCfgOff] = kGdscCfgPwrDownAck;
        }
    }

    PowerVotesOps voteOps() {
        PowerVotesOps o{};
        o.ctx = this;
        o.setVote = [](void *c, uint32_t bit, uint32_t val) {
            auto *m = static_cast<MockPowerHw *>(c);
            if (val != 0U && m->failVoteOnBit == bit) return -1;
            if (val == 0U && m->failVoteOffBit == bit) return -1;
            m->votes[bit] = val;
            m->log.push_back(std::string(val ? "VOTE_ON:" : "VOTE_OFF:") + std::to_string(bit));
            return 0;
        };
        return o;
    }

    GdscOps gdscOps() {
        GdscOps o{};
        o.ctx = this;
        o.maxPolls = 4U;
        o.rd32 = [](void *c, uint32_t off) -> uint32_t {
            auto *m = static_cast<MockPowerHw *>(c);
            auto it = m->regs.find(off);
            return it == m->regs.end() ? 0U : it->second;
        };
        o.wr32 = [](void *c, uint32_t off, uint32_t val) {
            auto *m = static_cast<MockPowerHw *>(c);
            m->regs[off] = val;
            if ((val & kGdscrSwCollapseBit) == 0U) {
                if (m->failGdscOnOff == off) {
                    m->regs[off + kGdscCfgOff] = kGdscCfgPwrDownAck;
                } else {
                    m->regs[off] |= kGdscrPowerOnBit;
                    m->regs[off + kGdscCfgOff] = kGdscCfgPwrUpAck;
                }
                m->log.push_back("GDSC_ON:" + std::to_string(off));
            } else {
                if (m->failGdscOffOff == off) {
                    m->regs[off] |= kGdscrPowerOnBit;
                    m->regs[off + kGdscCfgOff] = kGdscCfgPwrUpAck;
                } else {
                    m->regs[off] &= ~kGdscrPowerOnBit;
                    m->regs[off + kGdscCfgOff] = kGdscCfgPwrDownAck;
                }
                m->log.push_back("GDSC_OFF:" + std::to_string(off));
            }
        };
        o.udelay = [](void *, uint32_t) {};
        return o;
    }

    SensorPowerOps sensorOps() {
        SensorPowerOps o{};
        o.ctx = this;
        o.stopStream = [](void *c, uint32_t) {
            static_cast<MockPowerHw *>(c)->streamsStopped++;
            return 0;
        };
        o.setResetLow = [](void *c, uint32_t) {
            static_cast<MockPowerHw *>(c)->resetsLow++;
        };
        o.setMclkEnable = [](void *c, uint32_t, bool en) {
            if (!en) static_cast<MockPowerHw *>(c)->mclksGated++;
        };
        return o;
    }
};

static void testStateMachineAndOptInGate()
{
    assert(isLegalTransition(CamState::kOff, CamState::kPoweringUp));
    assert(isLegalTransition(CamState::kReady, CamState::kStreaming));
    assert(isLegalTransition(CamState::kStreaming, CamState::kSuspended));
    assert(isLegalTransition(CamState::kSuspended, CamState::kPoweringUp));
    assert(!isLegalTransition(CamState::kOff, CamState::kStreaming));
    assert(!isLegalTransition(CamState::kSuspended, CamState::kStreaming));
    assert(!isLegalTransition(CamState::kReady, CamState::kReady));

    MockPowerHw hw;
    hw.resetRegs();
    CameraPowerController ctl;
    ctl.configure(hw.voteOps(), hw.gdscOps(), hw.sensorOps(), /*enabled=*/false);
    assert(ctl.powerUp() == Status::kDisabled);
    assert(ctl.state() == CamState::kOff);
    assert(hw.log.empty());
    assert(ctl.enterSleep() == Status::kOk);
    assert(ctl.exitSleep() == Status::kOk);
}

static void testPowerUpSleepWakeAndRollback()
{
    MockPowerHw hw;
    CameraPowerController ctl;

    // 1. Happy path: power up -> stream -> sleep -> wake -> repeated 10x
    hw.resetRegs();
    ctl.configure(hw.voteOps(), hw.gdscOps(), hw.sensorOps(), true);
    assert(ctl.powerUp(kGdscBitIfe0 | kGdscBitSfe0 | kGdscBitBps) == Status::kOk);
    assert(ctl.state() == CamState::kReady);
    assert(ctl.report().heldVotesMask == kVoteBitAll);
    assert(ctl.report().activeGdscMask == (kGdscBitTitanTop | kGdscBitIfe0 | kGdscBitSfe0 | kGdscBitBps));
    // Verify Titan Top uncollapsed BEFORE sub-GDSCs and votes BEFORE Titan Top
    assert(hw.log[0] == "VOTE_ON:1"); // MMCX
    assert(hw.log[1] == "VOTE_ON:2"); // MXC
    assert(hw.log[2] == "VOTE_ON:4"); // MM0
    assert(hw.log[3] == "VOTE_ON:8"); // MM1
    assert(hw.log[4] == "GDSC_ON:" + std::to_string(kGdscTitanTopOff));

    assert(ctl.markStreaming() == Status::kOk);
    assert(ctl.state() == CamState::kStreaming);

    hw.log.clear();
    assert(ctl.enterSleep() == Status::kOk);
    assert(ctl.state() == CamState::kSuspended);
    assert(ctl.report().heldVotesMask == 0U);
    assert(ctl.report().activeGdscMask == 0U);
    assert(hw.streamsStopped == kCamCount && hw.resetsLow == kCamCount && hw.mclksGated == kCamCount);
    // Verify reverse order: sub-GDSCs -> titan_top -> MM1 -> MM0 -> MXC -> MMCX
    assert(hw.log[0] == "GDSC_OFF:" + std::to_string(kGdscSfe0Off));
    assert(hw.log[1] == "GDSC_OFF:" + std::to_string(kGdscIfe0Off));
    assert(hw.log[2] == "GDSC_OFF:" + std::to_string(kGdscBpsOff));
    assert(hw.log[3] == "GDSC_OFF:" + std::to_string(kGdscTitanTopOff));
    assert(hw.log[4] == "VOTE_OFF:8");
    assert(hw.log[5] == "VOTE_OFF:4");
    assert(hw.log[6] == "VOTE_OFF:2");
    assert(hw.log[7] == "VOTE_OFF:1");

    for (int i = 0; i < 10; ++i) {
        assert(ctl.exitSleep() == Status::kOk);
        assert(ctl.state() == CamState::kReady);
        assert(ctl.report().heldVotesMask == kVoteBitAll);
        assert(ctl.enterSleep() == Status::kOk);
        assert(ctl.state() == CamState::kSuspended);
        assert(ctl.report().heldVotesMask == 0U && ctl.report().activeGdscMask == 0U);
    }
    assert(ctl.report().wakeCount == 10U && ctl.report().sleepCount == 11U);
    assert(ctl.shutdown() == Status::kOk && ctl.state() == CamState::kOff);

    // 2. Power-up rollback when MM0 vote fails -> MMCX/MXC withdrawn, no GDSCs touched
    hw.resetRegs();
    hw.failVoteOnBit = kVoteBitMm0;
    ctl.configure(hw.voteOps(), hw.gdscOps(), hw.sensorOps(), true);
    assert(ctl.powerUp() == Status::kVoteError);
    assert(ctl.state() == CamState::kOff);
    assert(ctl.report().heldVotesMask == 0U && ctl.report().activeGdscMask == 0U);
    assert(ctl.report().rollbackCount == 1U && ctl.report().failedStepBit == kVoteBitMm0);

    // 3. Power-up rollback when ife_0 GDSC times out -> titan_top collapsed & all votes withdrawn
    hw.resetRegs();
    hw.failGdscOnOff = kGdscIfe0Off;
    ctl.configure(hw.voteOps(), hw.gdscOps(), hw.sensorOps(), true);
    assert(ctl.powerUp(kGdscBitIfe0) == Status::kGdscTimeout);
    assert(ctl.state() == CamState::kOff);
    assert(ctl.report().heldVotesMask == 0U && ctl.report().activeGdscMask == 0U);
    assert(ctl.report().rollbackCount == 1U && ctl.report().failedStepBit == kGdscBitIfe0);

    // 4. Sleep rollback when titan_top refuses to collapse -> votes stay held, sub-GDSCs restored
    hw.resetRegs();
    ctl.configure(hw.voteOps(), hw.gdscOps(), hw.sensorOps(), true);
    assert(ctl.powerUp(kGdscBitIfe0 | kGdscBitSfe0) == Status::kOk);
    hw.failGdscOffOff = kGdscTitanTopOff;
    assert(ctl.enterSleep() == Status::kGdscTimeout);
    assert(ctl.state() == CamState::kReady);
    assert(ctl.report().heldVotesMask == kVoteBitAll); // Votes MUST remain held!
    assert(ctl.report().activeGdscMask == (kGdscBitTitanTop | kGdscBitIfe0 | kGdscBitSfe0));
    assert(ctl.report().rollbackCount == 1U);

    // Once unblocked, sleep succeeds cleanly
    hw.failGdscOffOff = 0U;
    assert(ctl.enterSleep() == Status::kOk);
    assert(ctl.state() == CamState::kSuspended);
    assert(ctl.report().heldVotesMask == 0U && ctl.report().activeGdscMask == 0U);

    // 5. Sleep error when vote withdrawal fails -> reports kRollbackPartial with stuckVotesMask
    hw.resetRegs();
    ctl.configure(hw.voteOps(), hw.gdscOps(), hw.sensorOps(), true);
    assert(ctl.powerUp() == Status::kOk);
    hw.failVoteOffBit = kVoteBitMmcx;
    assert(ctl.enterSleep() == Status::kRollbackPartial);
    assert(ctl.state() == CamState::kError);
    assert(ctl.report().stuckVotesMask == kVoteBitMmcx);

    // 5b. shutdown() from kError while still stuck fails closed; succeeds once unblocked
    assert(ctl.shutdown() == Status::kRollbackPartial);
    assert(ctl.state() == CamState::kError);
    assert(ctl.report().stuckVotesMask == kVoteBitMmcx);
    hw.failVoteOffBit = 0U;
    assert(ctl.shutdown() == Status::kOk);
    assert(ctl.state() == CamState::kOff);
    assert(ctl.report().heldVotesMask == 0U && ctl.report().activeGdscMask == 0U);
    assert(ctl.report().stuckVotesMask == 0U && ctl.report().stuckGdscMask == 0U);

    // 6. Power-up rollback where titan_top refuses to collapse returns kRollbackPartial
    hw.resetRegs();
    hw.failGdscOnOff = kGdscIfe0Off;
    hw.failGdscOffOff = kGdscTitanTopOff;
    ctl.configure(hw.voteOps(), hw.gdscOps(), hw.sensorOps(), true);
    assert(ctl.powerUp(kGdscBitIfe0) == Status::kRollbackPartial);
    assert(ctl.state() == CamState::kError);
    assert(ctl.report().lastError == Status::kRollbackPartial);
    assert(ctl.report().stuckGdscMask == kGdscBitTitanTop);
    assert(ctl.report().heldVotesMask == kVoteBitAll); // Votes kept held while GDSC stuck!

    // Once unblocked, shutdown() retries reverse-order collapse + vote withdrawal cleanly
    hw.failGdscOffOff = 0U;
    assert(ctl.shutdown() == Status::kOk);
    assert(ctl.state() == CamState::kOff);
    assert(ctl.report().heldVotesMask == 0U && ctl.report().activeGdscMask == 0U);
}

static void testSharedMmVotesCoexistence()
{
    volatile uint32_t words[SM8750_MM_WORDS]{};
    volatile uint32_t lock = 0U;

    struct MmEnv {
        uint32_t sentMm1 = 0U;
        uint32_t sentMxc = 0U;
        uint32_t sentMmcx = 0U;
    } env;

    Sm8750MmVotesOps ops{};
    ops.context = &env;
    ops.address = [](void *, unsigned r) -> uint32_t {
        if (r == SM8750_MM_MXC)  return 0x30010U;
        if (r == SM8750_MM_MMCX) return 0x30020U;
        if (r == SM8750_MM_MM1)  return 0x50010U;
        return 0U;
    };
    ops.arc_level = [](void *, unsigned, uint32_t vlvl, uint32_t *hlvl) -> int {
        *hlvl = vlvl ? (vlvl / 0x40U) : 0U;
        return 0;
    };
    ops.send = [](void *c, const Sm8750MmCmd *cmds, unsigned count) -> int {
        auto *e = static_cast<MmEnv *>(c);
        for (unsigned i = 0U; i < count; ++i) {
            if (cmds[i].addr == 0x30010U) e->sentMxc = cmds[i].data;
            if (cmds[i].addr == 0x30020U) e->sentMmcx = cmds[i].data;
            if (cmds[i].addr == 0x50010U) e->sentMm1 = cmds[i].data;
        }
        return 0;
    };
    ops.sleep_ms = [](void *, uint32_t) {};

    Sm8750MmVotes video{};
    video.words = words;
    video.lock = &lock;
    video.tag = Sm8750MmTagVideo;
    video.client = SM8750_MM_VIDEO;
    video.bound_ms = 100U;
    video.floor[SM8750_MM_MMCX] = kDefaultMmcxFloorVlvl;
    video.ops = &ops;

    Sm8750MmVotes cam{};
    cam.words = words;
    cam.lock = &lock;
    cam.tag = Sm8750MmTagCamera;
    cam.client = SM8750_MM_CAMERA;
    cam.bound_ms = 100U;
    cam.floor[SM8750_MM_MMCX] = kDefaultMmcxFloorVlvl;
    cam.ops = &ops;

    // Video active first
    assert(sm8750_mm_votes_rails(&video, 0x80U, 0x40U) == Sm8750MmOk);
    assert(sm8750_mm_votes_bus(&video, 1) == Sm8750MmOk);
    assert(env.sentMm1 == SM8750_MM_BCM_ON);

    // Camera powers up and sleeps: video's votes MUST stay intact
    assert(sm8750_mm_votes_rails(&cam, kDefaultMxcNeedVlvl, kDefaultMmcxNeedVlvl) == Sm8750MmOk);
    assert(sm8750_mm_votes_bus(&cam, 1) == Sm8750MmOk);
    assert(sm8750_mm_votes_bus(&cam, 0) == Sm8750MmOk);
    assert(sm8750_mm_votes_rails(&cam, 0U, 0U) == Sm8750MmOk);
    assert(env.sentMm1 == SM8750_MM_BCM_ON); // Video still needs MM1!
    assert(env.sentMxc == 2U);               // Video still needs MXC 0x80!

    // Once video also drops, MM1 turns off
    assert(sm8750_mm_votes_bus(&video, 0) == Sm8750MmOk);
    assert(env.sentMm1 == SM8750_MM_BCM_OFF);
}

static void testCciMaster()
{
    struct MockCci {
        uint32_t irqStatus = 0U;
        uint32_t qCount[2] = { 0U, 0U };
        uint32_t execCount[2] = { 0U, 0U };
        std::vector<uint32_t> qWords[2];
        std::vector<uint32_t> readFifo;
        size_t readIdx = 0U;
        uint32_t readLevel = 0U;
        uint32_t hwVersion = 0x20000001U;
        uint32_t resets = 0U;
        uint32_t halts = 0U;
        uint32_t nackNext = 0U;
        bool hangNext = false;
        uint32_t badReadLevel = 0U;
        uint32_t irqMask = 0U;
        uint32_t delayUs = 0U;
    } mc;

    CciIo io{};
    io.ctx = &mc;
    io.rd = [](void *ctx, uint32_t off) -> uint32_t {
        auto *m = static_cast<MockCci *>(ctx);
        if (off == kCciHwVersion) return m->hwVersion;
        if (off == kCciIrqStatus) return m->irqStatus;
        if (off == cciCurCount(kRearCciMaster, 0U)) return m->qCount[0];
        if (off == cciCurCount(kRearCciMaster, 1U)) return m->qCount[1];
        if (off == cciReadLevel(kRearCciMaster)) return m->badReadLevel ? m->badReadLevel : m->readLevel;
        if (off == cciReadData(kRearCciMaster)) {
            if (m->readIdx < m->readFifo.size()) return m->readFifo[m->readIdx++];
            return 0U;
        }
        return 0U;
    };
    io.wr = [](void *ctx, uint32_t off, uint32_t val) {
        auto *m = static_cast<MockCci *>(ctx);
        if (off == kCciIrqMask) {
            m->irqMask = val;
        } else if (off == kCciIrqClear) {
            m->irqStatus &= ~val;
        } else if (off == kCciResetCmd) {
            ++m->resets;
            m->qCount[0] = m->qCount[1] = 0U;
            m->qWords[0].clear();
            m->qWords[1].clear();
            m->irqStatus |= kCciRstDone;
        } else if (off == kCciHaltReq) {
            ++m->halts;
            m->irqStatus |= cciHaltAck(kRearCciMaster);
        } else if (off == cciLoad(kRearCciMaster, 0U)) {
            m->qWords[0].push_back(val);
            ++m->qCount[0];
        } else if (off == cciLoad(kRearCciMaster, 1U)) {
            m->qWords[1].push_back(val);
            ++m->qCount[1];
        } else if (off == cciExecCount(kRearCciMaster, 0U)) {
            m->execCount[0] = val;
        } else if (off == cciExecCount(kRearCciMaster, 1U)) {
            m->execCount[1] = val;
        } else if (off == kCciQueueStart) {
            if (m->hangNext) {
                m->hangNext = false;
                return;
            }
            if (m->nackNext) {
                m->irqStatus |= m->nackNext;
                m->nackNext = 0U;
                return;
            }
            if (val & (1U << (2U * kRearCciMaster))) {
                m->qCount[0] = 0U;
                m->irqStatus |= cciQReport(kRearCciMaster, 0U);
            }
            if (val & (1U << (2U * kRearCciMaster + 1U))) {
                m->qCount[1] = 0U;
                m->irqStatus |= cciRdDone(kRearCciMaster);
            }
        }
    };
    io.udelay = [](void *ctx, unsigned us) {
        static_cast<MockCci *>(ctx)->delayUs += us;
    };

    CciMaster cci(io);
    const uint8_t regAddr[2] = { 0x00U, 0x00U };
    assert(cci.write(0x10U, regAddr, 2U) == CciResult::kNotReady);

    assert(cci.init(*cciTiming(false, CciMode::kFast)) == CciResult::kOk);
    assert(cci.ready && cci.version == 0x20000001U && mc.resets == 1U);
    assert(mc.irqMask != 0U);

    // Read 2-byte big-endian chip ID 0x38E1 from rear S5KJN1SQ03 (7-bit 0x10).
    // FIFO word 0 packs [addr_echo, MSB, LSB, 0].
    mc.readFifo = { 0x00E13810U };
    mc.readIdx = 0U;
    mc.readLevel = 1U;
    uint8_t out[2]{};
    assert(cci.readReg(kRearSensorI2cAddr7, kRearChipIdReg, 2U, out, 2U) == CciResult::kOk);
    assert(parseBeChipId(out, 2U) == kRearExpectedChipId);
    assert(mc.execCount[0] == 3U && mc.execCount[1] == 2U);

    // NACK triggers halt + master 1 reset recovery.
    mc.nackNext = cciNack(kRearCciMaster, 0U);
    assert(cci.write(0x10U, regAddr, 2U) == CciResult::kNack);
    assert(mc.halts == 1U && mc.resets == 2U && cci.resets == 1U && cci.failures == 1U);

    // Queue timeout triggers halt + master 1 reset recovery.
    mc.hangNext = true;
    assert(cci.write(0x10U, regAddr, 2U) == CciResult::kTimeout);
    assert(mc.halts == 2U && mc.resets == 3U && cci.resets == 2U && cci.failures == 2U);

    // Bad read FIFO level drains and reports kBadRead.
    mc.badReadLevel = 3U;
    mc.readFifo = { 0x11U, 0x22U, 0x33U };
    mc.readIdx = 0U;
    assert(cci.readReg(0x10U, 0x0000U, 2U, out, 2U) == CciResult::kBadRead);
    assert(mc.readIdx == 3U && cci.failures == 3U);
    mc.badReadLevel = 0U;

    cci.quiesce(0x55AAU);
    assert(!cci.ready && mc.irqMask == 0x55AAU);
}

int main()
{
    testBoardConstants();
    testCciAndSensorProbeFailClosed();
    testCciMaster();
    testStateMachineAndOptInGate();
    testPowerUpSleepWakeAndRollback();
    testSharedMmVotesCoexistence();
    printf("camera_core_host: PASS\n");
    return 0;
}
