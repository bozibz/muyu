// SPDX-License-Identifier: BSD-2-Clause-Patent
// Blending, depth and stencil arithmetic. The numbers of factors, operations and functions are Metal's own.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>

namespace expect {

struct BlendInput {
    std::array<double, 4> source, source1, destination, constant;
};
struct BlendState {
    unsigned sourceColor, destinationColor, colorOperation;             // MTLBlendFactor twice, MTLBlendOperation
    unsigned sourceAlpha, destinationAlpha, alphaOperation;
};
constexpr unsigned blendFactors = 19, blendOperations = 5;

inline double blendFactor(unsigned factor, const BlendInput &in, int channel) {
    double sourceAlpha = in.source[3], destinationAlpha = in.destination[3];
    switch (factor) {
    case 0: return 0;
    case 1: return 1;
    case 2: return in.source[channel];
    case 3: return 1 - in.source[channel];
    case 4: return sourceAlpha;
    case 5: return 1 - sourceAlpha;
    case 6: return in.destination[channel];
    case 7: return 1 - in.destination[channel];
    case 8: return destinationAlpha;
    case 9: return 1 - destinationAlpha;
    case 10: return channel == 3 ? 1 : std::min(sourceAlpha, 1 - destinationAlpha);
    case 11: return in.constant[channel];
    case 12: return 1 - in.constant[channel];
    case 13: return in.constant[3];
    case 14: return 1 - in.constant[3];
    case 15: return in.source1[channel];
    case 16: return 1 - in.source1[channel];
    case 17: return in.source1[3];
    default: return 1 - in.source1[3];
    }
}

inline double blendOperation(unsigned operation, double source, double sourceFactor, double destination, double destinationFactor) {
    switch (operation) {
    case 0: return source * sourceFactor + destination * destinationFactor;
    case 1: return source * sourceFactor - destination * destinationFactor;
    case 2: return destination * destinationFactor - source * sourceFactor;
    case 3: return std::min(source, destination);
    default: return std::max(source, destination);
    }
}

inline std::array<double, 4> blend(const BlendState &state, const BlendInput &in) {
    std::array<double, 4> result;
    for (int i = 0; i < 4; i++) {
        bool alpha = i == 3;
        result[i] = blendOperation(alpha ? state.alphaOperation : state.colorOperation, in.source[i],
                                   blendFactor(alpha ? state.sourceAlpha : state.sourceColor, in, i), in.destination[i],
                                   blendFactor(alpha ? state.destinationAlpha : state.destinationColor, in, i));
    }
    return result;
}

// MTLCompareFunction: whether the incoming value passes against the stored one.
template <class T> constexpr bool passes(unsigned function, T incoming, T stored) {
    return (function & 1 && incoming < stored) || (function & 2 && incoming == stored) || (function & 4 && incoming > stored);
}

struct StencilState {
    unsigned function, stencilFailure, depthFailure, pass;              // MTLCompareFunction, then MTLStencilOperation
    uint8_t readMask, writeMask;
};

constexpr uint8_t stencilOperation(unsigned operation, uint8_t stored, uint8_t reference) {
    switch (operation) {
    case 0: return stored;
    case 1: return 0;
    case 2: return reference;
    case 3: return stored == 255 ? 255 : stored + 1;
    case 4: return stored == 0 ? 0 : stored - 1;
    case 5: return uint8_t(~stored);
    case 6: return uint8_t(stored + 1);
    default: return uint8_t(stored - 1);
    }
}

// The stencil value a fragment leaves, and whether its colour and depth are written.
constexpr uint8_t stencil(const StencilState &state, uint8_t stored, uint8_t reference, bool depthPasses, bool &written) {
    bool stencilPasses = passes<unsigned>(state.function, reference & state.readMask, stored & state.readMask);
    written = stencilPasses && depthPasses;
    unsigned operation = !stencilPasses ? state.stencilFailure : depthPasses ? state.pass : state.depthFailure;
    return uint8_t((stencilOperation(operation, stored, reference) & state.writeMask) | (stored & ~state.writeMask));
}

}  // namespace expect
