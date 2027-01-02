// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Host unit tests for MuyuCameraRing.h and MuyuCameraABI.h:
//   - 3x16 MiB ring buffer geometry & offset overflow guards
//   - ABI v2 selectors (kMuyuCameraLiveStart=2 .. kMuyuCameraLiveLens=7)
//   - Single-start-per-session & exclusive multi-client arbiter (kBusy)
//   - Publish / Wait / Release FIFO & wrap-around across real 48 MiB backing ring
//   - Overflow eviction of oldest unread kReady slot & all-3-leased protection
//   - Wrong-sequence / double-release / invalid-slot rejection
//   - Lens target bounds (0..1023, kMuyuCameraLensKeep, out-of-range, fail-closed HW)
//   - Fault-closed teardown (guardFault / smmuFault / failedStep -> cleanOff=0)
//   - Anti-banding frequency validation (0 / 50 / 60 Hz)
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#include "MuyuCameraRing.h"

using namespace muyu_cam;

namespace {

struct MockHw {
    int      startRc = 0;
    uint32_t startFailStep = 0U;
    int      stopRc = 0;
    bool     stopClean = true;
    int      lensRc = 0;
    uint32_t starts = 0U;
    uint32_t stops = 0U;
    uint32_t lastSensor = 0U;
    uint32_t lastAntiBanding = 0U;
    uint32_t lastLensPos = 0U;
    uint32_t lensMoves = 0U;
};

int mockStart(void *ctx, uint32_t sensor, uint32_t antiBandingHz, uint32_t *outFailedStep)
{
    auto *hw = static_cast<MockHw *>(ctx);
    ++hw->starts;
    hw->lastSensor = sensor;
    hw->lastAntiBanding = antiBandingHz;
    if (hw->startRc != 0 && outFailedStep) {
        *outFailedStep = hw->startFailStep;
    }
    return hw->startRc;
}

int mockStop(void *ctx, uint32_t sensor, bool *outCleanOff)
{
    auto *hw = static_cast<MockHw *>(ctx);
    ++hw->stops;
    hw->lastSensor = sensor;
    if (outCleanOff) *outCleanOff = hw->stopClean;
    return hw->stopRc;
}

int mockMoveLens(void *ctx, uint32_t pos)
{
    auto *hw = static_cast<MockHw *>(ctx);
    hw->lastLensPos = pos;
    ++hw->lensMoves;
    return hw->lensRc;
}

LiveHardwareOps makeOps(MockHw *hw)
{
    LiveHardwareOps ops{};
    ops.ctx = hw;
    ops.startStream = mockStart;
    ops.stopStream = mockStop;
    ops.moveLens = mockMoveLens;
    return ops;
}

MuyuCameraLiveFrame makeValidFrame(uint32_t sensor, uint32_t w, uint32_t h, uint64_t ticks)
{
    MuyuCameraLiveFrame f{};
    f.version = kMuyuCameraLiveVersion;
    f.sensor = sensor;
    f.width = w;
    f.height = h;
    f.stride = (w / 4U) * 5U;
    f.bayer = kMuyuCameraRggb;
    f.black = 64U;
    f.exposure = 1000U;
    f.gain = 2048U;
    f.gainUnit = 1024U;
    f.bytes = f.stride * h;
    f.sofTicks = ticks;
    return f;
}

void testRingOffsetsAndGeometry()
{
    static_assert(kMuyuCameraSlots == 3U, "expected 3 ring slots");
    static_assert(kMuyuCameraSlotBytes == 16U * 1024U * 1024U, "expected 16 MiB per slot");
    static_assert(kMuyuCameraRingBytes == 48U * 1024U * 1024U, "expected 48 MiB total ring");

    uint64_t off = 0ULL;
    assert(ringSlotOffset(0U, kMuyuCameraSlotBytes, kMuyuCameraRingBytes, &off) && off == 0ULL);
    assert(ringSlotOffset(1U, kMuyuCameraSlotBytes, kMuyuCameraRingBytes, &off) &&
           off == 16ULL * 1024ULL * 1024ULL);
    assert(ringSlotOffset(2U, kMuyuCameraSlotBytes, kMuyuCameraRingBytes, &off) &&
           off == 32ULL * 1024ULL * 1024ULL);
    assert(!ringSlotOffset(3U, kMuyuCameraSlotBytes, kMuyuCameraRingBytes, &off));
    assert(!ringSlotOffset(0U, kMuyuCameraSlotBytes, kMuyuCameraRingBytes - 1ULL, &off));
    assert(!ringSlotOffset(0U, UINT64_MAX / 2ULL, UINT64_MAX, &off));
    assert(!ringSlotOffset(0U, kMuyuCameraSlotBytes, kMuyuCameraRingBytes, nullptr));

    MuyuCameraLiveFrame f = makeValidFrame(kMuyuCameraRear, 1280U, 720U, 1000ULL);
    assert(validateLiveFrameGeometry(f, kMuyuCameraRear, kMuyuCameraSlotBytes));
    assert(!validateLiveFrameGeometry(f, kMuyuCameraFront, kMuyuCameraSlotBytes));

    MuyuCameraLiveFrame bad = f;
    bad.version = 1U;
    assert(!validateLiveFrameGeometry(bad, kMuyuCameraRear, kMuyuCameraSlotBytes));

    bad = f;
    bad.width = 1282U; // not multiple of 4
    assert(!validateLiveFrameGeometry(bad, kMuyuCameraRear, kMuyuCameraSlotBytes));

    bad = f;
    bad.height = 721U; // odd height
    assert(!validateLiveFrameGeometry(bad, kMuyuCameraRear, kMuyuCameraSlotBytes));

    bad = f;
    bad.bayer = 4U;
    assert(!validateLiveFrameGeometry(bad, kMuyuCameraRear, kMuyuCameraSlotBytes));

    bad = f;
    bad.black = 1023U;
    assert(!validateLiveFrameGeometry(bad, kMuyuCameraRear, kMuyuCameraSlotBytes));

    bad = f;
    bad.stride -= 1U;
    assert(!validateLiveFrameGeometry(bad, kMuyuCameraRear, kMuyuCameraSlotBytes));

    bad = f;
    bad.bytes = kMuyuCameraSlotBytes + 1U;
    assert(!validateLiveFrameGeometry(bad, kMuyuCameraRear, kMuyuCameraSlotBytes));
}

void testAllocationCancellation()
{
    LiveStartGate gate;
    int a = 1, b = 2;
    assert(gate.reserve(&a));
    assert(!gate.reserve(&a) && !gate.reserve(&b));
    gate.cancel(&b);
    assert(!gate.finish(&b) && gate.finish(&a));
    assert(gate.reserve(&a));
    gate.cancel(&a);
    assert(!gate.finish(&a));
    assert(gate.reserve(&b));
    gate.pause();
    gate.resume();
    assert(!gate.reserve(&a) && !gate.finish(&b));
    gate.pause();
    assert(!gate.reserve(&a));
    gate.resume();
    assert(gate.reserve(&a) && gate.finish(&a));
}

void testArbiterAndFailClosedStart()
{
    LiveSessionArbiter arb{};
    LiveRingManager ringA(kMuyuCameraSlotBytes);
    LiveRingManager ringB(kMuyuCameraSlotBytes);
    int tokA = 1, tokB = 2;

    // Anti-banding validation
    assert(ringA.setAntiBandingHz(0U) == RingStatus::kOk && ringA.antiBandingHz() == 0U);
    assert(ringA.setAntiBandingHz(60U) == RingStatus::kOk && ringA.antiBandingHz() == 60U);
    assert(ringA.setAntiBandingHz(50U) == RingStatus::kOk && ringA.antiBandingHz() == 50U);
    assert(ringA.setAntiBandingHz(25U) == RingStatus::kBadArg && ringA.antiBandingHz() == 50U);

    // Null HW callback must fail closed cleanly and not hold arbiter
    MuyuCameraLiveStartArgs startArgs{kMuyuCameraLiveVersion, kMuyuCameraRear};
    LiveHardwareOps nullHw{};
    size_t outSz = 0U;
    assert(dispatchLiveSelector(kMuyuCameraLiveStart, &startArgs, sizeof(startArgs),
                                nullptr, &outSz, ringA, arb, &tokA, nullHw, 100ULL) ==
           RingStatus::kUnsupported);
    assert(!arb.isBusy());
    assert(ringA.state() == kMuyuCameraFailed);

    // Failing HW start callback fails closed, records failedStep, leaves cleanOff=0
    ringA.reset();
    MockHw hw{};
    hw.startRc = -1;
    hw.startFailStep = 7U;
    assert(dispatchLiveSelector(kMuyuCameraLiveStart, &startArgs, sizeof(startArgs),
                                nullptr, &outSz, ringA, arb, &tokA, makeOps(&hw), 200ULL) ==
           RingStatus::kNotReady);
    assert(!arb.isBusy());
    MuyuCameraLiveStatus st{};
    outSz = sizeof(st);
    assert(dispatchLiveSelector(kMuyuCameraLiveInfo, nullptr, 0U,
                                &st, &outSz, ringA, arb, &tokA, makeOps(&hw), 200ULL) ==
           RingStatus::kOk);
    assert(st.state == kMuyuCameraFailed);
    assert(st.failedStep == 7U);
    assert(st.cleanOff == 0U);

    // Successful start by client A blocks duplicate start on A AND blocks client B with kBusy
    ringA.reset();
    hw.startRc = 0;
    assert(ringA.setAntiBandingHz(60U) == RingStatus::kOk);
    assert(dispatchLiveSelector(kMuyuCameraLiveStart, &startArgs, sizeof(startArgs),
                                nullptr, &outSz, ringA, arb, &tokA, makeOps(&hw), 300ULL) ==
           RingStatus::kOk);
    assert(hw.lastAntiBanding == 60U);
    assert(arb.isOwner(&tokA));
    assert(dispatchLiveSelector(kMuyuCameraLiveStart, &startArgs, sizeof(startArgs),
                                nullptr, &outSz, ringA, arb, &tokA, makeOps(&hw), 301ULL) ==
           RingStatus::kBusy);
    assert(dispatchLiveSelector(kMuyuCameraLiveStart, &startArgs, sizeof(startArgs),
                                nullptr, &outSz, ringB, arb, &tokB, makeOps(&hw), 302ULL) ==
           RingStatus::kBusy);

    // Stopping client A cleanly releases arbiter so client B can start
    outSz = sizeof(st);
    assert(dispatchLiveSelector(kMuyuCameraLiveStop, nullptr, 0U,
                                &st, &outSz, ringA, arb, &tokA, makeOps(&hw), 400ULL) ==
           RingStatus::kOk);
    assert(st.state == kMuyuCameraStopped);
    assert(st.cleanOff == 1U);
    assert(!arb.isBusy());

    MuyuCameraLiveStartArgs frontArgs{kMuyuCameraLiveVersion, kMuyuCameraFront};
    assert(dispatchLiveSelector(kMuyuCameraLiveStart, &frontArgs, sizeof(frontArgs),
                                nullptr, &outSz, ringB, arb, &tokB, makeOps(&hw), 500ULL) ==
           RingStatus::kOk);
    assert(arb.isOwner(&tokB));
    assert(ringB.sensor() == kMuyuCameraFront);
}

void testPublishWaitReleaseAndOverflow()
{
    // Allocate a real 3x16 MiB ring buffer (48 MiB) to verify exact ABI v2 slot offsets & payload isolation.
    std::vector<uint8_t> backing(kMuyuCameraRingBytes, 0U);

    LiveSessionArbiter arb{};
    LiveRingManager ring(kMuyuCameraSlotBytes);
    MockHw hw{};
    int tok = 1;
    size_t outSz = 0U;

    MuyuCameraLiveStartArgs startArgs{kMuyuCameraLiveVersion, kMuyuCameraRear};
    assert(dispatchLiveSelector(kMuyuCameraLiveStart, &startArgs, sizeof(startArgs),
                                nullptr, &outSz, ring, arb, &tok, makeOps(&hw), 10ULL) ==
           RingStatus::kOk);

    // Empty ring -> LiveWait returns kTimeout
    MuyuCameraLiveFrame leased{};
    outSz = sizeof(leased);
    assert(dispatchLiveSelector(kMuyuCameraLiveWait, nullptr, 0U,
                                &leased, &outSz, ring, arb, &tok, makeOps(&hw), 11ULL) ==
           RingStatus::kTimeout);

    // Publish 4 frames without draining -> slot 0 (seq 1) evicted on frame 4 (dropped == 1)
    for (uint32_t i = 1U; i <= 4U; ++i) {
        uint32_t slot = 99U;
        assert(ring.acquireWriteSlot(&slot) == RingStatus::kOk);
        uint64_t off = 0ULL;
        assert(ringSlotOffset(slot, ring.slotBytes(), backing.size(), &off));
        backing[off] = static_cast<uint8_t>(0xA0U + i);
        MuyuCameraLiveFrame f = makeValidFrame(kMuyuCameraRear, 64U, 32U, 1000ULL * i);
        assert(ring.publishSlot(slot, f) == RingStatus::kOk);
    }

    MuyuCameraLiveStatus st{};
    outSz = sizeof(st);
    assert(dispatchLiveSelector(kMuyuCameraLiveInfo, nullptr, 0U,
                                &st, &outSz, ring, arb, &tok, makeOps(&hw), 20ULL) ==
           RingStatus::kOk);
    assert(st.produced == 4ULL);
    assert(st.dropped == 1ULL);

    // Consumer leases all 3 ready slots (seq 2, 3, 4) in FIFO order
    MuyuCameraLiveFrame held[3]{};
    for (uint32_t k = 0U; k < 3U; ++k) {
        outSz = sizeof(held[k]);
        assert(dispatchLiveSelector(kMuyuCameraLiveWait, nullptr, 0U,
                                    &held[k], &outSz, ring, arb, &tok, makeOps(&hw), 30ULL + k) ==
               RingStatus::kOk);
        assert(held[k].sequence == static_cast<uint64_t>(k + 2U));
        uint64_t off = 0ULL;
        assert(ringSlotOffset(held[k].slot, ring.slotBytes(), backing.size(), &off));
        assert(backing[off] == static_cast<uint8_t>(0xA0U + k + 2U));
    }

    // All 3 slots are currently leased -> producer MUST fail with kBusy, increment dropped,
    // and NEVER touch any leased slot!
    uint32_t blockedSlot = 99U;
    assert(ring.acquireWriteSlot(&blockedSlot) == RingStatus::kBusy);
    assert(ring.slotState(0U) == RingSlotState::kLeased);
    assert(ring.slotState(1U) == RingSlotState::kLeased);
    assert(ring.slotState(2U) == RingSlotState::kLeased);

    // Wrong sequence / bad version / bad slot release rejected without freeing slot
    MuyuCameraLiveReleaseArgs badRel{kMuyuCameraLiveVersion, held[0].slot, held[0].sequence + 99ULL};
    assert(dispatchLiveSelector(kMuyuCameraLiveRelease, &badRel, sizeof(badRel),
                                nullptr, &outSz, ring, arb, &tok, makeOps(&hw), 40ULL) ==
           RingStatus::kBadArg);
    assert(ring.slotState(held[0].slot) == RingSlotState::kLeased);

    badRel = MuyuCameraLiveReleaseArgs{1U, held[0].slot, held[0].sequence};
    assert(dispatchLiveSelector(kMuyuCameraLiveRelease, &badRel, sizeof(badRel),
                                nullptr, &outSz, ring, arb, &tok, makeOps(&hw), 41ULL) ==
           RingStatus::kBadArg);

    badRel = MuyuCameraLiveReleaseArgs{kMuyuCameraLiveVersion, 3U, held[0].sequence};
    assert(dispatchLiveSelector(kMuyuCameraLiveRelease, &badRel, sizeof(badRel),
                                nullptr, &outSz, ring, arb, &tok, makeOps(&hw), 42ULL) ==
           RingStatus::kBadArg);

    // Valid release frees slot, double release rejected, producer can immediately write again
    MuyuCameraLiveReleaseArgs rel0{kMuyuCameraLiveVersion, held[0].slot, held[0].sequence};
    assert(dispatchLiveSelector(kMuyuCameraLiveRelease, &rel0, sizeof(rel0),
                                nullptr, &outSz, ring, arb, &tok, makeOps(&hw), 43ULL) ==
           RingStatus::kOk);
    assert(ring.slotState(held[0].slot) == RingSlotState::kFree);
    assert(dispatchLiveSelector(kMuyuCameraLiveRelease, &rel0, sizeof(rel0),
                                nullptr, &outSz, ring, arb, &tok, makeOps(&hw), 44ULL) ==
           RingStatus::kInvalidState);

    uint32_t recycledSlot = 99U;
    assert(ring.acquireWriteSlot(&recycledSlot) == RingStatus::kOk);
    assert(recycledSlot == held[0].slot);
    MuyuCameraLiveFrame f5 = makeValidFrame(kMuyuCameraRear, 64U, 32U, 5000ULL);
    assert(ring.publishSlot(recycledSlot, f5) == RingStatus::kOk);

    // Invalid publish geometry rolls back kWriting slot to kFree
    for (uint32_t k = 1U; k < 3U; ++k) {
        MuyuCameraLiveReleaseArgs relK{kMuyuCameraLiveVersion, held[k].slot, held[k].sequence};
        assert(dispatchLiveSelector(kMuyuCameraLiveRelease, &relK, sizeof(relK),
                                    nullptr, &outSz, ring, arb, &tok, makeOps(&hw), 50ULL + k) ==
               RingStatus::kOk);
    }
    uint32_t badSlot = 99U;
    assert(ring.acquireWriteSlot(&badSlot) == RingStatus::kOk);
    MuyuCameraLiveFrame badGeom = makeValidFrame(kMuyuCameraRear, 64U, 32U, 6000ULL);
    badGeom.bytes = 10U; // smaller than stride * height
    assert(ring.publishSlot(badSlot, badGeom) == RingStatus::kBadArg);
    assert(ring.slotState(badSlot) == RingSlotState::kFree);
}

void testLensBoundsAndFaultClosedTeardown()
{
    LiveSessionArbiter arb{};
    LiveRingManager ring(kMuyuCameraSlotBytes);
    MockHw hw{};
    int tok = 1;
    size_t outSz = 0U;

    MuyuCameraLiveStartArgs startArgs{kMuyuCameraLiveVersion, kMuyuCameraRear};
    assert(dispatchLiveSelector(kMuyuCameraLiveStart, &startArgs, sizeof(startArgs),
                                nullptr, &outSz, ring, arb, &tok, makeOps(&hw), 100ULL) ==
           RingStatus::kOk);

    // Before lens is enabled, LiveLens reports kMuyuCameraLensOff without calling HW move
    MuyuCameraLiveLensArgs lensAsk{kMuyuCameraLiveVersion, 512U};
    MuyuCameraLiveLensState lensSt{};
    outSz = sizeof(lensSt);
    assert(dispatchLiveSelector(kMuyuCameraLiveLens, &lensAsk, sizeof(lensAsk),
                                &lensSt, &outSz, ring, arb, &tok, makeOps(&hw), 110ULL) ==
           RingStatus::kOk);
    assert(lensSt.state == kMuyuCameraLensOff);
    assert(hw.lensMoves == 0U);

    // Configure rear lens online with factory EEPROM bytes
    const uint8_t eeprom[6] = { 0x6C, 0x02, 0x2C, 0x01, 0x00, 0x00 }; // near=620, far=300
    ring.configureLens(true, eeprom);

    // Query-only (kMuyuCameraLensKeep) does not move lens
    lensAsk = MuyuCameraLiveLensArgs{kMuyuCameraLiveVersion, kMuyuCameraLensKeep};
    outSz = sizeof(lensSt);
    assert(dispatchLiveSelector(kMuyuCameraLiveLens, &lensAsk, sizeof(lensAsk),
                                &lensSt, &outSz, ring, arb, &tok, makeOps(&hw), 120ULL) ==
           RingStatus::kOk);
    assert(lensSt.state == kMuyuCameraLensOn);
    assert(lensSt.moves == 0U);
    assert(memcmp(lensSt.stored, eeprom, 6U) == 0);

    // Valid bounds [0..1023]
    lensAsk = MuyuCameraLiveLensArgs{kMuyuCameraLiveVersion, 0U};
    outSz = sizeof(lensSt);
    assert(dispatchLiveSelector(kMuyuCameraLiveLens, &lensAsk, sizeof(lensAsk),
                                &lensSt, &outSz, ring, arb, &tok, makeOps(&hw), 130ULL) ==
           RingStatus::kOk);
    assert(lensSt.position == 0U && lensSt.moves == 1U && lensSt.movedTicks == 130ULL);

    lensAsk = MuyuCameraLiveLensArgs{kMuyuCameraLiveVersion, kMuyuCameraLensMax};
    outSz = sizeof(lensSt);
    assert(dispatchLiveSelector(kMuyuCameraLiveLens, &lensAsk, sizeof(lensAsk),
                                &lensSt, &outSz, ring, arb, &tok, makeOps(&hw), 140ULL) ==
           RingStatus::kOk);
    assert(lensSt.position == kMuyuCameraLensMax && lensSt.moves == 2U && lensSt.movedTicks == 140ULL);

    // Out-of-bounds targets (> 1023 and != kMuyuCameraLensKeep) rejected with kBadArg
    lensAsk = MuyuCameraLiveLensArgs{kMuyuCameraLiveVersion, kMuyuCameraLensMax + 1U};
    outSz = sizeof(lensSt);
    assert(dispatchLiveSelector(kMuyuCameraLiveLens, &lensAsk, sizeof(lensAsk),
                                &lensSt, &outSz, ring, arb, &tok, makeOps(&hw), 150ULL) ==
           RingStatus::kBadArg);
    assert(hw.lensMoves == 2U);

    lensAsk = MuyuCameraLiveLensArgs{kMuyuCameraLiveVersion, 0xfffffffeU};
    outSz = sizeof(lensSt);
    assert(dispatchLiveSelector(kMuyuCameraLiveLens, &lensAsk, sizeof(lensAsk),
                                &lensSt, &outSz, ring, arb, &tok, makeOps(&hw), 151ULL) ==
           RingStatus::kBadArg);

    // Failing HW actuator transitions lens to kMuyuCameraLensFailed
    hw.lensRc = -1;
    lensAsk = MuyuCameraLiveLensArgs{kMuyuCameraLiveVersion, 400U};
    outSz = sizeof(lensSt);
    assert(dispatchLiveSelector(kMuyuCameraLiveLens, &lensAsk, sizeof(lensAsk),
                                &lensSt, &outSz, ring, arb, &tok, makeOps(&hw), 160ULL) ==
           RingStatus::kOk);
    assert(lensSt.state == kMuyuCameraLensFailed);

    // Fault-closed SMMU/guard fault aborts wait and forces cleanOff == 0 even if HW stop says clean
    ring.failFaultClosed(9U, true, true);
    MuyuCameraLiveFrame frame{};
    outSz = sizeof(frame);
    assert(dispatchLiveSelector(kMuyuCameraLiveWait, nullptr, 0U,
                                &frame, &outSz, ring, arb, &tok, makeOps(&hw), 170ULL) ==
           RingStatus::kAborted);

    uint32_t slot = 0U;
    assert(ring.acquireWriteSlot(&slot) == RingStatus::kInvalidState);

    MuyuCameraLiveStatus st{};
    outSz = sizeof(st);
    hw.stopClean = true;
    assert(dispatchLiveSelector(kMuyuCameraLiveStop, nullptr, 0U,
                                &st, &outSz, ring, arb, &tok, makeOps(&hw), 180ULL) ==
           RingStatus::kOk);
    assert(st.state == kMuyuCameraFailed);
    assert(st.failedStep == 9U);
    assert(st.guardFault == 1U);
    assert(st.smmuFault == 1U);
    assert(st.cleanOff == 0U);
    assert(!arb.isBusy());

    // Post-stop operations fail closed with kNotOpen
    outSz = sizeof(frame);
    assert(dispatchLiveSelector(kMuyuCameraLiveWait, nullptr, 0U,
                                &frame, &outSz, ring, arb, &tok, makeOps(&hw), 190ULL) ==
           RingStatus::kNotOpen);
    outSz = sizeof(lensSt);
    assert(dispatchLiveSelector(kMuyuCameraLiveLens, &lensAsk, sizeof(lensAsk),
                                &lensSt, &outSz, ring, arb, &tok, makeOps(&hw), 191ULL) ==
           RingStatus::kNotOpen);
}

} // namespace

int main()
{
    testRingOffsetsAndGeometry();
    testAllocationCancellation();
    testArbiterAndFailClosedStart();
    testPublishWaitReleaseAndOverflow();
    testLensBoundsAndFaultClosedTeardown();
    printf("camera_ring_host: PASS\n");
    return 0;
}
