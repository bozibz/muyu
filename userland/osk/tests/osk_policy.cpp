// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for muyu-osk policy, HID letter+LED filtering, manual touch-app launch,
// and loginwindow cover-wait resolution.
#include "../OskPolicy.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include <vector>

static void testDeviceClassification() {
    // Non-keyboard HID devices and boundary usages are ignored.
    assert(!muyu_osk_is_external_keyboard(false, 0x046d, 0xc52b, "USB", 1u, 2u, true));
    assert(!muyu_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 0u, 0u, true));
    assert(!muyu_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 0u, 6u, true));
    assert(!muyu_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 1u, 0u, true));
    assert(!muyu_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 1u, 7u, true));
    assert(!muyu_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 2u, 6u, true));
    assert(!muyu_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 6u, 1u, true));

    // Built-In HID services are always excluded.
    assert(!muyu_osk_is_external_keyboard(true, 0x1af4, 0x5055, "USB", 1u, 6u, true));
    assert(!muyu_osk_is_external_keyboard(true, 0x1234, 0x5678, "SPI", 1u, 6u, true));
    assert(!muyu_osk_is_external_keyboard(true, 0x05ac, 0x029c, "Bluetooth", 1u, 6u, true));

    // Optional Serial pogo cover exclusion works only when VID/PID configured and transport is Serial.
    assert(!muyu_osk_is_external_keyboard_ex(false, 0x1234, 0x5678, "Serial", 1u, 6u, true, 0x1234, 0x5678));
    assert(muyu_osk_is_external_keyboard_ex(false, 0x1234, 0x5678, "Bluetooth", 1u, 6u, true, 0x1234, 0x5678));
    assert(muyu_osk_is_external_keyboard_ex(false, 0x1234, 0x5678, "Serial", 1u, 6u, true, 0u, 0u));

    // Virtual keyboards and devices that do not pass the HID letter+LED filter never suppress OSK.
    assert(!muyu_osk_is_external_keyboard(false, 0x05ac, 0x024f, "Virtual", 1u, 6u, true));
    assert(!muyu_osk_is_external_keyboard(false, 0x330a, 0x0001, "Bluetooth Low Energy", 1u, 6u, false));

    // Composite non-keyboard primary usages are rejected.
    assert(!muyu_osk_is_external_keyboard(false, 0x046d, 0xb034, "Bluetooth Low Energy", 1u, 2u, true));
    assert(!muyu_osk_is_external_keyboard(false, 0x046d, 0xb034, "Bluetooth Low Energy", 1u, 1u, true));
    assert(!muyu_osk_is_external_keyboard(false, 0x054c, 0x0ce6, "Bluetooth", 1u, 5u, true));
    assert(!muyu_osk_is_external_keyboard(false, 0x0000, 0x0000, "Bluetooth Low Energy", 12u, 1u, true));
    assert(!muyu_osk_is_external_keyboard(false, 0x056a, 0x037a, "USB", 13u, 2u, true));

    // Real external USB and Bluetooth keyboards count.
    assert(muyu_osk_is_external_keyboard(false, 0x05ac, 0x024f, "USB", 1u, 6u, true));
    assert(muyu_osk_is_external_keyboard(false, 0x3434, 0x0404, "Bluetooth Low Energy", 1u, 6u, true));
    assert(muyu_osk_is_external_keyboard(false, 0x046d, 0xb35b, "BluetoothLowEnergy", 1u, 6u, true));
    assert(muyu_osk_is_external_keyboard(false, 0x1af4, 0x0001, "USB", 1u, 6u, true));
    assert(muyu_osk_is_external_keyboard(false, 0x05ac, 0x029c, "Bluetooth", 1u, 6u, true));
}

static void testLetters() {
    const auto types = [](std::initializer_list<uint8_t> d) { return muyu_osk_types_letters(d.begin(), d.size()); };
    // Stylus shortcut-only descriptor (F21 only, no 'a').
    assert(!types({0x05, 1, 0x09, 6, 0xa1, 1, 0x85, 2, 0x95, 5, 0x75, 8, 0x15, 0, 0x25, 0x70, 0x05, 7, 0x19, 0x70, 0x29, 0x70, 0x81, 0, 0xc0}));
    // Standard HID 1.11 Appendix E.6 boot keyboard (with LED output).
    assert(types({0x05, 1, 0x09, 6, 0xa1, 1, 0x05, 7, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0, 0x25, 1, 0x75, 1, 0x95, 8, 0x81, 2,
                  0x95, 5, 0x05, 8, 0x19, 1, 0x29, 5, 0x91, 2, 0x95, 6, 0x75, 8, 0x25, 0x65, 0x05, 7, 0x19, 0, 0x29, 0x65, 0x81, 0, 0xc0}));
    // Two-byte usage maximum covering 'a', and single 'a' usage.
    assert(types({0x05, 7, 0x19, 4, 0x2a, 0xff, 0, 0x81, 2}));
    assert(types({0x05, 7, 0x09, 4, 0x81, 2}));
    // Output-only, mouse buttons, truncated short/long items, empty/null descriptors.
    assert(!types({0x05, 7, 0x19, 0, 0x29, 0x65, 0x91, 0}));
    assert(!types({0x05, 9, 0x19, 1, 0x29, 5, 0x81, 2}));
    assert(!types({0x05, 7, 0x19, 0, 0x2a, 0xff}));
    assert(!types({0xfe, 1}));
    assert(!types({0xfe, 4, 0x01, 0x00, 0x00}));
    assert(!types({}));
    assert(!muyu_osk_types_letters(nullptr, 0));

    // Composite mouse with full keyboard map and no LED page (Logitech M585 case).
    std::vector<uint8_t> m585 = {
        5, 1, 9, 6, 0xa1, 1, 0x85, 1, 5, 7, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0, 0x25, 1, 0x75, 1,
        0x95, 8, 0x81, 2, 0x95, 6, 0x75, 8, 0x15, 0, 0x26, 0xa4, 0, 5, 7, 0x19, 0, 0x2a, 0xa4, 0,
        0x81, 0, 0xc0, 5, 1, 9, 2, 0xa1, 1, 0x85, 2, 9, 1, 0xa1, 0, 0x95, 0x10, 0x75, 1, 0x15,
        0, 0x25, 1, 5, 9, 0x19, 1, 0x29, 0x10, 0x81, 2, 5, 1, 0x16, 1, 0xf8, 0x26, 0xff, 7, 0x75,
        0x0c, 0x95, 2, 9, 0x30, 9, 0x31, 0x81, 6, 0x15, 0x81, 0x25, 0x7f, 0x75, 8, 0x95, 1, 9, 0x38, 0x81,
        6, 0x95, 1, 5, 0x0c, 0x0a, 0x38, 2, 0x81, 6, 0xc0, 0xc0, 6, 0x43, 0xff, 0x0a, 2, 2, 0xa1, 1,
        0x85, 0x11, 0x75, 8, 0x95, 0x13, 0x15, 0, 0x26, 0xff, 0, 9, 2, 0x81, 0, 9, 2, 0x91, 0, 0xc0};
    assert(!muyu_osk_types_letters(m585.data(), m585.size()));
    // Adding LED page output classifies it as a real keyboard with a pointer/touchpad.
    for (const uint8_t b : {0x05, 8, 0x19, 1, 0x29, 5, 0x91, 2}) m585.push_back(b);
    assert(muyu_osk_types_letters(m585.data(), m585.size()));
}

static void testCoverStateFastPath() {
    assert(muyu_osk_cover_state_resolves_absent("disabled"));
    assert(muyu_osk_cover_state_resolves_absent("absent-parked"));
    assert(!muyu_osk_cover_state_resolves_absent("active"));
    assert(!muyu_osk_cover_state_resolves_absent(""));
    assert(!muyu_osk_cover_state_resolves_absent(nullptr));
}

static void testRules() {
    // Full 16-bit x 4-state truth table for muyu_osk_target().
    for (unsigned bits = 0; bits < 16; ++bits) {
        for (const auto touchKeyboard : {MUYU_TOUCH_ABSENT, MUYU_TOUCH_STARTING, MUYU_TOUCH_THERE, MUYU_TOUCH_FAILED}) {
            const bool switchControl = (bits & 1u) != 0;
            const bool keyboard = (bits & 2u) != 0;
            const bool loginOrLocked = (bits & 4u) != 0;
            const bool coverUnknown = (bits & 8u) != 0;
            MuyuOskTarget want;
            if (switchControl || (coverUnknown && !keyboard)) want = {MUYU_OSK_LEAVE, MUYU_OSK_LEAVE};
            else if (keyboard) want = {MUYU_OSK_OFF, MUYU_OSK_OFF};
            else if (loginOrLocked) want = {MUYU_OSK_LEAVE, MUYU_OSK_ON};
            else if (touchKeyboard == MUYU_TOUCH_FAILED) want = {MUYU_OSK_ON, MUYU_OSK_ON};
            else want = {MUYU_OSK_ON, MUYU_OSK_OFF};
            const MuyuOskTarget target = muyu_osk_target({switchControl, keyboard, coverUnknown, loginOrLocked, touchKeyboard});
            assert(target.touch == want.touch && target.system == want.system);
        }
    }
}

static void testStart() {
    MuyuTouchKeyboard touch = MUYU_TOUCH_ABSENT;
    assert(!muyu_osk_starts_touch(&touch, false) && touch == MUYU_TOUCH_ABSENT);
    assert(muyu_osk_starts_touch(&touch, true) && touch == MUYU_TOUCH_STARTING);
    for (const auto state : {MUYU_TOUCH_STARTING, MUYU_TOUCH_THERE, MUYU_TOUCH_FAILED}) {
        touch = state;
        assert(!muyu_osk_starts_touch(&touch, true) && touch == state);
    }
}

static void testTouchApp() {
    for (unsigned bits = 0; bits < 8; ++bits) {
        for (const auto touchKeyboard : {MUYU_TOUCH_ABSENT, MUYU_TOUCH_STARTING, MUYU_TOUCH_THERE, MUYU_TOUCH_FAILED}) {
            const bool switchControl = (bits & 1u) != 0;
            const bool keyboard = (bits & 2u) != 0;
            const bool loginOrLocked = (bits & 4u) != 0;
            const MuyuOskFacts now = {switchControl, keyboard, false, loginOrLocked, touchKeyboard};
            const bool wantApp = !switchControl && !loginOrLocked;
            assert(muyu_osk_wants_touch_app(now) == wantApp);
            MuyuTouchKeyboard state = MUYU_TOUCH_ABSENT;
            assert(muyu_osk_starts_touch(&state, muyu_osk_wants_touch_app(now)) == wantApp);
            assert(state == (wantApp ? MUYU_TOUCH_STARTING : MUYU_TOUCH_ABSENT));
        }
    }
    // Physical keyboard attached on unlocked desktop: app starts for manual toggle, auto-raise stays off.
    for (const auto state : {MUYU_TOUCH_ABSENT, MUYU_TOUCH_STARTING, MUYU_TOUCH_THERE, MUYU_TOUCH_FAILED}) {
        const MuyuOskFacts now = {false, true, false, false, state};
        const MuyuOskTarget target = muyu_osk_target(now);
        assert(muyu_osk_wants_touch_app(now));
        assert(target.touch == MUYU_OSK_OFF && target.system == MUYU_OSK_OFF);
    }
}

struct Step {
    MuyuOskState wanted;
    bool enabled;
    bool switches;
};

static void testSystemKeyboard() {
    const Step sequence[] = {
        {MUYU_OSK_OFF, true, true},
        {MUYU_OSK_OFF, true, false},
        {MUYU_OSK_OFF, false, false},
        {MUYU_OSK_ON, false, true},
        {MUYU_OSK_ON, true, false},
        {MUYU_OSK_ON, false, true},
        {MUYU_OSK_OFF, true, true},
        {MUYU_OSK_LEAVE, false, false},
        {MUYU_OSK_LEAVE, true, false},
        {MUYU_OSK_ON, false, true},
    };
    MuyuOskState last = MUYU_OSK_LEAVE;
    for (const Step &step : sequence) {
        assert(muyu_osk_switches(&last, step.wanted, step.enabled) == step.switches);
    }
}

static void testCoverStateEvaluationAndAutoHide() {
    bool known = false, inUse = false;

    // muyu-keyboard-in-use is authoritative over attached/table.
    muyu_osk_eval_cover_state(true, true, "active", true, false, "tablet", &known, &inUse);
    assert(known && inUse);
    muyu_osk_eval_cover_state(true, false, "active", true, true, "laptop", &known, &inUse);
    assert(known && !inUse);

    // disabled / absent-parked resolves immediately without attached property.
    muyu_osk_eval_cover_state(false, false, "disabled", false, false, "", &known, &inUse);
    assert(known && !inUse);
    muyu_osk_eval_cover_state(false, false, "absent-parked", false, false, "", &known, &inUse);
    assert(known && !inUse);

    // Attached cover in laptop mode is in-use; folded back into "tablet" mode is NOT in-use.
    muyu_osk_eval_cover_state(false, false, "active", true, true, "laptop", &known, &inUse);
    assert(known && inUse);
    muyu_osk_eval_cover_state(false, false, "active", true, true, "tablet", &known, &inUse);
    assert(known && !inUse);
    muyu_osk_eval_cover_state(false, false, "active", true, false, "", &known, &inUse);
    assert(known && !inUse);

    // Absent properties leave cover unknown.
    muyu_osk_eval_cover_state(false, false, "", false, false, "", &known, &inUse);
    assert(!known && !inUse);

    // Auto-hide hook transitions.
    MuyuOskAutoHideState ah;
    bool hideNow = false;
    muyu_osk_autohide_init(&ah, true);

    // Initial state with no keyboards -> no hide.
    assert(muyu_osk_autohide_step(&ah, false, 0u, &hideNow) == MUYU_OSK_HIDE_NONE && !hideNow);
    assert(ah.hideCount == 0u);

    // Snap on keyboard cover -> triggers auto-hide once.
    assert(muyu_osk_autohide_step(&ah, true, 0u, &hideNow) == MUYU_OSK_HIDE_COVER_ATTACHED && hideNow);
    assert(ah.hideCount == 1u);
    assert(strcmp(muyu_osk_hide_reason_name(ah.lastReason), "cover") == 0);

    // Steady-state with cover still attached -> does NOT re-fire (preserves manual OSK toggle).
    assert(muyu_osk_autohide_step(&ah, true, 0u, &hideNow) == MUYU_OSK_HIDE_NONE && !hideNow);

    // Plug in an external USB/BT keyboard while cover is attached -> triggers auto-hide for new keyboard.
    assert(muyu_osk_autohide_step(&ah, true, 1u, &hideNow) == MUYU_OSK_HIDE_EXTERNAL_KBD && hideNow);
    assert(ah.hideCount == 2u);
    assert(strcmp(muyu_osk_hide_reason_name(ah.lastReason), "external-kbd") == 0);

    // Detach both -> no hide.
    assert(muyu_osk_autohide_step(&ah, false, 0u, &hideNow) == MUYU_OSK_HIDE_NONE && !hideNow);

    // Simultaneous cover + external keyboard attach -> MUYU_OSK_HIDE_BOTH.
    assert(muyu_osk_autohide_step(&ah, true, 1u, &hideNow) == MUYU_OSK_HIDE_BOTH && hideNow);
    assert(ah.hideCount == 3u);
    assert(strcmp(muyu_osk_hide_reason_name(ah.lastReason), "cover+external-kbd") == 0);

    // Disabled auto-hide suppresses notifications cleanly.
    muyu_osk_autohide_init(&ah, false);
    assert(muyu_osk_autohide_step(&ah, true, 1u, &hideNow) == MUYU_OSK_HIDE_NONE && !hideNow);
    assert(ah.hideCount == 0u);
    assert(strcmp(MUYU_OSK_AUTOHIDE_NOTIFY, "org.muyu.touchkeyboard.hide") == 0);
}

int main() {
    testDeviceClassification();
    testLetters();
    testCoverStateFastPath();
    testCoverStateEvaluationAndAutoHide();
    testRules();
    testStart();
    testTouchApp();
    testSystemKeyboard();
    std::puts("muyu-osk policy PASS");
    return 0;
}
