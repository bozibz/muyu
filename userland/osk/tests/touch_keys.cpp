// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for MuyuTouchKeyboard key layout, HID report descriptor, and modifier state machine.
#include "../TouchKeys.h"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <set>
#include <vector>

enum : unsigned { kA = 0x04, kB = 0x05, kShift = 0xe1, kRightShift = 0xe5, kOption = 0xe2, kCommand = 0xe3 };

static unsigned keyOf(unsigned usage) {
    for (unsigned key = 0; key < kTouchKeyCount; ++key) {
        if (kTouchKeys[key].usage == usage) return key;
    }
    assert(!"no such key");
    return 0;
}

static void testLayout() {
    unsigned quarters[kTouchRows] = {};
    unsigned row = 0;
    std::set<unsigned> usages;
    for (const TouchKey &key : kTouchKeys) {
        assert(key.row == row || key.row == row + 1);
        row = key.row;
        quarters[row] += key.quarters;
        assert(usages.insert(key.usage).second);
        assert((key.name == nullptr) == (key.mac != kTouchNoCode));
    }
    for (unsigned sum : quarters) assert(sum == kTouchRowQuarters);

    const float screens[][2] = {{1696, 1200}, {1200, 1696}, {3392, 2400}, {2400, 3392}, {1132, 800}, {800, 1132}};
    for (const auto &screen : screens) {
        const float w = screen[0];
        const float h = touch_height(w, screen[1]);
        assert(h > 0 && h <= screen[1] * 0.4f);
        if (w < screen[1]) {
            assert(std::fabs(h / kTouchRows - w * 4 / kTouchRowQuarters) < 0.01f);
        }
        double area = 0;
        for (unsigned a = 0; a < kTouchKeyCount; ++a) {
            const TouchRect r = touch_rect(a, w, h);
            assert(r.x >= 0 && r.y >= 0 && r.x + r.w <= w + 0.01f && r.y + r.h <= h + 0.01f);
            area += double(r.w) * r.h;
            assert(touch_hit(r.x + r.w / 2, r.y + r.h / 2, w, h) == a);
            for (unsigned b = 0; b < a; ++b) {
                const TouchRect o = touch_rect(b, w, h);
                assert(r.x + 0.01f >= o.x + o.w || o.x + 0.01f >= r.x + r.w ||
                       r.y + 0.01f >= o.y + o.h || o.y + 0.01f >= r.y + r.h);
            }
        }
        assert(std::fabs(area / (double(w) * h) - 1.0) < 1e-4);
        assert(touch_hit(-1, h / 2, w, h) == kTouchKeyCount);
        assert(touch_hit(w / 2, h, w, h) == kTouchKeyCount);
    }
}

static void testDescriptor() {
    unsigned size = 0, count = 0, input = 0, output = 0;
    for (unsigned i = 0; i < sizeof(kTouchDescriptor);) {
        const uint8_t item = kTouchDescriptor[i];
        const uint8_t length = item & 3u;
        const uint8_t value = length ? kTouchDescriptor[i + 1] : 0;
        if ((item & 0xfcu) == 0x74u) size = value;
        if ((item & 0xfcu) == 0x94u) count = value;
        if ((item & 0xfcu) == 0x80u) input += size * count;
        if ((item & 0xfcu) == 0x90u) output += size * count;
        i += 1u + length;
    }
    assert(input == 8u * sizeof(TouchReport) && sizeof(TouchReport) == 13u && output == 8u);
    for (const TouchKey &key : kTouchKeys) {
        assert(key.usage < 8u * sizeof(TouchReport::keys) ||
               (key.usage >= kTouchModifiers && key.usage < kTouchModifiers + 8u) ||
               key.usage >= kTouchGlobe);
    }
}

struct Hands {
    TouchState state = {};
    std::vector<TouchReport> sent;

    void take(TouchReports out) {
        assert(out.count <= 3);
        for (unsigned i = 0; i < out.count; ++i) {
            const TouchReport before = sent.empty() ? TouchReport{} : sent.back();
            const TouchReport &after = out.report[i];
            const bool keys = std::memcmp(before.keys, after.keys, sizeof(after.keys)) != 0 || before.fn != after.fn;
            assert(keys != (before.modifiers != after.modifiers));
            sent.push_back(after);
        }
        assert(sent.empty() || std::memcmp(&sent.back(), &state.now, sizeof(state.now)) == 0);
    }
    void down(unsigned usage) { take(touch_down(&state, keyOf(usage))); }
    void up(unsigned usage, bool tapped = true) { take(touch_up(&state, keyOf(usage), tapped)); }
    void tap(unsigned usage) { down(usage); up(usage); }
    bool has(unsigned usage) const {
        const TouchReport &r = state.now;
        return usage >= kTouchModifiers
            ? ((r.modifiers >> (usage - kTouchModifiers)) & 1u) != 0
            : ((r.keys[usage / 8] >> (usage % 8)) & 1u) != 0;
    }
    bool idle() const {
        const TouchReport zero = {};
        return !state.now.modifiers && !state.now.fn && std::memcmp(state.now.keys, zero.keys, sizeof(zero.keys)) == 0;
    }
};

static void testKeys() {
    Hands h;
    h.down(kA);
    h.down(kB);
    assert(h.has(kA) && h.has(kB));
    h.up(kA);
    assert(!h.has(kA) && h.has(kB));
    h.up(kB);
    assert(h.idle() && h.sent.size() == 4);

    h.sent.clear();
    h.down(kA);
    h.down(kA);
    assert(h.sent.size() == 3 && h.has(kA));
    h.up(kA);
    assert(h.has(kA));
    h.up(kA);
    assert(h.idle());

    h.down(kTouchGlobe);
    assert(h.state.now.fn == 1);
    h.up(kTouchGlobe);
    assert(h.idle());

    // Out-of-bounds key indices are safely ignored.
    assert(touch_down(&h.state, kTouchKeyCount).count == 0);
    assert(touch_up(&h.state, kTouchKeyCount, true).count == 0);
}

static void testTappedModifiers() {
    Hands h;
    h.tap(kShift);
    assert(h.has(kShift));
    h.down(kA);
    assert(h.has(kShift));
    h.up(kA);
    assert(h.idle());

    h.tap(kShift);
    h.down(kA);
    h.down(kB);
    assert(!h.has(kShift) && h.has(kA) && h.has(kB));
    h.up(kA);
    h.up(kB);
    assert(h.idle());

    h.tap(kCommand);
    h.tap(kShift);
    assert(h.has(kCommand) && h.has(kShift));
    h.tap(kA);
    assert(h.idle());

    h.tap(kShift);
    h.tap(kShift);
    assert(h.idle());

    h.tap(kShift);
    h.down(kShift);
    h.tap(kA);
    h.tap(kB);
    assert(h.has(kShift));
    h.up(kShift);
    assert(h.idle());

    h.tap(kShift);
    h.tap(kTouchGlobe);
    h.tap(kTouchCapsLock);
    assert(h.has(kShift));
    h.tap(kA);
    assert(h.idle());
}

static void testHeldModifiers() {
    Hands h;
    h.down(kShift);
    h.tap(kA);
    h.tap(kB);
    assert(h.has(kShift));
    h.up(kShift);
    assert(h.idle());

    h.down(kShift);
    h.up(kShift, false);
    assert(h.idle());

    h.down(kShift);
    h.down(kRightShift);
    h.up(kShift, false);
    assert(!h.has(kShift) && h.has(kRightShift));
    h.up(kRightShift, false);
    assert(h.idle());

    h.down(kOption);
    h.tap(kShift);
    h.tap(kA);
    assert(h.has(kOption) && !h.has(kShift));
    h.up(kOption);
    assert(h.idle());
}

static void testRelease() {
    Hands h;
    h.down(kShift);
    h.down(kA);
    const TouchReport none = {};
    TouchReports out = touch_release(&h.state);
    assert(out.count == 1 && std::memcmp(&out.report[0], &none, sizeof(none)) == 0 && h.idle());
    assert(touch_release(&h.state).count == 0);
    assert(touch_up(&h.state, keyOf(kA), true).count == 0);
    assert(touch_up(&h.state, keyOf(kShift), true).count == 0);
    assert(h.idle());
}

int main() {
    testLayout();
    testDescriptor();
    testKeys();
    testTappedModifiers();
    testHeldModifiers();
    testRelease();
    std::puts("touch keys PASS");
    return 0;
}
