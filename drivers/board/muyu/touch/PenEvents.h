// SPDX-License-Identifier: BSD-2-Clause-Patent
// Stylus tablet/mouse event tracker, tilt rotation, and range timeout for Xiaomi Pad 7 Pro (muyu, NT36532E).
// Ported from onepluspad-2pro-macos (erhai d1281e47, 3308201e, 26b350e7), adapted to muyu panel axes
// (32000 x 21360, 239 x 163 mm) and MuyuPenCore.h. Kernel-independent (no floating point) so host
// ASan/UBSan tests exercise the exact same code path as MuyuPenService.
//
// PenPacket.h describes the O81 CSOT transport. Real stroke accuracy and
// display orientation still need device verification. Live decoding is opt-in.
#ifndef MUYU_TOUCH_PEN_EVENTS_H
#define MUYU_TOUCH_PEN_EVENTS_H

#include <stddef.h>
#include <stdint.h>

#include "MuyuPenCore.h"

namespace muyutouch::stylus {

// Panel landscape coordinate bounds matching NVT_LONG_AXIS_MAX x NVT_SHORT_AXIS_MAX (32000 x 21360).
constexpr int32_t kPanelW = 32000;
constexpr int32_t kPanelH = 21360;
constexpr int32_t kXMax = kPanelW - 1;
constexpr int32_t kYMax = kPanelH - 1;
constexpr int32_t kPressureMax = static_cast<int32_t>(MUYU_PEN_PRESSURE_P81C_MAX);   // 16383
constexpr int32_t kTiltMax = MUYU_PEN_TILT_MAX_DEG;                                  // 60 deg

// 8 dp of 1/160 inch (1.27 mm) on a 239 mm / 32000-unit panel: 1.27 / 239 * 32000 ~= 170 units.
constexpr int32_t kTapSlop = 170;

constexpr uint8_t kTip = 1u << 0;
constexpr uint8_t kBarrel = 1u << 1;
constexpr uint8_t kEraser = 1u << 2;

// Without a valid pen frame for this long, synthesize Leave so a dropped release frame never
// leaves the pen hovering or finger touch suppressed (Linux hid-uclogic-core.c inrange_timer).
constexpr uint32_t kPenGoneMs = 100u;

template <class T>
constexpr T clamp(T x, T lo, T hi)
{
    return x < lo ? lo : (x > hi ? hi : x);
}

struct PenAxes {
    uint8_t flags = 0;
    int32_t pressure = 0;   // 0..kPressureMax
    int32_t tiltX = 0;      // -kTiltMax..kTiltMax degrees
    int32_t tiltY = 0;      // -kTiltMax..kTiltMax degrees
};

struct PanelPoint {
    int32_t x = 0;          // landscape panel X: 0..kXMax
    int32_t y = 0;          // landscape panel Y: 0..kYMax
};

struct PenSample {
    PanelPoint point{};
    PenAxes axes{};
};

// Keep pen X/Y position in landscape panel axes so WindowServer rotates it with the display
// (SkyLight WSHIDUpdateCursorLocationToDeviceScaledPoint, erhai 3308201e), while rotating the
// tilt vector clockwise in-driver across 0 / 90 / 180 / 270 degrees (erhai d1281e47 & 3308201e).
inline PenSample mapPen(PenSample sample, uint32_t degrees)
{
    sample.point.x = clamp(sample.point.x, int32_t{0}, kXMax);
    sample.point.y = clamp(sample.point.y, int32_t{0}, kYMax);
    sample.axes.pressure = clamp(sample.axes.pressure, int32_t{0}, kPressureMax);
    const int32_t tx = clamp(sample.axes.tiltX, -kTiltMax, kTiltMax);
    const int32_t ty = clamp(sample.axes.tiltY, -kTiltMax, kTiltMax);
    switch (degrees % 360u) {
        case 90u:
            sample.axes.tiltX = -ty;
            sample.axes.tiltY = tx;
            break;
        case 180u:
            sample.axes.tiltX = -tx;
            sample.axes.tiltY = -ty;
            break;
        case 270u:
            sample.axes.tiltX = ty;
            sample.axes.tiltY = -tx;
            break;
        default:
            sample.axes.tiltX = tx;
            sample.axes.tiltY = ty;
            break;
    }
    return sample;
}

// Bridge a verified MuyuPenRawSample (portrait Android Z64 bounds: ABS_X 0..21359, ABS_Y 0..31999)
// into a panel-axis PenSample with tilt rotated to `degrees`.
// Default panel flip for Android replay. The SPI worker also supports the
// hardware rotation overrides shared with the finger path.
inline PenSample sampleFromRaw(const MuyuPenRawSample &raw, uint8_t extraFlags, uint32_t degrees)
{
    const uint32_t pMax = (raw.model == MUYU_PEN_MODEL_P81C)
                              ? MUYU_PEN_PRESSURE_P81C_MAX
                              : MUYU_PEN_PRESSURE_M80P_MAX;
    const bool tip = (raw.tip_down != 0u) && (raw.distance == 0u);
    int32_t pressure = 0;
    if (tip && pMax > 0u) {
        const uint32_t clamped = raw.raw_pressure > pMax ? pMax : raw.raw_pressure;
        pressure = static_cast<int32_t>(
            (static_cast<uint64_t>(clamped) * static_cast<uint64_t>(kPressureMax) + (pMax / 2u)) / pMax);
    }
    PenSample s{};
    // Portrait raw (raw_x in 0..21359, raw_y in 0..31999) -> landscape panel (x in 0..31999, y in 0..21359).
    s.point.x = clamp(static_cast<int32_t>(raw.raw_y), int32_t{0}, kXMax);
    s.point.y = kYMax - clamp(static_cast<int32_t>(raw.raw_x), int32_t{0}, kYMax);
    s.axes.flags = static_cast<uint8_t>((tip ? kTip : 0u) | (extraFlags & (kBarrel | kEraser)));
    s.axes.pressure = pressure;
    s.axes.tiltX = clamp(raw.tilt_y_deg, -kTiltMax, kTiltMax);
    s.axes.tiltY = clamp(-raw.tilt_x_deg, -kTiltMax, kTiltMax);
    return mapPen(s, degrees);
}

// 16-bit tablet pressure (0..65535) and signed 16-bit tilt (-32767..32767, +Y away from user).
constexpr uint16_t packPressure16(int32_t pressure)
{
    const int32_t clamped = clamp(pressure, int32_t{0}, kPressureMax);
    return static_cast<uint16_t>(
        (static_cast<uint64_t>(clamped) * 65535ull) / static_cast<uint64_t>(kPressureMax));
}

constexpr int16_t packTiltX16(int32_t tiltX)
{
    const int32_t clamped = clamp(tiltX, -kTiltMax, kTiltMax);
    return static_cast<int16_t>((clamped * 32767) / kTiltMax);
}

constexpr int16_t packTiltY16(int32_t tiltY)
{
    const int32_t clamped = clamp(tiltY, -kTiltMax, kTiltMax);
    // macOS NXTabletPointData tilt.y grows away from the user, opposite to panel +Y (downward).
    return static_cast<int16_t>((-clamped * 32767) / kTiltMax);
}

struct PenEvent {
    enum Kind : uint8_t { Enter, Leave, Move, Down, Drag, Up } kind;
    bool eraser;
    bool right;
    uint16_t press;     // unique press ID (1..INT16_MAX) shared across Down, Drag, Up
    int32_t clicks;     // multi-click count; drops to 0 once stroke wanders past kTapSlop
    PenSample sample;   // position in panel axes; tilt already rotated to display orientation
};

class PenTracker {
    PenSample last{};
    PanelPoint tap{};
    uint64_t tapMs = 0;
    int32_t clicks = 0;
    uint16_t press = 0;
    bool near = false;
    bool down = false;
    bool eraser = false;
    bool right = false;

    PenEvent makeEvent(PenEvent::Kind kind) const
    {
        return PenEvent{kind, eraser, right, press, clicks, last};
    }

    bool beside() const
    {
        const int32_t dx = last.point.x - tap.x;
        const int32_t dy = last.point.y - tap.y;
        return dx <= kTapSlop && dx >= -kTapSlop && dy <= kTapSlop && dy >= -kTapSlop;
    }

public:
    void reset()
    {
        last = PenSample{};
        tap = PanelPoint{};
        tapMs = 0;
        clicks = 0;
        press = 0;
        near = false;
        down = false;
        eraser = false;
        right = false;
    }

    bool isNear() const { return near; }
    bool isDown() const { return down; }

    // Session changes break the multi-click chain. Keep the press sequence
    // monotonic, including when the next tool re-enters at the same point.
    void forgetClicks() { clicks = 0; }

    template <class Emit>
    void frame(const PenSample &sample, uint64_t nowMs, uint32_t clickMs, Emit emit)
    {
        const bool tip = (sample.axes.flags & kTip) != 0u;
        const bool barrel = (sample.axes.flags & kBarrel) != 0u;
        const bool rubber = (sample.axes.flags & kEraser) != 0u;
        if (rubber != eraser) {
            leave(emit);
            clicks = 0;
        }
        last = sample;
        if (!near) {
            near = true;
            eraser = rubber;
            emit(makeEvent(PenEvent::Enter));
        }
        if (down) {
            down = tip;
            if (!beside()) {
                clicks = 0;
            }
            emit(makeEvent(tip ? PenEvent::Drag : PenEvent::Up));
        } else if (tip) {
            const bool withinTime = (nowMs >= tapMs) && ((nowMs - tapMs) < static_cast<uint64_t>(clickMs));
            clicks = (clicks > 0 && barrel == right && withinTime && beside()) ? (clicks + 1) : 1;
            down = true;
            right = barrel;
            press = static_cast<uint16_t>((press % 32767u) + 1u);
            tap = last.point;
            tapMs = nowMs;
            emit(makeEvent(PenEvent::Down));
        } else {
            emit(makeEvent(PenEvent::Move));
        }
    }

    // Returns false when the pen was not in range.
    template <class Emit>
    bool leave(Emit emit)
    {
        if (!near) {
            return false;
        }
        last.axes.flags = 0;
        last.axes.pressure = 0;
        if (down) {
            // A forced UP closes a lost stroke. It cannot establish a
            // double click. A real tip-up followed by Leave still can.
            forgetClicks();
            emit(makeEvent(PenEvent::Up));
        }
        emit(makeEvent(PenEvent::Leave));
        near = false;
        down = false;
        return true;
    }
};

struct PenRange {
    bool near = false;
    uint64_t lastMs = 0;
    uint32_t longestGapMs = 0;
    uint32_t lost = 0;

    void reset()
    {
        near = false;
        lastMs = 0;
        longestGapMs = 0;
        lost = 0;
    }

    void frame(uint64_t nowMs)
    {
        if (near && nowMs >= lastMs) {
            const uint64_t gap = nowMs - lastMs;
            if (gap > longestGapMs) {
                longestGapMs = gap > 0xffffffffull ? 0xffffffffu : static_cast<uint32_t>(gap);
            }
        }
        near = true;
        lastMs = nowMs;
    }

    // Returns true once when no valid pen frame has arrived for kPenGoneMs.
    bool expire(uint64_t nowMs)
    {
        if (!near || nowMs < lastMs || (nowMs - lastMs) < kPenGoneMs) {
            return false;
        }
        near = false;
        ++lost;
        return true;
    }

    // Wait budget until the next frame or range expiry, capped at idleMs.
    uint32_t waitMs(uint64_t nowMs, uint32_t idleMs) const
    {
        if (!near) {
            return idleMs;
        }
        const uint64_t past = nowMs >= lastMs ? (nowMs - lastMs) : 0u;
        const uint64_t left = past < kPenGoneMs ? (kPenGoneMs - past) : 1u;
        return left < idleMs ? static_cast<uint32_t>(left) : idleMs;
    }
};

// Pure-integer IEEE-754 float bits for value/max in [0.0f, 1.0f]: kernel kexts build without FP.
constexpr uint32_t unitFloat(uint32_t value, uint32_t max)
{
    if (value == 0u || max == 0u) {
        return 0u;
    }
    if (value >= max) {
        return 0x3f800000u;
    }
    unsigned shift = 23u;
    while (((static_cast<uint64_t>(value) << shift) / max) >> 23 == 0u) {
        ++shift;
    }
    return ((150u - shift) << 23) |
           (static_cast<uint32_t>((static_cast<uint64_t>(value) << shift) / max) & 0x7fffffu);
}

}  // namespace muyutouch::stylus

#endif /* MUYU_TOUCH_PEN_EVENTS_H */
