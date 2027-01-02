// SPDX-License-Identifier: BSD-2-Clause-Patent
// Which texels a sampler reads and how it mixes them. The numbers of address modes are MTLSamplerAddressMode's.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>

namespace expect {

enum : unsigned { ClampToEdge, MirrorClampToEdge, Repeat, MirrorRepeat, ClampToZero, ClampToBorder, AddressModes };
constexpr int outside = -1;                                // the border instead of a texel

constexpr int modulo(int value, int size) { return (value % size + size) % size; }

constexpr int texel(unsigned mode, int index, int size) {
    switch (mode) {
    case ClampToEdge: return std::clamp(index, 0, size - 1);
    case MirrorClampToEdge: return std::clamp(index < 0 ? -1 - index : index, 0, size - 1);
    case Repeat: return modulo(index, size);
    case MirrorRepeat: {
        int period = modulo(index, 2 * size);
        return period < size ? period : 2 * size - 1 - period;
    }
    default: return index < 0 || index >= size ? outside : index;
    }
}

inline int nearest(unsigned mode, double coordinate, int size) { return texel(mode, int(std::floor(coordinate * size)), size); }

struct Mix {
    int first, second;                                     // texels, or outside
    double weight;                                         // of the second
};
inline Mix linear(unsigned mode, double coordinate, int size) {
    double position = coordinate * size - 0.5, floor = std::floor(position);
    return {texel(mode, int(floor), size), texel(mode, int(floor) + 1, size), position - floor};
}

// The level of detail of an isotropic lookup whose coordinates move by these many texels of level 0 for each pixel.
inline double levelOfDetail(double dudx, double dvdx, double dudy, double dvdy) {
    return std::log2(std::max(std::hypot(dudx, dvdx), std::hypot(dudy, dvdy)));
}

// A direction's face (+x, -x, +y, -y, +z, -z) and the coordinates on it, y downwards.
struct FacePoint {
    int face;
    double s, t;
};
inline FacePoint facePoint(double x, double y, double z) {
    double ax = std::fabs(x), ay = std::fabs(y), az = std::fabs(z), major, s, t;
    int face;
    if (az >= ax && az >= ay) face = z < 0 ? 5 : 4, major = az, s = z < 0 ? -x : x, t = -y;
    else if (ay >= ax) face = y < 0 ? 3 : 2, major = ay, s = x, t = y < 0 ? -z : z;
    else face = x < 0 ? 1 : 0, major = ax, s = x < 0 ? z : -z, t = -y;
    return {face, (s / major + 1) / 2, (t / major + 1) / 2};
}

}  // namespace expect
