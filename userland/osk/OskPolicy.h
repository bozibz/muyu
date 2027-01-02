// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C policy deciding between MuyuTouchKeyboard (IMK palette) and macOS's
// built-in Accessibility Keyboard, plus HID report-descriptor keyboard filtering.
//
// Design reference: onepluspad-2pro-macos userland/osk/OskPolicy.h
// (BSD-2-Clause-Patent, commits 75400b9a, ee8fe7ee, ed177e03).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline bool muyu_osk_streq(const char *a, const char *b) {
    return a && b && strcmp(a, b) == 0;
}

// USB HID Usage Tables 1.4:
//   Generic Desktop (0x01): Mouse (0x02), Keyboard (0x06)
//   Keyboard/Keypad (0x07): 'a' (0x04)
//   LEDs (0x08)
#define MUYU_OSK_HID_PAGE_GENERIC_DESKTOP 0x01u
#define MUYU_OSK_HID_USAGE_GD_MOUSE 0x02u
#define MUYU_OSK_HID_USAGE_GD_KEYBOARD 0x06u
#define MUYU_OSK_HID_PAGE_KEYBOARD 0x07u
#define MUYU_OSK_HID_PAGE_LED 0x08u
#define MUYU_OSK_HID_USAGE_A 0x04u
#define MUYU_OSK_AUTOHIDE_NOTIFY "org.muyu.touchkeyboard.hide"

// Return true when a HID report descriptor (HID 1.11 §6.2.2) describes a keyboard
// meant for typing letters:
//   - has an Input item on Keyboard/Keypad page (0x07) covering 'a' (0x04), AND
//   - either has an Output item on LEDs page (0x08) or has no Generic Desktop Mouse
//     (0x01/0x02) collection.
// This rejects styluses declaring shortcut keys without 'a' and composite mice
// (e.g. Logitech M585) declaring a full key map alongside a pointer with no LEDs.
static inline bool muyu_osk_types_letters(const uint8_t *d, size_t length) {
    if (!d || length == 0) return false;
    uint32_t page = 0, first = 0, usage = 0;
    bool letter = false, letters = false, lights = false, mouse = false;
    for (size_t i = 0; i < length;) {
        const uint8_t item = d[i++];
        if (item == 0xfeu) {
            // Long item (HID 1.11 §6.2.2.3): [0xfe, dataSize, longTag, data...]
            if (length - i < 2u) return false;
            const size_t longSize = d[i];
            if (longSize > length - i - 2u) return false;
            i += 2u + longSize;
            continue;
        }
        const size_t size = (item & 3u) == 3u ? 4u : (size_t)(item & 3u);
        if (size > length - i) return false;
        uint32_t value = 0;
        for (size_t k = 0; k < size; ++k) value |= (uint32_t)d[i + k] << (8u * k);
        i += size;
        switch (item & 0xfcu) {
            case 0x04: page = value; continue;
            case 0x08: usage = value; letter |= (value == MUYU_OSK_HID_USAGE_A); continue;
            case 0x18: first = value; continue;
            case 0x28: letter |= (first <= MUYU_OSK_HID_USAGE_A && value >= MUYU_OSK_HID_USAGE_A); continue;
            case 0x80: letters |= (letter && page == MUYU_OSK_HID_PAGE_KEYBOARD); break;
            case 0x90: lights |= (page == MUYU_OSK_HID_PAGE_LED); break;
            case 0xa0: mouse |= (page == MUYU_OSK_HID_PAGE_GENERIC_DESKTOP && usage == MUYU_OSK_HID_USAGE_GD_MOUSE); break;
            case 0xb0: case 0xc0: break;
            default: continue;
        }
        // Main item ends local items.
        letter = false;
        first = 0;
        usage = 0;
    }
    return letters && (lights || !mouse);
}

// Classify an IOHIDDevice as an external physical keyboard. Built-In services and
// Virtual keyboards never suppress the OSK. Optional Serial cover VID/PID exclusion
// applies only to Transport=Serial (0 = disabled until verified on hardware).
static inline bool muyu_osk_is_external_keyboard_ex(bool builtIn,
                                                    uint32_t vendorId,
                                                    uint32_t productId,
                                                    const char *transport,
                                                    uint32_t primaryUsagePage,
                                                    uint32_t primaryUsage,
                                                    bool typesLetters,
                                                    uint32_t coverVendorId,
                                                    uint32_t coverProductId) {
    if (builtIn || !typesLetters) return false;
    if (primaryUsagePage != MUYU_OSK_HID_PAGE_GENERIC_DESKTOP ||
        primaryUsage != MUYU_OSK_HID_USAGE_GD_KEYBOARD) {
        return false;
    }
    if (coverVendorId != 0u && coverProductId != 0u &&
        vendorId == coverVendorId && productId == coverProductId &&
        muyu_osk_streq(transport, "Serial")) {
        return false;
    }
    return !muyu_osk_streq(transport, "Virtual");
}

static inline bool muyu_osk_is_external_keyboard(bool builtIn,
                                                 uint32_t vendorId,
                                                 uint32_t productId,
                                                 const char *transport,
                                                 uint32_t primaryUsagePage,
                                                 uint32_t primaryUsage,
                                                 bool typesLetters) {
    return muyu_osk_is_external_keyboard_ex(builtIn, vendorId, productId, transport,
                                            primaryUsagePage, primaryUsage, typesLetters, 0u, 0u);
}

// MuyuKeyboard publishes muyu-keyboard-state="disabled" (when muyu-keyboard=0) or
// "absent-parked" without needing to wait for muyu-keyboard-attached. Treat both
// as an immediate "no cover attached" answer so loginwindow never stalls 5 s.
static inline bool muyu_osk_cover_state_resolves_absent(const char *state) {
    return muyu_osk_streq(state, "disabled") || muyu_osk_streq(state, "absent-parked");
}

// Evaluate MuyuKeyboard properties into (known, inUse):
//   1. muyu-keyboard-in-use is authoritative when present.
//   2. muyu-keyboard-state "disabled" or "absent-parked" resolves immediately to known=true, inUse=false.
//   3. muyu-keyboard-attached (or CoverConnected) is in-use unless muyu-keyboard-table=="tablet" (folded back).
static inline void muyu_osk_eval_cover_state(bool hasInUse,
                                             bool inUse,
                                             const char *state,
                                             bool hasAttached,
                                             bool attached,
                                             const char *table,
                                             bool *knownOut,
                                             bool *inUseOut) {
    if (hasInUse) {
        if (knownOut) *knownOut = true;
        if (inUseOut) *inUseOut = inUse;
        return;
    }
    if (muyu_osk_cover_state_resolves_absent(state)) {
        if (knownOut) *knownOut = true;
        if (inUseOut) *inUseOut = false;
        return;
    }
    if (hasAttached) {
        if (knownOut) *knownOut = true;
        if (inUseOut) *inUseOut = attached && !muyu_osk_streq(table, "tablet");
        return;
    }
    if (knownOut) *knownOut = false;
    if (inUseOut) *inUseOut = false;
}

enum MuyuOskHideReason {
    MUYU_OSK_HIDE_NONE = 0,
    MUYU_OSK_HIDE_COVER_ATTACHED = 1,
    MUYU_OSK_HIDE_EXTERNAL_KBD = 2,
    MUYU_OSK_HIDE_BOTH = 3,
};

typedef struct {
    bool initialized;
    bool autoHideEnabled;
    bool lastCoverInUse;
    uint32_t lastExternalCount;
    uint32_t hideCount;
    enum MuyuOskHideReason lastReason;
} MuyuOskAutoHideState;

static inline void muyu_osk_autohide_init(MuyuOskAutoHideState *st, bool enabled) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->autoHideEnabled = enabled;
}

static inline const char *muyu_osk_hide_reason_name(enum MuyuOskHideReason reason) {
    switch (reason) {
        case MUYU_OSK_HIDE_COVER_ATTACHED: return "cover";
        case MUYU_OSK_HIDE_EXTERNAL_KBD: return "external-kbd";
        case MUYU_OSK_HIDE_BOTH: return "cover+external-kbd";
        default: return "none";
    }
}

// External/keyboard-cover auto-hide detection hook:
// Emits *shouldHideNow=true when a magnetic keyboard cover transitions to in-use
// or when an external physical keyboard is attached (externalCount increases), so
// MuyuTouchKeyboard immediately dismisses any visible touch palette without
// fighting subsequent explicit manual toggles.
static inline enum MuyuOskHideReason muyu_osk_autohide_step(MuyuOskAutoHideState *st,
                                                            bool coverInUse,
                                                            uint32_t externalCount,
                                                            bool *shouldHideNow) {
    if (shouldHideNow) *shouldHideNow = false;
    if (!st) return MUYU_OSK_HIDE_NONE;

    const bool coverAttachedNow = coverInUse && (!st->initialized || !st->lastCoverInUse);
    const bool extAddedNow = (externalCount > 0u) && (!st->initialized || externalCount > st->lastExternalCount);

    st->initialized = true;
    st->lastCoverInUse = coverInUse;
    st->lastExternalCount = externalCount;

    if (!st->autoHideEnabled || (!coverAttachedNow && !extAddedNow)) {
        return MUYU_OSK_HIDE_NONE;
    }

    enum MuyuOskHideReason reason = MUYU_OSK_HIDE_NONE;
    if (coverAttachedNow && extAddedNow) {
        reason = MUYU_OSK_HIDE_BOTH;
    } else if (coverAttachedNow) {
        reason = MUYU_OSK_HIDE_COVER_ATTACHED;
    } else {
        reason = MUYU_OSK_HIDE_EXTERNAL_KBD;
    }
    st->lastReason = reason;
    ++st->hideCount;
    if (shouldHideNow) *shouldHideNow = true;
    return reason;
}

enum MuyuTouchKeyboard {
    MUYU_TOUCH_ABSENT,
    MUYU_TOUCH_STARTING,
    MUYU_TOUCH_THERE,
    MUYU_TOUCH_FAILED,
};

static inline bool muyu_osk_starts_touch(enum MuyuTouchKeyboard *touch, bool wanted) {
    if (!wanted || *touch != MUYU_TOUCH_ABSENT) return false;
    *touch = MUYU_TOUCH_STARTING;
    return true;
}

typedef struct {
    bool switchControl;  // Switch Control draws its own keyboard
    bool keyboard;       // Magnetic cover (in use) or external physical keyboard
    bool coverUnknown;   // MuyuKeyboard has not published its first answer yet
    bool loginOrLocked;  // No IMK input method runs at loginwindow / lock screen
    enum MuyuTouchKeyboard touchKeyboard;
} MuyuOskFacts;

// Start MuyuTouchKeyboard on every unlocked desktop with Switch Control off so its
// menu-bar icon remains available to raise/hide it even with a keyboard attached.
static inline bool muyu_osk_wants_touch_app(MuyuOskFacts now) {
    return !now.switchControl && !now.loginOrLocked;
}

enum MuyuOskState { MUYU_OSK_LEAVE, MUYU_OSK_ON, MUYU_OSK_OFF };

typedef struct {
    enum MuyuOskState touch;   // MuyuTouchKeyboard (IMK palette)
    enum MuyuOskState system;  // macOS Accessibility Keyboard
} MuyuOskTarget;

static inline MuyuOskTarget muyu_osk_target(MuyuOskFacts now) {
    MuyuOskTarget target = {MUYU_OSK_LEAVE, MUYU_OSK_LEAVE};
    if (now.switchControl || (now.coverUnknown && !now.keyboard)) return target;
    if (now.keyboard) {
        target.touch = target.system = MUYU_OSK_OFF;
    } else {
        if (!now.loginOrLocked) target.touch = MUYU_OSK_ON;
        // Keep the Accessibility Keyboard off while MuyuTouchKeyboard is starting so
        // it does not linger on desktop after every login.
        target.system = (now.loginOrLocked || now.touchKeyboard == MUYU_TOUCH_FAILED)
            ? MUYU_OSK_ON
            : MUYU_OSK_OFF;
    }
    return target;
}

// Decide whether to toggle macOS's Accessibility Keyboard. When ON, re-show it if
// closed; when OFF, close it once on transition so the user can still open it manually.
static inline bool muyu_osk_switches(enum MuyuOskState *last, enum MuyuOskState wanted, bool enabled) {
    const bool changed = (wanted != *last);
    *last = wanted;
    return wanted == MUYU_OSK_ON ? !enabled : (wanted == MUYU_OSK_OFF && enabled && changed);
}

#ifdef __cplusplus
}
#endif
