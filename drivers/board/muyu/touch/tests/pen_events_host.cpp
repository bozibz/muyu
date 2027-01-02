// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan unit tests for MuyuTouch stylus & watchdog stack:
//   - PenEvents (Enter/Move/Down/Drag/Up/Leave, double-click slop/time, eraser switch, barrel right-click,
//     press ID wraparound, pure-integer unitFloat IEEE-754 accuracy, 16-bit pressure & signed tilt packing)
//   - Tilt rotation across 0 / 90 / 180 / 270 degrees with X/Y held in panel axes (erhai d1281e47 & 3308201e)
//   - Pen-proximity palm-rejection state machine (erhai 26b350e7 + tail window + wait-for-all-fingers-lift)
//   - Configurable consecutive watchdog-reset frame detector (erhai 9ba6be7d)
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "MuyuPenCore.h"
#include "PenEvents.h"
#include "TouchHelpers.h"
#include "TouchNative.h"

using namespace muyutouch;
using namespace muyutouch::stylus;

namespace {

struct PenRig {
    PenTracker tracker;
    std::vector<PenEvent> events;
    uint64_t now = 100000u;

    void frame(int32_t x, int32_t y, int32_t pressure, uint8_t buttons = 0u, uint32_t clickMs = 500u)
    {
        now += 4u;
        const uint8_t flags = static_cast<uint8_t>((pressure ? kTip : 0u) | buttons);
        tracker.frame(PenSample{{x, y}, {flags, pressure, 12, -24}}, now, clickMs,
                      [this](const PenEvent &e) { events.push_back(e); });
    }

    bool leave()
    {
        return tracker.leave([this](const PenEvent &e) { events.push_back(e); });
    }

    void tap(int32_t x, int32_t y, uint8_t buttons = 0u)
    {
        frame(x, y, 3000, buttons);
        frame(x, y, 0, buttons);
    }

    std::string kinds()
    {
        std::string out;
        for (const PenEvent &e : events) {
            out += (e.right ? "ELmDGU" : "ELmdgu")[e.kind];
        }
        events.clear();
        return out;
    }
};

float bitsToFloat(uint32_t bits)
{
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

void testPenEventsLifecycle()
{
    // 1. Stroke: hover -> down -> drag -> up -> leave.
    {
        PenRig r;
        r.frame(1000, 2000, 0);
        r.frame(1010, 2010, 1);
        r.frame(2000, 2100, kPressureMax);
        r.frame(2010, 2110, 0);
        const std::vector<PenEvent> e = r.events;
        assert(r.kinds() == "Emdgu");
        assert(r.leave());
        assert(r.kinds() == "L");
        assert(!r.leave());
        assert(e[1].sample.point.x == 1000 && e[1].sample.axes.pressure == 0 && e[1].sample.axes.tiltY == -24);
        assert(e[2].sample.axes.pressure == 1 && e[2].clicks == 1);
        assert(e[3].sample.axes.pressure == kPressureMax && e[3].press == e[2].press);
        assert(e[4].press == e[2].press && e[4].clicks == 0 && e[4].sample.axes.pressure == 0);
    }

    // 2. Double-click slop, timing, stroke cancellation, tool switch, and custom clickMs.
    {
        PenRig r;
        r.tap(5000, 5000);
        r.leave();
        r.tap(5000 + kTapSlop, 5000 - kTapSlop);
        assert(r.events[1].clicks == 1 && r.events[2].clicks == 1);
        assert(r.events[5].clicks == 2 && r.events[6].clicks == 2 && r.events[5].press != r.events[1].press);
        r.kinds();
        // Outside tap slop -> resets to 1.
        r.tap(5000 + 2 * kTapSlop + 1, 5000 - kTapSlop);
        assert(r.events[0].clicks == 1);
        // Outside double-click window -> resets to 1.
        r.now += 500u;
        r.kinds();
        r.tap(5000 + 2 * kTapSlop + 1, 5000 - kTapSlop);
        assert(r.events[0].clicks == 1);
        r.kinds();
        // Dragging past kTapSlop turns a tap into a stroke (clicks=0 on Up, next tap starts at 1).
        r.frame(9000, 9000, 100);
        r.frame(9400, 9000, 100);
        r.frame(9000, 9000, 0);
        r.tap(9000, 9000);
        assert(r.events[2].clicks == 0 && r.events[3].clicks == 1);
        r.kinds();
        // Eraser switch emits Leave + Enter and resets click count.
        r.tap(9000, 9000, kEraser);
        assert(r.events[2].clicks == 1 && r.kinds() == "LEdu");
        // Barrel button held at Down turns press into right-click.
        r.tap(9000, 9000, kEraser | kBarrel);
        assert(r.events[0].clicks == 1 && r.kinds() == "DU");
        // User-configured double-click speed.
        PenRig fast;
        fast.frame(10, 10, 1, 0u, 4u);
        fast.frame(10, 10, 0, 0u, 4u);
        fast.frame(10, 10, 1, 0u, 4u);
        assert(fast.events[3].kind == PenEvent::Down && fast.events[3].clicks == 1);
    }

    // 3. Eraser transition while pressed lifts previous tool first.
    {
        PenRig r;
        r.frame(100, 100, 0);
        r.frame(100, 100, 0, kEraser);
        assert(!r.events[2].eraser && r.events[3].eraser && r.kinds() == "EmLEm");
        r.frame(100, 100, 50, kEraser);
        r.frame(120, 100, 50);
        assert(r.events[1].eraser && r.events[2].eraser && !r.events[3].eraser);
        assert(r.events[1].sample.point.x == 100 && r.events[4].sample.point.x == 120);
        assert(r.kinds() == "duLEd");
    }

    // 4. Barrel button latched only at Down.
    {
        PenRig r;
        r.frame(100, 100, 0, kBarrel);
        assert((r.events[1].sample.axes.flags & kBarrel) != 0u && r.kinds() == "Em");
        r.frame(100, 100, 50, kBarrel);
        r.frame(200, 100, 50);
        r.frame(200, 100, 0);
        assert(r.kinds() == "DGU");
        r.frame(200, 100, 50);
        r.frame(300, 100, 50, kBarrel);
        r.frame(300, 100, 0, kBarrel);
        assert(r.kinds() == "dgu");
    }

    // 5. PenRange timeout synthesizes Up + Leave where the pen was last seen.
    {
        PenRig r;
        PenRange range;
        r.frame(100, 100, 50, kBarrel);
        range.frame(r.now);
        r.frame(700, 800, 60, kBarrel);
        range.frame(r.now);
        r.kinds();
        assert(range.waitMs(r.now + 20u, 500u) == kPenGoneMs - 20u);
        assert(!range.expire(r.now + kPenGoneMs - 1u));
        assert(range.expire(r.now + kPenGoneMs));
        assert(range.lost == 1u);
        assert(r.leave());
        assert(r.events[0].sample.point.x == 700 && r.events[0].sample.axes.pressure == 0 &&
               r.events[0].sample.axes.flags == 0u);
        assert(r.kinds() == "UL" && !r.leave());
    }

    // A session boundary must break the click chain even after a real
    // up and leave, but must not recycle the previous press ID.
    {
        PenRig r;
        r.tap(4000, 3000);
        r.leave();
        const uint16_t first = r.events[1].press;
        r.tracker.forgetClicks();
        r.frame(4000, 3000, 500);
        assert(r.events.back().clicks == 1 && r.events.back().press != first);
        assert(r.leave());
        assert(r.events[r.events.size() - 2].clicks == 0);
        r.frame(4000, 3000, 500);
        assert(r.events.back().clicks == 1);
    }

    // 6. Press ID wraps cleanly within 1..32767.
    {
        PenRig r;
        for (unsigned i = 0; i < 32770u; ++i) {
            r.events.clear();
            r.frame(static_cast<int32_t>((i % 2u) * 1000u), 0, 1);
            assert(r.events.back().kind == PenEvent::Down);
            assert(r.events.back().press >= 1u && r.events.back().press <= 32767u);
            r.frame(static_cast<int32_t>((i % 2u) * 1000u), 0, 0);
        }
    }

    // 7. Pure-integer unitFloat IEEE-754 accuracy & 16-bit pressure/tilt packing.
    assert(unitFloat(0u, static_cast<uint32_t>(kXMax)) == 0u);
    assert(bitsToFloat(unitFloat(static_cast<uint32_t>(kXMax), static_cast<uint32_t>(kXMax))) == 1.0f);
    for (uint32_t v = 1u; v < static_cast<uint32_t>(kXMax); v += 13u) {
        const double err = static_cast<double>(bitsToFloat(unitFloat(v, static_cast<uint32_t>(kXMax)))) -
                           static_cast<double>(v) / static_cast<double>(kXMax);
        assert(err <= 0.0 && err > -1.0 / static_cast<double>(1u << 23));
    }
    assert(packPressure16(0) == 0u);
    assert(packPressure16(kPressureMax) == 65535u);
    assert(packPressure16(kPressureMax + 500) == 65535u);
    assert(packTiltX16(60) == 32767 && packTiltX16(-60) == -32767 && packTiltX16(0) == 0);
    assert(packTiltY16(60) == -32767 && packTiltY16(-60) == 32767 && packTiltY16(0) == 0);
}

void testTiltRotationAcrossAllOrientations()
{
    const PenSample base{{12345, 6789}, {kTip, 8192, 30, -45}};

    // Position MUST stay in landscape panel axes across 0/90/180/270 deg (WindowServer rotates X/Y);
    // ONLY tilt vectors rotate clockwise in-driver (erhai d1281e47 & 3308201e).
    const PenSample r0 = mapPen(base, 0u);
    assert(r0.point.x == 12345 && r0.point.y == 6789);
    assert(r0.axes.tiltX == 30 && r0.axes.tiltY == -45);

    const PenSample r90 = mapPen(base, 90u);
    assert(r90.point.x == 12345 && r90.point.y == 6789);
    assert(r90.axes.tiltX == 45 && r90.axes.tiltY == 30);

    const PenSample r180 = mapPen(base, 180u);
    assert(r180.point.x == 12345 && r180.point.y == 6789);
    assert(r180.axes.tiltX == -30 && r180.axes.tiltY == 45);

    const PenSample r270 = mapPen(base, 270u);
    assert(r270.point.x == 12345 && r270.point.y == 6789);
    assert(r270.axes.tiltX == -45 && r270.axes.tiltY == -30);

    // Full 360-degree round-trip returns to base tilt.
    const PenSample roundTrip = mapPen(mapPen(mapPen(mapPen(base, 90u), 90u), 90u), 90u);
    assert(roundTrip.axes.tiltX == base.axes.tiltX && roundTrip.axes.tiltY == base.axes.tiltY);

    // Out-of-bounds clamping on coordinates, pressure, and tilt.
    const PenSample clamped = mapPen(PenSample{{-50, 99999}, {kTip, 99999, 95, -95}}, 90u);
    assert(clamped.point.x == 0 && clamped.point.y == kYMax);
    assert(clamped.axes.pressure == kPressureMax);
    assert(clamped.axes.tiltX == 60 && clamped.axes.tiltY == 60);

    // Bridge from MuyuPenRawSample (M80p & P81c).
    MuyuPenRawSample raw{};
    raw.model = MUYU_PEN_MODEL_M80P;
    raw.raw_x = 1000u;
    raw.raw_y = 2000u;
    raw.raw_pressure = MUYU_PEN_PRESSURE_M80P_MAX;
    raw.tilt_x_deg = 20;
    raw.tilt_y_deg = 40;
    raw.in_range = 1u;
    raw.tip_down = 1u;
    raw.distance = 0u;
    const PenSample mapped0 = sampleFromRaw(raw, kBarrel, 0u);
    assert(mapped0.point.x == 2000 && mapped0.point.y == kYMax - 1000);
    assert(mapped0.axes.pressure == kPressureMax);
    assert((mapped0.axes.flags & (kTip | kBarrel)) == (kTip | kBarrel));
    assert(mapped0.axes.tiltX == 40 && mapped0.axes.tiltY == -20);
    const PenSample mapped90 = sampleFromRaw(raw, 0u, 90u);
    assert(mapped90.point.x == mapped0.point.x && mapped90.point.y == mapped0.point.y);
    assert(mapped90.axes.tiltX == 20 && mapped90.axes.tiltY == 40);
}

void testPenPalmRejectionStateMachine()
{
    MuyuPenPalmGate gate{};
    muyu_pen_palm_gate_reset(&gate);
    NativeRouter router{};
    nativeReset(router);
    NativeOut out{};

    // 1. Before any pen frame, finger touches pass normally.
    NativeContact finger{1, false, 8000, 6000};
    assert(muyu_pen_palm_gate_step(&gate, 1u, 0, 1000u, MUYU_PEN_PALM_TAIL_MS) == MUYU_PEN_PALM_ALLOW);
    nativeUpdate(router, &finger, 1u, kPanelW, kPanelH, out);
    assert(out.count == 1u && !nativeIdle(router));

    // 2. Pen arrives while finger is touching -> CANCEL in-progress finger touches once, then SUPPRESS.
    muyu_pen_palm_gate_pen(&gate, 1u, 1010u);
    assert(muyu_pen_palm_gate_step(&gate, 1u, 1, 1010u, MUYU_PEN_PALM_TAIL_MS) == MUYU_PEN_PALM_CANCEL);
    nativeCancel(router, out);
    assert(out.count == 2u && nativeIdle(router));
    assert(gate.cancel_count == 1u && gate.wait_for_lift == 1u);

    // Further finger frames while pen is active stay suppressed without repeating CANCEL.
    assert(muyu_pen_palm_gate_step(&gate, 2u, 0, 1020u, MUYU_PEN_PALM_TAIL_MS) == MUYU_PEN_PALM_SUPPRESS);
    assert(gate.cancel_count == 1u);

    // 3. Pen leaves at 1100 ms; during tail window (1100..1349 ms), even after finger lifts and re-touches, suppress.
    muyu_pen_palm_gate_pen(&gate, 0u, 1100u);
    assert(muyu_pen_palm_gate_step(&gate, 0u, 0, 1150u, MUYU_PEN_PALM_TAIL_MS) == MUYU_PEN_PALM_SUPPRESS);
    assert(muyu_pen_palm_gate_step(&gate, 1u, 0, 1200u, MUYU_PEN_PALM_TAIL_MS) == MUYU_PEN_PALM_SUPPRESS);

    // 4. Tail window expires at 1350 ms, BUT palm/finger is still resting on screen (count=1) ->
    //    per erhai 26b350e7, stay suppressed until ALL fingers lift!
    assert(muyu_pen_palm_gate_step(&gate, 1u, 0, 1400u, MUYU_PEN_PALM_TAIL_MS) == MUYU_PEN_PALM_SUPPRESS);
    assert(muyu_pen_palm_gate_step(&gate, 1u, 0, 2000u, MUYU_PEN_PALM_TAIL_MS) == MUYU_PEN_PALM_SUPPRESS);

    // 5. All fingers lift (count=0) -> wait_for_lift clears, next finger touch is allowed!
    assert(muyu_pen_palm_gate_step(&gate, 0u, 0, 2010u, MUYU_PEN_PALM_TAIL_MS) == MUYU_PEN_PALM_ALLOW);
    assert(gate.wait_for_lift == 0u);
    assert(muyu_pen_palm_gate_step(&gate, 1u, 0, 2020u, MUYU_PEN_PALM_TAIL_MS) == MUYU_PEN_PALM_ALLOW);

    // 6. Clean pen stroke with NO fingers down at any point -> immediately ALLOW once tail expires.
    muyu_pen_palm_gate_reset(&gate);
    muyu_pen_palm_gate_pen(&gate, 1u, 5000u);
    assert(muyu_pen_palm_gate_step(&gate, 0u, 0, 5010u, MUYU_PEN_PALM_TAIL_MS) == MUYU_PEN_PALM_SUPPRESS);
    muyu_pen_palm_gate_pen(&gate, 0u, 5050u);
    assert(muyu_pen_palm_gate_step(&gate, 0u, 0, 5200u, MUYU_PEN_PALM_TAIL_MS) == MUYU_PEN_PALM_SUPPRESS);
    assert(muyu_pen_palm_gate_step(&gate, 1u, 0, 5300u, MUYU_PEN_PALM_TAIL_MS) == MUYU_PEN_PALM_ALLOW);
}

void testWatchdogReloadTrigger()
{
    uint8_t wdogFrame[64];
    uint8_t goodFrame[64];
    std::memset(wdogFrame, 0xa5, sizeof(wdogFrame));   // synthetic test pattern (NOT hardcoded to any unverified HW byte)
    std::memset(goodFrame, 0x11, sizeof(goodFrame));

    // 1. Default detector is DISABLED (no unverified hardware assumptions).
    WatchdogFrameDetector det{};
    assert(!det.enabled);
    for (int i = 0; i < 10; ++i) {
        assert(!det.observe(wdogFrame, sizeof(wdogFrame)));
    }
    assert(det.triggers == 0u && det.totalMatches == 0u);

    // 2. Configured for 4 consecutive uniform-byte frames -> triggers on exact 4th frame, resets cleanly.
    det.configure(true, 0xa5u, 16u, 4u);
    assert(!det.observe(wdogFrame, sizeof(wdogFrame)));
    assert(!det.observe(wdogFrame, sizeof(wdogFrame)));
    assert(!det.observe(wdogFrame, sizeof(wdogFrame)));
    assert(det.consecutive == 3u && det.triggers == 0u);
    assert(det.observe(wdogFrame, sizeof(wdogFrame)));
    assert(det.triggers == 1u && det.consecutive == 0u && det.totalMatches == 4u);

    // 3. Interleaved non-matching frame resets consecutive streak (no false reload on transient glitch).
    assert(!det.observe(wdogFrame, sizeof(wdogFrame)));
    assert(!det.observe(wdogFrame, sizeof(wdogFrame)));
    assert(!det.observe(wdogFrame, sizeof(wdogFrame)));
    assert(!det.observe(goodFrame, sizeof(goodFrame)));
    assert(det.consecutive == 0u);
    assert(!det.observe(wdogFrame, sizeof(wdogFrame)));
    assert(det.triggers == 1u);

    // 4. Partial match (1 byte differs within checked prefix) does NOT count as watchdog frame.
    uint8_t almost[64];
    std::memset(almost, 0xa5, sizeof(almost));
    almost[15] = 0xa4;
    det.reset();
    for (int i = 0; i < 6; ++i) {
        assert(!det.observe(almost, sizeof(almost)));
    }
    assert(det.triggers == 1u);

    // 5. Short buffer (< kMinSampleLen) or null pointer fails closed safely.
    assert(!det.observe(nullptr, 16u));
    assert(!det.observe(wdogFrame, 3u));
}

}  // namespace

int main()
{
    testPenEventsLifecycle();
    testTiltRotationAcrossAllOrientations();
    testPenPalmRejectionStateMachine();
    testWatchdogReloadTrigger();
    std::printf("pen_events_host: ALL CHECKS PASSED\n");
    return 0;
}
