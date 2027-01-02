// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C layout, HID report descriptor, and multi-touch modifier state machine
// for MuyuTouchKeyboard (clean-room, zero Apple framework dependencies).
//
// Design reference: onepluspad-2pro-macos userland/osk/TouchKeys.h (BSD-2-Clause-Patent).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// USB HID Usage Tables 1.4 Keyboard/Keypad page (0x07) usages referenced by name.
// Globe and Hide are internal sentinel values above the 0x00..0x57 key bitmap.
enum {
    kTouchSpace = 0x2c,
    kTouchCapsLock = 0x39,
    kTouchRight = 0x4f,
    kTouchUp = 0x52,
    kTouchModifiers = 0xe0,
    kTouchGlobe = 0xf0,
    kTouchHide = 0xf1,
};

typedef struct {
    uint8_t usage;
    uint8_t mac;       // HIToolbox kVK_ code for layout-dependent legends, or kTouchNoCode
    uint8_t row;
    uint8_t quarters;  // Key width in quarters of a standard letter key
    const char *name;  // Text legend, or SF Symbol name for arrows/Globe/Hide
} TouchKey;

enum { kTouchNoCode = 0xff, kTouchRows = 5, kTouchRowQuarters = 64 };

// 5-row ANSI Mac layout (no function row): each row sums to kTouchRowQuarters (64).
static const TouchKey kTouchKeys[] = {
    {0x29, kTouchNoCode, 0, 4, "esc"}, {0x35, 0x32, 0, 4, NULL}, {0x1e, 0x12, 0, 4, NULL}, {0x1f, 0x13, 0, 4, NULL},
    {0x20, 0x14, 0, 4, NULL}, {0x21, 0x15, 0, 4, NULL}, {0x22, 0x17, 0, 4, NULL}, {0x23, 0x16, 0, 4, NULL}, {0x24, 0x1a, 0, 4, NULL},
    {0x25, 0x1c, 0, 4, NULL}, {0x26, 0x19, 0, 4, NULL}, {0x27, 0x1d, 0, 4, NULL}, {0x2d, 0x1b, 0, 4, NULL}, {0x2e, 0x18, 0, 4, NULL},
    {0x2a, kTouchNoCode, 0, 8, "delete"},
    {0x2b, kTouchNoCode, 1, 10, "tab"}, {0x14, 0x0c, 1, 4, NULL}, {0x1a, 0x0d, 1, 4, NULL}, {0x08, 0x0e, 1, 4, NULL},
    {0x15, 0x0f, 1, 4, NULL}, {0x17, 0x11, 1, 4, NULL}, {0x1c, 0x10, 1, 4, NULL}, {0x18, 0x20, 1, 4, NULL}, {0x0c, 0x22, 1, 4, NULL},
    {0x12, 0x1f, 1, 4, NULL}, {0x13, 0x23, 1, 4, NULL}, {0x2f, 0x21, 1, 4, NULL}, {0x30, 0x1e, 1, 4, NULL}, {0x31, 0x2a, 1, 6, NULL},
    {kTouchCapsLock, kTouchNoCode, 2, 11, "caps lock"}, {0x04, 0x00, 2, 4, NULL}, {0x16, 0x01, 2, 4, NULL}, {0x07, 0x02, 2, 4, NULL},
    {0x09, 0x03, 2, 4, NULL}, {0x0a, 0x05, 2, 4, NULL}, {0x0b, 0x04, 2, 4, NULL}, {0x0d, 0x26, 2, 4, NULL}, {0x0e, 0x28, 2, 4, NULL},
    {0x0f, 0x25, 2, 4, NULL}, {0x33, 0x29, 2, 4, NULL}, {0x34, 0x27, 2, 4, NULL}, {0x28, kTouchNoCode, 2, 9, "return"},
    {0xe1, kTouchNoCode, 3, 13, "shift"}, {0x1d, 0x06, 3, 4, NULL}, {0x1b, 0x07, 3, 4, NULL}, {0x06, 0x08, 3, 4, NULL},
    {0x19, 0x09, 3, 4, NULL}, {0x05, 0x0b, 3, 4, NULL}, {0x11, 0x2d, 3, 4, NULL}, {0x10, 0x2e, 3, 4, NULL}, {0x36, 0x2b, 3, 4, NULL},
    {0x37, 0x2f, 3, 4, NULL}, {0x38, 0x2c, 3, 4, NULL}, {0xe5, kTouchNoCode, 3, 11, "shift"},
    {kTouchGlobe, kTouchNoCode, 4, 4, "globe"}, {0xe0, kTouchNoCode, 4, 5, "control"}, {0xe2, kTouchNoCode, 4, 5, "option"},
    {0xe3, kTouchNoCode, 4, 6, "command"}, {kTouchSpace, kTouchNoCode, 4, 19, "space"}, {0xe7, kTouchNoCode, 4, 5, "command"},
    {0x50, kTouchNoCode, 4, 4, "arrow.left"}, {kTouchUp, kTouchNoCode, 4, 4, "arrow.up"}, {0x51, kTouchNoCode, 4, 4, "arrow.down"},
    {kTouchRight, kTouchNoCode, 4, 4, "arrow.right"}, {kTouchHide, kTouchNoCode, 4, 4, "keyboard.chevron.compact.down"},
};
enum { kTouchKeyCount = sizeof(kTouchKeys) / sizeof(kTouchKeys[0]) };

static inline bool touch_is_symbol(unsigned key) {
    const uint8_t usage = kTouchKeys[key].usage;
    return usage >= kTouchGlobe || (usage >= kTouchRight && usage <= kTouchUp);
}

// Keep letter keys square, capped at two fifths of screen height in wide layouts.
static inline float touch_height(float width, float screenHeight) {
    const float square = width * (4 * kTouchRows) / kTouchRowQuarters;
    const float maxHeight = screenHeight * 0.4f;
    return square < maxHeight ? square : maxHeight;
}

typedef struct {
    float x, y, w, h;
} TouchRect;

// Tile keys with zero gaps so touches between visual keycaps still register.
static inline TouchRect touch_rect(unsigned key, float width, float height) {
    unsigned before = 0;
    for (unsigned i = key; i-- > 0 && kTouchKeys[i].row == kTouchKeys[key].row;) {
        before += kTouchKeys[i].quarters;
    }
    const float x = width * before / kTouchRowQuarters;
    const float end = width * (before + kTouchKeys[key].quarters) / kTouchRowQuarters;
    const float y = height * kTouchKeys[key].row / kTouchRows;
    const float bottom = height * (kTouchKeys[key].row + 1) / kTouchRows;
    const TouchRect r = {x, y, end - x, bottom - y};
    return r;
}

// Return the key index at (x, y), or kTouchKeyCount if outside the keyboard bounds.
static inline unsigned touch_hit(float x, float y, float width, float height) {
    for (unsigned key = 0; key < kTouchKeyCount; ++key) {
        const TouchRect r = touch_rect(key, width, height);
        if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h) return key;
    }
    return kTouchKeyCount;
}

// Input report matching kTouchDescriptor (13 bytes: 8 modifiers + 1 Globe + 7 pad + 88 keys).
typedef struct {
    uint8_t modifiers;  // usages 0xe0..0xe7
    uint8_t fn;         // bit 0: Globe / Fn
    uint8_t keys[11];   // bitmap for usages 0x00..0x57
} TouchReport;

static const uint8_t kTouchDescriptor[] = {
    0x05, 0x01,                    // Usage Page (Generic Desktop)
    0x09, 0x06,                    // Usage (Keyboard)
    0xa1, 0x01,                    // Collection (Application)
    0x15, 0x00, 0x25, 0x01,        //   Logical Minimum (0), Logical Maximum (1)
    0x75, 0x01,                    //   Report Size (1)
    0x05, 0x07,                    //   Usage Page (Keyboard/Keypad)
    0x19, 0xe0, 0x29, 0xe7,        //   Usage Minimum (Left Control), Usage Maximum (Right GUI)
    0x95, 0x08, 0x81, 0x02,        //   Report Count (8), Input (Data, Variable, Absolute)
    0x06, 0xff, 0x00, 0x09, 0x03,  //   Usage Page (Apple Vendor Top Case), Usage (Keyboard Fn)
    0x95, 0x01, 0x81, 0x02,        //   Report Count (1), Input (Data, Variable, Absolute)
    0x95, 0x07, 0x81, 0x01,        //   Report Count (7), Input (Constant)
    0x05, 0x07,                    //   Usage Page (Keyboard/Keypad)
    0x19, 0x00, 0x29, 0x57,        //   Usage Minimum (0x00), Usage Maximum (0x57)
    0x95, 0x58, 0x81, 0x02,        //   Report Count (88), Input (Data, Variable, Absolute)
    0x05, 0x08, 0x09, 0x02,        //   Usage Page (LEDs), Usage (Caps Lock)
    0x95, 0x01, 0x91, 0x02,        //   Report Count (1), Output (Data, Variable, Absolute)
    0x95, 0x07, 0x91, 0x01,        //   Report Count (7), Output (Constant)
    0xc0,                          // End Collection
};

// Multi-touch state: tapped modifiers latch for the next non-Globe/non-Caps key.
typedef struct {
    TouchReport now;
    uint8_t fingers[kTouchKeyCount];
    uint8_t latched;  // modifiers latched by a short tap
    uint8_t spent;    // modifiers that should clear instead of latching on lift
    uint8_t taken;    // 1 + key index currently consuming latched modifiers
} TouchState;

// Ordered HID reports produced by one touch transition. Modifiers and keys never
// change in the same report so ordering stays unambiguous to HID consumers.
typedef struct {
    TouchReport report[3];
    unsigned count;
} TouchReports;

static inline uint8_t touch_modifier(unsigned key) {
    const uint8_t usage = kTouchKeys[key].usage;
    return (usage >= kTouchModifiers && usage < kTouchModifiers + 8)
        ? (uint8_t)(1u << (usage - kTouchModifiers))
        : 0u;
}

static inline void touch_set(TouchState *s, uint8_t *byte, uint8_t bits, bool on, TouchReports *out) {
    const uint8_t value = on ? (uint8_t)(*byte | bits) : (uint8_t)(*byte & (uint8_t)~bits);
    if (value == *byte) return;
    *byte = value;
    out->report[out->count++] = s->now;
}

static inline void touch_set_key(TouchState *s, unsigned key, bool on, TouchReports *out) {
    const uint8_t usage = kTouchKeys[key].usage;
    if (usage == kTouchGlobe) {
        touch_set(s, &s->now.fn, 1u, on, out);
    } else {
        touch_set(s, &s->now.keys[usage / 8], (uint8_t)(1u << (usage % 8)), on, out);
    }
}

static inline void touch_unlatch(TouchState *s, TouchReports *out) {
    const uint8_t latched = s->latched;
    s->latched = 0u;
    s->taken = 0u;
    touch_set(s, &s->now.modifiers, latched, false, out);
}

static inline TouchReports touch_down(TouchState *s, unsigned key) {
    TouchReports out = {{{0, 0, {0}}}, 0};
    if (key >= kTouchKeyCount) return out;
    const uint8_t modifier = touch_modifier(key);
    const uint8_t usage = kTouchKeys[key].usage;
    const bool again = s->fingers[key]++ > 0;
    if (s->taken) touch_unlatch(s, &out);
    if (modifier) {
        if (again) return out;
        if (s->latched & modifier) {
            s->spent |= modifier;
        } else {
            s->spent &= (uint8_t)~modifier;
        }
        s->latched &= (uint8_t)~modifier;
        touch_set(s, &s->now.modifiers, modifier, true, &out);
        return out;
    }
    // Re-press from a second finger emits an up then down transition.
    if (again) touch_set_key(s, key, false, &out);
    s->spent |= s->now.modifiers;
    if (s->latched && usage != kTouchGlobe && usage != kTouchCapsLock) {
        s->taken = (uint8_t)(key + 1u);
    }
    touch_set_key(s, key, true, &out);
    return out;
}

static inline TouchReports touch_up(TouchState *s, unsigned key, bool tapped) {
    TouchReports out = {{{0, 0, {0}}}, 0};
    if (key >= kTouchKeyCount) return out;
    const uint8_t modifier = touch_modifier(key);
    if (!s->fingers[key] || --s->fingers[key]) return out;
    if (!modifier) {
        touch_set_key(s, key, false, &out);
        if (s->taken == key + 1u) touch_unlatch(s, &out);
    } else if (tapped && !(s->spent & modifier)) {
        s->latched |= modifier;
    } else {
        touch_set(s, &s->now.modifiers, modifier, false, &out);
    }
    return out;
}

// Release all pressed keys and modifiers immediately.
static inline TouchReports touch_release(TouchState *s) {
    TouchReports out = {{{0, 0, {0}}}, 0};
    const TouchReport none = {0, 0, {0}};
    out.count = memcmp(&s->now, &none, sizeof(none)) != 0 ? 1u : 0u;
    memset(s, 0, sizeof(*s));
    return out;
}

#ifdef __cplusplus
}
#endif
