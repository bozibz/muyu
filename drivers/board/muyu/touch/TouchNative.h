// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Origin: lenzhang/UniXNU-xiaomipad8pro@ba3f4c833e93e47a319d8a6668f6b2baf06d4311 (package/PianoTouch/TouchNative.h)
//
// Native direct-touch slot router: maps tracked contacts onto the eight HID Finger collections of
// TouchScreenHid.h (Contact Identifier = slot + 1), handles clean lifts, per-contact palm
// cancellation (Tip + Untouch followed by release for any tracked finger that turned palm, while
// unaffected fingers keep tracking), and recovery cancellation in landscape panel axes (rotated by
// BackBoard via displayUUID).
#ifndef MUYU_TOUCH_NATIVE_H
#define MUYU_TOUCH_NATIVE_H

#include <stdint.h>
#include "TouchScreenHid.h"

namespace muyutouch {

struct NativeContact {
    uint8_t id;
    bool palm;
    int32_t x;        // landscape panel pixels
    int32_t y;
};

enum class NativeSlotState : uint8_t { Free, Touching, Lifting };

struct NativeSlotRec {
    NativeSlotState state = NativeSlotState::Free;
    uint8_t track = 0;
    uint16_t x = 0;
    uint16_t y = 0;
};

enum class NativeNoteKind : uint8_t { Down, Up, Cancel, Palm, Full };

struct NativeNote {
    NativeNoteKind kind;
    uint8_t slot;
    uint8_t track;
    uint16_t x;
    uint16_t y;
};

struct NativeRouter {
    NativeSlotRec slot[kScreenSlots];
    ScreenSlot lastSent[kScreenSlots] = {};
    bool hasLastSent = false;
    uint32_t reports = 0;
    uint32_t downs = 0;
    uint32_t ups = 0;
    uint32_t cancels = 0;
    uint32_t palms = 0;
    uint32_t full = 0;
    uint32_t maxFingers = 0;
    uint32_t dupSkipped = 0;
};

constexpr unsigned kNativeMaxReports = 2;
constexpr unsigned kNativeMaxNotes = 3 * kScreenSlots;

struct NativeOut {
    unsigned count = 0;
    uint8_t report[kNativeMaxReports][kScreenReportBytes];
    unsigned noteCount = 0;
    NativeNote notes[kNativeMaxNotes];
};

inline void nativeReset(NativeRouter &r)
{
    r = NativeRouter{};
}

inline bool nativeIdle(const NativeRouter &r)
{
    for (const NativeSlotRec &s : r.slot) {
        if (s.state == NativeSlotState::Touching) {
            return false;
        }
    }
    return true;
}

namespace detail {

inline void nativeNote(NativeOut &o, NativeNoteKind k, unsigned slot, const NativeSlotRec &s)
{
    if (o.noteCount < kNativeMaxNotes) {
        o.notes[o.noteCount++] = NativeNote{k, static_cast<uint8_t>(slot), s.track, s.x, s.y};
    }
}

inline void nativeEmit(NativeRouter &r, NativeOut &o, const ScreenSlot slots[kScreenSlots])
{
    if (o.count >= kNativeMaxReports) {
        return;
    }
    screenReport(slots, o.report[o.count++]);
    for (unsigned s = 0; s < kScreenSlots; ++s) {
        r.lastSent[s] = slots[s];
    }
    r.hasLastSent = true;
    ++r.reports;
}

// Cancel every active touch with Tip + Untouch, then release them.
inline void nativeCancelAll(NativeRouter &r, NativeOut &o)
{
    ScreenSlot a[kScreenSlots] = {};
    ScreenSlot b[kScreenSlots] = {};
    bool any = false;
    for (unsigned s = 0; s < kScreenSlots; ++s) {
        NativeSlotRec &k = r.slot[s];
        if (k.state != NativeSlotState::Touching) {
            continue;
        }
        any = true;
        a[s] = ScreenSlot{
            static_cast<uint8_t>(kSlotTip | kSlotInRange | kSlotValid | kSlotUntouch),
            static_cast<uint8_t>(s + 1),
            k.x,
            k.y,
        };
        b[s] = ScreenSlot{
            static_cast<uint8_t>(kSlotValid),
            static_cast<uint8_t>(s + 1),
            k.x,
            k.y,
        };
        nativeNote(o, NativeNoteKind::Cancel, s, k);
    }
    for (NativeSlotRec &k : r.slot) {
        k = NativeSlotRec{};
    }
    if (!any) {
        return;
    }
    ++r.cancels;
    nativeEmit(r, o, a);
    nativeEmit(r, o, b);
    for (ScreenSlot &s : r.lastSent) {
        s = ScreenSlot{};
    }
    r.hasLastSent = false;
}

}  // namespace detail

inline void nativeCancel(NativeRouter &r, NativeOut &o)
{
    o = NativeOut{};
    detail::nativeCancelAll(r, o);
}

inline void nativeUpdate(NativeRouter &r, const NativeContact *c, unsigned n, int32_t panelW, int32_t panelH,
                         NativeOut &o, uint32_t deadband)
{
    o = NativeOut{};
    // Slots a lift or cancel emptied on the previous frame are free from this frame on.
    for (NativeSlotRec &k : r.slot) {
        if (k.state == NativeSlotState::Lifting) {
            k = NativeSlotRec{};
        }
    }
    // Per-contact palm cancellation: any followed finger that turned palm gets Tip + Untouch
    // followed by release, while unaffected fingers stay down and keep tracking.
    bool palmSlot[kScreenSlots] = {};
    bool anyPalm = false;
    for (unsigned s = 0; s < kScreenSlots; ++s) {
        const NativeSlotRec &k = r.slot[s];
        if (k.state != NativeSlotState::Touching) {
            continue;
        }
        for (unsigned i = 0; i < n; ++i) {
            if (c[i].palm && c[i].id == k.track) {
                palmSlot[s] = true;
                anyPalm = true;
                break;
            }
        }
    }
    if (anyPalm) {
        ScreenSlot cancelFrame[kScreenSlots] = {};
        for (unsigned s = 0; s < kScreenSlots; ++s) {
            const NativeSlotRec &k = r.slot[s];
            if (k.state != NativeSlotState::Touching) {
                continue;
            }
            if (palmSlot[s]) {
                ++r.palms;
                cancelFrame[s] = ScreenSlot{
                    static_cast<uint8_t>(kSlotTip | kSlotInRange | kSlotValid | kSlotUntouch),
                    static_cast<uint8_t>(s + 1),
                    k.x,
                    k.y,
                };
                detail::nativeNote(o, NativeNoteKind::Palm, s, k);
                detail::nativeNote(o, NativeNoteKind::Cancel, s, k);
            } else {
                cancelFrame[s] = ScreenSlot{
                    static_cast<uint8_t>(kSlotTip | kSlotInRange | kSlotValid),
                    static_cast<uint8_t>(s + 1),
                    k.x,
                    k.y,
                };
            }
        }
        ++r.cancels;
        detail::nativeEmit(r, o, cancelFrame);
    }
    auto pos = [&](const NativeContact &k, uint16_t &x, uint16_t &y) {
        x = screenScale(k.x, panelW);
        y = screenScale(k.y, panelH);
    };
    ScreenSlot out[kScreenSlots] = {};
    bool send = false;
    for (unsigned s = 0; s < kScreenSlots; ++s) {
        NativeSlotRec &k = r.slot[s];
        if (k.state != NativeSlotState::Touching) {
            continue;
        }
        if (palmSlot[s]) {
            out[s] = ScreenSlot{
                static_cast<uint8_t>(kSlotValid),
                static_cast<uint8_t>(s + 1),
                k.x,
                k.y,
            };
            k.state = NativeSlotState::Lifting;
            send = true;
            continue;
        }
        const NativeContact *found = nullptr;
        for (unsigned i = 0; i < n && !found; ++i) {
            if (!c[i].palm && c[i].id == k.track) {
                found = &c[i];
            }
        }
        send = true;
        if (found) {
            uint16_t nx = 0;
            uint16_t ny = 0;
            pos(*found, nx, ny);
            const uint8_t flags = static_cast<uint8_t>(kSlotTip | kSlotInRange | kSlotValid);
            const uint8_t contactId = static_cast<uint8_t>(s + 1);
            bool withinDeadband = false;
            if (deadband > 0u && !anyPalm && r.hasLastSent &&
                r.lastSent[s].flags == flags && r.lastSent[s].contact == contactId) {
                const int32_t dx = static_cast<int32_t>(nx) - static_cast<int32_t>(r.lastSent[s].x);
                const int32_t dy = static_cast<int32_t>(ny) - static_cast<int32_t>(r.lastSent[s].y);
                const int32_t adx = dx < 0 ? -dx : dx;
                const int32_t ady = dy < 0 ? -dy : dy;
                if (static_cast<uint32_t>(adx) <= deadband && static_cast<uint32_t>(ady) <= deadband) {
                    withinDeadband = true;
                }
            }
            if (!withinDeadband) {
                k.x = nx;
                k.y = ny;
            }
            out[s] = ScreenSlot{
                flags,
                contactId,
                k.x,
                k.y,
            };
        } else {
            out[s] = ScreenSlot{
                static_cast<uint8_t>(kSlotValid),
                static_cast<uint8_t>(s + 1),
                k.x,
                k.y,
            };
            k.state = NativeSlotState::Lifting;
            ++r.ups;
            detail::nativeNote(o, NativeNoteKind::Up, s, k);
        }
    }
    for (unsigned i = 0; i < n; ++i) {
        if (c[i].palm) {
            continue;
        }
        bool known = false;
        for (const NativeSlotRec &k : r.slot) {
            known = known || (k.state != NativeSlotState::Free && k.track == c[i].id);
        }
        if (known) {
            continue;
        }
        unsigned s = 0;
        while (s < kScreenSlots && r.slot[s].state != NativeSlotState::Free) {
            ++s;
        }
        if (s == kScreenSlots) {
            ++r.full;
            if (o.noteCount < kNativeMaxNotes) {
                o.notes[o.noteCount++] = NativeNote{NativeNoteKind::Full, 0xff, c[i].id, 0, 0};
            }
            continue;
        }
        NativeSlotRec &k = r.slot[s];
        k.state = NativeSlotState::Touching;
        k.track = c[i].id;
        pos(c[i], k.x, k.y);
        out[s] = ScreenSlot{
            static_cast<uint8_t>(kSlotTip | kSlotInRange | kSlotValid),
            static_cast<uint8_t>(s + 1),
            k.x,
            k.y,
        };
        send = true;
        ++r.downs;
        detail::nativeNote(o, NativeNoteKind::Down, s, k);
    }
    unsigned touching = 0;
    for (const NativeSlotRec &k : r.slot) {
        touching += k.state == NativeSlotState::Touching;
    }
    if (touching > r.maxFingers) {
        r.maxFingers = touching;
    }
    if (send) {
        // Byte-level (flags, contact, x, y) deduplication for steady-state MOVE-only frames.
        // DOWN / UP / Cancel / Palm / Full ALWAYS pass immediately with 0 latency.
        if (!anyPalm && o.noteCount == 0u && r.hasLastSent) {
            bool same = true;
            for (unsigned s = 0; s < kScreenSlots; ++s) {
                if (out[s].flags != r.lastSent[s].flags ||
                    out[s].contact != r.lastSent[s].contact ||
                    out[s].x != r.lastSent[s].x ||
                    out[s].y != r.lastSent[s].y) {
                    same = false;
                    break;
                }
            }
            if (same) {
                ++r.dupSkipped;
                return;
            }
        }
        detail::nativeEmit(r, o, out);
    }
}

inline void nativeUpdate(NativeRouter &r, const NativeContact *c, unsigned n, int32_t panelW, int32_t panelH,
                         NativeOut &o)
{
    nativeUpdate(r, c, n, panelW, panelH, o, 0u);
}

}  // namespace muyutouch

#endif
