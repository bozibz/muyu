// SPDX-License-Identifier: BSD-2-Clause-Patent
// Which samples a triangle covers and what it interpolates there. Exact for corners and samples on a 1/256 pixel grid.
#pragma once
#include <array>
#include <cmath>

namespace expect {

struct Position {
    double x, y;                                           // pixels, y downwards
};
using Triangle = std::array<Position, 3>;

// Twice the signed area of a, b, c: positive when they turn clockwise on the screen.
constexpr double turn(Position a, Position b, Position c) { return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x); }
constexpr bool clockwise(const Triangle &t) { return turn(t[0], t[1], t[2]) > 0; }

// Inside, or on an edge that is a top or a left one, so triangles that share an edge never both cover a sample.
constexpr bool covers(const Triangle &t, Position sample) {
    double area = turn(t[0], t[1], t[2]);
    if (area == 0) return false;
    double side = area > 0 ? 1 : -1;
    for (int i = 0; i < 3; i++) {
        Position a = t[i], b = t[(i + 1) % 3];
        double distance = turn(a, b, sample) * side, right = (b.x - a.x) * side, down = (b.y - a.y) * side;
        bool topOrLeft = down < 0 || (down == 0 && right > 0);
        if (distance < 0 || (distance == 0 && !topOrLeft)) return false;
    }
    return true;
}

// The weights of the corners at a point, by area on the screen.
constexpr std::array<double, 3> weights(const Triangle &t, Position p) {
    double area = turn(t[0], t[1], t[2]);
    return {turn(t[1], t[2], p) / area, turn(t[2], t[0], p) / area, turn(t[0], t[1], p) / area};
}

// An attribute between corners whose clip-space w is given: linear in space, not on the screen.
constexpr double interpolate(const Triangle &t, std::array<double, 3> w, std::array<double, 3> attribute, Position p) {
    std::array<double, 3> weight = weights(t, p);
    double value = 0, scale = 0;
    for (int i = 0; i < 3; i++) {
        value += weight[i] * attribute[i] / w[i];
        scale += weight[i] / w[i];
    }
    return value / scale;
}

constexpr Position centre(int x, int y) { return {x + 0.5, y + 0.5}; }

}  // namespace expect
