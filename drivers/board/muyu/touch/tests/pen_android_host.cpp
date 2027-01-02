// SPDX-License-Identifier: BSD-2-Clause-Patent
// Replay already decoded Android evdev samples from test_pen_android.py.
// This program neither decodes SPI nor emits HID. Only aggregate counts leave it.
#include "MuyuPenCore.h"
#include "PenEvents.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

using namespace muyutouch::stylus;

namespace {
struct Track {
    PenRange range{};
    PenTracker tracker[4]{};
    uint64_t previousUs = 0;
    unsigned frames = 0, contact = 0, hover = 0, outside = 0;
    unsigned down = 0, up = 0, enter = 0, leave = 0, timeout = 0;
    unsigned clippedTilt = 0, zeroReports = 0, zeroOverride = 0, brakeReports = 0;
    uint32_t peak = 0;
    std::vector<uint64_t> gaps;

    bool event(unsigned orientation, const PenEvent &e) {
        const auto &s = e.sample;
        if (s.point.x < 0 || s.point.x > kXMax || s.point.y < 0 || s.point.y > kYMax ||
            s.axes.pressure < 0 || s.axes.pressure > kPressureMax ||
            s.axes.tiltX < -kTiltMax || s.axes.tiltX > kTiltMax ||
            s.axes.tiltY < -kTiltMax || s.axes.tiltY > kTiltMax) return false;
        if ((e.kind == PenEvent::Up || e.kind == PenEvent::Leave) &&
            (s.axes.pressure || (s.axes.flags & kTip))) return false;
        if ((e.kind == PenEvent::Down || e.kind == PenEvent::Drag) &&
            (!s.axes.pressure || !e.press || !(s.axes.flags & kTip))) return false;
        if (!orientation) {
            down += e.kind == PenEvent::Down;
            up += e.kind == PenEvent::Up;
            enter += e.kind == PenEvent::Enter;
            leave += e.kind == PenEvent::Leave;
        }
        return true;
    }

    bool release() {
        range.near = false;
        bool valid = true;
        for (unsigned i = 0; i < 4; ++i) {
            tracker[i].leave([&](const PenEvent &e) { valid &= event(i, e); });
            if (tracker[i].isNear() || tracker[i].isDown()) return false;
        }
        return valid;
    }

    bool accept(std::istringstream &line, MuyuPenModel model) {
        uint64_t us;
        int x, y, p, tx, ty, brake, near, touch, distance, changed;
        std::string extra;
        if (!(line >> us >> x >> y >> p >> tx >> ty >> brake >> near >> touch >> distance >> changed) ||
            (line >> extra) || (frames && us <= previousUs)) return false;
        const unsigned maxPressure = model == MUYU_PEN_MODEL_M80P ? MUYU_PEN_PRESSURE_M80P_MAX :
                                                                  MUYU_PEN_PRESSURE_P81C_MAX;
        if (x < 0 || y < 0 || unsigned(x) > MUYU_PEN_X_MAX || unsigned(y) > MUYU_PEN_Y_MAX ||
            p < 0 || unsigned(p) > maxPressure || tx < -61 || tx > 61 || ty < -61 || ty > 61 ||
            brake < 0 || brake > 360 || unsigned(near) > 1 || unsigned(touch) > 1 ||
            unsigned(distance) > 1 || unsigned(changed) > 3 || (model == MUYU_PEN_MODEL_M80P && (changed & 2)))
            return false;
        const uint64_t ms = us / 1000;
        if (frames) gaps.push_back(us - previousUs);
        ++frames;
        previousUs = us;
        if (range.expire(ms)) {
            ++timeout;
            if (!release()) return false;
        }
        clippedTilt += tx < -60 || tx > 60 || ty < -60 || ty > 60;
        zeroReports += (changed & 1) && !p;
        brakeReports += !!(changed & 2);
        peak = std::max(peak, unsigned(p));
        if (!near) {
            ++outside;
            return release();
        }
        // Preserve unchanged evdev fields. Explicit zero pressure has priority
        // over a stale BTN_TOUCH bit. Do not infer contact from pressure alone.
        const bool tip = touch && !distance && p;
        zeroOverride += touch && !p && (changed & 1);
        if (tip) ++contact;
        else ++hover;
        MuyuPenRawSample sample{};
        sample.model = model;
        sample.raw_x = uint32_t(x);
        sample.raw_y = uint32_t(y);
        sample.raw_pressure = uint32_t(p);
        sample.in_range = 1;
        sample.tip_down = tip;
        sample.tilt_x_deg = tx;
        sample.tilt_y_deg = ty;
        sample.distance = uint8_t(distance);
        sample.brake_deg = uint32_t(brake);

        MuyuPenHidReport hid{};
        if (muyu_pen_normalize(&sample, &hid) || !hid.in_range || hid.tip_switch != tip ||
            hid.tilt_x_deg != std::clamp(tx, -60, 60) || hid.tilt_y_deg != std::clamp(ty, -60, 60) ||
            hid.pressure_norm != (tip ? muyu_pen_scale_u16(p, maxPressure) : 0)) return false;
        range.frame(ms);
        bool valid = true;
        const int ax = hid.tilt_y_deg, ay = -hid.tilt_x_deg;
        const int rotatedX[] = {ax, -ay, -ax, ay};
        const int rotatedY[] = {ay, ax, -ay, -ax};
        for (unsigned i = 0; i < 4; ++i) {
            const auto s = sampleFromRaw(sample, 0, i*90u);
            if (s.point.x != y || s.point.y != kYMax-x || s.axes.tiltX != rotatedX[i] ||
                s.axes.tiltY != rotatedY[i] || (s.axes.pressure != 0) != tip ||
                (unsigned(p) == maxPressure && tip && packPressure16(s.axes.pressure) != 65535)) return false;
            tracker[i].frame(s, ms, 500, [&](const PenEvent &e) { valid &= event(i, e); });
            if (tracker[i].isDown() != tip || !tracker[i].isNear()) return false;
        }
        return valid;
    }

    bool finish() {
        // A complete final SYN can still leave a dangling contact. Advance
        // the offline clock and report this separately from explicit releases.
        if (range.near) {
            if (!range.expire(previousUs / 1000 + kPenGoneMs)) return false;
            ++timeout;
            if (!release()) return false;
        }
        if (enter != leave || down != up) return false;
        std::sort(gaps.begin(), gaps.end());
        return true;
    }

    void summary(const char *model) const {
        if (!frames) return;
        auto percentile = [&](size_t n) -> unsigned long long {
            return gaps.empty() ? 0 : gaps[(gaps.size()*n+99)/100-1];
        };
        std::printf("%s frames=%u contact=%u hover=%u outside=%u down=%u up=%u enter=%u leave=%u "
                    "timeouts=%u tilt_clamped=%u peak=%u zero_reports=%u zero_overrides=%u brake_reports=%u "
                    "gap_p50_us=%llu gap_p95_us=%llu\n",
                    model, frames, contact, hover, outside, down, up, enter, leave, timeout,
                    clippedTilt, peak, zeroReports, zeroOverride, brakeReports, percentile(50), percentile(95));
    }
};
} // namespace

int main() {
    Track tracks[2];
    char buf[256];
    unsigned count = 0;
    while (std::fgets(buf, sizeof buf, stdin)) {
        if (++count > 200000 || !std::strchr(buf, '\n')) return 1;
        std::istringstream line(buf);
        unsigned model;
        if (!(line >> model) || model > 1 || !tracks[model].accept(line, MuyuPenModel(model))) return 1;
    }
    if (!count || std::ferror(stdin) || !tracks[0].finish() || !tracks[1].finish()) return 1;
    tracks[0].summary("M80p");
    tracks[1].summary("P81c");
    return 0;
}
