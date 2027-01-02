// SPDX-License-Identifier: BSD-2-Clause-Patent
// Stateful, protocol-independent handoff for qualified panel positions and BLE
// samples. No unverified offsets, report IDs or timing constants for live use.
#pragma once
#include "PenEvents.h"

namespace muyutouch::stylus {

struct PressureReport {
    uint8_t id;       // taken from the matching HID collection
    uint8_t bytes;    // length without ID, including LE pressure at offset zero
};

inline uint32_t pressureMax(MuyuPenModel model)
{
    return model == MUYU_PEN_MODEL_M80P ? MUYU_PEN_PRESSURE_M80P_MAX :
           model == MUYU_PEN_MODEL_P81C ? MUYU_PEN_PRESSURE_P81C_MAX : 0u;
}

// Only for descriptors independently confirmed to carry little-endian
// pressure at offset zero. ID stripping depends on length, never byte 0 alone.
inline bool pressureLE(PressureReport report, uint8_t id, const uint8_t *data, size_t length,
                       MuyuPenModel model, uint16_t &value)
{
    if (!data || !report.id || report.id != id || report.bytes < 2 || !pressureMax(model))
        return false;
    if (length == size_t(report.bytes) + 1) {
        if (data[0] != id) return false;
        ++data;
    } else if (length != report.bytes) return false;
    const unsigned raw = data[0] | (unsigned(data[1]) << 8);
    if (raw > pressureMax(model)) return false;
    value = uint16_t(raw);
    return true;
}

// Timestamps from the two sources must already share a monotonic clock.
// A source is one selected HID collection, not the VID or a device name.
class PenPairing {
    static constexpr uint64_t panelLimitNs = uint64_t(kPenGoneMs) * 1000000ull;

    uint64_t epoch = 0, collection = 0, maxAgeNs = 0;
    MuyuPenModel model = MUYU_PEN_MODEL_M80P;
    uint64_t forceNs = 0, panelNs = 0, rejectThroughNs = 0;
    uint16_t force = 0, lastCounter = 0;
    bool near = false, touching = false;
    PenSample previous{};

public:
    // Link changes, resets, sleep and lid closure require the caller to
    // release its tracker. Old BLE and panel callbacks then fail the epoch test.
    void reset() { *this = PenPairing{}; }
    bool begin(uint64_t generation, uint64_t source, MuyuPenModel pen, uint64_t maxAge) {
        if (near) return false; // release the previous tracker before changing sessions
        reset();
        if (!generation || !source || !pressureMax(pen) || !maxAge) return false;
        epoch = generation;
        collection = source;
        model = pen;
        maxAgeNs = maxAge;
        return true;
    }

    template<class Move>
    bool pressure(uint64_t generation, uint64_t source, uint64_t ns, uint64_t now,
                  uint16_t raw, Move move)
    {
        if (!epoch || generation != epoch || source != collection || ns <= forceNs ||
            ns <= rejectThroughNs || ns > now || now - ns >= maxAgeNs ||
            (near && now < panelNs) ||
            raw > pressureMax(model)) return false;
        forceNs = ns;
        force = raw;
        if (!raw && touching) {
            // Lift even when no panel frame follows. Do not drag to a new
            // coordinate, and do not revive this stroke with a late sample.
            touching = false;
            previous.axes.flags &= ~kTip;
            previous.axes.pressure = 0;
            move(previous);
        }
        return true;
    }

    template<class Leave>
    void leave(uint64_t ns, Leave emit) {
        if (near) emit();
        panelNs = 0;
        near = touching = false;
        if (ns > rejectThroughNs) rejectThroughNs = ns;
        force = 0;
    }

    template<class Leave>
    void expire(uint64_t now, Leave emit)
    {
        if (!near) return;
        if (now < panelNs || (touching && now < forceNs)) {
            leave(now, emit);
            return;
        }
        const bool panelGone = now - panelNs >= panelLimitNs;
        const bool forceGone = touching && now - forceNs >= maxAgeNs;
        if (!panelGone && !forceGone) return;
        // Fence the old stroke at its first missed deadline. The worker
        // can wake later with new pressure already queued. Rejecting all
        // samples through 'now' would silently drop the next short tap.
        // Add only deadlines already reached, so neither sum can wrap.
        uint64_t end = panelGone ? panelNs + panelLimitNs : forceNs + maxAgeNs;
        if (forceGone && forceNs + maxAgeNs < end) end = forceNs + maxAgeNs;
        leave(end - 1u, emit);
    }

    uint32_t waitMs(uint64_t now, uint32_t budget) const {
        if (!near || !budget) return budget;
        // A BLE-only UP is delivered with the previous position. It
        // cannot extend the lifetime of the last physical panel scan.
        const auto deadline = [now](uint64_t last, uint64_t limit, uint32_t cap) {
            if (now < last || now - last >= limit) return 1u;
            const uint64_t left = (limit - (now - last)) / 1000000ull;
            if (!left) return 1u;
            return left < cap ? uint32_t(left) : cap;
        };
        const auto panel = deadline(panelNs, panelLimitNs, budget);
        return touching ? deadline(forceNs, maxAgeNs, panel) : panel;
    }

    // The worker may run just after the previous pressure's deadline while
    // a replacement was already queued before that deadline.
    bool refreshesStroke(uint64_t ns, uint64_t now) const {
        return touching && ns > forceNs && ns <= now && ns - forceNs < maxAgeNs &&
               now - ns < maxAgeNs && now >= panelNs &&
               now - panelNs < panelLimitNs;
    }

    bool freshEntryForce(uint64_t ns, uint64_t now, uint64_t window) const {
        return force && forceNs > rejectThroughNs && forceNs <= ns && ns <= now &&
               now-forceNs < window && now-forceNs < maxAgeNs;
    }

    // Samples in this interface are already in landscape panel axes.
    // apply mapPen() only once, at dispatch, using the angle from range entry.
    template<class Move, class Leave>
    bool position(uint64_t generation, uint64_t ns, uint64_t now, uint16_t counter,
                  bool valid, bool inRange, bool contact, PenSample position, Move move, Leave emit)
    {
        if (!epoch || generation != epoch) return false;
        expire(now, emit);
        const auto step = uint16_t(counter - lastCounter);
        if (!valid || ns > now || now - ns >= panelLimitNs ||
            ns <= rejectThroughNs || ns <= panelNs || (panelNs && (!step || step >= 0x8000u)))
            return false;
        if (inRange && (position.point.x < 0 || position.point.x > kXMax ||
            position.point.y < 0 || position.point.y > kYMax ||
            position.axes.tiltX < -kTiltMax || position.axes.tiltX > kTiltMax ||
            position.axes.tiltY < -kTiltMax || position.axes.tiltY > kTiltMax)) return false;
        panelNs = ns;
        lastCounter = counter;
        if (!inRange) {
            leave(ns, emit);
            return true;
        }
        near = true;
        const bool pressed = contact && force && forceNs <= ns && now - forceNs < maxAgeNs;
        const uint8_t grip = position.axes.flags & (kBarrel | kEraser);
        if (touching && !pressed) position = previous;
        if (!contact && forceNs <= ns) {
            force = 0;
            rejectThroughNs = ns;
        }
        position.axes.flags = uint8_t(grip | (pressed ? kTip : 0u));
        position.axes.pressure = pressed ?
            int32_t((uint64_t(force) * kPressureMax + pressureMax(model) / 2u) / pressureMax(model)) : 0;
        previous = position;
        touching = pressed;
        move(position);
        return true;
    }
};

} // namespace muyutouch::stylus
