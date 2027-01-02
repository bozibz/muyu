// SPDX-License-Identifier: BSD-2-Clause-Patent
// Independent integer position estimate for O81. Reuse the board node
// centres rather than fitting coordinates to an unrelated pen or panel.
// No motion is inferred from pressure or from the adjacent finger quarter.
#pragma once
#include "PenPacket.h"
#include "PenEvents.h"
extern "C" {
#include "NvtTouchCore.h"
}

namespace muyutouch::stylus::o81 {

struct Axis {
    int32_t position = 0;  // one tenth of a pixel, portrait
    int32_t strength = 0;
    unsigned node = 0, lane = 0;
    bool valid = false;
};
struct Estimate {
    Axis x{}, y{}, ringX{}, ringY{};
    bool inRange() const { return x.valid && y.valid; }
    bool hasRing() const { return inRange() && ringX.valid && ringY.valid; }
};

inline int32_t centre(bool shortAxis, unsigned index) {
    return (shortAxis ? nvt_touch_row_center(int(index)) : nvt_touch_column_center(int(index))) *
           NVT_SUPER_RESOLUTION;
}

inline int32_t nodeValue(const Packet &packet, Plane plane, bool shortAxis, unsigned node, unsigned lane) {
    int32_t v = 0;
    packet.sample(plane, shortAxis ? node : lane, shortAxis ? lane : node, v);
    return v;
}

inline int32_t abs32(int32_t v) { return v < 0 ? -v : v; }

// The two adjacent samples describe sub-cell displacement. Blend the near
// and far slopes, clamping the result to a half pitch. All inputs below
// are differences of a few S16 readings; widen before multiplying.
inline int32_t fitTip(const int32_t *v, unsigned n, unsigned i, int32_t pitch,
                      int32_t slope) {
    const int32_t peak = v[i], half = pitch / 2;
    if (i == 0 || i == n - 1) {
        const int32_t other = abs32(v[i == 0 ? 1 : n-2]);
        const int32_t neighbour = other ? other : 1;
        // Both edge coefficients in the O81 profile are 8 percent.
        const int64_t reach = int64_t(pitch) * 8 * (peak - neighbour) / (100 * neighbour);
        const int32_t extension = int32_t(clamp<int64_t>(reach, 0, pitch)) - half;
        return i ? extension : -extension;
    }
    const int32_t left = v[i-1], right = v[i+1];
    const bool nearLeft = left > right;
    const int32_t near = nearLeft ? left : right, far = nearLeft ? right : left;
    int32_t outer = 0;
    if (nearLeft && i >= 2) outer = v[i-2];
    else if (!nearLeft && i+2 < n) outer = v[i+2];
    else if (peak > 0) {
        const int64_t reflected = int64_t(left) * right / peak;
        outer = int32_t(clamp<int64_t>(reflected, -int64_t(peak), near));
    }
    const int64_t curvature = int64_t(peak - far) * slope + int64_t(near - outer) * (16 - slope);
    if (curvature <= 0) return 0;
    const int64_t offset = int64_t(right - left) * pitch * 8 / curvature;
    return int32_t(clamp<int64_t>(offset, -half, half));
}

inline Axis project(const Packet &packet, Plane plane, MuyuPenModel model) {
    Axis axis{};
    const bool shortAxis = plane == Plane::tipX || plane == Plane::ringX;
    const bool tip = plane == Plane::tipX || plane == Plane::tipY;
    const unsigned n = shortAxis ? NVT_ROWS : NVT_COLUMNS;
    const unsigned lanes = shortAxis ? 12u : 8u;
    if (!packet.header || (model != MUYU_PEN_MODEL_M80P && model != MUYU_PEN_MODEL_P81C)) return axis;
    int32_t best = 0;
    for (unsigned i = 0; i < n; ++i) {
        for (unsigned lane = 0; lane < lanes; ++lane) {
            const int32_t v = nodeValue(packet, plane, shortAxis, i, lane);
            if (v > best) { best = v; axis.node = i; axis.lane = lane; }
        }
    }
    if (!best) return axis;
    // Trace the full row/column of the strongest lane. In a split peak,
    // count only the positive excess of the stronger adjacent lane.
    unsigned neighbour = axis.lane;
    int32_t adjacent = best / 6;
    for (unsigned lane = 0; lane < lanes; ++lane) {
        if (lane+1 != axis.lane && lane != axis.lane+1) continue;
        const int32_t v = nodeValue(packet, plane, shortAxis, axis.node, lane);
        if (v > adjacent) { adjacent = v; neighbour = lane; }
    }
    static_assert(NVT_ROWS == 40 && NVT_COLUMNS == 60);
    int32_t line[NVT_COLUMNS];
    int32_t background = 0;
    unsigned backgroundNodes = 0;
    for (unsigned i = 0; i < n; ++i) {
        int32_t v = nodeValue(packet, plane, shortAxis, i, axis.lane);
        if (neighbour != axis.lane) {
            const int32_t extra = nodeValue(packet, plane, shortAxis, i, neighbour) - v / 6;
            if (extra > 0) v += extra;
        }
        line[i] = v;
        if (i+3 < axis.node || i > axis.node+3) { background += v; ++backgroundNodes; }
    }
    const int32_t baseline = background / int32_t(backgroundNodes);
    for (unsigned i = 0; i < n; ++i) line[i] -= baseline;
    for (unsigned i = 0; i < n; ++i)
        if (line[i] > line[axis.node]) axis.node = i;
    const unsigned peak = axis.node;
    if (line[peak] <= 0) return axis;
    // Saturated or competing traces can be in a different lane. Do not
    // require a unique strongest lane at the very same sensor node.
    for (unsigned i = 0; i < n; ++i) {
        if (i+3 >= peak && i <= peak+3) continue;
        for (unsigned lane = 0; lane < lanes; ++lane)
            if (nodeValue(packet, plane, shortAxis, i, lane) >= best) return axis;
    }
    axis.strength = line[peak];
    if (peak && line[peak-1] > 0) axis.strength += line[peak-1];
    if (peak + 1 < n && line[peak+1] > 0) axis.strength += line[peak+1];
    if (axis.strength < 200) return axis; // O81 up and ring thresholds
    // Do not choose between widely separated, equally strong contacts.
    for (unsigned i = 0; i < n; ++i)
        if ((i+3 < peak || i > peak+3) && line[i]*4 >= line[peak]*3) return axis;
    int32_t position = centre(shortAxis, peak);
    if (tip) {
        const int32_t pitch = ((centre(shortAxis, n-1) - centre(shortAxis, 0)) /
                               (int32_t(n-1) * NVT_SUPER_RESOLUTION)) * NVT_SUPER_RESOLUTION;
        position += fitTip(line, n, peak, pitch, model == MUYU_PEN_MODEL_M80P ? 6 : 7);
    } else {
        // The ring uses a connected, weighted lobe. Higher thresholds at
        // the panel edge reject truncated low-amplitude tails.
        const bool edge = peak <= 3 || peak+4 >= n;
        const int32_t core = edge ? 300 : 100, floor = edge ? 105 : 35;
        unsigned first = peak, last = peak;
        while (first && line[first-1] >= floor) {
            if (line[--first] < core) break;
        }
        while (last+1 < n && line[last+1] >= floor) {
            if (line[++last] < core) break;
        }
        int64_t weight = 0, moment = 0;
        for (unsigned i = first; i <= last; ++i) {
            if (line[i] <= floor) continue;
            weight += line[i] - floor;
            moment += int64_t(line[i] - floor) * centre(shortAxis, i);
        }
        if (!weight) return axis;
        position = int32_t(moment / weight);
    }
    axis.position = clamp<int32_t>(position, 0, int32_t(shortAxis ? MUYU_PEN_X_MAX : MUYU_PEN_Y_MAX));
    axis.valid = true;
    return axis;
}

inline Estimate estimate(const Packet &packet, MuyuPenModel model) {
    Estimate e{};
    e.x = project(packet, Plane::tipX, model);
    e.y = project(packet, Plane::tipY, model);
    if (e.inRange()) {
        e.ringX = project(packet, Plane::ringX, model);
        e.ringY = project(packet, Plane::ringY, model);
    }
    return e;
}

struct Pose {
    bool valid = false, tiltValid = false;
    int32_t x = 0, y = 0, tiltX = 0, tiltY = 0;
};

// Distances in the O81 profile are in pixels. Ring and tip coordinates
// use tenths of a pixel. Keep intermediate hundredths of a degree until
// the last division. The tablet interface has a narrower +/-60 degree range.
inline int32_t angleDegrees(int32_t separation, MuyuPenModel model) {
    constexpr int32_t angles[] = {0,1500,3000,4500,6000,7000};
    constexpr int32_t normal[] = {0,45,74,96,114,126};
    constexpr int32_t pro[] = {0,24,42,56,66,75};
    const int32_t *knots = model == MUYU_PEN_MODEL_P81C ? pro : normal;
    const int32_t limit = knots[5] * NVT_SUPER_RESOLUTION;
    int32_t d = abs32(clamp<int32_t>(separation,-limit,limit));
    if (d >= limit) d = limit - NVT_SUPER_RESOLUTION;
    unsigned i = 0;
    while (i < 4 && d >= knots[i+1] * NVT_SUPER_RESOLUTION) ++i;
    const int32_t slope = (angles[i+1]-angles[i]) / (knots[i+1]-knots[i]);
    const int32_t value = (angles[i] + (d-knots[i]*NVT_SUPER_RESOLUTION) * slope /
                           NVT_SUPER_RESOLUTION) / 100;
    return separation < 0 ? -value : value;
}

struct RingHistory {
    bool valid = false;
    int32_t dx = 0, dy = 0;
};

// Independent, single-frame estimate. Optional history rejects an isolated
// ring jump without carrying tilt across a lift, edge or change of model.
inline Pose pose(const Estimate &e, MuyuPenModel model, bool hover, RingHistory *previous = nullptr) {
    Pose p{};
    if (e.inRange() && (model == MUYU_PEN_MODEL_M80P || model == MUYU_PEN_MODEL_P81C)) {
        p.valid = true;
        p.x = e.x.position;
        p.y = e.y.position;
    }
    if (!p.valid || !e.hasRing() || hover || !e.x.node || !e.y.node ||
        e.x.node >= NVT_ROWS-1 || e.y.node >= NVT_COLUMNS-1) {
        if (previous) *previous = {};
        return p;
    }
    int32_t dx = e.ringX.position - p.x, dy = e.ringY.position - p.y;
    if (previous) {
        const auto last = *previous;
        if (last.valid) {
            if (abs32(dx-last.dx) > 50*NVT_SUPER_RESOLUTION) dx = last.dx;
            if (abs32(dy-last.dy) > 50*NVT_SUPER_RESOLUTION) dy = last.dy;
        }
        // A rejected spike must never become the next reference.
        const int32_t bound = (model == MUYU_PEN_MODEL_P81C ? 74 : 125)*NVT_SUPER_RESOLUTION;
        *previous = {true,clamp<int32_t>(dx,-bound,bound),clamp<int32_t>(dy,-bound,bound)};
    }
    p.tiltValid = true;
    p.tiltX = clamp<int32_t>(angleDegrees(dx,model),-kTiltMax,kTiltMax);
    p.tiltY = clamp<int32_t>(angleDegrees(dy,model),-kTiltMax,kTiltMax);
    const bool pro = model == MUYU_PEN_MODEL_P81C;
    const int32_t threshold = (pro ? 24 : 45)*NVT_SUPER_RESOLUTION;
    const int32_t rate = pro ? 7 : 10;
    auto compensate = [=](int32_t delta) {
        return (delta - clamp<int32_t>(delta,-threshold,threshold)) / rate;
    };
    p.x = clamp<int32_t>(p.x-compensate(dx),0, MUYU_PEN_X_MAX);
    p.y = clamp<int32_t>(p.y-compensate(dy),0, MUYU_PEN_Y_MAX);
    return p;
}

} // namespace muyutouch::stylus::o81
